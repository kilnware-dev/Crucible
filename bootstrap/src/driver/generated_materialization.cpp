#include "driver/generated_materialization.hpp"
#include "core/native_target.hpp"
#include "frontend/token.hpp"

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

static std::shared_ptr<const std::string> read_product(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("generated artifact missing: " + path.string());
    std::string data(std::istreambuf_iterator<char>{input}, {});
    if (input.bad()) throw std::runtime_error("cannot read generated artifact: " + path.string());
    return std::make_shared<const std::string>(std::move(data));
}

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
        const auto target = request.artifact ? request.artifact : request.validation_target;
        if ((target && *target != backend::ArtifactKind::executable) || !project.library_name.empty())
            return fail("generated interface linkage is currently supported for executable targets only");
        if (!core::native_target_matches(core::resolve_target_triple(std::string(target_triple))))
            return fail("cross-target generated interface linkage is not yet supported");
        if (!request.run_external_tools || project.editor_only || request.semantic_highlighting) {
            deferred = true;
            return fail("generated interface required; build or check the target first");
        }
        const auto native = project.frontends.find(".c");
        if (native == project.frontends.end())
            return fail("generated native payload requires a configured .c frontend");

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

            auto files = generate_interface_files(
                project.interface_generators.at(source->canonical_path.extension().string()),
                native->second, source->canonical_path,
                source->contents, target_triple, identity, input, request.cancellation);
            if (!files) {
                // A missing executable may be installed without editing any
                // project input. Do not cache this as a final semantic result
                // against an explicit build/check of the same revision.
                deferred = true;
                return fail(files.error().message());
            }
            auto product = std::move(*files);

            // The initial protocol is self-contained. Do not silently hide
            // generator dependencies behind transient nested compiler inputs.
            IdentifierTable probe_identifiers;
            frontend::SourceFileTable probe(probe_identifiers, {}, {}, project.defines);
            probe.cancellation = request.cancellation;
            auto declaration_id = probe.load(product->declarations);
            for (const auto& token : probe.get(declaration_id).tokens)
                if (token.kind == frontend::Token::Kind::kw_include ||
                    token.kind == frontend::Token::Kind::kw_import)
                    return fail("generated interface declarations must be self-contained");

            // The ordinary static library pipeline emits both the generated
            // Cinnabar symbol definitions and the actual native payload object.
            // No special artifact/ABI handling is specific to the generator.
            ProjectSettings settings;
            settings.entry = product->declarations;
            settings.sources = {product->payload};
            settings.target = project.target;
            settings.defines = project.defines;
            settings.frontends.emplace(".c", product->native_compiler);
            settings.library_name = identity;
            CompilationSession producer(backend::compile);
            producer.open_project(std::move(settings));
            auto built = producer.request_artifact(backend::ArtifactKind::static_library,
                product->archive, request.diagnostics, request.cancellation);
            if (built.status != CompilationStatus::success)
                return fail("generated interface materialization failed for " +
                    source->canonical_path.string() + ": " + built.message + "\n" + built.diagnostics);

            const auto declaration_path = frontend::SourceFileTable::canonicalize(product->declarations);
            const auto payload_path = frontend::SourceFileTable::canonicalize(product->payload);
            for (const auto& dependency : built.inputs) {
                if (dependency.path != declaration_path && dependency.path != payload_path)
                    return fail("generated interface has undeclared input: " + dependency.path.string());
            }

            const auto descriptor_path = frontend::SourceFileTable::canonicalize(product->interface_file);
            const auto archive_path = frontend::SourceFileTable::canonicalize(product->archive);
            auto descriptor = read_product(descriptor_path);
            auto archive = read_product(archive_path);
            auto interface = frontend::library::decode(*descriptor);
            if (interface.name != identity ||
                frontend::SourceFileTable::canonicalize(descriptor_path.parent_path() / interface.link_file) != archive_path ||
                interface.link_fingerprint != frontend::library::artifact_fingerprint(*archive) ||
                !interface.dependencies.empty() || !interface.native_packages.empty() ||
                !interface.runtime_file.empty())
                return fail("generated CBI does not describe the materialized native payload");
            if (interface.sources.empty() && interface.functions.empty())
                return fail("generated CBI exposes no declarations");

            generated.outputs.emplace(descriptor_path, std::move(descriptor));
            generated.outputs.emplace(archive_path, std::move(archive));
            search.project_libraries.emplace(identity, descriptor_path.parent_path());
            sources.add_library_dependency(identity);
            generated.entries.push_back({source->id, std::move(product)});
        } catch (const std::exception& error) {
            return fail(error.what());
        }
    }
    return generated;
}

} // namespace driver
