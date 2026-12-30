/**
 * @file FlowEngine.h
 * @brief The automation engine: input capture, macro playback, auto-clicker.
 *
 * FLOW records mouse and keyboard input through the low-level Windows hooks
 * (WH_MOUSE_LL, WH_KEYBOARD_LL) and replays it through SendInput, which is what
 * the widest range of target applications accept. Timing comes from
 * QueryPerformanceCounter, so the gaps between events survive at microsecond
 * resolution instead of being rounded to the system tick.
 *
 * Playback delays pass through HumanizationEngine, which adds Gaussian jitter
 * so a run is not a byte-exact repeat of the recording. The engine is touched from the UI thread and from the hook
 * callbacks at the same time, so its shared state is guarded.
 */

#pragma once

#ifndef FLOW_ENGINE_H
#define FLOW_ENGINE_H

#include <Windows.h>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <random>
#include <chrono>
#include <functional>
#include <cstdint>
#include <ostream>
#include <string>

namespace flow {

// ---- types and constants ----

/** @brief Minimum allowed click interval in milliseconds */
constexpr DWORD MIN_CLICK_INTERVAL = 1;

/** @brief Maximum allowed click interval in milliseconds */
constexpr DWORD MAX_CLICK_INTERVAL = 10000;

/** @brief Default click interval in milliseconds */
constexpr DWORD DEFAULT_CLICK_INTERVAL = 10;

// ---- InputEvent ----

/**
 * @struct InputEvent
 * @brief Represents a single captured input event
 * 
 * This structure stores all necessary information to reproduce
 * mouse and keyboard events with microsecond precision.
 */
struct InputEvent {
    /** @brief Type of input event */
    enum class Type {
        MOUSE_MOVE,          ///< Mouse cursor movement
        MOUSE_LEFT_DOWN,     ///< Left mouse button pressed
        MOUSE_LEFT_UP,       ///< Left mouse button released
        MOUSE_RIGHT_DOWN,    ///< Right mouse button pressed
        MOUSE_RIGHT_UP,      ///< Right mouse button released
        MOUSE_MIDDLE_DOWN,   ///< Middle mouse button pressed
        MOUSE_MIDDLE_UP,     ///< Middle mouse button released
        KEY_DOWN,            ///< Keyboard key pressed
        KEY_UP,              ///< Keyboard key released
        // Format version 2 onwards. New types go at the end, so the values
        // already stored in files keep their meaning.
        MOUSE_WHEEL,         ///< Vertical wheel turned; mouseData is the delta
        MOUSE_HWHEEL,        ///< Horizontal wheel tilted; mouseData is the delta
        MOUSE_X1_DOWN,       ///< First side button (usually Back) pressed
        MOUSE_X1_UP,         ///< First side button released
        MOUSE_X2_DOWN,       ///< Second side button (usually Forward) pressed
        MOUSE_X2_UP          ///< Second side button released
    };

    Type type;                  ///< Event type identifier
    POINT screenCoords;         ///< Screen coordinates (for mouse events)
    DWORD virtualKeyCode;       ///< Virtual key code (for keyboard events)
    ULONGLONG timestampUs;      ///< Microseconds since the recording started
    DWORD scanCode;             ///< Hardware scan code
    DWORD flags;                ///< Additional event flags
    LONG mouseData;             ///< Wheel delta, in WHEEL_DELTA (120) steps per notch; 0 otherwise

