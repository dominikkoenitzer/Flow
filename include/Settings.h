/**
 * @file Settings.h
 * @brief Persistence for the handful of preferences FLOW remembers.
 *
 * A plain `key=value` text file under %APPDATA%\FLOW, chosen over the registry
 * so a user can read it, edit it, or delete it without regedit. Unknown keys are
 * ignored on load, so a file written by a newer build still opens in an older
 * one.
 */
#pragma once

#include "AppState.h"

#include <windows.h>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <istream>
#include <string>

namespace flow::ui {

/** %APPDATA%\FLOW\settings.cfg, creating the directory if it is missing. */
std::wstring GetSettingsPath();

/**
 * Write the settings in g_app, but only if they differ from what the file held
 * when it was loaded or last written. Called after every change in the window
 * and once on close, so an unchanged session leaves a hand edit in place.
 */
void SaveSettings();
void LoadSettings();

/** What LoadSettings found at the settings path, which decides whether SaveSettings may write there. */
enum class SettingsFile { Read, Missing, Unreadable };

/** A settings file that did not open, from what GetFileAttributesW and then GetLastError gave for it. */
inline SettingsFile UnopenedSettingsFile(DWORD attributes, DWORD error) {
    const bool gone = attributes == INVALID_FILE_ATTRIBUTES
                   && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND);
    return gone ? SettingsFile::Missing : SettingsFile::Unreadable;
}

/** Whether SaveSettings writes `text`: never over a file that is there but was not read, else when it differs from `saved`. */
inline bool SettingsToWrite(SettingsFile found, const std::string& text, const std::string& saved) {
    return found != SettingsFile::Unreadable && text != saved;
}

/** A settings value that is a whole number, with blanks around it at most; false for anything else. */
inline bool ReadSettingInt(const std::string& text, int& value) {
    const char* start = text.c_str();
    char* end = nullptr;
    errno = 0;
    const long long v = std::strtoll(start, &end, 10);
    if (end == start || errno == ERANGE || v < INT_MIN || v > INT_MAX) return false;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') return false;
    value = static_cast<int>(v);
    return true;
}

/** A settings value that is a number, with blanks around it at most; false for anything else. */
inline bool ReadSettingDouble(const std::string& text, double& value) {
    const char* start = text.c_str();
    char* end = nullptr;
    const double v = std::strtod(start, &end);
    if (end == start) return false;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') return false;
    value = v;
    return true;
}

/** UTF-8 to wide, so the (narrow) settings file can hold a Unicode file path. */
inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

/**
 * Read the key=value lines of a settings file into `app`, and the hotkeys into
 * `hotkeys` for SettleHotkeys. A value that does not read as a number in its
 * range is ignored, and a point is taken only with both of its coordinates.
 */
inline void ReadSettings(std::istream& f, AppState& app, UINT (&hotkeys)[4]) {
    bool haveClickX = false, haveClickY = false, haveWinX = false, haveWinY = false;
    int clickX = 0, clickY = 0, winX = 0, winY = 0;

    std::string line;
    for (bool first = true; std::getline(f, line); first = false) {
        // Strip a trailing carriage return (in case of CRLF files)
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // An editor that saves UTF-8 may put a byte order mark before the first key.
        if (first && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (val.empty()) continue;

        int v = 0;
        double d = 0.0;
        if (key == "playbackSpeed") {
            if (ReadSettingDouble(val, d) && d >= 0.1 && d <= 100.0) app.playbackSpeed = (float)d;
        } else if (key == "clickInterval") {
            if (ReadSettingInt(val, v) && v >= 1 && v <= 10000) app.clickInterval = v;
        } else if (key == "clickButton") {
            if (ReadSettingInt(val, v) && v >= 0 && v <= 2) app.clickButton = v;
        } else if (key == "clickCount") {
            if (ReadSettingInt(val, v) && v >= 1 && v <= MAX_CLICK_COUNT) app.clickCount = v;
        } else if (key == "clickJitter") {
            if (ReadSettingInt(val, v) && v >= 0 && v <= (int)MAX_CLICK_JITTER) app.clickJitter = v;
        } else if (key == "clickLimit") {
            if (ReadSettingInt(val, v) && v >= 0 && v <= (int)MAX_CLICK_LIMIT) app.clickLimit = v;
        } else if (key == "clickAtPoint") {
            app.clickAtPoint = (atoi(val.c_str()) != 0);
        } else if (key == "clickX") {
            if (ReadSettingInt(val, v)) { clickX = v; haveClickX = true; }
        } else if (key == "clickY") {
            if (ReadSettingInt(val, v)) { clickY = v; haveClickY = true; }
        } else if (key == "loopCount") {
            if (ReadSettingInt(val, v) && v >= 1 && v <= 999) app.loopCount = v;
        } else if (key == "continuous") {
            app.continuous = (atoi(val.c_str()) != 0);
        } else if (key == "alwaysOnTop") {
            app.alwaysOnTop = (atoi(val.c_str()) != 0);
        } else if (key == "humanization") {
            app.humanizationEnabled = (atoi(val.c_str()) != 0);
        } else if (key == "humanizationStdDev") {
            if (ReadSettingDouble(val, d) && d >= 0.0 && d <= 1000.0) app.humanizationStdDev = d;
        } else if (key == "hotkeyRecord") {
            hotkeys[0] = (UINT)atoi(val.c_str());
        } else if (key == "hotkeyPlayback") {
            hotkeys[1] = (UINT)atoi(val.c_str());
        } else if (key == "hotkeyClicker") {
            hotkeys[2] = (UINT)atoi(val.c_str());
        } else if (key == "hotkeyStop") {
            hotkeys[3] = (UINT)atoi(val.c_str());
        } else if (key == "reopenLastMacro") {
            app.reopenLastMacro = (atoi(val.c_str()) != 0);
        } else if (key == "lastMacro") {
            app.lastMacroPath = Utf8ToWide(val);
        } else if (key == "winX") {
            if (ReadSettingInt(val, v)) { winX = v; haveWinX = true; }
        } else if (key == "winY") {
            if (ReadSettingInt(val, v)) { winY = v; haveWinY = true; }
        }
    }
    if (haveClickX && haveClickY) {
        app.clickX = clickX;
        app.clickY = clickY;
        app.hasClickPoint = true;
    }
    if (haveWinX && haveWinY) {
        app.winX = winX;
        app.winY = winY;
        app.hasWinPos = true;
    }
}

}  // namespace flow::ui
