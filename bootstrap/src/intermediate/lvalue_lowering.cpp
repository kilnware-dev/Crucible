#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/expr/member_access.hpp"
#include "frontend/ast/expr/binary.hpp"

#include <algorithm>
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/unary.hpp"

#include <limits>
#include <string>

namespace intermediate {

core::Result<std::optional<Value::ID>> ast_lowerer::lower_class_subscript(FunctionBuild& build,
    frontend::ast::Expression::ID expression) {
    const auto& subscript = context.expressions.get<frontend::ast::expr::Subscript>(expression);
    auto info = inspect_argument(build, subscript.object);
    if (!info) return std::unexpected(info.error());
    if (!info->location.address || info->location.type.pointer_depth) return std::optional<Value::ID>{};
    const auto* cls = program.find(info->location.type.class_type);
    if (!cls || cls->builtin_type != frontend::Token::Kind::none || cls->result_type || cls->array_element.class_type) return std::optional<Value::ID>{};
    const auto name = sources.identifier_table().intern("operator[]");
    auto value = lower_member_call(build, frontend::ast::expr::Call{name, {}, {subscript.index},
        subscript.object, !info->location.readonly}, expression.span, {}, {}, {}, false, info->location, true);
    if (!value) return std::unexpected(value.error());
    return std::optional<Value::ID>{*value};
}

core::Result<LValue> ast_lowerer::operator_receiver(FunctionBuild& build, Value::ID value, SourceSpan span) {
    if (!value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator requires an object receiver"});
    auto type = build.value_types.at(value);
    const bool reference = type.reference_access != 0;
    bool readonly = type.reference_access == 1 || build.readonly_designations.contains(value);
    if (reference) {
        type.reference_access = 0;
        type.remove_pointers();
    }
    const auto* cls = program.find(type.class_type);
    if (type.pointer_depth || !cls || cls->builtin_type == frontend::Token::Kind::kw_void ||
        cls->result_type || cls->array_element.class_type || cls->function_signature)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator requires a class receiver"});
    if (reference) return LValue{value, type, readonly};
    if (const auto found = build.designated_values.find(value); found != build.designated_values.end()) {
        if (!found->second)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator receiver has no addressable designation"});
        return LValue{found->second, type, readonly};
    }

    // Materialize a fresh receiver once and keep it alive to the full-expression
    // boundary, using the existing activity-flag temporary cleanup.
    consume_associated_value(build, value, span);
    Value::ID address{};
    if (auto storage = build.construction_storage.find(value); storage != build.construction_storage.end()) {
        address = storage->second;
        if (build.failure_storage.contains(address))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "failure payload cannot be an operator receiver"});
        build.construction_storage.erase(storage);
    } else {
        auto pointer = type;
        ++pointer.pointer_depth;
        address = make_value(build, pointer, span);
        Function::Instruction allocate{};
        allocate.kind = Function::Instruction::Kind::Allocate;
        allocate.result = address; allocate.type = pointer; allocate.operand_type = type; allocate.span = span;
        append_instruction(build, std::move(allocate));
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type; store.arguments = {address, value}; store.span = span;
        append_instruction(build, std::move(store));
    }
    register_lambda_temporary(build, type, address, span);
    return LValue{address, type, readonly};
}

core::Result<Value::ID> ast_lowerer::lower_pointer_operator(FunctionBuild& build, Value::ID value,
    const char* name, SourceSpan span) {
    auto receiver = operator_receiver(build, value, span);
    if (!receiver) return std::unexpected(receiver.error());
    frontend::ast::expr::Call call{};
    call.source_name = sources.identifier_table().intern(name);
    return lower_member_call(build, call, span, {}, {}, {}, false, *receiver, true);
}