    /** @brief Default constructor initializes all fields to safe defaults */
    InputEvent() : type(Type::MOUSE_MOVE), screenCoords{0, 0},
                   virtualKeyCode(0), timestampUs(0), scanCode(0), flags(0), mouseData(0) {}
};

// ---- .rec file format ----
//
// Every field is written at a fixed width, little-endian, one after another.
//
//   version 2 (current)                 version 1 (unversioned, older builds)
//   "FLOW"                              "FLOW"
//   u64 0xFFFFFFFFFFFFFFFF  marker      u64 event count
//   u32 format version                  28-byte events: type, x, y, virtual key,
//   u64 event count                     timestamp (ms), scan code, flags
//   36-byte events: type, x, y,
//   virtual key, u64 timestamp (us),
//   scan code, flags, i32 mouse data
//
// A version 1 file cannot start with the marker: its count would need more
// bytes than any file can hold. So the marker tells the two apart, old files
// still load, and a version newer than this build knows is refused.

/** @brief Format version written by SaveMacro */
constexpr uint32_t MACRO_FORMAT_VERSION = 2;

/** @brief Bytes per event in a version 1 file */
constexpr size_t MACRO_EVENT_SIZE_V1 = 28;

/** @brief Bytes per event in a version 2 file */
constexpr size_t MACRO_EVENT_SIZE_V2 = 36;

/** @brief What follows "FLOW" in a versioned file, before the version */
constexpr uint64_t MACRO_VERSION_MARKER = 0xFFFFFFFFFFFFFFFFULL;

/** @brief Latest timestamp a file may hold, about 285 years; playback waits up to 100 times it on a signed 64-bit clock */
constexpr uint64_t MACRO_MAX_TIMESTAMP_US = 1ULL << 53;

// ---- trim and timing ----

/**
 * @struct TrimTiming
 * @brief Which part of a recording to keep, and how long its pauses may be
 */
struct TrimTiming {
    ULONGLONG startUs = 0;              ///< Keep events at or after this time
    ULONGLONG endUs = ~0ULL;            ///< Keep events at or before this time
    ULONGLONG maxGapUs = 0;             ///< Shorten longer pauses to this; 0 keeps them
};

/**
 * @brief A recording cut to a span of time, with its long pauses shortened
 * @param events Recorded events in time order
 * @param trim The span to keep and the longest pause
 * @return The kept events, timed from the start of the span: the time from
 *         the span's start to the first event, and every gap after it, is at
 *         most `trim.maxGapUs` when that is set. Empty when the span is empty
 *         or holds no events.
 * @note The result plays the same as that part of the original:
 *       - A cut start adds a move to where the cursor last was, at time 0.
 *       - A key or button held at a cut start is pressed again there, the
 *         presses in the order they were made.
 *       - A press whose release was cut off is released at the end.
 */
std::vector<InputEvent> TrimAndRetime(const std::vector<InputEvent>& events,
                                      const TrimTiming& trim);

/**
 * @brief The span and pause limit the Trim & Timing fields ask for
 * @param startMs, endMs, maxGapMs The text of the three fields, in milliseconds
 * @param trim Set to what the fields ask for when they all read
 * @return false, leaving `trim` alone, when a field holds anything but up to
 *         nine digits with spaces around them. An empty start or pause field
 *         reads as 0, an empty end as the whole recording. The end keeps every
 *         event within the millisecond it names.
 */
bool ReadTrimTiming(const wchar_t* startMs, const wchar_t* endMs, const wchar_t* maxGapMs,
                    TrimTiming& trim);

// ---- HighResTimer ----

/**
 * @class HighResTimer
 * @brief High-precision timer using QueryPerformanceCounter
 * 
 * Provides microsecond-level timing precision for accurate event playback
 * and consistent auto-clicker intervals. Uses busy-waiting for sub-millisecond
 * delays to avoid thread scheduling overhead.
 */
class HighResTimer {
private:
    LARGE_INTEGER frequency;    ///< Performance counter frequency
    LARGE_INTEGER startTime;    ///< Timer start timestamp

public:
    /** @brief Constructor initializes performance counter */
    HighResTimer();

    /**
     * @brief Start the clock at a given counter reading instead of now
     * @param startTicks A QueryPerformanceCounter reading
     */
    explicit HighResTimer(LONGLONG startTicks);

    /**
     * @brief Get elapsed time since timer creation or last reset
     * @return Elapsed microseconds
     */
    LONGLONG GetElapsedMicroseconds();

    /**
     * @brief Elapsed time from the timer's start to a given counter reading
     * @param nowTicks A QueryPerformanceCounter reading
     * @return Elapsed microseconds
     */
    LONGLONG ElapsedMicrosecondsAt(LONGLONG nowTicks) const;

    /** @brief Reset the timer to current time */
    void Reset();

    /**
     * @brief Sleep with microsecond precision using busy-wait
     * @param microseconds Duration to sleep
     * @note Uses CPU cycles - suitable for short, precise delays only
     */
    static void PreciseSleep(DWORD microseconds);

