#include "driver/session/parsing.hpp"
#include "driver/session/native_entry.hpp"
#include "driver/session/native_output.hpp"
#include "driver/session/native_symbols.hpp"
#include "driver/compilation_session.hpp"
#include "backend/llvm/native_cache.hpp"
#include "driver/generated_materialization.hpp"
#include "core/native_target.hpp"
#include "core/intrinsic.hpp"
#include "driver/test_runner.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/ast/builder.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "driver/session/semantic_diagnostics.hpp"
#include "driver/session/semantic_graph.hpp"
#include "intermediate/proof/state_proof.hpp"
#include "intermediate/source_global_projection.hpp"

#include <algorithm>
#include <set>
#include <vector>
#include <atomic>
#include <exception>
#include <thread>

namespace driver {
CompilationResult CompilationSession::compile(CompileRequest request) {
    std::lock_guard lock(mutex);
    const auto compilation_started = std::chrono::steady_clock::now();
    const auto report = [&](CompilationStage stage) {
        if (request.progress) request.progress(stage);
    };
    report(CompilationStage::reading_inputs);
    CompilationResult result;
    result.revision = documents.revision();
    auto& phase_timings = result.timings;
    if (!project) {
        result.message = "no open project";
        return result;
    }
    result.settings = *project;
    // The ordinary direct check/compile API must also establish safety;
    // the editor's explicitly requested syntax/navigation-only pass is not
    // a verified source check and never certifies a native artifact.
    if (project->state_proofs && !request.artifact &&
        (!request.semantic_highlighting || request.validate_intermediate)) {
        request.validate_intermediate = true;
        if (!request.validation_target) {
            if (project->editor_target) request.validation_target = project->editor_target;
            else if (!project->foreign_link.empty()) request.validation_target = backend::ArtifactKind::library_interface;
            else if (!project->library_name.empty()) request.validation_target = backend::ArtifactKind::static_library;
            else request.validation_target = backend::ArtifactKind::executable;
        }
    }
    const bool measure_check = request.validate_intermediate || request.artifact.has_value();
    phase_timings.proofs_enabled = project->state_proofs;
    std::optional<std::chrono::steady_clock::time_point> generation_started;
    const auto early_finish = [&]() -> CompilationResult {
        const auto elapsed = std::chrono::steady_clock::now() - compilation_started;
        if (measure_check && result.status != CompilationStatus::cancelled) phase_timings.checking = elapsed;
        phase_timings.total = elapsed;
        return std::move(result);
    };
    if (request.cancellation.stop_requested()) {
        result.status = CompilationStatus::cancelled;
        return early_finish();
    }
    const auto triple = core::resolve_target_triple(project->target.triple);
    phase_timings.target_triple = triple.str();
    phase_timings.build_variant = project->build_variant;
    phase_timings.optimization = project->target.optimization;
    phase_timings.debug = project->target.debug;
    phase_timings.artifact_requested = request.artifact.has_value();
    const bool foreign_target = !core::native_target_matches(triple);
    const auto requested_target = request.artifact ? request.artifact : request.validation_target;
    if (project->tests == true && requested_target && *requested_target != backend::ArtifactKind::executable &&
        *requested_target != backend::ArtifactKind::shared_library &&
        *requested_target != backend::ArtifactKind::static_library) {
        result.message = "embedded tests require an executable or library target";
        return early_finish();
    }
    const bool explicit_linux_link = project->linux_link && requested_target == backend::ArtifactKind::executable;
    if (foreign_target || project->linux_link) {
        if (requested_target && *requested_target != backend::ArtifactKind::object &&
            *requested_target != backend::ArtifactKind::assembly && *requested_target != backend::ArtifactKind::llvm_ir &&
            *requested_target != backend::ArtifactKind::bitcode && !explicit_linux_link) {
            result.message = "cross-target linking and library interfaces are not supported";
            if (*requested_target == backend::ArtifactKind::executable && triple.isOSLinux())
                result.message = "cross-target Linux linking requires linker, sysroot, crt-directory and dynamic-linker";
            return early_finish();
        }
        if (!project->native_links.empty() || !project->native_objects.empty() || !project->foreign_link.empty() || !project->foreign_runtime.empty() ||
            !project->library_name.empty()) {
            result.message = "cross-target native dependencies are not supported";
            return early_finish();
        }
        if (project->tests == true) {
            result.message = "cross-target test execution is not supported";
            return early_finish();
        }
    }
    if (request.artifact && *request.artifact != backend::ArtifactKind::library_interface && !emitter) {
        result.message = "no native artifact emitter configured";
        return early_finish();
    }

    // A published editor index owns its previous source/token interner. Never
    // mutate it from another revision. Otherwise reclaim only at policy limits.
    // A check can retain a semantic snapshot, but not a native artifact
    // certificate. Keep the initial static-only lane limited to the proven
    // ordinary executable/import frontier (no projected project libraries or
    // passive interface generators); proofs always run from fresh lowering.
    const bool retained_check = !request.artifact && request.validate_intermediate &&
        request.validation_target == backend::ArtifactKind::executable && !request.run_external_tools &&
        project->editor_projects.empty() && project->interface_generators.empty();
    const bool retain_semantics = !project->state_proofs && request.semantic_cache &&
        (request.artifact == backend::ArtifactKind::executable || retained_check) &&
        !request.semantic_highlighting && !project->target.debug &&
        project->frontends.empty() && !project->editor_only;
    auto cached_names = retain_semantics ? request.semantic_cache->identifiers() : nullptr;
    if (cached_names) identifiers = cached_names;
    if ((!cached_names && identifiers.use_count() > 1) || identifiers->storage_bytes() > project->interner_byte_limit ||
        identifiers->size() > project->interner_symbol_limit) {
        if (retain_semantics) request.semantic_cache->clear();
        cached_names.reset();
        identifiers = std::make_shared<IdentifierTable>();
        phase_timings.interner_reclaimed = true;
    }
    auto& interner = *identifiers;
    DocumentStore::Capture capture;
    core::Diagnostics diagnostics;
    const auto reader = [&](const std::filesystem::path& path) {
        if (request.cancellation.stop_requested()) return std::shared_ptr<const std::string>{};
        const auto started = std::chrono::steady_clock::now();
        auto contents = documents.read(capture, path);
        phase_timings.input_read += std::chrono::steady_clock::now() - started;
        return contents;
    };
    auto source_snapshot = std::make_shared<frontend::SourceFileTable>(interner, reader, project->frontends, project->defines, project->interface_generators);
    auto& sources = *source_snapshot;
    sources.cancellation = request.cancellation;
    frontend::ast::ast_context context;
    // Debug declarations use the same actual AST-marked token identities as navigation.
    sources.collect_semantic = request.semantic_highlighting ||
        (project->target.debug && project->target.optimization == "O0");
    const auto cache_evictions_before = request.lexical_caches ? request.lexical_caches->evictions() : 0;
    if (request.lexical_caches) {
        phase_timings.lexical_cache_enabled = true;
        phase_timings.lexical_cache_entries_before = request.lexical_caches->size();
        phase_timings.lexical_cache_bytes_before = request.lexical_caches->retained_bytes();
    }
    sources.lexical_caches = request.lexical_caches;
    const auto finish = [&](CompilationStatus status) -> CompilationResult {
        if (request.cancellation.stop_requested()) status = CompilationStatus::cancelled;
        result.status = status;
        phase_timings.files_lexed = sources.lexed_files();
        phase_timings.tokens_lexed = sources.lexed_tokens();
        phase_timings.lexing = sources.lexing_duration();
        phase_timings.preprocessing = sources.preprocessing_duration();
        phase_timings.raw_lexical_passes = sources.raw_lexical_passes();
        phase_timings.raw_cached_relexes = sources.raw_cached_relexes();
        phase_timings.raw_cached_scanned_tokens = sources.raw_cached_scanned_tokens();
        phase_timings.raw_uncached_passes = sources.raw_uncached_passes();
        phase_timings.final_cached_hits = sources.final_cached_hits();
        phase_timings.final_uncached_passes = sources.final_uncached_passes();
        if (request.lexical_caches) {
            phase_timings.lexical_cache_entries_after = request.lexical_caches->size();
            phase_timings.lexical_cache_bytes_after = request.lexical_caches->retained_bytes();
            phase_timings.lexical_cache_evictions = request.lexical_caches->evictions() - cache_evictions_before;
        }
        phase_timings.interner_symbols = interner.size();
        phase_timings.interner_bytes = interner.storage_bytes();
        if (status != CompilationStatus::cancelled) {
            if (request.semantic_highlighting) {
                std::map<std::filesystem::path, usize> projected_sources;
                for (const auto& file : sources.all())
                    if (!file->editor_source_path.empty()) ++projected_sources[file->editor_source_path];
                for (const auto& file : sources.all()) {
                    const auto path = file->navigation_path();
                    if (path.empty()) continue; // Binary interfaces have no editor source file.
                    // Do not mix editor marks from multiple compilation environments.
                    // A directly registered source always keeps its own environment.
                    if (path != file->canonical_path && (sources.find(path) || projected_sources[path] != 1)) continue;
                    if (path == file->canonical_path) result.direct_semantic.insert(path);
                    auto& marks = result.semantic[path];
                    for (const auto& directive : file->directives) {
                        auto target = frontend::directive_destination(sources, *file, directive);
                        if (!target) continue;
                        result.navigation[path].push_back({directive.offset, directive.length,
                            CompilationResult::Location {target->path, target->offset, target->length}, {}, false});
                    }
                    const auto location = [&](SourceSpan span) -> std::optional<CompilationResult::Location> {
                        if (!sources.contains(span.file)) return {};
                        auto destination = sources.get(span.file).navigation_path();
                        if (destination.empty()) return {};
                        return CompilationResult::Location {std::move(destination), span.offset, span.length};
                    };
                    for (const auto& [offset, mark] : file->semantic) {
                        auto highlight = mark;
                        highlight.definition = {}; highlight.type_definition = {};
                        marks.push_back(highlight);
                        auto definition = location(mark.definition), type = location(mark.type_definition);
                        if (definition || type) result.navigation[path].push_back(
                            {offset, mark.length, std::move(definition), std::move(type),
                             !mark.conflicting_definition && (mark.declaration || mark.kind == core::SemanticKind::class_name)});
                    }
                }
            }
            if (request.semantic_highlighting) {
                sources.seal_snapshot();
                result.completion = std::make_shared<frontend::CompletionIndex>(identifiers, source_snapshot, context);
            }
            result.inputs = documents.commit(std::move(capture));
            result.revision = documents.revision();
            if (diagnostics.has_errors() || diagnostics.has_warnings() || diagnostics.has_information()) {
                result.diagnostics = frontend::render_source_diagnostics(sources, diagnostics, request.diagnostics);
                auto structured_options = request.diagnostics;
                structured_options.format = core::DiagnosticFormat::json;
                result.structured_diagnostics = request.diagnostics.format == core::DiagnosticFormat::json
                    ? result.diagnostics : frontend::render_source_diagnostics(sources, diagnostics, structured_options);
            }
        }
        if (request.semantic_cache || request.native_cache) {
            phase_timings.resident_budget_limit = core::ResidentBudget::limit();
            phase_timings.resident_budget_used = phase_timings.resident_budget_limit - core::ResidentBudget::available();
        }
        const auto ended = std::chrono::steady_clock::now();
        phase_timings.total = ended - compilation_started;
        if (measure_check && status != CompilationStatus::cancelled) {
            if (!phase_timings.checking) phase_timings.checking = phase_timings.total;
            if (generation_started) phase_timings.generation = ended - *generation_started;
        }
        return std::move(result);
    };

    // Capture the exact toolchain inputs for the normal coordinator's
    // publication/revision check. Backend path checks are repeated before link.
    if (explicit_linux_link) {
        auto files = backend::linux_link_inputs(*project->linux_link);
        if (!files) {
            diagnostics.errors.push_back(files.error());
            return finish(CompilationStatus::diagnostics_error);
        }
        for (const auto& file : *files) if (!reader(file)) {
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{},
                "cannot capture Linux link input: " + file.string());
            return finish(CompilationStatus::diagnostics_error);
        }
    }

