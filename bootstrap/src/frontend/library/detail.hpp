#pragma once
#include "intermediate/native_symbol.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"
#include <algorithm>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace frontend::library {
namespace {
constexpr std::size_t max_interface = 4 * 1024 * 1024, max_records = 16384;
auto fail(std::string message, SourceSpan span = {}) {
    return std::unexpected(core::Error(core::ErrorCode::UnsupportedFeature, span, std::move(message)));
}
bool supported(Token::Kind kind) {
    using K = Token::Kind;
    switch (kind) {
    case K::kw_void:case K::kw_bool:case K::kw_i08:case K::kw_i16:case K::kw_i32:case K::kw_i64:case K::kw_i128:
    case K::kw_u08:case K::kw_u16:case K::kw_u32:case K::kw_u64:case K::kw_u128:
    case K::kw_ptrdiff:case K::kw_usize:case K::kw_f32:case K::kw_f64:case K::kw_char:case K::kw_wchar:case K::kw_dchar:
        return true;
    default:return false;
    }
}
void require(bool condition, const char* message) { if (!condition)throw std::runtime_error(message); }
bool file_name(std::string_view name) {
    return !name.empty() && name != "."&&name != ".."&&name.find_first_of("/\\:\r\n\0", 0, 6) == std::string_view::npos;
}
void put_type(std::ostream& out, Type value) { out<<static_cast<unsigned>(value.builtin) << ' '<<value.pointers<<' '; }
Type get_type(std::istream& in) {
    unsigned code{}; u32 pointers{}; require(static_cast<bool>(in>>code>>pointers), "invalid interface type");
    auto kind = static_cast<Token::Kind>(code); require(supported(kind) && pointers <= 32, "unsupported interface type");
    return {kind, pointers};
}
std::string type_key(Type type) {
    return std::string(token_name(type.builtin).substr(3)) + std::string(type.pointers, '*');
}
std::string mangle(std::string_view library, const Function& function) {
    std::string result = std::string(library) + "::"+function.name + "(";
    for (usize i = 0; i<function.parameters.size(); ++i) { if (i)result += ";"; result += type_key(function.parameters[i]); }
    return result + ")->"+type_key(function.result);
}
bool valid_native_symbol(std::string_view symbol) {
    return !symbol.empty() && symbol.size() <= 16384 &&
        !intermediate::reserved_private_provider_abi_symbol(symbol) && std::all_of(symbol.begin(), symbol.end(),
        [](unsigned char c) { return c >= 32 && c != 127; });
}
std::optional<Type> native_type(const intermediate::Program& program, intermediate::Type type) {
    auto definition = program.find(type.class_type);
    if (!definition || definition->scoped_enum || !supported(definition->builtin_type) || type.pointer_depth>32 || type.reference_access || type.mutable_pointers)return {};
    return Type{definition->builtin_type, type.pointer_depth};
}
ast::Type::ID materialize(ast::ast_context& context, Type type, SourceSpan span) {
    if (type.pointers == 0)return context.types.builtin_id(type.builtin);
    auto syntax = context.type_syntax.add(ast::TypeSyntax{.kind = ast::TypeSyntax::Kind::Named, .span = span,
        .builtin = type.builtin, .pointer_depth = type.pointers});
    return context.types.add_dependent({syntax});
}
struct LocatedLibrary {
    std::filesystem::path path;
    std::shared_ptr<const std::string> data;
    bool source{}, native_binding{};
};
std::optional<LocatedLibrary> locate(const Search& search, const Read& read, const std::string& name) {
    if (!valid_library_name(name))throw std::runtime_error("invalid library identifier");
    auto tier = [&](const std::vector<std::filesystem::path>& roots, bool sources_allowed)->std::optional<LocatedLibrary>{
        std::vector<LocatedLibrary> binary, source;
        auto probe = [&](const std::filesystem::path& candidate, bool is_source, bool native_binding = false) {
            auto path = SourceFileTable::canonicalize(candidate); auto data = read(path); auto& list = is_source ? source:binary;
            if (data && std::none_of(list.begin(), list.end(), [&](const auto& c) { return c.path == path; }))list.push_back({path, std::move(data), is_source, native_binding});
        };
        for (const auto& root:roots) {
            probe(root / (name + ".cbi"), false); probe(root / name / (name + ".cbi"), false);
            if (sources_allowed) { probe(root / (name + ".cb"), true); probe(root / name / "main.cb", true); probe(root / name / (name + ".cb"), true); probe(root / name / "binding.cb", true, true); }
        }
        auto& candidates = binary.empty() ? source:binary;
        if (candidates.size()>1)throw std::runtime_error("ambiguous library provider: "+name);
        if (candidates.empty())return {};
        return candidates.front();
    };
    if (auto at = search.project_libraries.find(name); at != search.project_libraries.end()) {
        // Project targets publish a descriptor directly in their configured
        // directory. Do not discover stale pre-flat-layout nested artifacts.
        auto path = SourceFileTable::canonicalize(at->second / (name + ".cbi"));
        if (auto data = read(path)) return LocatedLibrary{path, std::move(data), false, false};
        return std::nullopt;
    }
    if (auto found = tier(search.library_paths, true))return found;
    for (const auto& provider:search.configured_providers)if (provider.kind == Provider::Kind::directory)if (auto found = tier({provider.path}, true))return found;
    for (const auto& provider:search.providers)if (auto found = tier({provider}, true))return found;
    return {};
}

}
// Preserve registration order and the actual resolved source graph, without
// embedding an absolute installation path in a portable native descriptor.
static std::string source_provider_fingerprint(const SourceFileTable& sources, const std::string& owner) {
    std::vector<const SourceFile*> files;
    std::map<usize, usize> indices;
    for (const auto& file : sources.all()) if (file->library_owner == owner && !file->imported_library_source) {
        indices.emplace(file->id.index(), files.size());
        files.push_back(file.get());
    }
    require(!files.empty(), "missing source provider snapshot");
    const auto base = files.front()->canonical_path.parent_path();
    std::ostringstream snapshot;
    // Requires/concept selection uses target types even when preprocessing
    // left the same source bytes. Include the resolved target environment.
    snapshot << std::quoted(owner) << ' ' << sources.target_defines().size() << '\n';
    for (const auto& define : sources.target_defines()) snapshot << std::quoted(define) << '\n';
    snapshot << files.size() << '\n';
    for (const auto* file : files) {
        snapshot << std::quoted(source_path_to_utf8(file->canonical_path.lexically_relative(base))) << '\n'
                 << std::quoted(file->contents) << '\n';
        const auto append = [&](const SourceFile::Import& edge) {
            require(indices.contains(edge.target.index()), "source provider imports a file owned by another target or library");
            snapshot << indices.at(edge.target.index()) << ' ' << edge.offset << ' ' << edge.exported << '\n';
        };
        snapshot << file->imports.size() << '\n';
        for (const auto& edge : file->imports) append(edge);
        snapshot << file->modules.size() << '\n';
        for (const auto& module : file->modules) {
            snapshot << std::quoted(module.name) << ' ' << module.offset << ' ' << module.imports.size() << '\n';
            for (const auto& edge : module.imports) append(edge);
        }
    }
    return artifact_fingerprint(snapshot.str());
}
static bool valid_module_name(std::string_view name) {
    for (;;) {
        auto separator = name.find("::");
        if (!valid_library_name(name.substr(0, separator)))return false;
        if (separator == std::string_view::npos)return true;
        name.remove_prefix(separator + 2);
    }
}
} // namespace frontend::library
