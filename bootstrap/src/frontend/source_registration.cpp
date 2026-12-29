#include "frontend/source_registration.hpp"
#include "frontend/visibility_cache.hpp"
#include "frontend/parser/parser.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <set>
#include <tuple>
#include <functional>

namespace frontend {

bool decode_source_path(const SourceFile& file, usize token_index, std::string& path) {
    const std::string_view spelling = file.tokens.identifier_table().find(file.tokens[token_index].text);
    const usize opening = spelling.find('"');
    if (opening == std::string_view::npos || spelling.size() <= opening + 1 || spelling.back() != '"') {
        return false;
    }

    for (usize index = opening + 1; index + 1 < spelling.size(); ++index) {
        char character = spelling[index];
        if (character == '\\') {
            if (++index + 1 >= spelling.size()) {
                return false;
            }
            switch (spelling[index]) {
            case '\\': character = '\\'; break;
            case '"': character = '"'; break;
            case 'n': character = '\n'; break;
            case 'r': character = '\r'; break;
            case 't': character = '\t'; break;
            default: return false;
            }
        }
        path.push_back(character);
    }
    return !path.empty();
}

bool file_import_string(const SourceFile& file, usize keyword, usize& literal, bool& exported, bool import) {
    const auto& tokens = file.tokens;
    exported = false;
    literal = keyword + 1;
    if (import && tokens[keyword].kind == Token::Kind::kw_export) {
        if (literal >= tokens.size() || tokens[literal].kind != Token::Kind::kw_import) {
            return false;
        }
        exported = true;
        ++literal;
    }
    return literal + 1 < tokens.size() && tokens[literal].kind == Token::Kind::string_literal &&
           tokens[literal + 1].kind == Token::Kind::punc_semicolon;
}

// Source registration runs before semantic analysis. Use the actual declaration
// tree to identify inherited export on import directives; do not infer scope
// from arbitrary braces (function, class and expression bodies are different).
static std::set<usize> inherited_export_imports(const SourceFile& file) {
    using K = Token::Kind;
    using R = syntax_kind;
    bool possible = false;
    const auto& tokens = file.tokens;
    for (usize i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].kind != K::kw_export) continue;
        const auto next = tokens[i + 1].kind;
        if (next == K::punc_lbrace || next == K::kw_namespace ||
            (next == K::kw_extern && i + 3 < tokens.size() && tokens[i + 2].kind == K::string_literal &&
             (tokens[i + 3].kind == K::punc_lbrace || tokens[i + 3].kind == K::kw_namespace))) {
            possible = true;
            break;
        }
    }
    std::set<usize> imports;
    if (!possible) return imports;
    auto parsed = parse_source(tokens);
    if (parsed.roots.empty()) return imports; // The normal parser reports the syntax error.
    struct Scope { syntax_node::ID declarations; bool exported; };
    std::vector<Scope> pending{{parsed.tree.children(parsed.roots.front()).front().id, false}};
    while (!pending.empty()) {
        auto scope = pending.back();
        pending.pop_back();
        for (auto entry : parsed.tree.children(scope.declarations)) {
            auto children = parsed.tree.children(entry.id);
            const bool explicit_export = children.front().is_token();
            const bool exported = explicit_export || scope.exported;
            auto id = children.at(explicit_export ? 1 : 0).id;
            if (parsed.tree.get(id).kind == R::extern_context) id = parsed.tree.children(id).at(2).id;
            const auto rule = parsed.tree.get(id).kind;
            auto declaration = parsed.tree.children(id);
            if (rule == R::declaration_block)
                pending.push_back({declaration.at(1).id, exported});
            else if (rule == R::namespace_declaration || rule == R::module_declaration)
                pending.push_back({declaration.at(rule == R::module_declaration && declaration.size() == 6 ? 4 : 3).id, exported});
            else if (rule == R::file_import && exported)
                imports.insert(parsed.tree.position(parsed.tree.get(id).begin).token_index);
        }
    }
    return imports;
}

