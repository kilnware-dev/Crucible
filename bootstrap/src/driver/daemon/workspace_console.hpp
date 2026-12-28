#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string_view>

namespace driver::daemon {

// Private launcher handshake. A fresh event is owned by the VSIX;
// Crucible opens only the derived event with modify access.
class WorkspaceFailureEvent {
    HANDLE value{};
    const char* message{};
public:
    explicit WorkspaceFailureEvent(std::wstring_view token);
    ~WorkspaceFailureEvent();
    WorkspaceFailureEvent(const WorkspaceFailureEvent&) = delete;
    WorkspaceFailureEvent& operator=(const WorkspaceFailureEvent&) = delete;

    const char* error() const { return message; }
    int finish(int code, bool interactive_started) const;
};

} // namespace driver::daemon
#endif
