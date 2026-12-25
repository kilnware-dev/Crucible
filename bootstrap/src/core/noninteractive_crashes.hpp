#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef _MSC_VER
#include <cstdlib>
#include <cstdio>
#include <crtdbg.h>
#endif
#endif

#if defined(_WIN32) && defined(_MSC_VER) && defined(_DEBUG)
// A file-only CRT report would otherwise let _ASSERT/_ASSERTE continue.
// Keep them fatal in automated runs, including wide debug reports.
inline int __cdecl noninteractive_debug_report(int type, char* message, int*) {
    if (type == _CRT_ASSERT) {
        std::fputs(message ? message : "MSVC debug assertion failed", stderr);
        std::fputc('\n', stderr);
        std::fflush(stderr);
        std::abort();
    }
    return 0;
}

inline int __cdecl noninteractive_debug_report_wide(int type, wchar_t* message, int*) {
    if (type == _CRT_ASSERT) {
        std::fprintf(stderr, "%ls\n", message ? message : L"MSVC debug assertion failed");
        std::fflush(stderr);
        std::abort();
    }
    return 0;
}
#endif

inline bool noninteractive_crashes_requested() {
#ifdef _WIN32
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"CRUCIBLE_NONINTERACTIVE_TESTS", value, 2) == 1 && value[0] == L'1';
#else
    return false;
#endif
}

inline void configure_noninteractive_crashes() {
#ifdef _WIN32
    // Keep exception/abort handling enabled, but never ask for GUI input.
    // The error mode is also inherited by processes started by Crucible.
    SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#ifdef _MSC_VER
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(_WRITE_ABORT_MSG, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#ifdef _DEBUG
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    if (_CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, noninteractive_debug_report) < 0 ||
        _CrtSetReportHookW2(_CRT_RPTHOOK_INSTALL, noninteractive_debug_report_wide) < 0) {
        std::fputs("could not install non-interactive CRT report hooks\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
#endif
#endif
#endif
}