    /**
     * @brief Wait a whole-millisecond duration with low jitter and low CPU.
     * @param milliseconds Duration to wait
     * @note Releases the CPU on a high-resolution waitable timer (Sleep()
     *       before Windows 10 1803) for all but the final ~2ms, then
     *       busy-waits the remainder on the performance counter. Unlike a full
     *       busy-wait this does not peg a CPU core for long intervals, while
     *       still keeping sub-millisecond accuracy for clicker/playback timing.
     */
    static void PreciseDelayMs(DWORD milliseconds, const std::atomic<bool>* cancel = nullptr);

    /**
     * @brief Wait until this timer reads at least the given elapsed time
     * @param targetMicroseconds Point on this timer's clock to wait for
     * @param cancel Optional flag; the wait returns early once it is set
     * @note Measured against the timer's start, not the moment of the call, so
     *       a sequence of waits keeps to one schedule: time spent between waits
     *       is absorbed instead of adding up. A target already passed returns
     *       at once.
     */
    void WaitUntilMicroseconds(LONGLONG targetMicroseconds, const std::atomic<bool>* cancel = nullptr);
};

/**
 * @brief A recorded gap at a playback speed
 * @param gapUs Recorded gap in microseconds
 * @param speed Playback speed multiplier; clamped to the engine's 0.01 floor
 * @return The gap to wait in microseconds, kept fractional so short gaps are
 *         not truncated to zero when the speed does not divide them evenly
 */
double ScaleGapUs(ULONGLONG gapUs, double speed);

/**
 * @brief The playback speed typed into the Speed field
 * @param text The field's text
 * @return The number it starts with, clamped to 0.1 to 100; a decimal comma
 *         reads as a decimal point, and text that is not a number, "nan"
 *         or empty, gives 0.1; the field itself keeps its previous speed
 *         when the text holds no number (see SpeedFieldValue)
 */
double ParseSpeedText(const wchar_t* text);

/**
 * @brief Whole microseconds between two QueryPerformanceCounter readings
 * @param startTicks The earlier reading
 * @param nowTicks The later reading
 * @param frequency Counter frequency from QueryPerformanceFrequency
 * @return Elapsed microseconds, rounded down; 0 if the readings run backwards
 *         or the frequency is not positive
 * @note Splits into whole seconds and remainder, so ticks * 1000000 cannot
 *       overflow however long the machine has been up.
 */
ULONGLONG TicksToUs(LONGLONG startTicks, LONGLONG nowTicks, LONGLONG frequency);

// ---- HumanizationEngine ----

/**
 * @class HumanizationEngine
 * @brief Adds natural variance to timing using Gaussian distribution
 * 
 * Implements a configurable Gaussian (normal) distribution to add
 * realistic human-like variance to input timing. This helps bypass
 * basic pattern-recognition anti-automation systems.
 * 
 * Thread-safe implementation allows concurrent access from multiple threads.
 */
class HumanizationEngine {
private:
    std::mt19937 generator;                         ///< Mersenne Twister PRNG
    std::normal_distribution<double> distribution;   ///< Gaussian distribution
    double bias;                                    ///< Configured mean
    double spread;                                  ///< Configured standard deviation
    std::mutex mtx;                                 ///< Thread safety mutex

public:
    /**
     * @brief Construct humanization engine with Gaussian parameters
     * @param mean Mean of the distribution (bias)
     * @param stddev Standard deviation (spread/randomness)
     */
    HumanizationEngine(double mean = 0.0, double stddev = 2.0);

    /**
     * @brief Add Gaussian-distributed variance to a delay value
     * @param baseDelay Base delay in milliseconds
     * @return Modified delay with added variance (minimum 1ms)
     * @note A standard deviation of zero means "no jitter": the mean is still
     *       applied, but no random draw is taken. std::normal_distribution
     *       requires a positive stddev, so it is not constructed in that case.
     */
    DWORD AddVariance(DWORD baseDelay);

    /**
     * @brief One draw of the configured variance, in milliseconds
     * @return A Gaussian sample, or the bias alone when the spread is not positive
     */
    double NextVariance();

