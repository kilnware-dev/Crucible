#pragma once

#include "driver/daemon/lsp/server.hpp"
#include "frontend/lexer/lexer.hpp"
#include "frontend/completion.hpp"
#include "driver/compilation_session.hpp"
#include <set>
#include <compare>
#include <fstream>
#include <functional>

namespace driver::daemon::lsp {
// Raw lexer tokens keep quoted/comment braces out of outlining. Only
// completed multi-line regions are returned, including nested blocks.
inline Json folding_ranges(std::string_view text, frontend::LexicalCache& cache,
    const frontend::CompletionIndex* semantic = nullptr, const std::filesystem::path& path = {}) {
    cache.update(text);
    struct Region { usize begin, end; bool comment; };
    std::vector<Region> regions;
    std::vector<usize> braces;
    for (const auto& token : cache.tokens()) {
        if (token.kind == frontend::Token::Kind::punc_lbrace) braces.push_back(token.offset);
        else if (token.kind == frontend::Token::Kind::punc_rbrace && !braces.empty()) {
            regions.push_back({braces.back(), token.offset + token.length, false});
            braces.pop_back();
        }
    }
    for (const auto& token : cache.comments())
        regions.push_back({token.offset, token.offset + token.length, true});
    std::sort(regions.begin(), regions.end(), [](const auto& a, const auto& b) {
        return a.begin < b.begin || (a.begin == b.begin && a.end > b.end);
    });
    Json result = Json::array();
    // Compute positions in a single monotonic source walk, including nested
    // ranges whose ends are not sorted by the opening offset.
    std::map<usize, Json> boundaries;
    for (const auto& region : regions) {
        boundaries.try_emplace(region.begin);
        boundaries.try_emplace(region.end);
    }
    usize cursor = 0, line = 0, column = 0;
    for (auto& [offset, pos] : boundaries) {
        while (cursor < offset && cursor < text.size()) {
            const auto c = static_cast<unsigned char>(text[cursor++]);
            if (c == '\n' || (c == '\r' && (cursor == text.size() || text[cursor] != '\n'))) { ++line; column = 0; }
            else if (c != '\r' && (c & 0xc0) != 0x80) column += c >= 0xf0 ? 2 : 1;
        }
        pos = {{"line", line}, {"character", column}};
    }
    for (const auto& region : regions) {
        const auto& start = boundaries.at(region.begin);
        const auto& end = boundaries.at(region.end);
        if (start.at("line") == end.at("line")) continue;
        Json range = {{"startLine", start.at("line")}, {"startCharacter", start.at("character")},
            {"endLine", end.at("line")}, {"endCharacter", end.at("character")},
            {"kind", region.comment ? "comment" : "region"}};
        if (semantic && !region.comment && semantic->implementation_body(path, region.begin, region.end))
            range["implementation"] = true;
        result.push_back(std::move(range));
    }
    return result;
}

struct RefactorLocation {
    std::filesystem::path path;
    usize offset{}, length{};
    auto operator<=>(const RefactorLocation&) const = default;
};
struct RenamePlan {
    RefactorLocation selection;
    std::string spelling;
    bool local{};
    std::set<RefactorLocation> edits;
    std::map<std::filesystem::path, std::shared_ptr<const std::string>> inputs;
};

inline std::shared_ptr<const std::string> input_text(const CompilationResult& result,
    const std::filesystem::path& path) {
    for (const auto& input : result.inputs)
        if (input.path == path && input.contents && input.origin != DocumentOrigin::directory)
            return input.contents;
    return {};
}

// A navigation destination used for "go to type" is not a symbol identity.
// Only exact AST declaration marks and unambiguous resolved definition edges
// are eligible for rename; projected source is never edited by itself.
inline std::optional<RefactorLocation> rename_identity(const CompilationResult& result,
    const RefactorLocation& token) {
    auto file = result.semantic.find(token.path);
    if (file == result.semantic.end()) return {};
    auto mark = std::lower_bound(file->second.begin(), file->second.end(), token.offset,
        [](const auto& entry, usize offset) { return entry.offset < offset; });
    if (mark == file->second.end() || mark->offset != token.offset || mark->length != token.length ||
        mark->conflicting_definition) return {};
    if (mark->declaration) return token;
    auto navigation = result.navigation.find(token.path);
    if (navigation == result.navigation.end()) return {};
    std::optional<RefactorLocation> target;
    for (const auto& edge : navigation->second) {
        if (edge.offset != token.offset || edge.length != token.length || !edge.definition) continue;
        RefactorLocation next{edge.definition->path, edge.definition->offset, edge.definition->length};
        if (target && *target != next) return {};
        target = std::move(next);
    }
    return target;
}

inline bool path_within(const std::filesystem::path& root, const std::filesystem::path& path) {
    auto part = path.begin();
    for (auto component = root.begin(); component != root.end(); ++component, ++part)
        if (part == path.end() || *part != *component) return false;
    return true;
}

inline RenamePlan plan_rename(const std::vector<const CompilationResult*>& results,
    const CompilationResult& selection_result, const std::filesystem::path& workspace,
    const std::filesystem::path& path, usize offset, const std::optional<std::string>& new_name) {
    const auto reject = [](const char* reason) { throw std::runtime_error(reason); };
    for (const auto* result : results)
        if (!result || !result->completion || result->status != CompilationStatus::success)
            reject("Rename requires successful semantic analysis of every workspace target");
    if (!selection_result.direct_semantic.contains(path) || !path_within(workspace, path))
        reject("Rename requires an editable workspace source");
    const auto selected_text = input_text(selection_result, path);
    if (!selected_text) reject("Rename source snapshot is unavailable");
    frontend::LexicalCache lexical;
    lexical.update(*selected_text);
    const frontend::Token* selected = nullptr;
    for (const auto& token : lexical.tokens()) {
        if (token.kind != frontend::Token::Kind::identifier) continue;
        if (offset >= token.offset && offset < token.offset + token.length) { selected = &token; break; }
        if (offset == token.offset + token.length) selected = &token;
    }
    if (!selected) reject("Rename requires an identifier");
    RenamePlan plan;
    plan.selection = {path, selected->offset, selected->length};
    plan.spelling = selected_text->substr(selected->offset, selected->length);
    const auto declaration = rename_identity(selection_result, plan.selection);
    if (!declaration || !path_within(workspace, declaration->path))
        reject("Identifier does not resolve uniquely to an editable declaration");
    std::optional<frontend::CompletionIndex::RenameDeclaration> metadata;
    for (const auto* result : results) {
        if (!result->direct_semantic.contains(declaration->path)) continue;
        auto found = result->completion->rename_declaration(declaration->path, declaration->offset);
        if (!found || found->length != declaration->length)
            reject("This declaration form cannot be renamed safely");
        if (metadata && (metadata->local != found->local || metadata->scope_begin != found->scope_begin ||
                         metadata->scope_end != found->scope_end))
            reject("Declaration differs across workspace target configurations");
        metadata = found;
    }
    if (!metadata) reject("No directly compiled declaration for rename");
    plan.local = metadata->local;
    if (new_name) {
        IdentifierTable identifiers;
        if (!frontend::identifier_token(*new_name, identifiers))
            reject("New name must be one valid Cinnabar identifier");
        if (*new_name == plan.spelling) return plan;
        for (const auto* result : results)
            if (result->completion->contains_identifier(*new_name))
                reject("New name conflicts with an existing identifier in the workspace");
    }

    std::map<RefactorLocation, bool> resolved;
    for (const auto* result : results) {
        for (const auto& source : result->direct_semantic) {
            if (metadata->local && source != declaration->path) continue;
            if (source.extension() != ".cb") reject("A non-Cinnabar source cannot be verified for rename");
            const auto text = input_text(*result, source);
            if (!text) reject("A workspace source snapshot is missing");
            auto [saved, inserted] = plan.inputs.emplace(source, text);
            if (!inserted && *saved->second != *text) reject("Source differs across workspace target snapshots");
            lexical.update(*text);
            std::set<RefactorLocation> raw_identifiers;
            const auto in_scope = [&](usize begin, usize length) {
                return !metadata->local || (begin >= metadata->scope_begin && begin + length <= metadata->scope_end);
            };
            for (const auto& token : lexical.tokens()) {
                if (!in_scope(token.offset, token.length)) continue;
                if (token.kind == frontend::Token::Kind::kw_identifier)
                    reject("Identifier splices prevent proving a complete rename in this scope");
                if (token.kind != frontend::Token::Kind::identifier) continue;
                const auto spelling = std::string_view(*text).substr(token.offset, token.length);
                if (new_name && spelling == *new_name)
                    reject("New name already occurs in source and could change name lookup");
                if (spelling != plan.spelling) continue;
                RefactorLocation occurrence{source, token.offset, token.length};
                raw_identifiers.insert(occurrence);
                auto identity = rename_identity(*result, occurrence);
                if (!identity) reject("A same-spelled occurrence is not semantically resolved; rename would be incomplete");
                const bool matches = *identity == *declaration;
                auto [it, first] = resolved.emplace(occurrence, matches);
                if (!first && it->second != matches) reject("An occurrence resolves differently across workspace targets");
                if (matches) {
                    if (!path_within(workspace, source)) reject("Rename would edit source outside the workspace");
                    plan.edits.insert(std::move(occurrence));
                }
            }
            if (auto navigation = result->navigation.find(source); navigation != result->navigation.end())
                for (const auto& edge : navigation->second) {
                    if (!edge.definition || !in_scope(edge.offset, edge.length)) continue;
                    RefactorLocation identity{edge.definition->path, edge.definition->offset, edge.definition->length};
                    if (identity != *declaration) continue;
                    if (!raw_identifiers.contains({source, edge.offset, edge.length}))
                        reject("Generated or indirect identifier use cannot be safely edited");
                }
        }
    }
    if (!plan.edits.contains(*declaration) || !plan.edits.contains(plan.selection))
        reject("Rename could not prove the declaration and selected occurrence belong to the same symbol");
    return plan;
}


// The current configured target graph cannot resolve references in inactive
// platform files, unopened sources or unsaved new files. A global rename
// must refuse a possible occurrence there instead of silently editing only
// the active graph. This is a proof guard, not a textual rename.
inline void verify_uncompiled_rename_sources(const RenamePlan& plan,
    const std::filesystem::path& workspace, const std::map<std::filesystem::path, std::string_view>& overlays,
    const std::optional<std::string>& new_name, const std::function<bool()>& interrupted) {
    if (plan.local || (new_name && plan.edits.empty())) return;
    constexpr usize max_entries = 65536, max_bytes = 128 * 1024 * 1024;
    usize entries = 0, bytes = 0;
    frontend::LexicalCache lexical;
    std::set<std::filesystem::path> scanned;
    const auto check = [&](const std::filesystem::path& path, std::string_view text) {
        if (text.size() > max_bytes - bytes)
            throw std::runtime_error("Uncompiled workspace sources exceed the rename verification limit");
        bytes += text.size();
        lexical.update(text);
        for (const auto& token : lexical.tokens()) {
            if (token.kind == frontend::Token::Kind::kw_identifier)
                throw std::runtime_error("An uncompiled source contains identifier splices; a complete rename cannot be proven");
            if (token.kind != frontend::Token::Kind::identifier) continue;
            const auto spelling = text.substr(token.offset, token.length);
            if (spelling == plan.spelling || (new_name && spelling == *new_name))
                throw std::runtime_error("A possible rename occurrence is in an uncompiled workspace source");
        }
        scanned.insert(path);
    };
    for (const auto& [path, text] : overlays) {
        if (interrupted()) throw std::runtime_error("Document content changed");
        if (path.extension() == ".cb" && path_within(workspace, path) && !plan.inputs.contains(path))
            check(path, text);
    }
    std::vector<std::filesystem::path> directories{workspace};
    while (!directories.empty()) {
        auto directory = std::move(directories.back());
        directories.pop_back();
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (interrupted()) throw std::runtime_error("Document content changed");
            if (++entries > max_entries)
                throw std::runtime_error("Workspace has too many entries to prove a complete rename");
            if (entry.path().filename() == ".git") continue;
            if (entry.is_symlink()) {
                // A symlink can point outside the workspace or introduce a
                // cycle, so never follow unknown linked source trees.
                if (entry.path().extension() == ".cb" || entry.is_directory())
                    throw std::runtime_error("Linked workspace sources cannot be completely verified for rename");
                continue;
            }
            if (entry.is_directory()) { directories.push_back(entry.path()); continue; }
            if (!entry.is_regular_file() || entry.path().extension() != ".cb") continue;
            const auto path = frontend::SourceFileTable::canonicalize(entry.path());
            if (plan.inputs.contains(path) || scanned.contains(path)) continue;
            std::ifstream input(path, std::ios::binary);
            if (!input) throw std::runtime_error("Could not read an uncompiled workspace source");
            std::string text;
            char chunk[16384];
            while (input) {
                if (interrupted()) throw std::runtime_error("Document content changed");
                input.read(chunk, sizeof(chunk));
                const auto count = static_cast<usize>(input.gcount());
                if (count > max_bytes - bytes - text.size())
                    throw std::runtime_error("Uncompiled workspace sources exceed the rename verification limit");
                text.append(chunk, count);
            }
            if (input.bad()) throw std::runtime_error("Could not read an uncompiled workspace source");
            check(path, text);
        }
    }
}

}