static std::shared_ptr<const SourceFileTable::DirectiveSyntax> directive_syntax(SourceFileTable& sources,const SourceFile& file) {
    if(sources.lexical_caches)if(auto* cached=sources.lexical_caches->find(file.canonical_path))
        if(cached->final.matches(file.contents)&&cached->directives)return cached->directives;
    auto syntax=std::make_shared<SourceFileTable::DirectiveSyntax>();
    using K=Token::Kind;
    for(usize i=0;i<file.tokens.size();++i) {
        if(i%256==0)sources.check_cancelled();
        const auto kind=file.tokens[i].kind;
        if(kind==K::kw_include)syntax->includes.push_back(i);
        if(kind==K::kw_import||kind==K::kw_export)syntax->import_starts.push_back(i);
    }
    const auto inherited=inherited_export_imports(file);
    syntax->inherited_exports.assign(inherited.begin(),inherited.end());
    if(sources.lexical_caches&&!sources.cancellation.stop_requested()) {
        if(auto cached=sources.lexical_caches->take(file.canonical_path)) {
            if(cached->final.matches(file.contents))cached->directives=syntax;
            sources.lexical_caches->insert(file.canonical_path,std::move(*cached));
        }
    }
    return syntax;
}

std::vector<std::filesystem::path> source_path_candidates(const SourceFile& containing, std::string_view spelling,
                                                          std::span<const std::filesystem::path> source_paths) {
    const std::filesystem::path requested{std::u8string(
        reinterpret_cast<const char8_t*>(spelling.data()), spelling.size())};
    if (requested.is_absolute()) {
        return {requested};
    }

    std::vector<std::filesystem::path> result;
    result.push_back(containing.canonical_path.parent_path() / requested);
    for (const std::filesystem::path& directory : source_paths) result.push_back(directory / requested);
    return result;
}

std::filesystem::path existing_source_path(const SourceFile& containing, std::string_view spelling,
                                           std::span<const std::filesystem::path> source_paths) {
    for (const std::filesystem::path& candidate : source_path_candidates(containing, spelling, source_paths)) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(candidate, error) || error) {
            continue;
        }
        const auto canonical = std::filesystem::weakly_canonical(candidate, error);
        if (!error) {
            return canonical;
        }
    }
    return {};
}

// Resolve against the request snapshot rather than bypassing editor overlays.
static std::filesystem::path registered_source_path(const SourceFileTable& sources, const SourceFile& containing,
                                                      std::string_view spelling,
                                                      std::span<const std::filesystem::path> source_paths) {
    for (const auto& candidate : source_path_candidates(containing, spelling, source_paths)) {
        std::error_code error;
        auto absolute = std::filesystem::absolute(candidate, error);
        if (error) continue;
        auto canonical = std::filesystem::weakly_canonical(absolute, error);
        if (!error && sources.source_exists(canonical)) return canonical;
    }
    return {};
}

void add_missing_source_error(core::Diagnostics& diagnostics, const SourceFile& file, const Token& token, std::string_view path,
                              std::string_view operation) {
    core::Error error(core::ErrorCode::SemanticError, SourceSpan{token.offset, token.length, file.id},
                      std::string(operation) + " file was not found: " + std::string(path));
    error.add_note("paths are searched relative to this source file, then through the configured source paths");
    diagnostics.errors.push_back(std::move(error));
}

const SourceFile::ModuleDefinition* symbol_context(const SourceFile& file, usize offset) {
    const SourceFile::ModuleDefinition* result = nullptr;
    for (const auto& module : file.modules)
        if (module.offset < offset && offset < module.end &&
            (!result || module.offset > result->offset)) result = &module;
    return result;
}