core::Result<Value::ID> ast_lowerer::read_designation(FunctionBuild& build, Value::ID value, SourceSpan span) {
    if (!value || build.raised_outcomes.contains(value)) return value;
    auto type = build.value_types.at(value);
    if (!type.reference_access) return value;
    const bool readonly = type.reference_access == 1;
    type.reference_access = 0;
    type.remove_pointers();
    if (auto completed = complete_class(type, span); !completed) return std::unexpected(completed.error());
    const auto loaded = make_value(build, type, span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load;
    load.result = loaded; load.type = type; load.arguments = {value}; load.span = span;
    append_instruction(build, std::move(load));
    build.designated_values.emplace(loaded, value);
    if (readonly) build.readonly_designations.insert(loaded);
    return loaded;
}

core::Result<Value::ID> ast_lowerer::lower_dereference(FunctionBuild& build, Value::ID value, SourceSpan span) {
    if (!value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "indirection requires a pointer or overloaded operator"});
    auto type = build.value_types.at(value);
    // A reference to a pointer is an ordinary pointer operand after reading it.
    if (type.reference_access && type.pointer_depth > 1) {
        auto read = read_designation(build, value, span);
        if (!read) return read;
        value = *read;
        type = build.value_types.at(value);
    }
    if (!type.reference_access && type.pointer_depth) {
        // Preserve the address for assignment, address-of, and reference binding.
        const bool mut = type.mutable_pointee();
        type.set_mutable_pointee(false);
        type.reference_access = mut ? 2 : 1;
        return qualify_reference(build, value, type, span);
    }
    return lower_pointer_operator(build, value, "operator*", span);
}

core::Result<LValue> ast_lowerer::lower_arrow_receiver(FunctionBuild& build,
    frontend::ast::Expression::ID expression, SourceSpan span) {
    auto value = lower_expression(build, expression);
    if (!value) return std::unexpected(value.error());
    std::vector<std::pair<Type, bool>> visited;
    Type type{};
    for (;;) {
        if (*value && build.raised_outcomes.contains(*value)) {
            value = split_captured_arrow_outcome(build, *value, span);
            if (!value) return std::unexpected(value.error());
        }
        if (!*value)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator -> must ultimately return an object pointer"});
        type = build.value_types.at(*value);
        if (type.reference_access && type.pointer_depth > 1) {
            value = read_designation(build, *value, span);
            if (!value) return std::unexpected(value.error());
            type = build.value_types.at(*value);
        }
        if (type.pointer_depth && !type.reference_access) break;
        // The returned class (or class reference) becomes the next receiver.
        // Overload selection depends on its type and mutability, not its value.
        auto receiver = operator_receiver(build, *value, span);
        if (!receiver) return std::unexpected(receiver.error());
        const auto key = std::pair{receiver->type, receiver->readonly};
        if (std::find(visited.begin(), visited.end(), key) != visited.end())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "circular operator -> delegation"});
        if (visited.size() >= 256)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator -> delegation depth exceeded"});
        visited.push_back(key);
        frontend::ast::expr::Call call{};
        call.source_name = sources.identifier_table().intern("operator->");
        const auto saved_capture = build.failure_capture;
        // Nested implicit arrow calls belong to the same explicitly dispatched
        // operand, even when their individual source spans are smaller.
        if (build.arrow_dispatch_active && saved_capture.file == span.file &&
            span.offset >= saved_capture.offset &&
            span.offset - saved_capture.offset <= saved_capture.length &&
            span.length <= saved_capture.length - (span.offset - saved_capture.offset))
            build.failure_capture = span;
        value = lower_member_call(build, call, span, {}, {}, {}, false, *receiver, true);
        build.failure_capture = saved_capture;
        if (!value) return std::unexpected(value.error());
    }
    if (type.pointer_depth != 1 || type.reference_access)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator -> requires a single-level object pointer"});
    const bool readonly = !type.mutable_pointee();
    type.remove_pointers();
    return LValue{*value, type, readonly};
}

