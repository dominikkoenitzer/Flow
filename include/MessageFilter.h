/**
 * @file MessageFilter.h
 * @brief The messages FLOW's window takes from a process less elevated than it.
 *
 * FLOW runs as Administrator, and Windows keeps messages from a less elevated
 * process away from its window. A .rec dragged from a normal Explorer window
 * arrives as WM_DROPFILES, with the file list carried by WM_COPYGLOBALDATA, so
 * the window lets those two through and nothing else. WM_COPYDATA stays
 * blocked, which the `--play` handoff in main.cpp relies on.
 */
#pragma once

#include <windows.h>

namespace flow {

/** WM_COPYGLOBALDATA, which the Windows headers do not name. */
constexpr UINT COPY_GLOBAL_DATA = 0x0049;

/** What the main window lets through from a less elevated process. */
constexpr UINT DROP_MESSAGES[] = {WM_DROPFILES, COPY_GLOBAL_DATA};

}  // namespace flow