// Discover symbol-context boundaries from the same token stream used by the
// parser. The parser subsequently validates the declaration grammar.
static std::shared_ptr<const SourceFileTable::ModuleSyntax> module_syntax(const SourceFile& file,SourceFileTable* sources) {
    if(sources&&sources->lexical_caches)if(auto* cached=sources->lexical_caches->find(file.canonical_path))
        if(cached->final.matches(file.contents)&&cached->modules)return cached->modules;
    auto syntax=std::make_shared<SourceFileTable::ModuleSyntax>();
    using K = Token::Kind;
    std::vector<std::pair<usize, usize>> modules;
    usize depth = 0;
    auto& definitions=syntax->definitions;
    const auto& tokens = file.tokens;
    const auto spelling = [&](usize i) { return std::string(tokens.identifier_table().find(tokens[i].text)); };
    for (usize i = 0; i < tokens.size(); ++i) {
        if(sources&&i%256==0)sources->check_cancelled();
        const auto kind = tokens[i].kind;
        if (kind == K::kw_module) {
            usize name = i + 1;
            if (name < tokens.size() && tokens[name].kind == K::kw_namespace) ++name;
            if (name + 1 < tokens.size() && tokens[name].kind == K::identifier && tokens[name + 1].kind == K::punc_lbrace) {
                auto full = spelling(name);
                if (!modules.empty()) {
                    auto& parent = definitions[modules.back().first];
                    full = parent.name + "::" + full;
                    parent.modules.push_back({full, tokens[i].offset, true});
                }
                definitions.push_back({full, tokens[i].offset});
                modules.emplace_back(definitions.size() - 1, ++depth);
                i = name + 1;
                continue;
            }
        }
        if (kind == K::punc_lbrace) { ++depth; continue; }
        if (kind == K::punc_rbrace) {
            if (!modules.empty() && modules.back().second == depth) {
                definitions[modules.back().first].end = tokens[i].offset;
                modules.pop_back();
            }
            if (depth) --depth;
            continue;
        }

    }
    for (const auto& open : modules) definitions[open.first].end = file.contents.size() + 1;
    if(sources&&sources->lexical_caches&&!sources->cancellation.stop_requested()) {
        if(auto cached=sources->lexical_caches->take(file.canonical_path)) {
            if(cached->final.matches(file.contents))cached->modules=syntax;
            sources->lexical_caches->insert(file.canonical_path,std::move(*cached));
        }
    }
    return syntax;
}

void restore_module_contexts(SourceFile& file,SourceFileTable* sources) {
    file.modules=module_syntax(file,sources)->definitions;
    auto imports = std::move(file.imports);
    auto module_imports = std::move(file.module_imports);
    file.imports.clear();
    file.module_imports.clear();
    for (auto& edge : imports) {
        if (auto* context = symbol_context(file, edge.offset)) {
            file.modules[context - file.modules.data()].imports.push_back(std::move(edge));
        } else file.imports.push_back(std::move(edge));
    }
    for (auto& edge : module_imports) {
        if (auto* context = symbol_context(file, edge.offset)) {
            file.modules[context - file.modules.data()].modules.push_back(std::move(edge));
        } else file.module_imports.push_back(std::move(edge));
    }
}


namespace {
struct ModuleLookup {
    const SourceFileTable& sources;
    std::vector<SourceFile::ID> files;
    std::set<usize> file_contexts;
    std::set<const SourceFile::ModuleDefinition*> contexts;
    std::set<std::pair<std::string, std::string>> modules;

