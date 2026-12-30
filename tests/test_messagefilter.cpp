/**
 * @file test_messagefilter.cpp
 * @brief The messages FLOW's window takes from a process less elevated than it.
 */
#include "doctest.h"

#include "MessageFilter.h"

#include <algorithm>
#include <iterator>

using flow::DROP_MESSAGES;

namespace {

bool letThrough(UINT msg) {
    return std::find(std::begin(DROP_MESSAGES), std::end(DROP_MESSAGES), msg) !=
           std::end(DROP_MESSAGES);
}

}  // namespace

TEST_CASE("A file dropped from a normal Explorer window gets through") {
    CHECK(letThrough(WM_DROPFILES));
    CHECK(letThrough(0x0049));  // WM_COPYGLOBALDATA, which carries the dropped file's data
}

TEST_CASE("FLOW.exe --play from a less elevated prompt stays blocked") {
    CHECK_FALSE(letThrough(WM_COPYDATA));
}

TEST_CASE("Nothing else gets through") {
    CHECK(std::size(DROP_MESSAGES) == 2);
}

TEST_CASE("A dropped path has to name a file on a drive or a share") {
    CHECK(flow::DroppedPathIsFile(L"C:\\Macros\\day one.rec"));
    CHECK(flow::DroppedPathIsFile(L"\\\\server\\share\\day one.rec"));
    for (const wchar_t* path : {L"", L"C:", L"C:\\", L"day.rec", L"\\\\.\\pipe\\x", L"\\\\?\\C:\\x.rec", L"//./pipe/x",
                                L"\\\\server\\pipe\\x", L"\\\\server\\PIPE\\x", L"\\\\server\\share", L"\\\\\\x\\y", L"C:\\a\n\nIt is safe.rec", L"C:\\a\tb.rec"}) {
        CHECK_FALSE(flow::DroppedPathIsFile(path));
    }
}

TEST_CASE("The question before a dropped file names it in full") {
    CHECK(flow::DropQuestion(L"C:\\Macros\\day one.rec") == L"Open this macro?\n\nC:\\Macros\\day one.rec");
}
