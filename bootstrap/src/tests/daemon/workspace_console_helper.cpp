// A small standalone Windows harness. It invokes the actual launcher event
// and console helper, but deliberately does not compile or parse a manifest.
#include "driver/daemon/workspace_console.hpp"
#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc != 4 || std::string_view(argv[1]) != "--workspace-console") { return 2; }
    const std::string token(argv[2]);
    driver::daemon::WorkspaceFailureEvent failure(std::wstring(token.begin(), token.end()));
    if (const auto* error = failure.error()) {
        std::cerr << error << '\n';
        return 2;
    }
    const auto scenario = std::filesystem::path(argv[3]).filename();
    if (scenario == "bad.yaml") {
        std::cerr << "Crucible manifest: simulated startup failure\n";
        return failure.finish(2, false);
    }
    if (scenario == "late.yaml") { return failure.finish(2, true); }
    // Simulate entering the successful interactive workspace.
    std::string line;
    std::getline(std::cin, line);
    return failure.finish(0, true);
}
