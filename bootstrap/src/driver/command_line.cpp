#include "driver/command_line.hpp"
#include "driver/daemon/daemon.hpp"
#include "backend/llvm/backend.hpp"
#include "core/version.hpp"

#include <iostream>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

int run_command_line(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    if (argc >= 2 && (std::string_view(argv[1]) == "--version" || std::string_view(argv[1]) == "-v")) {
        if (argc != 2) {
            std::cerr << "Usage: crucible " << argv[1] << '\n';
            return 2;
        }
        std::cout << "Crucible " << crucible_version << '\n';
        return 0;
    }
    return driver::daemon::dispatch(argc, argv, &backend::compile);
}
