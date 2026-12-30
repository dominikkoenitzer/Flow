/**
 * @file test_settings.cpp
 * @brief ReadSettings, which turns the lines of settings.cfg into the settings.
 *
 * The file is user-reachable: it can be edited by hand or saved by any editor,
 * so a value that does not read is ignored like one out of its range.
 */
#include "doctest.h"

#include "Settings.h"

#include <sstream>
#include <string>

using flow::ui::AppState;

namespace {

/** The settings after reading `text` over the defaults. */
AppState read(const std::string& text, AppState app = AppState()) {
    std::istringstream in(text);
    UINT hotkeys[4] = { app.hotkeyRecord, app.hotkeyPlayback, app.hotkeyClicker, app.hotkeyStop };
    flow::ui::ReadSettings(in, app, hotkeys);
    return app;
}

}  // namespace

TEST_CASE("A click point is taken only when both coordinates read") {
    CHECK_FALSE(read("clickX=abc\n").hasClickPoint);
    CHECK_FALSE(read("clickX=abc\nclickY=300\n").hasClickPoint);
    CHECK_FALSE(read("clickX=250\nclickY=3x\n").hasClickPoint);
    CHECK_FALSE(read("clickX=250\n").hasClickPoint);
    CHECK_FALSE(read("clickY=300\n").hasClickPoint);

    const AppState both = read("clickX=250\nclickY=300\n");
    CHECK(both.hasClickPoint);
    CHECK(both.clickX == 250);
    CHECK(both.clickY == 300);
}

TEST_CASE("A click point at 0 or left of the main monitor is still a point") {
    const AppState zero = read("clickX=0\nclickY=0\n");
    CHECK(zero.hasClickPoint);
    CHECK(zero.clickX == 0);
    CHECK(zero.clickY == 0);

    const AppState left = read("clickY= 40 \nclickX=-1500\n");
    CHECK(left.hasClickPoint);
    CHECK(left.clickX == -1500);
    CHECK(left.clickY == 40);
}

TEST_CASE("A coordinate that does not read leaves the one read before it") {
    const AppState app = read("clickX=250\nclickY=300\nclickX=abc\n");
    CHECK(app.hasClickPoint);
    CHECK(app.clickX == 250);
    CHECK(app.clickY == 300);
}

TEST_CASE("A window position is taken only when both coordinates read") {
    CHECK_FALSE(read("winX=abc\nwinY=200\n").hasWinPos);
    CHECK_FALSE(read("winX=100\n").hasWinPos);

    const AppState both = read("winX=-1800\nwinY=0\n");
    CHECK(both.hasWinPos);
    CHECK(both.winX == -1800);
    CHECK(both.winY == 0);
}

TEST_CASE("A spread that does not read keeps the default, and a real 0 is accepted") {
    CHECK(read("humanizationStdDev=abc\n").humanizationStdDev == doctest::Approx(2.0));
    CHECK(read("humanizationStdDev=1.5ms\n").humanizationStdDev == doctest::Approx(2.0));
    CHECK(read("humanizationStdDev= \n").humanizationStdDev == doctest::Approx(2.0));
    CHECK(read("humanizationStdDev=0\n").humanizationStdDev == doctest::Approx(0.0));
    CHECK(read("humanizationStdDev=0.25\n").humanizationStdDev == doctest::Approx(0.25));
    CHECK(read("humanizationStdDev=1001\n").humanizationStdDev == doctest::Approx(2.0));
}

TEST_CASE("A value that does not read is ignored where 0 is in range") {
    AppState set;
    set.clickButton = 2;
    set.clickJitter = 40;
    set.clickLimit = 7;
    const AppState app = read("clickButton=abc\nclickJitter=x\nclickLimit=ten\n", set);
    CHECK(app.clickButton == 2);
    CHECK(app.clickJitter == 40);
    CHECK(app.clickLimit == 7);

    const AppState zero = read("clickButton=0\nclickJitter=0\nclickLimit=0\n", set);
    CHECK(zero.clickButton == 0);
    CHECK(zero.clickJitter == 0);
    CHECK(zero.clickLimit == 0);
}

TEST_CASE("A byte order mark before the first key does not hide it") {
    const AppState app = read("\xEF\xBB\xBFplaybackSpeed=2\r\nloopCount=3\r\n");
    CHECK(app.playbackSpeed == doctest::Approx(2.0));
    CHECK(app.loopCount == 3);
}

TEST_CASE("A file as SaveSettings writes it reads back") {
    const AppState app = read("playbackSpeed=0.5\nclickInterval=250\nclickButton=1\nclickCount=2\n"
                              "clickJitter=15\nclickLimit=100\nclickAtPoint=1\nclickX=640\nclickY=480\n"
                              "loopCount=12\ncontinuous=1\nhumanization=1\nhumanizationStdDev=3.5\n"
                              "winX=10\nwinY=20\n");
    CHECK(app.playbackSpeed == doctest::Approx(0.5));
    CHECK(app.clickInterval == 250);
    CHECK(app.clickButton == 1);
    CHECK(app.clickCount == 2);
    CHECK(app.clickJitter == 15);
    CHECK(app.clickLimit == 100);
    CHECK(app.clickAtPoint);
    CHECK(app.hasClickPoint);
    CHECK(app.clickX == 640);
    CHECK(app.clickY == 480);
    CHECK(app.loopCount == 12);
    CHECK(app.continuous);
    CHECK(app.humanizationEnabled);
    CHECK(app.humanizationStdDev == doctest::Approx(3.5));
    CHECK(app.hasWinPos);
    CHECK(app.winX == 10);
    CHECK(app.winY == 20);
}

TEST_CASE("A settings file that is there but did not open is not written over") {
    using flow::ui::SettingsFile;
    const std::string defaults = "playbackSpeed=1\nhotkeyRecord=119\n";
    // Held by another program: the file opens for nobody, but its attributes still read.
    const SettingsFile held = flow::ui::UnopenedSettingsFile(FILE_ATTRIBUTE_NORMAL, ERROR_SHARING_VIOLATION);
    CHECK(held == SettingsFile::Unreadable);
    CHECK_FALSE(flow::ui::SettingsToWrite(held, defaults, ""));
    // Not readable, nor its attributes.
    const SettingsFile locked = flow::ui::UnopenedSettingsFile(INVALID_FILE_ATTRIBUTES, ERROR_ACCESS_DENIED);
    CHECK(locked == SettingsFile::Unreadable);
    CHECK_FALSE(flow::ui::SettingsToWrite(locked, defaults, ""));
}

TEST_CASE("No settings file at all still gets one, and an unchanged one is not written") {
    using flow::ui::SettingsFile;
    const std::string defaults = "playbackSpeed=1\nhotkeyRecord=119\n";
    CHECK(flow::ui::UnopenedSettingsFile(INVALID_FILE_ATTRIBUTES, ERROR_FILE_NOT_FOUND) == SettingsFile::Missing);
    CHECK(flow::ui::UnopenedSettingsFile(INVALID_FILE_ATTRIBUTES, ERROR_PATH_NOT_FOUND) == SettingsFile::Missing);
    CHECK(flow::ui::SettingsToWrite(SettingsFile::Missing, defaults, ""));
    CHECK(flow::ui::SettingsToWrite(SettingsFile::Read, defaults, "playbackSpeed=2\n"));
    CHECK_FALSE(flow::ui::SettingsToWrite(SettingsFile::Read, defaults, defaults));
}