    /**
     * @brief Reconfigure the Gaussian distribution parameters
     * @param mean New mean value
     * @param stddev New standard deviation; zero or negative disables jitter
     */
    void SetDistribution(double mean, double stddev);
};

/**
 * @brief How long playback waits before an event
 * @param gapUs Recorded gap to the previous event in microseconds
 * @param speed Playback speed multiplier
 * @param humanizer Jitter source, or nullptr when humanization is off
 * @return The wait in microseconds. Jitter is added only to a wait of a
 *         millisecond or more after scaling, and never shortens one below a
 *         millisecond: events inside one millisecond are one gesture.
 */
double PlaybackGapUs(ULONGLONG gapUs, double speed, HumanizationEngine* humanizer);

/**
 * @brief What playback hands SendInput for one recorded event
 * @param event The recorded event
 * @param desktop The virtual desktop, in screen pixels
 * @return The input to send. A mouse event goes to its recorded position, so
 *         a click lands where it was recorded wherever the pointer is.
 */
INPUT PlaybackInput(const InputEvent& event, const RECT& desktop);

// ---- auto-clicker options ----

/** @brief The button the auto-clicker presses; the value is what settings store */
enum class ClickButton { Left = 0, Right = 1, Middle = 2 };

/** @brief Where the auto-clicker clicks; the value is what settings store */
enum class ClickTarget { Cursor = 0, Point = 1 };

/** @brief Most clicks per action: a triple click */
constexpr int MAX_CLICK_COUNT = 3;

/** @brief Largest random jitter on the click interval, in milliseconds */
constexpr DWORD MAX_CLICK_JITTER = MAX_CLICK_INTERVAL;

/** @brief Largest click limit; 0 means no limit */
constexpr DWORD MAX_CLICK_LIMIT = 999999;

/**
 * @struct ClickerOptions
 * @brief How the auto-clicker clicks
 *
 * One action is `count` clicks of `button` in quick succession, so a double
 * click reaches the target as a double click. The interval is the wait
 * between actions.
 */
struct ClickerOptions {
    ClickButton button = ClickButton::Left;       ///< Button to press
    int count = 1;                                ///< Clicks per action: 1, 2 or 3
    DWORD intervalMs = DEFAULT_CLICK_INTERVAL;    ///< Wait between actions (ms)
    DWORD jitterMs = 0;                           ///< Random range added to or taken off the wait (ms)
    ClickTarget target = ClickTarget::Cursor;     ///< The cursor, or the fixed point below
    POINT point = {0, 0};                         ///< Screen point for ClickTarget::Point
    DWORD limit = 0;                              ///< Actions before the clicker stops; 0 = until stopped
};

/**
 * @brief The options with every field brought into its range
 * @param options Options as the UI or a settings file gave them
 * @return The same options, each field clamped: interval 1 to 10000 ms,
 *         jitter 0 to 10000 ms, count 1 to 3, limit 0 to 999999. An unknown
 *         button is Left and an unknown target is the cursor.
 */
ClickerOptions ClampClickerOptions(ClickerOptions options);

/**
 * @brief The wait before the next action, with the jitter applied
 * @param intervalMs Configured interval in milliseconds
 * @param jitterMs Largest amount added to or taken off it; 0 for none
 * @param rng Source of the draw, uniform over -jitterMs to +jitterMs
 * @return The interval moved by the draw, never below MIN_CLICK_INTERVAL
 */
DWORD JitteredIntervalMs(DWORD intervalMs, DWORD jitterMs, std::mt19937& rng);

/**
 * @brief Whether a run has done all the actions its limit allows
 * @param done Actions sent so far in this run
 * @param limit The options' limit; 0 means no limit
 */
inline bool ClickLimitReached(DWORD done, DWORD limit) { return limit != 0 && done >= limit; }

// ---- Files ----

/** @brief Fills an open file; the stream's state afterwards tells whether it worked */
using FileWriter = std::function<void(std::ostream&)>;

/**
 * @brief Write a whole file
 * @param path Where the file goes, as a wide path
 * @param write Fills the file
 * @param mode std::ios::binary, or std::ios::out for text with CRLF line ends
 * @return true if all of it reached the file
 */
bool WriteFileWhole(const std::wstring& path, const FileWriter& write,
                    std::ios::openmode mode = std::ios::binary);

// ---- AutoClicker ----

/**
 * @class AutoClicker
 * @brief The clicker thread: when to click, and when to stop
 *
 * What a click does is passed in, so the engine gives it SendInput and a test
 * gives it a counter. Start and Stop may be called from any thread, in any
 * order and any number of times; every run's thread is joined.
 */
class AutoClicker {
public:
    /** @brief Sends one action: the clicks the options ask for */
    using Sender = std::function<void(const ClickerOptions&)>;

