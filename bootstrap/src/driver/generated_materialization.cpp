#include "driver/generated_materialization.hpp"
#include "core/native_target.hpp"
#include "frontend/token.hpp"
#include "driver/daemon/persistent_builds.hpp"

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <charconv>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace driver {

frontend::library::Read GeneratedInterfaces::reader(const frontend::library::Read& input) const {
    if (outputs.empty()) return input;
    return [this, input](const std::filesystem::path& path) {
        const auto canonical = frontend::SourceFileTable::canonicalize(path);
        if (auto found = outputs.find(canonical); found != outputs.end()) return found->second;
        return input(path);
    };
}

void GeneratedInterfaces::bind_imports(frontend::SourceFileTable& sources) const {
    for (const auto& entry : entries) {
        auto& placeholder = sources.get(entry.source);
        placeholder.library_owner = entry.files->identity;
        // A quoted import opens only this generated interface. Use the same
        // visibility and module context rules as source-backed library CBI.
        if (auto scope = sources.library_scopes.find(entry.files->identity);
            scope != sources.library_scopes.end()) {
            for (const auto& [module, groups] : scope->second)
                placeholder.module_imports.push_back({module, 0, true});
        }
        for (const auto& file : sources.all()) {
            if (file->imported_library_source && file->library_owner == entry.files->identity)
                placeholder.imports.push_back({file->id, 0, true});
        }
    }
}

void GeneratedInterfaces::bind_native_archives(intermediate::Program& program) const {
    // Link only private copies of the exact validated captured archive bytes.
    for (auto* links : {&program.native_links, &program.private_native_links})
        for (auto& path : *links)
            if (const auto found = native_archives.find(path); found != native_archives.end())
                path = found->second;
}

core::Result<void> GeneratedInterfaces::bind_private_linkage(
    frontend::SourceFileTable& sources, intermediate::Program& program) const {
    if (entries.empty()) return {};
    // A shared library owns its generated archive. A public CBI has no
    // dependency on the temporary archive or generated source records.
    for (const auto& entry : entries) {
        if (!sources.is_private_generated_library(entry.files->identity)) continue;
        sources.get(entry.source).private_generated_source = true;
        program.private_native_links.push_back(frontend::SourceFileTable::canonicalize(entry.files->archive));
    }
    if (program.private_native_links.empty()) return {};
    // Private implementation files may import generated declarations or other
    // private files. A public module cannot depend on this private closure:
    // generic definitions in a consumer would otherwise need hidden symbols.
    const auto imports_private = [&](const auto& edges) {
        return std::any_of(edges.begin(), edges.end(), [&](const auto& edge) {
            return sources.get(edge.target).private_generated_source;
        });
    };
    bool changed;
    do {
        changed = false;
        for (const auto& file : sources.all()) {
            if (file->private_generated_source || file->foreign_source || file->imported_library_source) continue;
            bool dependent = imports_private(file->imports);
            for (const auto& module : file->modules)
                dependent = dependent || imports_private(module.imports);
            if (!dependent) continue;
            if (!file->modules.empty())
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, SourceSpan{},
                    "shared library public modules cannot import private generated interfaces: " +
                    frontend::source_path_to_utf8(file->canonical_path)});
            file->private_generated_source = true;
            changed = true;
        }
    } while (changed);
    return {};
}

static std::shared_ptr<const std::string> read_product(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("generated artifact missing: " + path.string());
    std::string data(std::istreambuf_iterator<char>{input}, {});
    if (input.bad()) throw std::runtime_error("cannot read generated artifact: " + path.string());
    return std::make_shared<const std::string>(std::move(data));
}