    void add(SourceFile::ID id) {
        if (std::find(files.begin(), files.end(), id) == files.end()) files.push_back(id);
    }
    void file(SourceFile::ID id) {
        if (!file_contexts.insert(id.index()).second) return;
        add(id);
        const auto& src = sources.get(id);
        for (const auto& edge : src.imports) if (edge.exported) file(edge.target);
        for (const auto& edge : src.module_imports) if (edge.exported) module(edge.name, src.library_owner);
    }
    void context(const SourceFile& src, const SourceFile::ModuleDefinition& definition) {
        if (!contexts.insert(&definition).second) return;
        add(src.id);
        for (const auto& edge : definition.imports) file(edge.target);
        for (const auto& edge : definition.modules) module(edge.name, src.library_owner);
    }
    void module(std::string_view name, const std::string& owner = {}) {
        if (!modules.emplace(owner, name).second) return;
        const SourceFileTable::ModuleMap* map = &sources.library_modules;
        if (!owner.empty()) {
            auto scope = sources.library_scopes.find(owner);
            if (scope == sources.library_scopes.end()) return;
            map = &scope->second;
        }
        auto found = map->find(std::string(name));
        const SourceFile* declaring = nullptr;
        const SourceFile::ModuleDefinition* definition = nullptr;
        usize count = found == map->end() ? 0 : found->second.size();
        if (owner.empty()) {
            for (const auto& src : sources.all()) if (src->library_owner.empty())
                for (const auto& candidate : src->modules) if (candidate.name == name) {
                    declaring = src.get(); definition = &candidate; ++count;
                }
        }
        if (count != 1) return;
        if (definition) { context(*declaring, *definition); return; }
        // Rich interfaces retain context owners in their member list. Legacy
        // descriptors have only file members and retain their old semantics.
        const auto& members = found->second.front();
        for (auto id : members) {
            const auto& src = sources.get(id);
            for (const auto& candidate : src.modules) if (candidate.name == name) {
                context(src, candidate);
                return;
            }
        }
        for (auto id : members) file(id);
    }
    bool exposes(SourceSpan declaration, bool exported) const {
        const auto* context = symbol_context(sources.get(declaration.file), declaration.offset);
        return context ? contexts.contains(context) : exported && file_contexts.contains(declaration.file.index());
    }
};
usize module_count(const SourceFileTable& sources, std::string_view name, const std::string& owner) {
    if (!owner.empty()) {
        auto scope = sources.library_scopes.find(owner); if (scope == sources.library_scopes.end())return 0;
        auto found = scope->second.find(std::string(name)); return found == scope->second.end() ? 0:found->second.size();
    }
    auto found = sources.library_modules.find(std::string(name));
    usize count = found == sources.library_modules.end() ? 0:found->second.size();
    for (const auto& src:sources.all())if (src->library_owner.empty())for (const auto& module:src->modules)if (module.name == name)++count;
    return count;
}
}
std::vector<SourceFile::ID> module_source_files(const SourceFileTable& sources, std::string_view name) {
    ModuleLookup lookup{sources}; lookup.module(name); return std::move(lookup.files);
}
std::vector<std::string> import_suggestions(const SourceFileTable& sources, SourceSpan use, SourceSpan declaration, bool exported) {
    if (!sources.contains(use.file) || !sources.contains(declaration.file)) return {};
    const auto& file = sources.get(use.file);
    std::set<std::string> names;
    if (file.library_owner.empty()) {
        for (const auto& [name, members] : sources.library_modules) names.insert(name);
        for (const auto& source : sources.all())
            for (const auto& module : source->modules) names.insert(module.name);
    } else if (auto scope = sources.library_scopes.find(file.library_owner); scope != sources.library_scopes.end()) {
        for (const auto& [name, members] : scope->second) names.insert(name);
    }
    std::vector<std::pair<usize, std::string>> candidates;
    for (const auto& name : names) {
        ModuleLookup lookup{sources};
        lookup.module(name, file.library_owner);
        if (lookup.exposes(declaration, exported))
            candidates.emplace_back(lookup.files.size(), "import <" + name + ">;");
    }
    std::sort(candidates.begin(), candidates.end());
    std::vector<std::string> result;
    for (const auto& [size, directive] : candidates) {
        result.push_back(directive);
        if (result.size() == 3) break;
    }
    if (result.empty() && exported && declaration.file != use.file && !sources.get(declaration.file).imported_library_source &&
        !symbol_context(sources.get(declaration.file), declaration.offset)) {
        auto path = sources.get(declaration.file).canonical_path.lexically_relative(file.canonical_path.parent_path());
        auto spelling = source_path_to_utf8(path);
        std::replace(spelling.begin(), spelling.end(), '\\', '/');
        if (!spelling.empty() && spelling.find('"') == std::string::npos)
            result.push_back("import \"" + spelling + "\";");
    }
    return result;
}
static ModuleLookup lookup_at(const SourceFileTable& sources, SourceSpan use) {
    ModuleLookup lookup{sources};
    const auto& file = sources.get(use.file);
    if (const auto* context = symbol_context(file, use.offset)) {
        for (const auto& edge : context->imports)
            if (edge.offset <= use.offset) lookup.file(edge.target);
        for (const auto& edge : context->modules)
            if (edge.offset <= use.offset) lookup.module(edge.name, file.library_owner);
    } else {
        for (const auto& edge : file.imports)
            if (edge.offset <= use.offset) lookup.file(edge.target);
        for (const auto& edge : file.module_imports)
            if (edge.offset <= use.offset) lookup.module(edge.name, file.library_owner);
    }
    return lookup;
}

