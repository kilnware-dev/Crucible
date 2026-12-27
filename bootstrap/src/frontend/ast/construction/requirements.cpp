#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

core::Result<void> ast_builder::build_state::parse_requirements(syntax_node::ID requirement_id, const std::string& namespace_prefix, const std::vector<planned_template_parameter>& type_parameters, std::vector<planned_requirement>& requirements) {
    for (;;) {
        auto requirement = tree.children(requirement_id);
        if (requirement.empty()) break;
        planned_requirement req;
        req.span = span_of(requirement_id);
        if (requirement.front().is_token() &&
            requirement.front().value.terminal == Token::Kind::kw_typename) {
            auto owner = token_type(requirement.at(1).id);
            if (!owner) return std::unexpected(owner.error());
            req.type_requirement = true;
            if (requirement.size() == 6) {
                req.required_member_type = tokens[tree.position(requirement.at(3).begin()).token_index].text;
            } else if (owner->kind == Token::Kind::identifier) {
                // In T::member the ordinary parser consumes the complete qualified
                // spelling. Split off a template-parameter owner.
                const std::string spelling(sources.identifier_table().find(owner->name));
                const auto separator = spelling.find("::");
                if (separator != std::string::npos) {
                    auto first = sources.identifier_table().intern(spelling.substr(0, separator));
                    if (is_type_parameter(first, type_parameters)) {
                        if (spelling.find("::", separator + 2) != std::string::npos)
                            return unsupported(requirement_id, "nested dependent type requirement is not supported");
                        owner->name = first;
                        req.required_member_type = sources.identifier_table().intern(spelling.substr(separator + 2));
                    }
                }
            }
            req.owner_type = qualify_type(*owner, namespace_prefix, type_parameters);
            requirements.push_back(std::move(req));
            requirement_id = requirement.back().id;
            continue;
        }
        if (!requirement.front().is_token()) {
            req.expression = requirement.front().id;
            req.scope = namespace_prefix;
            if (auto valid = validate_expression(req.expression); !valid) return valid;
            requirements.push_back(std::move(req));
            requirement_id = requirement.back().id;
            continue;
        }
        const std::string name{sources.identifier_table().find(qualified_symbol(requirement.at(1).id))};
        const auto separator = name.rfind("::");
        if (separator == std::string::npos || !is_type_parameter(sources.identifier_table().intern(name.substr(0, separator)), type_parameters)) {
            req.name = qualify_symbol(sources.identifier_table().intern(name), namespace_prefix);
        } else {
            req.owner_type.kind = Token::Kind::identifier;
            req.owner_type.name = sources.identifier_table().intern(name.substr(0, separator));
            req.owner_type.span = req.span;
            req.name = sources.identifier_table().intern(name.substr(separator + 2));
        }
        auto params = tree.children(requirement.at(3).id);
        if (!params.empty()) {
            bool first = true;
            for (auto child : params) {
                auto item = child.id;
                auto param = tree.children(item);
                if (param.front().is_token()) {
                    const auto kind = tokens[tree.position(param.front().begin()).token_index].kind;
                    if (!first || kind == Token::Kind::kw_auto)
                        return unsupported(item, "concept receiver must be first and use this or mut this");
                    if (!req.owner_type.name) return unsupported(item, "free operation cannot have a receiver");
                    req.has_receiver = true;
                    req.receiver_mutable = kind == Token::Kind::kw_mut;
                } else {
                    auto type = token_type(param.front().id);
                    if (!type) return std::unexpected(type.error());
                    req.parameters.push_back(qualify_type(*type, namespace_prefix, type_parameters));
                }
                first = false;
            }
        }
        auto parse_types = [&](syntax_node::ID id, std::vector<planned_type>& out, bool failure = false) -> core::Result<void> {
            auto types = tree.children(id);
            if (types.empty()) return {};
            const usize first = types.size() == 4 ? 2 : 1;
            auto append = [&](syntax_child alternative) -> core::Result<void> {
                if (failure && alternative.value.terminal == Token::Kind::kw_var) {
                    if (req.any_additional_failures)
                        return unsupported(alternative.id, "duplicate var in failure requirement");
                    req.any_additional_failures = true;
                    return {};
                }
                auto type = token_type(alternative.id);
                if (!type) return std::unexpected(type.error());
                out.push_back(qualify_type(*type, namespace_prefix, type_parameters));
                return {};
            };
            if (auto result = append(types.at(first)); !result) return result;
            auto tail_id = types.at(first + 1).id;
            for (;;) {
                auto tail = tree.children(tail_id);
                if (tail.empty()) break;
                if (auto result = append(tail.at(1)); !result) return result;
                tail_id = tail.at(2).id;
            }
            return {};
        };
        if (auto result = parse_types(requirement.at(5).id, req.results); !result)
            return std::unexpected(result.error());
        if (requirement.size() == 9) {
            if (auto result = parse_types(requirement.at(6).id, req.failures, true); !result)
                return std::unexpected(result.error());
        }
        requirements.push_back(std::move(req));
        requirement_id = requirement.back().id;
    }
    return {};
}

} // namespace frontend::ast
