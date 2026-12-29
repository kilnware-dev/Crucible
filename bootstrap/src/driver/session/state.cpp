#include "intermediate/native_symbol.hpp"
#include "driver/compilation_session.hpp"
#include "core/native_target.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/ast/builder.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/ast_lowerer.hpp"

#include <algorithm>
#include <set>
#include <vector>
#include <atomic>
#include <exception>
#include <thread>

namespace driver {

CompilationSession::CompilationSession(ArtifactEmitter emitter)
    : identifiers(std::make_shared<IdentifierTable>()), emitter(emitter) {}

RevisionID CompilationSession::open_project(ProjectSettings settings) {
    std::lock_guard lock(mutex);
    if (settings.entry.empty()) throw std::invalid_argument("project entry is empty");
    auto target = settings.target;
    target.optimization = "backend-default";
    target.debug = false;
    target.triple = "host";
    if (target != TargetSettings{} || (settings.target.optimization != "backend-default"&&settings.target.optimization != "O0"&&settings.target.optimization != "O2"))
        throw std::invalid_argument("unsupported host target configuration");
    const auto triple = core::resolve_target_triple(settings.target.triple);
    if (!core::supported_target_triple(triple))
        throw std::invalid_argument("unsupported target triple: " + settings.target.triple);
    if (settings.linux_link) {
        if (!triple.isOSLinux() || !core::x64_windows_linux_target(triple))
            throw std::invalid_argument("explicit Linux linker configuration requires an x86-64 Linux/GNU target");
        if (settings.linux_link->linker.empty() || settings.linux_link->sysroot.empty() ||
            settings.linux_link->crt_directory.empty() || settings.linux_link->dynamic_linker.empty())
            throw std::invalid_argument("Linux linking requires linker, sysroot, crt-directory and dynamic-linker");
        settings.linux_link->linker = std::filesystem::absolute(settings.linux_link->linker).lexically_normal();
        settings.linux_link->sysroot = frontend::SourceFileTable::canonicalize(settings.linux_link->sysroot);
    }
    if (!core::native_target_matches(triple)) {
        // Reserved implicit OS defines describe the selected target, not the
        // host bootstrap. All explicit Cinnabar marker types remain untouched.
        settings.defines.erase("WINDOWS");
        settings.defines.erase("LINUX");
        settings.defines.erase("MACOS");
        const auto os = core::target_os_define(triple);
        if (!os.empty()) settings.defines.emplace(os);
    }
    frontend::select_test_build(settings.defines, settings.tests == true);
    if (settings.target.triple != "host") settings.target.triple = triple.str();
    settings.entry = frontend::SourceFileTable::canonicalize(settings.entry);
    if (settings.generated_interface_cache.empty())
        settings.generated_interface_cache = settings.entry.parent_path() / ".build" / ".crucible-generated";
    settings.generated_interface_cache = frontend::SourceFileTable::canonicalize(settings.generated_interface_cache);
    for (auto& directory : settings.source_paths)
        directory = frontend::SourceFileTable::canonicalize(directory);
    for (auto& path:settings.sources)path = frontend::SourceFileTable::canonicalize(path);
    for (auto& path:settings.include_paths)path = frontend::SourceFileTable::canonicalize(path);
    for (auto& path:settings.library_paths)path = frontend::SourceFileTable::canonicalize(path);
    for (auto& path:settings.provider_paths)path = frontend::SourceFileTable::canonicalize(path);
    for (auto& provider:settings.providers)provider.path = frontend::SourceFileTable::canonicalize(provider.path);
    for (auto& [name, path]:settings.project_libraries)path = frontend::SourceFileTable::canonicalize(path);
    if (!settings.foreign_link.empty())settings.foreign_link = frontend::SourceFileTable::canonicalize(settings.foreign_link);
    if (!settings.foreign_runtime.empty())settings.foreign_runtime = frontend::SourceFileTable::canonicalize(settings.foreign_runtime);
    project = std::move(settings);
    identifiers = std::make_shared<IdentifierTable>();
    return documents.reset();
}

RevisionID CompilationSession::update_document(const std::filesystem::path& path, std::string contents) {
    std::lock_guard lock(mutex);
    if (!project) throw std::logic_error("no open project");
    return documents.update(path, std::move(contents));
}

RevisionID CompilationSession::remove_document(const std::filesystem::path& path) {
    std::lock_guard lock(mutex);
    if (!project) throw std::logic_error("no open project");
    return documents.remove(path);
}

RevisionID CompilationSession::close_document(const std::filesystem::path& path) {
    std::lock_guard lock(mutex);
    if (!project) throw std::logic_error("no open project");
    return documents.close(path);
}

void CompilationSession::close_project() {
    std::lock_guard lock(mutex);
    project.reset();
    documents.reset();
    identifiers = std::make_shared<IdentifierTable>();
}

RevisionID CompilationSession::revision() const {
    std::lock_guard lock(mutex);
    return documents.revision();
}

CompilationResult CompilationSession::check(core::DiagnosticOptions diagnostics, std::stop_token cancellation) {
    return compile(CompileRequest{.diagnostics = std::move(diagnostics), .cancellation = cancellation, .run_external_tools = true});
}

CompilationResult CompilationSession::validate(core::DiagnosticOptions diagnostics, std::stop_token cancellation) {
    return compile(CompileRequest{.diagnostics = std::move(diagnostics), .cancellation = cancellation, .validate_intermediate = true, .run_external_tools = true});
}

CompilationResult CompilationSession::request_artifact(backend::ArtifactKind artifact, std::filesystem::path output,
                                                        core::DiagnosticOptions diagnostics, std::stop_token cancellation) {
    return compile(CompileRequest{.diagnostics = std::move(diagnostics), .artifact = artifact, .output = std::move(output), .cancellation = cancellation, .run_external_tools = true});
}

} // namespace driver
