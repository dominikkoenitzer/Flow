/**
 * @file test_macro.cpp
 * @brief Recording capture and the .rec macro file format.
 *
 * OnMouseEvent / OnKeyboardEvent are the hook callbacks' entry points and
 * append straight to the buffer, so recording can be driven from here without
 * installing global hooks (which would need administrator rights).
 *
 * The load tests lean on the fact that a .rec file is user-reachable: it lives
 * wherever the user saved it, and can be truncated by a failed copy or edited
 * by hand. LoadMacro has to reject all of that without crashing.
 */
#include "doctest.h"

#include "AppState.h"
#include "FlowEngine.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using flow::FlowEngine;
using flow::InputEvent;

namespace {

/** A scratch path under the system temp directory. */
std::wstring tempPath(const wchar_t* tag) {
    wchar_t dir[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    REQUIRE(n > 0);
    return std::wstring(dir) + L"flow_test_" + tag + L".rec";
}

/** RAII scratch file: removed however the test exits. */
struct ScratchFile {
    std::wstring path;
    explicit ScratchFile(const wchar_t* tag) : path(tempPath(tag)) { DeleteFileW(path.c_str()); }
    ~ScratchFile() { DeleteFileW(path.c_str()); }
};

/** Feed one mouse event through the hook entry point. */
void pushMouse(FlowEngine& engine, WPARAM message, LONG x, LONG y, DWORD mouseData = 0) {
    MSLLHOOKSTRUCT hook = {};
    hook.pt.x = x;
    hook.pt.y = y;
    hook.mouseData = mouseData;
    engine.OnMouseEvent(message, &hook);
}

/** The hook's mouseData for a wheel delta or side button: the high word. */
DWORD highWord(int value) { return static_cast<DWORD>(static_cast<WORD>(value)) << 16; }

/** Feed one keyboard event through the hook entry point. */
void pushKey(FlowEngine& engine, WPARAM message, DWORD vk) {
    KBDLLHOOKSTRUCT hook = {};
    hook.vkCode = vk;
    hook.scanCode = vk + 100;
    engine.OnKeyboardEvent(message, &hook);
}

/** Record a small, mixed macro. */
void recordSample(FlowEngine& engine) {
    pushMouse(engine, WM_MOUSEMOVE, 100, 200);
    pushMouse(engine, WM_LBUTTONDOWN, 100, 200);
    pushMouse(engine, WM_LBUTTONUP, 100, 200);
    pushKey(engine, WM_KEYDOWN, 'A');
    pushKey(engine, WM_KEYUP, 'A');
    pushMouse(engine, WM_RBUTTONDOWN, -50, 900);  // negative x is valid on a left-hand monitor
    pushMouse(engine, WM_RBUTTONUP, -50, 900);
}

std::vector<char> readAll(const std::wstring& path) {
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void writeBytes(const std::wstring& path, const std::vector<char>& bytes) {
    std::ofstream f(std::filesystem::path(path), std::ios::binary);
    if (!bytes.empty()) f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

/** A valid header carrying the given event count. */
std::vector<char> header(size_t count) {
    std::vector<char> bytes(4 + sizeof(size_t), 0);
    bytes[0] = 'F';
    bytes[1] = 'L';
    bytes[2] = 'O';
    bytes[3] = 'W';
    std::memcpy(bytes.data() + 4, &count, sizeof(count));
    return bytes;
}

/** Append a value's raw little-endian bytes. */
template <typename T>
void append(std::vector<char>& bytes, T value) {
    const char* p = reinterpret_cast<const char*>(&value);
    bytes.insert(bytes.end(), p, p + sizeof(value));
}

/** A version 2 header: magic, marker, version, count. */
std::vector<char> headerV2(uint32_t version, uint64_t count) {
    std::vector<char> bytes = {'F', 'L', 'O', 'W'};
    append<uint64_t>(bytes, flow::MACRO_VERSION_MARKER);
    append<uint32_t>(bytes, version);
    append<uint64_t>(bytes, count);
    return bytes;
}

/** One version 2 event: the 36-byte record SaveMacro writes. */
void appendV2Event(std::vector<char>& bytes, uint32_t type, int32_t x, int32_t y, uint32_t vk,
                   uint64_t timestampUs, uint32_t scan, uint32_t flags, int32_t mouseData) {
    append(bytes, type);
    append(bytes, x);
    append(bytes, y);
    append(bytes, vk);
    append(bytes, timestampUs);
    append(bytes, scan);
    append(bytes, flags);
    append(bytes, mouseData);
}

/** One event as an unversioned build wrote it: the raw 28-byte struct. */
void appendV1Event(std::vector<char>& bytes, uint32_t type, int32_t x, int32_t y,
                   uint32_t vk, uint32_t timestamp, uint32_t scan, uint32_t flags) {
    append(bytes, type);
    append(bytes, x);
    append(bytes, y);
    append(bytes, vk);
    append(bytes, timestamp);
    append(bytes, scan);
    append(bytes, flags);
}

}  // namespace

namespace flow {
/** Sets the busy flags directly; StartRecording would install real hooks. */
struct TestAccess {
    static void setBusy(FlowEngine& engine, bool recording, bool playing) {
        engine.isRecording.store(recording);
        engine.isPlaying.store(playing);
    }
};
}  // namespace flow

TEST_CASE("A fresh engine has nothing recorded") {
    FlowEngine engine;
    CHECK(engine.GetEventCount() == 0);
    CHECK_FALSE(engine.HasRecordedEvents());
    CHECK(engine.GetDurationMs() == 0);
    CHECK_FALSE(engine.IsRecordingActive());
    CHECK_FALSE(engine.IsPlaybackActive());
    CHECK_FALSE(engine.IsClickerActive());
}

TEST_CASE("Mouse and keyboard events are captured") {
    FlowEngine engine;
    recordSample(engine);

    CHECK(engine.GetEventCount() == 7);
    CHECK(engine.HasRecordedEvents());
}

TEST_CASE("Events are stamped finer than the 16 ms system tick") {
    // GetTickCount moves in 10 to 16 ms steps, so events a few milliseconds
    // apart used to share one timestamp. Each gap here has to show up.
    FlowEngine engine;
    pushMouse(engine, WM_MOUSEMOVE, 0, 0);
    for (int i = 1; i <= 4; ++i) {
        flow::HighResTimer::PreciseDelayMs(3);
        pushMouse(engine, WM_MOUSEMOVE, i, i);
    }

    const auto events = engine.GetEvents();
    REQUIRE(events.size() == 5);
    for (size_t i = 1; i < events.size(); ++i) {
        // Lower bound only: a descheduled runner can only make a gap longer.
        // Each stamp is rounded down to the microsecond, hence the 1 us slack.
        CHECK(events[i].timestampUs - events[i - 1].timestampUs >= 2999);
    }
}

TEST_CASE("Timestamps count from the start of the recording") {
    FlowEngine engine;
    flow::HighResTimer::PreciseDelayMs(20);
    pushKey(engine, WM_KEYDOWN, 'A');
    CHECK(engine.GetDurationMs() >= 19);
    CHECK(engine.GetDurationMs() < 60000);  // not the machine's uptime
}

TEST_CASE("Unrecognised window messages are ignored") {
    FlowEngine engine;
    pushKey(engine, WM_CHAR, 'A');                           // not a key up or down
    pushMouse(engine, WM_LBUTTONDBLCLK, 10, 10);             // hooks never send these
    pushMouse(engine, WM_XBUTTONDOWN, 10, 10, highWord(3));  // no such side button

    CHECK(engine.GetEventCount() == 0);
}

TEST_CASE("The wheel is captured with its signed delta") {
    FlowEngine engine;
    pushMouse(engine, WM_MOUSEWHEEL, -300, 400, highWord(WHEEL_DELTA));     // one notch away
    pushMouse(engine, WM_MOUSEWHEEL, -300, 400, highWord(-2 * WHEEL_DELTA)); // two towards
    pushMouse(engine, WM_MOUSEWHEEL, -300, 400, highWord(30));              // a high-resolution step
    pushMouse(engine, WM_MOUSEHWHEEL, -300, 400, highWord(WHEEL_DELTA));    // tilt right
    pushMouse(engine, WM_MOUSEHWHEEL, -300, 400, highWord(-WHEEL_DELTA));   // tilt left

    const auto events = engine.GetEvents();
    REQUIRE(events.size() == 5);
    CHECK(events[0].type == InputEvent::Type::MOUSE_WHEEL);
    CHECK(events[0].mouseData == WHEEL_DELTA);
    CHECK(events[1].type == InputEvent::Type::MOUSE_WHEEL);
    CHECK(events[1].mouseData == -2 * WHEEL_DELTA);
    CHECK(events[2].mouseData == 30);
    CHECK(events[3].type == InputEvent::Type::MOUSE_HWHEEL);
    CHECK(events[3].mouseData == WHEEL_DELTA);
    CHECK(events[4].type == InputEvent::Type::MOUSE_HWHEEL);
    CHECK(events[4].mouseData == -WHEEL_DELTA);
    for (const auto& event : events) {
        CHECK(event.screenCoords.x == -300);
        CHECK(event.screenCoords.y == 400);
    }
}

TEST_CASE("The side buttons are captured as their own presses and releases") {
    FlowEngine engine;
    pushMouse(engine, WM_XBUTTONDOWN, 5, 6, highWord(XBUTTON1));
    pushMouse(engine, WM_XBUTTONUP, 5, 6, highWord(XBUTTON1));
    pushMouse(engine, WM_XBUTTONDOWN, 5, 6, highWord(XBUTTON2));
    pushMouse(engine, WM_XBUTTONUP, 5, 6, highWord(XBUTTON2));

    const auto events = engine.GetEvents();
    REQUIRE(events.size() == 4);
    CHECK(events[0].type == InputEvent::Type::MOUSE_X1_DOWN);
    CHECK(events[1].type == InputEvent::Type::MOUSE_X1_UP);
    CHECK(events[2].type == InputEvent::Type::MOUSE_X2_DOWN);
    CHECK(events[3].type == InputEvent::Type::MOUSE_X2_UP);
    for (const auto& event : events) {
        CHECK(event.mouseData == 0);  // the button is in the type, not the data
    }
}

TEST_CASE("Wheel and side-button events survive a save and load") {
    ScratchFile file(L"wheel_roundtrip");
    FlowEngine saver;
    pushMouse(saver, WM_MOUSEWHEEL, 1, 2, highWord(-WHEEL_DELTA));
    pushMouse(saver, WM_MOUSEHWHEEL, 1, 2, highWord(45));
    pushMouse(saver, WM_XBUTTONDOWN, 1, 2, highWord(XBUTTON2));
    pushMouse(saver, WM_XBUTTONUP, 1, 2, highWord(XBUTTON2));
    REQUIRE(saver.SaveMacro(file.path));

    FlowEngine loader;
    REQUIRE(loader.LoadMacro(file.path));
    const auto events = loader.GetEvents();
    REQUIRE(events.size() == 4);
    CHECK(events[0].type == InputEvent::Type::MOUSE_WHEEL);
    CHECK(events[0].mouseData == -WHEEL_DELTA);
    CHECK(events[1].type == InputEvent::Type::MOUSE_HWHEEL);
    CHECK(events[1].mouseData == 45);
    CHECK(events[2].type == InputEvent::Type::MOUSE_X2_DOWN);
    CHECK(events[3].type == InputEvent::Type::MOUSE_X2_UP);
}

TEST_CASE("An unversioned file cannot hold a wheel event") {
    // Version 1 builds had no wheel type, so a type number past KEY_UP in an
    // old file is corruption, not a wheel.
    ScratchFile file(L"legacy_wheel");
    auto bytes = header(1);
    appendV1Event(bytes, static_cast<uint32_t>(InputEvent::Type::MOUSE_WHEEL), 0, 0, 0, 0, 0, 0);
    writeBytes(file.path, bytes);

    FlowEngine engine;
    CHECK_FALSE(engine.LoadMacro(file.path));
}

TEST_CASE("A version 2 file with a type past the last known one is rejected") {
    ScratchFile file(L"v2_bad_type");
    auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 1);
    appendV2Event(bytes, static_cast<uint32_t>(InputEvent::Type::MOUSE_X2_UP) + 1, 0, 0, 0, 0, 0, 0, 0);
    writeBytes(file.path, bytes);

    FlowEngine engine;
    CHECK_FALSE(engine.LoadMacro(file.path));
}

TEST_CASE("A key event with a key code past 255 is rejected") {
    // Playback sends the code as a 16-bit key and tracks held keys only below
    // 256, so such a key could stay down after a stop.
    const uint32_t keyDown = static_cast<uint32_t>(InputEvent::Type::KEY_DOWN);
    const uint32_t keyUp = static_cast<uint32_t>(InputEvent::Type::KEY_UP);
    FlowEngine engine;

    ScratchFile lastKey(L"vk_255");
    auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 2);
    appendV2Event(bytes, keyDown, 0, 0, 255, 0, 0, 0, 0);
    appendV2Event(bytes, keyUp, 0, 0, 255, 10, 0, 0, 0);
    writeBytes(lastKey.path, bytes);
    CHECK(engine.LoadMacro(lastKey.path));

    ScratchFile down(L"vk_256_down");
    bytes = headerV2(flow::MACRO_FORMAT_VERSION, 1);
    appendV2Event(bytes, keyDown, 0, 0, 256, 0, 0, 0, 0);
    writeBytes(down.path, bytes);
    CHECK_FALSE(engine.LoadMacro(down.path));

    ScratchFile up(L"vk_max_up");
    bytes = headerV2(flow::MACRO_FORMAT_VERSION, 1);
    appendV2Event(bytes, keyUp, 0, 0, 0xFFFFFFFFu, 0, 0, 0, 0);
    writeBytes(up.path, bytes);
    CHECK_FALSE(engine.LoadMacro(up.path));

    ScratchFile legacy(L"vk_256_legacy");
    bytes = header(1);
    appendV1Event(bytes, keyDown, 0, 0, 256, 0, 0, 0);
    writeBytes(legacy.path, bytes);
    CHECK_FALSE(engine.LoadMacro(legacy.path));
}

TEST_CASE("A timestamp playback cannot wait for is rejected") {
    // At the slowest speed playback waits 100 times a timestamp, on a signed
    // 64-bit clock. 2^53 microseconds, about 285 years, is the most a file holds.
    const uint64_t most = 1ULL << 53;
    FlowEngine engine;

    ScratchFile longest(L"ts_most");
    auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 2);
    appendV2Event(bytes, 0, 0, 0, 0, 0, 0, 0, 0);
    appendV2Event(bytes, 0, 0, 0, 0, most, 0, 0, 0);
    writeBytes(longest.path, bytes);
    CHECK(engine.LoadMacro(longest.path));

