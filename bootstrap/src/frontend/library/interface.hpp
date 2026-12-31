#pragma once
#include "backend/llvm/backend.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include <map>
#include <set>
#include <span>

namespace frontend::library {
struct Type {
    Token::Kind builtin{Token::Kind::none};
    u32 pointers{};
};
struct Function {
    std::string name, symbol;
    Type result;
    std::vector<Type> parameters;
    bool discardable{};
    std::string function_abi;
};
struct SourceRecord {
    std::string contents;
    struct Import {usize file, offset; bool exported;};
    struct ModuleImport {std::string name; usize offset; bool exported;};
    std::vector<Import> imports;
    std::vector<ModuleImport> module_imports;
    std::map<usize, std::string> symbols;
};
struct Interface {
    std::string name, abi;
    std::string link_file, runtime_file;
    std::string link_fingerprint, runtime_fingerprint;
    bool foreign{};
    bool source_replay_requires_proofs{}; // source-only deferred caller obligations may not enter legacy unchecked consumers
    std::set<std::string> source_owned_globals; // qualified declaration names, producer archive has no corresponding native symbol
    std::vector<std::string> dependencies, native_packages;
    std::vector<Function> functions;
    std::map<std::string, std::vector<usize>> modules;
    std::vector<SourceRecord> sources;
    std::map<std::string, std::vector<usize>> source_modules;
    std::map<std::string,intermediate::proof::ScalarContract> scalar_contracts;
    std::map<std::string,intermediate::proof::ByteContract> byte_contracts;
    std::map<std::string,std::string> record_contracts;
    // Transient compiler-owned evidence; deliberately never encoded in CBI.
    std::map<std::string,intermediate::proof::ThreadContract> thread_contracts;
    // A native artifact compiling a directory provider privately must be
    // consumed against the same semantic provider snapshot.
    std::map<std::string,std::string> source_provider_fingerprints;
};
inline bool is_library(backend::ArtifactKind kind) {
    return kind == backend::ArtifactKind::static_library || kind == backend::ArtifactKind::shared_library;
}
std::string host_abi();
std::string encode(const Interface& value);
Interface decode(std::string_view bytes);
std::filesystem::path interface_path(const std::filesystem::path& output, std::string_view name);
std::filesystem::path link_path(const std::filesystem::path& output, backend::ArtifactKind kind);
std::string artifact_fingerprint(std::string_view contents);
bool archive_excludes_source_globals(std::string_view archive,const std::set<std::string>& forbidden_symbols);
std::string file_fingerprint(const std::filesystem::path& file);
bool valid_library_name(std::string_view name);

// Provider roots are separate tiers: target search paths, then installed/bundled
// providers. A provider resolves descriptors, never injects source membership.
struct Provider {
    enum class Kind { directory };
    Kind kind{Kind::directory};
    std::filesystem::path path;
};
// Source configurations are copied from the owning target, not inherited
// from the consumer. These snapshots are for editor analysis only.
struct ProjectSource {
    std::filesystem::path entry;
    std::vector<std::filesystem::path> source_paths, sources, library_paths, providers;
    std::vector<Provider> configured_providers;
    std::map<std::string, std::string> frontends;
    GlobalDefines defines;
    std::map<std::string, std::string> interface_generators;
};
struct Search {
    std::vector<std::filesystem::path> library_paths;
    std::vector<std::filesystem::path> providers;
    std::vector<Provider> configured_providers;
    std::map<std::string, std::filesystem::path> project_libraries;
    std::map<std::string, std::filesystem::path> project_contracts;
    std::string current_library;
    GlobalDefines defines = native_defines();
    bool editor_only{};
    std::map<std::string, ProjectSource> editor_projects;
    std::function<std::string(const std::filesystem::path&)> read_directory;
};
using Read = SourceFileTable::Reader;
struct NativePackage {
    std::vector<std::filesystem::path> links, runtimes, include_paths;
};
std::vector<std::filesystem::path> msvc_library_paths();
bool valid_native_package_name(std::string_view name);
std::optional<NativePackage> find_native_package(const std::string& name);

core::Result<void> discover_sources(const Search& search, const Read& read, SourceFileTable& sources,
                                    SourceFile::ID entry, std::span<const std::filesystem::path> source_paths,
                                    core::Diagnostics& diagnostics);
// Discover local project targets reached through existing external CBI
// descriptors. Local libraries are scanned from their own target sources;
// never use a stale local interface as the authority for their prerequisites.
core::Result<std::vector<std::string>> discover_project_dependencies(
    const Search& search, const Read& read, std::span<const std::string> roots);
core::Result<void> load(const Search& search, const Read& read, SourceFileTable& sources,
                        ast::ast_context& context, intermediate::Program& program);
core::Result<Interface> build(std::string name, backend::ArtifactKind kind, const std::filesystem::path& output,
                              const SourceFileTable& sources, const ast::ast_context& context,
                              intermediate::Program& program,
                              const std::filesystem::path& foreign_link = {}, const std::filesystem::path& foreign_runtime = {});
void write_interface(const std::filesystem::path& file, const Interface& value);
void capture_thread_archive(const std::filesystem::path& archive,std::shared_ptr<const std::string> bytes);
void publish_thread_evidence(const std::filesystem::path& descriptor,const std::filesystem::path& archive,const Interface&);
std::map<std::string,intermediate::proof::ThreadContract> checked_thread_evidence(const std::filesystem::path& descriptor,
    const std::string& descriptor_bytes,const std::string& archive_bytes);
}
