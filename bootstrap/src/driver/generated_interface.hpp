#pragma once

#include "frontend/library/interface.hpp"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>

namespace driver {

// The enclosing compilation owns these files until the generated interface
// and its native archive have been consumed. Generated paths are not watched
// project inputs: the original source and configured tools are.
struct GeneratedInterfaceFiles {
    std::filesystem::path directory;
    std::filesystem::path declarations;
    std::filesystem::path object;
    std::filesystem::path archive;
    std::filesystem::path interface_file;
    std::string identity;
    std::shared_ptr<const std::string> declaration_bytes, object_bytes;

    GeneratedInterfaceFiles() = default;
    GeneratedInterfaceFiles(const GeneratedInterfaceFiles&) = delete;
    GeneratedInterfaceFiles& operator=(const GeneratedInterfaceFiles&) = delete;
    ~GeneratedInterfaceFiles();
};

// Resolve and capture the actual tool without executing it (also used by passive analysis).
core::Result<std::string> resolve_interface_tool(const std::string& generator,
    const frontend::library::Read& capture_input);

// Invoke the explicitly configured generator on a captured source snapshot.
// The generator writes self-contained Cinnabar declarations and a target-native
// relocatable object. The ordinary static target pipeline materializes CBI + archive.
// Secondary generator inputs are not supported by this initial protocol.
core::Result<std::unique_ptr<GeneratedInterfaceFiles>> generate_interface_files(
    const std::string& generator,
    const std::filesystem::path& source, std::string_view contents,
    std::string_view target_triple, std::string_view identity,
    const frontend::library::Read& capture_input, std::stop_token stop);

}
