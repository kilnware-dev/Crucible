#include "driver/generated_materialization.hpp"
#include "core/native_target.hpp"
#include "frontend/token.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/source_registration.hpp"
#include <llvm/Object/Archive.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/ELF.h>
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
        program.private_native_links.push_back(entry.archive_path);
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


namespace {
struct VerifiedPayload {
    std::string symbol;
    std::shared_ptr<const std::string> bytes;
};

// The currently supported generator payload object is data only: one
// nonempty allocated, initialized, immutable section and one strong symbol
// covering it exactly, no native code, link directives, weak selection,
// writable storage, BSS or relocations. Section spelling alone is not trust.
std::optional<VerifiedPayload> readonly_payload(llvm::MemoryBufferRef buffer,
    const llvm::Triple& target) {
    using namespace llvm;
    using namespace llvm::object;
    auto parsed=ObjectFile::createObjectFile(buffer);
    if (!parsed) { consumeError(parsed.takeError()); return {}; }
    const auto& object=**parsed;
    if (!object.isRelocatableObject() || object.getArch()!=target.getArch()) return {};
    const auto* coff=dyn_cast<COFFObjectFile>(&object);
    const auto* elf=dyn_cast<ELFObjectFileBase>(&object);
    if ((!coff && !elf) || (coff && target.getObjectFormat()!=Triple::COFF) ||
        (elf && target.getObjectFormat()!=Triple::ELF)) return {};
    std::optional<SectionRef> payload;
    for (const auto& section:object.sections()) {
        if (section.relocation_begin()!=section.relocation_end()) return {};
        auto section_name=section.getName();
        if (!section_name) {consumeError(section_name.takeError());return {};}
        bool candidate=false;
        if (coff) {
            const auto* info=coff->getCOFFSection(section);
            constexpr auto access=COFF::IMAGE_SCN_CNT_INITIALIZED_DATA | COFF::IMAGE_SCN_MEM_READ;
            constexpr auto allowed=access | COFF::IMAGE_SCN_ALIGN_MASK;
            const auto flags=static_cast<uint32_t>(info->Characteristics);
            // Reject other COFF sections outright, including linker
            // directives, even if an attacker supplied benign flags.
            if (*section_name!=".rdata" || (flags & access)!=access || (flags & ~allowed) || !section.getSize() ||
                info->VirtualAddress || info->VirtualSize || info->NumberOfRelocations) return {};
            candidate=true;
        } else {
            const ELFSectionRef info(section);
            const auto flags=info.getFlags();
            const auto kind=info.getType();
            if (flags & ELF::SHF_ALLOC) {
                if (*section_name!=".rodata" || kind!=ELF::SHT_PROGBITS || flags!=ELF::SHF_ALLOC || !section.getSize()) return {};
                candidate=true;
            } else if (kind!=ELF::SHT_NULL && kind!=ELF::SHT_SYMTAB && kind!=ELF::SHT_STRTAB &&
                !(kind==ELF::SHT_PROGBITS && section.getSize()==0 && flags==0))
                return {};
        }
        if (candidate) {
            if (payload || section.getAddress()!=0) return {};
            payload=section;
        }
    }
    if (!payload || payload->getSize()>static_cast<uint64_t>(INT64_MAX)) return {};
    std::optional<std::string> name;
    for (const auto& symbol:object.symbols()) {
        auto spelling=symbol.getName();
        if (!spelling) {consumeError(spelling.takeError());return {};}
        if (spelling->empty()) continue;
        if (name) return {};
        auto section=symbol.getSection();
        if (!section) {consumeError(section.takeError());return {};}
        auto address=symbol.getAddress();
        if (!address) {consumeError(address.takeError());return {};}
        if (*section==object.section_end() || **section!=*payload || *address!=0) return {};
        if (coff) {
            auto info=coff->getCOFFSymbol(symbol);
            if (info.getStorageClass()!=COFF::IMAGE_SYM_CLASS_EXTERNAL || info.getNumberOfAuxSymbols()!=0 ||
                info.getValue()!=0 || info.getSectionNumber()<=0) return {};
        } else {
            ELFSymbolRef info(symbol);
            if (info.getBinding()!=ELF::STB_GLOBAL || info.getELFType()!=ELF::STT_OBJECT ||
                info.getSize()!=payload->getSize()) return {};
        }
        name=spelling->str();
    }
    if (!name) return {};
    auto contents=payload->getContents();
    if (!contents) {consumeError(contents.takeError());return {};}
    if (contents->size()!=payload->getSize()) return {};
    return VerifiedPayload{std::move(*name),std::make_shared<const std::string>(contents->str())};
}

// Revalidate the actual captured archive on a fresh or cached materialization,
// not a digest or a claimed source declaration alone. A compiler-generated
// wrapper may reference the payload but cannot supply a competing definition.
std::optional<VerifiedPayload> archived_payload(std::string_view archive_bytes,
    std::string_view symbol, const llvm::Triple& target) {
    using namespace llvm;
    using namespace llvm::object;
    auto archive=Archive::create(MemoryBufferRef(StringRef(archive_bytes.data(),archive_bytes.size()),"generated archive"));
    if (!archive) {consumeError(archive.takeError());return {};}
    if ((*archive)->isThin()) return {};
    std::optional<VerifiedPayload> payload;
    usize definitions=0;
    Error error=Error::success();
    for (const auto& child:(*archive)->children(error)) {
        auto bytes=child.getMemoryBufferRef();
        if (!bytes) {consumeError(bytes.takeError());consumeError(std::move(error));return {};}
        auto object=ObjectFile::createObjectFile(*bytes);
        if (!object) {consumeError(object.takeError());consumeError(std::move(error));return {};}
        for (const auto& entry:(*object)->symbols()) {
            auto name=entry.getName();
            if (!name) {consumeError(name.takeError());consumeError(std::move(error));return {};}
            if (*name!=llvm::StringRef(symbol.data(),symbol.size())) continue;
            auto flags=entry.getFlags();
            if (!flags) {consumeError(flags.takeError());consumeError(std::move(error));return {};}
            if (!(*flags & BasicSymbolRef::SF_Undefined)) ++definitions;
        }
        if (auto actual=readonly_payload(*bytes,target); actual && actual->symbol==symbol) {
            if (payload) {consumeError(std::move(error));return {};}
            payload=std::move(actual);
        }
    }
    if (error) {consumeError(std::move(error));return {};}
    if (definitions!=1) return {};
    return payload;
}
}

