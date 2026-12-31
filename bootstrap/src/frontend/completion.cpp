#include "frontend/completion.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"

#include <cctype>
#include <functional>
#include <tuple>

namespace frontend {
using K = Token::Kind;
static std::string tail(std::string_view name) {
    auto at = name.rfind("::"); return std::string(at == name.npos ? name : name.substr(at + 2));
}
static std::string parent(std::string_view name) {
    auto at = name.rfind("::"); return at == name.npos ? "" : std::string(name.substr(0, at + 2));
}
static bool word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 128; }
static bool type_kind(int kind) { return kind == 7 || kind == 8 || kind == 13 || kind == 25; }
static const std::string_view builtins[] = {"bool","char","wchar","dchar","i08","i16","i32","i64","i128","u08","u16","u32","u64","u128","usize","ptrdiff","f32","f64","void","auto"};
static bool builtin(std::string_view text) { return std::find(std::begin(builtins), std::end(builtins), text) != std::end(builtins); }

CompletionIndex::CompletionIndex(std::shared_ptr<const IdentifierTable> ids,
    std::shared_ptr<const SourceFileTable> source, const ast::ast_context& c)
    : identifiers(std::move(ids)), sources(std::move(source)) {
    const auto name = [&](auto id) { return id ? std::string(identifiers->find(id)) : std::string{}; };
    std::function<std::string(ast::Type::ID)> format = [&](auto id) -> std::string {
        if (!id) return "?";
        switch (c.types.get(id).kind) {
        case ast::TypeKind::Builtin: return std::string(token_name(c.types.builtin(id).kind)).substr(3);
        case ast::TypeKind::Dependent: {
            const auto& t = c.type_syntax.get(c.types.dependent(id).syntax);
            if (t.kind == ast::TypeSyntax::Kind::Function && !t.template_arguments.empty()) {
                std::string text = t.function_abi.empty() ? "fn(" : "extern " + t.function_abi + " fn(";
                for (usize i = 1; i < t.template_arguments.size(); ++i) {
                    if (i > 1) text += ", ";
                    text += format(t.template_arguments[i]);
                }
                text += ") -> " + format(t.template_arguments.front());
                if (t.pointer_depth) text = "(" + text + ")" + std::string(t.pointer_depth, '*');
                return text;
            }
            auto text = name(t.name);
            if (text.empty() && t.builtin != K::none) text = std::string(token_name(t.builtin)).substr(3);
            if (!t.template_arguments.empty()) {
                text += "<";
                for (auto arg : t.template_arguments) { if (text.back() != '<') text += ", "; text += format(arg); }
                text += ">";
            }
            if (t.qualifier==K::kw_mut) text="mut "+text;
            else if (t.qualifier==K::kw_const) text="const "+text;
            for (u32 i=0;i<t.pointer_depth;++i) {
                if (i<64 && (t.mutable_pointer_components&(u64{1}<<i))) text+=" mut";
                else if (i<64 && (t.const_pointer_components&(u64{1}<<i))) text+=" const";
                if (i+1==t.pointer_depth && t.reference_kind==K::punc_ampersand) text+="&";
                else if (i+1==t.pointer_depth && t.reference_kind==K::punc_dollar) text+="$";
                else text+="*";
            }
            return text.empty() ? "?" : text;
        }
        case ast::TypeKind::Function: {
            const auto& fn = c.types.function(id);
            std::string text = "fn(";
            for (auto arg : fn.parameters) { if (text.back() != '(') text += ", "; text += format(arg); }
            return text + ") -> " + format(fn.result);
        }
        default: return "?";
        }
    };
    auto add = [&](std::string n, std::string detail, int kind, SourceSpan span, bool exported, bool forward = false) -> Symbol& {
        symbols.push_back({std::move(n), std::move(detail), {}, {}, kind, span, span, exported, forward});
        return symbols.back();
    };
    std::unordered_map<ast::decl::Class::ID, const ast::decl::Class*, ast::decl::Class::ID::Hash> classes;
    for (const auto& cl : c.declarations.pool<ast::decl::Class>()) {
        classes.emplace(cl.id, &cl);
        if (cl.specialization) continue;
        auto n = name(cl.name); auto kind = cl.enum_base == K::none ? 7 : 13;
        add(n, std::string(kind == 7 ? "class " : "enum ") + n, kind, cl.span, cl.exported, true);
        if (cl.template_parameters) for (const auto& p : c.template_parameter_lists.at(cl.template_parameters.index()).parameters) {
            auto pn = name(p.name);
            auto t = p.kind == ast::TemplateParameterList::Parameter::Kind::Type ? "typename" : format(p.value_type);
            auto& param = add(pn, t + " " + pn, p.kind == ast::TemplateParameterList::Parameter::Kind::Type ? 25 : 6, p.span, false);
            param.type = t; param.local_begin = cl.span.offset; param.local_end = cl.span.offset + cl.span.length;
        }
        for (const auto& f : cl.fields) {
            auto t = format(f.type); auto& s = add(n + "::" + name(f.name), t + " " + n + "::" + name(f.name), 5, f.span, cl.exported, true);
            s.type = t; s.owner = n; s.visibility = cl.span; s.instance = true; s.private_member = f.private_member;
        }
        for (const auto& [en, value] : cl.enumerators) {
            const auto separator = n.rfind("::");
            const auto prefix = cl.unscoped_enum
                ? (separator == std::string::npos ? std::string{} : n.substr(0, separator + 2))
                : n + "::";
            const auto full = prefix + name(en);
            auto& s = add(full, full + " = " + value, 20, cl.span, cl.exported, true);
            if (!cl.unscoped_enum) s.owner = n;
            s.type = n;
        }
    }
    for (const auto& a : c.type_aliases) {
        auto n = name(a.name), t = format(a.target);
        add(n, "using " + n + " = " + t, 25, a.span, a.exported).type = t;
    }
    for (const auto& a : c.concepts) add(name(a.name), "concept " + name(a.name), 8, a.span, a.exported);
    for (const auto& g : c.globals) {
        if (!c.declarations.contains(g.declaration)) continue;
        const auto& v = c.declarations.get<ast::decl::Variable>(g.declaration);
        auto n = name(g.name), t = format(v.type);
        auto& s = add(n, t + " " + n, 6, g.declaration.span, g.exported, true);
        s.type = t; s.owner = name(g.owner); s.private_member = g.private_member;
        if (!s.owner.empty()) for (const auto& [id, cl] : classes) if (name(cl->name) == s.owner) {
            s.visibility = cl->span; s.exported = cl->exported; break;
        }
    }
    const auto rename_declaration = [&](SourceSpan span, IdentifierTable::Symbol symbol,
        core::SemanticKind kind, SourceSpan scope = {}) {
        const auto token = sources->declaration_name(span, symbol, kind);
        if (!token.file || !sources->contains(token.file)) return;
        const auto& file = sources->get(token.file);
        if (file.foreign_source || file.interface_only || file.imported_library_source) return;
        rename_declarations[file.canonical_path].emplace(token.offset, RenameDeclaration{
            token.offset, token.length, scope.offset, scope.offset + scope.length, static_cast<bool>(scope.file)});
    };
    std::unordered_map<IdentifierTable::Symbol, usize, IdentifierTable::Symbol::Hash> function_counts;
    for (const auto& f : c.declarations.pool<ast::decl::Function>())
        if (f.kind == ast::decl::Function::Kind::Ordinary && !f.owner_class) ++function_counts[f.name];

    auto local = [&](std::string n, std::string t, SourceSpan span, SourceSpan lifetime, int kind = 6) {
        if (n.empty()) return;
        auto& s = add(n, t + " " + n, kind, span, false);
        s.type = t; s.local_begin = lifetime.offset; s.local_end = lifetime.offset + lifetime.length;
    };
    for (const auto& f : c.declarations.pool<ast::decl::Function>()) {
        if (c.statements.contains(f.body) && f.body.kind == ast::StatementStorage::kind<ast::stmt::Block>() &&
            sources->contains(f.body.span.file)) {
            const auto& file = sources->get(f.body.span.file);
            if (!file.foreign_source && !file.imported_library_source && !file.interface_only) {
                // Syntax spans run to the next parser token, potentially
                // including a trailing comment. Normalize to the actual
                // opening and closing tokens of this AST block.
                const auto token_at = [&](usize offset) {
                    return std::lower_bound(file.tokens.begin(), file.tokens.end(), offset,
                        [](const Token& token, usize value) { return token.offset < value; });
                };
                const auto first = token_at(f.body.span.offset);
                const auto after = token_at(f.body.span.offset + f.body.span.length);
                if (first != file.tokens.end() && first < after && first->kind == K::punc_lbrace &&
                    first->offset == f.body.span.offset && std::prev(after)->kind == K::punc_rbrace) {
                    const auto& last = *std::prev(after);
                    implementation_bodies[file.canonical_path].emplace(first->offset, last.offset + last.length);
                }
            }
        }
        const bool concrete_body = c.statements.contains(f.body) && !f.external &&
            (!f.template_parameters || c.template_parameter_lists.at(f.template_parameters.index()).parameters.empty()) &&
            f.specialization_arguments.empty() && !f.implicit_constructor;
        const bool eligible_locals = concrete_body && !f.owner_class &&
            f.kind == ast::decl::Function::Kind::Ordinary;
        if (eligible_locals && !f.native_extern && f.function_abi.empty() && !f.forward_declaration &&
            function_counts[f.name] == 1 && name(f.name) != "main")
            rename_declaration(f.span, f.name, core::SemanticKind::function);
        auto n = name(f.name);
        auto owner = classes.find(f.owner_class);
        auto owner_name = owner == classes.end() ? "" : name(owner->second->name);
        if (!owner_name.empty() && !n.starts_with(owner_name + "::")) n = owner_name + "::" + tail(n);
        std::string signature;
        if (f.template_parameters) {
            const auto& params = c.template_parameter_lists.at(f.template_parameters.index()).parameters;
            if (!params.empty()) {
                signature = "template<";
                for (const auto& p : params) {
                    if (signature.back() != '<') signature += ", ";
                    signature += (p.kind == ast::TemplateParameterList::Parameter::Kind::Type ? "typename" : format(p.value_type)) + std::string(" ") + name(p.name);
                    if (p.pack) signature += "...";
                }
                signature += "> ";
            }
        }
        signature += "fn " + n + "(";
        const bool explicit_receiver = f.has_receiver && f.kind != ast::decl::Function::Kind::Constructor && f.kind != ast::decl::Function::Kind::Destructor;
        if (explicit_receiver) signature += f.receiver_mutable ? "mut this" : "this";
        if (f.parameters) {
            const auto& p = c.parameter_lists.at(f.parameters.index());
            for (usize i = 0; i < p.types.size(); ++i) {
                if (i || explicit_receiver) signature += ", ";
                auto t = format(p.types[i]); auto pn = i < p.names.size() ? name(p.names[i]) : "";
                signature += t + (pn.empty() ? "" : " " + pn);
                if (c.statements.contains(f.body)) {
                    auto span = f.span;
                    if (auto marked = sources->declaration_name(f.span, i < p.names.size() ? p.names[i] : IdentifierTable::Symbol{}, core::SemanticKind::parameter); marked.file) span = marked;
                    if (eligible_locals && i < p.names.size())
                        rename_declaration(span, p.names[i], core::SemanticKind::parameter, f.span);
                    local(pn, t, span, f.body.span);
                }
            }
        }
        signature += ")";
        if (f.return_type) {
            signature += " -> " + std::string(f.discardable ? "discard " : "") + format(f.return_type);
            for (usize i = 1; i < f.return_alternatives.size(); ++i) signature += " | " + format(f.return_alternatives[i]);
        }
        for (usize i = 0; i < f.failure_types.size(); ++i) signature += std::string(i ? " | " : " ! ") + format(f.failure_types[i]);
        if (f.kind == ast::decl::Function::Kind::Ordinary) {
            auto& s = add(n, signature, owner_name.empty() ? 3 : 2, f.span, f.exported, true);
            s.owner = owner_name; s.instance = f.has_receiver; s.private_member = f.private_member; s.type = format(f.return_type);
            if (owner != classes.end()) { s.visibility = owner->second->span; s.exported = owner->second->exported; }
        }
        if (f.template_parameters && c.statements.contains(f.body)) for (const auto& p : c.template_parameter_lists.at(f.template_parameters.index()).parameters)
            local(name(p.name), p.kind == ast::TemplateParameterList::Parameter::Kind::Type ? "typename" : format(p.value_type), p.span, f.span, p.kind == ast::TemplateParameterList::Parameter::Kind::Type ? 25 : 6);
        std::function<void(ast::Statement::ID, SourceSpan)> walk = [&](auto id, auto lifetime) {
            if (!c.statements.contains(id)) return;
            using namespace ast::stmt;
            if (id.kind == ast::StatementStorage::kind<Block>()) {
                for (auto child : c.statements.get<Block>(id).statements) walk(child, id.span);
            } else if (id.kind == ast::StatementStorage::kind<Declaration>()) {
                auto d = c.statements.get<Declaration>(id).declaration;
                if (d.kind == ast::DeclarationStorage::kind<ast::decl::Variable>() && c.declarations.contains(d)) {
                    const auto& v = c.declarations.get<ast::decl::Variable>(d);
                    if (eligible_locals) rename_declaration(d.span, v.name, core::SemanticKind::variable, f.span);
                    local(name(v.name), format(v.type), d.span, lifetime);
                }
            } else if (id.kind == ast::StatementStorage::kind<Conditional>()) {
                const auto& branch = c.statements.get<Conditional>(id);
                walk(branch.then_branch, branch.then_branch.span); walk(branch.else_branch, branch.else_branch.span);
            } else if (id.kind == ast::StatementStorage::kind<For>()) {
                const auto& loop = c.statements.get<For>(id);
                if (eligible_locals) rename_declaration(id.span, loop.variable_name, core::SemanticKind::variable, f.span);
                local(name(loop.variable_name), format(loop.variable_type), id.span, id.span); walk(loop.body, loop.body.span);
            } else if (id.kind == ast::StatementStorage::kind<While>()) {
                auto body = c.statements.get<While>(id).body; walk(body, body.span);
            }
        };
        walk(f.body, f.body.span);
    }
    // Lowering records actual class destinations for inferred locals and fields.
    // Prefer those to an unresolved AST "auto" type when available.
    for (auto& s : symbols) {
        if ((s.kind != 5 && s.kind != 6) || !sources->contains(s.span.file) ||
            (!s.type.empty() && s.type != "?" && s.type != "auto")) continue;
        const auto& file = sources->get(s.span.file);
        auto it = file.semantic.lower_bound(s.span.offset);
        for (; it != file.semantic.end() && it->first < s.span.offset + s.span.length; ++it) {
            const auto& mark = it->second;
            if (!mark.declaration || mark.conflicting_type || !mark.type_definition.file ||
                file.contents.substr(it->first, mark.length) != tail(s.name)) continue;
            for (const auto& [id, cl] : classes) if (cl->span.file == mark.type_definition.file &&
                cl->span.offset <= mark.type_definition.offset && mark.type_definition.offset < cl->span.offset + cl->span.length) {
                s.type = name(cl->name); s.detail = s.type + " " + s.name; break;
            }
        }
    }
    for (const auto& file : sources->all()) if (!file->foreign_source) recover(*file);
}

