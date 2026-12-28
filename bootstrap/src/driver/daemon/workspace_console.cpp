#include "driver/daemon/workspace_console.hpp"

#ifdef _WIN32
#include <algorithm>
#include <iostream>
#include <string>

namespace driver::daemon {

WorkspaceFailureEvent::WorkspaceFailureEvent(std::wstring_view token) {
    if (token.size() != 32 || !std::all_of(token.begin(), token.end(), [](wchar_t ch) {
        return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
    })) {
        message = "invalid workspace console launch token";
        return;
    }
    const auto name = L"Local\\Crucible.StartupFailed." + std::wstring(token);
    value = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
    if (!value) {
        message = "workspace console startup event unavailable";
    }
}

WorkspaceFailureEvent::~WorkspaceFailureEvent() {
    if (value) { CloseHandle(value); }
}

int WorkspaceFailureEvent::finish(int code, bool interactive_started) const {
    // Once the interactive workspace has started, later failures are not startup.
    if (!value || code == 0 || interactive_started) { return code; }
    std::cerr << std::flush;
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode{};
    DWORD processes[2]{};
    // Capture eligibility before the launcher observes the failure.
    const bool retain = GetConsoleMode(input, &mode) && GetConsoleMode(output, &mode) &&
        GetConsoleMode(error, &mode) &&
        GetConsoleProcessList(processes, 2) == 1 && processes[0] == GetCurrentProcessId();
    // Always report the terminal startup outcome before considering a pause.
    if (!SetEvent(value) || !retain) { return code; }
    std::cerr << "\nCrucible startup failed. Press any key to close this window . . ." << std::flush;
    INPUT_RECORD record{};
    DWORD count{};
    while (ReadConsoleInputW(input, &record, 1, &count) && count == 1) {
        if (record.EventType == KEY_EVENT && record.Event.KeyEvent.bKeyDown) { break; }
    }
    return code;
}

} // namespace driver::daemon
#endif