bool declaration_visible_at(const SourceFileTable& sources, SourceSpan declaration, bool exported,
                            SourceSpan use, bool allow_forward) {
    if (!sources.contains(declaration.file) || !sources.contains(use.file)) return false;
    if (declaration.file == use.file &&
        symbol_context(sources.get(use.file), declaration.offset) == symbol_context(sources.get(use.file), use.offset))
        return allow_forward || declaration.offset <= use.offset;
    return lookup_at(sources, use).exposes(declaration, exported);
}

struct VisibilityCache::Impl {
    explicit Impl(const SourceFileTable& sources) : sources(sources) {}
    const SourceFileTable& sources;
    struct Closure {
        std::set<usize> files;
        std::set<const SourceFile::ModuleDefinition*> contexts;
    };
    // Use file + module ordinal, not a module spelling; different lexical
    // contexts can import different declarations through the same module name.
    using Key = std::tuple<usize, usize, usize>;
    std::map<Key, Closure> closures;
    // Bound closure storage even for many files with very broad imports.
    // An entry costs one node plus each stored file/context membership.
    static constexpr usize membership_budget = 1'048'576;
    usize memberships{};
};

VisibilityCache::VisibilityCache(const SourceFileTable& sources) : impl(std::make_unique<Impl>(sources)) {}
VisibilityCache::~VisibilityCache() = default;

bool VisibilityCache::visible_at(SourceSpan declaration, bool exported, SourceSpan use, bool allow_forward) const {
    const auto& sources = impl->sources;
    if (!sources.contains(declaration.file) || !sources.contains(use.file)) return false;
    const auto& file = sources.get(use.file);
    const auto* use_context = symbol_context(file, use.offset);
    const auto* declaration_context = symbol_context(sources.get(declaration.file), declaration.offset);
    if (declaration.file == use.file && declaration_context == use_context)
        return allow_forward || declaration.offset <= use.offset;

    // Equal greatest visible edge offsets imply exactly the same set of
    // admitted edges, including ties and unsorted edge vectors. No closure
    // is needed before the first edge, so entry count is bounded by the
    // number of actual import edges across all file/module contexts.
    std::optional<usize> frontier;
    const auto consider = [&](const auto& edges) {
        for (const auto& edge : edges)
            if (edge.offset <= use.offset && (!frontier || edge.offset > *frontier))
                frontier = edge.offset;
    };
    consider(use_context ? use_context->imports : file.imports);
    consider(use_context ? use_context->modules : file.module_imports);
    if (!frontier) return false;

    const usize context_index = use_context ? static_cast<usize>(use_context - file.modules.data()) : file.modules.size();
    const Impl::Key key{use.file.index(), context_index, *frontier};
    auto found = impl->closures.find(key);
    if (found == impl->closures.end()) {
        auto lookup = lookup_at(sources, use);
        const auto cost = 1 + lookup.file_contexts.size() + lookup.contexts.size();
        if (cost > Impl::membership_budget - impl->memberships)
            return lookup.exposes(declaration, exported);
        impl->memberships += cost;
        found = impl->closures.emplace(key, Impl::Closure{
            std::move(lookup.file_contexts), std::move(lookup.contexts)}).first;
    }
    const auto& closure = found->second;
    return declaration_context ? closure.contexts.contains(declaration_context)
        : exported && closure.files.contains(declaration.file.index());
}