std::optional<CompletionIndex::RenameDeclaration> CompletionIndex::rename_declaration(
    const std::filesystem::path& path, usize offset) const {
    auto file = rename_declarations.find(path);
    if (file == rename_declarations.end()) return {};
    auto mark = file->second.find(offset);
    if (mark == file->second.end()) return {};
    return mark->second;
}

bool CompletionIndex::contains_identifier(std::string_view spelling) const {
    // Includes external/project-contract declarations not directly editable,
    // as well as compiler-generated declarations whose raw source spelling
    // may not contain the identifier. A conservative collision check.
    for (const auto& file : sources->all())
        for (const auto& token : file->tokens)
            if (token.kind == Token::Kind::identifier && identifiers->find(token.text) == spelling)
                return true;
    for (const auto& symbol : symbols)
        if (tail(symbol.name) == spelling) return true;
    return false;
}

bool CompletionIndex::implementation_body(const std::filesystem::path& path, usize begin, usize end) const {
    auto file = implementation_bodies.find(path);
    return file != implementation_bodies.end() && file->second.contains({begin, end});
}

const SourceFile* CompletionIndex::file_at(const std::filesystem::path& path) const {
    if (auto id = sources->find(path)) return &sources->get(*id);
    const SourceFile* match = nullptr;
    for (const auto& f : sources->all()) if (f->navigation_path() == path) { if (match) return nullptr; match = f.get(); }
    return match;
}
CompletionIndex::Scope CompletionIndex::scope_at(SourceFile::ID file, usize offset) const {
    Scope result{file, 0, sources->get(file).contents.size() + 1, std::string{}};
    for (const auto& s : scopes) if (s.file == file && s.begin <= offset && offset < s.end && s.begin >= result.begin) result = s;
    return result;
}
// Token-based recovery is intentionally editor-only. Never pass guessed declarations
// to compilation. Balanced lexical regions survive a missing expression or closing brace.
void CompletionIndex::recover(const SourceFile& file) {
    const auto& ts = file.tokens;
    auto spell = [&](usize i) { return std::string(file.contents.substr(ts[i].offset, ts[i].length)); };
    // A conservative type spelling reader for broken declarations. It handles
    // qualified names, explicit template arguments and pointer/reference suffixes.
    auto read_type = [&](usize& j, usize limit) {
        std::string type;
        if (j >= limit || (ts[j].kind != K::identifier && !builtin(spell(j)))) return type;
        type = spell(j++);
        for (;;) {
            if (j+1 < limit && ts[j].kind == K::punc_coloncolon && ts[j+1].kind == K::identifier) {
                type += "::" + spell(j+1); j += 2; continue;
            }
            if (j < limit && ts[j].kind == K::punc_lchevron) {
                int depth = 0;
                do {
                    if (ts[j].kind == K::punc_lchevron) ++depth;
                    if (ts[j].kind == K::punc_rchevron) --depth;
                    if (ts[j].kind == K::punc_rchevron_rchevron) depth -= 2;
                    type += spell(j++);
                } while (j < limit && depth > 0);
                if (depth != 0) return std::string{};
                continue;
            }
            break;
        }
        while (j < limit && (ts[j].kind == K::punc_star || ts[j].kind == K::punc_ampersand || ts[j].kind == K::punc_ampersandampersand)) type += spell(j++);
        return type;
    };
    struct Frame { Scope scope; usize boundary{}; bool private_member{}, inside_module{}; };
    std::vector<Frame> stack{{{file.id, 0, file.contents.size() + 1, std::string{}}, 0}};
    std::vector<usize> ends(ts.size(), file.contents.size() + 1), braces;
    for (usize i = 0; i < ts.size(); ++i) {
        if (ts[i].kind == K::punc_lbrace) braces.push_back(i);
        if (ts[i].kind == K::punc_rbrace && !braces.empty()) { ends[braces.back()] = ts[i].offset; braces.pop_back(); }
    }
    auto fallback = [&](std::string n, std::string detail, std::string type, int kind, usize token, const Frame& frame, bool exported, bool forward, bool instance = false) {
        if ((file.completion_parsed && kind != 8) || file.interface_only || n.empty()) return;
        SourceSpan span{ts[token].offset, ts[token].length, file.id};
        for (const auto& s : symbols) if (s.name == n && s.span.file == file.id && s.span.offset <= span.offset && span.offset < s.span.offset + s.span.length) return;
        Symbol s{std::move(n), std::move(detail), std::move(type), frame.scope.owner, kind, span, span, exported, forward, frame.private_member, instance};
        if (frame.scope.local) { s.owner.clear(); s.private_member = false; s.local_begin = frame.scope.begin; s.local_end = frame.scope.end; }
        if (!s.owner.empty()) for (const auto& cl : symbols) if (cl.name == s.owner && cl.kind == 7) { s.visibility = cl.visibility; s.exported = cl.exported; break; }
        symbols.push_back(std::move(s));
    };
    for (usize i = 0; i < ts.size(); ++i) {
        auto k = ts[i].kind; auto& frame = stack.back();
        if (k == K::punc_rbrace) { if (stack.size() > 1) stack.pop_back(); stack.back().boundary = i + 1; continue; }
        if (k == K::kw_private || k == K::kw_public || k == K::kw_protected) { frame.private_member = k != K::kw_public; if (i + 1 < ts.size() && ts[i+1].kind == K::punc_colon) { frame.boundary = i + 2; ++i; } continue; }
        if (k != K::punc_lbrace && k != K::punc_semicolon && k != K::end_of_file) continue;
        auto begin = frame.boundary; auto next = frame.scope;
        bool exported = false, entering_module = false; usize decl = i, ident = i;
        for (usize j = begin; j < i; ++j) {
            if (ts[j].kind == K::kw_export) exported = true;
            if (ts[j].kind == K::kw_fn || ts[j].kind == K::kw_class || ts[j].kind == K::kw_enum ||
                ts[j].kind == K::kw_concept || ts[j].kind == K::kw_using || ts[j].kind == K::kw_module || ts[j].kind == K::kw_namespace) {
                decl = j; ident = j + 1; break;
            }
        }
        if (decl < i && !frame.scope.local) {
            auto dk = ts[decl].kind;
            entering_module = dk == K::kw_module;
            if (ident < i && ts[ident].kind == K::identifier) {
                auto n = next.prefix + spell(ident);
                if (dk == K::kw_namespace && !frame.inside_module) {
                    usize j = ident + 1;
                    while (j + 1 < i && ts[j].kind == K::punc_coloncolon && ts[j+1].kind == K::identifier) { n += "::" + spell(j+1); j += 2; }
                    next.prefix = n + "::";
                } else if (dk == K::kw_class || dk == K::kw_enum || dk == K::kw_concept || dk == K::kw_using || dk == K::kw_fn) {
                    const bool dynamic = dk == K::kw_fn && decl > begin && ts[decl - 1].kind == K::kw_dynamic;
                    int kind = dynamic ? 6 : dk == K::kw_class ? 7 : dk == K::kw_enum ? 13 : dk == K::kw_concept ? 8 : dk == K::kw_using ? 25 : frame.scope.owner.empty() ? 3 : 2;
                    const auto start = dynamic ? decl - 1 : decl;
                    auto detail = file.contents.substr(ts[start].offset, ts[i].offset - ts[start].offset);
                    fallback(n, detail, "", kind, ident, frame, exported, kind != 8 && kind != 25, kind == 2);
                    if (kind == 7 || kind == 13) { next.owner = n; next.prefix = n + "::"; }
                    if (dk == K::kw_fn && !dynamic) next.local = true;
                }
            }
        } else if (begin < i && k == K::punc_semicolon) {
            // Recover only explicit declarations, not arbitrary identifier occurrences.
            usize j = begin;
            if (ts[j].kind == K::kw_var && j+1 < i && ts[j+1].kind == K::identifier) {
                auto n = spell(j+1), inferred = std::string{};
                if (j+3 < i && ts[j+2].kind == K::punc_equal) {
                    usize at = j+3;
                    auto candidate = read_type(at, i);
                    if (at < i && ts[at].kind == K::punc_lparen) {
                        // Resolve the candidate only when looking up a member:
                        // imported declarations may be indexed later in recovery.
                        inferred = candidate;
                    }
                }
                fallback(n, "var " + n, inferred, 6, j+1, frame, false, false);
            }
            while (j < i && (ts[j].kind == K::kw_mut || ts[j].kind == K::kw_const || ts[j].kind == K::kw_var)) ++j;
            if (j + 1 < i) {
                auto t = read_type(j, i);
                if (!t.empty() && j < i && ts[j].kind == K::identifier && (j + 1 == i || ts[j+1].kind == K::punc_equal || ts[j+1].kind == K::punc_lparen)) {
                    auto n = (frame.scope.local ? "" : frame.scope.prefix) + spell(j);
                    fallback(n, t + " " + n, t, frame.scope.owner.empty() || frame.scope.local ? 6 : 5, j, frame, exported, !frame.scope.local, !frame.scope.local && !frame.scope.owner.empty());
                }
            }
        }
        if (k == K::punc_lbrace) {
            next.begin = ts[i].offset + ts[i].length; next.end = ends[i];
            Frame child{next, i + 1, false, frame.inside_module || entering_module};
            if (next.local && !frame.scope.local && decl < i && ts[decl].kind == K::kw_fn) {
                // Incomplete function bodies still expose explicitly typed parameters.
                usize j = ident + 1;
                while (j < i && ts[j].kind != K::punc_lparen) ++j;
                if (j < i) {
                    ++j;
                    while (j < i && ts[j].kind != K::punc_rparen) {
                        if (ts[j].kind == K::kw_mut || ts[j].kind == K::kw_const) ++j;
                        auto t = read_type(j, i);
                        if (!t.empty() && j < i && ts[j].kind == K::identifier) {
                            auto n = spell(j);
                            fallback(n, t + " " + n, t, 6, j, child, false, false);
                            ++j;
                        }
                        while (j < i && ts[j].kind != K::punc_comma && ts[j].kind != K::punc_rparen) ++j;
                        if (j < i && ts[j].kind == K::punc_comma) ++j;
                    }
                }
            }
            scopes.push_back(next); stack.push_back(std::move(child));
        } else frame.boundary = i + 1;
    }
}

