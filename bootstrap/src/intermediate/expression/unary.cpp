#include "intermediate/expression_lowering.hpp"
#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace intermediate {

core::Result<Value::ID> ast_lowerer::lower_unary_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    const auto reference_kind = context.expressions.kind<frontend::ast::expr::Reference>();
    const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
    if (unary.operation == frontend::Token::Kind::punc_ampersand) {
        auto location = lower_lvalue(build, unary.operand);
        if (!location && unary.operand.kind == reference_kind)
            return lower_function_address(build, context.expressions.get<frontend::ast::expr::Reference>(unary.operand).name, expected, expression.span);
        if (!location) return std::unexpected(location.error());
        // Taking the address of a designation yields a pointer, including when
        // the designation is represented internally by a reference value.
        Type pointer = location->type;
        ++pointer.pointer_depth;
        pointer.set_mutable_pointee(!location->readonly);
        return qualify_reference(build, location->address, pointer, expression.span);
    }
    if (unary.operation == frontend::Token::Kind::punc_dollar) {
        auto source = relocate_location(build, unary.operand);
        if (!source) return std::unexpected(source.error());
        if (source->type.pointer_depth || builtin_kind(source->type) != frontend::Token::Kind::none) {
            auto value = make_value(build, source->type, expression.span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load; load.result = value;
            load.type = source->type; load.span = expression.span; load.arguments = {source->address};
            append_instruction(build, std::move(load));
            return value;
        }
        const auto destination = allocate_construction_storage(build, source->type, expression.span, true);
        return finish_move(build, source->type, destination, source->address, expression.span);
    }
    if (unary.operation == frontend::Token::Kind::punc_star) {
        auto operand = lower_expression(build, unary.operand);
        if (!operand) return operand;
        auto result = lower_dereference(build, *operand, expression.span);
        if (!result) return result;
        return read_designation(build, *result, expression.span);
    }
    if ((unary.operation == frontend::Token::Kind::punc_minus || unary.operation == frontend::Token::Kind::punc_plus) &&
        unary.operand.kind == context.expressions.kind<frontend::ast::expr::Integer>() &&
        !is_floating_literal(unary.operand) && is_integer_type(expected)) {
        const auto result = make_value(build, expected, expression.span);
        Function::Instruction literal {};
        literal.kind = Function::Instruction::Kind::Integer;
        literal.result = result;
        literal.type = expected;
        literal.span = expression.span;
        literal.integer = (unary.operation == frontend::Token::Kind::punc_minus ? "-" : "") +
            std::string(sources.identifier_table().find(context.expressions.get<frontend::ast::expr::Integer>(unary.operand).digits));
        append_instruction(build, std::move(literal));
        return result;
    }
    if (unary.operation == frontend::Token::Kind::punc_plusplus ||
        unary.operation == frontend::Token::Kind::punc_minusminus) {
        auto location = lower_lvalue(build, unary.operand);
        if (!location) return std::unexpected(location.error());
        if (location->readonly)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "increment through immutable designation"});
        const auto address = location->address;
        const auto operand_type = location->type;
        if (!is_integer_type(operand_type))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "increment requires an integer designation"});
        auto operand = make_value(build, operand_type, expression.span);
        Function::Instruction load {};
        load.kind = Function::Instruction::Kind::Load;
        load.result = operand;
        load.type = operand_type;
        load.span = expression.span;
        load.arguments = {address};
        append_instruction(build, std::move(load));

        const Value::ID one = make_value(build, operand_type, expression.span);
        Function::Instruction literal{};
        literal.kind = is_floating_type(operand_type) ? Function::Instruction::Kind::Floating : Function::Instruction::Kind::Integer;
        literal.result = one;
        literal.type = operand_type;
        literal.span = expression.span;
        literal.integer = "1";
        append_instruction(build, std::move(literal));

        const Value::ID result = make_value(build, operand_type, expression.span);
        Function::Instruction update{};
        update.kind = Function::Instruction::Kind::Binary;
        update.result = result;
        update.type = operand_type;
        update.span = expression.span;
        update.operation = unary.operation == frontend::Token::Kind::punc_plusplus
            ? frontend::Token::Kind::punc_plus : frontend::Token::Kind::punc_minus;
        update.operand_type = operand_type;
        update.arguments = {operand, one};
        append_instruction(build, std::move(update));

        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = operand_type;
        store.span = expression.span;
        store.arguments = {address, result};
        append_instruction(build, std::move(store));
        if (unary.postfix) return operand;
        build.designated_values.emplace(result, address);
        return result;
    }

    auto operand = lower_expression(build, unary.operand,
        unary.operation == frontend::Token::Kind::punc_exclamation
            ? builtin_type(frontend::Token::Kind::kw_bool)
            : ((unary.operation == frontend::Token::Kind::punc_minus || unary.operation == frontend::Token::Kind::punc_plus) &&
                is_floating_type(expected) ? expected : Type{}));
    if (!operand) {
        return std::unexpected(operand.error());
    }

    Type operand_type = build.value_types.at(*operand);
    if (unary.operation == frontend::Token::Kind::punc_tilde) {
        auto object_type = operand_type;
        if (object_type.reference_access) { object_type.remove_pointers(); object_type.reference_access = 0; }
        const auto* cls = program.find(object_type.class_type);
        if (!object_type.pointer_depth && cls && cls->builtin_type == frontend::Token::Kind::none &&
            !cls->result_type && !cls->array_element.class_type && !cls->function_signature) {
            auto receiver = operator_receiver(build, *operand, expression.span);
            if (!receiver) return std::unexpected(receiver.error());
            frontend::ast::expr::Call call{};
            call.source_name = sources.identifier_table().intern("operator~");
            auto result = lower_member_call(build, call, expression.span, {}, {}, {}, false, *receiver, true);
            if (!result) return result;
            return read_designation(build, *result, expression.span);
        }
    }
    if (const auto* def = program.find(operand_type.class_type); def && def->unscoped_enum && !operand_type.pointer_depth &&
        unary.operation != frontend::Token::Kind::punc_plusplus && unary.operation != frontend::Token::Kind::punc_minusminus) {
        operand_type = builtin_type(def->builtin_type);
        operand = convert_implicit(build, *operand, operand_type, expression.span);
        if (!operand) return operand;
    }
    if (const auto* def = program.find(operand_type.class_type); def && def->scoped_enum && !operand_type.pointer_depth &&
        unary.operation == frontend::Token::Kind::punc_tilde) {
        const Value::ID operands[] = {*operand};
        return lower_free_bitwise_operator(build, unary.operation, operands, expression.span);
    }
    if (const auto* def = program.find(operand_type.class_type); def && def->scoped_enum && !operand_type.pointer_depth)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "unary arithmetic on scoped enum is prohibited"});
    if (operand_type.pointer_depth && (unary.operation == frontend::Token::Kind::punc_plusplus ||
        unary.operation == frontend::Token::Kind::punc_minusminus || unary.operation == frontend::Token::Kind::punc_minus))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "invalid unary pointer arithmetic"});

    if (unary.operation == frontend::Token::Kind::punc_exclamation ||
        unary.operation == frontend::Token::Kind::punc_tilde) {
        const bool logical = unary.operation == frontend::Token::Kind::punc_exclamation;
        if (!logical && !is_integer_type(operand_type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "bitwise complement requires an integer"});
        Function::Instruction literal{};
        literal.kind = logical ? Function::Instruction::Kind::Boolean : Function::Instruction::Kind::Integer;
        literal.result = make_value(build, operand_type, expression.span);
        literal.type = operand_type;
        literal.span = expression.span;
        literal.boolean = true;
        literal.integer = "-1";
        const auto mask = literal.result;
        append_instruction(build, std::move(literal));
        Function::Instruction operation{};
        operation.kind = Function::Instruction::Kind::Binary;
        operation.result = make_value(build, operand_type, expression.span);
        operation.type = operand_type;
        operation.operand_type = operand_type;
        operation.operation = frontend::Token::Kind::punc_caret;
        operation.span = expression.span;
        operation.arguments = {*operand, mask};
        const auto result = operation.result;
        append_instruction(build, std::move(operation));
        return result;
    }

    if (unary.operation == frontend::Token::Kind::punc_plus) {
        return *operand;
    }

    if (unary.operation == frontend::Token::Kind::punc_minus) {
        const Value::ID zero = make_value(build, operand_type, expression.span);
        Function::Instruction literal{};
        literal.kind = is_floating_type(operand_type) ? Function::Instruction::Kind::Floating : Function::Instruction::Kind::Integer;
        literal.result = zero;
        literal.type = operand_type;
        literal.span = expression.span;
        literal.integer = is_floating_type(operand_type) ? "-0.0" : "0";
        append_instruction(build, std::move(literal));

        const Value::ID result = make_value(build, operand_type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::Binary;
        instruction.result = result;
        instruction.type = operand_type;
        instruction.span = expression.span;
        instruction.operation = frontend::Token::Kind::punc_minus;
        instruction.operand_type = operand_type;
        instruction.arguments = {zero, *operand};
        append_instruction(build, std::move(instruction));
        return result;
    }

    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, expression.span,
                                       "this unary operator is not lowerable yet"});
}

} // namespace intermediate