core::Result<intermediate::proof::ImmutableNativeStorage> GeneratedInterfaces::bind_verified_storage(
    frontend::SourceFileTable& sources, const frontend::ast::ast_context& context,
    intermediate::Program& program,
    const std::vector<std::shared_ptr<const std::string>>& producer_objects) {
    using namespace frontend;
    using namespace frontend::ast;
    using intermediate::Function;
    using I=Function::Instruction;
    using K=Token::Kind;
    intermediate::proof::ImmutableNativeStorage result;
    if (producer_objects.empty() && entries.empty()) return result;
    const auto fail=[](SourceSpan span,std::string message) -> core::Result<intermediate::proof::ImmutableNativeStorage> {
        return std::unexpected(core::Error{core::ErrorCode::StateProofFailed,span,std::move(message)});
    };
    const auto target=core::resolve_target_triple(program.target_triple);
    std::map<std::string,std::shared_ptr<const std::string>> archives;
    std::map<std::string,std::filesystem::path> archive_paths;
    for (const auto& entry:entries)
        for (const auto& [path,bytes]:outputs)
            if (path==entry.archive_path) {
                archives.emplace(entry.files->identity,bytes);
                archive_paths.emplace(entry.files->identity,entry.archive_path);
            }
    std::set<std::string> verified_owners;
    const auto& names=sources.identifier_table();
    const auto variable_at=[&](usize slot)->const decl::Variable& {
        return context.declarations.get<decl::Variable>(context.globals.at(slot).declaration);
    };
    // Only the generator materialization bridge provides native_objects.
    // On the consumer side the exact synthetic library owner must resolve to
    // an archive captured by this same generated-interface operation.
    for (usize slot=0;slot<context.globals.size();++slot) {
        const auto& global=context.globals[slot];
        const auto& named=program.named_storage.at(slot);
        const auto& file=sources.get(global.declaration.span.file);
        const bool producer=!producer_objects.empty() && !file.imported_library_source;
        const auto archive=archives.find(file.library_owner);
        if (!producer && (archive==archives.end() || !file.imported_library_source)) continue;
        const auto type=program.globals.at(slot);
        const auto* cls=program.find(type.class_type);
        const auto& variable=variable_at(slot);
        if (!global.external || global.foreign_abi!="\"C\"" || !named.external || named.native_symbol.empty() ||
            type.pointer_depth || type.reference_access || !cls || !cls->array_count ||
            cls->array_element.pointer_depth || cls->array_element.reference_access ||
            !program.find(cls->array_element.class_type) ||
            program.find(cls->array_element.class_type)->builtin_type!=K::kw_u08 ||
            !variable.type || context.types.get(variable.type).kind!=TypeKind::Dependent ||
            context.type_syntax.get(context.types.dependent(variable.type).syntax).qualifier!=K::kw_const ||
            variable.thread_local_storage) continue;
        std::optional<VerifiedPayload> payload;
        if (producer && producer_objects.size()==1 && producer_objects.front())
            payload=readonly_payload(llvm::MemoryBufferRef(*producer_objects.front(),"generated object"),target);
        else if (!producer)
            payload=archived_payload(*archive->second,named.native_symbol,target);
        if (!payload || payload->symbol!=named.native_symbol || payload->bytes->size()!=cls->array_count)
            return fail(global.declaration.span,"generated immutable byte declaration does not match an exact readonly native payload object");
        // Even a compatible redeclaration elsewhere could otherwise select
        // a different native storage identity. Keep this explicit generated
        // owner unique, and reject symbol collisions before proof publication.
        for (usize other=0;other<program.named_storage.size();++other)
            if (other!=slot && program.named_storage[other].native_symbol==named.native_symbol)
                return fail(global.declaration.span,"generated immutable native payload symbol conflicts with another storage declaration");
        for (const auto& fn:program.functions) {
            const auto spelling=names.find(fn.name);
            const auto separator=spelling.rfind("::");
            if (fn.native_symbol==named.native_symbol ||
                (!fn.function_abi.empty() && (separator==std::string_view::npos ? spelling : spelling.substr(separator+2))==named.native_symbol))
                return fail(global.declaration.span,"generated immutable native payload symbol conflicts with a native function");
        }
        result.emplace(slot,std::move(payload->bytes));
        if (!producer) verified_owners.insert(file.library_owner);
    }

    // The verified slice accepts data-only generator objects, not arbitrary
    // unmodeled native code. Force the exact validated archives into the
    // link as private inputs; a competing strong definition cannot satisfy
    // the symbol instead of extracting the verified payload member.
    for (const auto& entry:entries) {
        const auto& owner=entry.files->identity;
        if (!verified_owners.contains(owner)) continue;
        if (!archive_paths.contains(owner)) return fail({},"verified generated storage archive path is missing: "+owner);
        const auto& path=archive_paths.at(owner);
        if (auto native=native_archives.find(path); native!=native_archives.end())
            verified_native_archives.push_back(native->second);
        if (std::find(program.private_native_links.begin(),program.private_native_links.end(),path)==program.private_native_links.end())
            program.private_native_links.push_back(path);
    }

    // A reference declaration directly initialized from this verified native
    // array is an alias of its referent, not an independent arbitrary foreign
    // pointer value. Rewrite only the lowerer's exact reference-slot read
    // pair to a direct backing designation. Actual producer initialization
    // stores remain in the graph and must pass proof. This also avoids relying
    // on unverified imported reference-slot contents in a cached archive.
    std::map<usize,usize> aliases;
    for (usize slot=0;slot<context.globals.size();++slot) {
        const auto& global=context.globals[slot];
        const auto& file=sources.get(global.declaration.span.file);
        if (global.external || !global.foreign_abi.empty() ||
            (producer_objects.empty() && (!file.imported_library_source || !archives.contains(file.library_owner)))) continue;
        const auto& variable=variable_at(slot);
        const auto type=program.globals.at(slot);
        if (type.reference_access!=1 || type.pointer_depth!=1 || type.mutable_pointers ||
            variable.thread_local_storage || !variable.initializer.kind ||
            variable.initializer.kind!=context.expressions.kind<expr::Reference>()) continue;
        const auto name=context.expressions.get<expr::Reference>(variable.initializer).name;
        for (const auto& [backing,bytes]:result) {
            const auto& target_global=context.globals[backing];
            const auto backing_type=program.globals[backing];
            if (target_global.name!=name || target_global.declaration.span.file!=global.declaration.span.file ||
                backing_type.class_type!=type.class_type ||
                !declaration_visible_at(sources,target_global.declaration.span,target_global.exported,
                    variable.initializer.span,true)) continue;
            if (!aliases.emplace(slot,backing).second)
                return fail(global.declaration.span,"generated byte reference has ambiguous backing storage");
        }
    }
    if (aliases.empty()) return result;
    for (auto& fn:program.functions) {
        if (fn.external || fn.blocks.empty()) continue;
        const auto has_alias = std::any_of(std::as_const(fn.blocks).begin(),std::as_const(fn.blocks).end(),
            [&](const auto& block) {
                return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& ins) {
                    return ins.kind==I::Kind::GlobalAddress && !ins.boolean && aliases.contains(ins.field_index);
                });
            });
        if (!has_alias) continue;
        std::map<usize,usize> uses;
        auto used=[&](intermediate::Value::ID id){if (id) ++uses[id.index()];};
        for (const auto& block:std::as_const(fn.blocks)) {
            for (const auto& ins:block.instructions) for (auto argument:ins.arguments) used(argument);
            used(block.terminator.value); used(block.terminator.condition);
        }
        for (const auto& end:fn.lifetime_ends) {used(end.address);used(end.relocation_destination);}
        for (const auto& transition:fn.lifetime_transitions) {used(transition.address);used(transition.count);}
        for (const auto& binding:fn.debug_bindings) used(binding.address);
        for (auto& block:fn.blocks) for (usize index=0;index<block.instructions.size();++index) {
            auto& address=block.instructions[index];
            if (address.kind!=I::Kind::GlobalAddress || address.boolean) continue;
            const auto alias=aliases.find(address.field_index);
            if (alias==aliases.end()) continue;
            const auto slot=address.field_index, backing=alias->second;
            if (!address.result || uses[address.result.index()]!=1 || index+1>=block.instructions.size())
                return fail(address.span,"generated immutable reference is not used as a direct reference-slot read");
            auto& load=block.instructions[index+1];
            if (load.kind!=I::Kind::Load || load.arguments.size()!=1 || load.arguments.front()!=address.result ||
                load.type!=program.globals[slot])
                return fail(address.span,"generated immutable reference does not designate its verified backing");
            // Keep stable instruction coordinates for lifetime/debug facts.
            address.kind=I::Kind::NullPointer;
            address.operand_type={}; address.field_index=0; address.operation=K::none;
            load.kind=I::Kind::GlobalAddress;
            load.operand_type=program.globals[backing]; load.field_index=backing; load.arguments.clear();
        }
    }
    return result;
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
            generated.entries.push_back({source->id, std::move(product), archive_path});
        } catch (const std::exception& error) {
            return passive ? prerequisite() : fail(error.what());
        }
    }
    return generated;
}

} // namespace driver
