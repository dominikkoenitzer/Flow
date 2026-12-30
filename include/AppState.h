/**
 * @file AppState.h
 * @brief The window's control IDs, cached fonts, and the single app state.
 *
 * FLOW is one window with one document, so the state is one global rather than
 * a model threaded through every handler. Declaring it here, instead of at the
 * top of main.cpp, is what lets the settings, drawing and dialog code live in
 * their own translation units.
 */
#pragma once

#include "FlowEngine.h"

#include <windows.h>
#include <string>

namespace flow::ui {

enum ControlID {
    BTN_OPEN = 101,
    BTN_SAVE = 102,
    BTN_RECORD = 103,
    BTN_PLAY = 104,
    BTN_STOP_ALL = 105,
    BTN_SETTINGS = 106,
    BTN_TOGGLE_CLICKER = 107,

    EDIT_SPEED = 120,
    EDIT_LOOPS = 121,
    EDIT_INTERVAL = 122,
    CHK_CONTINUOUS = 123,
    CHK_HUMANIZE = 124,
    EDIT_JITTER = 125,
    EDIT_CLICK_LIMIT = 126,
    BTN_CLICK_BUTTON = 127,
    BTN_CLICK_COUNT = 128,
    BTN_CLICK_TARGET = 129,

    MENU_ALWAYS_ON_TOP = 211,
    MENU_CLEAR_RECORDING = 212,
    MENU_ABOUT = 213,
    MENU_CUSTOMIZE_HOTKEYS = 214,
    MENU_REOPEN_LAST = 215,
    MENU_CLICK_LEFT = 216,
    MENU_CLICK_RIGHT = 217,
    MENU_CLICK_MIDDLE = 218,
    MENU_CLICKS_1 = 219,
    MENU_CLICKS_2 = 220,
    MENU_CLICKS_3 = 221,
    MENU_TARGET_CURSOR = 222,
    MENU_TARGET_POINT = 223,
    MENU_TRIM_TIMING = 224,
    MENU_CREATE_SHORTCUT = 225,

    HOTKEY_RECORD = 301,
    HOTKEY_PLAYBACK = 302,
    HOTKEY_CLICKER = 303,
    HOTKEY_STOP = 304,

    IDC_HOTKEY_RECORD = 401,
    IDC_HOTKEY_PLAYBACK = 402,
    IDC_HOTKEY_CLICKER = 403,
    IDC_HOTKEY_STOP = 404,
    IDC_HOTKEY_OK = 405,
    IDC_HOTKEY_CANCEL = 406,

    TIMER_STATUS_CHECK = 500,
};

/** Cached UI fonts, all sized for one DPI (see CreateUiFonts). */
struct UiFonts {
    HFONT wordmark = nullptr;  // bold brand
    HFONT cardTitle = nullptr; // small uppercase section label
    HFONT button = nullptr;    // button labels
    HFONT body = nullptr;      // normal text
    HFONT value = nullptr;     // edit-field values
    HFONT pill = nullptr;      // status label
    HFONT small_ = nullptr;    // muted captions
    HFONT mono = nullptr;      // monospace numerics
};
extern UiFonts g_fonts;

/** Create every font in `f` at the current g_scale. */
void CreateUiFonts(UiFonts& f);

/** Delete every font in `f` and null its handles. */
void DeleteUiFonts(UiFonts& f);

struct AppState {
    HWND hwnd = nullptr;
    FlowEngine* engine = nullptr;
    float playbackSpeed = 1.0f;
    int clickInterval = 100;
    int clickButton = 0;            // ClickButton: 0 left, 1 right, 2 middle
    int clickCount = 1;             // clicks per action: 1, 2 or 3
    int clickJitter = 0;            // ms added to or taken off each interval at random
    int clickLimit = 0;             // actions before the clicker stops; 0 = until stopped
    bool clickAtPoint = false;      // click at the picked point instead of the cursor
    bool hasClickPoint = false;     // whether a point has been picked
    int clickX = 0, clickY = 0;     // the picked point, in screen pixels
    int loopCount = 1;
    bool continuous = false;
    bool alwaysOnTop = false;
    bool isRecording = false;
    bool isPlaying = false;
    bool isClicking = false;
    bool humanizationEnabled = false;
    double humanizationStdDev = 2.0;
    
    // Hotkey settings
    UINT hotkeyRecord = VK_F8;
    UINT hotkeyPlayback = VK_F9;
    UINT hotkeyClicker = VK_F6;
    UINT hotkeyStop = VK_PAUSE;
    UINT hotkeyModifiers = 0;  // optional modifiers for playback (none by default)

    // Quality-of-life persistence
    bool reopenLastMacro = false;   // reload the last macro on startup
    std::wstring lastMacroPath;     // last opened / saved / dropped .rec file
    bool hasWinPos = false;         // whether a saved window position exists
    int winX = 0, winY = 0;         // last window top-left (restored on launch)
};
extern AppState g_app;

/** Whether Record starts a recording now: not during a run, which plays the macro a new recording would wipe. */
inline bool RecordMayStart(const AppState& app) {
    return app.engine && !app.engine->IsPlaybackActive();
}

/** Whether Play starts a run now: a macro exists and no recording would take the run down. */
inline bool PlayMayStart(const AppState& app) {
    return app.engine && app.engine->GetEventCount() > 0 && !app.engine->IsRecordingActive();
}

/** Whether a recording or a run holds the macro, so a file from Open or a drop is not loaded. */
inline bool MacroInUse(const AppState& app) {
    return app.isRecording || app.isPlaying
        || app.engine->IsRecordingActive() || app.engine->IsPlaybackActive();
}

/** What Open and a dropped file say when a recording or a run keeps the file from loading; nullptr when nothing does. */
inline const wchar_t* MacroFileRefusal(const AppState& app) {
    return MacroInUse(app) ? L"Stop recording and playback first, then open the file." : nullptr;
}

/** What Clear Recording says when a recording or a run holds the macro; nullptr when nothing does. */
inline const wchar_t* ClearRefusal(const AppState& app) {
    return MacroInUse(app) ? L"Stop recording and playback first, then clear the recording." : nullptr;
}

/** What a start says when Reopen Last Macro on Launch did not load the last macro; empty when it loaded or there was none. */
inline std::wstring ReopenFailure(const AppState& app, bool loaded) {
    if (!app.reopenLastMacro || app.lastMacroPath.empty() || loaded) return std::wstring();
    return L"The last macro could not be opened:\n" + app.lastMacroPath;
}

// Scratch copies the hotkey dialog edits, committed to g_app only on OK.
extern UINT g_tempHotkeyRecord;
extern UINT g_tempHotkeyPlayback;
extern UINT g_tempHotkeyClicker;
extern UINT g_tempHotkeyStop;

extern HWND g_hHotkeyRecordEdit;
extern HWND g_hHotkeyPlaybackEdit;
extern HWND g_hHotkeyClickerEdit;
extern HWND g_hHotkeyStopEdit;

}  // namespace flow::ui
