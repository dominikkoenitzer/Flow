/**
 * @file main.cpp
 * @brief The main window: layout, painting, hotkey handling and file commands.
 *
 * Everything the window owns is wired up here. The drawing primitives, the
 * owner-draw buttons, the dialogs and the palette each live in their own
 * translation unit under ui/, and the shared state they all read is AppState.h.
 */

#include "FlowEngine.h"
#include "AppState.h"
#include "Settings.h"
#include "Hotkeys.h"
#include "LaunchArgs.h"
#include "MessageFilter.h"
#include "Shortcut.h"
#include "StartupLock.h"
#include "ui/Buttons.h"
#include "ui/Dialogs.h"
#include "ui/Dpi.h"
#include "ui/Draw.h"
#include "ui/NumberFields.h"
#include "ui/Placement.h"
#include "ui/Theme.h"

#include <windows.h>
#include <commctrl.h>
#include <shellscalingapi.h>
#include <shellapi.h>   // drag-and-drop, and CommandLineToArgvW
#include <gdiplus.h>
#include <string>
#include <sstream>
#include <cmath>
#include <fstream>
#include <cstdlib>
#include <cwchar>

// Icon resource ID
#define IDI_APPICON 101

using namespace flow;
using namespace flow::ui;

// ---- play from the command line ----

// `FLOW.exe --play x.rec` while FLOW is open hands the file to the open window
// in a WM_COPYDATA tagged with this, so the run gets that window's hotkeys. A
// second FLOW could not register them and could not be stopped from the
// keyboard. Windows delivers it only from a process at least as elevated as
// FLOW, which needs Administrator, so nothing less can start a run this way.
static const ULONG_PTR COPY_PLAY = 0x504C4159;   // "PLAY"

// What the open window answers.
enum PlayReply : LRESULT {
    PLAY_NOT_TAKEN = 0,   // not FLOW, an older FLOW, or no answer
    PLAY_STARTED = 1,
    PLAY_BUSY = 2,        // recording, playing, a dialog is open, or a recording is not saved
    PLAY_BAD_FILE = 3,
    PLAY_EMPTY = 4,       // a macro without events
};

// What the user is told when the macro given to --play does not load.
static std::wstring PlayLoadFailure(bool empty, const std::wstring& macro) {
    return (empty ? L"That macro has no events to play:\n"
                  : L"That file isn't a valid FLOW macro (.rec):\n") + macro;
}

// Held by each start from before it looks for the open window until its own
// window can take a file (see StartupLock.h). The wait covers a slow start; a
// start that waited that long goes on without the lock, as before.
static const wchar_t STARTUP_LOCK[] = L"Local\\FLOW_Modern_startup";
static const DWORD STARTUP_WAIT_MS = 15000;

// Set when this FLOW was started by --play: it closes once the run ends.
static bool g_closeAfterPlay = false;

// Set while Windows ends the session, so closing asks nothing and cannot hold up the shutdown.
static bool g_sessionEnding = false;

// ---- status display ----