    for (const uint64_t past : {most + 1, 1ULL << 63, ~0ULL}) {
        CAPTURE(past);
        ScratchFile file(L"ts_past");
        bytes = headerV2(flow::MACRO_FORMAT_VERSION, 2);
        appendV2Event(bytes, 0, 0, 0, 0, 0, 0, 0, 0);
        appendV2Event(bytes, 0, 0, 0, 0, past, 0, 0, 0);
        writeBytes(file.path, bytes);
        CHECK_FALSE(engine.LoadMacro(file.path));
    }
}

TEST_CASE("The control hotkeys are filtered out of a recording") {
    // Record F8, play F9, clicker F6, stop Pause by default. Capturing those
    // would replay them and stop or restart the macro partway through.
    FlowEngine engine;
    pushKey(engine, WM_KEYDOWN, VK_F6);
    pushKey(engine, WM_KEYDOWN, VK_F8);
    pushKey(engine, WM_KEYDOWN, VK_F9);
    pushKey(engine, WM_KEYDOWN, VK_PAUSE);
    CHECK(engine.GetEventCount() == 0);

    pushKey(engine, WM_KEYDOWN, VK_F7);  // not a control key
    pushKey(engine, WM_KEYDOWN, 'P');    // the old playback key, a plain letter now
    CHECK(engine.GetEventCount() == 2);
}

