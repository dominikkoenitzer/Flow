/**
 * @file test_engine.cpp
 * @brief The engine's control surface and the high-resolution timer.
 *
 * Nothing here starts a thread or installs a hook: these cover the setters that
 * guard their own inputs, and the timing primitives the clicker and playback
 * loops are built on.
 */
#include "doctest.h"

#include "FlowEngine.h"

#include <climits>

using flow::FlowEngine;
using flow::HighResTimer;

TEST_CASE("Playback speed is clamped to a positive minimum") {
    // Playback divides by the speed, so zero or a negative multiplier would
    // produce an infinite or negative delay and hang the playback thread.
    FlowEngine engine;
    CHECK(engine.GetPlaybackSpeed() == doctest::Approx(1.0));

    engine.SetPlaybackSpeed(2.5);
    CHECK(engine.GetPlaybackSpeed() == doctest::Approx(2.5));

    engine.SetPlaybackSpeed(0.0);
    CHECK(engine.GetPlaybackSpeed() == doctest::Approx(0.01));

    engine.SetPlaybackSpeed(-5.0);
    CHECK(engine.GetPlaybackSpeed() == doctest::Approx(0.01));

    engine.SetPlaybackSpeed(0.005);
    CHECK(engine.GetPlaybackSpeed() == doctest::Approx(0.01));

    engine.SetPlaybackSpeed(0.02);  // just above the floor, kept as-is
    CHECK(engine.GetPlaybackSpeed() == doctest::Approx(0.02));
}

TEST_CASE("The click interval round trips") {
    FlowEngine engine;
    CHECK(engine.GetClickInterval() == flow::DEFAULT_CLICK_INTERVAL);

    engine.SetClickInterval(250);
    CHECK(engine.GetClickInterval() == 250);

    engine.SetClickInterval(1);
    CHECK(engine.GetClickInterval() == 1);
}

TEST_CASE("Humanization can be toggled") {
    FlowEngine engine;
    engine.EnableHumanization(false);
    CHECK_FALSE(engine.IsHumanizationEnabled());

    engine.EnableHumanization(true);
    CHECK(engine.IsHumanizationEnabled());
}

TEST_CASE("A zero standard deviation is accepted, not undefined behaviour") {
    // Regression: settings.cfg accepts humanizationStdDev=0 and hands it
    // straight to ConfigureHumanization. std::normal_distribution requires a
    // strictly positive stddev, so this used to be UB (and asserted under
    // libstdc++). It now means "bias only, no random draw".
    FlowEngine engine;
    engine.ConfigureHumanization(0.0, 0.0);
    CHECK(engine.IsHumanizationEnabled());

    engine.ConfigureHumanization(0.0, -1.0);  // negative is treated the same way
    engine.ConfigureHumanization(0.0, 2.0);   // and a normal value still works
}

TEST_CASE("Stopping something that was never started is harmless") {
    // The UI wires Stop All to a single button regardless of what is running.
    FlowEngine engine;
    engine.StopAutoClicker();
    engine.StopPlayback();
    engine.StopRecording();

    CHECK_FALSE(engine.IsClickerActive());
    CHECK_FALSE(engine.IsPlaybackActive());
    CHECK_FALSE(engine.IsRecordingActive());
}

TEST_CASE("HighResTimer measures forward elapsed time") {
    HighResTimer timer;
    const LONGLONG first = timer.GetElapsedMicroseconds();
    CHECK(first >= 0);

    HighResTimer::PreciseDelayMs(5);
    const LONGLONG second = timer.GetElapsedMicroseconds();
    CHECK(second > first);
}

TEST_CASE("Resetting the timer returns it to near zero") {
    HighResTimer timer;
    HighResTimer::PreciseDelayMs(10);
    REQUIRE(timer.GetElapsedMicroseconds() > 1000);

    timer.Reset();
    // Generous bound: this only has to show the reset happened, and a shared CI
    // runner can be descheduled between the reset and the read.
    CHECK(timer.GetElapsedMicroseconds() < 5000);
}

TEST_CASE("PreciseDelayMs waits at least the requested time") {
    // The clicker's interval accuracy depends on this never returning early.
    // Only the lower bound is asserted; the upper bound belongs to the OS
    // scheduler and is not something a test on a shared runner can pin down.
    for (const DWORD requested : {DWORD{1}, DWORD{5}, DWORD{20}}) {
        HighResTimer timer;
        HighResTimer::PreciseDelayMs(requested);
        const LONGLONG elapsedUs = timer.GetElapsedMicroseconds();

        // Allow 1ms of slack for counter granularity at the boundary.
        CHECK(elapsedUs >= static_cast<LONGLONG>(requested) * 1000 - 1000);
    }
}

