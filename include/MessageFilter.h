/**
 * @file MessageFilter.h
 * @brief The messages FLOW's window takes from a process less elevated than it.
 *
 * FLOW runs as Administrator, and Windows keeps messages from a less elevated
 * process away from its window. A .rec dragged from a normal Explorer window
 * arrives as WM_DROPFILES, with the file list carried by WM_COPYGLOBALDATA, so
 * the window lets those two through and nothing else. Windows filters by
 * message, not by sender, so any program can send such a drop, with any path.
 * main.cpp therefore asks before it opens one. WM_COPYDATA stays blocked,
 * which the `--play` handoff in main.cpp relies on.
 */
#pragma once

#include <windows.h>

#include <string>

namespace flow {

/** WM_COPYGLOBALDATA, which the Windows headers do not name. */
constexpr UINT COPY_GLOBAL_DATA = 0x0049;

/** What the main window lets through from a less elevated process. */
constexpr UINT DROP_MESSAGES[] = {WM_DROPFILES, COPY_GLOBAL_DATA};

/** Whether a dropped path names a file on a drive or a share, not a pipe, and holds no line break the question would show. */
inline bool DroppedPathIsFile(std::wstring path) {
    for (wchar_t& c : path) {
        if (c < 32) return false;
        if (c == L'/') c = L'\\';
    }
    if (path.size() > 3 && path[1] == L':' && path[2] == L'\\') return true;
    if (path.compare(0, 2, L"\\\\") != 0) return false;
    const size_t share = path.find(L'\\', 2);
    if (share == std::wstring::npos || share == 2) return false;
    const std::wstring server = path.substr(2, share - 2);
    if (server == L"." || server == L"?") return false;
    const size_t end = path.find(L'\\', share + 1);
    if (end == std::wstring::npos || end == share + 1) return false;
    return _wcsicmp(path.substr(share + 1, end - share - 1).c_str(), L"pipe") != 0;
}

/** What the window asks before it opens a dropped file. */
inline std::wstring DropQuestion(const std::wstring& path) {
    return L"Open this macro?\n\n" + path;
}

}  // namespace flow
