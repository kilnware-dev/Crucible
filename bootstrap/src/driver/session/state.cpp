#include "intermediate/native_symbol.hpp"
#include "driver/compilation_session.hpp"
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
    auto target = settings.target; target.optimization = "backend-default";
    if (target != TargetSettings{} || (settings.target.optimization != "backend-default"&&settings.target.optimization != "O0"&&settings.target.optimization != "O2"))
        throw std::invalid_argument("unsupported host target configuration");
    settings.entry = frontend::SourceFileTable::canonicalize(settings.entry);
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
    return compile(CompileRequest{std::move(diagnostics), {}, {}, cancellation});
}

CompilationResult CompilationSession::validate(core::DiagnosticOptions diagnostics, std::stop_token cancellation) {
    return compile(CompileRequest{std::move(diagnostics), {}, {}, cancellation, true});
}

CompilationResult CompilationSession::request_artifact(backend::ArtifactKind artifact, std::filesystem::path output,
                                                        core::DiagnosticOptions diagnostics, std::stop_token cancellation) {
    return compile(CompileRequest{std::move(diagnostics), artifact, std::move(output), cancellation});
}

} // namespace driver