TEST_CASE("A zero delay returns promptly") {
    HighResTimer timer;
    HighResTimer::PreciseDelayMs(0);
    CHECK(timer.GetElapsedMicroseconds() < 50000);
}

TEST_CASE("A run of short PreciseDelayMs waits ends close to the requested total") {
    // Twenty 5 ms waits: over 300 ms if each one lasts a 15.6 ms system tick, and 5 ms of slack per wait for a busy runner.
    HighResTimer timer;
    for (int i = 0; i < 20; ++i) HighResTimer::PreciseDelayMs(5);
    const LONGLONG elapsedUs = timer.GetElapsedMicroseconds();
    CHECK(elapsedUs >= 100000);
    CHECK(elapsedUs < 200000);
}

TEST_CASE("Performance counter ticks convert to whole microseconds") {
    const LONGLONG freq = 10000000;  // 10 MHz, the usual QPC rate on Windows 10 and later

    CHECK(flow::TicksToUs(0, 0, freq) == 0);
    CHECK(flow::TicksToUs(0, 9, freq) == 0);           // 0.9 us rounds down
    CHECK(flow::TicksToUs(0, 10, freq) == 1);
    CHECK(flow::TicksToUs(0, 10000, freq) == 1000);    // one millisecond
    CHECK(flow::TicksToUs(5, 35005, freq) == 3500);    // only the difference counts
    CHECK(flow::TicksToUs(0, 25 * freq + 1234567, freq) == 25123456);

    // Odd frequencies divide exactly as well, not through a rounded ticks-per-us.
    CHECK(flow::TicksToUs(0, 3579545, 3579545) == 1000000);
    CHECK(flow::TicksToUs(0, 3579545 / 2, 3579545) == 499999);

    // A machine up for a year: ticks * 1000000 would overflow a naive
    // conversion, the split into seconds and remainder does not.
    const LONGLONG yearTicks = 365LL * 24 * 3600 * freq;
    CHECK(flow::TicksToUs(yearTicks, yearTicks + 42 * freq / 1000, freq) == 42000);
    CHECK(flow::TicksToUs(0, yearTicks, freq) == 365ULL * 24 * 3600 * 1000000);
}

TEST_CASE("The timer keeps counting past the point where ticks * 1000000 overflows") {
    // At 10 MHz that point is about 10.7 days on one timer, and playback runs a whole loop on one.
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    HighResTimer timer;
    QueryPerformanceCounter(&now);

    const LONGLONG seconds = LLONG_MAX / 1000000 / freq.QuadPart + 1;
    const LONGLONG elapsed = timer.ElapsedMicrosecondsAt(now.QuadPart + seconds * freq.QuadPart);
    CHECK(elapsed >= seconds * 1000000);
    CHECK(elapsed < (seconds + 1) * 1000000);
}

TEST_CASE("A timer started that long ago reads the right elapsed time now") {
    // GetElapsedMicroseconds is what playback waits on, so it is checked on its own.
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);

    const LONGLONG seconds = LLONG_MAX / 1000000 / freq.QuadPart + 1;
    HighResTimer timer(now.QuadPart - seconds * freq.QuadPart);
    const LONGLONG elapsed = timer.GetElapsedMicroseconds();
    CHECK(elapsed >= seconds * 1000000);
    CHECK(elapsed < (seconds + 1) * 1000000);
}

TEST_CASE("A tick conversion that cannot be trusted returns zero") {
    CHECK(flow::TicksToUs(100, 50, 10000000) == 0);    // readings run backwards
    CHECK(flow::TicksToUs(0, 10000, 0) == 0);          // no frequency
    CHECK(flow::TicksToUs(0, 10000, -1) == 0);
}

TEST_CASE("A scaled gap keeps its fraction of a millisecond") {
    CHECK(flow::ScaleGapUs(10000, 1.0) == doctest::Approx(10000.0));
    CHECK(flow::ScaleGapUs(10000, 2.0) == doctest::Approx(5000.0));
    CHECK(flow::ScaleGapUs(10000, 0.5) == doctest::Approx(20000.0));
    CHECK(flow::ScaleGapUs(1, 3.0) == doctest::Approx(1.0 / 3.0));

    // 1 ms gaps at 1.5x used to truncate to 0 ms each, so a drag played as one
    // jump. They now add up to the time they should take.
    double total = 0.0;
    for (int i = 0; i < 1000; ++i) total += flow::ScaleGapUs(1000, 1.5);
    CHECK(total == doctest::Approx(666666.7).epsilon(0.0001));
}