    /** @param send Called on the clicker thread for every action */
    explicit AutoClicker(Sender send);

    /** @brief Stops and joins the thread */
    ~AutoClicker();

    AutoClicker(const AutoClicker&) = delete;
    AutoClicker& operator=(const AutoClicker&) = delete;

    /**
     * @brief Start clicking
     * @param options How to click; clamped before use
     * @note Does nothing while a run is active.
     */
    void Start(const ClickerOptions& options);

    /**
     * @brief Stop clicking and wait for the thread to end
     * @note Joins the thread even when it has already ended by itself, so the
     *       next start never meets a finished thread that was never joined.
     */
    void Stop();

    /** @brief True from a start until the thread ends, by a stop or at the limit */
    bool IsActive() const { return running.load(); }

    /** @brief Actions sent since the last start */
    DWORD GetActionsDone() const { return actionsDone.load(); }

    /** @brief Replace the options, also during a run; clamped before use */
    void SetOptions(const ClickerOptions& options);

    /** @brief The current options */
    ClickerOptions GetOptions() const;

    /** @brief Change only the interval, also during a run */
    void SetInterval(DWORD intervalMs);

    /** @brief The current interval in milliseconds */
    DWORD GetInterval() const { return GetOptions().intervalMs; }

private:
    void Run();

    Sender send;                        ///< What one action does
    std::mt19937 rng;                   ///< Jitter draws; used by the thread only
    ClickerOptions options;             ///< Read by the thread before every action
    mutable std::mutex optionsMutex;    ///< Guards options
    std::atomic<bool> running;          ///< True from a start until the thread ends
    std::atomic<bool> stopRequested;    ///< Stop signal for the thread
    std::atomic<DWORD> actionsDone;     ///< Actions sent since the last start
    std::thread worker;                 ///< The clicker thread
    std::mutex lifecycle;               ///< Serialises Start and Stop
};

// ---- FlowEngine ----

/**
 * @class FlowEngine
 * @brief Core automation engine managing hooks, recording, and playback
 * 
 * The FlowEngine class is the central component of the FLOW system. It manages:
 * - Global low-level input hooks for capture
 * - High-speed auto-clicker with configurable intervals
 * - Macro recording with precise timing
 * - Macro playback with microsecond accuracy
 * - Humanization for natural-looking automation
 * 
 * Thread-safe design allows concurrent operation of all subsystems.
 * 
 * @note Requires administrator privileges for global hooks
 * @warning Only one FlowEngine instance should exist per process
 */
class FlowEngine {
    friend struct TestAccess;  // lets the tests mark the engine busy without hooks or real input
private:
    // ===== Static Hook Management =====
    static HHOOK mouseHook;         ///< Global mouse hook handle
    static HHOOK keyboardHook;      ///< Global keyboard hook handle
    static FlowEngine* instance;    ///< Singleton instance pointer

    // ===== Recording System =====
    std::vector<InputEvent> recordedEvents;  ///< Captured event buffer
    std::atomic<bool> isRecording;           ///< Recording active flag
    std::mutex recordMutex;                  ///< Recording buffer protection
    LONGLONG recordingStartTicks;            ///< Performance counter at the recording start
    LONGLONG counterFrequency;               ///< QueryPerformanceFrequency, fixed at boot
    std::atomic<DWORD> controlKeys[4];       ///< FLOW's own hotkeys, never recorded
    unsigned long long changeCount = 0;      ///< Bumped on every change to recordedEvents, under recordMutex
    unsigned long long savedCount = 0;       ///< changeCount when the events were last saved or loaded
    bool skippedPress[5];                    ///< Left/right/middle/X1/X2 press on FLOW left out, so its release is too

    // ===== Auto-Clicker System =====
    AutoClicker clicker;                     ///< Clicker thread, sending real clicks

    // ===== Macro Playback System =====
    std::atomic<bool> isPlaying;             ///< Playback active flag
    std::atomic<bool> shouldStopPlayback;    ///< Stop signal for playback
    std::thread playbackThread;              ///< Playback worker thread
    std::atomic<int> loopCount;              ///< Loop count (-1 = infinite)
    std::atomic<int> currentLoopIteration;   ///< Current loop iteration (for display)
    std::atomic<double> playbackSpeed;       ///< Playback speed multiplier (1.0 = realtime)