core::Result<LValue> ast_lowerer::lower_lvalue(FunctionBuild& build,
    frontend::ast::Expression::ID expression, std::optional<LValue> resolved_member) {
    const auto reference_kind = context.expressions.kind<frontend::ast::expr::Reference>();
    const auto member_kind = context.expressions.kind<frontend::ast::expr::MemberAccess>();
    const auto subscript_kind = context.expressions.kind<frontend::ast::expr::Subscript>();
    const auto unary_kind = context.expressions.kind<frontend::ast::expr::Unary>();

    if (expression.kind == reference_kind) {
        const auto& reference = context.expressions.get<frontend::ast::expr::Reference>(expression);
        for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend() - build.lookup_scope_floor; ++scope) {
            for (auto binding = scope->rbegin(); binding != scope->rend(); ++binding) {
                if (binding->name == reference.name && binding->address) {
                    sources.mark(expression.span, reference.name, binding->parameter ? core::SemanticKind::parameter : core::SemanticKind::variable, false, binding->declaration, type_definition(binding->type));
                    if (binding->relocated)
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "use of relocated binding"});
                    return LValue{binding->address, binding->type, binding->readonly};
                }
            }
        }
        auto global = lookup_global(build, reference.name, expression.span);
        if (!global) return std::unexpected(global.error());
        if (*global) return **global;
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "name '" + std::string{sources.identifier_table().find(reference.name)} + "' is not an addressable local"});
    }

    if (expression.kind == member_kind) {
        const auto& member = context.expressions.get<frontend::ast::expr::MemberAccess>(expression);
        Value::ID object_address{};
        Type object_type{};
        bool readonly = false;
        if (resolved_member || member.indirect) {
            auto location = resolved_member ? core::Result<LValue>{*resolved_member} : lower_arrow_receiver(build, member.object, expression.span);
            if (!location) return std::unexpected(location.error());
            object_type = location->type;
            object_address = location->address;
            readonly = location->readonly;
        } else {
            if (member.object.kind == subscript_kind) {
                auto location = lower_lvalue(build, member.object);
                if (!location) return std::unexpected(location.error());
                object_type = location->type;
                object_address = location->address;
                readonly = location->readonly;
                if (object_type.pointer_depth) {
                    const auto loaded = make_value(build, object_type, expression.span);
                    Function::Instruction load{};
                    load.kind = Function::Instruction::Kind::Load;
                    load.type = object_type;
                    load.result = loaded;
                    load.arguments = {object_address};
                    load.span = expression.span;
                    append_instruction(build, std::move(load));
                    object_address = loaded;
                }
            } else {
                auto object_value = lower_expression(build, member.object);
                if (!object_value) return std::unexpected(object_value.error());
                object_address = *object_value;
                if (!*object_value)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "member access requires an object"});
                object_type = build.value_types.at(*object_value);
            }
            if (member.object.kind == reference_kind) {
                const auto name = context.expressions.get<frontend::ast::expr::Reference>(member.object).name;
                readonly = readonly || (build.readonly_receiver && sources.identifier_table().find(name) == "this");
            }
            if (object_type.pointer_depth && !object_type.reference_access)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                    "pointer member access requires -> or explicit indirection"});
            if (object_type.pointer_depth == 0 && member.object.kind == subscript_kind) {
                // The address and element type were obtained without loading or reevaluating the subscript.
            } else if (object_type.pointer_depth == 0) {
                // A dereference/member/call result can already carry its designation.
                // Reuse it rather than evaluating an overloaded operator a second time.
                auto object_lvalue = operator_receiver(build, object_address, expression.span);
                if (!object_lvalue) return std::unexpected(object_lvalue.error());
                readonly = readonly || object_lvalue->readonly;
                object_type = object_lvalue->type;
                object_address = object_lvalue->address;
            } else if (object_type.pointer_depth == 1) {
                readonly = readonly || object_type.reference_access == 1;
                object_type.reference_access = 0;
                object_type.remove_pointers();
            } else {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                    "member access requires an object or a single-level object pointer"});
            }
        }

        auto completed = complete_class(object_type, expression.span);
        if (!completed) return std::unexpected(completed.error());
        const ClassDefinition* definition = program.find(object_type.class_type);
        if (definition == nullptr || definition->builtin_type != frontend::Token::Kind::none || definition->result_type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "member access requires a class object"});
        }

        usize field_index = 0;
        while (field_index < definition->fields.size() && definition->fields[field_index].name != member.member) {
            ++field_index;
        }
        if (field_index == definition->fields.size()) {
            std::vector<Class::ID> matches;
            const auto find_member = [&](auto&& self, Class::ID id) -> void {
                const auto* cls = program.find(id);
                if (!cls) return;
                for (const auto& field : cls->fields)
                    if (!field.base && field.name == member.member) { matches.push_back(id); return; }
                for (const auto& field : cls->fields)
                    if (field.base) self(self, field.type.class_type);
            };
            for (const auto& field : definition->fields)
                if (field.base) find_member(find_member, field.type.class_type);
            if (matches.size() > 1)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "ambiguous inherited data member"});
            if (matches.size() == 1) {
                Type base{matches.front(), 1};
                base.reference_access = readonly ? 1 : 2;
                auto adjusted = qualify_reference(build, object_address, base, expression.span);
                if (!adjusted) return std::unexpected(adjusted.error());
                return lower_lvalue(build, expression, LValue{*adjusted, Type{matches.front(), 0}, readonly});
            }
            auto qualified = sources.identifier_table().intern(std::string(sources.identifier_table().find(definition->name))
                + "::" + std::string(sources.identifier_table().find(member.member)));
            auto shared = lookup_global(build, qualified, expression.span);
            if (!shared) return std::unexpected(shared.error());
            if (*shared) return **shared;
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "class has no member named '" + std::string{sources.identifier_table().find(member.member)} + "'"});
        }

        if (!build.associated_scopes.empty() && definition->declaration.index) {
            const auto& declared = context.declarations.pool<frontend::ast::decl::Class>().at(definition->declaration.index.index());
            if (definition->fields[field_index].private_member &&
                build.owner_class != declared.id)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                    "associated receiver does not grant private member access"});
        }
        const Type field_type = definition->fields[field_index].type;
        sources.mark(expression.span, member.member, core::SemanticKind::property, false,
            sources.declaration_name(definition->fields[field_index].span, member.member, core::SemanticKind::property),
            type_definition(field_type));
        if (field_type.pointer_depth == std::numeric_limits<u32>::max()) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, expression.span,
                                               "member pointer depth exceeds the representable range"});
        }

        Type field_address_type = field_type;
        ++field_address_type.pointer_depth;
        const Value::ID address = make_value(build, field_address_type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::FieldAddress;
        instruction.result = address;
        instruction.type = field_address_type;
        instruction.operand_type = object_type;
        instruction.field_index = field_index;
        instruction.span = expression.span;
        instruction.arguments.push_back(object_address);
        append_instruction(build, std::move(instruction));
        return LValue{address, field_type, readonly};
    }

    if (expression.kind == subscript_kind) {
        auto overloaded = lower_class_subscript(build, expression);
        if (!overloaded) return std::unexpected(overloaded.error());
        if (overloaded->has_value()) {
            auto value = **overloaded;
            if (!value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "subscript has no designation"});
            auto type = build.value_types.at(value);
            if (!type.reference_access) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "subscript does not return a reference"});
            bool readonly = type.reference_access == 1;
            type.reference_access = 0; type.remove_pointers();
            return LValue{value, type, readonly};
        }
        const auto& subscript = context.expressions.get<frontend::ast::expr::Subscript>(expression);
        bool readonly = false;
        Value::ID object{};
        Type object_type{};
        Type element_type{};
        if (subscript.object.kind == member_kind || subscript.object.kind == reference_kind || subscript.object.kind == subscript_kind) {
            auto location = lower_lvalue(build, subscript.object);
            if (!location) return std::unexpected(location.error());
            readonly = location->readonly;
            const auto* definition = program.find(location->type.class_type);
            if (!location->type.pointer_depth && definition && definition->array_element.class_type) {
                element_type = definition->array_element;
                object_type = element_type;
                ++object_type.pointer_depth;
                object = location->address;
            } else {
                object_type = location->type;
                object = make_value(build, object_type, expression.span);
                Function::Instruction load{};
                load.kind = Function::Instruction::Kind::Load;
                load.type = object_type;
                load.result = object;
                load.span = expression.span;
                load.arguments = {location->address};
                append_instruction(build, std::move(load));
            }
        } else {
            auto value = lower_expression(build, subscript.object);
            if (!value) return std::unexpected(value.error());
            object = *value;
            object_type = build.value_types.at(object);
        }
        if (!object_type.pointer_depth) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "subscript requires a pointer operand"});
        }

        auto index = lower_expression(build, subscript.index);
        if (!index) {
            return std::unexpected(index.error());
        }
        const Type index_type = build.value_types.at(*index);
        if (!is_integer_type(index_type)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, subscript.index.span,
                                               "subscript index must have an integer type"});
        }

        if (!element_type.class_type) {
            readonly = !object_type.mutable_pointee();
            element_type = object_type;
            element_type.remove_pointers();
        }
        if (auto completed = complete_class(element_type, expression.span); !completed) return std::unexpected(completed.error());
        const Value::ID address = make_value(build, object_type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::PointerOffset;
        instruction.result = address;
        instruction.type = object_type;
        instruction.operand_type = element_type;
        instruction.span = expression.span;
        instruction.arguments = {object, *index};
        append_instruction(build, std::move(instruction));
        return LValue{address, element_type, readonly};
    }

    if (expression.kind == unary_kind) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
        if (!unary.postfix && (unary.operation == frontend::Token::Kind::punc_plusplus || unary.operation == frontend::Token::Kind::punc_minusminus)) {
            auto value = lower_unary_expression(build, expression, {});
            if (!value) return std::unexpected(value.error());
            return LValue {build.designated_values.at(*value), build.value_types.at(*value), false};
        }
        if (unary.operation == frontend::Token::Kind::punc_star) {
            auto operand = lower_expression(build, unary.operand);
            if (!operand) return std::unexpected(operand.error());
            auto result = lower_dereference(build, *operand, expression.span);
            if (!result) return std::unexpected(result.error());
            if (!*result) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "indirection has no designation"});
            auto type = build.value_types.at(*result);
            if (!type.reference_access)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "operator * does not return a reference"});
            const bool readonly = type.reference_access == 1;
            type.reference_access = 0;
            type.remove_pointers();
            return LValue{*result, type, readonly};
        }
    }

    if (expression.kind == context.expressions.kind<frontend::ast::expr::Binary>() &&
        context.expressions.get<frontend::ast::expr::Binary>(expression).operation == frontend::Token::Kind::punc_star) {
        auto result = lower_expression(build, expression);
        if (!result) return std::unexpected(result.error());
        if (*result) {
            const auto location = build.designated_values.find(*result);
            if (location != build.designated_values.end() && location->second)
                return LValue{location->second, build.value_types.at(*result), build.readonly_designations.contains(*result)};
        }
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "operator * does not return a reference"});
    }

    if (expression.kind == context.expressions.kind<frontend::ast::expr::Call>() ||
        expression.kind == context.expressions.kind<frontend::ast::expr::ResultDispatch>()) {
        auto result = lower_expression(build, expression);
        if (!result) return std::unexpected(result.error());
        if (*result) {
            Type type = build.value_types.at(*result);
            if (type.reference_access) {
                const bool readonly = type.reference_access == 1;
                type.reference_access = 0;
                type.remove_pointers();
                return LValue{*result, type, readonly};
            }
        }
    }

    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                       "expression is not an assignable location"});
}

} // namespace intermediate