TEST_CASE("The filter follows the hotkeys the user set") {
    FlowEngine engine;
    engine.SetControlKeys(VK_F2, VK_F3, VK_F4, VK_F5);
    pushKey(engine, WM_KEYDOWN, VK_F2);
    pushKey(engine, WM_KEYDOWN, VK_F5);
    CHECK(engine.GetEventCount() == 0);

    pushKey(engine, WM_KEYDOWN, VK_F8);  // a default no longer in use
    CHECK(engine.GetEventCount() == 1);
}

TEST_CASE("ClearRecording empties the buffer") {
    FlowEngine engine;
    recordSample(engine);
    REQUIRE(engine.GetEventCount() == 7);

    engine.ClearRecording();
    CHECK(engine.GetEventCount() == 0);
    CHECK_FALSE(engine.HasRecordedEvents());
    CHECK(engine.GetDurationMs() == 0);
}

TEST_CASE("ClearRecording during a recording keeps the events and their start") {
    FlowEngine engine;
    flow::TestAccess::setBusy(engine, true, false);
    pushMouse(engine, WM_LBUTTONDOWN, 1, 1);
    Sleep(200);
    engine.ClearRecording();
    pushMouse(engine, WM_LBUTTONUP, 1, 1);

    // A clear here made the next event the first one, stamped 200 ms after the start.
    const auto events = engine.GetEvents();
    REQUIRE_FALSE(events.empty());
    CHECK(events.front().timestampUs < 200000);
    CHECK(events.size() == 2);

    flow::TestAccess::setBusy(engine, false, false);
    engine.ClearRecording();
    CHECK(engine.GetEventCount() == 0);
}