    // ===== Humanization =====
    HumanizationEngine humanizer;            ///< Timing variance generator
    std::atomic<bool> humanizationEnabled;   ///< Humanization toggle

    // ===== Private Worker Methods =====
    void PlaybackThreadFunction();
    void SendMouseEvent(DWORD flags, POINT coords);
    void SendKeyboardEvent(WORD vkCode, DWORD scanCode, DWORD flags);
    ULONGLONG RecordingElapsedUs() const;

public:
    // ===== Construction & Destruction =====
    
    /** @brief Constructor initializes all subsystems */
    FlowEngine();
    
    /** @brief Destructor ensures clean shutdown */
    ~FlowEngine();

    // Prevent copying and moving
    FlowEngine(const FlowEngine&) = delete;
    FlowEngine& operator=(const FlowEngine&) = delete;
    FlowEngine(FlowEngine&&) = delete;
    FlowEngine& operator=(FlowEngine&&) = delete;

    // ===== Hook Management =====
    
    /**
     * @brief Install global low-level input hooks
     * @return true if hooks installed successfully, false otherwise
     * @note Requires administrator privileges
     */
    bool InstallHooks();
    
    /**
     * @brief Remove global input hooks
     */
    void UninstallHooks();
    
    /**
     * @brief Static callback for mouse hook
     * @internal Used by Windows hook mechanism
     */
    static LRESULT CALLBACK MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    
    /**
     * @brief Static callback for keyboard hook
     * @internal Used by Windows hook mechanism
     */
    static LRESULT CALLBACK KeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam);

    // ===== Auto-Clicker Control =====
    
    /**
     * @brief Start the auto-clicker
     * @param options How to click; clamped before use
     */
    void StartAutoClicker(const ClickerOptions& options = ClickerOptions());
    
    /**
     * @brief Stop the auto-clicker and wait for its thread to end
     */
    void StopAutoClicker();
    
    /**
     * @brief Check if auto-clicker is currently active
     * @return true if clicking, false otherwise
     */
    bool IsClickerActive() const { return clicker.IsActive(); }

    /**
     * @brief Set the click interval while clicker is running
     * @param intervalMs New interval in milliseconds
     */
    void SetClickInterval(DWORD intervalMs) { clicker.SetInterval(intervalMs); }

    /**
     * @brief Get current click interval
     * @return Click interval in milliseconds
     */
    DWORD GetClickInterval() const { return clicker.GetInterval(); }

    /**
     * @brief Replace the clicker options, also while it is running
     * @param options New options; clamped before use
     */
    void SetClickerOptions(const ClickerOptions& options) { clicker.SetOptions(options); }

    /**
     * @brief Get the current clicker options
     * @return The options, as clamped
     */
    ClickerOptions GetClickerOptions() const { return clicker.GetOptions(); }

    // ===== Recording Control =====
    
    /**
     * @brief Start recording input events
     * @note Clears any existing recording. Does nothing while playing back.
     */
    void StartRecording();
    
    /**
     * @brief Stop recording input events
     */
    void StopRecording();
    
    /**
     * @brief Check if recording is active
     * @return true if recording, false otherwise
     */
    bool IsRecordingActive() const { return isRecording.load(); }
    
    /**
     * @brief Clear all recorded events; does nothing while recording
     */
    void ClearRecording();

    /**
     * @brief Tell the recorder which keys drive FLOW, so they are left out
     * @param record Virtual-key code of the record hotkey
     * @param playback Virtual-key code of the playback hotkey
     * @param clicker Virtual-key code of the auto-clicker hotkey
     * @param stop Virtual-key code of the stop-all hotkey
     * @note Call again whenever the hotkeys change. Replaying one of these keys
     *       would fire the hotkey itself, e.g. the stop key ending a loop.
     */
    void SetControlKeys(DWORD record, DWORD playback, DWORD clicker, DWORD stop);

    bool HasRecordedEvents() const { return !recordedEvents.empty(); }

    /**
     * @brief Whether there are events that changed since they were last saved or loaded
     * @return false when there are no events, or they are as last saved or loaded
     */
    bool HasUnsavedEvents();

