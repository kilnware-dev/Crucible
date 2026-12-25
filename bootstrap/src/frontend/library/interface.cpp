#include "frontend/library/detail.hpp"

namespace frontend::library {

bool valid_library_name(std::string_view name) {
    auto alpha = [](char c) { return (c >= 'a'&&c <= 'z') || (c >= 'A'&&c <= 'Z') || c == '_'; };
    if (name.empty() || name.size()>128 || !alpha(name.front()))return false;
    return std::all_of(name.begin(), name.end(), [&](char c) { return alpha(c) || (c >= '0'&&c <= '9'); });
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
    const bool abi = true; // Schema selection is independent of native symbol spelling.
    const bool marked = std::any_of(value.functions.begin(), value.functions.end(),
        [](const Function& fn) { return fn.discardable; });
    out<<(abi ? (!value.sources.empty() && value.module_contexts ? "CINNABAR-CBI-7\n" : "CINNABAR-CBI-5\n"):marked ? "CINNABAR-CBI-4\n":!value.native_packages.empty() ? "CINNABAR-CBI-3\n":value.sources.empty() ? "CINNABAR-CBI-1\n":"CINNABAR-CBI-2\n") << std::quoted(value.name) << ' '<<std::quoted(value.abi) << ' '
       <<std::quoted(value.link_file) << ' '<<std::quoted(value.runtime_file) << ' '
       <<value.foreign<<' '<<std::quoted(value.link_fingerprint) << ' '<<std::quoted(value.runtime_fingerprint) << '\n';
    out<<value.dependencies.size() << '\n';
    for (const auto& name:value.dependencies)out<<std::quoted(name) << '\n';
    out<<value.functions.size() << '\n';
    for (const auto& fn:value.functions) {
        out<<std::quoted(fn.name) << ' '<<std::quoted(fn.symbol) << ' '; put_type(out, fn.result);
        out<<fn.parameters.size() << ' '; for (auto type:fn.parameters)put_type(out, type); if (marked || abi)out<<fn.discardable; if (abi)out<<' '<<std::quoted(fn.function_abi); out<<'\n';
    }
    out<<value.modules.size() << '\n';
    for (const auto& [name, ids]:value.modules) { out<<std::quoted(name) << ' '<<ids.size(); for (auto id:ids)out<<' '<<id; out<<'\n'; }
    if (abi || marked || !value.native_packages.empty())out<<!value.sources.empty() << '\n';
    if (!value.sources.empty()) {
        out<<value.sources.size() << '\n';
        for (const auto& src:value.sources) {
            out<<std::quoted(src.contents) << '\n'<<src.imports.size() << '\n';
            for (const auto& edge:src.imports)out<<edge.file<<' '<<edge.offset<<' '<<edge.exported<<'\n';
            out<<src.module_imports.size() << '\n';
            for (const auto& edge:src.module_imports)out<<std::quoted(edge.name) << ' '<<edge.offset<<' '<<edge.exported<<'\n';
            out<<src.symbols.size() << '\n'; for (const auto& [ordinal, symbol]:src.symbols)out<<ordinal<<' '<<std::quoted(symbol) << '\n';
        }
        out<<value.source_modules.size() << '\n';
        for (const auto& [name, ids]:value.source_modules) { out<<std::quoted(name) << ' '<<ids.size(); for (auto id:ids)out<<' '<<id; out<<'\n'; }
    }
    if (abi || marked || !value.native_packages.empty()) { out<<value.native_packages.size() << '\n'; for (const auto& package:value.native_packages)out<<std::quoted(package) << '\n'; }
    auto bytes = out.str(); require(bytes.size() <= max_interface, "interface exceeds size limit"); return bytes;
}
Interface decode(std::string_view bytes) {
    require(bytes.size() <= max_interface, "interface exceeds size limit");
    std::istringstream in{std::string(bytes)}; std::string magic; std::getline(in, magic);
    require(magic != "CINNABAR-CBI-6", "interface uses removed contextual namespaces; rebuild the library");
    const bool module_contexts = magic == "CINNABAR-CBI-7";
    const bool abi = module_contexts || magic == "CINNABAR-CBI-5";
    const bool marked = abi || magic == "CINNABAR-CBI-4";
    const bool packages = marked || magic == "CINNABAR-CBI-3";
    require(packages || magic == "CINNABAR-CBI-1" || magic == "CINNABAR-CBI-2", "unknown Cinnabar interface schema");
    Interface value;
    value.module_contexts = module_contexts;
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
        if (marked)require(static_cast<bool>(in>>fn.discardable), "invalid discard marker");
        if (abi)require(static_cast<bool>(in>>std::quoted(fn.function_abi)) && (fn.function_abi.empty() || fn.function_abi == "\"C\"" || fn.function_abi == "\"system\""), "invalid function ABI");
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
    bool rich = magic == "CINNABAR-CBI-2";
    if (packages)require(static_cast<bool>(in>>rich), "missing source records flag");
    if (rich) {
        require(value.functions.empty() && value.modules.empty(), "invalid source-backed interface");
        const auto n = count(); require(n>0, "empty source interface"); value.sources.resize(n);
        for (usize i = 0; i<n; ++i) { auto& src = value.sources[i];
            require(static_cast<bool>(in>>std::quoted(src.contents)), "invalid source record");
            for (usize j = 0, m = count(); j<m; ++j) { SourceRecord::Import e{}; require(static_cast<bool>(in>>e.file>>e.offset>>e.exported) && e.file<n && e.offset <= src.contents.size(), "invalid source import"); src.imports.push_back(e); }
            for (usize j = 0, m = count(); j<m; ++j) { SourceRecord::ModuleImport e{}; require(static_cast<bool>(in>>std::quoted(e.name) >> e.offset>>e.exported) && valid_module_name(e.name) && e.offset <= src.contents.size(), "invalid module import"); src.module_imports.push_back(std::move(e)); }
            for (usize j = 0, m = count(); j<m; ++j) { usize ordinal{}; std::string symbol; require(static_cast<bool>(in>>ordinal>>std::quoted(symbol)) && ordinal<max_records && (abi && valid_native_symbol(symbol)) && src.symbols.emplace(ordinal, symbol).second, "invalid source symbol"); }
        }
        for (usize j = 0, m = count(); j<m; ++j) { std::string name; require(static_cast<bool>(in>>std::quoted(name)) && valid_module_name(name), "invalid source module"); auto [it, ok] = value.source_modules.emplace(name, std::vector<usize>{}); require(ok, "duplicate source module"); std::set<usize> seen; for (usize k = 0, p = count(); k<p; ++k) { usize id{}; require(static_cast<bool>(in>>id) && id<n && seen.insert(id).second, "invalid source module member"); it->second.push_back(id); } }
        require(!value.source_modules.empty(), "missing source modules");
    }
    if (packages) {
        std::set<std::string> seen;
        for (usize i = 0, n = count(); i<n; ++i) { std::string package; require(static_cast<bool>(in>>std::quoted(package)) && valid_native_package_name(package) && seen.insert(package).second, "invalid native package requirement"); value.native_packages.push_back(std::move(package)); }
    }
    in>>std::ws; require(in.eof(), "unexpected trailing interface data"); return value;
}
} // namespace frontend::library