TEST_CASE("A scaled gap never divides by a zero or negative speed") {
    CHECK(flow::ScaleGapUs(1000, 0.0) == doctest::Approx(100000.0));   // the 0.01 floor
    CHECK(flow::ScaleGapUs(1000, -3.0) == doctest::Approx(100000.0));
}

TEST_CASE("The speed field keeps its value between 0.1 and 100") {
    CHECK(flow::ParseSpeedText(L"2.5") == 2.5);
    CHECK(flow::ParseSpeedText(L"0.05") == 0.1);
    CHECK(flow::ParseSpeedText(L"250") == 100.0);
    CHECK(flow::ParseSpeedText(L"") == 0.1);
    CHECK(flow::ParseSpeedText(L"fast") == 0.1);
}

TEST_CASE("The speed field reads nan and infinity as numbers in range") {
    CHECK(flow::ParseSpeedText(L"nan") == 0.1);
    CHECK(flow::ParseSpeedText(L"-nan") == 0.1);
    CHECK(flow::ParseSpeedText(L"inf") == 100.0);
    CHECK(flow::ParseSpeedText(L"-inf") == 0.1);
}

TEST_CASE("The speed field reads a decimal comma as a decimal point") {
    CHECK(flow::ParseSpeedText(L"0,5") == 0.5);
    CHECK(flow::ParseSpeedText(L"1,5") == 1.5);
    CHECK(flow::ParseSpeedText(L"0,05") == 0.1);
    CHECK(flow::ParseSpeedText(L"250,5") == 100.0);
}

TEST_CASE("NextVariance is the bias alone when the spread is zero") {
    flow::HumanizationEngine humanizer(4.0, 0.0);
    CHECK(humanizer.NextVariance() == doctest::Approx(4.0));
    CHECK(humanizer.AddVariance(10) == 14);
}

TEST_CASE("WaitUntilMicroseconds keeps to one schedule") {
    // Three waits against one clock: each target is measured from the timer's
    // start, so the total is the last target, not the sum of the three.
    HighResTimer timer;
    timer.WaitUntilMicroseconds(4000);
    CHECK(timer.GetElapsedMicroseconds() >= 4000);
    timer.WaitUntilMicroseconds(8000);
    CHECK(timer.GetElapsedMicroseconds() >= 8000);
    timer.WaitUntilMicroseconds(12000);
    CHECK(timer.GetElapsedMicroseconds() >= 12000);
}

TEST_CASE("WaitUntilMicroseconds returns at once for a target already passed") {
    HighResTimer timer;
    HighResTimer::PreciseDelayMs(5);
    HighResTimer check;
    timer.WaitUntilMicroseconds(1000);
    CHECK(check.GetElapsedMicroseconds() < 50000);
}

TEST_CASE("WaitUntilMicroseconds stops waiting when cancelled") {
    std::atomic<bool> cancel{true};
    HighResTimer timer;
    timer.WaitUntilMicroseconds(10 * 1000 * 1000, &cancel);  // ten seconds
    CHECK(timer.GetElapsedMicroseconds() < 1000000);
}

TEST_CASE("A run of short WaitUntilMicroseconds waits ends close to the requested total") {
    // Twenty 5 ms playback gaps, each on its own clock, with the same bound as the PreciseDelayMs run.
    HighResTimer total;
    for (int i = 0; i < 20; ++i) {
        HighResTimer gap;
        gap.WaitUntilMicroseconds(5000);
    }
    const LONGLONG elapsedUs = total.GetElapsedMicroseconds();
    CHECK(elapsedUs >= 100000);
    CHECK(elapsedUs < 200000);
}

TEST_CASE("Playback jitters a wait by the humanization, in milliseconds") {
    flow::HumanizationEngine humanizer(4.0, 0.0);  // no spread: the bias alone, 4 ms
    CHECK(flow::PlaybackGapUs(10000, 1.0, &humanizer) == doctest::Approx(14000.0));
    CHECK(flow::PlaybackGapUs(10000, 2.0, &humanizer) == doctest::Approx(9000.0));  // scaled, then jittered
    CHECK(flow::PlaybackGapUs(10000, 1.0, nullptr) == doctest::Approx(10000.0));   // humanization off
}