std::vector<bool> declarations_visible_at(const SourceFileTable& sources, std::span<const VisibilityCandidate> candidates, SourceSpan use) {
    std::vector<bool> result(candidates.size(), false);
    if (!sources.contains(use.file)) return result;
    auto lookup = lookup_at(sources, use);
    auto* context = symbol_context(sources.get(use.file), use.offset);
    for (usize i = 0; i < candidates.size(); ++i) {
        const auto& candidate = candidates[i];
        if (!sources.contains(candidate.declaration.file)) continue;
        if (candidate.declaration.file == use.file && symbol_context(sources.get(use.file), candidate.declaration.offset) == context)
            result[i] = candidate.allow_forward || candidate.declaration.offset <= use.offset;
        else result[i] = lookup.exposes(candidate.declaration, candidate.exported);
    }
    return result;
}

bool module_exposes(const SourceFileTable& sources, std::string_view name, SourceSpan declaration, bool exported) {
    if (!sources.contains(declaration.file)) return false;
    ModuleLookup lookup{sources};
    lookup.module(name);
    return lookup.exposes(declaration, exported);
}

SourceFile::EditorLocation module_declaration_location(const SourceFile& file,
    const SourceFile::ModuleDefinition& module) {
    auto token = std::lower_bound(file.tokens.begin(), file.tokens.end(), module.offset,
        [](const Token& token, usize offset) { return token.offset < offset; });
    if (token == file.tokens.end() || token->kind != Token::Kind::kw_module ||
        ++token == file.tokens.end()) return {};
    if (token != file.tokens.end() && token->kind == Token::Kind::kw_namespace) ++token;
    if (token == file.tokens.end() || token->kind != Token::Kind::identifier) return {};
    return {file.navigation_path(), token->offset, token->length};
}

std::optional<SourceFile::EditorLocation> directive_destination(const SourceFileTable& sources,
    const SourceFile& file, const SourceFile::Directive& directive) {
    using Kind = SourceFile::Directive::Kind;
    if (directive.kind == Kind::file) {
        if (!directive.destination.path.empty()) return directive.destination;
        return {};
    }
    if (directive.kind == Kind::library) {
        auto found = sources.library_navigation_paths.find(directive.name);
        if (found != sources.library_navigation_paths.end()) return SourceFile::EditorLocation {found->second};
        return {};
    }
    if (module_count(sources, directive.name, file.library_owner) != 1) return {};
    const auto* locations = &sources.library_module_locations;
    if (file.library_owner.empty()) {
        for (const auto& source : sources.all()) {
            if (!source->library_owner.empty()) continue;
            for (const auto& module : source->modules) {
                if (module.name == directive.name) {
                    auto location = module_declaration_location(*source, module);
                    if (!location.path.empty()) return location;
                    return {};
                }
            }
        }
    } else {
        const auto scope = sources.library_scope_locations.find(file.library_owner);
        if (scope == sources.library_scope_locations.end()) return {};
        locations = &scope->second;
    }
    const auto found = locations->find(directive.name);
    if (found != locations->end() && found->second.size() == 1 && !found->second.front().path.empty())
        return found->second.front();
    return {};
}