std::vector<CompletionIndex::Item> CompletionIndex::complete(const std::filesystem::path& path, usize offset) const {
    auto* file = file_at(path);
    if (!file || offset > file->contents.size()) return {};
    const auto& text = file->contents;
    LexicalCache raw; raw.update(text);
    for (const auto& comment : raw.comments()) if (comment.offset <= offset && offset <= comment.offset + comment.length) return {};
    for (const auto& t : raw.tokens()) if ((t.kind == K::string_literal || t.kind == K::character_literal) && t.offset < offset && offset < t.offset + t.length) return {};
    usize begin = offset, end = offset;
    while (begin && word(text[begin-1])) --begin;
    while (end < text.size() && word(text[end])) ++end;
    auto prefix = text.substr(begin, offset-begin);
    auto scope = scope_at(file->id, offset);
    std::vector<VisibilityCandidate> candidates;
    candidates.reserve(symbols.size());
    for (const auto& s : symbols) candidates.push_back({s.visibility, s.exported, s.forward});
    const auto reachable = declarations_visible_at(*sources, candidates, {offset, 0, file->id});
    auto visible_here = [&](const Symbol& s) {
        if (s.local_end) return s.span.file == file->id && s.local_begin <= offset && offset < s.local_end && s.span.offset <= offset;
        return (!s.private_member || s.owner == scope.owner) && reachable[static_cast<usize>(&s - symbols.data())];
    };
    const auto& ts = file->tokens;
    usize before = 0;
    while (before < ts.size() && ts[before].offset < begin) ++before;
    usize context = before;
    std::string qualifier, receiver;
    bool qualified = context && ts[context-1].kind == K::punc_coloncolon;
    bool member = context && ts[context-1].kind == K::punc_dot;
    auto spelling = [&](usize i) { return text.substr(ts[i].offset, ts[i].length); };
    if (qualified) {
        while (context && ts[context-1].kind == K::punc_coloncolon) {
            --context;
            if (!context || ts[context-1].kind != K::identifier) break;
            qualifier = spelling(--context) + "::" + qualifier;
        }
    }
    if (member && context >= 2 && (ts[context-2].kind == K::identifier || ts[context-2].kind == K::kw_this)) receiver = spelling(context-2);
    enum class Mode { general, type, base, concept_only, imports };
    Mode mode = Mode::general;
    usize statement = context;
    while (statement && ts[statement-1].kind != K::punc_semicolon && ts[statement-1].kind != K::punc_lbrace && ts[statement-1].kind != K::punc_rbrace) --statement;
    bool class_header = false, function_header = false, alias = false, import = false;
    int parens = 0;
    for (usize i = statement; i < context; ++i) {
        switch (ts[i].kind) {
        case K::kw_class: class_header = true; break;
        case K::kw_fn: function_header = true; break;
        case K::kw_using: alias = true; break;
        case K::kw_import: import = true; break;
        case K::punc_lparen: ++parens; break;
        case K::punc_rparen: --parens; break;
        default: break;
        }
    }
    auto prev = context ? ts[context-1].kind : K::none;
    if (import) mode = Mode::imports;
    else if (class_header && (prev == K::punc_colon || prev == K::punc_comma)) mode = Mode::base;
    else if (prev == K::kw_requires) mode = Mode::concept_only;
    else if (prev == K::punc_arrow || prev == K::kw_new || prev == K::kw_typename || (alias && prev == K::punc_equal) ||
             (function_header && ((parens > 0 && (prev == K::punc_lparen || prev == K::punc_comma)) || prev == K::punc_exclamation || prev == K::punc_pipe || prev == K::kw_discard))) mode = Mode::type;

    if (mode == Mode::general && prev == K::punc_lchevron && context >= 2 && ts[context-2].kind == K::identifier) {
        auto n = spelling(context-2);
        if (std::any_of(symbols.begin(), symbols.end(), [&](const Symbol& s) { return tail(s.name) == n && type_kind(s.kind) && visible_here(s); })) mode = Mode::type;
    }

    auto lower = [](std::string value) { for (auto& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); return value; };
    auto match = [&](const std::string& n) {
        if (n.starts_with(prefix)) return 0;
        auto a = lower(n), b = lower(prefix);
        if (a.starts_with(b)) return 1;
        if (b.size() < 2) return -1;
        usize p = 0; for (char ch : a) if (p < b.size() && ch == b[p]) ++p;
        return p == b.size() ? 2 : -1;
    };
    std::map<std::string, Item> items;
    auto offer = [&](std::string label, std::string detail, int kind, int locality) {
        auto m = match(label); if (m < 0 || label.empty()) return;
        auto rank = std::to_string(1000 + m*100 + locality);
        Item item{label, std::move(detail), rank + ":" + lower(label) + ":" + label, label, kind, begin, end};
        auto it = items.find(label);
        if (it == items.end()) items.emplace(label, std::move(item));
        else if (item.sort < it->second.sort) it->second = std::move(item);
        else if (item.sort == it->second.sort && item.kind == it->second.kind && item.detail != it->second.detail && (kind == 2 || kind == 3))
            if (!it->second.detail.ends_with(" (+ overloads)")) it->second.detail += " (+ overloads)";
    };
    auto qualifiers = [&](std::string q) {
        std::vector<std::string> paths;
        auto p = scope.prefix;
        while (!p.empty()) { paths.push_back(p + q); p = parent(std::string_view(p).substr(0, p.size()-2)); }
        paths.push_back(std::move(q)); return paths;
    };
    if (mode == Mode::imports) {
        auto module = [&](const std::string& n) {
            if (!n.starts_with(qualifier)) return;
            auto remaining = n.substr(qualifier.size()); auto split = remaining.find("::");
            offer(remaining.substr(0, split), "module " + n, 9, 0);
        };
        for (const auto& [n, groups] : sources->library_modules) module(n);
        for (const auto& f : sources->all()) if (f->library_owner.empty()) for (const auto& m : f->modules) module(m.name);
    } else {
        std::string receiver_type;
        if (member) {
            if (receiver == "this") receiver_type = scope.owner;
            const Symbol* best = nullptr;
            for (const auto& s : symbols) if (tail(s.name) == receiver && !s.type.empty() && (s.kind == 5 || s.kind == 6) &&
                visible_here(s) && (s.local_end || (!s.owner.empty() && s.owner == scope.owner) || parent(s.name).empty() || scope.prefix.starts_with(parent(s.name)))) {
                if (!best || (s.local_end && (!best->local_end || s.local_begin >= best->local_begin))) best = &s;
            }
            if (best) receiver_type = best->type;
            const auto resolve_type = [&](std::string value) {
                for (int step = 0; step < 8 && !value.empty(); ++step) {
                    auto stop = value.find_first_of("<*&[ ");
                    if (stop != value.npos) value.resize(stop);
                    bool alias = false;
                    for (const auto& q : qualifiers(value)) {
                        auto found = std::find_if(symbols.begin(), symbols.end(), [&](const Symbol& s) {
                            return (s.kind == 7 || s.kind == 25) && s.name == q && visible_here(s);
                        });
                        if (found == symbols.end()) continue;
                        if (found->kind == 7) return found->name;
                        value = found->type; alias = true; break;
                    }
                    if (!alias) return value;
                }
                return std::string{};
            };
            receiver_type = resolve_type(receiver_type);
            // Recover simple member chains such as object.child. even when the
            // unfinished final expression cannot be lowered.
            if (context >= 4 && ts[context-3].kind == K::punc_dot) {
                usize first = context - 2;
                while (first >= 2 && ts[first-1].kind == K::punc_dot &&
                       (ts[first-2].kind == K::identifier || ts[first-2].kind == K::kw_this)) first -= 2;
                auto base = spelling(first);
                const Symbol* binding = nullptr;
                for (const auto& s : symbols) if (tail(s.name) == base && s.kind == 6 && visible_here(s) &&
                    (s.local_end || parent(s.name).empty() || scope.prefix.starts_with(parent(s.name)))) {
                    if (!binding || (s.local_end && (!binding->local_end || s.local_begin >= binding->local_begin))) binding = &s;
                }
                receiver_type = resolve_type(base == "this" ? scope.owner : binding ? binding->type : "");
                for (usize j = first+2; j < context && !receiver_type.empty(); j+=2) {
                    auto field = spelling(j);
                    auto found = std::find_if(symbols.begin(), symbols.end(), [&](const Symbol& s) {
                        return s.kind == 5 && s.owner == receiver_type && tail(s.name) == field && visible_here(s);
                    });
                    receiver_type = found == symbols.end() ? "" : resolve_type(found->type);
                }
            }
            if (receiver_type.empty()) return {};
        }
        auto paths = qualifiers(qualified ? qualifier : "");
        for (const auto& s : symbols) {
            if (s.name.empty() || !visible_here(s)) continue;
            if (mode == Mode::type && !type_kind(s.kind)) continue;
            if (mode == Mode::base && !(s.kind == 7 || s.kind == 8 || s.kind == 25)) continue;
            if (mode == Mode::concept_only && s.kind != 8) continue;
            if (member) {
                if (s.owner == receiver_type && s.instance) offer(tail(s.name), s.detail, s.kind, 0);
                continue;
            }
            if (s.local_end) {
                if (!qualified) {
                    auto existing = items.find(s.name);
                    if (existing != items.end()) {
                        bool overshadowed = std::any_of(symbols.begin(), symbols.end(), [&](const Symbol& other) {
                            return other.local_end && other.name == s.name && visible_here(other) &&
                                (other.local_begin > s.local_begin || (other.local_begin == s.local_begin && other.span.offset > s.span.offset));
                        });
                        if (overshadowed) continue;
                        items.erase(existing);
                    }
                    offer(s.name, s.detail, s.kind, 0);
                }
                continue;
            }
            if (s.instance && (qualified || s.owner != scope.owner)) continue;
            for (usize i = 0; i < paths.size(); ++i) {
                const auto& q = paths[i];
                if (!s.name.starts_with(q)) continue;
                auto rest = s.name.substr(q.size()); auto separator = rest.find("::");
                if (separator != rest.npos) {
                    if (s.owner.empty() || s.owner.starts_with(q + rest.substr(0, separator))) offer(rest.substr(0, separator), "namespace or type " + q + rest.substr(0, separator), 9, 40 + static_cast<int>(i));
                } else if (s.owner.empty() || qualified || s.owner == scope.owner)
                    offer(rest, s.detail, s.kind, 10 + static_cast<int>(i) + (s.span.file == file->id ? 0 : 10));
            }
        }
        if (!qualified && !member) {
            if (mode == Mode::general || mode == Mode::type) for (auto b : builtins) offer(std::string(b), "built-in type", 14, 70);
            if (mode == Mode::general) for (auto k : {"fn","dynamic","class","enum","concept","using","namespace","module","import","export","return","if","else","while","for","raise","try","catch","mut","var","new","delete","true","false","nullptr"})
                offer(k, "keyword", 14, 80);
        }
    }
    std::vector<Item> result;
    for (auto& [label, item] : items) result.push_back(std::move(item));
    std::sort(result.begin(), result.end(), [](const Item& a, const Item& b) { return a.sort < b.sort; });
    return result;
}

