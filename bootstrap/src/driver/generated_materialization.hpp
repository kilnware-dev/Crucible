#pragma once

#include "driver/compilation_session.hpp"
#include "driver/generated_interface.hpp"

namespace driver {

struct GeneratedInterfaces {
    struct Entry {
        frontend::SourceFile::ID source;
        std::unique_ptr<GeneratedInterfaceFiles> files;
    };

    std::vector<Entry> entries;
    std::map<std::filesystem::path, std::shared_ptr<const std::string>> outputs;
    // Stable logical CBI/archive identities are distinct from private, per-build native copies.
    std::map<std::filesystem::path, std::filesystem::path> native_archives;

    // Output snapshots are temporary compiler products, not project inputs.
    frontend::library::Read reader(const frontend::library::Read& input) const;
    void bind_imports(frontend::SourceFileTable& sources) const;
    void bind_native_archives(intermediate::Program& program) const;
    core::Result<void> bind_private_linkage(frontend::SourceFileTable& sources, intermediate::Program& program) const;
};

core::Result<GeneratedInterfaces> prepare_generated_interfaces(
    const ProjectSettings& project, const CompileRequest& request,
    frontend::SourceFileTable& sources, frontend::library::Search& search,
    const frontend::library::Read& input, std::string_view target_triple, bool& deferred);

} // namespace driver