TEST_CASE("Record during a run keeps the macro and does not start") {
    FlowEngine engine;
    for (int i = 0; i < 10; ++i) pushMouse(engine, WM_MOUSEMOVE, i, i);
    flow::TestAccess::setBusy(engine, false, true);

    // The run plays from its own copy, so a clear here lost the only one in memory.
    engine.StartRecording();
    CHECK_FALSE(engine.IsRecordingActive());
    CHECK(engine.GetEventCount() == 10);

    flow::ui::AppState app;
    app.engine = &engine;
    CHECK_FALSE(flow::ui::RecordMayStart(app));

    engine.StopRecording();
    flow::TestAccess::setBusy(engine, false, false);
    CHECK(flow::ui::RecordMayStart(app));
    CHECK(engine.GetEventCount() == 10);
}

TEST_CASE("Play during a recording does not start and leaves the recording alone") {
    FlowEngine engine;
    flow::TestAccess::setBusy(engine, true, false);
    pushMouse(engine, WM_LBUTTONDOWN, 1, 1);
    pushMouse(engine, WM_LBUTTONUP, 1, 1);

    // A run here sent the clicks again while the hooks still took input down.
    engine.StartPlayback(3);
    CHECK_FALSE(engine.IsPlaybackActive());
    engine.StopPlayback();
    CHECK(engine.GetEventCount() == 2);

    flow::ui::AppState app;
    app.engine = &engine;
    CHECK_FALSE(flow::ui::PlayMayStart(app));

    flow::TestAccess::setBusy(engine, false, false);
    CHECK(flow::ui::PlayMayStart(app));
    CHECK(engine.GetEventCount() == 2);
}

TEST_CASE("A stop during a pause sends nothing more") {
    FlowEngine engine;
    flow::InputEvent move;
    move.type = flow::InputEvent::Type::MOUSE_MOVE;
    move.screenCoords = {3, 7};
    move.timestampUs = 5000000;   // five seconds in
    REQUIRE(engine.ReplaceEvents(engine.GetEvents(), {move}));

    engine.StartPlayback(1);
    flow::HighResTimer::PreciseDelayMs(100);
    engine.StopPlayback();
    CHECK_FALSE(engine.IsPlaybackActive());

    // The stop came during the pause, so the move after it was never asked for; without an input desktop the cursor cannot be read.
    POINT at = {};
    if (GetCursorPos(&at)) CHECK_FALSE((std::abs(at.x - 3) <= 1 && std::abs(at.y - 7) <= 1));
}

