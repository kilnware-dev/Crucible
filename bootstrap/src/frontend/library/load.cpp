#include "frontend/library/detail.hpp"
#include "core/native_target.hpp"

namespace frontend::library {
namespace {
// A directory provider participates in code generation in this target, but
// its declarations retain the provider's library identity. It is not part
// of the target's published source interface.
void register_provider(const LocatedLibrary& candidate, const std::string& name,
                       SourceFileTable& sources, SourceFile::ID entry,
                       std::span<const std::filesystem::path> paths,
                       core::Diagnostics& diagnostics) {
    const auto first = sources.size();
    auto root = sources.add(candidate.path, *candidate.data);
    auto& owner = sources.get(root).library_owner;
    require(root.index() >= first || owner == name, "source provider overlaps another library or target");
    register_source_closure(sources, entry, paths, diagnostics);
    for (usize index = first; index < sources.size(); ++index)
        sources.get(SourceFile::ID{static_cast<u32>(index + 1)}).library_owner = name;
    sources.add_source_library(name);
    if (sources.collect_semantic) sources.library_navigation_paths[name] = candidate.path;
    if (candidate.native_binding) {
        require(valid_native_package_name(name), "invalid native package name");
        sources.add_native_binding(name);
    }
}
std::vector<std::string> provider_dependencies(const SourceFileTable& sources, const std::string& owner) {
    std::set<std::string> names;
    using K = Token::Kind;
    for (const auto& file : sources.all()) if (file->library_owner == owner && !file->imported_library_source) {
        const auto& tokens = file->tokens;
        for (usize i = 0; i + 4 < tokens.size(); ++i)
            if (tokens[i].kind == K::kw_include && tokens[i+1].kind == K::punc_lchevron &&
                tokens[i+2].kind == K::identifier && tokens[i+3].kind == K::punc_rchevron &&
                tokens[i+4].kind == K::punc_semicolon)
                names.emplace(sources.identifier_table().find(tokens[i+2].text));
    }
    names.erase(owner);
    return {names.begin(), names.end()};
}
}

core::Result<void> discover_sources(const Search& search, const Read& read, SourceFileTable& sources,
                                    SourceFile::ID entry, std::span<const std::filesystem::path> source_paths,
                                    core::Diagnostics& diagnostics) {
    try {
        std::set<std::string> checked;
        // Each newly registered source library can itself register other libraries.
        for (usize i = 0; i<sources.library_dependencies().size(); ++i) {
            auto name = sources.library_dependencies()[i];
            if (!checked.insert(name).second)continue;
            if (checked.size()>256)throw std::runtime_error("library dependency limit exceeded");
            if (name == search.current_library || search.project_contracts.contains(name) ||
                search.editor_projects.contains(name) || search.project_libraries.contains(name)) continue;
            auto candidate = locate(search, read, name);
            if (!candidate || !candidate->source)continue;
            register_provider(*candidate, name, sources, entry, source_paths, diagnostics);
            if (diagnostics.has_errors())return {};
        }
        return {};
    } catch (const std::exception& e) { return fail(e.what()); }
}
core::Result<std::vector<std::string>> discover_project_dependencies(
    const Search& search, const Read& read, std::span<const std::string> roots) {
    try {
        std::set<std::string> visited, local;
        auto visit = [&](auto&& recurse, const std::string& name) -> void {
            if (!visited.insert(name).second) return;
            require(visited.size() <= 256, "library dependency limit exceeded");
            if (search.project_libraries.contains(name)) {
                local.insert(name);
                return;
            }
            auto candidate = locate(search, read, name);
            if (!candidate || candidate->source) return;
            auto value = decode(*candidate->data);
            require(value.name == name, "library interface identifier mismatch");
            for (const auto& dependency : value.dependencies) recurse(recurse, dependency);
        };
        for (const auto& name : roots) visit(visit, name);
        return std::vector<std::string>(local.begin(), local.end());
    } catch (const std::exception& e) { return fail(e.what()); }
}
core::Result<void> load(const Search& search, const Read& read, SourceFileTable& sources,
                        ast::ast_context& context, intermediate::Program& program) {
    try {
        struct Resolved{Interface value; std::filesystem::path descriptor, link, runtime; std::shared_ptr<const std::string> verified_thread_archive;};
        std::map<std::string, Resolved> resolved;
        std::vector<std::string> order;
        // A source-only contract has no native artifact to wait for. Snapshot its
        // registered sources in memory; the normal parser and lowerer still validate them.
        std::map<std::string, std::vector<std::filesystem::path>> contract_paths;
        std::map<std::string, std::vector<std::vector<SourceFile::Directive>>> contract_directives;
        std::map<std::string, std::map<std::string, SourceFile::EditorLocation>> contract_modules;
        auto contract_interface = [&](const std::string& name, const std::filesystem::path& entry,
                                    const ProjectSource* project, const Search& scope) {
            auto defines = project ? project->defines : scope.defines;
            // Source-only contracts/providers have no test-enabled artifact of
            // their own. Never inherit a consumer's private test sources.
            if (!project) select_test_build(defines, false);
            SourceFileTable files{sources.identifier_table(), read,
                project ? project->frontends : std::map<std::string, std::string>{},
                std::move(defines),
                project ? project->interface_generators : std::map<std::string, std::string>{}};
            core::Diagnostics diagnostics;
            files.collect_semantic = sources.collect_semantic;
            files.lexical_caches = sources.lexical_caches;
            files.cancellation = sources.cancellation;
            auto root = files.load(entry);
            if (project) {
                require(static_cast<bool>(search.read_directory), "missing editor directory snapshot reader");
                const auto header = [](const auto& path) {
                    const auto ext = path.extension();
                    return ext == ".h" || ext == ".hh" || ext == ".hpp" ||
                           ext == ".hxx" || ext == ".inc" || ext == ".inl";
                };
                std::set<std::filesystem::path> scanned;
                auto collect = [&](auto && self, const std::filesystem::path& path) -> void {
                    if (!scanned.insert(path).second) return;
                    require(scanned.size() <= 16384, "too many editor project source inputs");
                    if (std::filesystem::is_directory(path)) {
                        const auto listing = search.read_directory(path);
                        for (usize offset = 0; offset < listing.size();) {
                            const auto end = listing.find('\0', offset);
                            require(end != std::string::npos, "invalid source directory snapshot");
                            const auto child = path / listing.substr(offset + 1, end - offset - 1);
                            if (listing[offset] == 'd' || child.extension() == ".cb" ||
                                header(child) || files.has_foreign_frontend(child)) self(self, child);
                            offset = end + 1;
                        }
                    } else if (path.extension() == ".cb" || files.has_foreign_frontend(path)) {
                        files.load(path);
                    } else if (header(path)) {
                        if (!read(path)) throw std::runtime_error("missing native header: " + path.string());
                    } else if (!std::filesystem::exists(path) && path.extension().empty()) {
                        search.read_directory(path);
                        throw std::runtime_error("missing source directory: " + path.string());
                    } else {
                        throw std::runtime_error("no frontend configured for " + path.string());
                    }
                };
                for (const auto& path : project->sources) collect(collect, path);
            }
            const auto paths = project ? std::span<const std::filesystem::path>{project->source_paths} :
                                         std::span<const std::filesystem::path>{};
            register_source_closure(files, root, paths, diagnostics);
            if (project && !diagnostics.has_errors()) {
                auto discovered = discover_sources(scope, read, files, root, paths, diagnostics);
                if (!discovered) throw std::runtime_error("could not discover editor project dependencies: " + name);
            }
            if (diagnostics.has_errors()) throw std::runtime_error("could not register project sources: " + name);
            for (const auto& file : files.all())
                require(!files.has_interface_generator(file->canonical_path),
                    "generated interfaces in source-only editor library contracts are not yet supported");
            Interface value; value.name = name; value.abi = host_abi();
            for (const auto& dependency : files.library_dependencies())
                value.dependencies.push_back(dependency);
            value.native_packages = files.native_binding_names();
            std::map<usize, usize> indices;
            for (const auto& file:files.all()) {
                if (file->foreign_source || !file->library_owner.empty()) continue;
                indices.emplace(file->id.index(), value.sources.size());
                contract_paths[name].push_back(file->canonical_path);
                contract_directives[name].push_back(file->directives);
                value.sources.push_back(SourceRecord{.contents = file->contents});
            }
            for (const auto& file:files.all()) {
                if (file->foreign_source || !file->library_owner.empty()) continue;
                auto& record = value.sources.at(indices.at(file->id.index()));
                const auto append_file = [&](const SourceFile::Import& edge) {
                    record.imports.push_back({indices.at(edge.target.index()), edge.offset, edge.exported});
                };
                const auto append_module = [&](const SourceFile::ModuleImport& edge) {
                    record.module_imports.push_back({edge.name, edge.offset, edge.exported});
                };
                for (const auto& edge : file->imports) append_file(edge);
                for (const auto& edge : file->module_imports) append_module(edge);
                for (const auto& module : file->modules) {
                    for (const auto& edge : module.imports) append_file(edge);
                    for (const auto& edge : module.modules)
                        if (!std::any_of(file->modules.begin(), file->modules.end(), [&](const auto& nested) { return nested.offset == edge.offset; }))
                            append_module(edge);
                    require(!value.source_modules.contains(module.name), "ambiguous project contract module");
                    if (sources.collect_semantic)
                        contract_modules[name][module.name] = module_declaration_location(*file, module);
                    auto& members = value.source_modules[module.name];
                    for (auto id:module_source_files(files, module.name))members.push_back(indices.at(id.index()));
                }
            }
            if (!project) require(!value.source_modules.empty(), "project contract has no modules");
            return value;
        };
        std::set<std::string> native_only;
        std::map<std::string, std::vector<std::string>> source_dependencies;
        const auto direct_dependencies = sources.library_dependencies();
        auto resolve = [&](auto && self, const std::string& name, const Search& scope)->void {
            if (name == search.current_library || resolved.contains(name) || native_only.contains(name) || source_dependencies.contains(name))return;
            require(valid_library_name(name), "invalid library identifier");
            require(resolved.size()<256, "library dependency limit exceeded");
            // Project contracts are source interfaces, not artifact prerequisites.
            // Do not observe their published CBI: publication must not invalidate
            // a consumer that participates in the same semantic dependency cycle.
            if (auto source = search.editor_projects.find(name); source != search.editor_projects.end()) {
                const auto& input = source->second;
                auto own_scope = search;
                own_scope.current_library = name;
                own_scope.library_paths = input.library_paths;
                own_scope.providers = input.providers;
                own_scope.configured_providers = input.configured_providers;
                own_scope.defines = input.defines;
                auto value = contract_interface(name, input.entry, &input, own_scope);
                resolved.emplace(name, Resolved{value, input.entry, {}, {}});
                sources.library_navigation_paths[name] = input.entry;
                for (const auto& dep : value.dependencies) self(self, dep, own_scope);
                order.push_back(name);
                return;
            }
            if (auto contract = scope.project_contracts.find(name); contract != scope.project_contracts.end()) {
                auto value = contract_interface(name, contract->second, nullptr, scope);
                resolved.emplace(name, Resolved{value, contract->second, {}, {}});
                if (sources.collect_semantic) sources.library_navigation_paths[name] = contract->second;
                for (const auto& dep:value.dependencies)self(self, dep, scope);
                order.push_back(name); return;
            }
            auto candidate = locate(scope, read, name);
            if (!candidate) {
                if (search.project_libraries.contains(name))throw std::runtime_error("project library has no built interface: "+name);
                native_only.insert(name);
                return;
            }
            if (candidate->source) {
                if (!sources.is_source_library(name)) {
                    core::Diagnostics diagnostics;
                    register_provider(*candidate, name, sources, SourceFile::ID{1}, {}, diagnostics);
                    if (diagnostics.has_errors()) throw std::runtime_error("could not register source provider: " + name);
                }
                auto dependencies = provider_dependencies(sources, name);
                source_dependencies.emplace(name, dependencies);
                for (const auto& dep : dependencies) self(self, dep, scope);
                return;
            }
            auto descriptor = candidate->path; auto data = candidate->data;
            Interface value;
            try {
                value = decode(*data);
                require(!value.source_replay_requires_proofs || program.state_proofs,
                    "caller-bound Cinnabar source replay requires enabled state verification");
            }
            catch (const std::exception& error) {
                throw std::runtime_error("invalid library interface " + descriptor.string() + ": " + error.what());
            }
            require(value.name == name, "library interface identifier mismatch");
            std::filesystem::path link;
            std::shared_ptr<const std::string> verified_thread_archive;
            if (!search.editor_only && !value.link_file.empty()) {
            link = SourceFileTable::canonicalize(descriptor.parent_path() / value.link_file);
            auto native = read(link);
            if (!native)throw std::runtime_error("missing native library: "+link.string());
            require(artifact_fingerprint(*native) == value.link_fingerprint, "native library does not match its Cinnabar interface");
            if (program.state_proofs && !value.foreign && value.runtime_file.empty()) {
                value.thread_contracts=checked_thread_evidence(descriptor,*data,*native);
                if (!value.thread_contracts.empty()) verified_thread_archive=std::move(native);
            }
            }
            std::filesystem::path runtime;
            if (!search.editor_only && !value.runtime_file.empty()) {
                runtime = SourceFileTable::canonicalize(descriptor.parent_path() / value.runtime_file);
                auto native_runtime = read(runtime);
                if (!native_runtime)throw std::runtime_error("missing runtime library: "+runtime.string());
                require(artifact_fingerprint(*native_runtime) == value.runtime_fingerprint, "runtime library does not match its Cinnabar interface");
            }
            resolved.emplace(name, Resolved{value, descriptor, link, runtime, std::move(verified_thread_archive)});
            if (sources.collect_semantic) sources.library_navigation_paths[name] = descriptor;
            for (const auto& dep:value.dependencies)self(self, dep, scope);
            order.push_back(name);
        };
        for (const auto& name:direct_dependencies)resolve(resolve, name, search);
        // Global projection is a source/code ownership choice, not a
        // trusted serialized state invariant. Verify absence of the old
        // external storage symbol in the exact native archive bytes of the
        // source-backed static dependency closure, then pin those bytes.
        if (program.state_proofs && !search.editor_only) {
            std::set<std::string> forbidden;
            for (const auto& [owner,dep]:resolved) for (const auto& global:dep.value.source_owned_globals) {
                require(!dep.link.empty() && dep.runtime.empty() && !dep.value.foreign,
                    "source-owned global lacks its producer static archive");
                require(program.source_global_declarations.emplace(owner,global).second,"duplicate source-owned global identity");
                forbidden.insert(owner+"::storage::"+global);
                forbidden.insert(owner+"::tls::"+global);
            }
            if (!forbidden.empty()) for (const auto& [owner,dep]:resolved) {
                if (dep.link.empty() || !dep.runtime.empty()) continue;
                auto bytes=read(dep.link);
                require(bytes && artifact_fingerprint(*bytes)==dep.value.link_fingerprint &&
                    archive_excludes_source_globals(*bytes,forbidden),
                    ("native archive contains a source-owned global storage symbol/reference or cannot prove its absence: "+owner).c_str());
                require(program.verified_source_global_archives.emplace(dep.link,std::move(bytes)).second,
                    "duplicate source-owned global archive binding");
            }
        }
        // Reusing a different source provider would let native signatures
        // refer to class layouts or contracts from a different compilation.
        // Match the exact registered semantic graph before loading symbols.
        std::map<std::string, std::string> provider_snapshots;
        for (const auto& [name, dependencies] : source_dependencies) {
            (void)dependencies;
            provider_snapshots.emplace(name, source_provider_fingerprint(sources, name));
        }
        for (const auto& [name, dep] : resolved) {
            if (dep.value.link_file.empty()) continue; // source-only contract has no native ABI to pair
            for (const auto& dependency : dep.value.dependencies) {
                const auto snapshot = provider_snapshots.find(dependency);
                const auto binding = dep.value.source_provider_fingerprints.find(dependency);
                if (snapshot == provider_snapshots.end() && binding == dep.value.source_provider_fingerprints.end()) continue;
                if (snapshot == provider_snapshots.end() || binding == dep.value.source_provider_fingerprints.end() ||
                    snapshot->second != binding->second)
                    throw std::runtime_error("source provider snapshot does not match native library: " + name +
                        " requires " + dependency + "; rebuild the library with the resolved provider");
            }
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const auto& dep = resolved.at(*it);
            if (!dep.link.empty())program.native_links.push_back(dep.link);
            if (!dep.runtime.empty() && std::find(program.runtime_libraries.begin(), program.runtime_libraries.end(), dep.runtime) == program.runtime_libraries.end())
                program.runtime_libraries.push_back(dep.runtime);
        }
        // Source bindings and recorded CBI requirements may name toolchain-native libraries.
        // Never link a same-named native package for an ordinary source-only library.
        std::set<std::string> bound;
        auto bind = [&](const std::string& name) {
            if (!bound.insert(name).second)return;
            auto native = core::native_target_matches(core::resolve_target_triple(program.target_triple))
                ? find_native_package(name) : std::nullopt;
            if (!native)throw std::runtime_error("native library not found in the target toolchain: " + name + "; configure an interface target with an explicit native-library path");
            for (const auto& link:native->links) { if (!read(link))throw std::runtime_error("missing native artifact: "+link.string()); if (std::find(program.native_links.begin(), program.native_links.end(), link) == program.native_links.end())program.native_links.push_back(link); }
            for (const auto& runtime:native->runtimes) { if (!read(runtime))throw std::runtime_error("missing native runtime: "+runtime.string()); if (std::find(program.runtime_libraries.begin(), program.runtime_libraries.end(), runtime) == program.runtime_libraries.end())program.runtime_libraries.push_back(runtime); }
            for (const auto& path:native->include_paths)if (std::find(program.native_include_paths.begin(), program.native_include_paths.end(), path) == program.native_include_paths.end())program.native_include_paths.push_back(path);
        };
        // Native artifacts are a build concern. Their absence cannot hide
        // source declarations in an unbuilt editor workspace.
        if (!search.editor_only) {
            for (auto it = order.rbegin(); it != order.rend(); ++it)for (const auto& package:resolved.at(*it).value.native_packages)bind(package);
            for (const auto& package:sources.native_binding_names())bind(package);
            for (const auto& name:native_only)bind(name);
        }
        // Materialize the entire interface graph, but keep transitive modules
        // in each imported library's own scope. Only direct modules are public.
        std::map<std::string, SourceFileTable::ModuleMap> exports;
        std::map<std::string, SourceFileTable::ModuleLocations> editor_exports;
        const auto module_location = [&](const std::string& library, const std::string& module,
                                         const std::filesystem::path& descriptor) {
            if (!sources.collect_semantic) return;
            SourceFile::EditorLocation location {descriptor};
            if (auto provider = contract_modules.find(library); provider != contract_modules.end()) {
                if (auto found = provider->second.find(module); found != provider->second.end()) location = found->second;
            }
            editor_exports[library][module].push_back(std::move(location));
        };
        for (const auto& name:order) {
            const auto& dep = resolved.at(name);
            if (program.state_proofs && !search.editor_only && !dep.link.empty() && !dep.value.foreign && dep.runtime.empty()) {
                if (dep.verified_thread_archive) {
                    require(program.verified_thread_archives.emplace(dep.link,dep.verified_thread_archive).second,"duplicate verified thread archive");
                    for (const auto& [symbol,contract]:dep.value.thread_contracts)
                        require(!dep.value.scalar_contracts.contains(symbol) && !dep.value.byte_contracts.contains(symbol) &&
                            !dep.value.record_contracts.contains(symbol) && program.imported_thread_contracts.emplace(symbol,contract).second,
                            "duplicate producer-verified thread contract symbol");
                }
                for (const auto& [symbol,contract]:dep.value.record_contracts)
                    require(!program.imported_scalar_contracts.contains(symbol) && !program.imported_byte_contracts.contains(symbol) && program.imported_record_contracts.emplace(symbol,contract).second,"duplicate imported state contract symbol");
                for (const auto& [symbol,contract]:dep.value.scalar_contracts)
                    require(!program.imported_record_contracts.contains(symbol) && !program.imported_byte_contracts.contains(symbol) && program.imported_scalar_contracts.emplace(symbol,contract).second,"duplicate imported state contract symbol");
                for (const auto& [symbol,contract]:dep.value.byte_contracts)
                    require(!program.imported_record_contracts.contains(symbol) && !program.imported_scalar_contracts.contains(symbol) && program.imported_byte_contracts.emplace(symbol,contract).second,"duplicate imported state contract symbol");
            }
            std::vector<SourceFile::ID> ids;
            if (!dep.value.sources.empty()) {
                for (usize i = 0; i<dep.value.sources.size(); ++i) { auto path = dep.descriptor; path += ".source-"+std::to_string(i) + ".cb";
                    auto id = sources.add(path, dep.value.sources[i].contents, true); auto& file = sources.get(id); file.imported_library_source = true; file.library_owner = name; file.library_dynamic = !dep.runtime.empty(); file.library_symbols = dep.value.sources[i].symbols; ids.push_back(id);
                    if (auto paths = contract_paths.find(name); paths != contract_paths.end()) {
                        file.editor_source_path = paths->second.at(i);
                        file.directives = contract_directives.at(name).at(i);
                    }
                }
                for (usize i = 0; i<ids.size(); ++i) { auto& file = sources.get(ids[i]); for (const auto& edge:dep.value.sources[i].imports)file.imports.push_back({ids.at(edge.file), edge.offset, edge.exported}); for (const auto& edge:dep.value.sources[i].module_imports)file.module_imports.push_back({edge.name, edge.offset, edge.exported}); restore_module_contexts(file,&sources); }
                for (const auto& [module, indices]:dep.value.source_modules) { SourceFileTable::ModuleMembers members; for (auto id:indices)members.push_back(ids.at(id)); exports[name][module].push_back(std::move(members));
                    module_location(name, module, dep.descriptor);
                }
                continue;
            }
            for (usize i = 0; i<dep.value.functions.size(); ++i) {
                const auto& fn = dep.value.functions[i];
                auto virtual_path = dep.descriptor;
                virtual_path += ".declaration-"+std::to_string(i);
                auto id = sources.add(virtual_path, ""); sources.get(id).interface_only = true; ids.push_back(id);
                const SourceSpan span{0, 0, id};
                ast::ParameterList params;
                for (usize j = 0; j<fn.parameters.size(); ++j) {
                    params.types.push_back(materialize(context, fn.parameters[j], span));
                    params.names.push_back(sources.identifier_table().intern("arg"+std::to_string(j)));
                }
                context.parameter_lists.push_back(std::move(params));
                context.template_parameter_lists.emplace_back();
                ast::decl::Function payload;
                payload.name = sources.identifier_table().intern(fn.name);
                payload.return_type = materialize(context, fn.result, span);
                payload.return_alternatives.push_back(payload.return_type);
                payload.parameters = ast::ParameterList::ID{static_cast<u32>(context.parameter_lists.size())};
                payload.template_parameters = ast::TemplateParameterList::ID{static_cast<u32>(context.template_parameter_lists.size())};
                payload.exported = true; payload.external = true; payload.function_abi = fn.function_abi; payload.discardable = fn.discardable; payload.native_symbol = fn.symbol; payload.dynamic_import = !dep.runtime.empty(); payload.span = span;
                auto declaration = context.declarations.emplace<ast::decl::Function>(span, std::move(payload));
                context.declarations.get<ast::decl::Function>(declaration).id = ast::decl::Function::ID{static_cast<u32>(declaration.index.index() + 1)};
            }
            for (const auto& [module, indices]:dep.value.modules) {
                SourceFileTable::ModuleMembers members;
                for (auto index:indices)members.push_back(ids.at(index));
                exports[name][module].push_back(std::move(members));
                module_location(name, module, dep.descriptor);
            }
        }
        auto merge = [](auto& into, const auto& from) { for (const auto& [module, groups]:from)for (const auto& group:groups)into[module].push_back(group); };
        for (const auto& file:sources.all()) if (!file->imported_library_source && !file->library_owner.empty())
            for (const auto& module:file->modules) {
                exports[file->library_owner][module.name].push_back({file->id});
                if (sources.collect_semantic)
                    editor_exports[file->library_owner][module.name].push_back(module_declaration_location(*file, module));
            }
        if (!search.current_library.empty())for (const auto& file:sources.all())if (!file->imported_library_source && file->library_owner.empty())for (const auto& module:file->modules) {
            exports[search.current_library][module.name].push_back(module_source_files(sources, module.name));
            if (sources.collect_semantic)
                editor_exports[search.current_library][module.name].push_back(module_declaration_location(*file, module));
        }
        for (const auto& name:order) {
            auto& scope = sources.library_scopes[name];
            merge(scope, exports[name]);
            if (sources.collect_semantic) merge(sources.library_scope_locations[name], editor_exports[name]);
            for (const auto& dependency:resolved.at(name).value.dependencies) {
                merge(scope, exports[dependency]);
                if (sources.collect_semantic) merge(sources.library_scope_locations[name], editor_exports[dependency]);
            }
        }
        for (const auto& [name, dependencies] : source_dependencies) {
            auto& scope = sources.library_scopes[name];
            merge(scope, exports[name]);
            if (sources.collect_semantic) merge(sources.library_scope_locations[name], editor_exports[name]);
            for (const auto& dependency : dependencies) {
                merge(scope, exports[dependency]);
                if (sources.collect_semantic) merge(sources.library_scope_locations[name], editor_exports[dependency]);
            }
        }
        for (const auto& name:direct_dependencies)if (!sources.is_private_generated_library(name) && name != search.current_library) {
            merge(sources.library_modules, exports[name]);
            if (sources.collect_semantic) merge(sources.library_module_locations, editor_exports[name]);
        }
        return {};
    } catch (const std::exception& e) { return fail(e.what()); }
}
} // namespace frontend::library
