/**
 * @file NumberFields.h
 * @brief The main window's number fields, and when a hotkey takes their value.
 *
 * A number field's value is read when the field loses focus. A global hotkey
 * leaves the focus where it was, so it takes the focused field's value before
 * it acts. Text without a number keeps the field's previous value. No Windows
 * calls, so the tests can check it without a window.
 */
#pragma once

#include "AppState.h"

#include <algorithm>
#include <cwchar>
#include <string>

namespace flow::ui {

/** Whether `id` is Speed, Loops, Interval, Jitter or the click limit. */
inline bool IsNumberField(int id) {
    return id == EDIT_SPEED || id == EDIT_LOOPS || id == EDIT_INTERVAL
        || id == EDIT_JITTER || id == EDIT_CLICK_LIMIT;
}

/** The whole number at the start of `text`, held to [lo, hi], or `previous` when the text does not start with one. */
inline long WholeFieldValue(const wchar_t* text, long previous, long lo, long hi) {
    wchar_t* end = nullptr;
    const long v = std::wcstol(text, &end, 10);
    if (end == text) return previous;
    return v < lo ? lo : v > hi ? hi : v;
}

/** The speed typed in `text` as ParseSpeedText reads it, or `previous` when the text does not start with a number. */
inline double SpeedFieldValue(const wchar_t* text, double previous) {
    std::wstring s(text);
    std::replace(s.begin(), s.end(), L',', L'.');
    wchar_t* end = nullptr;
    std::wcstod(s.c_str(), &end);
    return end == s.c_str() ? previous : flow::ParseSpeedText(text);
}

/**
 * Runs a hotkey's command `act`. When the control with ID `focusedId` is a
 * number field, `apply` takes its typed value first, so a value typed but not
 * yet left counts, as it does when a button is clicked.
 */
template <class Apply, class Act>
void RunHotkey(int focusedId, Apply apply, Act act) {
    if (IsNumberField(focusedId)) apply(focusedId);
    act();
}

}  // namespace flow::ui
