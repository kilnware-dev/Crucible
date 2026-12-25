#include "driver/command_line.hpp"
#include "driver/daemon/daemon.hpp"
#include "backend/llvm/backend.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

int run_command_line(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    return driver::daemon::dispatch(argc, argv, &backend::compile);
}