TEST_CASE("Playback leaves waits under a millisecond unjittered") {
    // A 1 ms gap at 10x is a 100 us wait. Old builds truncated it to 0 ms and
    // skipped the jitter; pushing it up to a millisecond would slow the macro.
    flow::HumanizationEngine humanizer(4.0, 0.0);
    CHECK(flow::PlaybackGapUs(1000, 10.0, &humanizer) == doctest::Approx(100.0));
    CHECK(flow::PlaybackGapUs(250, 1.0, &humanizer) == doctest::Approx(250.0));
    CHECK(flow::PlaybackGapUs(0, 1.0, &humanizer) == doctest::Approx(0.0));
}

TEST_CASE("Negative jitter never shortens a wait below a millisecond") {
    flow::HumanizationEngine humanizer(-50.0, 0.0);
    CHECK(flow::PlaybackGapUs(2000, 1.0, &humanizer) == doctest::Approx(1000.0));
}

TEST_CASE("Every mouse event plays at its recorded position, not where the pointer is") {
    // Recorded with the pointer resting on a button: the click comes with no move before it.
    using Type = flow::InputEvent::Type;
    const RECT desktop = { -1920, 0, 1920, 1080 };   // a second monitor left of the main one
    flow::InputEvent move;
    move.type = Type::MOUSE_MOVE;
    move.screenCoords = { -300, 400 };
    const INPUT moved = flow::PlaybackInput(move, desktop);

    const Type mouse[] = { Type::MOUSE_LEFT_DOWN, Type::MOUSE_LEFT_UP, Type::MOUSE_RIGHT_DOWN,
                           Type::MOUSE_RIGHT_UP, Type::MOUSE_MIDDLE_DOWN, Type::MOUSE_MIDDLE_UP,
                           Type::MOUSE_X1_DOWN, Type::MOUSE_X1_UP, Type::MOUSE_X2_DOWN,
                           Type::MOUSE_X2_UP, Type::MOUSE_WHEEL, Type::MOUSE_HWHEEL };
    for (Type type : mouse) {
        CAPTURE(static_cast<int>(type));
        flow::InputEvent event = move;
        event.type = type;
        const INPUT input = flow::PlaybackInput(event, desktop);
        const DWORD at = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        CHECK(input.type == INPUT_MOUSE);
        CHECK((input.mi.dwFlags & at) == at);
        CHECK(input.mi.dx == moved.mi.dx);
        CHECK(input.mi.dy == moved.mi.dy);
    }
}

TEST_CASE("A positioned click still presses the recorded button") {
    using Type = flow::InputEvent::Type;
    const RECT desktop = { 0, 0, 1920, 1080 };
    flow::InputEvent event;
    event.screenCoords = { 1919, 1079 };

    event.type = Type::MOUSE_RIGHT_DOWN;
    INPUT input = flow::PlaybackInput(event, desktop);
    CHECK((input.mi.dwFlags & MOUSEEVENTF_RIGHTDOWN) != 0);
    CHECK((input.mi.dwFlags & (MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_RIGHTUP)) == 0);
    CHECK(input.mi.dx == 65535);
    CHECK(input.mi.dy == 65535);

    event.type = Type::MOUSE_X2_UP;
    input = flow::PlaybackInput(event, desktop);
    CHECK((input.mi.dwFlags & MOUSEEVENTF_XUP) != 0);
    CHECK(input.mi.mouseData == XBUTTON2);

    event.type = Type::MOUSE_WHEEL;
    event.mouseData = -WHEEL_DELTA;
    input = flow::PlaybackInput(event, desktop);
    CHECK((input.mi.dwFlags & MOUSEEVENTF_WHEEL) != 0);
    CHECK(static_cast<LONG>(input.mi.mouseData) == -WHEEL_DELTA);
}

TEST_CASE("A key event plays as the same key, with no mouse movement") {
    flow::InputEvent event;
    event.type = flow::InputEvent::Type::KEY_UP;
    event.virtualKeyCode = VK_RCONTROL;
    event.scanCode = 0x1D;
    event.flags = LLKHF_EXTENDED | LLKHF_UP;
    const INPUT input = flow::PlaybackInput(event, RECT{ 0, 0, 1920, 1080 });
    CHECK(input.type == INPUT_KEYBOARD);
    CHECK(input.ki.wVk == VK_RCONTROL);
    CHECK(input.ki.wScan == 0x1D);
    CHECK(input.ki.dwFlags == (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY));
}
