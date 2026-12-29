#include "frontend/ast/expr/numeric.hpp"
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

core::Result<Value::ID> ast_lowerer::lower_conversion_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    const auto& conversion = context.expressions.get<frontend::ast::expr::Conversion>(expression);
    auto explicit_target = resolve_body_type(build, conversion.target, expression.span);
    if (!explicit_target) {
        return std::unexpected(explicit_target.error());
    }
    if (conversion.kind == frontend::ast::expr::ConversionKind::Explicit &&
        frontend::ast::is_meta_numeric(context, conversion.operand) && !explicit_target->pointer_depth) {
        auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(*explicit_target));
        if (bits || is_floating_type(*explicit_target)) {
            try {
                auto meta = frontend::ast::evaluate_meta_numeric(context, sources.identifier_table(), conversion.operand);
                if (!meta.boolean) {
                    Function::Instruction instruction {};
                    instruction.kind = bits ? Function::Instruction::Kind::Integer : Function::Instruction::Kind::Floating;
                    instruction.type = *explicit_target;
                    instruction.span = expression.span;
                    instruction.integer = bits ? meta.converted_integer(bits, signed_type, true) : meta.decimal();
                    instruction.result = make_value(build, *explicit_target, expression.span);
                    auto result = instruction.result;
                    append_instruction(build, std::move(instruction));
                    return result;
                }
            } catch (const std::exception& e) {
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, e.what()});
            }
        }
    }
    Type literal_context{};
    if (conversion.operand.kind == context.expressions.kind<frontend::ast::expr::Nullptr>()) {
        literal_context = explicit_target->pointer_depth ? *explicit_target : builtin_type(frontend::Token::Kind::kw_void, 1);
    } else if (is_floating_literal(conversion.operand)) {
        literal_context = is_floating_type(*explicit_target) ? *explicit_target : builtin_type(frontend::Token::Kind::kw_f64);
    } else if (conversion.kind == frontend::ast::expr::ConversionKind::Explicit &&
               conversion.operand.kind == context.expressions.kind<frontend::ast::expr::Integer>() &&
               !is_floating_literal(conversion.operand) && is_integer_type(*explicit_target)) {
        // Preserve the literal before conversion, rather than materializing it as i32.
        // A wide source also preserves the modulo semantics of explicit unsigned casts.
        literal_context = builtin_type(frontend::Token::Kind::kw_u128);
    }
    auto operand = lower_expression(build, conversion.operand, literal_context);
    if (!operand) return std::unexpected(operand.error());
    const Type source_type = build.value_types.at(*operand);
    const Type target_type = conversion.kind == frontend::ast::expr::ConversionKind::Explicit
        ? *explicit_target : (expected == Type{} ? source_type : expected);
    if (find_lambda(source_type) && target_type.pointer_depth == 1) {
        const auto* def = program.find(target_type.class_type);
        if (def && def->function_signature) return lambda_address(build, source_type, target_type, expression.span);
    }
    // A visible conversion function explicitly associated with a primitive
    // source type participates in explicit casts. The exact declared
    // source/target pair is selected before built-in conversion fallback.
    if (conversion.kind == frontend::ast::expr::ConversionKind::Explicit &&
        source_type != target_type && !source_type.pointer_depth) {
        const auto* source = program.find(source_type.class_type);
        if (source && !source->declaration.index && source->builtin_type != frontend::Token::Kind::none &&
            source->builtin_type != frontend::Token::Kind::kw_void) {
            auto selected = select_conversion_function(source_type, target_type, expression.span, false);
            if (!selected) return std::unexpected(selected.error());
            if (*selected) return lower_class_conversion(build, *operand, target_type, expression.span, false);
        }
    }
    const auto* source_def = program.find(source_type.class_type);
    const auto* target_def = program.find(target_type.class_type);
    const bool source_enum = source_def && source_def->scoped_enum && !source_type.pointer_depth;
    const bool target_enum = target_def && target_def->scoped_enum && !target_type.pointer_depth;
    if (source_type != target_type && !source_type.pointer_depth && !target_type.pointer_depth && source_def && target_def &&
        (source_def->scoped_enum || source_def->unscoped_enum) && (target_def->scoped_enum || target_def->unscoped_enum))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "direct conversion between distinct enumerations"});
    if (source_type != target_type && (source_enum || target_enum) &&
        conversion.kind != frontend::ast::expr::ConversionKind::Explicit)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "enum conversion requires an explicit cast"});
    if (source_type != target_type &&
        ((source_enum && !target_enum && !is_integer_type(target_type)) || (target_enum && !source_enum && !is_integer_type(source_type))))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "scoped enum conversion requires an integer type"});
    const bool source_pointer = source_type.pointer_depth && !source_type.reference_access;
    const bool target_pointer = target_type.pointer_depth && !target_type.reference_access;
    if (source_pointer && target_pointer) {
        const bool grants_access = source_type.pointer_depth == target_type.pointer_depth
            ? (target_type.mutable_pointers & ~source_type.mutable_pointers) != 0
            : target_type.mutable_pointee() && !source_type.mutable_pointee();
        if (grants_access)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "pointer cast cannot remove readonly qualification"});
    }
    const bool pointer_integer = (source_pointer && is_integer_type(target_type)) ||
                                 (target_pointer && is_integer_type(source_type));
    const bool pointer_truth = source_pointer && target_type == builtin_type(frontend::Token::Kind::kw_bool);
    if (pointer_integer && conversion.kind != frontend::ast::expr::ConversionKind::Explicit) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "pointer/integer conversion requires an explicit cast"});
    }
    if (conversion.kind == frontend::ast::expr::ConversionKind::Explicit && source_type != target_type &&
        ((!source_type.pointer_depth && source_def && source_def->builtin_type == frontend::Token::Kind::none &&
          source_def->declaration.index) ||
         (!target_type.pointer_depth && target_def && target_def->builtin_type == frontend::Token::Kind::none &&
          !target_def->result_type && !target_def->function_signature))) {
        return lower_class_conversion(build, *operand, target_type, expression.span);
    }
    if (source_pointer != target_pointer && !pointer_integer && !pointer_truth) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "invalid pointer conversion"});
    }
    if (!(source_pointer && target_pointer) && !pointer_integer && !pointer_truth &&
        (builtin_kind(source_type) == frontend::Token::Kind::none || builtin_kind(target_type) == frontend::Token::Kind::none)) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, expression.span,
                                           "class conversions are not represented in the current IR"});
    }

    if (conversion.kind == frontend::ast::expr::ConversionKind::Identity) {
        if (source_type != target_type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "identity conversion changes the value type"});
        }

        return *operand;
    }

    const Value::ID result = make_value(build, target_type, expression.span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::Conversion;
    instruction.result = result;
    instruction.type = target_type;
    instruction.span = expression.span;
    instruction.conversion = conversion.kind == frontend::ast::expr::ConversionKind::Explicit
        ? Function::Instruction::ConversionKind::Explicit : Function::Instruction::ConversionKind::NumericPromotion;
    instruction.operand_type = source_type;
    instruction.arguments.push_back(*operand);
    append_instruction(build, std::move(instruction));
    return result;
}

} // namespace intermediate