void validate_module_imports(const SourceFileTable& sources, core::Diagnostics& diagnostics) {
    for (const auto& src:sources.all()) {
        auto check = [&](const SourceFile::ModuleImport& edge) {
            const auto count = module_count(sources, edge.name, src->library_owner);
            if (count != 1)diagnostics.errors.emplace_back(core::ErrorCode::SemanticError,
                SourceSpan{edge.offset, 0, src->id}, count ? "ambiguous module: "+edge.name:"unregistered module: "+edge.name);
        };
        for (const auto& edge:src->module_imports)check(edge);
        for (const auto& definition:src->modules)for (const auto& edge:definition.modules)check(edge);
    }
}

void register_source_closure(SourceFileTable& sources, SourceFile::ID entry, std::span<const std::filesystem::path> source_paths,
                             core::Diagnostics& diagnostics) {
    if (!sources.contains(entry)) {
        return;
    }

    using Kind = SourceFile::Directive::Kind;
    const auto record = [&](SourceFile& file, Kind kind, usize first, usize last,
                            std::string name = {}, SourceFile::EditorLocation destination = {}) {
        if (!sources.collect_semantic) return;
        const auto offset = file.tokens[first].offset;
        const auto& end = file.tokens[last];
        file.directives.push_back({kind, offset, end.offset + end.length - offset,
                                   std::move(name), std::move(destination)});
    };
    // Registration is an idempotent graph walk: adding a file already in the
    // table does not enqueue a second copy, so include cycles terminate.
    for (usize file_index = 0; file_index < sources.size(); ++file_index) {
        const SourceFile::ID file_id{static_cast<u32>(file_index + 1)};
        SourceFile& file = sources.get(file_id);
        file.directives.clear();
        const auto syntax=directive_syntax(sources,file);
        usize skip=0;
        for (usize index:syntax->includes) {
            sources.check_cancelled();
            if(index<skip)continue;

            const usize literal_index = index + 1;
            if (literal_index + 1 < file.tokens.size() && file.tokens[literal_index].kind == Token::Kind::string_literal &&
                file.tokens[literal_index + 1].kind == Token::Kind::punc_semicolon) {
                std::string path;
                if (!decode_source_path(file, literal_index, path)) {
                    diagnostics.errors.emplace_back(core::ErrorCode::SemanticError,
                        SourceSpan{file.tokens[literal_index].offset, file.tokens[literal_index].length, file.id},
                        "include path is not a supported ordinary string literal");
                    continue;
                }
                const std::filesystem::path resolved = registered_source_path(sources, file, path, source_paths);
                if (resolved.empty()) {
                    add_missing_source_error(diagnostics, file, file.tokens[literal_index], path, "included");
                    continue;
                }
                if (resolved.extension() != ".cb"&&!sources.has_foreign_frontend(resolved)) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{file.tokens[literal_index].offset, file.tokens[literal_index].length, file.id}, "no frontend configured for "+resolved.extension().string() + " files"); continue; }
                try {
                    const auto included = sources.load(resolved);
                    record(file, Kind::file, index, literal_index + 1, {},
                           {sources.get(included).canonical_path});
                } catch (const std::filesystem::filesystem_error&) {
                    add_missing_source_error(diagnostics, file, file.tokens[literal_index], path, "included");
                }
                skip = literal_index + 2;
                continue;
            }

            if (literal_index + 3 < file.tokens.size() && file.tokens[literal_index].kind == Token::Kind::punc_lchevron &&
                file.tokens[literal_index + 1].kind == Token::Kind::identifier && file.tokens[literal_index + 2].kind == Token::Kind::punc_rchevron &&
                file.tokens[literal_index + 3].kind == Token::Kind::punc_semicolon) {
                const std::string name{sources.identifier_table().find(file.tokens[literal_index + 1].text)};
                sources.add_library_dependency(name);
                record(file, Kind::library, index, literal_index + 3, name);
                skip = literal_index + 4;
            }
        }
    }

    // File imports are checked only after the registration closure is complete.
    for (usize file_index = 0; file_index < sources.size(); ++file_index) {
        const SourceFile::ID file_id{static_cast<u32>(file_index + 1)};
        SourceFile& file = sources.get(file_id);
        // Re-running discovery after adding a source provider is idempotent.
        file.imports.clear(); file.module_imports.clear(); file.modules.clear();
        const auto syntax=directive_syntax(sources,file);
        const auto inherited=[&](usize index){return std::binary_search(syntax->inherited_exports.begin(),syntax->inherited_exports.end(),index);};
        usize skip=0;
        for (usize index:syntax->import_starts) {
            sources.check_cancelled();
            if(index<skip)continue;
            usize literal_index{};
            bool exported{};
            if (!file_import_string(file, index, literal_index, exported, true)) {
                usize import_index = index;
                if (file.tokens[index].kind == Token::Kind::kw_export && index + 1 < file.tokens.size() &&
                    file.tokens[index + 1].kind == Token::Kind::kw_import) {
                    import_index = index + 1;
                }
                if (import_index + 3 < file.tokens.size() && file.tokens[import_index].kind == Token::Kind::kw_import &&
                    file.tokens[import_index + 1].kind == Token::Kind::punc_lchevron &&
                    file.tokens[import_index + 2].kind == Token::Kind::identifier) {
                    usize end = import_index + 3;
                    std::string name{sources.identifier_table().find(file.tokens[import_index + 2].text)};
                    while (end + 1<file.tokens.size() && file.tokens[end].kind == Token::Kind::punc_coloncolon && file.tokens[end + 1].kind == Token::Kind::identifier) {
                        name += "::"; name += sources.identifier_table().find(file.tokens[end + 1].text); end += 2;
                    }
                    if (end + 1<file.tokens.size() && file.tokens[end].kind == Token::Kind::punc_rchevron && file.tokens[end + 1].kind == Token::Kind::punc_semicolon) {
                        auto& imports = file.module_imports;
                        record(file, Kind::module, index, end + 1, name);
                        imports.push_back({std::move(name), file.tokens[index].offset, import_index != index || inherited(index)});
                        skip = end + 2;
                    }
                }
                continue;
            }

            std::string path;
            if (!decode_source_path(file, literal_index, path)) {
                diagnostics.errors.emplace_back(core::ErrorCode::SemanticError,
                    SourceSpan{file.tokens[literal_index].offset, file.tokens[literal_index].length, file.id},
                    "import path is not a supported ordinary string literal");
                continue;
            }
            const std::filesystem::path resolved = registered_source_path(sources, file, path, source_paths);
            const auto imported = resolved.empty() ? std::optional<SourceFile::ID>{} : sources.find(resolved);
            if (!imported) {
                if (!resolved.empty() && sources.has_interface_generator(resolved)) {
                    diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature,
                        SourceSpan{file.tokens[literal_index].offset, file.tokens[literal_index].length, file.id},
                        "external interface requires a corresponding include");
                    continue;
                }
                add_missing_source_error(diagnostics, file, file.tokens[literal_index], path, "imported");
                continue;
            }
            if (sources.get(*imported).foreign_source && !sources.has_interface_generator(resolved)) { diagnostics.errors.emplace_back(core::ErrorCode::UnsupportedFeature, SourceSpan{file.tokens[literal_index].offset, file.tokens[literal_index].length, file.id}, "foreign source provides no Cinnabar declarations; use an extern C binding"); continue; }
            auto& imports = file.imports;
            imports.push_back(SourceFile::Import{*imported, file.tokens[index].offset, exported || inherited(index)});
            record(file, Kind::file, index, literal_index + 1, {}, {sources.get(*imported).canonical_path});
            skip = literal_index + 2;
        }
        restore_module_contexts(file,&sources);
    }
}

} // namespace frontend