    /**
     * @brief Get number of recorded events
     * @return Event count
     */
    size_t GetEventCount() const { return recordedEvents.size(); }

    /**
     * @brief Copy of the recorded events, taken under the recording lock
     * @return Every event in recording order
     */
    std::vector<InputEvent> GetEvents();

    /**
     * @brief Replace the recording with an edited copy of it, such as a trimmed one
     * @param from The recording the copy was made from, as GetEvents returned it
     * @param events The new events in time order
     * @return false, changing nothing, while recording or playing back, or once
     *         the recording is no longer `from`
     */
    bool ReplaceEvents(const std::vector<InputEvent>& from, std::vector<InputEvent> events);

    /**
     * @brief Get the duration of the recorded macro in milliseconds
     * @return Timestamp of the last recorded event (0 if empty)
     */
    DWORD GetDurationMs() const {
        if (recordedEvents.empty()) return 0;
        const ULONGLONG ms = recordedEvents.back().timestampUs / 1000;
        return ms > MAXDWORD ? MAXDWORD : static_cast<DWORD>(ms);
    }

    // ===== Playback Control =====
    
    /**
     * @brief Start macro playback
     * @param loops Number of times to loop (-1 for infinite)
     * @note Does nothing while recording.
     */
    void StartPlayback(int loops = 1);
    
    /**
     * @brief Stop macro playback
     */
    void StopPlayback();
    
    /**
     * @brief Check if playback is active
     * @return true if playing, false otherwise
     */
    bool IsPlaybackActive() const { return isPlaying.load(); }
    
    /**
     * @brief Get current playback loop iteration
     * @return Current loop number (starts at 1)
     */
    int GetCurrentLoop() const { return currentLoopIteration.load(); }

    /**
     * @brief Set the playback speed multiplier
     * @param speed Multiplier (>1 faster, <1 slower); clamped to a sane minimum
     */
    void SetPlaybackSpeed(double speed) { playbackSpeed.store(speed > 0.01 ? speed : 0.01); }

    /**
     * @brief Get the current playback speed multiplier
     * @return Speed multiplier
     */
    double GetPlaybackSpeed() const { return playbackSpeed.load(); }

    // ===== Humanization Control =====
    
    /**
     * @brief Enable or disable humanization
     * @param enable true to enable, false to disable
     */
    void EnableHumanization(bool enable) { humanizationEnabled.store(enable); }
    
    /**
     * @brief Check if humanization is enabled
     * @return true if enabled, false otherwise
     */
    bool IsHumanizationEnabled() const { return humanizationEnabled.load(); }
    
    /**
     * @brief Configure humanization parameters
     * @param mean Mean variance in milliseconds
     * @param stddev Standard deviation in milliseconds
     */
    void ConfigureHumanization(double mean, double stddev) { 
        humanizer.SetDistribution(mean, stddev); 
    }

    // ===== Data Persistence =====
    
    /**
     * @brief Save recorded macro to binary file
     * @param filename Output file path
     * @return true if saved successfully, false otherwise
     */
    bool SaveMacro(const std::wstring& filename);
    
    /**
     * @brief Load macro from binary file
     * @param filename Input file path
     * @return true if loaded successfully, false otherwise, and false,
     *         changing nothing, while recording or playing back
     */
    bool LoadMacro(const std::wstring& filename);

    /** @brief What LoadMacroToPlay made of a file */
    enum class PlayLoad { Loaded, Empty, Invalid };

    /**
     * @brief LoadMacro for a run started from outside FLOW, by --play
     * @param filename Input file path
     * @return Loaded when the file's events replaced the macro. Empty for a
     *         macro without events, Invalid for a file LoadMacro refuses; both
     *         leave the loaded macro as it was.
     */
    PlayLoad LoadMacroToPlay(const std::wstring& filename);

    // ===== Internal Event Handlers =====
    
    /** @internal Process captured mouse event */
    void OnMouseEvent(WPARAM wParam, MSLLHOOKSTRUCT* mouseStruct);
    
    /** @internal Process captured keyboard event */
    void OnKeyboardEvent(WPARAM wParam, KBDLLHOOKSTRUCT* keyStruct);
};

} // namespace flow

#endif // FLOW_ENGINE_H
