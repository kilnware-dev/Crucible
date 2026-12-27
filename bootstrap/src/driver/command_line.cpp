#include "driver/command_line.hpp"
#include "driver/daemon/daemon.hpp"
#include "backend/llvm/backend.hpp"
#include "core/version.hpp"
#include "frontend/edition.hpp"
#include "frontend/library/format.hpp"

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
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "Crucible " << crucible_version << '\n'
                  << "Cinnabar edition " << frontend::language_edition << '\n'
                  << "CBI format: " << frontend::library::cbi_schema << '\n';
        return 0;
    }
    return driver::daemon::dispatch(argc, argv, &backend::compile);
}