namespace {
using Path = std::filesystem::path;
using Bytes = std::shared_ptr<const std::string>;
using daemon::PersistentBuilds;
constexpr usize max_cached_product = 128 * 1024 * 1024;

Path from_utf8(std::string_view value) {
    return Path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
}

std::string cache_digest(std::string_view key, std::string_view descriptor, std::string_view archive) {
    return PersistentBuilds::configuration_key(key, descriptor, "generated-interface-pair-v1", "", "", archive);
}

std::optional<Path> cache_path(const ProjectSettings& project, std::string_view source_name,
    std::string_view source, std::string_view executable, std::string_view tool, std::string_view triple,
    bool shared) {
    // Bind to the actual compiler image, not its release label: a new compiler
    // with an unchanged label may change ABI, generated source, or CBI encoding.
    static const auto compiler = PersistentBuilds::compiler_fingerprint();
    if (!compiler || project.generated_interface_cache.empty() || source.size() > max_cached_product ||
        tool.size() > max_cached_product) return {};
    std::string options;
    const auto append = [&](std::string_view value) { options += std::to_string(value.size()) + ":"; options.append(value); };
    append(executable);
    append(project.target.cpu); append(project.target.features); append(project.target.abi);
    append(project.target.data_layout); append(project.target.optimization);
    append(project.target.debug ? "debug" : "no-debug"); append(shared ? "shared" : "executable");
    append(project.state_proofs ? "verified-state" : "legacy-unverified-state");
    for (const auto& define : project.defines) append(define);
    const auto tool_key = PersistentBuilds::configuration_key(*compiler, tool, "generated-interface-tool-v1", "", "", options);
    auto key = PersistentBuilds::configuration_key(tool_key, source, "generated-interface-input-v1", triple, source_name);
    return project.generated_interface_cache / (key + ".snapshot");
}

struct CachedProducts { Bytes descriptor, archive; };

std::optional<CachedProducts> read_cached(const Path& path, const frontend::library::Read& input) {
    // Observe both present and missing snapshots in the editor input graph.
    // Startup build publication will invalidate a deferred analysis automatically.
    const auto bytes = input(path);
    if (!bytes || bytes->size() > max_cached_product) return {};
    std::string_view record(*bytes);
    const auto newline = record.find('\n');
    if (newline != 64) return {};
    const auto digest = record.substr(0, newline);
    record.remove_prefix(newline + 1);
    const auto separator = record.find('\n');
    if (separator == record.npos || separator > 10) return {};
    usize size{};
    const auto parsed = std::from_chars(record.data(), record.data() + separator, size);
    if (parsed.ec != std::errc{} || parsed.ptr != record.data() + separator) return {};
    record.remove_prefix(separator + 1);
    if (size == 0 || size >= record.size()) return {};
    const auto descriptor = record.substr(0, size), archive = record.substr(size);
    if (cache_digest(path.stem().string(), descriptor, archive) != digest) return {};
    return CachedProducts{std::make_shared<const std::string>(descriptor), std::make_shared<const std::string>(archive)};
}

void publish_cached(const Path& path, std::string_view descriptor, std::string_view archive) noexcept {
    // A single atomic file contains both immutable products; a reader can
    // never observe a descriptor paired with another build's native archive.
    // Cache failure is optional and cannot turn an ordinary build into a failure.
    try {
        if (descriptor.size() > max_cached_product || archive.size() > max_cached_product ||
            descriptor.size() + archive.size() + 80 > max_cached_product) return;
        std::filesystem::create_directories(path.parent_path());
        const auto filename = frontend::source_path_to_utf8(path);
        llvm::SmallString<256> temporary;
        int fd;
        if (llvm::sys::fs::createUniqueFile(filename + ".%%%%%%.tmp", fd, temporary)) return;
        struct Cleanup { llvm::StringRef path; ~Cleanup() { (void)llvm::sys::fs::remove(path); } } cleanup{temporary.str()};
        {
            llvm::raw_fd_ostream out(fd, true);
            out << cache_digest(path.stem().string(), descriptor, archive) << '\n' << descriptor.size() << '\n';
            out << llvm::StringRef(descriptor.data(), descriptor.size()) << llvm::StringRef(archive.data(), archive.size());
            out.close();
            if (out.has_error()) { out.clear_error(); return; }
        }
        (void)llvm::sys::fs::rename(temporary, filename);
    } catch (const std::exception&) {}
}
} // namespace