    // Registration and AST are fresh revision-local observations. Semantic
    // products may be reused only after proving the whole lookup frontier.
    const auto builtin_registration_started = std::chrono::steady_clock::now();
    intermediate::Program intermediate_program{interner};
    intermediate_program.state_proofs = project->state_proofs;
    intermediate_program.materialize_source_globals=project->state_proofs &&
        requested_target==backend::ArtifactKind::executable && project->native_objects.empty() &&
        project->foreign_link.empty() && project->foreign_runtime.empty();
    intermediate_program.optimization = project->target.optimization;
    intermediate_program.debug = project->target.debug;
    intermediate_program.target_triple = triple.str();
    intermediate_program.linux_link = project->linux_link;
    if (foreign_target) {
        auto layout = backend::describe_target_layout(triple.str());
        if (!layout) {
            diagnostics.errors.push_back(layout.error());
            return finish(CompilationStatus::diagnostics_error);
        }
        // Both admitted cross targets have the same x86-64 pointer model.
        // Enum parsing and other source-level width utilities still use
        // native-width integers; reject any unsupported layout explicitly.
        if (layout->pointer_size != sizeof(void*) || layout->pointer_alignment != alignof(void*)) {
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{},
                "cross-target pointer layout differs from the supported host model");
            return finish(CompilationStatus::diagnostics_error);
        }
        intermediate_program.target_layout = *layout;
    }
    phase_timings.builtin_registration = std::chrono::steady_clock::now() - builtin_registration_started;
    frontend::SourceFile::ID source_id;
    try {
        if (!sources.source_exists(project->entry)) {
            result.message = "cannot open source file '" + project->entry.string() + "'";
            return finish(CompilationStatus::input_error);
        }
        source_id = sources.load(project->entry);
    } catch (const std::exception& error) {
        result.message = error.what();
        return finish(CompilationStatus::input_error);
    }

    std::set<std::string> directory_extensions {".cb", ".h", ".hh", ".hpp", ".hxx", ".inc", ".inl"};
    for (const auto& [extension, compiler] : project->frontends) directory_extensions.insert(extension);
    for (const auto& [extension, generator] : project->interface_generators) directory_extensions.insert(extension);
    // Source discovery watches source/header additions, not generated object,
    // library or executable filenames. Editor project discovery may use
    // different frontend settings, so its shared reader stays conservative.
    report(CompilationStage::resolving_dependencies);
    const auto registration_started = std::chrono::steady_clock::now();
    const auto pre_registration_lex = sources.lexing_duration();
    const auto pre_registration_input = phase_timings.input_read;
    try {
        const auto header = [](const auto& path) { auto ext = path.extension().string(); return ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".inc" || ext == ".inl"; };
        std::set<std::filesystem::path> scanned_sources, scanned_headers;
        auto collect = [&](auto && self, const std::filesystem::path& path, bool headers_only)->void {
            if (request.cancellation.stop_requested()) throw std::runtime_error("compilation cancelled");
            auto& scanned = headers_only ? scanned_headers:scanned_sources;
            if (!scanned.insert(path).second)return;
            if (scanned.size()>16384)throw std::runtime_error("too many target source inputs");
            if (std::filesystem::is_directory(path)) {
                auto listing = documents.read_directory(capture, path, directory_extensions);
                for (std::size_t offset = 0; offset<listing.size();) { auto end = listing.find('\0', offset); auto entry = path / listing.substr(offset + 1, end - offset - 1); offset = end + 1;
                    if (std::filesystem::is_directory(entry) || header(entry) || (!headers_only && (entry.extension() == ".cb" || sources.has_foreign_frontend(entry))))self(self, entry, headers_only); }
            } else if (!std::filesystem::exists(path) && (headers_only || path.extension().empty())) {
                documents.read_directory(capture, path, directory_extensions); throw std::runtime_error("missing source or include directory: "+path.string());
            } else if (header(path)) { if (!reader(path))throw std::runtime_error("missing native header: "+path.string()); }
            else if (!headers_only) {
                if (path.extension() != ".cb"&&!sources.has_foreign_frontend(path))throw std::runtime_error("no frontend configured for "+path.string());
                sources.load(path);
            } else throw std::runtime_error("expected include directory: "+path.string());
        };
        for (const auto& path:project->sources)collect(collect, path, false);
        for (const auto& path:project->include_paths)collect(collect, path, true);
    } catch (const std::exception& e) { result.message = e.what(); return finish(CompilationStatus::input_error); }
    frontend::library::Search search{project->library_paths, project->provider_paths, project->providers, project->project_libraries, project->project_contracts, project->library_name, project->defines};
    // Never use source-only interfaces to produce a native artifact.
    search.editor_only = project->editor_only && request.semantic_highlighting && !request.artifact;
    if (!request.artifact && (search.editor_only || request.validate_intermediate) && !project->editor_projects.empty()) {
        search.editor_projects = project->editor_projects;
        search.read_directory = [&](const std::filesystem::path& path) {
            if (request.cancellation.stop_requested()) throw std::runtime_error("compilation cancelled");
            return documents.read_directory(capture, path);
        };
    }
    try {
    frontend::register_source_closure(sources, source_id, project->source_paths, diagnostics);
    if ((foreign_target || project->linux_link) && !sources.library_dependencies().empty()) {
        diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{},
            "cross-target Cinnabar library dependencies are not supported");
        return finish(CompilationStatus::diagnostics_error);
    }
    if (!diagnostics.has_errors()) { auto discovered = frontend::library::discover_sources(search, reader, sources, source_id, project->source_paths, diagnostics); if (!discovered)diagnostics.errors.push_back(discovered.error()); }
    } catch (const std::exception& e) { result.message = e.what(); return finish(CompilationStatus::input_error); }
    phase_timings.source_registration = std::chrono::steady_clock::now() - registration_started
        - (sources.lexing_duration() - pre_registration_lex) - (phase_timings.input_read - pre_registration_input);
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    if (diagnostics.has_errors() && !request.semantic_highlighting) return finish(CompilationStatus::diagnostics_error);

    const auto source_project_link = [&](const std::filesystem::path& link) {
        for (const auto& [name, directory] : project->project_libraries)
            if (search.editor_projects.contains(name) && link.stem() == name &&
                frontend::SourceFileTable::canonicalize(link.parent_path()) == frontend::SourceFileTable::canonicalize(directory))
                return true;
        return false;
    };
    for (const auto& link : project->native_links) {
        for (const auto& [name, directory] : project->project_libraries) {
            if (link.stem() != name ||
                frontend::SourceFileTable::canonicalize(link.parent_path()) != frontend::SourceFileTable::canonicalize(directory)) continue;
            if (search.editor_projects.contains(name) || reader(directory / (name + ".cbi")))
                sources.add_library_dependency(name);
        }
    }
    const auto library_resolution_started=std::chrono::steady_clock::now();
    auto generated = prepare_generated_interfaces(*project, request, sources, search, reader, triple.str(), result.external_work_deferred);
    if (!generated) { diagnostics.errors.push_back(generated.error()); return finish(CompilationStatus::diagnostics_error); }
    auto libraries = frontend::library::load(search, generated->reader(reader), sources, context, intermediate_program);
    if (!libraries) { diagnostics.errors.push_back(libraries.error()); return finish(CompilationStatus::diagnostics_error); }
    if (!intermediate_program.imported_thread_contracts.empty()) {
        const auto verified=[&](const std::filesystem::path& path) {
            return intermediate_program.verified_thread_archives.contains(frontend::SourceFileTable::canonicalize(path));
        };
        const auto target=request.artifact?request.artifact:request.validation_target;
        // This finite evidence slice does not yet verify symbol resolution
        // against arbitrary other native objects/archives. Refuse them
        // rather than let another artifact interpose on a proved wrapper.
        const bool competing=target!=backend::ArtifactKind::executable || !project->native_objects.empty() ||
            !project->foreign_link.empty() || !project->foreign_runtime.empty() ||
            std::any_of(project->native_links.begin(),project->native_links.end(),[&](const auto& path){return !verified(path);}) ||
            std::any_of(intermediate_program.native_links.begin(),intermediate_program.native_links.end(),[&](const auto& path){return !verified(path);}) ||
            std::any_of(sources.all().begin(),sources.all().end(),[](const auto& source){return source->foreign_source;});
        if (competing) {
            diagnostics.errors.emplace_back(core::ErrorCode::StateProofFailed,SourceSpan{},
                "producer-verified thread forwarding currently requires an executable without competing native artifacts");
            return finish(CompilationStatus::diagnostics_error);
        }
    }
    generated->bind_imports(sources);
    if (auto linked = generated->bind_private_linkage(sources, intermediate_program); !linked) { diagnostics.errors.push_back(linked.error()); return finish(CompilationStatus::diagnostics_error); }
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    phase_timings.library_resolution=std::chrono::steady_clock::now()-library_resolution_started;
    report(CompilationStage::parsing);
    frontend::ast::ast_builder builder(context, sources, diagnostics);
    std::optional<SemanticGraph::Result> replay;
    bool early_semantic_attempted=false,frontend_accepted=false;
    usize frontend_revisions{};
    std::shared_ptr<const frontend::ast::RevisionRoots> frontend_roots;
    std::chrono::nanoseconds early_semantic_time{};
    std::shared_ptr<const RetainedAST> retained_ast;
    if(retain_semantics&&!diagnostics.has_warnings()&&!diagnostics.has_information()) {
        const auto started=std::chrono::steady_clock::now();
        auto frontend=request.semantic_cache->replay_frontend(sources,capture,request.cancellation);
        if(frontend) {
            early_semantic_attempted=true;
            const auto semantic_started=std::chrono::steady_clock::now();
            auto attempt=request.semantic_cache->replay(frontend->context,sources,capture,intermediate_program,request.cancellation);
            early_semantic_time=std::chrono::steady_clock::now()-semantic_started;
            if(attempt) {
                replay.emplace(std::move(*attempt));
                context=std::move(frontend->context);
                builder.restore_environment(std::move(frontend->environment));
                frontend_revisions=frontend->revisions;frontend_roots=std::move(frontend->roots);frontend_accepted=true;
                phase_timings.parsing+=frontend->parsing;
                phase_timings.ast_construction+=std::chrono::steady_clock::now()-started-early_semantic_time-frontend->parsing;
                phase_timings.files_parsed=frontend->files_parsed;
                phase_timings.files_reused=frontend->files_reused;
                phase_timings.ast_files_built=frontend->files_parsed;
                phase_timings.ast_files_reused=frontend->files_reused;
                phase_timings.parser_statistics=frontend->statistics;
            } else {
                phase_timings.ast_construction+=std::chrono::steady_clock::now()-started-early_semantic_time;
                if(cached_names) {
                    ++phase_timings.semantic_replay_fallbacks;
                    phase_timings.semantic_replay_failure = request.semantic_cache->semantic_rejection();
                }
            }
        } else if(cached_names) {
            phase_timings.ast_construction+=std::chrono::steady_clock::now()-started;
            phase_timings.frontend_replay_failure = request.semantic_cache->frontend_rejection();
        }
    }
    if(!frontend_accepted) {
        const auto parsed = parse_target_sources(sources, builder, request, diagnostics, phase_timings);
        if (parsed != CompilationStatus::success) {
            return finish(parsed);
        }
        std::unordered_map<frontend::SourceFile::ID, usize, frontend::SourceFile::ID::Hash> ordinals;
        for (auto& fn:context.declarations.pool<frontend::ast::decl::Function>()) {
            auto ordinal = ordinals[fn.span.file]++;
            const auto& source = sources.get(fn.span.file);
            if (!source.imported_library_source)continue;
            if (auto symbol = source.library_symbols.find(ordinal); symbol != source.library_symbols.end()) {
                if (!fn.function_abi.empty()) {
                    const auto name = interner.find(fn.name);
                    const auto separator = name.rfind("::");
                    const auto native = separator == std::string_view::npos ? name : name.substr(separator + 2);
                    if (native != symbol->second) {
                        diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, fn.span, "CBI foreign symbol does not match declaration");
                        continue;
                    }
                }
                // Source-backed inline definitions are available for consumer
                // call expansion, but their ordinary callable identity stays in
                // the producing library (including when taking their address).
                fn.inline_imported = fn.meta_inline && !fn.forward_declaration && fn.body.kind && !fn.external;
                fn.external = !fn.inline_imported;
                fn.native_symbol = symbol->second; fn.dynamic_import = source.library_dynamic;
            }
        }
    }
    frontend::validate_module_imports(sources, diagnostics);
    if (diagnostics.has_errors())return finish(CompilationStatus::diagnostics_error);
    if (!request.artifact && !request.validate_intermediate) return finish(CompilationStatus::success);
    if(retain_semantics&&!frontend_accepted&&!diagnostics.has_warnings()&&!diagnostics.has_information()) {
        const auto started=std::chrono::steady_clock::now();
        retained_ast=RetainedAST::capture(context,builder.indexed_environment());
        phase_timings.ast_construction+=std::chrono::steady_clock::now()-started;
    }

    report(CompilationStage::semantic_analysis);
    const auto intermediate_started = std::chrono::steady_clock::now();
    intermediate::instantiation::Instantiator instantiator{};
    // A materialized source slot is internal, but a competing arbitrary
    // native object/link could still provide the old archive storage name.
    // Keep that build outside this bounded source-only storage projection.
    if (!std::all_of(project->native_links.begin(),project->native_links.end(),source_project_link) ||
        std::any_of(sources.all().begin(),sources.all().end(),[](const auto& file){return file->foreign_source;}))
        intermediate_program.materialize_source_globals=false;
    intermediate::ast_lowerer lowerer{context, sources, diagnostics, instantiator, intermediate_program};
    instantiator.record_dependencies(retain_semantics);
    intermediate::ast_lowerer::RootFilter retain_root;
    if (project->tests == false)
        retain_root = [&context](const intermediate::Program& candidate, const auto& root) {
            return !is_test_root(candidate, context, root);
        };
    const auto validation_target = request.artifact ? request.artifact : request.validation_target;
    const bool native_test_target =
        (validation_target == backend::ArtifactKind::executable || validation_target == backend::ArtifactKind::shared_library ||
         validation_target == backend::ArtifactKind::static_library) &&
        project->tests == true;
    std::vector<NativeTest> native_tests;
    bool test_finalization_started = false;
    intermediate::ast_lowerer::Finalize finalize;
    if (native_test_target) {
        finalize = [&](intermediate::ast_lowerer& semantic, intermediate::Program& candidate) -> core::Result<void> {
            test_finalization_started = true;
            auto discovered = discover_native_tests(candidate, context, sources, interner);
            if (!discovered) return std::unexpected(discovered.error());
            native_tests = std::move(*discovered);
            const intermediate::Type ordinary {candidate.find_builtin(frontend::Token::Kind::kw_void)->id};
            std::unordered_map<intermediate::Class::ID, intermediate::ast_lowerer::TestHarnessLifecycle, intermediate::Class::ID::Hash> lifecycles;
            for (auto& test : native_tests) {
                intermediate::Class::ID parent{};
                for (auto& harness : test.harnesses) {
                    auto previous = lifecycles.find(harness.type);
                    if (previous == lifecycles.end()) {
                        auto lifecycle = semantic.lower_native_test_harness(harness.type, parent, harness.span);
                        if (!lifecycle) return std::unexpected(lifecycle.error());
                        previous = lifecycles.emplace(harness.type, *lifecycle).first;
                    }
                    harness.initialize = previous->second.initialize;
                    harness.destroy = previous->second.destroy;
                    parent = harness.type;
                }
                if (candidate.find(test.function)->return_type == ordinary) continue;
                auto adapter = semantic.lower_native_test_status(test.function, test.span);
                if (!adapter) return std::unexpected(adapter.error());
                test.status_function = adapter->status_function;
                test.raised_types = std::move(adapter->raised_types);
            }
            return {};
        };
    }
    if (!replay&&!early_semantic_attempted&&retain_semantics&&!diagnostics.has_warnings()&&!diagnostics.has_information()) {
        auto attempt = request.semantic_cache->replay(context, sources, capture, intermediate_program, request.cancellation);
        if (attempt) replay.emplace(std::move(*attempt));
        if (!replay && cached_names) {
            ++phase_timings.semantic_replay_fallbacks;
            phase_timings.semantic_replay_failure = request.semantic_cache->semantic_rejection();
        }
    }
    if (replay && native_test_target) {
        // Test discovery is a query over the certified declaration frontier.
        // Recreate current source locations; the adapter IDs and typed
        // failure alternatives were created during the accepted full pass.
        auto fresh = discover_native_tests(replay->program, context, sources, interner);
        const auto* previous = request.semantic_cache->native_tests();
        bool exact = fresh && previous && fresh->size() == previous->size();
        if (exact) {
            for (usize i = 0; i < fresh->size(); ++i) {
                auto& current = (*fresh)[i];
                const auto& old = (*previous)[i];
                if (current.function != old.function || current.name != old.name ||
                    (old.status_function && !replay->program.find(old.status_function))) {
                    exact = false;
                    break;
                }
                if (current.harnesses.size() != old.harnesses.size()) { exact = false; break; }
                for (usize h = 0; h < current.harnesses.size(); ++h) {
                    auto& now = current.harnesses[h];
                    const auto& prior = old.harnesses[h];
                    if (now.type != prior.type || now.name != prior.name ||
                        !replay->program.find(prior.initialize) || !replay->program.find(prior.destroy)) { exact = false; break; }
                    now.initialize = prior.initialize;
                    now.destroy = prior.destroy;
                }
                if (!exact) break;
                current.status_function = old.status_function;
                current.raised_types = old.raised_types;
            }
        }
        if (exact) native_tests = std::move(*fresh);
        else {
            // No partial result may alter which tests are run. Reconstruct
            // the entire ordinary semantic graph if discovery disagrees.
            replay.reset();
            ++phase_timings.semantic_replay_fallbacks;
            phase_timings.semantic_replay_failure = "registered test graph changed";
        }
    }
    core::Result<intermediate::Program> program = replay ?
        core::Result<intermediate::Program>(std::move(replay->program)) :
        lowerer.lower(request.cancellation, retain_root, finalize);
    if (replay) {
        phase_timings.semantic_bodies_reused = replay->reused;
        phase_timings.semantic_bodies_rebuilt = replay->rebuilt;
    } else {
        ++phase_timings.intermediate_passes;
        if (program) phase_timings.semantic_bodies_rebuilt = std::count_if(program->functions.begin(),program->functions.end(),
            [](const auto& function) { return !function.external && !function.blocks.empty(); });
    }
    if (retain_semantics && program)
        program->semantic_revision = intermediate::Program::SemanticRevision{
            replay ? request.semantic_cache->generation() : 0, SemanticGraph::next_generation(),
            replay ? replay->changed : std::vector<intermediate::Function::ID>{}};
    // The emitter consumes a const Program. Preserve only the small link
    // metadata changed by finalization, and move the successfully validated
    // semantic Program into its snapshot instead of copying every body.
    struct SemanticLinkMetadata {
        std::vector<std::shared_ptr<const std::string>> native_objects;
        std::vector<std::filesystem::path> native_include_paths, native_links;
    };
    std::optional<SemanticLinkMetadata> semantic_candidate;
    std::shared_ptr<const intermediate::ast_lowerer::ReplayState> semantic_state;
    DocumentStore::Capture semantic_inputs;
    if (retain_semantics && program && !request.cancellation.stop_requested() &&
        !diagnostics.has_errors() && !diagnostics.has_warnings() && !diagnostics.has_information()) {
        semantic_candidate.emplace(SemanticLinkMetadata{program->native_objects,
            program->native_include_paths, program->native_links});
        semantic_state = replay ? replay->state : lowerer.capture_replay();
        semantic_inputs = capture;
    }
    phase_timings.intermediate_lowering = std::chrono::steady_clock::now() - intermediate_started + early_semantic_time;
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    if (!program) {
        diagnostics.errors.push_back(program.error());
        // A test declaration/outcome adapter diagnostic occurs after all
        // ordinary roots were lowered; it is not a failed replayable root.
        if (!test_finalization_started)
            recover_independent_semantic_errors(context, sources, diagnostics, instantiator, intermediate_program,
                retain_root, request.cancellation);
        return finish(CompilationStatus::diagnostics_error);
    }

    // A Cinnabar wrapper around a single compiler fence is not a native
    // entry. Its finite ordering obligation must be discharged at real
    // calls. A static producer can retain the complete source instead of
    // publishing a native symbol, and each consumer re-lowers it. Restrict
    // this projection to a scalar-only body without any hidden native,
    // global, callback, or reference identity.
    {
        using Kind=intermediate::Function::Instruction::Kind;
        using Term=intermediate::Function::BasicBlock::Terminator::Kind;
        std::set<usize> address_taken;
        for (const auto& owner:program->functions)
            for (const auto& block:owner.blocks) for (const auto& ins:block.instructions)
                if ((ins.kind==Kind::FunctionAddress || ins.kind==Kind::VirtualFunctionAddress) && ins.callee)
                    address_taken.insert(ins.callee.index());
        const bool source_module=std::any_of(sources.all().begin(),sources.all().end(),[](const auto& file) {
            return !file->imported_library_source && file->library_owner.empty() && !file->modules.empty();
        });
        for (auto& fn:program->functions) {
            fn.source_replayed_atomic_fence=false;
            if (!project->state_proofs || !fn.id || fn.blocks.empty() || !fn.exported || fn.external ||
                fn.native_extern || fn.abstract_contract || fn.inline_imported || fn.meta_inline ||
                fn.program_lifetime_helper || fn.anonymous_lambda || !fn.function_abi.empty() ||
                !fn.native_symbol.empty() || !fn.template_arguments.empty() || !fn.owner_arguments.empty() ||
                address_taken.contains(fn.id.index()) || fn.parameters.size()!=1 ||
                fn.parameters[0].type.pointer_depth || fn.parameters[0].type.reference_access ||
                fn.return_type!=intermediate::Type{program->find_builtin(frontend::Token::Kind::kw_void)->id} ||
                !sources.contains(fn.span.file)) continue;
            const auto& file=sources.get(fn.span.file);
            const bool static_source=validation_target==backend::ArtifactKind::static_library &&
                (source_module || file.imported_library_source || sources.is_source_library(file.library_owner));
            const bool executable_source=validation_target==backend::ArtifactKind::executable &&
                (file.imported_library_source || sources.is_source_library(file.library_owner));
            if (!static_source && !executable_source) continue;
            usize fences=0;
            bool closed=true;
            for (const auto& block:fn.blocks) {
                if (block.terminator.kind!=Term::Return && block.terminator.kind!=Term::Branch &&
                    block.terminator.kind!=Term::ConditionalBranch) closed=false;
                for (const auto& ins:block.instructions) {
                    switch (ins.kind) {
                    case Kind::Parameter:case Kind::Integer:case Kind::Boolean:
                    case Kind::ZeroInitialize:case Kind::Conversion:case Kind::Load:case Kind::Store:
                        break;
                    case Kind::Allocate:
                        if (ins.boolean) closed=false; // no dynamic stack storage
                        break;
                    case Kind::Call: {
                        const auto* callee=ins.callee?program->find(ins.callee):nullptr;
                        if (!callee || callee->function_abi!=core::intrinsic_binding ||
                            core::find_intrinsic(interner.find(callee->name))!=core::Intrinsic::AtomicFence) closed=false;
                        else ++fences;
                        break;
                    }
                    default:closed=false;break;
                    }
                }
            }
            if (closed && fences==1) fn.source_replayed_atomic_fence=true;
        }

        // Match frontend/library/build.cpp's standalone scalar, record and
        // thread publication gate. Include the native inputs installed below
        // this proof stage; on any ambiguity prefer exact caller source
        // replay rather than promising a contract that cannot be published.
        const auto dependency_names=sources.library_dependencies();
        const bool standalone_source_contracts=validation_target==backend::ArtifactKind::static_library &&
            !native_test_target && program->globals.empty() && program->startup_functions.empty() &&
            sources.native_binding_names().empty() && std::none_of(dependency_names.begin(),dependency_names.end(),[&](const auto& dep) {
                return (project->library_name.empty() || dep!=project->library_name) && !sources.is_private_generated_library(dep);
            }) && program->native_objects.empty() && program->native_links.empty() && program->foreign_sources.empty() &&
            project->native_objects.empty() && project->native_links.empty() && project->foreign_link.empty() && project->foreign_runtime.empty() &&
            std::none_of(sources.all().begin(),sources.all().end(),[](const auto& file){return file->foreign_source;});
        // Source lowering/instantiation is not a native callable entry.
        // Own rich static CBI exports may attempt an independent inference
        // to retain their established native binding; failure merely means
        // that exact source must be verified by a concrete consumer. Private
        // implementations and unbound imported source are contextual bodies,
        // not independent proof roots. A native ABI/address entry never
        // receives optional-probe status. Source-only retained implementations
        // have internal linkage, and omitted implementations have no body.
        for (auto& fn:program->functions) {
            fn.source_defer_candidate=false;
            fn.source_standalone_contracts_allowed=false;
            fn.source_replayed_caller_requirements=false;
            fn.source_private_abi_callback=false;
            fn.source_private_tls_accessor=false;
            if (!project->state_proofs || !fn.id || fn.blocks.empty() || fn.external ||
                fn.native_extern || fn.abstract_contract || fn.inline_imported || fn.meta_inline ||
                fn.program_lifetime_helper || fn.anonymous_lambda ||
                !fn.native_symbol.empty() || interner.find(fn.name)=="main" || !sources.contains(fn.span.file)) continue;
            const auto& file=sources.get(fn.span.file);
            if (file.interface_only || file.foreign_source || file.private_generated_source) continue;
            const bool executable_body=validation_target==backend::ArtifactKind::executable;
            const bool static_body=validation_target==backend::ArtifactKind::static_library;
            if (!fn.function_abi.empty()) {
                // A private ABI callback has no public source/native entry.
                // Only an actual address/reference edge from a retained root
                // can make its internal body callable. Rich CBI preserves
                // this declaration as source, never an externally linked
                // ABI symbol. Native exports, ordinary ABI definitions with
                // no source callback address, module-public declarations,
                // implicit class/virtual references and foreign bindings
                // are deliberately excluded.
                using SourceFunction=frontend::ast::decl::Function;
                const bool private_free_function=fn.declaration.kind==context.declarations.kind<SourceFunction>() &&
                    [&] {
                        const auto& declaration=context.declarations.pool<SourceFunction>().at(fn.declaration.index.index());
                        return declaration.kind==SourceFunction::Kind::Ordinary && !declaration.owner_class;
                    }();
                const bool retained_own_source=static_body && source_module && file.library_owner.empty() &&
                    !file.imported_library_source && address_taken.contains(fn.id.index());
                const bool replayed_source=(static_body || executable_body) && file.imported_library_source;
                if (private_free_function && !fn.exported && !frontend::symbol_context(file,fn.span.offset) &&
                    fn.function_abi!=core::intrinsic_binding && !fn.dynamic_import &&
                    (retained_own_source || replayed_source)) {
                    fn.source_private_abi_callback=true;
                    fn.source_replayed_caller_requirements=true;
                }
                continue;
            }
            if (executable_body || (static_body && (fn.source_replayed_template || file.imported_library_source ||
                    sources.is_source_library(file.library_owner)))) {
                fn.source_replayed_caller_requirements=true;
                continue;
            }
            // Rich CBI actually retains own ordinary source (not a generated
            // declaration or a directory provider not in this archive).
            if (!static_body || !source_module || !file.library_owner.empty()) continue;
            if (address_taken.contains(fn.id.index())) continue;
            const bool exposed=fn.exported || frontend::symbol_context(file,fn.span.offset);
            // The rich-interface writer cannot bind template owners,
            // deduced mutability instances or nonordinary declarations to
            // these callable contract formats. Keep their exact source
            // instead of inferring an unpublished concrete symbol.
            using SourceFunction=frontend::ast::decl::Function;
            using SourceClass=frontend::ast::decl::Class;
            bool callable_declaration=false;
            if (fn.declaration.kind==context.declarations.kind<SourceFunction>()) {
                const auto& declaration=context.declarations.pool<SourceFunction>().at(fn.declaration.index.index());
                const auto& types=context.parameter_lists.at(declaration.parameters.index()).types;
                const bool deduced=declaration.receiver_deduced || std::any_of(types.begin(),types.end(),[&](auto id) {
                    return context.types.get(id).kind==frontend::ast::TypeKind::Dependent &&
                        context.type_syntax.get(context.types.dependent(id).syntax).qualifier==frontend::Token::Kind::kw_auto;
                });
                callable_declaration=declaration.kind==SourceFunction::Kind::Ordinary && !deduced &&
                    context.template_parameter_lists.at(declaration.template_parameters.index()).parameters.empty() &&
                    (!declaration.owner_class || context.template_parameter_lists.at(context.declarations.pool<SourceClass>().at(
                        declaration.owner_class.index()).template_parameters.index()).parameters.empty());
            }
            const bool byte_candidate=std::any_of(fn.parameters.begin(),fn.parameters.end(),[](const auto& parameter) {
                return parameter.type.pointer_depth || parameter.type.reference_access;
            });
            if (exposed && callable_declaration && (standalone_source_contracts || byte_candidate)) {
                fn.source_defer_candidate=true;
                fn.source_standalone_contracts_allowed=standalone_source_contracts;
            } else fn.source_replayed_caller_requirements=true;
        }
    }

    // The compiler-generated private source TLS accessor has no independent
    // execution simply because its storage type was resolved. Like other
    // source bodies, every actual call is checked in its own thread state.
    // Producer-only accessors may be omitted only outside the final native
    // reference closure; final-consumer accessors materialize one real TLS
    // slot and guard and are never externally callable ABI bindings.
    if (project->state_proofs) {
        const bool own_module=std::any_of(sources.all().begin(),sources.all().end(),[](const auto& file) {
            return !file->imported_library_source && file->library_owner.empty() && !file->modules.empty();
        });
        for (const auto& [slot,id]:program->thread_local_accessors) {
            if (!id || id.index()>=program->functions.size()) continue;
            auto& accessor=program->functions.at(id.index());
            if (accessor.external || accessor.native_extern || accessor.blocks.empty() || !accessor.function_abi.empty()) continue;
            const bool source_producer=validation_target==backend::ArtifactKind::static_library && own_module &&
                !native_test_target && project->native_objects.empty() &&
                std::all_of(project->native_links.begin(),project->native_links.end(),source_project_link) &&
                std::none_of(sources.all().begin(),sources.all().end(),[](const auto& file){return file->foreign_source;}) &&
                intermediate::source_global_projection_eligible(*program,context,sources,slot,false);
            const bool source_consumer=validation_target==backend::ArtifactKind::executable &&
                program->materialized_source_global_slots.contains(slot) &&
                intermediate::source_global_projection_eligible(*program,context,sources,slot,true);
            if (source_producer || source_consumer) {
                accessor.source_private_tls_accessor=true;
                accessor.source_replayed_caller_requirements=true;
                accessor.source_defer_candidate=false;
            }
        }
    }

    // A directory source provider exposes names to this target's source
    // imports, but its ordinary definitions are private native implementations
    // in the consuming artifact, not entries exported by this target's CBI.
    // Keep independently callable foreign/native entry points unchanged.
    for (auto& fn : program->functions) if (sources.contains(fn.span.file) &&
        !fn.external && !fn.native_extern && fn.native_symbol.empty()) {
        const auto& file = sources.get(fn.span.file);
        if (file.imported_library_source || !sources.is_source_library(file.library_owner)) continue;
        if (fn.function_abi.empty()) fn.exported = false;
        // A non-exported ABI definition in a directory provider is a private
        // implementation callback, not a native symbol published by its
        // consumer. Retain the ABI, give it an unforgeable compiler-reserved
        // native identity and internal linkage. Never privatize an explicit
        // source-exported ABI definition or a foreign/native declaration.
        else if (!fn.exported && !fn.inline_imported && !fn.blocks.empty() &&
            !frontend::symbol_context(file, fn.span.offset))
            fn.native_symbol = intermediate::private_provider_abi_symbol(*program, interner, fn);
    }

    // A reserved ABI identity is never an ordinary source/CBI symbol. Check
    // producer provenance on every such definition before any verifier or
    // backend can use its private-linkage classification.
    for (const auto& fn : program->functions) if (intermediate::reserved_private_provider_abi_symbol(fn.native_symbol)) {
        const auto valid = intermediate::is_private_provider_abi_definition(*program, interner, fn) &&
            sources.contains(fn.span.file) && !sources.get(fn.span.file).imported_library_source &&
            sources.is_source_library(sources.get(fn.span.file).library_owner) &&
            !frontend::symbol_context(sources.get(fn.span.file), fn.span.offset);
        if (!valid) {
            diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, fn.span,
                "reserved private provider ABI symbol lacks compiler-owned source provenance");
            return finish(CompilationStatus::diagnostics_error);
        }
    }

    std::set<usize> omitted_private_functions;
    if (project->state_proofs) {
        // Re-check the actual initializer materialized from retained CBI
        // source. Archive absence is not evidence that an arbitrary
        // initializer is nonobservable or safe to move to program startup.
        for (auto slot:program->materialized_source_global_slots)
            if (intermediate::source_global_record_candidate(*program,context,slot) &&
                !intermediate::source_global_record_initializer(*program,slot)) {
                diagnostics.errors.emplace_back(core::ErrorCode::StateProofFailed,context.globals.at(slot).declaration.span,
                    "source-owned immutable record requires its exact nonobservable initializer and constructor");
                return finish(CompilationStatus::diagnostics_error);
            }
        auto immutable_storage = generated->bind_verified_storage(sources, context, *program, project->native_objects);
        if (!immutable_storage) {
            diagnostics.errors.push_back(immutable_storage.error());
            return finish(CompilationStatus::diagnostics_error);
        }
        intermediate::Function::ID test_entry;
        std::set<usize> preserving_tests;
        std::vector<intermediate::proof::HarnessBoundary> harness_boundaries;
        intermediate::proof::TestDiagnosticProjection test_diagnostics;
        // Even an empty test registry can have a declaration of the
        // private reporter. Native generation still binds it, so verify
        // the same binding and reject calls outside actual lifecycle steps.
        if (native_test_target) {
            auto installed = install_test_entry(*program, {}, native_tests, sources, interner, false, library_test_entry, false, true, &harness_boundaries, &test_diagnostics);
            if (!installed) { diagnostics.errors.push_back(installed.error()); return finish(CompilationStatus::diagnostics_error); }
            test_entry = program->functions.back().id;
            for (const auto& test : native_tests) if (!test.harnesses.empty())
                preserving_tests.insert((test.status_function ? test.status_function : test.function).index());
        }
        // A source-only interface emits a rich CBI containing declarations
        // and source, not native executable bodies. Its dependency target
        // may have a different type/profile environment from the consumer
        // (e.g. Tests). Check foreign declaration contracts here, but defer
        // executable state transitions to the actual resolved consumer. No
        // inferred native contracts are published by this projection.
        const bool source_interface=validation_target==backend::ArtifactKind::library_interface &&
            project->foreign_link.empty();
        std::optional<intermediate::Program> declarations_only;
        if (source_interface) {
            declarations_only.emplace(*program);
            declarations_only->startup_functions.clear();
            for (auto& fn:declarations_only->functions) fn.blocks=intermediate::Function::Blocks{};
        }
        const auto& verification_program=declarations_only ? *declarations_only : *program;
        auto layouts=backend::describe_object_layouts(verification_program,interner);
        if (!layouts) {diagnostics.errors.push_back(layouts.error());return finish(CompilationStatus::diagnostics_error);}
        const bool native_provider_elision =
            validation_target==backend::ArtifactKind::executable ||
            validation_target==backend::ArtifactKind::static_library ||
            validation_target==backend::ArtifactKind::shared_library;
        if (native_provider_elision)
            omitted_private_functions = intermediate::proof::unreachable_provider_functions(verification_program, sources, interner, test_entry);
        const auto preliminary_omitted=omitted_private_functions;
        auto proof = intermediate::proof::verify(verification_program, sources, interner, *layouts, request.cancellation, validation_target==backend::ArtifactKind::static_library,test_entry,preserving_tests,harness_boundaries,test_diagnostics,validation_target==backend::ArtifactKind::executable,omitted_private_functions,*immutable_storage,validation_target==backend::ArtifactKind::shared_library);
        if (!proof.cancelled && proof.diagnostics.empty() &&
            std::any_of(program->functions.begin(),program->functions.end(),[](const auto& fn) {return fn.source_defer_candidate;})) {
            // Restore only successfully inferred public native entries.
            // A deferred ordinary body can remain as an internal callee of
            // such an entry, but its actual transition was checked in that
            // caller's inference. Never publish its independent native ABI.
            for (auto& fn:program->functions) if (fn.source_defer_candidate) {
                const bool verified=proof.verified_source_roots.contains(fn.id.index());
                const bool deferred=proof.deferred_source_roots.contains(fn.id.index());
                if (verified==deferred) {
                    proof.diagnostics.emplace_back(core::ErrorCode::StateProofFailed,fn.span,
                        "ordinary source inference did not establish its native-binding decision");
                    continue;
                }
                fn.source_replayed_caller_requirements=deferred;
                fn.source_defer_candidate=false;
            }
            if (native_provider_elision)
                omitted_private_functions=intermediate::proof::unreachable_provider_functions(*program,sources,interner,test_entry);
            // Restoring an optionally inferred public native contract must
            // never materialize an ABI callback whose independent proof was
            // omitted in the preliminary actual-entry graph.
            for (auto index:preliminary_omitted) if (!omitted_private_functions.contains(index) &&
                program->functions.at(index).source_private_abi_callback)
                proof.diagnostics.emplace_back(core::ErrorCode::StateProofFailed,program->functions.at(index).span,
                    "restored native entry reaches a private ABI callback without an independent retained-context proof");
        }
        // An omitted private default source global must have no reference
        // from the final retained native graph except its own generated
        // direct initializer store. Its declaration/initializer are carried
        // by rich CBI and re-lowered once by the final source consumer.
        const bool has_source_module=std::any_of(sources.all().begin(),sources.all().end(),[](const auto& file) {
            return !file->imported_library_source && file->library_owner.empty() && !file->modules.empty();
        });
        if (validation_target==backend::ArtifactKind::static_library && has_source_module &&
            !native_test_target && !proof.cancelled && proof.diagnostics.empty() && project->native_objects.empty() &&
            std::all_of(project->native_links.begin(),project->native_links.end(),source_project_link) &&
            std::none_of(sources.all().begin(),sources.all().end(),[](const auto& file){return file->foreign_source;})) {
            using Kind=intermediate::Function::Instruction::Kind;
            std::set<usize> startup_ids;
            for (auto id:program->startup_functions) if (id) startup_ids.insert(id.index());
            for (usize slot=0;slot<context.globals.size();++slot) {
                if (!intermediate::source_global_projection_eligible(*program,context,sources,slot,false)) continue;
                if (intermediate::source_global_record_candidate(*program,context,slot)) {
                    if (!intermediate::source_global_record_initializer(*program,slot)) continue;
                    const auto& range=program->source_global_initializers.at(slot);
                    bool valid=true;
                    for (const auto& function:program->functions) {
                        if (!function.id || omitted_private_functions.contains(function.id.index())) continue;
                        for (const auto& block:function.blocks)
                            for (usize index=0;index<block.instructions.size();++index) {
                                const auto& ins=block.instructions[index];
                                if (ins.field_index!=slot) continue;
                                if (ins.kind==Kind::RegisterDestruction) valid=false;
                                if (ins.kind==Kind::GlobalAddress &&
                                    !(function.id==range.function && block.id==range.block &&
                                      index>=range.begin && index<range.end)) valid=false;
                            }
                    }
                    if (valid) program->omitted_source_global_slots.insert(slot);
                    continue;
                }
                if (auto tls=program->thread_local_accessors.find(slot);tls!=program->thread_local_accessors.end()) {
                    const auto* accessor=program->find(tls->second);
                    if (!accessor || !accessor->source_private_tls_accessor) continue;
                    if (!omitted_private_functions.contains(accessor->id.index())) {
                        proof.diagnostics.emplace_back(core::ErrorCode::StateProofFailed,accessor->span,
                            "source-owned TLS accessor has a retained native reference; an executable inter-thread storage contract is required");
                        continue;
                    }
                    std::set<usize> guard_slots;
                    bool valid=true;
                    for (const auto& block:accessor->blocks) for (const auto& ins:block.instructions) {
                        if (ins.kind==Kind::RegisterDestruction && ins.field_index==slot) valid=false;
                        if (ins.kind==Kind::GlobalAddress && ins.field_index!=slot) {
                            if (ins.field_index<program->named_storage.size() || !program->thread_local_slots.contains(ins.field_index)) valid=false;
                            else guard_slots.insert(ins.field_index);
                        }
                    }
                    // The generated guard and TLS object are private to the
                    // exact omitted accessor; no native body may use either.
                    for (const auto& fn:program->functions) if (!omitted_private_functions.contains(fn.id.index()))
                        for (const auto& block:fn.blocks) for (const auto& ins:block.instructions)
                            if ((ins.kind==Kind::GlobalAddress || ins.kind==Kind::RegisterDestruction) &&
                                (ins.field_index==slot || guard_slots.contains(ins.field_index))) valid=false;
                    if (!valid || guard_slots.size()!=1) {
                        proof.diagnostics.emplace_back(core::ErrorCode::StateProofFailed,accessor->span,
                            "source-owned TLS accessor lacks its exact private default storage and initialization guard");
                        continue;
                    }
                    program->omitted_source_global_slots.insert(slot);
                    program->omitted_source_global_slots.insert(guard_slots.begin(),guard_slots.end());
                    continue;
                }
                bool valid=true;unsigned initializers=0;
                for (const auto& function:program->functions) {
                    if (!function.id || omitted_private_functions.contains(function.id.index())) continue;
                    for (const auto& block:function.blocks) for (const auto& ins:block.instructions) {
                        if (ins.kind==Kind::RegisterDestruction && ins.field_index==slot) valid=false;
                        if (ins.kind!=Kind::GlobalAddress || ins.field_index!=slot) continue;
                        if (!startup_ids.contains(function.id.index()) || !ins.boolean || !ins.result || ++initializers!=1) {valid=false;continue;}
                        unsigned stores=0;
                        for (const auto& use_block:function.blocks) {
                            if (use_block.terminator.value==ins.result || use_block.terminator.condition==ins.result) valid=false;
                            for (const auto& use:use_block.instructions) for (usize arg=0;arg<use.arguments.size();++arg)
                                if (use.arguments[arg]==ins.result) {
                                    if (use.kind==Kind::Store && arg==0 && use.arguments.size()==2) ++stores;
                                    else valid=false;
                                }
                        }
                        if (!stores) valid=false;
                    }
                }
                if (valid && initializers==1) program->omitted_source_global_slots.insert(slot);
            }
        }
        if (source_interface && !proof.cancelled && proof.diagnostics.empty())
            proof.report="{\"status\":\"deferred_source_interface\","
                "\"reason\":\"source-only CBI carries no native bodies; executable transitions are verified in the consuming target\","
                "\"declarationVerification\":"+proof.report+"}";
        if (test_entry) program->functions.pop_back(); // proof-only root never enters the native image
        if (test_diagnostics.slot) {
            program->thread_local_slots.erase(*test_diagnostics.slot);
            program->globals.pop_back(); // native generator owns the real TLS definition
        }
        result.state_proofs = std::move(proof.report);
        program->exported_scalar_contracts = std::move(proof.scalar_contracts);
        program->exported_byte_contracts = std::move(proof.byte_contracts);
        program->exported_record_contracts = std::move(proof.record_contracts);
        program->exported_thread_contracts = std::move(proof.thread_contracts);
        if (proof.cancelled) return finish(CompilationStatus::cancelled);
        if (!proof.diagnostics.empty()) {
            for (auto& error : proof.diagnostics) diagnostics.errors.push_back(std::move(error));
            return finish(CompilationStatus::diagnostics_error);
        }
    }

    if (auto validated = validate_native_symbols(*program, interner); !validated) {
        diagnostics.errors.push_back(validated.error());
        return finish(CompilationStatus::diagnostics_error);
    }

    // Foreign bindings watch the native inputs during validation as well as
    // publication, so a native artifact replacement invalidates the descriptor.
    if (!search.editor_only && !project->foreign_link.empty()) {
        if (!reader(project->foreign_link) || (!project->foreign_runtime.empty() && !reader(project->foreign_runtime))) {
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, "explicit native library or runtime file not found");
            return finish(CompilationStatus::diagnostics_error);
        }
    }
    program->native_objects = project->native_objects;
    for (const auto& path:project->include_paths)if (std::find(program->native_include_paths.begin(), program->native_include_paths.end(), path) == program->native_include_paths.end())program->native_include_paths.push_back(path);
    for (const auto& file:sources.all())if (file->foreign_source && !sources.has_interface_generator(file->canonical_path)) {
        if (foreign_target || project->linux_link) {
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{},
                "cross-target external frontend input is not supported: " + frontend::source_path_to_utf8(file->canonical_path));
            return finish(CompilationStatus::diagnostics_error);
        }
        if (request.artifact && (!request.run_external_tools || project->editor_only || request.semantic_highlighting)) {
            result.external_work_deferred = true;
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{},
                "external frontend required; build the target first: " + frontend::source_path_to_utf8(file->canonical_path));
            return finish(CompilationStatus::diagnostics_error);
        }
        program->foreign_sources.push_back({file->canonical_path, file->contents, project->frontends.at(file->canonical_path.extension().string())});
    }
    if (!search.editor_only) for (const auto& link:project->native_links) {
        if (source_project_link(link)) continue;
        if (!reader(link)) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, "explicit native link file not found: "+link.string()); return finish(CompilationStatus::diagnostics_error); }
        if (std::find(program->native_links.begin(), program->native_links.end(), link) == program->native_links.end())
            program->native_links.push_back(link);
    }
    intermediate::Function::ID application_entry;
    std::string archive_provider;
    if (validation_target == backend::ArtifactKind::executable ||
        validation_target == backend::ArtifactKind::static_library) {
        std::set<std::string> projected_archives;
        for (const auto& link : project->native_links)
            if (source_project_link(link) && (link.extension() == ".a" || link.extension() == ".lib"))
                projected_archives.insert(link.stem().string());
        auto entry = validate_native_entry(*program, context, sources, interner, generated->reader(reader),
            validation_target == backend::ArtifactKind::executable, search.editor_only, project->native_links, archive_provider,
            projected_archives);
        if (!entry) {
            diagnostics.errors.push_back(entry.error());
            return finish(CompilationStatus::diagnostics_error);
        }
        application_entry = *entry;
    }
    if (native_test_target) {
        result.test_evidence = build_test_evidence(*program, native_tests, sources, interner);
        // Only a proof-closed executable has the sealed subset protocol.
        // Foreign symbols anywhere could override compiler-generated runtime
        // calls, even if not reachable by the test dependency closure.
        result.test_selective_runner = emitter == &backend::compile && validation_target == backend::ArtifactKind::executable &&
            application_entry && archive_provider.empty() && !native_tests.empty() &&
            native_tests.size() <= max_selective_tests &&
            std::all_of(result.test_evidence.begin(), result.test_evidence.end(), [](const auto& test) { return test.reusable; }) &&
            std::none_of(program->functions.begin(), program->functions.end(), [&](const auto& function) {
                return function.external || function.native_extern || function.dynamic_import ||
                    (!function.function_abi.empty() && function.id != application_entry) ||
                    (!function.native_symbol.empty() && function.id != application_entry);
            });
    }
    // The test runner rewrites application entry symbols and appends its
    // own functions. Keep the semantic snapshot before that rewrite, sharing
    // immutable function blocks while the disposable emission copy changes.
    std::optional<intermediate::Program> pre_test_program;
    if (semantic_candidate && native_test_target) pre_test_program.emplace(*program);
    const auto test_suffix = program->functions.size();
    if (native_test_target && (!search.editor_only || application_entry || !archive_provider.empty() ||
        validation_target != backend::ArtifactKind::executable)) {
        const bool static_library = validation_target == backend::ArtifactKind::static_library;
        if (!application_entry && !archive_provider.empty() && validation_target == backend::ArtifactKind::executable) {
            application_entry = register_archive_provider(*program, interner, archive_provider);
        }
        auto installed = install_test_entry(*program, application_entry, native_tests, sources, interner,
            static_library || validation_target == backend::ArtifactKind::shared_library,
            static_library ? core::archive_test_symbol(project->library_name) : library_test_entry, result.test_selective_runner);
        if (!installed) {
            diagnostics.errors.push_back(installed.error());
            return finish(CompilationStatus::diagnostics_error);
        }
    }
    // The real native runner has now been generated. Its reference graph
    // must not introduce any edge to a body omitted by the closed proof
    // runner. Treat a disagreement as a verifier error, not a linker guess.
    if (!omitted_private_functions.empty()) {
        for (const auto& fn : program->functions) {
            if (omitted_private_functions.contains(fn.id.index())) continue;
            for (const auto& block : fn.blocks) for (const auto& ins : block.instructions)
                if (ins.callee && omitted_private_functions.contains(ins.callee.index())) {
                    diagnostics.errors.emplace_back(core::ErrorCode::StateProofFailed, ins.span,
                        "native reference reaches a deferred source-provider body");
                    return finish(CompilationStatus::diagnostics_error);
                }
        }
        for (auto id : program->startup_functions) if (omitted_private_functions.contains(id.index())) {
            diagnostics.errors.emplace_back(core::ErrorCode::StateProofFailed, SourceSpan{},
                "native startup references a deferred source-provider body");
            return finish(CompilationStatus::diagnostics_error);
        }
        for (const auto& [slot, id] : program->thread_local_accessors) if (omitted_private_functions.contains(id.index())) {
            const auto* accessor=program->find(id);
            if (accessor && accessor->source_private_tls_accessor &&
                (program->omitted_source_global_slots.contains(slot) || program->materialized_source_global_slots.contains(slot)))
                continue; // no retained native reference; this is a source-only initializer
            diagnostics.errors.emplace_back(core::ErrorCode::StateProofFailed, SourceSpan{},
                "native TLS accessor references a deferred source-provider body");
            return finish(CompilationStatus::diagnostics_error);
        }
    }

    // Keep source/native declaration consistency checks above, including
    // duplicate ordinary definitions. Then remove every deferred provider
    // body before native emission. A bodyless ordinary declaration retains
    // the original mangled identity only for type bookkeeping; it cannot
    // supply callable native code or be exported by this target's CBI.
    // Remove exactly the proved-unused default initializer stores and their
    // storage designations from producer startup. Default scalar/null
    // initializer values have no side effects; unrelated startup remains.
    // A backend attempt to access an omitted slot is rejected, not emitted.
    if (!program->omitted_source_global_slots.empty()) for (auto id:program->startup_functions) {
        auto& startup=program->functions.at(id.index());
        using Kind=intermediate::Function::Instruction::Kind;
        // Whole immutable-record declaration slices contain only local
        // scalar evaluation and the checked nonobservable constructor.
        // Remove in reverse index order; unrelated initializer order stays.
        std::map<usize,std::vector<std::pair<usize,usize>>> omitted_records;
        for (auto slot:program->omitted_source_global_slots) {
            const auto found=program->source_global_initializers.find(slot);
            if (found!=program->source_global_initializers.end() && found->second.function==id)
                omitted_records[found->second.block.index()].emplace_back(found->second.begin,found->second.end);
        }
        for (auto& [block,ranges]:omitted_records) {
            std::sort(ranges.rbegin(),ranges.rend());
            auto& instructions=startup.blocks.at(block).instructions;
            for (const auto& [begin,end]:ranges)
                instructions.erase(instructions.begin()+begin,instructions.begin()+end);
        }
        std::set<usize> omitted_addresses;
        for (const auto& block:startup.blocks) for (const auto& ins:block.instructions)
            if (ins.kind==Kind::GlobalAddress && program->omitted_source_global_slots.contains(ins.field_index))
                omitted_addresses.insert(ins.result.index());
        if (omitted_addresses.empty() && omitted_records.empty()) continue;
        for (auto& block:startup.blocks) std::erase_if(block.instructions,[&](const auto& ins) {
            return (ins.kind==Kind::GlobalAddress && ins.result && omitted_addresses.contains(ins.result.index())) ||
                (ins.kind==Kind::Store && !ins.arguments.empty() && ins.arguments.front() && omitted_addresses.contains(ins.arguments.front().index()));
        });
        // Debug/proof-only indices referred to the pre-projection startup;
        // proof was already completed, and startup is compiler-generated.
        startup.debug_bindings.clear();startup.debug_scopes.clear();
        startup.lifetime_ends.clear();startup.lifetime_transitions.clear();
    }
    const intermediate::NativeMangler mangler(*program, interner);
    for (auto index : omitted_private_functions) {
        auto& fn = program->functions.at(index);
        fn.native_symbol = mangler.function(fn) + "#" + std::to_string(fn.id.index());
        fn.external = true;
        fn.blocks = intermediate::Function::Blocks{};
        fn.lifetime_ends.clear();
        fn.lifetime_transitions.clear();
        fn.debug_scopes.clear();
        fn.debug_bindings.clear();
    }

    if (pre_test_program && program->semantic_revision && program->semantic_revision->base) {
        // Regenerated harness code may embed shifted source line strings.
        // Include all its defined functions in the certified dirty set.
        for (usize i = test_suffix; i < program->functions.size(); ++i)
            if (!program->functions[i].external) program->semantic_revision->rebuilt.push_back(program->functions[i].id);
    }
    const auto publish_semantics = [&] {
        if (!semantic_candidate || request.cancellation.stop_requested()) return;
        const auto started=std::chrono::steady_clock::now();
        // Preserve the pre-test semantic program and stable logical links.
        // Private generated archive copies and launcher functions are only
        // products of the disposable emission pass, never cache identities.
        auto& retained_program = pre_test_program ? *pre_test_program : *program;
        retained_program.native_objects=std::move(semantic_candidate->native_objects);
        retained_program.native_include_paths=std::move(semantic_candidate->native_include_paths);
        retained_program.native_links=std::move(semantic_candidate->native_links);
        // The accepted frontend path leaves its AST untouched by replay
        // lowering (which owns a private candidate). Move it into the next
        // immutable AST snapshot instead of copying that aggregate again.
        if(frontend_accepted)retained_ast=RetainedAST::capture_moved(std::move(context),builder.indexed_environment(),frontend_revisions,std::move(frontend_roots));
        const auto& retained_context=frontend_accepted&&retained_ast?retained_ast->context:context;
        auto retention=request.semantic_cache->publish(identifiers,std::move(retained_program),
            replay ? std::move(replay->instances) : std::move(instantiator),std::move(semantic_state),
            retained_context,sources,std::move(semantic_inputs),std::move(retained_ast),replay?&*replay:nullptr,std::move(native_tests),request.reclaim_resident);
        phase_timings.ast_cache_bytes=retention.ast_bytes;
        phase_timings.semantic_cache_bytes=retention.bytes;
        phase_timings.semantic_cache_retained=retention.stored;
        phase_timings.semantic_cache_commit=std::chrono::steady_clock::now()-started;
    };
    // Prepare the same validated interface for a library check and build.
    // This is an in-memory operation, not serialization or native emission;
    // preparation may reject invalid exports and completeness of contracts.
    std::filesystem::path output;
    std::optional<frontend::library::Interface> interface;
    if (validation_target) {
        const auto kind = *validation_target;
        output = native_output_path(request.output, project->entry, kind,
            explicit_linux_link, foreign_target && triple.isOSLinux());
        if (!search.editor_only && (frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface)) {
            report(CompilationStage::building_interface);
            auto name = project->library_name.empty() ? output.stem().string() : project->library_name;
            auto built = frontend::library::build(name, kind, output, sources, context, *program, project->foreign_link, project->foreign_runtime);
            if (!built) { diagnostics.errors.push_back(built.error()); return finish(CompilationStatus::diagnostics_error); }
            interface = std::move(*built);
        }
    }
    result.validated = true;
    const auto check_finished = std::chrono::steady_clock::now();
    if (measure_check) phase_timings.checking = check_finished - compilation_started;
    if (!request.artifact) {
        publish_semantics();
        return finish(CompilationStatus::success);
    }
    generation_started = check_finished;
    if (diagnostics.has_warnings() || diagnostics.has_information()) {
        result.validation_diagnostics = frontend::render_source_diagnostics(sources, diagnostics, request.diagnostics);
        auto structured = request.diagnostics;
        structured.format = core::DiagnosticFormat::json;
        result.validation_structured_diagnostics = request.diagnostics.format == core::DiagnosticFormat::json
            ? result.validation_diagnostics : frontend::render_source_diagnostics(sources, diagnostics, structured);
    }

    const auto kind = *request.artifact;
    if (kind == backend::ArtifactKind::library_interface) {
        try {
            if (!project->foreign_link.empty()) {
                auto native = reader(project->foreign_link);
                if (!native)throw std::runtime_error("native link file not found");
                interface->link_fingerprint = frontend::library::artifact_fingerprint(*native);
            }
            if (!project->foreign_runtime.empty()) {
                auto runtime = reader(project->foreign_runtime);
                if (!runtime)throw std::runtime_error("native runtime file not found");
                interface->runtime_fingerprint = frontend::library::artifact_fingerprint(*runtime);
            }
            if (!output.parent_path().empty())std::filesystem::create_directories(output.parent_path());
            frontend::library::write_interface(output, *interface);
            result.artifact = output;
            return finish(CompilationStatus::success);
        } catch (const std::exception& e) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, e.what());
            return finish(CompilationStatus::diagnostics_error); }
    }

    // Individual LLVM/LLD calls are not interruptible. The coordinator builds
    // into private storage and discards cancelled or superseded results.
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    generated->bind_native_archives(*program);
    if (project->target.debug) capture_debug_sources(*program, sources, capture);
    report(CompilationStage::emitting_native);
    ++phase_timings.backend_passes;
    auto compiled = !generated->verified_native_archives.empty() && emitter == &backend::compile
        ? backend::compile_verified_archives(*program, output, kind, interner, phase_timings.backend,
            request.native_cache, request.cancellation, request.reclaim_resident, generated->verified_native_archives)
        : request.native_cache && emitter == &backend::compile
        ? backend::compile_incremental(*program, output, kind, interner, phase_timings.backend,
            *request.native_cache, request.cancellation, request.reclaim_resident)
        : emitter(*program, output, kind, interner, phase_timings.backend, request.cancellation);
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    if (!compiled) {
        diagnostics.errors.push_back(compiled.error());
        return finish(CompilationStatus::diagnostics_error);
    }
    try {
        if (interface) {
            auto link = frontend::library::link_path(output, kind);
            interface->link_fingerprint = frontend::library::file_fingerprint(link);
            if (!interface->runtime_file.empty())interface->runtime_fingerprint = frontend::library::file_fingerprint(output);
            auto descriptor = frontend::library::interface_path(output, interface->name);
            frontend::library::write_interface(descriptor, *interface);
            if (!interface->thread_contracts.empty() && (kind!=backend::ArtifactKind::static_library || emitter!=&backend::compile))
                throw std::runtime_error("thread forwarding evidence must be issued by the actual static compiler backend");
            frontend::library::publish_thread_evidence(descriptor,link,*interface);
            result.companions.push_back(descriptor);
            if (link != output)result.companions.push_back(link);
        }
        publish_runtime_libraries(output, kind, program->runtime_libraries, result.companions);
    } catch (const std::exception& e) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, e.what());
        return finish(CompilationStatus::diagnostics_error); }
    if (native_test_target && kind == backend::ArtifactKind::static_library)
        result.static_test_plan = StaticTestPlan{program->library_name, program->target_triple,
            program->native_links, program->runtime_libraries};
    report(CompilationStage::finalizing);
    publish_semantics();
    result.artifact = output;
    return finish(CompilationStatus::success);
}
} // namespace driver