TEST_CASE("A recording is unsaved from its first event until it is saved or loaded") {
    ScratchFile file(L"unsaved_track");
    FlowEngine engine;
    CHECK_FALSE(engine.HasUnsavedEvents());

    recordSample(engine);
    CHECK(engine.HasUnsavedEvents());

    // A save that fails keeps it unsaved; one that works marks it saved.
    CHECK_FALSE(engine.SaveMacro(tempPath(L"no_such_folder") + L"/macro.rec"));
    CHECK(engine.HasUnsavedEvents());
    REQUIRE(engine.SaveMacro(file.path));
    CHECK_FALSE(engine.HasUnsavedEvents());

    // One more event after the save is a change again.
    pushKey(engine, WM_KEYDOWN, 'B');
    CHECK(engine.HasUnsavedEvents());

    // Loading the file puts the saved events back, so nothing is unsaved.
    REQUIRE(engine.LoadMacro(file.path));
    CHECK_FALSE(engine.HasUnsavedEvents());

    // A file that does not load leaves the state as it was.
    pushKey(engine, WM_KEYUP, 'B');
    CHECK_FALSE(engine.LoadMacro(tempPath(L"does_not_exist")));
    CHECK(engine.HasUnsavedEvents());

    // A cleared recording has nothing left to lose.
    engine.ClearRecording();
    CHECK_FALSE(engine.HasUnsavedEvents());
}

TEST_CASE("A trim of a saved recording is unsaved until saved again") {
    ScratchFile file(L"unsaved_trim");
    FlowEngine engine;
    recordSample(engine);
    REQUIRE(engine.SaveMacro(file.path));
    REQUIRE_FALSE(engine.HasUnsavedEvents());

    const auto opened = engine.GetEvents();
    const std::vector<InputEvent> trimmed(opened.begin() + 1, opened.end());
    REQUIRE(engine.ReplaceEvents(opened, trimmed));
    CHECK(engine.HasUnsavedEvents());

    // A trim refused because the recording changed leaves the state alone.
    REQUIRE(engine.SaveMacro(file.path));
    CHECK_FALSE(engine.ReplaceEvents(opened, trimmed));
    CHECK_FALSE(engine.HasUnsavedEvents());
}

TEST_CASE("A macro handed over by --play is saved as loaded") {
    ScratchFile file(L"unsaved_play");
    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine player;
    pushKey(player, WM_KEYDOWN, 'C');
    REQUIRE(player.HasUnsavedEvents());
    REQUIRE(player.LoadMacroToPlay(file.path) == FlowEngine::PlayLoad::Loaded);
    CHECK_FALSE(player.HasUnsavedEvents());
}

TEST_CASE("A macro survives a save and load round trip byte for byte") {
    ScratchFile first(L"roundtrip_a");
    ScratchFile second(L"roundtrip_b");

    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(first.path));

    FlowEngine loader;
    REQUIRE(loader.LoadMacro(first.path));
    CHECK(loader.GetEventCount() == recorder.GetEventCount());
    CHECK(loader.GetDurationMs() == recorder.GetDurationMs());

    // Re-saving what was loaded must reproduce the original file exactly. That
    // covers every field of every event, including those with no accessor.
    REQUIRE(loader.SaveMacro(second.path));
    CHECK(readAll(first.path) == readAll(second.path));
}

TEST_CASE("Loading replaces whatever was already recorded") {
    ScratchFile file(L"replace");

    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine loader;
    pushMouse(loader, WM_LBUTTONDOWN, 1, 1);
    pushMouse(loader, WM_LBUTTONUP, 1, 1);
    REQUIRE(loader.GetEventCount() == 2);

    REQUIRE(loader.LoadMacro(file.path));
    CHECK(loader.GetEventCount() == 7);  // not 9: the earlier events are gone
}

TEST_CASE("LoadMacro refuses a file while recording or playing and keeps the macro") {
    ScratchFile file(L"busy");
    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine engine;
    pushMouse(engine, WM_LBUTTONDOWN, 1, 1);
    pushMouse(engine, WM_LBUTTONUP, 1, 1);

    SUBCASE("recording") { flow::TestAccess::setBusy(engine, true, false); }
    SUBCASE("playing") { flow::TestAccess::setBusy(engine, false, true); }

    CHECK_FALSE(engine.LoadMacro(file.path));
    CHECK(engine.GetEventCount() == 2);

    flow::TestAccess::setBusy(engine, false, false);
    CHECK(engine.LoadMacro(file.path));
    CHECK(engine.GetEventCount() == 7);
}

TEST_CASE("Open and a dropped file say why a recording or a run keeps the file from loading") {
    FlowEngine engine;
    flow::ui::AppState app;
    app.engine = &engine;
    CHECK(flow::ui::MacroFileRefusal(app) == nullptr);

    SUBCASE("a run the window started") { app.isPlaying = true; }
    SUBCASE("a recording the window started") { app.isRecording = true; }
    SUBCASE("a run in the engine") { flow::TestAccess::setBusy(engine, false, true); }
    SUBCASE("a recording in the engine") { flow::TestAccess::setBusy(engine, true, false); }

    const wchar_t* refusal = flow::ui::MacroFileRefusal(app);
    REQUIRE(refusal != nullptr);
    CHECK(std::wstring(refusal) == L"Stop recording and playback first, then open the file.");

    app.isPlaying = app.isRecording = false;
    flow::TestAccess::setBusy(engine, false, false);
    CHECK(flow::ui::MacroFileRefusal(app) == nullptr);
}

