#include "frontend/ast/builder.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/expr/new.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/declaration.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/stmt/loop_control.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/decl/class.hpp"
#include "frontend/token_name.hpp"
#include "frontend/source_registration.hpp"

#include <functional>
#include <algorithm>
#include <limits>
#include <string>
#include <stdexcept>

namespace frontend::ast {

    core::Result<void> ast_builder::index_environment(const syntax_tree& tree,
                                                       syntax_node::ID root, SourceFile::ID file) {
        const auto& tokens = sources.get(file).tokens;
        auto spelling = [&](syntax_node::ID id) {
            std::string name;
            const auto& node = tree.get(id);
            for (auto i = tree.position(node.begin).token_index; i < tree.position(node.end).token_index; ++i)
                name += tokens[i].kind == Token::Kind::punc_coloncolon ? "::" : std::string(sources.identifier_table().find(tokens[i].text));
            return name;
        };
        auto unit = tree.children(root);

        struct declaration_scope {
            syntax_node::ID declarations;
            std::string prefix;
            bool inside_module{};
            usize next{};
            bool exported{};
        };
        std::vector<declaration_scope> stack{{unit.at(0).id, std::string{}}};
        using R = syntax_kind;
        std::function<core::Result<void>(syntax_node::ID, std::string, bool)> index_class;
        index_class = [&](syntax_node::ID id, std::string prefix, bool exported) -> core::Result<void> {
            auto parsed = tree.children(id);

            const bool templated = !parsed.front().is_token();
            auto name_node = parsed.at(templated ? 2 : 1).id;
            if (tree.get(name_node).kind == R::template_type) {
                auto pattern = tree.children(name_node);

                name_node = pattern.at(0).id;
            }
            auto name = spelling(name_node);
            if (!prefix.empty()) name = prefix + name;
            EnvironmentEntry entry;
            entry.name = name;
            entry.exported = exported;
            entry.type_declaration = true;
            entry.span = SourceSpan{tokens[tree.position(tree.get(id).begin).token_index].offset, 0, file};
            environment.push_back(std::move(entry));
            if (parsed.back().is_token() && parsed.back().value.terminal == Token::Kind::punc_semicolon) return {};
            for (auto field_node : tree.children(parsed.at(templated ? 4 : 3).id)) {
                auto field = tree.children(field_node.id);
                if (field.size() == 1 && !field.front().is_token() &&
                    tree.get(field.front().id).kind == R::class_declaration) {
                    auto result = index_class(field.front().id, name + "::", exported);
                    if (!result) return result;
                } else if (field.size() == 1 && !field.front().is_token() &&
                    (tree.get(field.front().id).kind == R::type_alias || tree.get(field.front().id).kind == R::scoped_enum)) {
                    const bool enumeration = tree.get(field.front().id).kind == R::scoped_enum;
                    auto alias = tree.children(field.front().id);
                    auto capture = alias.at(enumeration ? (alias.at(1).value.terminal == Token::Kind::kw_class ? 2 : 1) : (alias.size() == 7 ? 2 : 1));
                    EnvironmentEntry member;
                    member.name = name + "::" + std::string(sources.identifier_table().find(
                        tokens[tree.position(capture.begin()).token_index].text));
                    member.exported = exported;
                    member.type_declaration = true;
                    member.span = SourceSpan{tokens[tree.position(capture.begin()).token_index].offset, 0, file};
                    environment.push_back(std::move(member));
                }
            }
            return {};
        };
        while (!stack.empty()) {
            auto [id, prefix, inside_module, next, inherited_export] = stack.back(); stack.pop_back();
            auto seq = tree.children(id);
            if (next == seq.size()) continue;
            stack.push_back({id, prefix, inside_module, next + 1, inherited_export});
            auto declaration = tree.children(seq.at(next).id);
            const bool explicit_export = declaration.front().is_token();
            const bool exported = explicit_export || inherited_export;
            auto node = declaration.at(explicit_export ? 1 : 0).id;
            if (tree.get(node).kind == R::extern_context) node = tree.children(node).at(2).id;
            if (tree.get(node).kind == R::deleted_function) node = tree.children(node).at(1).id;
            auto rule = tree.get(node).kind;
            if (rule == R::declaration_block) {
                stack.push_back({tree.children(node).at(1).id, prefix, inside_module, 0, exported});
                continue;
            }
            if (rule != R::namespace_declaration && rule != R::module_declaration && rule != R::named_concept &&
                rule != R::class_declaration && rule != R::type_alias && rule != R::scoped_enum &&
                rule != R::function && rule != R::fallible_function && rule != R::foreign_function) continue;
            auto parsed = tree.children(node);

            auto token_name_at = [&](usize capture) { return std::string(sources.identifier_table().find(tokens[tree.position(parsed.at(capture).begin()).token_index].text)); };
            if (rule == R::namespace_declaration || rule == R::module_declaration) {
                const bool shorthand = rule == R::module_declaration && parsed.size() == 6;
                if (rule == R::namespace_declaration || shorthand) {
                    prefix += (shorthand ? token_name_at(2) : spelling(parsed.at(1).id)) + "::";
                    for (usize end = prefix.find("::"); end != std::string::npos; end = prefix.find("::", end + 2)) {
                        EnvironmentEntry ns;
                        ns.name = prefix.substr(0, end);
                        ns.namespace_declaration = true;
                        ns.span = SourceSpan{tokens[tree.position(tree.get(node).begin).token_index].offset, 0, file};
                        environment.push_back(std::move(ns));
                    }
                }
                stack.push_back({parsed.at(shorthand ? 4 : 3).id, prefix, inside_module || rule == R::module_declaration, 0, exported});
                continue;
            }
            if (rule == R::class_declaration) {
                auto result = index_class(node, prefix, exported);
                if (!result) return result;
                continue;
            }
            EnvironmentEntry entry;
            entry.exported = exported;
            entry.span = SourceSpan{tokens[tree.position(tree.get(node).begin).token_index].offset, 0, file};
            entry.concept_declaration = rule == R::named_concept;
            entry.type_declaration = rule == R::class_declaration || rule == R::type_alias || rule == R::scoped_enum;
            if (rule == R::function || rule == R::fallible_function) {
                auto name_node = parsed.at(parsed.front().is_token() == false ? 2 : 1).id;
                if (tree.get(name_node).kind == R::template_type) name_node = tree.children(name_node).front().id;
                auto name = spelling(name_node);
                entry.name = name.find("::") == std::string::npos ? prefix + name : name;
            } else {
                usize capture = rule == R::scoped_enum ? (parsed.at(1).value.terminal == Token::Kind::kw_class ? 2 : 1) : rule == R::foreign_function ? parsed.size() == 8 ? 2 : parsed.size() == 10 ? 4 : 3 :
                    rule == R::class_declaration && !parsed.front().is_token() ? 2 : 1;
                if (rule == R::type_alias && parsed.size() == 7) capture = 2;
                entry.name = prefix + token_name_at(capture);
            }
            if (entry.concept_declaration && parsed.size() == 6) {
                entry.name = prefix + token_name_at(2);
            } else if (entry.concept_declaration) {
                auto requirements = parsed.at(3).id;
                for (;;) {
                    auto req = tree.children(requirements);

                    if (req.empty()) break;
                    entry.requirements.push_back(spelling(req.at(0).id));
                    requirements = req.at(2).id;
                }
            }
            environment.push_back(std::move(entry));
        }
        return {};
    }

} // namespace frontend::ast