// The header pill and card contents are rendered in WM_PAINT, and the
// owner-draw buttons reflect record/play/click state, so a refresh invalidates
// the painted surface AND the child controls. (No erase => no flicker.)
void UpdateStatusDisplay() {
    if (!g_app.hwnd) return;
    // Play is only available once a macro exists.
    HWND play = GetDlgItem(g_app.hwnd, BTN_PLAY);
    if (play) EnableWindow(play, PlayMayStart(g_app));
    RedrawWindow(g_app.hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

// ---- settings menu ----

// Speed / loops / interval / humanization / continuous now live inline on the
// cards. The menu only carries the occasional actions.
void ShowSettingsMenu(HWND hwnd) {
    HMENU hMenu = CreatePopupMenu();

    AppendMenuW(hMenu, MF_STRING, MENU_CUSTOMIZE_HOTKEYS, L"Customize Hotkeys…");
    AppendMenuW(hMenu, MF_STRING | (g_app.alwaysOnTop ? MF_CHECKED : 0),
                MENU_ALWAYS_ON_TOP, L"Always on Top");
    AppendMenuW(hMenu, MF_STRING | (g_app.reopenLastMacro ? MF_CHECKED : 0),
                MENU_REOPEN_LAST, L"Reopen Last Macro on Launch");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    // Editing the recording waits until nothing is recording or playing it.
    const bool idle = !g_app.isRecording && !g_app.isPlaying;
    const bool hasEvents = g_app.engine && g_app.engine->GetEventCount() > 0;
    AppendMenuW(hMenu, MF_STRING | (idle && hasEvents ? 0 : MF_GRAYED),
                MENU_TRIM_TIMING, L"Trim && Timing…");
    AppendMenuW(hMenu, MF_STRING | (idle ? 0 : MF_GRAYED), MENU_CLEAR_RECORDING, L"Clear Recording");
    const bool hasFile = !g_app.lastMacroPath.empty()
        && GetFileAttributesW(g_app.lastMacroPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    AppendMenuW(hMenu, MF_STRING | (hasFile ? 0 : MF_GRAYED),
                MENU_CREATE_SHORTCUT, L"Create Play Shortcut…");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, MENU_ABOUT, L"About FLOW");

    // Pop up just below the Settings button
    RECT rcBtn;
    GetWindowRect(GetDlgItem(hwnd, BTN_SETTINGS), &rcBtn);
    TrackPopupMenu(hMenu, TPM_LEFTALIGN | TPM_TOPALIGN, rcBtn.left, rcBtn.bottom + Sc(4), 0, hwnd, NULL);
    DestroyMenu(hMenu);
}

void UpdateWindowState() {
    SetWindowPos(g_app.hwnd, g_app.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
}

// ---- file operations ----

// LoadMacro refuses a file then, so a busy window skips the load rather than report a bad file.
static bool MacroInUse() {
    return flow::ui::MacroInUse(g_app);
}

// The same words for a bad file from Open and for one dropped onto the window.
static void SayBadMacroFile(HWND hwnd) {
    MessageBoxW(hwnd, L"That file isn't a valid FLOW macro (.rec).", L"Open", MB_OK | MB_ICONWARNING);
}

// True when a recording or a run keeps the recording in memory from being cleared, after saying so.
static bool RefuseClear(HWND hwnd) {
    const wchar_t* refusal = ClearRefusal(g_app);
    if (refusal) MessageBoxW(hwnd, refusal, L"Clear Recording", MB_OK | MB_ICONWARNING);
    return refusal != nullptr;
}

// True when a recording or a run keeps a file from Open or a drop from loading, after saying so.
static bool RefuseMacroFile(HWND hwnd) {
    const wchar_t* refusal = MacroFileRefusal(g_app);
    if (refusal) MessageBoxW(hwnd, refusal, L"Open", MB_OK | MB_ICONWARNING);
    return refusal != nullptr;
}

// True after a yes to the question that names the dropped file. Pipes and made-up names are refused as bad files.
static bool MayOpenDropped(HWND hwnd, const wchar_t* path) {
    if (!DroppedPathIsFile(path)) {
        SayBadMacroFile(hwnd);
        return false;
    }
    return MessageBoxW(hwnd, DropQuestion(path).c_str(), L"Open",
                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
}

static bool OfferToSaveRecording(HWND hwnd);
void StopAll(HWND hwnd);

void OpenMacroFile(HWND hwnd) {
    wchar_t szFile[MAX_PATH] = {0};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"FLOW Macro Files (*.rec)\0*.rec\0All Files (*.*)\0*.*\0";
    ofn.lpstrTitle = L"Open Macro File";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    
    // The hotkeys still work while the dialog is open.
    if (GetOpenFileNameW(&ofn) && !RefuseMacroFile(hwnd) && OfferToSaveRecording(hwnd) && !RefuseMacroFile(hwnd)) {
        if (!g_app.engine->LoadMacro(szFile)) {
            SayBadMacroFile(hwnd);
        } else {
            g_app.lastMacroPath = szFile;
            UpdateStatusDisplay();
        }
    }
}

// True once the recording is in a file; false when the dialog is cancelled or the save fails.
bool SaveMacroFile(HWND hwnd) {
    wchar_t szFile[MAX_PATH] = {0};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"FLOW Macro Files (*.rec)\0*.rec\0All Files (*.*)\0*.*\0";
    ofn.lpstrTitle = L"Save Macro File";
    ofn.lpstrDefExt = L"rec";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    
    if (GetSaveFileNameW(&ofn)) {
        if (!g_app.engine->SaveMacro(szFile)) {
            MessageBoxA(hwnd, "Failed to save macro file!", "Error", MB_OK | MB_ICONERROR);
        } else {
            g_app.lastMacroPath = szFile;
            return true;
        }
    }
    return false;
}

// Before the recording in memory is replaced or emptied: one question when it has unsaved changes.
// True to go on, after a save or a choice to discard; false keeps the recording.
static bool OfferToSaveRecording(HWND hwnd) {
    if (!g_app.engine || !g_app.engine->HasUnsavedEvents()) return true;
    // Closing may be meant to end a run, and its keys and clicks would answer the question.
    StopAll(hwnd);
    const int answer = MessageBoxW(hwnd, L"The recording has changes that are not saved. Save them first?",
                                   L"FLOW", MB_YESNOCANCEL | MB_ICONWARNING);
    if (answer == IDYES) return SaveMacroFile(hwnd);
    return answer == IDNO;
}

// ---- actions ----

// Recording and playback never run at once, so the title shows whichever is on.
static void ShowStateInTitle(HWND hwnd) {
    SetWindowTextA(hwnd, g_app.isRecording ? "FLOW - Recording..."
                       : g_app.isPlaying   ? "FLOW - Playing..."
                       : "FLOW");
}

void ToggleRecording(HWND hwnd) {
    if (g_app.isRecording) {
        g_app.engine->StopRecording();
        g_app.isRecording = false;
        ShowStateInTitle(hwnd);
    } else if (RecordMayStart(g_app)) {
        g_app.engine->StartRecording();
        // StartRecording installs the global hooks on demand; if that fails it
        // stays inactive. Mirror the engine's real state instead of optimistically
        // claiming "Recording", so the UI can't lie about what's happening.
        g_app.isRecording = g_app.engine->IsRecordingActive();
        if (g_app.isRecording) {
            ShowStateInTitle(hwnd);
        } else {
            MessageBoxW(hwnd,
                L"Couldn't start recording. The input hooks failed to install.\n\n"
                L"Make sure FLOW is running as Administrator.",
                L"Recording", MB_OK | MB_ICONWARNING);
        }
    }
    UpdateStatusDisplay();
    InvalidateRect(hwnd, NULL, TRUE);
}

void TogglePlayback(HWND hwnd) {
    if (g_app.isPlaying) {
        g_app.engine->StopPlayback();
        g_app.isPlaying = false;
    } else if (PlayMayStart(g_app)) {
        g_app.engine->SetPlaybackSpeed(g_app.playbackSpeed);
        if (g_app.continuous) {
            g_app.engine->StartPlayback(-1);
        } else {
            g_app.engine->StartPlayback(g_app.loopCount);
        }
        // With no events the engine starts nothing. A run asked for is still
        // marked even if it already ended, so the status timer sees it end.
        g_app.isPlaying = g_app.engine->GetEventCount() > 0;
    }
    ShowStateInTitle(hwnd);
    UpdateStatusDisplay();
    InvalidateRect(hwnd, NULL, TRUE);
}

void SetPlaybackSpeed(float speed) {
    g_app.playbackSpeed = speed;
    if (g_app.engine) {
        g_app.engine->SetPlaybackSpeed(speed);
    }
    UpdateStatusDisplay();
}

// The clicker options as the window holds them. A fixed point counts only once
// one has been picked.
static ClickerOptions CurrentClickerOptions() {
    ClickerOptions options;
    options.button = (ClickButton)g_app.clickButton;
    options.count = g_app.clickCount;
    options.intervalMs = (DWORD)g_app.clickInterval;
    options.jitterMs = (DWORD)g_app.clickJitter;
    options.target = (g_app.clickAtPoint && g_app.hasClickPoint) ? ClickTarget::Point : ClickTarget::Cursor;
    options.point = { g_app.clickX, g_app.clickY };
    options.limit = (DWORD)g_app.clickLimit;
    return options;
}

void ToggleAutoClicker() {
    // Ask the engine, not g_app: a run that ended at its click limit is
    // stopped, even before the status timer has caught up with it.
    if (g_app.engine->IsClickerActive()) {
        g_app.engine->StopAutoClicker();
        g_app.isClicking = false;
        // Force update after stop
        Sleep(50);
    } else {
        g_app.engine->StartAutoClicker(CurrentClickerOptions());
        g_app.isClicking = true;
    }
    UpdateStatusDisplay();
    InvalidateRect(g_app.hwnd, NULL, TRUE);
}

void StopAll(HWND hwnd) {
    // Stop recording if active
    if (g_app.isRecording) {
        g_app.engine->StopRecording();
        g_app.isRecording = false;
    }
    
    // Stop playback if active
    if (g_app.isPlaying) {
        g_app.engine->StopPlayback();
        g_app.isPlaying = false;
    }
    
    // Stop auto-clicker if active
    if (g_app.isClicking) {
        g_app.engine->StopAutoClicker();
        g_app.isClicking = false;
        Sleep(50);
    }
    
    ShowStateInTitle(hwnd);
    UpdateStatusDisplay();
    InvalidateRect(hwnd, NULL, TRUE);
}

// ---- dialogs ----
// ---- window procedure ----

static void TextLine(HDC hdc, const wchar_t* s, int x, int y, HFONT font, COLORREF color) {
    HFONT old = (HFONT)SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, color);
    TextOutW(hdc, x, y, s, (int)wcslen(s));
    SelectObject(hdc, old);
}

// Hover tracking for the borderless number fields (ghost-stepper affordance).
static HWND g_hoverEdit = nullptr;
LRESULT CALLBACK InputEditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    if (m == WM_MOUSEMOVE && g_hoverEdit != h) {
        g_hoverEdit = h;
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
        InvalidateRect(GetParent(h), NULL, FALSE);
    } else if (m == WM_MOUSELEAVE) {
        g_hoverEdit = nullptr;
        InvalidateRect(GetParent(h), NULL, FALSE);
    }
    return DefSubclassProc(h, m, w, l);
}

// Show `text` in a number field; one that already shows it keeps its caret, selection and undo.
static void ShowEditText(HWND hwnd, int id, const wchar_t* text) {
    wchar_t now[32];
    GetDlgItemTextW(hwnd, id, now, 32);
    if (wcscmp(now, text) != 0) SetDlgItemTextW(hwnd, id, text);
}

static void ApplySpeedEdit(HWND hwnd) {
    wchar_t buf[32];
    GetDlgItemTextW(hwnd, EDIT_SPEED, buf, 32);
    const double v = SpeedFieldValue(buf, g_app.playbackSpeed);
    SetPlaybackSpeed((float)v);
    wchar_t out[32];
    swprintf(out, 32, L"%g", v);
    ShowEditText(hwnd, EDIT_SPEED, out);
}

static void ApplyLoopsEdit(HWND hwnd) {
    wchar_t buf[32];
    GetDlgItemTextW(hwnd, EDIT_LOOPS, buf, 32);
    const int v = (int)WholeFieldValue(buf, g_app.loopCount, 1, 999);
    g_app.loopCount = v;
    wchar_t out[16];
    swprintf(out, 16, L"%d", v);
    ShowEditText(hwnd, EDIT_LOOPS, out);
    UpdateStatusDisplay();
}

static void ApplyIntervalEdit(HWND hwnd) {
    wchar_t buf[32];
    GetDlgItemTextW(hwnd, EDIT_INTERVAL, buf, 32);
    const int v = (int)WholeFieldValue(buf, g_app.clickInterval, 1, 10000);
    g_app.clickInterval = v;
    if (g_app.engine && g_app.isClicking) g_app.engine->SetClickInterval(v);
    wchar_t out[16];
    swprintf(out, 16, L"%d", v);
    ShowEditText(hwnd, EDIT_INTERVAL, out);
    UpdateStatusDisplay();
}

// Hand the window's clicker options to the engine, so a running clicker
// follows a change from its next click.
static void PushClickerOptions() {
    if (g_app.engine) g_app.engine->SetClickerOptions(CurrentClickerOptions());
}

// Read a whole-number edit, clamp it to [lo, hi], and write the clamped value back; no number keeps `previous`.
static int ApplyNumberEdit(HWND hwnd, int id, int previous, int lo, int hi) {
    wchar_t buf[32];
    GetDlgItemTextW(hwnd, id, buf, 32);
    const long v = WholeFieldValue(buf, previous, lo, hi);
    wchar_t out[16];
    swprintf(out, 16, L"%ld", v);
    ShowEditText(hwnd, id, out);
    return (int)v;
}

static void ApplyJitterEdit(HWND hwnd) {
    g_app.clickJitter = ApplyNumberEdit(hwnd, EDIT_JITTER, g_app.clickJitter, 0, (int)MAX_CLICK_JITTER);
    PushClickerOptions();
}

static void ApplyClickLimitEdit(HWND hwnd) {
    g_app.clickLimit = ApplyNumberEdit(hwnd, EDIT_CLICK_LIMIT, g_app.clickLimit, 0, (int)MAX_CLICK_LIMIT);
    PushClickerOptions();
}

// Take the value typed into one of the number fields; false for any other ID.
static bool ApplyEdit(HWND hwnd, int id) {
    if (id == EDIT_SPEED) ApplySpeedEdit(hwnd);
    else if (id == EDIT_LOOPS) ApplyLoopsEdit(hwnd);
    else if (id == EDIT_INTERVAL) ApplyIntervalEdit(hwnd);
    else if (id == EDIT_JITTER) ApplyJitterEdit(hwnd);
    else if (id == EDIT_CLICK_LIMIT) ApplyClickLimitEdit(hwnd);
    else return false;
    SaveSettings();
    return true;
}

// Take the focused field's value and leave its caret where it was; the write-back moves it to the start.
static void ApplyFocusedEdit(HWND hwnd, int id) {
    DWORD start = 0, end = 0;
    SendDlgItemMessageW(hwnd, id, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
    ApplyEdit(hwnd, id);
    DWORD nowStart = 0, nowEnd = 0;
    SendDlgItemMessageW(hwnd, id, EM_GETSEL, (WPARAM)&nowStart, (LPARAM)&nowEnd);
    if (nowStart != start || nowEnd != end) SendDlgItemMessageW(hwnd, id, EM_SETSEL, start, end);
}

// The ID of the main window control that has the focus, or 0.
static int FocusedControl(HWND hwnd) {
    HWND f = GetFocus();
    return f && IsChild(hwnd, f) ? GetDlgCtrlID(f) : 0;
}

// What the clicker's choice fields show.
static const wchar_t* ClickButtonText() {
    static const wchar_t* names[] = { L"Left", L"Right", L"Middle" };
    return names[g_app.clickButton >= 0 && g_app.clickButton <= 2 ? g_app.clickButton : 0];
}

static const wchar_t* ClickCountText() {
    static const wchar_t* names[] = { L"1x", L"2x", L"3x" };
    return names[g_app.clickCount >= 1 && g_app.clickCount <= 3 ? g_app.clickCount - 1 : 0];
}

// Picking the fixed point: press on the Target field and drag to the spot.
// The field is still a button: it takes the focus and the mouse capture on the
// press, so it sees the release wherever it happens, and a release over it is
// a plain click that opens the menu. A release anywhere else picks the point.
static bool g_pickPressed = false;    // left button went down on the Target field
static bool g_pickDragging = false;   // and the cursor has left the field since
static POINT g_pickLive = { 0, 0 };   // the cursor while dragging

static void ClickTargetText(wchar_t* out, size_t n) {
    if (g_pickDragging)
        swprintf(out, n, L"%d, %d", (int)g_pickLive.x, (int)g_pickLive.y);
    else if (g_app.clickAtPoint && g_app.hasClickPoint)
        swprintf(out, n, L"%d, %d", g_app.clickX, g_app.clickY);
    else
        swprintf(out, n, L"Cursor");
}

// The menu under a clicker choice field, listing its values with the current
// one checked. The choice arrives as a WM_COMMAND, like the Settings menu.
static void ShowClickerChoiceMenu(HWND hwnd, int fieldId) {
    HMENU hMenu = CreatePopupMenu();
    if (fieldId == BTN_CLICK_BUTTON) {
        AppendMenuW(hMenu, MF_STRING | (g_app.clickButton == 0 ? MF_CHECKED : 0), MENU_CLICK_LEFT, L"Left");
        AppendMenuW(hMenu, MF_STRING | (g_app.clickButton == 1 ? MF_CHECKED : 0), MENU_CLICK_RIGHT, L"Right");
        AppendMenuW(hMenu, MF_STRING | (g_app.clickButton == 2 ? MF_CHECKED : 0), MENU_CLICK_MIDDLE, L"Middle");
    } else if (fieldId == BTN_CLICK_COUNT) {
        AppendMenuW(hMenu, MF_STRING | (g_app.clickCount == 1 ? MF_CHECKED : 0), MENU_CLICKS_1, L"1x");
        AppendMenuW(hMenu, MF_STRING | (g_app.clickCount == 2 ? MF_CHECKED : 0), MENU_CLICKS_2, L"2x");
        AppendMenuW(hMenu, MF_STRING | (g_app.clickCount == 3 ? MF_CHECKED : 0), MENU_CLICKS_3, L"3x");
    } else {
        bool atPoint = g_app.clickAtPoint && g_app.hasClickPoint;
        wchar_t point[48];
        if (g_app.hasClickPoint) swprintf(point, 48, L"Point  %d, %d", g_app.clickX, g_app.clickY);
        else                     swprintf(point, 48, L"Point");
        AppendMenuW(hMenu, MF_STRING | (atPoint ? 0 : MF_CHECKED), MENU_TARGET_CURSOR, L"Cursor");
        AppendMenuW(hMenu, MF_STRING | (atPoint ? MF_CHECKED : 0) | (g_app.hasClickPoint ? 0 : MF_GRAYED),
                    MENU_TARGET_POINT, point);
    }

    RECT rcField;
    GetWindowRect(GetDlgItem(hwnd, fieldId), &rcField);
    TrackPopupMenu(hMenu, TPM_LEFTALIGN | TPM_TOPALIGN, rcField.left, rcField.bottom + Sc(4), 0, hwnd, NULL);
    DestroyMenu(hMenu);
}

LRESULT CALLBACK TargetFieldProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    switch (m) {
        // Only a plain press. An owner-draw button answers the second press of
        // a double click with BN_DOUBLECLICKED and takes no capture for it.
        case WM_LBUTTONDOWN:
            g_pickPressed = true;
            g_pickDragging = false;
            break;

        case WM_MOUSEMOVE:
            if (g_pickPressed && GetCapture() == h) {
                POINT pt; GetCursorPos(&pt);
                RECT rc; GetWindowRect(h, &rc);
                if (!PtInRect(&rc, pt)) g_pickDragging = true;
                if (g_pickDragging) {
                    SetCursor(LoadCursor(NULL, IDC_CROSS));
                    g_pickLive = pt;
                    InvalidateRect(h, NULL, FALSE);
                }
            }
            break;

        case WM_LBUTTONUP:
            if (g_pickPressed) {
                POINT pt; GetCursorPos(&pt);
                RECT rc; GetWindowRect(h, &rc);
                // Dragged out and brought back: the button's own click, not a pick.
                const bool picked = g_pickDragging && !PtInRect(&rc, pt);
                g_pickPressed = false;
                g_pickDragging = false;
                if (picked) {
                    g_app.clickX = pt.x;
                    g_app.clickY = pt.y;
                    g_app.hasClickPoint = true;
                    g_app.clickAtPoint = true;
                    PushClickerOptions();
                    SaveSettings();
                }
                InvalidateRect(h, NULL, FALSE);
            }
            break;

        case WM_CAPTURECHANGED:
            // Capture taken away part way, by Alt+Tab or another window: no pick.
            if (g_pickPressed) {
                g_pickPressed = false;
                g_pickDragging = false;
                InvalidateRect(h, NULL, FALSE);
            }
            break;
    }
    // The button itself still runs: capture, focus, the tooltip, and BN_CLICKED
    // for a release over it.
    return DefSubclassProc(h, m, w, l);
}

// Render the whole window (header + cards + labels) into a device context.
static void PaintUI(HDC hdc, RECT client) {
    HBRUSH bg = CreateSolidBrush(BG_PRIMARY);
    FillRect(hdc, &client, bg);
    DeleteObject(bg);

    const int cx = Sc(CONTENT_X);
    const int cright = Sc(CRIGHT);

    // ---- status state (idle = soft slate dot; real color only when active) ----
    const wchar_t* stTxt; COLORREF stDot, stTextCol;
    if (g_app.isRecording)     { stTxt = L"Recording"; stDot = DANGER_COLOR;   stTextCol = DANGER_COLOR; }
    else if (g_app.isPlaying)  { stTxt = L"Playing";   stDot = SUCCESS_COLOR;  stTextCol = SUCCESS_COLOR; }
    else if (g_app.isClicking) { stTxt = L"Clicking";  stDot = ACCENT_PRIMARY; stTextCol = ACCENT_PRIMARY; }
    else                       { stTxt = L"Ready";     stDot = STATUS_IDLE;    stTextCol = TEXT_SECONDARY; }

    HFONT of = (HFONT)SelectObject(hdc, g_fonts.pill);
    SIZE sts; GetTextExtentPoint32W(hdc, stTxt, (int)wcslen(stTxt), &sts);
    SelectObject(hdc, of);
    int dotR = Sc(5), dotGap = Sc(9);
    int stX = cright - (dotR * 2 + dotGap + sts.cx);
    int stCy = Sc(WORDMARK_Y) + Sc(10);

    // ---- dividers + status dot + input pills ----
    HWND focus = GetFocus();
    struct E { int id, x, y, w; };
    E edits[] = {
        { EDIT_SPEED,       CTRL_RIGHT - EDIT_W,     ROW_SPEED_Y - 4,    EDIT_W },
        { EDIT_LOOPS,       CTRL_RIGHT - EDIT_W,     ROW_LOOPS_Y - 4,    EDIT_W },
        { EDIT_INTERVAL,    CLK_COL1_RIGHT - 70,     ROW_INTERVAL_Y - 4, 70 },
        { EDIT_JITTER,      CTRL_RIGHT - 70,         ROW_INTERVAL_Y - 4, 70 },
        { EDIT_CLICK_LIMIT, CTRL_RIGHT - 70,         ROW_TARGET_Y - 4,   70 },
    };
    {
        Gdiplus::Graphics g(hdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen div(GP(BORDER_DEFAULT), Scf(1.0f));
        int ys[] = { Sc(REC_DIV_Y), Sc(PLAY_DIV_Y), Sc(CLK_DIV_Y), Sc(FOOT_DIV_Y) };
        for (int yy : ys) g.DrawLine(&div, (float)cx, (float)yy, (float)cright, (float)yy);
        IconCircle(g, (float)(stX + dotR), (float)stCy, (float)dotR, GP(stDot));

        // Ghost-stepper fields: quiet hairline at rest, lift on hover, accent ring on focus.
        for (const E& e : edits) {
            HWND eh = g_app.hwnd ? GetDlgItem(g_app.hwnd, e.id) : nullptr;
            bool foc = (eh && eh == focus), hov = (eh && eh == g_hoverEdit);
            float px = Sc(e.x) - Scf(5), py = Sc(e.y) - Scf(3);
            float pw = Sc(e.w) + Scf(10), ph = Sc(30) + Scf(6);
            FillRound(g, px, py, pw, ph, Scf(8.0f), GP((foc || hov) ? TRACK_HOVER : TRACK_BG));
            COLORREF bc = foc ? ACCENT_PRIMARY : BORDER_DEFAULT;
            StrokeRound(g, px, py, pw, ph, Scf(8.0f), GP(bc), foc ? Scf(1.6f) : Scf(1.0f));
        }
    }
    {
        HFONT o = (HFONT)SelectObject(hdc, g_fonts.pill);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, stTextCol);
        RECT tr = { stX + dotR * 2 + dotGap, stCy - Sc(14), cright, stCy + Sc(14) };
        DrawTextW(hdc, stTxt, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        SelectObject(hdc, o);
    }

    // ---- header (small brand wordmark above the descriptor) ----
    TextLine(hdc, L"Flow", cx, Sc(WORDMARK_Y), g_fonts.wordmark, TEXT_PRIMARY);
    TextLine(hdc, L"Macro recorder & auto-clicker", cx, Sc(SUBTITLE_Y), g_fonts.small_, TEXT_SECONDARY);

    // ---- section labels (neutral grey, not the accent blue) ----
    TextLine(hdc, L"RECORD",       cx, Sc(REC_LABEL_Y),  g_fonts.cardTitle, LABEL_GREY);
    TextLine(hdc, L"PLAYBACK",     cx, Sc(PLAY_LABEL_Y), g_fonts.cardTitle, LABEL_GREY);
    TextLine(hdc, L"AUTO-CLICKER", cx, Sc(CLK_LABEL_Y),  g_fonts.cardTitle, LABEL_GREY);

    // ---- record info / empty state (single readable line) ----
    {
        unsigned long n = g_app.engine ? (unsigned long)g_app.engine->GetEventCount() : 0UL;
        if (n > 0) {
            DWORD ms = g_app.engine->GetDurationMs();
            double s = ms / 1000.0;
            wchar_t dur[24];
            if (s < 60.0) swprintf(dur, 24, L"%.1fs", s);
            else          swprintf(dur, 24, L"%dm %02ds", (int)(s / 60), (int)s % 60);
            wchar_t cap[64];
            swprintf(cap, 64, L"%lu events   ·   %ls recorded", n, dur);
            TextLine(hdc, cap, cx, Sc(REC_INFO_Y), g_fonts.mono, TEXT_SECONDARY);
        } else {
            wchar_t hint[96], wkn[32];
            MultiByteToWideChar(CP_ACP, 0, GetKeyName(g_app.hotkeyRecord, false), -1, wkn, 32);
            swprintf(hint, 96, L"Press %ls to record, or open a saved .rec file.", wkn);
            TextLine(hdc, hint, cx, Sc(REC_INFO_Y), g_fonts.body, TEXT_SECONDARY);
        }
    }

    // ---- playback row labels (controls are right-aligned child widgets) ----
    TextLine(hdc, L"Speed", cx, Sc(ROW_SPEED_Y), g_fonts.body, TEXT_SECONDARY);
    TextLine(hdc, L"×", Sc(CTRL_RIGHT) + Sc(4), Sc(ROW_SPEED_Y), g_fonts.body, TEXT_FAINT);
    TextLine(hdc, L"Loops", cx, Sc(ROW_LOOPS_Y), g_fonts.body, TEXT_SECONDARY);
    // (Loop continuously / Humanize labels are drawn by their toggle buttons.)

    // ---- runtime estimate ----
    if (g_app.engine && g_app.engine->GetEventCount() > 0) {
        double durS = g_app.engine->GetDurationMs() / 1000.0;
        double sp = g_app.playbackSpeed > 0 ? g_app.playbackSpeed : 1.0;
        wchar_t rt[64];
        if (g_app.continuous) {
            swprintf(rt, 64, L"Est. runtime   ·   continuous");
        } else {
            double tot = durS * g_app.loopCount / sp;
            if (tot < 60.0) swprintf(rt, 64, L"Est. runtime   ·   %.1fs", tot);
            else            swprintf(rt, 64, L"Est. runtime   ·   %dm %02ds", (int)(tot / 60), (int)tot % 60);
        }
        TextLine(hdc, rt, cx, Sc(RUNTIME_Y), g_fonts.small_, TEXT_FAINT);
    }

    // ---- auto-clicker (its own caption; it works without a macro) ----
    TextLine(hdc, L"Click repeatedly at a set interval.",
             cx, Sc(CLK_CAPTION_Y), g_fonts.small_, TEXT_FAINT);
    const int col2 = Sc(CLK_COL2_X);
    TextLine(hdc, L"Interval (ms)", cx,   Sc(ROW_INTERVAL_Y), g_fonts.body, TEXT_SECONDARY);
    TextLine(hdc, L"Jitter (ms)",   col2, Sc(ROW_INTERVAL_Y), g_fonts.body, TEXT_SECONDARY);
    TextLine(hdc, L"Button",        cx,   Sc(ROW_BUTTON_Y),   g_fonts.body, TEXT_SECONDARY);
    TextLine(hdc, L"Clicks",        col2, Sc(ROW_BUTTON_Y),   g_fonts.body, TEXT_SECONDARY);
    TextLine(hdc, L"Target",        cx,   Sc(ROW_TARGET_Y),   g_fonts.body, TEXT_SECONDARY);
    TextLine(hdc, L"Stop after",    col2, Sc(ROW_TARGET_Y),   g_fonts.body, TEXT_SECONDARY);
    {
        const std::wstring cps = ClicksPerSecondText(g_app.clickInterval, g_app.clickCount);
        RECT hr = { cx, Sc(INTERVAL_HELP_Y), Sc(CLK_COL1_RIGHT), Sc(INTERVAL_HELP_Y) + Sc(20) };
        HFONT o = (HFONT)SelectObject(hdc, g_fonts.small_);
        SetBkMode(hdc, TRANSPARENT); SetTextColor(hdc, TEXT_FAINT);
        DrawTextW(hdc, cps.c_str(), -1, &hr, DT_RIGHT | DT_SINGLELINE | DT_TOP);
        SelectObject(hdc, o);
    }
}

void ApplyDpi(HWND hwnd, UINT dpi);

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_DPICHANGED: {
            // Moved onto a monitor with another scale: rebuild the fonts and the
            // layout for its DPI, take the rectangle Windows suggests, repaint.
            ApplyDpi(hwnd, LOWORD(wParam));
            const RECT* r = (const RECT*)lParam;
            SetWindowPos(hwnd, NULL, r->left, r->top,
                         r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
            return 0;
        }

        case WM_GETDPISCALEDSIZE: {
            // Windows would scale the whole frame linearly, but the caption and
            // borders do not scale that way. Report the exact frame around our
            // client area at the new DPI, so the rectangle WM_DPICHANGED
            // suggests fits the layout to the pixel.
            UINT dpi = (UINT)wParam;
            SIZE* size = (SIZE*)lParam;
            *size = WindowSizeForClient(ScAt(CLIENT_W, dpi), ScAt(CLIENT_H, dpi),
                                        (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE),
                                        (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE), dpi);
            return TRUE;
        }

        case WM_ERASEBKGND:
            return 1;  // background painted in WM_PAINT

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc; GetClientRect(hwnd, &rc);
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
            HBITMAP oldBmp = (HBITMAP)SelectObject(mem, bmp);
            PaintUI(mem, rc);
            BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            static HBRUSH track = CreateSolidBrush(TRACK_BG);
            HDC dc = (HDC)wParam;
            SetTextColor(dc, TEXT_PRIMARY);
            SetBkColor(dc, TRACK_BG);
            return (INT_PTR)track;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);

            if (code == EN_KILLFOCUS) {
                ApplyEdit(hwnd, id);
                InvalidateRect(hwnd, NULL, FALSE);   // clear focus ring
                break;
            }
            if (code == EN_SETFOCUS) {
                InvalidateRect(hwnd, NULL, FALSE);    // draw focus ring
                break;
            }

            switch (id) {
                case BTN_OPEN: OpenMacroFile(hwnd); break;
                case BTN_SAVE: SaveMacroFile(hwnd); break;
                case BTN_RECORD: ToggleRecording(hwnd); break;
                case BTN_PLAY: TogglePlayback(hwnd); break;
                case BTN_STOP_ALL: StopAll(hwnd); break;
                case BTN_SETTINGS: ShowSettingsMenu(hwnd); break;
                case BTN_TOGGLE_CLICKER: ToggleAutoClicker(); break;
                case BTN_CLICK_BUTTON:
                case BTN_CLICK_COUNT:
                case BTN_CLICK_TARGET:
                    ShowClickerChoiceMenu(hwnd, id);
                    break;

                case MENU_CLICK_LEFT:
                case MENU_CLICK_RIGHT:
                case MENU_CLICK_MIDDLE:
                    g_app.clickButton = id - MENU_CLICK_LEFT;
                    PushClickerOptions();
                    InvalidateRect(GetDlgItem(hwnd, BTN_CLICK_BUTTON), NULL, FALSE);
                    break;
                case MENU_CLICKS_1:
                case MENU_CLICKS_2:
                case MENU_CLICKS_3:
                    g_app.clickCount = id - MENU_CLICKS_1 + 1;
                    PushClickerOptions();
                    InvalidateRect(GetDlgItem(hwnd, BTN_CLICK_COUNT), NULL, FALSE);
                    InvalidateRect(hwnd, NULL, FALSE);   // the clicks/sec line counts the clicks
                    break;
                case MENU_TARGET_CURSOR:
                case MENU_TARGET_POINT:
                    g_app.clickAtPoint = (id == MENU_TARGET_POINT) && g_app.hasClickPoint;
                    PushClickerOptions();
                    InvalidateRect(GetDlgItem(hwnd, BTN_CLICK_TARGET), NULL, FALSE);
                    break;

                case CHK_CONTINUOUS:
                    g_app.continuous = !g_app.continuous;
                    InvalidateRect(GetDlgItem(hwnd, CHK_CONTINUOUS), NULL, FALSE);
                    UpdateStatusDisplay();   // runtime estimate depends on it
                    break;

                case CHK_HUMANIZE:
                    g_app.humanizationEnabled = !g_app.humanizationEnabled;
                    if (g_app.engine) {
                        g_app.engine->EnableHumanization(g_app.humanizationEnabled);
                        if (g_app.humanizationEnabled)
                            g_app.engine->ConfigureHumanization(0.0, g_app.humanizationStdDev);
                    }
                    InvalidateRect(GetDlgItem(hwnd, CHK_HUMANIZE), NULL, FALSE);
                    break;

                case MENU_CUSTOMIZE_HOTKEYS: ShowCustomizeHotkeysDialog(hwnd); break;
                case MENU_ALWAYS_ON_TOP:
                    g_app.alwaysOnTop = !g_app.alwaysOnTop;
                    UpdateWindowState();
                    break;
                case MENU_REOPEN_LAST:
                    g_app.reopenLastMacro = !g_app.reopenLastMacro;
                    break;
                case MENU_TRIM_TIMING:
                    if (ShowTrimTimingDialog(hwnd)) UpdateStatusDisplay();
                    break;
                case MENU_CLEAR_RECORDING:
                    if (g_app.engine && !RefuseClear(hwnd) && OfferToSaveRecording(hwnd) && !RefuseClear(hwnd))
                        g_app.engine->ClearRecording();
                    UpdateStatusDisplay();
                    break;
                case MENU_CREATE_SHORTCUT:
                    CreatePlayShortcut(hwnd, g_app.lastMacroPath);
                    break;
                case MENU_ABOUT:
                    ShowAboutDialog(hwnd);
                    break;
            }
            // Every choice, toggle, hotkey change and opened or saved macro
            // above lands here. SaveSettings writes only when something changed.
            SaveSettings();
            break;
        }

        case WM_DRAWITEM: {
            DRAWITEMSTRUCT* dis = (DRAWITEMSTRUCT*)lParam;
            if (dis->CtlType == ODT_BUTTON) {
                if (dis->CtlID == CHK_CONTINUOUS)
                    DrawToggle(dis, L"Loop continuously", g_app.continuous);
                else if (dis->CtlID == CHK_HUMANIZE)
                    DrawToggle(dis, L"Humanize timing", g_app.humanizationEnabled);
                else if (dis->CtlID == BTN_CLICK_BUTTON)
                    DrawKeyField(dis, ClickButtonText());
                else if (dis->CtlID == BTN_CLICK_COUNT)
                    DrawKeyField(dis, ClickCountText());
                else if (dis->CtlID == BTN_CLICK_TARGET) {
                    wchar_t target[48];
                    ClickTargetText(target, 48);
                    DrawKeyField(dis, target);
                }
                else
                    DrawFlowButton(dis);
                return TRUE;
            }
            break;
        }

        case WM_TIMER:
            if (wParam == TIMER_STATUS_CHECK) {
                if (g_app.isPlaying && g_app.engine && !g_app.engine->IsPlaybackActive()) {
                    g_app.isPlaying = false;
                    ShowStateInTitle(hwnd);
                    UpdateStatusDisplay();
                }
                // A FLOW started by --play closes when its run ends, however
                // it ended.
                if (g_closeAfterPlay && !g_app.isPlaying) {
                    g_closeAfterPlay = false;
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                // The clicker stops by itself once it reaches its click limit.
                if (g_app.isClicking && g_app.engine && !g_app.engine->IsClickerActive()) {
                    g_app.isClicking = false;
                    UpdateStatusDisplay();
                }
            }
            break;

        case WM_HOTKEY:
            // The hotkey dialog's fields take the keys it holds; Stop still ends what is running.
            if (UseOfHotkey(HotkeyDialogOpen(), wParam == HOTKEY_STOP, MacroInUse() || g_app.isClicking
                            || g_app.engine->IsClickerActive()) == HotkeyUse::ToField) {
                GiveKeyToHotkeyDialog(HIWORD(lParam));
                break;
            }
            RunHotkey(FocusedControl(hwnd), [hwnd](int id) { ApplyFocusedEdit(hwnd, id); }, [hwnd, wParam] {
                if (wParam == HOTKEY_RECORD) ToggleRecording(hwnd);
                else if (wParam == HOTKEY_PLAYBACK) TogglePlayback(hwnd);
                else if (wParam == HOTKEY_CLICKER) ToggleAutoClicker();
                else if (wParam == HOTKEY_STOP) StopAll(hwnd);
            });
            break;

        case WM_DROPFILES: {
            // Any program can send this message, so nothing loads before a yes. A box that is open keeps further drops out.
            HDROP drop = (HDROP)wParam;
            wchar_t path[MAX_PATH] = {0};
            if (IsWindowEnabled(hwnd) && DragQueryFileW(drop, 0, path, MAX_PATH) && g_app.engine
                && !RefuseMacroFile(hwnd) && MayOpenDropped(hwnd, path)
                && OfferToSaveRecording(hwnd) && !RefuseMacroFile(hwnd)) {
                if (g_app.engine->LoadMacro(path)) {
                    g_app.lastMacroPath = path;
                    SaveSettings();
                    UpdateStatusDisplay();
                } else {
                    SayBadMacroFile(hwnd);
                }
            }
            DragFinish(drop);
            return 0;
        }

        case WM_COPYDATA: {
            // FLOW.exe --play, started while this window is open (see COPY_PLAY).
            const COPYDATASTRUCT* cds = (const COPYDATASTRUCT*)lParam;
            if (!cds || cds->dwData != COPY_PLAY || !cds->lpData || cds->cbData == 0
                || cds->cbData % sizeof(wchar_t) != 0 || cds->cbData > 32768 * sizeof(wchar_t))
                return PLAY_NOT_TAKEN;
            std::wstring path((const wchar_t*)cds->lpData, cds->cbData / sizeof(wchar_t));
            path.resize(wcsnlen(path.c_str(), path.size()));
            // A dialog may hold a copy of the recording to write back later. A hand-over never waits on a question.
            if (g_app.isRecording || g_app.isPlaying || g_app.engine->IsPlaybackActive()
                || !IsWindowEnabled(hwnd) || g_app.engine->HasUnsavedEvents())
                return PLAY_BUSY;
            const FlowEngine::PlayLoad loaded = g_app.engine->LoadMacroToPlay(path);
            if (loaded == FlowEngine::PlayLoad::Invalid) return PLAY_BAD_FILE;
            if (loaded == FlowEngine::PlayLoad::Empty) return PLAY_EMPTY;
            g_app.lastMacroPath = path;
            SaveSettings();
            TogglePlayback(hwnd);
            return PLAY_STARTED;
        }

        case WM_QUERYENDSESSION:
            g_sessionEnding = true;
            return TRUE;

        case WM_ENDSESSION:
            if (!wParam) g_sessionEnding = false;   // the shutdown was called off
            return 0;

        case WM_CLOSE:
            if (!g_sessionEnding && !OfferToSaveRecording(hwnd)) break;
            DestroyWindow(hwnd);
            break;

        case WM_DESTROY: {
            // Remember the window position (ignore the -32000 minimized sentinel).
            // Everything else is saved as it changes, so this writes only if the
            // window moved or there is no file yet.
            RECT wr; GetWindowRect(hwnd, &wr);
            if (wr.left > -30000 && wr.top > -30000) {
                g_app.winX = wr.left; g_app.winY = wr.top; g_app.hasWinPos = true;
            }
            SaveSettings();
            KillTimer(hwnd, TIMER_STATUS_CHECK);
            PostQuitMessage(0);
            break;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return 0;
}

// ---- control creation ----

// Place every child control at the current g_scale and give the edits the
// current mono font. The only place a control's position or size is set, so
// creation and a DPI change lay the window out the same way.
void LayoutControls(HWND hwnd) {
    const int cx = Sc(CONTENT_X);
    const int contentW = Sc(CONTENT_W);
    const int footY = Sc(FOOT_Y);
    const int stopW = Sc(92), stopX = Sc(CRIGHT) - stopW;
    const int setW = Sc(84), setX = stopX - Sc(8) - setW;

    struct Place { int id, x, y, w, h; };
    const Place places[] = {
        // Section action buttons
        { BTN_RECORD,         cx, Sc(REC_BTN_Y),  contentW, Sc(HERO_H) },
        { BTN_PLAY,           cx, Sc(PLAY_BTN_Y), contentW, Sc(HERO_H) },
        { BTN_TOGGLE_CLICKER, cx, Sc(CLK_BTN_Y),  contentW, Sc(SEC_BTN_H) },
        // Inline numeric edits, right edge at CTRL_RIGHT
        { EDIT_SPEED,    Sc(CTRL_RIGHT - EDIT_W), Sc(ROW_SPEED_Y - 4),    Sc(EDIT_W), Sc(30) },
        { EDIT_LOOPS,    Sc(CTRL_RIGHT - EDIT_W), Sc(ROW_LOOPS_Y - 4),    Sc(EDIT_W), Sc(30) },
        { EDIT_INTERVAL,    Sc(CLK_COL1_RIGHT - 70), Sc(ROW_INTERVAL_Y - 4), Sc(70), Sc(30) },
        { EDIT_JITTER,      Sc(CTRL_RIGHT - 70),     Sc(ROW_INTERVAL_Y - 4), Sc(70), Sc(30) },
        { EDIT_CLICK_LIMIT, Sc(CTRL_RIGHT - 70),     Sc(ROW_TARGET_Y - 4),   Sc(70), Sc(30) },
        // Clicker choice fields: owner-draw, so each covers the whole pill
        // PaintUI draws around an edit (5 wider each side, 3 taller).
        { BTN_CLICK_BUTTON, Sc(CLK_COL1_RIGHT - 80 - 5),  Sc(ROW_BUTTON_Y - 4 - 3), Sc(80 + 10),  Sc(36) },
        { BTN_CLICK_COUNT,  Sc(CTRL_RIGHT - 70 - 5),      Sc(ROW_BUTTON_Y - 4 - 3), Sc(70 + 10),  Sc(36) },
        { BTN_CLICK_TARGET, Sc(CLK_COL1_RIGHT - 110 - 5), Sc(ROW_TARGET_Y - 4 - 3), Sc(110 + 10), Sc(36) },
        // Toggle switches, aligned with the edits
        { CHK_CONTINUOUS, cx, Sc(ROW_CONT_Y - 4), Sc(CTRL_W), Sc(30) },
        { CHK_HUMANIZE,   cx, Sc(ROW_HUM_Y - 4),  Sc(CTRL_W), Sc(30) },
        // Footer: Open+Save grouped left, Settings+Stop All grouped right
        { BTN_OPEN,     cx,           footY, Sc(80), Sc(FOOT_H) },
        { BTN_SAVE,     cx + Sc(88),  footY, Sc(80), Sc(FOOT_H) },
        { BTN_SETTINGS, setX,         footY, setW,   Sc(FOOT_H) },
        { BTN_STOP_ALL, stopX,        footY, stopW,  Sc(FOOT_H) },
    };
    for (const Place& p : places) {
        HWND c = GetDlgItem(hwnd, p.id);
        if (c) SetWindowPos(c, NULL, p.x, p.y, p.w, p.h, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    const int edits[] = { EDIT_SPEED, EDIT_LOOPS, EDIT_INTERVAL, EDIT_JITTER, EDIT_CLICK_LIMIT };
    for (int id : edits)
        SendDlgItemMessageW(hwnd, id, WM_SETFONT, (WPARAM)g_fonts.mono, TRUE);
}

// Rebuild everything sized for a DPI: g_scale, the fonts and the layout. The
// controls get the new fonts before the old ones are deleted.
void ApplyDpi(HWND hwnd, UINT dpi) {
    SetScaleFromDpi(dpi);
    UiFonts old = g_fonts;
    CreateUiFonts(g_fonts);
    LayoutControls(hwnd);
    DeleteUiFonts(old);
}

void CreateControls(HWND hwnd) {
    HINSTANCE hi = GetModuleHandle(NULL);

    // Section action buttons (visual weight resolved per-state in DrawFlowButton)
    CreateFlowButton(hwnd, BTN_RECORD, 0, 0, 0, 0, L"Start / stop recording");
    CreateFlowButton(hwnd, BTN_PLAY, 0, 0, 0, 0, L"Play the recorded macro");
    CreateFlowButton(hwnd, BTN_TOGGLE_CLICKER, 0, 0, 0, 0, L"Start / stop the auto-clicker");

    // Inline numeric edits: borderless, monospace, right-aligned.
    // Pill + hover/focus affordance is painted in PaintUI; hover tracked via InputEditProc.
    auto makeEdit = [&](int id, DWORD extra) {
        HWND e = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_RIGHT | extra,
            0, 0, 0, 0, hwnd, (HMENU)(LONG_PTR)id, hi, NULL);
        SetWindowSubclass(e, InputEditProc, 0, 0);
    };
    makeEdit(EDIT_SPEED,    0);
    makeEdit(EDIT_LOOPS,    ES_NUMBER);
    makeEdit(EDIT_INTERVAL, ES_NUMBER);
    makeEdit(EDIT_JITTER,      ES_NUMBER);
    makeEdit(EDIT_CLICK_LIMIT, ES_NUMBER);

    // Clicker choice fields (owner-draw pills; a click opens their menu)
    CreateFlowButton(hwnd, BTN_CLICK_BUTTON, 0, 0, 0, 0, L"Mouse button to click");
    CreateFlowButton(hwnd, BTN_CLICK_COUNT,  0, 0, 0, 0, L"Single, double or triple click");
    HWND target = CreateFlowButton(hwnd, BTN_CLICK_TARGET, 0, 0, 0, 0,
                                   L"Cursor or a fixed point. Drag from here to pick the point.");
    SetWindowSubclass(target, TargetFieldProc, 0, 0);

    // Toggle switches (owner-draw; label left + switch right)
    CreateFlowButton(hwnd, CHK_CONTINUOUS, 0, 0, 0, 0, L"Repeat playback until stopped");
    CreateFlowButton(hwnd, CHK_HUMANIZE,   0, 0, 0, 0, L"Add small random timing variance");

    // Footer
    CreateFlowButton(hwnd, BTN_OPEN, 0, 0, 0, 0, L"Open a saved macro (.rec)");
    CreateFlowButton(hwnd, BTN_SAVE, 0, 0, 0, 0, L"Save the current macro");
    CreateFlowButton(hwnd, BTN_SETTINGS, 0, 0, 0, 0, L"Hotkeys, always-on-top, about");
    CreateFlowButton(hwnd, BTN_STOP_ALL, 0, 0, 0, 0, L"Stop everything");

    LayoutControls(hwnd);

    // Initialize edit values from state
    wchar_t buf[32];
    swprintf(buf, 32, L"%g", g_app.playbackSpeed); SetDlgItemTextW(hwnd, EDIT_SPEED, buf);
    swprintf(buf, 32, L"%d", g_app.loopCount);      SetDlgItemTextW(hwnd, EDIT_LOOPS, buf);
    swprintf(buf, 32, L"%d", g_app.clickInterval);  SetDlgItemTextW(hwnd, EDIT_INTERVAL, buf);
    swprintf(buf, 32, L"%d", g_app.clickJitter);    SetDlgItemTextW(hwnd, EDIT_JITTER, buf);
    swprintf(buf, 32, L"%d", g_app.clickLimit);     SetDlgItemTextW(hwnd, EDIT_CLICK_LIMIT, buf);

    // Play is disabled until a macro exists
    EnableWindow(GetDlgItem(hwnd, BTN_PLAY),
                 g_app.engine && g_app.engine->GetEventCount() > 0);
}

// ---- entry point ----

// The command line, split the way Windows splits it.
static LaunchArgs ReadLaunchArgs() {
    LaunchArgs args;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        args = ParseLaunchArgs(argc, argv);
        LocalFree(argv);
    }
    return args;
}

// Give `macro` to the FLOW window already open, if there is one. Returns
// true when there was one, having told the user if it did not start the run.
// The lookup needs the startup lock; once a window is found, the lock goes.
static bool HandPlayToOpenWindow(const std::wstring& macro, StartupLock& startup) {
    HWND open = FindWindowW(L"FLOW_Modern", NULL);
    if (!open) return false;
    startup.Release();
    COPYDATASTRUCT cds = {};
    cds.dwData = COPY_PLAY;
    cds.cbData = (DWORD)((macro.size() + 1) * sizeof(wchar_t));
    cds.lpData = (void*)macro.c_str();
    DWORD_PTR result = 0;
    const LRESULT reply = SendMessageTimeoutW(open, WM_COPYDATA, 0, (LPARAM)&cds,
                                              SMTO_ABORTIFHUNG, 5000, &result)
        ? (LRESULT)result : PLAY_NOT_TAKEN;
    if (reply == PLAY_BUSY) {
        MessageBoxW(NULL, L"FLOW is recording, playing, has a dialog open or has an unsaved recording. "
                    L"Finish that, then start the shortcut again.",
                    L"FLOW", MB_OK | MB_ICONWARNING);
    } else if (reply == PLAY_BAD_FILE || reply == PLAY_EMPTY) {
        MessageBoxW(NULL, PlayLoadFailure(reply == PLAY_EMPTY, macro).c_str(),
                    L"FLOW", MB_OK | MB_ICONWARNING);
    } else if (reply != PLAY_STARTED) {
        MessageBoxW(NULL, L"FLOW is open but did not take the macro. "
                    L"Close FLOW and start the shortcut again.",
                    L"FLOW", MB_OK | MB_ICONWARNING);
    }
    return true;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    // FLOW.exe --play "x.rec": play it in the open FLOW, or in this one, which
    // then stays minimised and closes when the run ends.
    const LaunchArgs launch = ReadLaunchArgs();
    if (launch.invalid) {
        MessageBoxW(NULL, L"Usage: FLOW.exe --play \"macro.rec\"", L"FLOW", MB_OK | MB_ICONINFORMATION);
        return 1;
    }
    StartupLock startup(STARTUP_LOCK, STARTUP_WAIT_MS);
    std::wstring playMacro;
    if (launch.play) {
        // The open FLOW may run in another folder, so it gets the full path.
        wchar_t full[32768];
        const DWORD n = GetFullPathNameW(launch.macro.c_str(), 32768, full, NULL);
        playMacro = (n > 0 && n < 32768) ? std::wstring(full) : launch.macro;
        if (HandPlayToOpenWindow(playMacro, startup)) return 0;
    }

    // High-DPI awareness for crisp rendering
    typedef BOOL(WINAPI* SetProcessDpiAwarenessContextFunc)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = LoadLibraryA("user32.dll");
    if (user32) {
        auto setDpiFunc = (SetProcessDpiAwarenessContextFunc)(void*)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        if (setDpiFunc) setDpiFunc(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        FreeLibrary(user32);
    }

    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken = 0;
    if (Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, NULL) != Gdiplus::Ok) {
        // The entire UI is GDI+-rendered; without it the window can't draw, so
        // fail loudly instead of showing a broken/blank window.
        MessageBoxW(NULL, L"Failed to initialize graphics (GDI+).", L"Error", MB_OK | MB_ICONERROR);
        return 1;
    }

    INITCOMMONCONTROLSEX icex = {};
    icex.dwSize = sizeof(INITCOMMONCONTROLSEX);
    icex.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icex);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;  // painted in WM_PAINT
    wc.lpszClassName = L"FLOW_Modern";
    wc.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APPICON));
    wc.hIconSm = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APPICON));

    if (!RegisterClassExW(&wc)) {
        MessageBoxW(NULL, L"Window registration failed!", L"Error", MB_OK | MB_ICONERROR);
        return 1;
    }

    // Load persisted settings up front so the saved window position is available
    // before the window is created.
    LoadSettings();

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    int posX = 0, posY = 0, winW = 0, winH = 0;

    // Size the frame for a DPI with the DPI-aware frame calculation, so the
    // client area is exactly the size we lay out for. Then restore the saved
    // window position, clamped into its monitor's work area so it can never be
    // stranded off-screen or under the taskbar; otherwise center on the
    // primary monitor.
    auto planWindow = [&](UINT dpi) {
        SIZE ws = WindowSizeForClient(ScAt(CLIENT_W, dpi), ScAt(CLIENT_H, dpi), style, 0, dpi);
        winW = ws.cx;
        winH = ws.cy;
        // Centre in the primary monitor's work area, not the whole screen: at
        // 125% on a 1080p screen the window is nearly as tall as the space
        // above the taskbar, and centring on the screen puts its foot under it.
        RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        posX = work.left + (work.right - work.left - winW) / 2;
        posY = work.top + (work.bottom - work.top - winH) / 2;
        if (posY < work.top) posY = work.top;   // taller than the work area: keep the caption on screen
        if (g_app.hasWinPos) {
            // The monitor the saved rectangle lands on, or the nearest one if
            // it is gone. The rectangle is moved onto the desktop first, so a
            // hand-edited position cannot overflow it. The monitor's work area
            // leaves out the taskbar; the whole desktop stands in only if the
            // monitor cannot be read.
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            RECT area = { vx, vy, vx + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                          vy + GetSystemMetrics(SM_CYVIRTUALSCREEN) };
            RECT saved = RectOnDesktop(g_app.winX, g_app.winY, winW, winH, area);
            MONITORINFO mi = {};
            mi.cbSize = sizeof(mi);
            HMONITOR mon = MonitorFromRect(&saved, MONITOR_DEFAULTTONEAREST);
            if (mon && GetMonitorInfoW(mon, &mi)) area = mi.rcWork;
            POINT p = ClampIntoArea(g_app.winX, g_app.winY, winW, winH, area);
            posX = p.x;
            posY = p.y;
        }
    };

    // Lay out for the monitor the window opens on, not the primary one: plan
    // at the system DPI, look up the monitor that rectangle lands on, and plan
    // again at that monitor's DPI when it differs.
    UINT dpi = SystemDpi();
    planWindow(dpi);
    RECT planned = { posX, posY, posX + winW, posY + winH };
    UINT monitorDpi = DpiForRect(planned);
    if (monitorDpi != dpi) {
        dpi = monitorDpi;
        planWindow(dpi);
    }
    SetScaleFromDpi(dpi);
    CreateUiFonts(g_fonts);

    g_app.hwnd = CreateWindowExW(0, L"FLOW_Modern", L"FLOW",
        style, posX, posY, winW, winH, NULL, NULL, hInstance, NULL);

    if (!g_app.hwnd) {
        MessageBoxW(NULL, L"Window creation failed!", L"Error", MB_OK | MB_ICONERROR);
        return 1;
    }

    // The window's own DPI has the last word; if Windows placed it on a monitor
    // with another scale, rebuild for that one and resize to match.
    UINT windowDpi = DpiForWindow(g_app.hwnd);
    if (windowDpi != CurrentDpi()) {
        ApplyDpi(g_app.hwnd, windowDpi);
        SIZE ws = WindowSizeForClient(Sc(CLIENT_W), Sc(CLIENT_H), style, 0, windowDpi);
        SetWindowPos(g_app.hwnd, NULL, 0, 0, ws.cx, ws.cy,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        // The new size grows from the top-left corner, which can push the
        // window's foot under the taskbar. Clamp it back into its monitor's
        // work area, as the saved position is.
        RECT wr;
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromWindow(g_app.hwnd, MONITOR_DEFAULTTONEAREST);
        if (GetWindowRect(g_app.hwnd, &wr) && mon && GetMonitorInfoW(mon, &mi)) {
            POINT p = ClampIntoArea(wr.left, wr.top, wr.right - wr.left,
                                    wr.bottom - wr.top, mi.rcWork);
            if (p.x != wr.left || p.y != wr.top) {
                SetWindowPos(g_app.hwnd, NULL, p.x, p.y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }
    DragAcceptFiles(g_app.hwnd, TRUE);  // accept .rec files dropped onto the window
    // FLOW runs elevated, so a drop from a normal Explorer needs these let through.
    for (UINT msg : DROP_MESSAGES) ChangeWindowMessageFilterEx(g_app.hwnd, msg, MSGFLT_ALLOW, NULL);

    g_app.engine = new FlowEngine();

    // Apply persisted settings (loaded above) to the engine.
    g_app.engine->SetPlaybackSpeed(g_app.playbackSpeed);
    g_app.engine->EnableHumanization(g_app.humanizationEnabled);
    g_app.engine->ConfigureHumanization(0.0, g_app.humanizationStdDev);

    std::wstring reopenFailure;
    if (launch.play) {
        // A run from a shortcut leaves the last macro setting as it was.
        const FlowEngine::PlayLoad loaded = g_app.engine->LoadMacroToPlay(playMacro);
        if (loaded != FlowEngine::PlayLoad::Loaded) {
            MessageBoxW(NULL, PlayLoadFailure(loaded == FlowEngine::PlayLoad::Empty, playMacro).c_str(),
                        L"FLOW", MB_OK | MB_ICONWARNING);
            delete g_app.engine;
            return 1;
        }
    } else if (g_app.reopenLastMacro && !g_app.lastMacroPath.empty()) {
        // Optionally reopen the last macro so playback is ready immediately on launch.
        reopenFailure = ReopenFailure(g_app, g_app.engine->LoadMacro(g_app.lastMacroPath));
    }

    // Probe input-hook access at startup so we can fail fast with a clear message
    // if not elevated. The hooks are then released immediately and re-installed
    // on demand only while recording (see StartRecording), so FLOW adds no
    // overhead to system-wide input while idle, playing back, or auto-clicking.
    if (!g_app.engine->InstallHooks()) {
        MessageBoxW(NULL, L"Failed to install input hooks!\n\nRun as Administrator.",
            L"Error", MB_OK | MB_ICONERROR);
        delete g_app.engine;
        return 1;
    }
    g_app.engine->UninstallHooks();

    std::string takenHotkey;
    const bool hotkeysRegistered = RegisterHotkeys(&takenHotkey);
    CreateControls(g_app.hwnd);
    UpdateWindowState();

    SetTimer(g_app.hwnd, TIMER_STATUS_CHECK, 100, NULL);
    // Minimised and without focus for a --play run, so the window covers
    // nothing the macro clicks on and the keys it types go where they did.
    ShowWindow(g_app.hwnd, launch.play ? SW_SHOWMINNOACTIVE : nCmdShow);
    UpdateWindow(g_app.hwnd);
    if (launch.play) {
        g_closeAfterPlay = true;
        TogglePlayback(g_app.hwnd);
    }

    // The window answers a handed-over file from here on.
    startup.Release();
    // Named after the lock goes, so a second start is not kept waiting; the box makes the window busy to it.
    if (TellTakenAtStart(hotkeysRegistered, launch.play)) ShowHotkeyTaken(g_app.hwnd, takenHotkey);
    if (!reopenFailure.empty()) MessageBoxW(g_app.hwnd, reopenFailure.c_str(), L"FLOW", MB_OK | MB_ICONWARNING);

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        if (!IsDialogMessage(g_app.hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }

    UnregisterHotkeys();
    KillTimer(g_app.hwnd, TIMER_STATUS_CHECK);
    g_app.engine->UninstallHooks();
    delete g_app.engine;

    DeleteUiFonts(g_fonts);
    Gdiplus::GdiplusShutdown(gdiplusToken);

    return (int)msg.wParam;
}
