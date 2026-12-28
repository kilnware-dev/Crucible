#include "driver/session/parsing.hpp"
#include "intermediate/native_symbol.hpp"
#include "driver/compilation_session.hpp"
#include "driver/generated_materialization.hpp"
#include "core/native_target.hpp"
#include "driver/test_runner.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/ast/builder.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "driver/session/semantic_diagnostics.hpp"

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
    CompilationResult result;
    result.revision = documents.revision();
    auto& phase_timings = result.timings;
    if (!project) {
        result.message = "no open project";
        return result;
    }
    result.settings = *project;
    if (request.cancellation.stop_requested()) {
        result.status = CompilationStatus::cancelled;
        return result;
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
        *requested_target != backend::ArtifactKind::shared_library) {
        result.message = "embedded tests require an executable or shared library target";
        return result;
    }
    const bool explicit_linux_link = project->linux_link && requested_target == backend::ArtifactKind::executable;
    if (foreign_target || project->linux_link) {
        if (requested_target && *requested_target != backend::ArtifactKind::object &&
            *requested_target != backend::ArtifactKind::assembly && *requested_target != backend::ArtifactKind::llvm_ir &&
            *requested_target != backend::ArtifactKind::bitcode && !explicit_linux_link) {
            result.message = "cross-target linking and library interfaces are not supported";
            if (*requested_target == backend::ArtifactKind::executable && triple.isOSLinux())
                result.message = "cross-target Linux linking requires linker, sysroot, crt-directory and dynamic-linker";
            return result;
        }
        if (!project->native_links.empty() || !project->foreign_link.empty() || !project->foreign_runtime.empty() ||
            !project->library_name.empty()) {
            result.message = "cross-target native dependencies are not supported";
            return result;
        }
        if (project->tests == true) {
            result.message = "cross-target test execution is not supported";
            return result;
        }
    }
    if (request.artifact && *request.artifact != backend::ArtifactKind::library_interface && !emitter) {
        result.message = "no native artifact emitter configured";
        return result;
    }

    // A published editor index owns its previous source/token interner. Never
    // mutate it from another revision. Otherwise reclaim only at policy limits.
    if (identifiers.use_count() > 1 || identifiers->storage_bytes() > project->interner_byte_limit ||
        identifiers->size() > project->interner_symbol_limit) {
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
    if (request.lexical_caches) {
        phase_timings.lexical_cache_enabled = true;
        phase_timings.lexical_cache_entries_before = request.lexical_caches->size();
        for (const auto& [path, caches] : *request.lexical_caches)
            phase_timings.lexical_cache_bytes_before += caches.first.retained_bytes() + caches.second.retained_bytes();
        if (phase_timings.lexical_cache_bytes_before > 32 * 1024 * 1024) {
            phase_timings.lexical_cache_cleared = true;
            request.lexical_caches->clear();
        }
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
            for (const auto& [path, caches] : *request.lexical_caches)
                phase_timings.lexical_cache_bytes_after += caches.first.retained_bytes() + caches.second.retained_bytes();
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
        phase_timings.total = std::chrono::steady_clock::now() - compilation_started;
        return std::move(result);
    };

    // Capture the exact toolchain inputs for the normal coordinator's
    // publication/revision check. Backend path checks are repeated before link.
    if (explicit_linux_link && request.artifact) {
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

    // Preserve the original registration/AST/lowering ordering and fresh
    // Program per invocation. Intermediate and AST storage are not cached.
    const auto builtin_registration_started = std::chrono::steady_clock::now();
    intermediate::Program intermediate_program{interner};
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
    if (search.editor_only) {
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

    for (const auto& link : project->native_links) {
        for (const auto& [name, directory] : project->project_libraries) {
            if (link.stem() != name ||
                frontend::SourceFileTable::canonicalize(link.parent_path()) != frontend::SourceFileTable::canonicalize(directory)) continue;
            if (search.editor_projects.contains(name) || reader(directory / (name + ".cbi")))
                sources.add_library_dependency(name);
        }
    }
    auto generated = prepare_generated_interfaces(*project, request, sources, search, reader, triple.str());
    if (!generated) { diagnostics.errors.push_back(generated.error()); return finish(CompilationStatus::diagnostics_error); }
    auto libraries = frontend::library::load(search, generated->reader(reader), sources, context, intermediate_program);
    if (!libraries) { diagnostics.errors.push_back(libraries.error()); return finish(CompilationStatus::diagnostics_error); }
    generated->bind_imports(sources);
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    frontend::ast::ast_builder builder(context, sources, diagnostics);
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
            fn.external = true; fn.native_symbol = symbol->second; fn.dynamic_import = source.library_dynamic;
        }
    }
    frontend::validate_module_imports(sources, diagnostics);
    if (diagnostics.has_errors())return finish(CompilationStatus::diagnostics_error);
    if (!request.artifact && !request.validate_intermediate) return finish(CompilationStatus::success);

    intermediate::instantiation::Instantiator instantiator{};
    intermediate::ast_lowerer lowerer{context, sources, diagnostics, instantiator, intermediate_program};
    const auto intermediate_started = std::chrono::steady_clock::now();
    ++phase_timings.intermediate_passes;
    intermediate::ast_lowerer::RootFilter retain_root;
    if (project->tests == false)
        retain_root = [&context](const intermediate::Program& candidate, const auto& root) {
            return !is_test_root(candidate, context, root);
        };
    const auto validation_target = request.artifact ? request.artifact : request.validation_target;
    const bool native_test_target =
        (validation_target == backend::ArtifactKind::executable || validation_target == backend::ArtifactKind::shared_library) &&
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
            for (auto& test : native_tests) {
                if (candidate.find(test.function)->return_type == ordinary) continue;
                auto adapter = semantic.lower_native_test_status(test.function, test.span);
                if (!adapter) return std::unexpected(adapter.error());
                test.status_function = adapter->status_function;
                test.raised_types = std::move(adapter->raised_types);
            }
            return {};
        };
    }
    auto program = lowerer.lower(request.cancellation, retain_root, finalize);
    phase_timings.intermediate_lowering = std::chrono::steady_clock::now() - intermediate_started;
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

    // Distinct ordinary definitions must not acquire different identities merely
    // because the backend assigns each instance a unique suffix.
    std::unordered_map<std::string, const intermediate::Function*> ordinary_definitions;
    const intermediate::NativeMangler ordinary_mangler(*program, interner);
    for (const auto& fn : program->functions) {
        if (fn.external || fn.native_extern || !fn.function_abi.empty() ||
            !fn.template_arguments.empty() || !fn.owner_arguments.empty()) continue;
        auto [it, inserted] = ordinary_definitions.emplace(ordinary_mangler.function(fn), &fn);
        if (!inserted && it->second->declaration.index != fn.declaration.index) {
            core::Error error{core::ErrorCode::SemanticError, fn.span, "multiple definitions of function"};
            error.add_label(it->second->span, "previous definition");
            diagnostics.errors.push_back(std::move(error));
            return finish(CompilationStatus::diagnostics_error);
        }
    }

    // Check native extern signatures semantically, not just by LLVM layout.
    std::unordered_map<std::string, const intermediate::Function*> native_externs;
    const intermediate::NativeMangler mangler(*program, interner);
    for (auto& fn : program->functions) {
        if (!fn.native_extern) continue;
        const auto symbol = mangler.function(fn);
        if (!fn.native_symbol.empty() && fn.native_symbol != symbol) {
            diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, fn.span, "CBI native symbol does not match declaration");
            return finish(CompilationStatus::diagnostics_error);
        }
        fn.native_symbol = symbol;
        auto [it, inserted] = native_externs.emplace(fn.native_symbol, &fn);
        if (inserted) continue;
        const auto& prior = *it->second;
        bool compatible = prior.return_type == fn.return_type && prior.parameters.size() == fn.parameters.size();
        if (compatible) for (usize i = 0; i < fn.parameters.size(); ++i)
            compatible &= prior.parameters[i].type == fn.parameters[i].type;
        if (!compatible || (!prior.external && !fn.external)) {
            diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, fn.span,
                "incompatible or duplicate native extern: " + fn.native_symbol);
            return finish(CompilationStatus::diagnostics_error);
        }
        if (!fn.external) it->second = &fn;
    }

    // Foreign bindings watch the native inputs during validation as well as
    // publication, so a native artifact replacement invalidates the descriptor.
    if (!search.editor_only && !project->foreign_link.empty()) {
        if (!reader(project->foreign_link) || (!project->foreign_runtime.empty() && !reader(project->foreign_runtime))) {
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, "explicit native library or runtime file not found");
            return finish(CompilationStatus::diagnostics_error);
        }
        if (!request.artifact) {
            auto checked = frontend::library::build(project->library_name, backend::ArtifactKind::library_interface,
                project->entry, sources, context, *program, project->foreign_link, project->foreign_runtime);
            if (!checked) { diagnostics.errors.push_back(checked.error()); return finish(CompilationStatus::diagnostics_error); }
        }
    }
    for (const auto& path:project->include_paths)if (std::find(program->native_include_paths.begin(), program->native_include_paths.end(), path) == program->native_include_paths.end())program->native_include_paths.push_back(path);
    for (const auto& file:sources.all())if (file->foreign_source && !sources.has_interface_generator(file->canonical_path)) {
        if (foreign_target || project->linux_link) {
            diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{0, 0, file->id},
                "cross-target external frontend inputs are not supported");
            return finish(CompilationStatus::diagnostics_error);
        }
        if (request.artifact && !project->external_frontends_authorized) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{0, 0, file->id}, "external frontend not authorized; use trust frontends in the live shell"); return finish(CompilationStatus::diagnostics_error); }
        program->foreign_sources.push_back({file->canonical_path, file->contents, project->frontends.at(file->canonical_path.extension().string())});
    }
    if (!search.editor_only) for (const auto& link:project->native_links) {
        if (!reader(link)) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, "explicit native link file not found: "+link.string()); return finish(CompilationStatus::diagnostics_error); }
        if (std::find(program->native_links.begin(), program->native_links.end(), link) == program->native_links.end())
            program->native_links.push_back(link);
    }
    intermediate::Function::ID application_entry;
    if (validation_target && *validation_target == backend::ArtifactKind::executable) {
        using K = frontend::Token::Kind;
        const auto primitive = [&](intermediate::Type type, K kind, u32 depth) {
            const auto* definition = program->find(type.class_type);
            return definition && !definition->declaration.index && definition->builtin_type == kind &&
                type.pointer_depth == depth && !type.reference_access && !type.mutable_pointers;
        };
        const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
        for (const auto& fn : program->functions) {
            if (!fn.id || fn.external || interner.find(fn.name) != "main") continue;
            if (application_entry && project->tests == true) {
                diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, fn.span,
                    "test runner requires a single application entry");
                return finish(CompilationStatus::diagnostics_error);
            }
            application_entry = fn.id;
            bool declares_failures = false;
            if (fn.declaration.kind == context.declarations.kind<frontend::ast::decl::Function>() && fn.declaration.index) {
                const auto& declaration = declarations.at(fn.declaration.index.index());
                declares_failures = declaration.infer_failures || !declaration.failure_types.empty();
            }
            if (declares_failures || !primitive(fn.return_type, K::kw_i32, 0) || fn.parameters.size() != 2 ||
                !primitive(fn.parameters[0].type, K::kw_i32, 0) || !primitive(fn.parameters[1].type, K::kw_char, 2)) {
                diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, fn.span,
                    "executable entry point must be fn main(i32, char**) -> i32 without a failure declaration");
                return finish(CompilationStatus::diagnostics_error);
            }
        }
        // A foreign source may provide the native entry point instead; its
        // own frontend and the linker validate that definition.
        if (!application_entry && program->foreign_sources.empty()) {
            diagnostics.errors.emplace_back(core::ErrorCode::SemanticError, SourceSpan{},
                "executable target must define main");
            return finish(CompilationStatus::diagnostics_error);
        }
    }
    if (native_test_target) {
        auto installed = install_test_entry(*program, application_entry, native_tests, sources, interner,
            validation_target == backend::ArtifactKind::shared_library);
        if (!installed) {
            diagnostics.errors.push_back(installed.error());
            return finish(CompilationStatus::diagnostics_error);
        }
    }
    result.validated = !request.artifact || project->foreign_link.empty();
    if (!request.artifact) return finish(CompilationStatus::success);
    if (diagnostics.has_warnings() || diagnostics.has_information()) {
        result.validation_diagnostics = frontend::render_source_diagnostics(sources, diagnostics, request.diagnostics);
        auto structured = request.diagnostics;
        structured.format = core::DiagnosticFormat::json;
        result.validation_structured_diagnostics = request.diagnostics.format == core::DiagnosticFormat::json
            ? result.validation_diagnostics : frontend::render_source_diagnostics(sources, diagnostics, structured);
    }

    auto output = request.output;
    if (output.empty()) {
        output = project->entry;
        switch (*request.artifact) {
        case backend::ArtifactKind::executable:
            output.replace_extension(explicit_linux_link ? "" : ".exe");
            break;
        case backend::ArtifactKind::object:
            output.replace_extension(foreign_target && triple.isOSLinux() ? ".o" : ".obj");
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


    std::optional<frontend::library::Interface> interface;
    const auto kind = *request.artifact;
    if (frontend::library::is_library(kind) || kind == backend::ArtifactKind::library_interface) {
        auto name = project->library_name.empty() ? output.stem().string():project->library_name;
        auto built = frontend::library::build(name, kind, output, sources, context, *program, project->foreign_link, project->foreign_runtime);
        if (!built) { diagnostics.errors.push_back(built.error()); return finish(CompilationStatus::diagnostics_error); }
        interface = std::move(*built);
        result.validated = true;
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
    }

    // Individual LLVM/LLD calls are not interruptible. The coordinator builds
    // into private storage and discards cancelled or superseded results.
    if (request.cancellation.stop_requested()) return finish(CompilationStatus::cancelled);
    if (project->target.debug) {
        program->debug = true;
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
                program->debug_sources.emplace(source->id.index(), intermediate::Program::DebugSource {source->canonical_path, raw});
        }
    }
    ++phase_timings.backend_passes;
    auto compiled = emitter(*program, output, *request.artifact, interner, phase_timings.backend, request.cancellation);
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
            result.companions.push_back(descriptor);
            if (link != output)result.companions.push_back(link);
        }
        // Runtime dependencies are deployed alongside executables and shared
        // libraries. Explicit loading is not part of this facility.
        if (kind == backend::ArtifactKind::executable || kind == backend::ArtifactKind::shared_library) {
            std::map<std::filesystem::path, std::filesystem::path> names;
            for (const auto& runtime:program->runtime_libraries) {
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
                if (destination != output)result.companions.push_back(destination);
            }
        }
    } catch (const std::exception& e) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{}, e.what());
        return finish(CompilationStatus::diagnostics_error); }
    result.artifact = output;
    return finish(CompilationStatus::success);
}
} // namespace driver