std::optional<CompletionIndex::Hover> CompletionIndex::hover(const std::filesystem::path& path, usize offset) const {
    auto* file = file_at(path);
    if (!file || offset > file->contents.size()) return {};
    const Token* token = nullptr;
    for (const auto& t : file->tokens) if (t.kind == K::identifier && t.offset <= offset && offset <= t.offset + t.length) { token = &t; if (offset < t.offset+t.length) break; }
    if (!token) {
        for (const auto& t : file->tokens) if (t.offset <= offset && offset < t.offset + t.length) {
            auto spelling = file->contents.substr(t.offset, t.length);
            if (builtin(spelling)) return Hover{"built-in type " + spelling, t.offset, t.offset + t.length};
        }
        return {};
    }
    auto n = std::string(identifiers->find(token->text));
    const Symbol* found = nullptr;
    if (auto mark = file->semantic.find(token->offset); mark != file->semantic.end()) {
        if (mark->second.kind == core::SemanticKind::namespace_name)
            return Hover{"namespace " + n, token->offset, token->offset + token->length};
        auto target = mark->second.definition;
        if (mark->second.declaration) target = {token->offset, token->length, file->id};
        if (!mark->second.conflicting_definition && target.file) {
            for (const auto& s : symbols) if (tail(s.name) == n && s.span.file == target.file &&
                s.span.offset <= target.offset && target.offset < s.span.offset + s.span.length) {
                if (!found || s.span.length < found->span.length) found = &s;
            }
        }
    }
    // With broken syntax, provide the visible candidate signature without claiming semantic resolution.
    if (!found) {
        if (file->completion_parsed) {
            for (const auto& s : symbols) if (s.span.file == file->id && s.span.offset == token->offset && tail(s.name) == n)
                return Hover{s.detail, token->offset, token->offset + token->length};
            return {};
        }
        auto options = complete(path, token->offset + token->length);
        auto exact = std::find_if(options.begin(), options.end(), [&](const Item& item) { return item.label == n && item.kind != 9 && item.kind != 14; });
        if (exact == options.end()) return {};
        return Hover{exact->detail, token->offset, token->offset + token->length};
    }
    auto detail = found->detail;
    if (sources->contains(found->span.file)) {
        const auto& destination = sources->get(found->span.file);
        auto p = destination.navigation_path();
        if (!p.empty()) {
            auto line = std::count(destination.contents.begin(), destination.contents.begin() + std::min(found->span.offset, destination.contents.size()), '\n') + 1;
            detail += "\n" + source_path_to_utf8(p) + ":" + std::to_string(line);
        }
    }
    return Hover{detail, token->offset, token->offset + token->length};
}
}