TEST_CASE("Clear Recording says why a recording or a run keeps the macro") {
    FlowEngine engine;
    flow::ui::AppState app;
    app.engine = &engine;
    app.isClicking = true;
    CHECK(flow::ui::ClearRefusal(app) == nullptr);

    SUBCASE("a run") { app.isPlaying = true; }
    SUBCASE("a recording") { app.isRecording = true; }
    const wchar_t* refusal = flow::ui::ClearRefusal(app);
    REQUIRE(refusal != nullptr);
    CHECK(std::wstring(refusal) == L"Stop recording and playback first, then clear the recording.");
}

TEST_CASE("The auto-clicker does not keep a file from loading") {
    FlowEngine engine;
    flow::ui::AppState app;
    app.engine = &engine;
    app.isClicking = true;
    CHECK(flow::ui::MacroFileRefusal(app) == nullptr);
}

TEST_CASE("A start names the last macro when Reopen Last Macro on Launch cannot load it") {
    ScratchFile gone(L"reopen_gone");          // renamed or moved: nothing at that path
    ScratchFile damaged(L"reopen_damaged");
    writeBytes(damaged.path, {'F', 'L', 'O'});

    FlowEngine engine;
    flow::ui::AppState app;
    app.engine = &engine;
    app.reopenLastMacro = true;
    SUBCASE("renamed or moved") { app.lastMacroPath = gone.path; }
    SUBCASE("damaged") { app.lastMacroPath = damaged.path; }

    const bool loaded = engine.LoadMacro(app.lastMacroPath);
    CHECK(flow::ui::ReopenFailure(app, loaded) == L"The last macro could not be opened:\n" + app.lastMacroPath);
    CHECK(engine.GetEventCount() == 0);
}

TEST_CASE("A start says nothing when the last macro loads or there is none to reopen") {
    ScratchFile file(L"reopen_ok");
    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine engine;
    flow::ui::AppState app;
    app.engine = &engine;
    app.reopenLastMacro = true;
    app.lastMacroPath = file.path;
    CHECK(flow::ui::ReopenFailure(app, engine.LoadMacro(app.lastMacroPath)).empty());
    CHECK(engine.GetEventCount() == 7);

    app.reopenLastMacro = false;
    CHECK(flow::ui::ReopenFailure(app, false).empty());
    app.reopenLastMacro = true;
    app.lastMacroPath.clear();
    CHECK(flow::ui::ReopenFailure(app, false).empty());
}

TEST_CASE("An empty macro round trips") {
    ScratchFile file(L"empty");

    FlowEngine saver;
    REQUIRE(saver.SaveMacro(file.path));

    FlowEngine loader;
    pushMouse(loader, WM_LBUTTONDOWN, 1, 1);
    REQUIRE(loader.LoadMacro(file.path));
    CHECK(loader.GetEventCount() == 0);
}

/** Files in the temp folder whose names start with the scratch path's name. */
size_t filesBeside(const std::wstring& path) {
    const std::filesystem::path p(path);
    const std::wstring stem = p.filename().wstring();
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(p.parent_path()))
        if (entry.path().filename().wstring().rfind(stem, 0) == 0) ++count;
    return count;
}

TEST_CASE("A write that fails part way leaves the old file as it was") {
    ScratchFile file(L"failed_write");
    const std::vector<char> old = {'o', 'l', 'd', ' ', 'm', 'a', 'c', 'r', 'o'};
    writeBytes(file.path, old);

    const bool saved = flow::WriteFileWhole(file.path, [](std::ostream& out) {
        out.write("new", 3);
        out.setstate(std::ios::badbit);  // as a full disk or a removed drive does
    });

    CHECK_FALSE(saved);
    CHECK(readAll(file.path) == old);
    CHECK(filesBeside(file.path) == 1);
}

TEST_CASE("Saving over a macro replaces it whole and leaves nothing beside it") {
    ScratchFile file(L"overwrite");
    writeBytes(file.path, std::vector<char>(4096, 'x'));

    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine loader;
    REQUIRE(loader.LoadMacro(file.path));
    CHECK(loader.GetEventCount() == 7);
    CHECK(readAll(file.path).size() == 4 + 8 + 4 + 8 + 7 * flow::MACRO_EVENT_SIZE_V2);
    CHECK(filesBeside(file.path) == 1);
}

TEST_CASE("Saving over a macro whose name is outside the ANSI code page") {
    ScratchFile file(L"\u0416\u03A9\u4E2D");
    writeBytes(file.path, {'o', 'l', 'd'});
    REQUIRE(readAll(file.path).size() == 3);

    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine loader;
    REQUIRE(loader.LoadMacro(file.path));
    CHECK(loader.GetEventCount() == 7);
}

TEST_CASE("--play refuses a macro without events and keeps the loaded one") {
    ScratchFile file(L"empty_play");
    FlowEngine saver;
    REQUIRE(saver.SaveMacro(file.path));

    FlowEngine player;
    pushMouse(player, WM_LBUTTONDOWN, 1, 1);
    pushMouse(player, WM_LBUTTONUP, 1, 1);
    CHECK(player.LoadMacroToPlay(file.path) == FlowEngine::PlayLoad::Empty);
    CHECK(player.GetEventCount() == 2);
}

TEST_CASE("--play refuses a file that is not a macro and keeps the loaded one") {
    FlowEngine player;
    pushMouse(player, WM_LBUTTONDOWN, 1, 1);
    CHECK(player.LoadMacroToPlay(tempPath(L"does_not_exist")) == FlowEngine::PlayLoad::Invalid);
    CHECK(player.GetEventCount() == 1);
}

