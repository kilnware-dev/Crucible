#pragma once

#include "driver/compilation_session.hpp"
#include "frontend/source.hpp"

namespace driver {

// A new compilation must still discover all inputs and register source edges.
// No timestamps, hashes, local DocumentStore versions or interner IDs stand in
// for equality of the actual bytes and graph.
struct PreparedGraph {
    struct Source {
        frontend::SourceFile::ID id;
        std::filesystem::path path;
        std::string contents;
        std::vector<frontend::SourceFile::Import> imports;
        std::vector<frontend::SourceFile::ModuleImport> module_imports;
        std::vector<frontend::SourceFile::ModuleDefinition> modules;

        explicit Source(const frontend::SourceFile& file)
            : id(file.id), path(file.canonical_path), contents(file.contents),
              imports(file.imports), module_imports(file.module_imports), modules(file.modules) {}

        bool matches(const frontend::SourceFile& file) const {
            return id == file.id && path == file.canonical_path && contents == file.contents &&
                imports == file.imports && module_imports == file.module_imports && modules == file.modules;
        }
    };

    ProjectSettings settings;
    std::vector<DocumentSnapshot> inputs;
    std::vector<Source> files;
    std::vector<std::string> dependencies;
    frontend::SourceFileTable::ModuleMap library_modules;
    std::map<std::string, frontend::SourceFileTable::ModuleMap> library_scopes;

    PreparedGraph(const ProjectSettings& configuration, const DocumentStore::Capture& captured,
        const frontend::SourceFileTable& sources)
        : settings(configuration),
          dependencies(sources.library_dependencies()), library_modules(sources.library_modules),
          library_scopes(sources.library_scopes) {
        inputs.reserve(captured.inputs.size());
        for (const auto& [path, input] : captured.inputs) inputs.push_back(input);
        files.reserve(sources.size());
        for (const auto& file : sources.all()) files.emplace_back(*file);
    }

    bool matches(const ProjectSettings& configuration, const DocumentStore::Capture& capture,
        const frontend::SourceFileTable& sources) const {
        if (settings != configuration || inputs.size() != capture.inputs.size() ||
            files.size() != sources.size() || dependencies != sources.library_dependencies() ||
            library_modules != sources.library_modules || library_scopes != sources.library_scopes) return false;
        auto at = capture.inputs.begin();
        for (const auto& input : inputs) {
            const auto& current = at++->second;
            if (input.path != current.path || input.origin != current.origin ||
                input.directory_extensions != current.directory_extensions ||
                static_cast<bool>(input.contents) != static_cast<bool>(current.contents) ||
                (input.contents && *input.contents != *current.contents)) return false;
        }
        auto file = sources.all().begin();
        for (const auto& original : files) if (!original.matches(**file++)) return false;
        return true;
    }
};

// The first bounded reuse slice is deliberately narrower than ordinary
// semantic validation. CBI, generated interfaces, native inputs, test
// adapters, projections and debug bindings continue through the full path.
inline bool prepared_configuration(const ProjectSettings& settings, const CompileRequest& request,
    bool foreign_target) {
    const auto kind = request.artifact ? request.artifact : request.validation_target;
    return kind == backend::ArtifactKind::executable && request.validate_intermediate &&
        !foreign_target && !settings.target.debug &&
        (settings.target.optimization == "O0" || settings.target.optimization == "backend-default") &&
        settings.tests != true && !request.semantic_highlighting && !settings.editor_only &&
        settings.editor_projects.empty() && !settings.linux_link && settings.library_name.empty() &&
        settings.frontends.empty() && settings.interface_generators.empty() &&
        settings.foreign_link.empty() && settings.foreign_runtime.empty() && settings.native_links.empty();
}

inline bool prepared_source_graph(const frontend::SourceFileTable& sources,
    const intermediate::Program& program) {
    if (!sources.native_binding_names().empty() || !program.native_links.empty() ||
        !program.runtime_libraries.empty() || !program.foreign_sources.empty() ||
        program.debug || !program.debug_sources.empty() || program.linux_link || !program.library_name.empty()) return false;
    for (const auto& name : sources.library_dependencies())
        if (!sources.is_source_library(name)) return false;
    for (const auto& file : sources.all())
        if (file->interface_only || file->foreign_source || file->imported_library_source ||
            !file->editor_source_path.empty() || !file->library_owner.empty() ||
            file->library_dynamic || !file->library_symbols.empty()) return false;
    return true;
}

inline bool prepared_clean_diagnostics(const core::Diagnostics& diagnostics) {
    return !diagnostics.has_errors() && !diagnostics.has_warnings() && !diagnostics.has_information();
}

} // namespace driver
