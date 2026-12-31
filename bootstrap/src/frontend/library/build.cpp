#include "frontend/library/detail.hpp"
#include "core/intrinsic.hpp"

namespace frontend::library {

core::Result<Interface> build(std::string name, backend::ArtifactKind kind, const std::filesystem::path& output,
                              const SourceFileTable& sources, const ast::ast_context& context, intermediate::Program& program,
                              const std::filesystem::path& foreign_link, const std::filesystem::path& foreign_runtime) {
    if (!valid_library_name(name))return fail("library name must be a Cinnabar identifier");
    Interface value; value.native_packages = sources.native_binding_names(); value.name = name; value.abi = host_abi(); value.link_file = link_path(output, kind).filename().string();
    if (kind == backend::ArtifactKind::shared_library)value.runtime_file = output.filename().string();
    for (const auto& dep:sources.library_dependencies())if (dep != name && !sources.is_private_generated_library(dep))value.dependencies.push_back(dep);
    const bool contract = kind == backend::ArtifactKind::library_interface && foreign_link.empty();
    value.foreign = kind == backend::ArtifactKind::library_interface && !contract;
    if (contract)value.link_file.clear();
    if (!contract) for (const auto& dep : value.dependencies) if (sources.is_source_library(dep))
        value.source_provider_fingerprints.emplace(dep, source_provider_fingerprint(sources, dep));
    if (value.foreign) {
        if (foreign_link.empty())return fail("foreign interface requires a native link file");
        value.link_file = foreign_link.string();
        value.runtime_file = foreign_runtime.string();
    } else if (!contract) {
        program.library_name = name;
        for (const auto& [slot, id] : program.thread_local_accessors) {
            auto& accessor = program.functions.at(id.index());
            if (!accessor.external)
                accessor.native_symbol = name + "::tls::" + std::string(sources.identifier_table().find(program.named_storage.at(slot).name));
        }
    }
    // Initially publish only compiler-verified value-only leaf transitions
    // from ordinary static archives with no global initialization or external
    // native inputs. This deliberately does not bless arbitrary foreign code.
    const bool scalar_contracts=kind==backend::ArtifactKind::static_library && program.state_proofs &&
        program.globals.empty() && program.startup_functions.empty() && value.dependencies.empty() && value.native_packages.empty() &&
        program.native_objects.empty() && program.native_links.empty() && program.foreign_sources.empty();
    const auto publish_contracts=[&](const intermediate::Function& fn,const std::string& symbol,bool ordinary_record=false) {
        if (scalar_contracts)
            if (auto at=program.exported_scalar_contracts.find(fn.id.index());at!=program.exported_scalar_contracts.end())
                value.scalar_contracts.emplace(symbol,at->second);
        if (scalar_contracts && ordinary_record)
            if (auto at=program.exported_record_contracts.find(fn.id.index());at!=program.exported_record_contracts.end())
                value.record_contracts.emplace(symbol,at->second);
        if (scalar_contracts)
            if (auto at=program.exported_thread_contracts.find(fn.id.index());at!=program.exported_thread_contracts.end())
                value.thread_contracts.emplace(symbol,at->second);
        if (kind==backend::ArtifactKind::static_library && program.state_proofs)
            if (auto at=program.exported_byte_contracts.find(fn.id.index());at!=program.exported_byte_contracts.end())
                value.byte_contracts.emplace(symbol,at->second);
    };
    const auto own_source = [](const SourceFile& file) {
        return !file.imported_library_source && file.library_owner.empty();
    };
    const auto& declarations = context.declarations.pool<ast::decl::Function>();
    // Rich interface: retain declaration/layout/template syntax and resolved
    // file import edges. Concrete non-template instances use native symbols;
    // generic instances are instantiated in the consumer as usual.
    const auto deduced_mutability = [&](const ast::decl::Function& fn) {
        if (fn.receiver_deduced) return true;
        const auto& types = context.parameter_lists.at(fn.parameters.index()).types;
        return std::any_of(types.begin(), types.end(), [&](auto id) {
            return context.types.get(id).kind == ast::TypeKind::Dependent &&
                context.type_syntax.get(context.types.dependent(id).syntax).qualifier == Token::Kind::kw_auto;
        });
    };
    for (auto slot:program.omitted_source_global_slots) {
        // Unnamed TLS initialization guards are compiler-owned auxiliary
        // storage, omitted with their source accessor, never CBI declarations.
        if (slot>=program.named_storage.size()) {
            if (!program.thread_local_slots.contains(slot)) return fail("invalid source-only global declaration");
            continue;
        }
        value.source_owned_globals.insert(std::string(sources.identifier_table().find(program.named_storage[slot].name)));
    }
    if (!value.source_owned_globals.empty()) value.source_replay_requires_proofs=true;
    bool rich = contract || !value.source_owned_globals.empty() || std::any_of(program.functions.begin(),program.functions.end(),[&](const auto& fn) {
        return (fn.source_replayed_atomic_fence || fn.source_replayed_caller_requirements) && sources.contains(fn.span.file) && own_source(sources.get(fn.span.file));
    });
    for (const auto& literal : context.literal_functions)
        if (own_source(sources.get(literal.span.file))) rich = true;
    for (const auto& global : context.globals)
        if (own_source(sources.get(global.declaration.span.file)) && (global.exported || symbol_context(sources.get(global.declaration.span.file), global.declaration.span.offset))) rich = true;
    // Native implementation modules may expose only type completions or extern definitions.
    if (is_library(kind)) for (const auto& fn : declarations)
        if (fn.native_extern && own_source(sources.get(fn.span.file))) rich = true;
    // Native-only archives need no public module or exported CBI declarations.
    bool has_module = false;
    for (const auto& file:sources.all())if (own_source(*file) && !file->modules.empty())has_module = true;
    // Explicit exports also matter when a function is not part of a public
    // Cinnabar module (a plugin may only be accessed via a native loader).
    if (kind == backend::ArtifactKind::shared_library) {
        for (auto& fn : program.functions) {
            if (fn.external || fn.abstract_contract || !fn.exported || !fn.native_symbol.empty() ||
                fn.declaration.kind != context.declarations.kind<ast::decl::Function>()) continue;
            const auto& decl = declarations.at(fn.declaration.index.index());
            if (!own_source(sources.get(decl.span.file)) || decl.owner_class ||
                (sources.get(decl.span.file).private_generated_source && decl.function_abi.empty() && !decl.native_extern) ||
                deduced_mutability(decl) || !context.template_parameter_lists.at(decl.template_parameters.index()).parameters.empty()) continue;
            if (!decl.function_abi.empty() || decl.native_extern) {
                const std::string source_name{sources.identifier_table().find(decl.name)};
                const auto separator = source_name.rfind("::");
                fn.native_symbol = separator == std::string::npos ? source_name : source_name.substr(separator + 2);
            } else {
                fn.native_symbol = name + "::" + intermediate::NativeMangler(program, sources.identifier_table()).function(fn);
            }
        }
    }
    // Abstract declarations are source contracts, not serialized assertions
    // about the behavior of ordinary compiled functions. Replay their source
    // at the consumer, preserving the original native ABI and model identity.
    const bool own_abstract_model =
        std::any_of(context.abstract_spaces.begin(), context.abstract_spaces.end(), [&](const auto& model) {
            return own_source(sources.get(model.span.file));
        }) || std::any_of(context.abstract_classes.begin(), context.abstract_classes.end(), [&](const auto& model) {
            return own_source(sources.get(model.span.file));
        }) || std::any_of(declarations.begin(), declarations.end(), [&](const auto& declaration) {
            return declaration.abstract_contract && own_source(sources.get(declaration.span.file));
        });
    if (own_abstract_model && !has_module)
        return fail("abstract contracts require a source-backed module interface");
    if (own_abstract_model) rich = true;
    if (is_library(kind) && !has_module) {
        if (!program.exported_byte_contracts.empty()) return fail("inferred byte contracts require a public Cinnabar interface");
        if (!program.exported_thread_contracts.empty()) return fail("thread forwarding contracts require a public Cinnabar interface");
        return value;
    }
    // The compact interface cannot carry attributed declarations; retain the
    // producer's source-backed interface and its original import visibility.
    if (has_module && std::any_of(context.attributes.begin(), context.attributes.end(), [&](const auto& attribute) {
            return attribute.span.file && own_source(sources.get(attribute.span.file));
        })) rich = true;
    for (const auto& file:sources.all())if (own_source(*file))for (const auto& module:file->modules) {
        const auto exposed = [&](SourceSpan span, bool exported) { return module_exposes(sources, module.name, span, exported); };
        for (const auto& cls:context.declarations.pool<ast::decl::Class>())if (exposed(cls.span, cls.exported))rich = true;
        for (const auto& alias:context.type_aliases)if (exposed(alias.span, alias.exported))rich = true;
        for (const auto& entry:context.concepts)if (exposed(entry.span, entry.exported))rich = true;
        for (const auto& constant : context.qualified_constants) if (exposed(constant.span, constant.exported)) rich = true;
        for (const auto& fn:declarations)if (exposed(fn.span, fn.exported) && ((fn.meta_inline || fn.execution_phase != Token::Kind::none || fn.c_variadic || fn.function_abi == core::intrinsic_binding) || (!value.foreign && fn.external) || (!value.foreign && !fn.function_abi.empty()) || fn.owner_class || fn.explicit_constraint || !context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty() || fn.return_alternatives.size()>1 || !fn.failure_types.empty() || fn.infer_failures || fn.deleted || deduced_mutability(fn)))rich = true;
        for (const auto& fn:program.functions)if (exposed(fn.span, fn.exported)) {
            if (!native_type(program, fn.return_type))rich = true;
            for (const auto& parameter:fn.parameters)if (!native_type(program, parameter.type))rich = true;
        }
    }
    if (rich) {
        if (value.foreign) {
            for (const auto& decl : declarations)
                if (own_source(sources.get(decl.span.file)) && !decl.external && !decl.abstract_contract && (decl.exported || symbol_context(sources.get(decl.span.file), decl.span.offset))) return fail("foreign interface contains a function definition", decl.span);
        }
        // Import edges resolve against the producer's dependency scope.
        // Re-exporting whole external modules still needs explicit provenance.
        std::unordered_map<SourceFile::ID, usize, SourceFile::ID::Hash> indices;
        for (const auto& file:sources.all())if (!file->interface_only && own_source(*file) && !file->foreign_source && !file->private_generated_source) { indices.emplace(file->id, value.sources.size()); value.sources.push_back(SourceRecord{.contents = file->contents}); }
        for (const auto& file:sources.all())if (indices.contains(file->id)) {
            auto& record = value.sources[indices.at(file->id)];
            const auto append_file = [&](const SourceFile::Import& edge) {
                if (!indices.contains(edge.target)) return false;
                record.imports.push_back({indices.at(edge.target), edge.offset, edge.exported});
                return true;
            };
            const auto append_module = [&](const SourceFile::ModuleImport& edge) {
                record.module_imports.push_back({edge.name, edge.offset, edge.exported});
            };
            for (const auto& edge : file->imports)
                if (!append_file(edge)) return fail("rich interface imports an external source");
            for (const auto& edge : file->module_imports) append_module(edge);
            for (const auto& module : file->modules) {
                for (const auto& edge : module.imports)
                    if (!append_file(edge)) return fail("rich interface imports an external source");
                for (const auto& edge : module.modules)
                    if (edge.offset != module.offset && !std::any_of(file->modules.begin(), file->modules.end(), [&](const auto& nested) { return nested.offset == edge.offset; }))
                        append_module(edge);
                if (value.source_modules.contains(module.name)) return fail("ambiguous exported module: " + module.name);
                auto& list = value.source_modules[module.name];
                for (auto member : module_source_files(sources, module.name)) {
                    if (!indices.contains(member)) return fail("rich interface reexports external library");
                    list.push_back(indices.at(member));
                }
            }
        }

        std::unordered_map<SourceFile::ID, usize, SourceFile::ID::Hash> ordinals;
        std::vector<usize> ordinal; for (const auto& decl:declarations)ordinal.push_back(ordinals[decl.span.file]++);
        const auto& classes = context.declarations.pool<ast::decl::Class>();
        for (auto& fn:program.functions) {
            // The retained source is the callable interface. Publishing a
            // native symbol here would suppress consumer body verification.
            if (fn.source_replayed_caller_requirements) {
                if (sources.contains(fn.span.file) && own_source(sources.get(fn.span.file)))
                    value.source_replay_requires_proofs=true;
                continue;
            }
            if (fn.source_replayed_atomic_fence) continue;
            if ((contract && fn.native_symbol.empty()) || (fn.external && fn.native_symbol.empty()) || fn.declaration.kind != context.declarations.kind<ast::decl::Function>())continue;
            const auto idx = fn.declaration.index.index(); const auto& decl = declarations.at(idx);
            if (decl.external && !decl.function_abi.empty() && !fn.native_symbol.empty()) {
                const auto source_name = sources.identifier_table().find(decl.name);
                const auto separator = source_name.rfind("::");
                if (fn.native_symbol != (separator == std::string_view::npos ? source_name : source_name.substr(separator + 2)))
                    continue;
            }
            if (!indices.contains(decl.span.file) || deduced_mutability(decl) || !context.template_parameter_lists.at(decl.template_parameters.index()).parameters.empty())continue;
            if (decl.owner_class && !context.template_parameter_lists.at(classes.at(decl.owner_class.index()).template_parameters.index()).parameters.empty())continue;
            auto file = indices.at(decl.span.file); auto symbol = std::string(name) + "::"+intermediate::NativeMangler(program, sources.identifier_table()).function(fn);
            if (!fn.native_symbol.empty()) symbol = fn.native_symbol;
            else if (decl.native_extern || !decl.function_abi.empty()) {
                const std::string source_name{sources.identifier_table().find(decl.name)};
                const auto separator = source_name.rfind("::");
                symbol = separator == std::string::npos ? source_name : source_name.substr(separator + 2);
            }
            if (!value.sources[file].symbols.emplace(ordinal[idx], symbol).second)return fail("multiple concrete instances for one declaration", decl.span);
            publish_contracts(fn,symbol,decl.kind==ast::decl::Function::Kind::Ordinary);
            fn.native_symbol = std::move(symbol);
        }
        if (value.byte_contracts.size()!=program.exported_byte_contracts.size()) return fail("could not publish all inferred byte contracts");
        if (value.thread_contracts.size()!=program.exported_thread_contracts.size()) return fail("could not publish all verified thread forwarding contracts");
        return value;
    }

    std::map<usize, usize> function_records; std::set<std::string> symbols;
    std::set<std::string> seen_modules;
    for (const auto& file:sources.all())if (own_source(*file))for (const auto& module:file->modules) {
        if (!seen_modules.insert(module.name).second || sources.library_modules.contains(module.name))
            return fail("ambiguous exported module: "+module.name, SourceSpan{module.offset, 0, file->id});
        auto& ids = value.modules[module.name];
        const auto exposed = [&](SourceSpan span, bool exported) { return module_exposes(sources, module.name, span, exported); };
        for (const auto& type:context.declarations.pool<ast::decl::Class>())
            if (exposed(type.span, type.exported))return fail("CBI v1 does not yet support exported classes", type.span);
        for (const auto& alias:context.type_aliases)
            if (exposed(alias.span, alias.exported))return fail("CBI v1 does not yet support exported aliases", alias.span);
        for (usize i = 0; i<declarations.size(); ++i) {
            const auto& declaration = declarations[i];
            if (!exposed(declaration.span, declaration.exported))continue;
            if (declaration.external != value.foreign || !declaration.native_symbol.empty() || declaration.owner_class || declaration.explicit_constraint ||
               !context.template_parameter_lists.at(declaration.template_parameters.index()).parameters.empty() ||
               declaration.return_alternatives.size()>1 || !declaration.failure_types.empty())
                return fail("CBI v1 supports only defined, non-template free functions with builtin signatures", declaration.span);
            if (auto existing = function_records.find(i); existing != function_records.end()) {
                if (std::find(ids.begin(), ids.end(), existing->second) == ids.end()) ids.push_back(existing->second);
                continue;
            }
            auto fn = std::find_if(program.functions.begin(), program.functions.end(), [&](const intermediate::Function& fn) {
                return fn.declaration.kind == context.declarations.kind<ast::decl::Function>() && fn.declaration.index.index() == i;
            });
            if (fn == program.functions.end())return fail("exported function not lowered", declaration.span);
            Function record; record.name = std::string(sources.identifier_table().find(declaration.name));
            auto result = native_type(program, fn->return_type); if (!result)return fail("unsupported exported return type", declaration.span);
            record.result = *result;
            record.discardable = declaration.discardable; record.function_abi = declaration.function_abi;
            for (const auto& param:fn->parameters) { auto type = native_type(program, param.type); if (!type)return fail("unsupported exported parameter type", declaration.span); record.parameters.push_back(*type); }
            auto separator = record.name.rfind("::");
            record.symbol = value.foreign ? (separator == std::string::npos ? record.name:record.name.substr(separator + 2)):mangle(name, record);
            if (!symbols.insert(record.symbol).second) {
                auto existing = std::find_if(value.functions.begin(), value.functions.end(),
                    [&](const Function& prior) { return prior.symbol == record.symbol; });
                const auto same_type = [](const Type& a, const Type& b) {
                    return a.builtin == b.builtin && a.pointers == b.pointers;
                };
                if (!declaration.external || existing == value.functions.end() || existing->name != record.name ||
                    existing->function_abi != record.function_abi || existing->discardable != record.discardable ||
                    !same_type(existing->result, record.result) || existing->parameters.size() != record.parameters.size() ||
                    !std::equal(existing->parameters.begin(), existing->parameters.end(), record.parameters.begin(), same_type))
                    return fail("duplicate exported native symbol", declaration.span);
                auto index = static_cast<usize>(existing - value.functions.begin());
                function_records.emplace(i, index);
                if (std::find(ids.begin(), ids.end(), index) == ids.end()) ids.push_back(index);
                fn->native_symbol = record.symbol;
                continue;
            }
            fn->native_symbol = record.symbol;
            publish_contracts(*fn,record.symbol);
            auto index = value.functions.size(); function_records.emplace(i, index); ids.push_back(index); value.functions.push_back(std::move(record));
        }
    }
    if (value.modules.empty())return fail("library must declare at least one module");
    if (value.byte_contracts.size()!=program.exported_byte_contracts.size()) return fail("could not publish all inferred byte contracts");
    if (!program.exported_thread_contracts.empty()) return fail("thread forwarding contracts require a source-backed interface");
    return value;
}
void write_interface(const std::filesystem::path& file, const Interface& value) {
    auto bytes = encode(value);
    // Write via a sibling temporary file and publish only a complete descriptor.
    auto temp = file; temp += ".tmp";
    try {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc); out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); out.close();
        require(static_cast<bool>(out), "could not write Cinnabar interface");
#ifdef _WIN32
        if (!MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("could not publish Cinnabar interface");
#else
        std::filesystem::rename(temp, file);
#endif
    } catch (...) { std::error_code ec; std::filesystem::remove(temp, ec); throw; }
}
} // namespace frontend::library
