/**
 * @file Settings.cpp
 * @brief Reads and writes the preferences file described in Settings.h.
 */
#include "Settings.h"

#include "AppState.h"
#include "Hotkeys.h"

#include <windows.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace flow::ui {

// Wide, as the narrow environment turns a name outside the ANSI code page into '?'.
std::wstring GetSettingsPath() {
    const wchar_t* appdata = _wgetenv(L"APPDATA");
    std::wstring dir = appdata ? (std::wstring(appdata) + L"\\FLOW") : std::wstring(L".");
    CreateDirectoryW(dir.c_str(), NULL);
    return dir + L"\\settings.cfg";
}

// Wide to UTF-8 for lastMacro; Utf8ToWide in Settings.h reads it back.
static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// The settings as the file last held them: as read at start, or as last
// written. SaveSettings compares against it, so a session that changes nothing
// never writes, and a hand edit made while FLOW runs survives a plain close.
static std::string g_savedText;

// A file that is there but could not be read at start is left alone: writing would put the defaults over it.
static SettingsFile g_found = SettingsFile::Missing;

// The file's contents for the settings in g_app.
static std::string SettingsText() {
    std::ostringstream f;
    f << "playbackSpeed=" << g_app.playbackSpeed << "\n";
    f << "clickInterval=" << g_app.clickInterval << "\n";
    f << "clickButton=" << g_app.clickButton << "\n";
    f << "clickCount=" << g_app.clickCount << "\n";
    f << "clickJitter=" << g_app.clickJitter << "\n";
    f << "clickLimit=" << g_app.clickLimit << "\n";
    f << "clickAtPoint=" << (g_app.clickAtPoint ? 1 : 0) << "\n";
    if (g_app.hasClickPoint) {
        f << "clickX=" << g_app.clickX << "\n";
        f << "clickY=" << g_app.clickY << "\n";
    }
    f << "loopCount=" << g_app.loopCount << "\n";
    f << "continuous=" << (g_app.continuous ? 1 : 0) << "\n";
    f << "alwaysOnTop=" << (g_app.alwaysOnTop ? 1 : 0) << "\n";
    f << "humanization=" << (g_app.humanizationEnabled ? 1 : 0) << "\n";
    f << "humanizationStdDev=" << g_app.humanizationStdDev << "\n";
    f << "hotkeyRecord=" << g_app.hotkeyRecord << "\n";
    f << "hotkeyPlayback=" << g_app.hotkeyPlayback << "\n";
    f << "hotkeyClicker=" << g_app.hotkeyClicker << "\n";
    f << "hotkeyStop=" << g_app.hotkeyStop << "\n";
    f << "reopenLastMacro=" << (g_app.reopenLastMacro ? 1 : 0) << "\n";
    if (!g_app.lastMacroPath.empty())
        f << "lastMacro=" << WideToUtf8(g_app.lastMacroPath) << "\n";
    if (g_app.hasWinPos) {
        f << "winX=" << g_app.winX << "\n";
        f << "winY=" << g_app.winY << "\n";
    }
    return f.str();
}

void SaveSettings() {
    std::string text = SettingsText();
    if (!SettingsToWrite(g_found, text, g_savedText)) return;
    // Text mode, as before.
    if (WriteFileWhole(GetSettingsPath(), [&](std::ostream& f) { f << text; }, std::ios::out)) {
        g_savedText = text;
        g_found = SettingsFile::Read;
    }
}

void LoadSettings() {
    const std::wstring path = GetSettingsPath();
    std::ifstream f{std::filesystem::path(path)};
    if (!f.is_open()) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        g_found = UnopenedSettingsFile(attributes, GetLastError());
        return;
    }

    // The hotkeys are settled together once the file is read, against the ones in place before it.
    const UINT defaults[4] = {g_app.hotkeyRecord, g_app.hotkeyPlayback,
                              g_app.hotkeyClicker, g_app.hotkeyStop};
    UINT hotkeys[4] = {defaults[0], defaults[1], defaults[2], defaults[3]};

    ReadSettings(f, g_app, hotkeys);
    SettleHotkeys(hotkeys, defaults);
    g_app.hotkeyRecord = hotkeys[0];
    g_app.hotkeyPlayback = hotkeys[1];
    g_app.hotkeyClicker = hotkeys[2];
    g_app.hotkeyStop = hotkeys[3];
    g_savedText = SettingsText();
    // A read that broke off part way read only some of the file.
    g_found = f.bad() ? SettingsFile::Unreadable : SettingsFile::Read;
}

}  // namespace flow::ui