TEST_CASE("--play loads a macro with events") {
    ScratchFile file(L"play");
    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(file.path));

    FlowEngine player;
    pushMouse(player, WM_LBUTTONDOWN, 1, 1);
    CHECK(player.LoadMacroToPlay(file.path) == FlowEngine::PlayLoad::Loaded);
    CHECK(player.GetEventCount() == 7);
}

TEST_CASE("LoadMacro rejects a file that is not a macro") {
    FlowEngine engine;

    SUBCASE("missing file") {
        CHECK_FALSE(engine.LoadMacro(tempPath(L"does_not_exist")));
    }

    SUBCASE("empty file") {
        ScratchFile file(L"zero");
        writeBytes(file.path, {});
        CHECK_FALSE(engine.LoadMacro(file.path));
    }

    SUBCASE("wrong magic") {
        ScratchFile file(L"magic");
        auto bytes = header(0);
        bytes[0] = 'N';
        bytes[1] = 'O';
        bytes[2] = 'P';
        bytes[3] = 'E';
        writeBytes(file.path, bytes);
        CHECK_FALSE(engine.LoadMacro(file.path));
    }

    SUBCASE("header truncated mid-count") {
        ScratchFile file(L"short_header");
        writeBytes(file.path, {'F', 'L', 'O', 'W', 0, 0});
        CHECK_FALSE(engine.LoadMacro(file.path));
    }

    CHECK(engine.GetEventCount() == 0);
}

TEST_CASE("LoadMacro rejects a count the payload cannot hold") {
    // The guard that matters most: a corrupt or hostile count would otherwise
    // reach reserve() and attempt a multi-gigabyte allocation.
    ScratchFile file(L"absurd_count");
    writeBytes(file.path, header(static_cast<size_t>(1) << 40));

    FlowEngine engine;
    CHECK_FALSE(engine.LoadMacro(file.path));
    CHECK(engine.GetEventCount() == 0);
}

TEST_CASE("LoadMacro rejects a truncated payload") {
    ScratchFile good(L"truncate_src");
    ScratchFile bad(L"truncate_dst");

    FlowEngine recorder;
    recordSample(recorder);
    REQUIRE(recorder.SaveMacro(good.path));

    // Chop the final event in half: the count still says 7, the bytes say 6.5.
    auto bytes = readAll(good.path);
    REQUIRE(bytes.size() > flow::MACRO_EVENT_SIZE_V2);
    bytes.resize(bytes.size() - flow::MACRO_EVENT_SIZE_V2 / 2);
    writeBytes(bad.path, bytes);

    FlowEngine engine;
    CHECK_FALSE(engine.LoadMacro(bad.path));
    CHECK(engine.GetEventCount() == 0);  // no partial load left behind
}

TEST_CASE("A failed load leaves the macro already loaded in place") {
    ScratchFile file(L"keep_on_fail");
    auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 2);
    appendV2Event(bytes, 0, 1, 1, 0, 5000, 0, 0, 0);
    appendV2Event(bytes, 0, 2, 2, 0, 3000, 0, 0, 0);  // runs backwards: 5 ms then 3 ms
    writeBytes(file.path, bytes);

    FlowEngine engine;
    recordSample(engine);
    CHECK_FALSE(engine.LoadMacro(file.path));
    CHECK(engine.GetEventCount() == 7);
}

TEST_CASE("A saved macro starts with the format version") {
    ScratchFile file(L"version_header");
    FlowEngine engine;
    recordSample(engine);
    REQUIRE(engine.SaveMacro(file.path));

    const auto bytes = readAll(file.path);
    const auto expected = headerV2(flow::MACRO_FORMAT_VERSION, 7);
    REQUIRE(bytes.size() == expected.size() + 7 * flow::MACRO_EVENT_SIZE_V2);
    CHECK(std::equal(expected.begin(), expected.end(), bytes.begin()));
}

TEST_CASE("A version 2 file keeps every field of every event") {
    ScratchFile file(L"v2_fields");
    FlowEngine saver;
    pushMouse(saver, WM_MOUSEMOVE, -1920, 1079);
    pushKey(saver, WM_SYSKEYDOWN, VK_MENU);
    REQUIRE(saver.SaveMacro(file.path));

    FlowEngine loader;
    REQUIRE(loader.LoadMacro(file.path));
    const auto a = saver.GetEvents();
    const auto b = loader.GetEvents();
    REQUIRE(a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].type == b[i].type);
        CHECK(a[i].screenCoords.x == b[i].screenCoords.x);
        CHECK(a[i].screenCoords.y == b[i].screenCoords.y);
        CHECK(a[i].virtualKeyCode == b[i].virtualKeyCode);
        CHECK(a[i].timestampUs == b[i].timestampUs);
        CHECK(a[i].scanCode == b[i].scanCode);
        CHECK(a[i].flags == b[i].flags);
        CHECK(a[i].mouseData == b[i].mouseData);
    }
}

