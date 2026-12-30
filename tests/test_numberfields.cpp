/**
 * @file test_numberfields.cpp
 * @brief RunHotkey, which takes the value typed into the focused number field
 * before a global hotkey records, plays, clicks or stops.
 */
#include "doctest.h"

#include "ui/NumberFields.h"

#include <string>
#include <vector>

using namespace flow::ui;

namespace {

/** The steps RunHotkey takes with the focus on `focusedId`, in order. */
std::vector<std::string> steps(int focusedId) {
    std::vector<std::string> out;
    RunHotkey(focusedId,
              [&out](int id) { out.push_back("apply " + std::to_string(id)); },
              [&out] { out.push_back("act"); });
    return out;
}

}  // namespace

TEST_CASE("A hotkey takes the value typed into the focused number field before it acts") {
    for (int id : { EDIT_SPEED, EDIT_LOOPS, EDIT_INTERVAL, EDIT_JITTER, EDIT_CLICK_LIMIT }) {
        CAPTURE(id);
        CHECK(steps(id) == std::vector<std::string>{ "apply " + std::to_string(id), "act" });
    }
}

TEST_CASE("A hotkey only acts when the focus is on a button or outside the window") {
    for (int id : { 0, static_cast<int>(BTN_PLAY), static_cast<int>(BTN_RECORD),
                    static_cast<int>(BTN_TOGGLE_CLICKER), static_cast<int>(CHK_CONTINUOUS) }) {
        CAPTURE(id);
        CHECK(steps(id) == std::vector<std::string>{ "act" });
    }
}

TEST_CASE("A whole-number field without a number keeps its previous value") {
    // Interval 100 cleared: the clicker keeps 100 ms instead of the 1 ms floor.
    CHECK(WholeFieldValue(L"", 100, 1, 10000) == 100);
    CHECK(WholeFieldValue(L"   ", 100, 1, 10000) == 100);
    CHECK(WholeFieldValue(L"-", 100, 1, 10000) == 100);
    CHECK(WholeFieldValue(L"abc", 7, 1, 999) == 7);
    CHECK(WholeFieldValue(L"", 50, 0, 999999) == 50);
}

TEST_CASE("A whole-number field with a number takes it, held to its range") {
    CHECK(WholeFieldValue(L"250", 100, 1, 10000) == 250);
    CHECK(WholeFieldValue(L"0", 100, 1, 10000) == 1);
    CHECK(WholeFieldValue(L"-5", 100, 1, 10000) == 1);
    CHECK(WholeFieldValue(L"20000", 100, 1, 10000) == 10000);
    CHECK(WholeFieldValue(L"99999999999999999999", 100, 1, 10000) == 10000);
    CHECK(WholeFieldValue(L"0", 50, 0, 999999) == 0);
    CHECK(WholeFieldValue(L"12abc", 100, 1, 10000) == 12);
}

TEST_CASE("The speed field without a number keeps the previous speed") {
    // An emptied speed field used to give 0.1, ten times slower than 1.
    CHECK(SpeedFieldValue(L"", 1.0) == 1.0);
    CHECK(SpeedFieldValue(L" ", 2.5) == 2.5);
    CHECK(SpeedFieldValue(L"fast", 2.5) == 2.5);
    CHECK(SpeedFieldValue(L",", 2.5) == 2.5);
}

TEST_CASE("The speed field with a number reads it as ParseSpeedText does") {
    CHECK(SpeedFieldValue(L"2.5", 1.0) == 2.5);
    CHECK(SpeedFieldValue(L"0,5", 1.0) == 0.5);
    CHECK(SpeedFieldValue(L",5", 1.0) == 0.5);
    CHECK(SpeedFieldValue(L"0.05", 1.0) == 0.1);
    CHECK(SpeedFieldValue(L"250", 1.0) == 100.0);
    CHECK(SpeedFieldValue(L"nan", 1.0) == flow::ParseSpeedText(L"nan"));
    CHECK(SpeedFieldValue(L"inf", 1.0) == flow::ParseSpeedText(L"inf"));
}

TEST_CASE("The clicks per second line counts every click of an action") {
    // Interval 100 with triple click sends about 3 clicks per 105 ms, not 10 a second.
    CHECK(ClicksPerSecondText(100, 3) == std::wstring(L"up to 29 clicks/sec"));
    CHECK(ClicksPerSecondText(100, 2) == std::wstring(L"up to 19 clicks/sec"));
}

TEST_CASE("The clicks per second line counts the clicker's own 1 ms waits") {
    // One press, 1 ms, one release, then the 1 ms interval: 2 ms an action at best.
    CHECK(ClicksPerSecondText(1, 1) == std::wstring(L"up to 500 clicks/sec"));
    CHECK(ClicksPerSecondText(1, 3) == std::wstring(L"up to 500 clicks/sec"));
    CHECK(ClicksPerSecondText(100, 1) == std::wstring(L"up to 9.9 clicks/sec"));
}

TEST_CASE("The clicks per second line does not round a slow rate to 0") {
    CHECK(ClicksPerSecondText(3000, 1) == std::wstring(L"up to 0.3 clicks/sec"));
    CHECK(ClicksPerSecondText(10000, 1) == std::wstring(L"up to 0.1 clicks/sec"));
    CHECK(ClicksPerSecondText(10000, 3) == std::wstring(L"up to 0.3 clicks/sec"));
    // 9.9502 a second is written 10, not 10.0
    CHECK(ClicksPerSecondText(198, 2) == std::wstring(L"up to 10 clicks/sec"));
}
