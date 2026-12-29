#pragma once

#include "driver/compilation_session.hpp"

namespace driver {

inline std::filesystem::path native_output_path(std::filesystem::path output,
    const std::filesystem::path& entry, backend::ArtifactKind kind,
    bool explicit_linux_link, bool linux_object) {
    if (output.empty()) {
        output = entry;
        switch (kind) {
        case backend::ArtifactKind::executable:
            output.replace_extension(explicit_linux_link ? "" : ".exe");
            break;
        case backend::ArtifactKind::object:
            output.replace_extension(linux_object ? ".o" : ".obj");
            break;
        case backend::ArtifactKind::assembly:
            output.replace_extension(".s");
            break;
        case backend::ArtifactKind::llvm_ir:
            output.replace_extension(".ll");
            break;
        case backend::ArtifactKind::bitcode:
            output.replace_extension(".bc");
            break;
        case backend::ArtifactKind::static_library:
#ifdef _WIN32
            output.replace_extension(".lib");
#else
            output.replace_extension(".a");
#endif
            break;
        case backend::ArtifactKind::shared_library:
#ifdef _WIN32
            output.replace_extension(".dll");
#else
            output.replace_extension(".so");
#endif
            break;
        case backend::ArtifactKind::library_interface:output.replace_extension(".cbi"); break;
        }
    }
    return output;
}

// Both full lowering and exact prepared-state emission use the same
// backend path and cancellation/diagnostic accounting.
inline CompilationStatus emit_native_program(ArtifactEmitter emitter, const intermediate::Program& program,
    const IdentifierTable& identifiers, const std::filesystem::path& output, const CompileRequest& request,
    CompilationPhaseTimings& timings, core::Diagnostics& diagnostics) {
    if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
    if (request.progress) request.progress(CompilationStage::emitting_native);
    ++timings.backend_passes;
    auto compiled = emitter(program, output, *request.artifact, identifiers, timings.backend, request.cancellation);
    if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
    if (!compiled) {
        diagnostics.errors.push_back(compiled.error());
        return CompilationStatus::diagnostics_error;
    }
    return CompilationStatus::success;
}

inline void capture_debug_sources(intermediate::Program& program, const frontend::SourceFileTable& sources,
    const DocumentStore::Capture& capture) {
    program.debug = true;
    for (const auto& source : sources.all()) {
        if (source->interface_only || source->foreign_source || source->imported_library_source ||
            !source->editor_source_path.empty()) continue;
        const auto found = capture.inputs.find(source->canonical_path);
        if (found == capture.inputs.end() || !found->second.contents) continue;
        const auto& raw = found->second.contents;
        if (raw->size() != source->contents.size()) continue;
        bool identical_positions = true;
        for (usize index = 0; index < raw->size(); ++index) {
            const auto original = (*raw)[index], masked = source->contents[index];
            if (original != masked && (original == '\r' || original == '\n' || masked == '\r' || masked == '\n' || masked != ' ')) {
                identical_positions = false; break;
            }
        }
        if (identical_positions)
            program.debug_sources.emplace(source->id.index(), intermediate::Program::DebugSource {source->canonical_path, raw});
    }
}

inline void publish_runtime_libraries(const std::filesystem::path& output, backend::ArtifactKind kind,
    const std::vector<std::filesystem::path>& runtime_libraries,
    std::vector<std::filesystem::path>& companions) {
    // Runtime dependencies are deployed alongside executables and shared
    // libraries. Explicit loading is not part of this facility.
    if (kind == backend::ArtifactKind::executable || kind == backend::ArtifactKind::shared_library) {
        std::map<std::filesystem::path, std::filesystem::path> names;
        for (const auto& runtime:runtime_libraries) {
            auto destination = output.parent_path() / runtime.filename();
            auto canonical = frontend::SourceFileTable::canonicalize(destination);
            if (canonical == frontend::SourceFileTable::canonicalize(output))
                throw std::runtime_error("runtime library would overwrite target artifact");
            if (auto known = names.find(canonical); known != names.end() && known->second != runtime)
                throw std::runtime_error("runtime library filename collision");
            names[canonical] = runtime;
        }
        for (const auto& [destination, runtime]:names) {
            if (destination != runtime)std::filesystem::copy_file(runtime, destination, std::filesystem::copy_options::overwrite_existing);
            if (destination != output)companions.push_back(destination);
        }
    }
}

} // namespace driver
