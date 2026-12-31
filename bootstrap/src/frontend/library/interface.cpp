#include "frontend/library/detail.hpp"
#include "frontend/library/format.hpp"
#include "intermediate/proof/record_contract.hpp"
#include <mutex>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/MemoryBuffer.h>

namespace frontend::library {

struct ThreadEvidence {
    std::string descriptor,archive;
    std::map<std::string,intermediate::proof::ThreadContract> contracts;
};
static std::mutex thread_evidence_mutex;
static std::map<std::filesystem::path,ThreadEvidence> thread_evidence;
static std::map<std::filesystem::path,std::shared_ptr<const std::string>> pending_thread_archives;
constexpr usize max_thread_archive=16*1024*1024,max_thread_evidence=64*1024*1024;
void capture_thread_archive(const std::filesystem::path& archive,std::shared_ptr<const std::string> bytes) {
    std::lock_guard lock(thread_evidence_mutex);
    require(bytes && bytes->size()<=max_thread_archive,"thread forwarding evidence archive exceeds its bounded process cache");
    const auto path=SourceFileTable::canonicalize(archive);
    pending_thread_archives.erase(path);
    usize usage=bytes->size();
    for (const auto& [key,entry]:pending_thread_archives) usage+=entry->size();
    while (usage>max_thread_evidence && !pending_thread_archives.empty()) {
        auto first=pending_thread_archives.begin();usage-=first->second->size();pending_thread_archives.erase(first);
    }
    pending_thread_archives.emplace(path,std::move(bytes));
}
void publish_thread_evidence(const std::filesystem::path& descriptor,const std::filesystem::path& archive,const Interface& value) {
    const auto path=SourceFileTable::canonicalize(descriptor);
    std::lock_guard lock(thread_evidence_mutex);
    thread_evidence.erase(path);
    if (value.thread_contracts.empty()) {pending_thread_archives.erase(SourceFileTable::canonicalize(archive));return;}
    require(!value.foreign && value.runtime_file.empty() && value.dependencies.empty() && value.native_packages.empty() && !value.sources.empty(),
        "thread forwarding evidence requires a standalone source-backed static archive");
    const auto captured=pending_thread_archives.find(SourceFileTable::canonicalize(archive));
    require(captured!=pending_thread_archives.end(),"thread forwarding evidence lacks captured backend archive bytes");
    auto native=std::move(captured->second);pending_thread_archives.erase(captured);
    require(native && artifact_fingerprint(*native)==value.link_fingerprint,"thread forwarding evidence archive does not match producer output");
    // Compare the published path to the exact private archiver result, not
    // only its pairing fingerprint. A changed output cannot mint evidence.
    std::ifstream input(archive,std::ios::binary);
    require(static_cast<bool>(input),"could not open published thread archive");
    std::string bytes((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
    require(!input.bad(),"could not read published thread archive");
    require(bytes==*native,"published thread archive differs from captured backend output");
    auto encoded=encode(value);
    usize usage=bytes.size()+encoded.size();
    for (const auto& [key,entry]:thread_evidence) usage+=entry.archive.size()+entry.descriptor.size();
    while (usage>max_thread_evidence && !thread_evidence.empty()) {
        auto first=thread_evidence.begin();usage-=first->second.archive.size()+first->second.descriptor.size();thread_evidence.erase(first);
    }
    require(usage<=max_thread_evidence,"thread forwarding evidence exceeds its bounded process cache");
    thread_evidence.emplace(path,ThreadEvidence{std::move(encoded),std::move(bytes),value.thread_contracts});
}
std::map<std::string,intermediate::proof::ThreadContract> checked_thread_evidence(const std::filesystem::path& descriptor,
    const std::string& descriptor_bytes,const std::string& archive_bytes) {
    std::lock_guard lock(thread_evidence_mutex);
    const auto matches=[&](const ThreadEvidence& evidence) {
        return evidence.descriptor==descriptor_bytes && evidence.archive==archive_bytes;
    };
    const auto found=thread_evidence.find(SourceFileTable::canonicalize(descriptor));
    // A pairing fingerprint alone authenticates no behavior. An importer may
    // use only the exact byte pair minted by this process's verified producer.
    if (found!=thread_evidence.end() && matches(found->second)) return found->second.contracts;
    // The coordinator may publish a verified generation at a new path. Exact
    // byte equality, not the original path, binds the actual implementation.
    for (const auto& [path,evidence]:thread_evidence) if (matches(evidence)) return evidence.contracts;
    return {};
}

bool valid_library_name(std::string_view name) {
    auto alpha = [](char c) { return (c >= 'a'&&c <= 'z') || (c >= 'A'&&c <= 'Z') || c == '_'; };
    if (name.empty() || name.size()>128 || !alpha(name.front()))return false;
    return std::all_of(name.begin(), name.end(), [&](char c) { return alpha(c) || (c >= '0'&&c <= '9'); });
}
bool archive_excludes_source_globals(std::string_view contents,const std::set<std::string>& forbidden_symbols) {
    using namespace llvm;
    using namespace llvm::object;
    auto archive=Archive::create(MemoryBufferRef(StringRef(contents.data(),contents.size()),"source-global archive"));
    if (!archive) {consumeError(archive.takeError());return false;}
    if ((*archive)->isThin()) return false;
    Error error=Error::success();
    for (const auto& child:(*archive)->children(error)) {
        auto bytes=child.getMemoryBufferRef();
        if (!bytes) {consumeError(bytes.takeError());consumeError(std::move(error));return false;}
        auto object=ObjectFile::createObjectFile(*bytes);
        if (!object) {consumeError(object.takeError());consumeError(std::move(error));return false;}
        for (const auto& symbol:(*object)->symbols()) {
            auto name=symbol.getName();
            if (!name) {consumeError(name.takeError());consumeError(std::move(error));return false;}
            // Include COFF/x86 decoration and import-thunk spellings. Both
            // definitions and undefined references are forbidden: neither
            // an archived storage object nor archived native use may survive.
            const auto spelling=name->str();
            if (forbidden_symbols.contains(spelling) ||
                (spelling.starts_with("_") && forbidden_symbols.contains(spelling.substr(1))) ||
                (spelling.starts_with("__imp_") && forbidden_symbols.contains(spelling.substr(6))) ||
                (spelling.starts_with("__imp__") && forbidden_symbols.contains(spelling.substr(7)))) {
                consumeError(std::move(error));return false;
            }
        }
    }
    if (error) {consumeError(std::move(error));return false;}
    return true;
}

std::string artifact_fingerprint(std::string_view contents) {
    // Pairing check, not a cryptographic signature or trust mechanism.
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c:contents) { hash ^= c; hash *= 1099511628211ULL; }
    return std::to_string(contents.size()) + ":"+std::to_string(hash);
}
std::string file_fingerprint(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    require(static_cast<bool>(input), "cannot read native artifact");
    std::uint64_t hash = 14695981039346656037ULL, size = 0; char buffer[65536];
    while (input) { input.read(buffer, sizeof(buffer)); auto n = input.gcount(); size += n;
        for (std::streamsize i = 0; i<n; ++i) { hash ^= static_cast<unsigned char>(buffer[i]); hash *= 1099511628211ULL; } }
    require(!input.bad(), "cannot read native artifact");
    return std::to_string(size) + ":"+std::to_string(hash);
}
std::string host_abi() {
#if defined(_WIN32)
    std::string os = "windows";
#elif defined(__linux__)
    std::string os = "linux";
#elif defined(__APPLE__)
    std::string os = "darwin";
#else
    std::string os = "unsupported";
#endif
#if defined(_M_X64)||defined(__x86_64__)
    const char* arch = "x86_64";
#elif defined(_M_ARM64)||defined(__aarch64__)
    const char* arch = "aarch64";
#elif defined(_M_IX86)||defined(__i386__)
    const char* arch = "x86";
#else
    const char* arch = "unsupported";
#endif
    return "cinnabar-abi-3-"+os + "-"+arch + "-"+std::to_string(sizeof(void*) * 8);
}
std::filesystem::path interface_path(const std::filesystem::path& output, std::string_view name) {
    return output.parent_path() / (std::string(name) + ".cbi");
}
std::filesystem::path link_path(const std::filesystem::path& output, backend::ArtifactKind kind) {
#ifdef _WIN32
    if (kind == backend::ArtifactKind::shared_library) { auto path = output; path.replace_extension(".lib"); return path; }
#endif
    return output;
}
std::string encode(const Interface& value) {
    std::ostringstream out;
    out << cbi_schema << '\n' << std::quoted(value.name) << ' '<<std::quoted(value.abi) << ' '
       <<std::quoted(value.link_file) << ' '<<std::quoted(value.runtime_file) << ' '
       <<value.foreign<<' '<<std::quoted(value.link_fingerprint) << ' '<<std::quoted(value.runtime_fingerprint) << '\n';
    out<<value.dependencies.size() << '\n';
    for (const auto& name:value.dependencies)out<<std::quoted(name) << '\n';
    out<<value.functions.size() << '\n';
    for (const auto& fn:value.functions) {
        require(!intermediate::reserved_private_provider_abi_symbol(fn.symbol), "private provider ABI symbol cannot be published");
        out<<std::quoted(fn.name) << ' '<<std::quoted(fn.symbol) << ' '; put_type(out, fn.result);
        out<<fn.parameters.size() << ' '; for (auto type:fn.parameters)put_type(out, type); out<<fn.discardable<<' '<<std::quoted(fn.function_abi); out<<'\n';
    }
    out<<value.modules.size() << '\n';
    for (const auto& [name, ids]:value.modules) { out<<std::quoted(name) << ' '<<ids.size(); for (auto id:ids)out<<' '<<id; out<<'\n'; }
    out<<!value.sources.empty() << '\n';
    if (!value.sources.empty()) {
        out<<value.sources.size() << '\n';
        for (const auto& src:value.sources) {
            out<<std::quoted(src.contents) << '\n'<<src.imports.size() << '\n';
            for (const auto& edge:src.imports)out<<edge.file<<' '<<edge.offset<<' '<<edge.exported<<'\n';
            out<<src.module_imports.size() << '\n';
            for (const auto& edge:src.module_imports)out<<std::quoted(edge.name) << ' '<<edge.offset<<' '<<edge.exported<<'\n';
            out<<src.symbols.size() << '\n';
            for (const auto& [ordinal, symbol]:src.symbols) {
                require(!intermediate::reserved_private_provider_abi_symbol(symbol), "private provider ABI symbol cannot be published");
                out<<ordinal<<' '<<std::quoted(symbol) << '\n';
            }
        }
        out<<value.source_modules.size() << '\n';
        for (const auto& [name, ids]:value.source_modules) { out<<std::quoted(name) << ' '<<ids.size(); for (auto id:ids)out<<' '<<id; out<<'\n'; }
    }
    out<<value.native_packages.size() << '\n'; for (const auto& package:value.native_packages)out<<std::quoted(package) << '\n';
    if (!value.source_provider_fingerprints.empty()) {
        require(!value.link_file.empty(), "source provider snapshot binding requires a native artifact");
        out << "SOURCE-PROVIDER-1 " << value.source_provider_fingerprints.size() << '\n';
        for (const auto& [name, fingerprint] : value.source_provider_fingerprints)
            out << std::quoted(name) << ' ' << std::quoted(fingerprint) << '\n';
    }
    if (!value.scalar_contracts.empty()) {
        out<<"STATE-SCALAR-1 "<<value.scalar_contracts.size()<<'\n';
        for (const auto& [symbol,contract]:value.scalar_contracts) {
            out<<std::quoted(symbol)<<' '<<static_cast<unsigned>(contract.result)<<' '<<contract.parameters.size();
            for (auto parameter:contract.parameters) out<<' '<<static_cast<unsigned>(parameter);
            out<<' '<<contract.cases.size()<<'\n';
            for (const auto& branch:contract.cases) {
                for (const auto& arg:branch.arguments) out<<arg.low<<' '<<arg.high<<' ';
                out<<branch.result.low<<' '<<branch.result.high<<' '<<(branch.result_argument?*branch.result_argument+1:0)<<'\n';
            }
        }
    }
    if (!value.byte_contracts.empty()) {
        out<<"STATE-BYTE-1 "<<value.byte_contracts.size()<<'\n';
        for (const auto& [symbol,c]:value.byte_contracts) {
            require(intermediate::proof::valid_byte_contract(c),"invalid inferred byte contract");
            out<<std::quoted(symbol)<<' '<<static_cast<unsigned>(c.result)<<' '<<c.parameters.size();
            for (const auto& p:c.parameters) out<<' '<<static_cast<unsigned>(p.builtin)<<' '<<p.pointer<<' '<<p.writable;
            const auto& e=c.effect;
            out<<' '<<static_cast<unsigned>(e.kind)<<' '<<e.first<<' '<<e.second<<' '<<e.count<<' '<<e.overlap
                <<' '<<e.fill_literal.has_value()<<' '<<e.fill_literal.value_or(0)
                <<' '<<c.skip_zero<<' '<<c.zero_result.has_value()<<' '<<c.zero_result.value_or(0)<<'\n';
        }
    }
    if (!value.record_contracts.empty()) {
        out<<"STATE-RECORD-1 "<<value.record_contracts.size()<<'\n';
        for (const auto& [symbol,c]:value.record_contracts) {
            require(intermediate::proof::decode_record_contract(c).has_value(),"invalid inferred record contract");
            out<<std::quoted(symbol)<<' '<<std::quoted(c)<<'\n';
        }
    }
    if (!value.source_owned_globals.empty()) {
        require(value.source_replay_requires_proofs && !value.foreign && value.runtime_file.empty() && !value.sources.empty(),
            "source-owned globals require a checked static source interface");
        out<<"STATE-SOURCE-GLOBALS-1 "<<value.source_owned_globals.size()<<'\n';
        for (const auto& name:value.source_owned_globals) out<<std::quoted(name)<<'\n';
    }
    if (value.source_replay_requires_proofs) {
        require(!value.foreign && !value.sources.empty(),"caller-bound source replay requires a Cinnabar source interface");
        out<<"STATE-SOURCE-REPLAY-1 1\n";
    }
    auto bytes = out.str(); require(bytes.size() <= max_interface, "interface exceeds size limit"); return bytes;
}
Interface decode(std::string_view bytes) {
    require(bytes.size() <= max_interface, "interface exceeds size limit");
    std::istringstream in{std::string(bytes)}; std::string magic; std::getline(in, magic);
    require(magic == cbi_schema, "incompatible Cinnabar interface schema; rebuild the library");
    Interface value;
    require(static_cast<bool>(in>>std::quoted(value.name) >> std::quoted(value.abi) >> std::quoted(value.link_file) >> std::quoted(value.runtime_file) >> value.foreign>>std::quoted(value.link_fingerprint) >> std::quoted(value.runtime_fingerprint)), "malformed interface header");
    auto valid_path = [&](std::string_view path) { return !path.empty() && path.find_first_of("\r\n\0", 0, 3) == std::string_view::npos &&
        (value.foreign || file_name(path)); };
    require(valid_library_name(value.name) && (valid_path(value.link_file) || (!value.foreign && value.link_file.empty() && value.link_fingerprint.empty() && value.runtime_file.empty())) && (value.runtime_file.empty() || valid_path(value.runtime_file)), "invalid interface identity or artifact path");
    require(value.abi == host_abi() && value.abi.find("unsupported") == std::string::npos, "incompatible Cinnabar library ABI");
    auto count = [&]() { usize size{}; require(static_cast<bool>(in>>size) && size <= max_records, "invalid record count"); return size; };
    std::set<std::string> names;
    for (usize i = 0, n = count(); i<n; ++i) {
        std::string name; require(static_cast<bool>(in>>std::quoted(name)) && valid_library_name(name) && names.insert(name).second, "invalid dependency name");
        value.dependencies.push_back(std::move(name));
    }
    names.clear();
    for (usize i = 0, n = count(); i<n; ++i) {
        Function fn; require(static_cast<bool>(in>>std::quoted(fn.name) >> std::quoted(fn.symbol)) && !fn.name.empty() && fn.name.size()<1024, "invalid function name");
        fn.result = get_type(in);
        for (usize j = 0, p = count(); j<p; ++j) { auto type = get_type(in); require(type.builtin != Token::Kind::kw_void || type.pointers, "invalid void parameter"); fn.parameters.push_back(type); }
        require(static_cast<bool>(in>>fn.discardable), "invalid discard marker");
        require(static_cast<bool>(in>>std::quoted(fn.function_abi)) && (fn.function_abi.empty() || fn.function_abi == "\"C\"" || fn.function_abi == "\"system\""), "invalid function ABI");
        if (value.foreign && fn.function_abi.empty())fn.function_abi = "\"C\"";
        auto separator = fn.name.rfind("::");
        const auto foreign_symbol = separator == std::string::npos ? fn.name:fn.name.substr(separator + 2);
        require((value.foreign ? fn.symbol == foreign_symbol && valid_library_name(fn.symbol):fn.symbol == mangle(value.name, fn)) && names.insert(fn.symbol).second, "invalid or duplicate native symbol");
        value.functions.push_back(std::move(fn));
    }
    for (usize i = 0, n = count(); i<n; ++i) {
        std::string name; require(static_cast<bool>(in>>std::quoted(name)) && valid_module_name(name), "invalid module name");
        auto [it, inserted] = value.modules.emplace(name, std::vector<usize>{}); require(inserted, "duplicate module");
        std::set<usize> seen;
        for (usize j = 0, m = count(); j<m; ++j) { usize index{}; require(static_cast<bool>(in>>index) && index<value.functions.size() && seen.insert(index).second, "invalid module member"); it->second.push_back(index); }
    }
    bool rich{};
    require(static_cast<bool>(in>>rich), "missing source records flag");
    if (rich) {
        require(value.functions.empty() && value.modules.empty(), "invalid source-backed interface");
        const auto n = count(); require(n>0, "empty source interface"); value.sources.resize(n);
        for (usize i = 0; i<n; ++i) { auto& src = value.sources[i];
            require(static_cast<bool>(in>>std::quoted(src.contents)), "invalid source record");
            for (usize j = 0, m = count(); j<m; ++j) { SourceRecord::Import e{}; require(static_cast<bool>(in>>e.file>>e.offset>>e.exported) && e.file<n && e.offset <= src.contents.size(), "invalid source import"); src.imports.push_back(e); }
            for (usize j = 0, m = count(); j<m; ++j) { SourceRecord::ModuleImport e{}; require(static_cast<bool>(in>>std::quoted(e.name) >> e.offset>>e.exported) && valid_module_name(e.name) && e.offset <= src.contents.size(), "invalid module import"); src.module_imports.push_back(std::move(e)); }
            for (usize j = 0, m = count(); j<m; ++j) { usize ordinal{}; std::string symbol; require(static_cast<bool>(in>>ordinal>>std::quoted(symbol)) && ordinal<max_records && valid_native_symbol(symbol) && src.symbols.emplace(ordinal, symbol).second, "invalid source symbol"); }
        }
        for (usize j = 0, m = count(); j<m; ++j) { std::string name; require(static_cast<bool>(in>>std::quoted(name)) && valid_module_name(name), "invalid source module"); auto [it, ok] = value.source_modules.emplace(name, std::vector<usize>{}); require(ok, "duplicate source module"); std::set<usize> seen; for (usize k = 0, p = count(); k<p; ++k) { usize id{}; require(static_cast<bool>(in>>id) && id<n && seen.insert(id).second, "invalid source module member"); it->second.push_back(id); } }
        require(!value.source_modules.empty(), "missing source modules");
    }
    {
        std::set<std::string> seen;
        for (usize i = 0, n = count(); i<n; ++i) { std::string package; require(static_cast<bool>(in>>std::quoted(package)) && valid_native_package_name(package) && seen.insert(package).second, "invalid native package requirement"); value.native_packages.push_back(std::move(package)); }
    }
    in>>std::ws;
    std::set<std::string> extensions;
    while (!in.eof()) {
        using namespace intermediate::proof;
        std::string extension;
        require(static_cast<bool>(in>>extension) && extensions.insert(extension).second, "invalid interface extension");
        if (extension == "SOURCE-PROVIDER-1") {
            require(!value.link_file.empty() && !value.link_fingerprint.empty(), "source provider binding requires a native artifact");
            for (usize i=0,n=count(); i<n; ++i) {
                std::string name, fingerprint;
                require(static_cast<bool>(in >> std::quoted(name) >> std::quoted(fingerprint)) &&
                        std::find(value.dependencies.begin(), value.dependencies.end(), name) != value.dependencies.end(),
                        "source provider binding must name a dependency");
                const auto separator = fingerprint.find(':');
                const auto valid_number = [](std::string_view number) {
                    std::uint64_t parsed{};
                    const auto result = std::from_chars(number.data(), number.data() + number.size(), parsed);
                    return result.ec == std::errc{} && result.ptr == number.data() + number.size();
                };
                require(separator != std::string::npos && valid_number(std::string_view(fingerprint).substr(0, separator)) &&
                    valid_number(std::string_view(fingerprint).substr(separator + 1)) &&
                    value.source_provider_fingerprints.emplace(name, fingerprint).second,
                    "invalid or duplicate source provider fingerprint");
            }
            in >> std::ws;
            continue;
        }
        require(!value.foreign && !value.link_file.empty() && !value.link_fingerprint.empty() &&
            value.runtime_file.empty(), "invalid state contract extension");
        std::set<std::string> symbols;
        for (const auto& fn:value.functions) symbols.insert(fn.symbol);
        for (const auto& source:value.sources) for (const auto& [ord,symbol]:source.symbols) symbols.insert(symbol);
        if (extension=="STATE-SOURCE-GLOBALS-1") {
            require(!value.sources.empty(),"source-owned globals require retained source");
            for (usize i=0,n=count();i<n;++i) {
                std::string name;
                require(static_cast<bool>(in>>std::quoted(name)) && valid_native_symbol(name) &&
                    value.source_owned_globals.insert(name).second,"invalid source-owned global identity");
            }
            in>>std::ws;continue;
        } else if (extension=="STATE-RECORD-1") {
            require(!value.sources.empty() && value.dependencies.empty() && value.native_packages.empty(),
                "record contract requires a standalone source-backed static archive");
            for (usize i=0,n=count();i<n;++i) {
                std::string symbol,contract;
                usize declarations=0;
                require(static_cast<bool>(in>>std::quoted(symbol)>>std::quoted(contract)) &&
                    !value.scalar_contracts.contains(symbol) && !value.byte_contracts.contains(symbol),
                    "record contract lacks a unique native declaration");
                for (const auto& src:value.sources) for (const auto& [ordinal,entry]:src.symbols)
                    if (entry==symbol) ++declarations;
                require(declarations==1 && symbol.starts_with(value.name+"::") &&
                    decode_record_contract(contract).has_value(),"invalid inferred record contract");
                require(value.record_contracts.emplace(symbol,std::move(contract)).second,"duplicate record contract");
            }
            in>>std::ws;continue;
        }
        if (extension=="STATE-SOURCE-REPLAY-1") {
            require(!value.source_replay_requires_proofs && !value.foreign && !value.sources.empty() && count()==1,
                "invalid caller-bound source replay interface marker");
            value.source_replay_requires_proofs=true;
            in>>std::ws;continue;
        }
        if (extension=="STATE-BYTE-1") {
            for (usize i=0,n=count();i<n;++i) {
                std::string symbol;ByteContract c;unsigned result{};
                require(static_cast<bool>(in>>std::quoted(symbol)>>result) && symbols.contains(symbol) &&
                    !value.scalar_contracts.contains(symbol) && !value.record_contracts.contains(symbol),"byte contract lacks a unique native declaration");
                c.result=static_cast<Token::Kind>(result);
                const auto parameters=count();require(parameters<=16,"too many byte contract parameters");
                for (usize j=0;j<parameters;++j) {
                    unsigned builtin{};ByteContractType p;
                    require(static_cast<bool>(in>>builtin>>p.pointer>>p.writable),"invalid byte contract parameter");
                    p.builtin=static_cast<Token::Kind>(builtin);c.parameters.push_back(p);
                }
                unsigned effect{};bool has_fill{},has_zero{};i64 fill{},zero{};
                auto& e=c.effect;
                require(static_cast<bool>(in>>effect>>e.first>>e.second>>e.count>>e.overlap>>has_fill>>fill>>c.skip_zero>>has_zero>>zero)
                    && effect<=static_cast<unsigned>(ByteEffect::Kind::Compare),"invalid byte contract effect");
                e.kind=static_cast<ByteEffect::Kind>(effect);
                if (has_fill) e.fill_literal=fill;
                if (has_zero) c.zero_result=zero;
                require(valid_byte_contract(c),"invalid byte contract");
                if (auto fn=std::find_if(value.functions.begin(),value.functions.end(),[&](const auto& f){return f.symbol==symbol;});fn!=value.functions.end()) {
                    require(fn->function_abi.empty() && fn->result.pointers==0 && fn->result.builtin==c.result && fn->parameters.size()==parameters,
                        "byte contract signature does not match native declaration");
                    for (usize j=0;j<parameters;++j) require(fn->parameters[j].pointers==static_cast<unsigned>(c.parameters[j].pointer) &&
                        fn->parameters[j].builtin==c.parameters[j].builtin && !c.parameters[j].writable,
                        "byte contract parameter does not match native declaration");
                }
                require(value.byte_contracts.emplace(symbol,std::move(c)).second,"duplicate byte contract");
            }
            in>>std::ws;continue;
        }
        require(extension=="STATE-SCALAR-1","unknown state contract extension");
        const auto kind=[&]() {
            unsigned code{};require(static_cast<bool>(in>>code),"missing scalar contract type");
            auto k=static_cast<Token::Kind>(code);require(scalar_contract_domain(k).has_value(),"unsupported scalar contract type");return k;
        };
        const auto range=[&](Token::Kind type) {
            ScalarRange r;const auto domain=*scalar_contract_domain(type);
            require(static_cast<bool>(in>>r.low>>r.high) && r.low<=r.high && r.low>=domain.low && r.high<=domain.high,"invalid scalar contract range");return r;
        };
        for (usize i=0,n=count();i<n;++i) {
            std::string symbol;ScalarContract contract;
            require(static_cast<bool>(in>>std::quoted(symbol)) && symbols.contains(symbol) && !value.byte_contracts.contains(symbol) && !value.record_contracts.contains(symbol),"scalar contract lacks a unique native declaration");
            contract.result=kind();const auto parameters=count();require(parameters<=16,"too many scalar contract parameters");
            for (usize j=0;j<parameters;++j) contract.parameters.push_back(kind());
            if (auto fn=std::find_if(value.functions.begin(),value.functions.end(),[&](const auto& f){return f.symbol==symbol;});fn!=value.functions.end()) {
                require(fn->function_abi.empty() && fn->result.pointers==0 && fn->result.builtin==contract.result && fn->parameters.size()==parameters,
                    "scalar contract signature does not match native declaration");
                for (usize j=0;j<parameters;++j) require(fn->parameters[j].pointers==0 && fn->parameters[j].builtin==contract.parameters[j],
                    "scalar contract parameter does not match native declaration");
            }
            const auto cases=count();require(cases>0 && cases<=128,"invalid scalar contract case count");
            for (usize j=0;j<cases;++j) {
                ScalarCase branch;
                for (auto type:contract.parameters) branch.arguments.push_back(range(type));
                branch.result=range(contract.result);usize argument{};
                require(static_cast<bool>(in>>argument) && argument<=parameters,"invalid scalar return argument");
                if (argument) {
                    require(contract.parameters[argument-1]==contract.result,"scalar return argument type mismatch");
                    branch.result_argument=argument-1;
                }
                contract.cases.push_back(std::move(branch));
            }
            require(scalar_contract_total(contract),"scalar contract does not cover the complete parameter domain");
            require(value.scalar_contracts.emplace(symbol,std::move(contract)).second,"duplicate scalar contract");
        }
        in>>std::ws;
    }
    require(value.source_owned_globals.empty() || value.source_replay_requires_proofs,
        "source-owned globals require enabled source replay verification");
    in>>std::ws; require(in.eof(), "unexpected trailing interface data"); return value;
}
} // namespace frontend::library