TEST_CASE("A version 2 file keeps time below a millisecond") {
    ScratchFile file(L"v2_micro");
    auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 3);
    appendV2Event(bytes, 0, 0, 0, 0, 0, 0, 0, 0);
    appendV2Event(bytes, 0, 1, 0, 0, 250, 0, 0, 0);     // a quarter millisecond later
    appendV2Event(bytes, 0, 2, 0, 0, 1750, 0, 0, 0);
    writeBytes(file.path, bytes);

    FlowEngine engine;
    REQUIRE(engine.LoadMacro(file.path));
    const auto events = engine.GetEvents();
    REQUIRE(events.size() == 3);
    CHECK(events[1].timestampUs == 250);
    CHECK(events[2].timestampUs == 1750);
    CHECK(engine.GetDurationMs() == 1);  // whole milliseconds for the display
}

TEST_CASE("An unversioned file from an older build still loads") {
    // Byte for byte what the old SaveMacro wrote: magic, a 64-bit count, then
    // each InputEvent struct raw, 28 bytes, with no version anywhere.
    ScratchFile file(L"legacy");
    auto bytes = header(3);
    appendV1Event(bytes, 0, -50, 900, 0, 0, 0, 0);          // MOUSE_MOVE
    appendV1Event(bytes, 1, -50, 900, 0, 16, 0, 0);         // MOUSE_LEFT_DOWN
    appendV1Event(bytes, 7, 0, 0, 'A', 31, 30, 0x10);       // KEY_DOWN
    REQUIRE(bytes.size() == 12 + 3 * flow::MACRO_EVENT_SIZE_V1);
    writeBytes(file.path, bytes);

    FlowEngine engine;
    REQUIRE(engine.LoadMacro(file.path));
    const auto events = engine.GetEvents();
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == InputEvent::Type::MOUSE_MOVE);
    CHECK(events[0].screenCoords.x == -50);
    CHECK(events[0].screenCoords.y == 900);
    CHECK(events[1].type == InputEvent::Type::MOUSE_LEFT_DOWN);
    CHECK(events[1].timestampUs == 16000);  // whole ms then, microseconds now
    CHECK(events[2].type == InputEvent::Type::KEY_DOWN);
    CHECK(events[2].virtualKeyCode == 'A');
    CHECK(events[2].scanCode == 30);
    CHECK(events[2].flags == 0x10);
    CHECK(events[2].mouseData == 0);
    CHECK(engine.GetDurationMs() == 31);

    // Saving it again upgrades it to the current version.
    ScratchFile upgraded(L"legacy_upgraded");
    REQUIRE(engine.SaveMacro(upgraded.path));
    FlowEngine reloaded;
    REQUIRE(reloaded.LoadMacro(upgraded.path));
    CHECK(reloaded.GetEventCount() == 3);
    CHECK(readAll(upgraded.path).size() == headerV2(2, 3).size() + 3 * flow::MACRO_EVENT_SIZE_V2);
}

TEST_CASE("An unversioned file with an event type it never had is rejected") {
    ScratchFile file(L"legacy_bad_type");
    auto bytes = header(1);
    appendV1Event(bytes, 99, 0, 0, 0, 0, 0, 0);
    writeBytes(file.path, bytes);

    FlowEngine engine;
    CHECK_FALSE(engine.LoadMacro(file.path));
}

TEST_CASE("A format version newer than this build is refused cleanly") {
    ScratchFile file(L"future");
    auto bytes = headerV2(flow::MACRO_FORMAT_VERSION + 1, 1);
    bytes.resize(bytes.size() + 64, 0);  // an event of some future size
    writeBytes(file.path, bytes);

    FlowEngine engine;
    recordSample(engine);
    CHECK_FALSE(engine.LoadMacro(file.path));
    CHECK(engine.GetEventCount() == 7);  // what was loaded before is untouched
}

TEST_CASE("A versioned header that is cut short or claims version 0 or 1 is refused") {
    FlowEngine engine;

    SUBCASE("marker without a version") {
        ScratchFile file(L"cut_version");
        auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 0);
        bytes.resize(4 + 8 + 2);
        writeBytes(file.path, bytes);
        CHECK_FALSE(engine.LoadMacro(file.path));
    }

    SUBCASE("version without a count") {
        ScratchFile file(L"cut_count");
        auto bytes = headerV2(flow::MACRO_FORMAT_VERSION, 0);
        bytes.resize(4 + 8 + 4 + 3);
        writeBytes(file.path, bytes);
        CHECK_FALSE(engine.LoadMacro(file.path));
    }

    SUBCASE("explicit old versions") {
        for (uint32_t version : {0u, 1u}) {
            ScratchFile file(L"old_explicit");
            writeBytes(file.path, headerV2(version, 0));
            CHECK_FALSE(engine.LoadMacro(file.path));
        }
    }

    SUBCASE("absurd count") {
        ScratchFile file(L"v2_absurd");
        writeBytes(file.path, headerV2(flow::MACRO_FORMAT_VERSION, static_cast<uint64_t>(1) << 40));
        CHECK_FALSE(engine.LoadMacro(file.path));
    }

    CHECK(engine.GetEventCount() == 0);
}

TEST_CASE("SaveMacro reports failure on an unwritable path") {
    FlowEngine engine;
    recordSample(engine);
    CHECK_FALSE(engine.SaveMacro(L"Z:\\no_such_drive\\macro.rec"));
}