core::Result<GeneratedInterfaces> prepare_generated_interfaces(
    const ProjectSettings& project, const CompileRequest& request,
    frontend::SourceFileTable& sources, frontend::library::Search& search,
    const frontend::library::Read& input, std::string_view target_triple, bool& deferred) {
    GeneratedInterfaces generated;
    for (const auto& source : sources.all()) {
        if (!source->foreign_source || !sources.has_interface_generator(source->canonical_path)) continue;
        const auto source_name = frontend::source_path_to_utf8(source->canonical_path);
        const auto fail = [&](std::string message) -> core::Result<GeneratedInterfaces> {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, SourceSpan{}, std::move(message) + " (" + source_name + ")"});
        };
        if (request.cancellation.stop_requested()) return fail("compilation cancelled");
        const auto target = request.artifact ? request.artifact :
            request.validation_target ? request.validation_target : project.editor_target;
        const bool shared = target == backend::ArtifactKind::shared_library;
        if (!shared && ((target && *target != backend::ArtifactKind::executable) || !project.library_name.empty()))
            return fail("generated interface linkage requires an executable or a shared library target");
        if (shared) {
            const auto triple = core::resolve_target_triple(std::string(target_triple));
            if (!triple.isOSWindows() && !triple.isOSLinux())
                return fail("private generated shared library linkage requires a Windows or Linux target");
        }
        if (!core::native_target_matches(core::resolve_target_triple(std::string(target_triple))))
            return fail("cross-target generated interface linkage is not yet supported");
        const bool passive = !request.run_external_tools || project.editor_only || request.semantic_highlighting;
        const auto prerequisite = [&]() -> core::Result<GeneratedInterfaces> {
            deferred = true;
            return fail("generated interface required; build the target first");
        };
        try {
            auto fingerprint = frontend::library::artifact_fingerprint(
                frontend::source_path_to_utf8(source->canonical_path));
            std::replace(fingerprint.begin(), fingerprint.end(), ':', '_');
            const std::string identity = "generated_" + fingerprint;
            if (search.project_libraries.contains(identity) || search.project_contracts.contains(identity) ||
                search.editor_projects.contains(identity) || search.current_library == identity ||
                std::find(sources.library_dependencies().begin(), sources.library_dependencies().end(), identity)
                    != sources.library_dependencies().end())
                return fail("generated interface identity conflicts with an existing library: " + identity);

            const auto& generator = project.interface_generators.at(source->canonical_path.extension().string());
            const auto executable = resolve_interface_tool(generator, input);
            if (!executable) { deferred = true; return passive ? prerequisite() : fail(executable.error().message()); }
            const auto tool_path = from_utf8(*executable);
            const auto tool = input(tool_path);
            const auto snapshot = tool ? cache_path(project, source_name, source->contents, *executable,
                *tool, target_triple, shared) : std::nullopt;
            std::unique_ptr<GeneratedInterfaceFiles> product;
            Bytes descriptor, archive;
            // On active builds, inspect optional cache before capturing it so
            // creating a missing cache product is not an edit to our own input.
            const auto read_disk_product = [](const Path& path) -> Bytes {
                try { return read_product(path); } catch (const std::exception&) { return {}; }
            };
            std::optional<CachedProducts> cached;
            if (snapshot && (passive || read_cached(*snapshot, read_disk_product)))
                cached = read_cached(*snapshot, input);
            if (passive && !cached) return prerequisite();
            if (cached) {
                product = std::make_unique<GeneratedInterfaceFiles>();
                product->identity = identity;
                const auto directory = snapshot->parent_path() / snapshot->stem();
                product->interface_file = directory / (identity + ".cbi");
                const auto archive_name = identity +
                    (core::resolve_target_triple(std::string(target_triple)).isOSWindows() ? ".lib" : ".a");
                product->archive = directory / archive_name;
                descriptor = std::move(cached->descriptor);
                archive = std::move(cached->archive);
                if (!passive) {
                    llvm::SmallString<256> temporary;
                    if (auto error = llvm::sys::fs::createUniqueDirectory("crucible-interface-cache", temporary))
                        return fail("cannot allocate private generated archive: " + error.message());
                    product->directory = from_utf8(temporary.str().str());
                    product->archive = product->directory / archive_name;
                    std::ofstream output(product->archive, std::ios::binary | std::ios::trunc);
                    output.write(archive->data(), static_cast<std::streamsize>(archive->size()));
                    output.close();
                    if (!output) return fail("cannot materialize captured generated archive");
                }
            } else {
                auto files = generate_interface_files(*executable, source->canonical_path,
                    source->contents, target_triple, identity, input, request.cancellation);
                if (!files) {
                    // A missing executable may be installed without editing any
                    // project input. Do not cache this as a final semantic result
                    // against an explicit build/check of the same revision.
                    deferred = true;
                    return fail(files.error().message());
                }
                product = std::move(*files);

                // The initial protocol is self-contained. Do not silently hide
                // generator dependencies behind transient nested compiler inputs.
                IdentifierTable probe_identifiers;
                frontend::SourceFileTable probe(probe_identifiers, {}, {}, project.defines);
                probe.cancellation = request.cancellation;
                auto declaration_id = probe.add(product->declarations, *product->declaration_bytes);
                for (const auto& token : probe.get(declaration_id).tokens)
                    if (token.kind == frontend::Token::Kind::kw_include ||
                        token.kind == frontend::Token::Kind::kw_import)
                        return fail("generated interface declarations must be self-contained");

                // The ordinary static library pipeline emits both the generated
                // Cinnabar symbol definitions and the generator-supplied native object.
                // No special artifact/ABI handling is specific to the generator.
                ProjectSettings settings;
                settings.entry = product->declarations;
                settings.native_objects = {product->object_bytes};
                settings.target = project.target;
                settings.defines = project.defines;
                settings.state_proofs = project.state_proofs;
                settings.library_name = identity;
                CompilationSession producer(backend::compile);
                producer.open_project(std::move(settings));
                producer.update_document(product->declarations, *product->declaration_bytes);
                auto built = producer.request_artifact(backend::ArtifactKind::static_library,
                    product->archive, request.diagnostics, request.cancellation);
                if (built.status != CompilationStatus::success)
                    return fail("generated interface materialization failed for " +
                        source->canonical_path.string() + ": " + built.message + "\n" + built.diagnostics);

                const auto declaration_path = frontend::SourceFileTable::canonicalize(product->declarations);
                for (const auto& dependency : built.inputs) {
                    if (dependency.path != declaration_path)
                        return fail("generated interface has undeclared input: " + dependency.path.string());
                }

                descriptor = read_product(product->interface_file);
                archive = read_product(product->archive);
            }
            // Source identities and semantic link metadata must not depend on
            // the temporary producer directory. The cache key contains the
            // exact source, tool, target, configuration and compiler image.
            const auto directory = snapshot ? snapshot->parent_path() / snapshot->stem() : product->interface_file.parent_path();
            const auto descriptor_path = frontend::SourceFileTable::canonicalize(directory / product->interface_file.filename());
            const auto archive_path = frontend::SourceFileTable::canonicalize(directory / product->archive.filename());
            if (!passive) generated.native_archives.emplace(archive_path, frontend::SourceFileTable::canonicalize(product->archive));
            auto interface = frontend::library::decode(*descriptor);
            if (interface.name != identity ||
                frontend::SourceFileTable::canonicalize(descriptor_path.parent_path() / interface.link_file) != archive_path ||
                interface.link_fingerprint != frontend::library::artifact_fingerprint(*archive) ||
                !interface.dependencies.empty() || !interface.native_packages.empty() ||
                !interface.runtime_file.empty())
                return passive ? prerequisite() : fail("generated CBI does not describe the materialized native payload");
            if (interface.sources.empty() && interface.functions.empty())
                return passive ? prerequisite() : fail("generated CBI exposes no declarations");
            if (!passive && snapshot && !cached && !request.cancellation.stop_requested()) {
                // A receipt that restored an executable without its generated
                // snapshot could leave analysis permanently deferred. Record the
                // published cache product in the build receipt, but never treat
                // it as a source edit. Do not replace an already valid product:
                // debug information may contain temporary producer paths.
                const auto existing = read_cached(*snapshot, [](const Path& path) -> Bytes {
                    try { return read_product(path); } catch (const std::exception&) { return {}; }
                });
                if (!existing) publish_cached(*snapshot, *descriptor, *archive);
                (void)input(*snapshot);
            }

            generated.outputs.emplace(descriptor_path, std::move(descriptor));
            generated.outputs.emplace(archive_path, std::move(archive));
            search.project_libraries.emplace(identity, descriptor_path.parent_path());
            sources.add_library_dependency(identity);
            if (shared) sources.add_private_generated_library(identity);
            generated.entries.push_back({source->id, std::move(product)});
        } catch (const std::exception& error) {
            return passive ? prerequisite() : fail(error.what());
        }
    }
    return generated;
}

} // namespace driver
