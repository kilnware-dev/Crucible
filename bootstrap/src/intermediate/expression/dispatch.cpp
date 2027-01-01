#include "frontend/ast/expr/numeric.hpp"
#include "frontend/narrow_string.hpp"
#include "frontend/wide_string.hpp"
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

#include <algorithm>
#include "core/integer_literal.hpp"
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/SmallString.h>
#include <string>
#include <string_view>
#include <utility>

namespace intermediate {

core::Result<Value::ID> ast_lowerer::lower_associated_block(FunctionBuild& build,
    frontend::ast::Expression::ID expression) {
    using I = Function::Instruction;
    const auto& associated = context.expressions.get<frontend::ast::expr::AssociatedBlock>(expression);
    auto operand = lower_expression(build, associated.operand);
    if (!operand) return std::unexpected(operand.error());
    auto invalid = [&]() {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "associated block requires a fresh class object value"});
    };
    if (!*operand || build.designated_values.contains(*operand)) return invalid();
    const auto type = build.value_types.at(*operand);
    const auto* definition = program.find(type.class_type);
    if (type.pointer_depth || type.reference_access || !definition ||
        definition->builtin_type != frontend::Token::Kind::none ||
        definition->result_type || definition->array_element.class_type || definition->function_signature)
        return invalid();

    consume_associated_value(build, *operand, expression.span);
    auto pointer = type;
    ++pointer.pointer_depth;
    Value::ID address{};
    if (auto storage = build.construction_storage.find(*operand); storage != build.construction_storage.end()) {
        address = storage->second;
        if (build.failure_storage.contains(address))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "associated block on failure payload storage is not supported"});
        build.construction_storage.erase(storage);
    } else {
        address = make_value(build, pointer, expression.span);
        I allocate{};
        allocate.kind = I::Kind::Allocate; allocate.result = address;
        allocate.type = pointer; allocate.operand_type = type; allocate.span = expression.span;
        append_instruction(build, std::move(allocate));
        I store{};
        store.kind = I::Kind::Store; store.type = type; store.span = expression.span;
        store.arguments = {address, *operand};
        append_instruction(build, std::move(store));
    }

    // The owner is outside the compound statement's local scope. The lexical
    // receiver borrows the same address; it does not acquire destruction rights.
    const auto scope = build.scopes.size();
    build.scopes.emplace_back();
    build.scopes.back().push_back(LocalBinding{{}, {}, address, type});
    build.scopes.back().push_back(LocalBinding{sources.identifier_table().intern("this"), {}, address,
        type, false, true});
    const bool permits_exit = build.expression_temporaries.empty();
    build.associated_scopes.push_back({scope, permits_exit});
    const bool saved_readonly = build.readonly_receiver;
    build.readonly_receiver = false;

    // Statements in the compound statement have their own full expressions.
    // In particular, do not clean an enclosing call's temporary receivers here.
    const auto saved_depth = build.expression_depth;
    const auto saved_floor = build.expression_temporary_floor;
    auto saved_temporaries = std::move(build.expression_temporaries);
    build.expression_temporaries.clear();
    build.expression_depth = 0;
    build.expression_temporary_floor = 0;
    const bool saved_root = build.root_block_pending;
    build.root_block_pending = false;
    auto body = lower_statement(build, associated.body);
    build.root_block_pending = saved_root;
    build.expression_depth = saved_depth;
    build.expression_temporary_floor = saved_floor;
    build.expression_temporaries = std::move(saved_temporaries);
    build.readonly_receiver = saved_readonly;
    build.associated_scopes.pop_back();
    build.scopes.pop_back();
    if (!body) return std::unexpected(body.error());
    if (build.function.blocks.at(build.current_block.index()).terminator.kind !=
        Function::BasicBlock::Terminator::Kind::None) {
        if (permits_exit) return Value::ID{};
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "associated block must complete normally to produce its value"});
    }

    // Reload after executing the body and cleaning its locals. Keep the physical
    // construction storage for the destination or standalone cleanup.
    const auto result = make_value(build, type, expression.span);
    I load{};
    load.kind = I::Kind::Load; load.type = type; load.result = result;
    load.span = expression.span; load.arguments = {address};
    append_instruction(build, std::move(load));
    build.construction_storage.emplace(result, address);
    // Nested evaluations may be skipped or interrupted. Only a value reaching
    // an ownership boundary is discharged. The hoisted activity flag protects
    // paths that did not construct this receiver.
    if (build.expression_depth > 1)
        build.associated_temporaries.emplace(result, register_expression_temporary(build, type, address, expression.span));
    return result;
}


core::Result<Value::ID> ast_lowerer::lower_expression_raw(FunctionBuild& build, frontend::ast::Expression::ID expression,
                                                       Type expected) {
    const auto& interner = sources.identifier_table();
    if (expression.kind == context.expressions.kind<frontend::ast::expr::LiteralInvocation>()) {
        auto expanded = expand_literal_function(build, expression);
        if (!expanded) return std::unexpected(expanded.error());
        const auto previous_root = build.temporary_scope_root;
        if (previous_root.kind == expression.kind && previous_root.index == expression.index)
            build.temporary_scope_root = *expanded;
        auto result = lower_expression_body(build, *expanded, expected);
        build.temporary_scope_root = previous_root;
        return result;
    }
    if (expression.kind == context.expressions.kind<frontend::ast::expr::MetaIntrinsic>())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "meta intrinsic requires compile-time literal function execution"});
    // Scalar value arguments and elements of value packs share the same
    // canonical little-endian representation. Decode the complete value
    // at its nominal type's width rather than going through a host integer.
    const auto lower_template_value = [&](const TemplateArgument& argument) -> core::Result<Value::ID> {
        auto type = materialize_type(argument.type, expression.span);
        if (!type) return std::unexpected(type.error());
        if (argument.pointer) {
            if (type->pointer_depth != 1 || type->reference_access || type->mutable_pointee() ||
                builtin_kind(*type) != frontend::Token::Kind::kw_char)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "invalid symbolic pointer template argument"});
            auto result = make_value(build, *type, expression.span);
            Function::Instruction constant{};
            constant.kind = argument.pointer->null ? Function::Instruction::Kind::NullPointer : Function::Instruction::Kind::String;
            constant.result = result; constant.type = *type; constant.span = expression.span;
            constant.pointer_constant = argument.pointer;
            append_instruction(build, std::move(constant));
            return result;
        }
        if (builtin_kind(*type) == frontend::Token::Kind::kw_bool && !type->pointer_depth && !type->reference_access) {
            if (argument.value.size() != 1 || argument.value.front() > 1)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "invalid Boolean value template argument representation"});
            auto result = make_value(build, *type, expression.span);
            Function::Instruction constant{};
            constant.kind = Function::Instruction::Kind::Boolean;
            constant.result = result; constant.type = *type; constant.span = expression.span;
            constant.boolean = argument.value.front() != 0;
            append_instruction(build, std::move(constant));
            return result;
        }
        const auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(*type));
        if (!bits || type->pointer_depth || type->reference_access || argument.value.size() != bits / 8)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "invalid integral value template argument representation"});
        llvm::APInt number(bits, 0);
        for (usize byte = 0; byte < argument.value.size(); ++byte)
            number |= llvm::APInt(bits, argument.value[byte]).shl(static_cast<unsigned>(byte * 8));
        llvm::SmallString<48> digits;
        number.toString(digits, 10, signed_type);
        auto result = make_value(build, *type, expression.span);
        Function::Instruction constant{};
        constant.kind = Function::Instruction::Kind::Integer;
        constant.result = result;
        constant.type = *type;
        constant.span = expression.span;
        constant.integer = digits.str().str();
        append_instruction(build, std::move(constant));
        return result;
    };
    if (expression.kind == context.expressions.kind<frontend::ast::expr::AssociatedBlock>()) {
        if (expected.reference_access)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "associated block result is an owned value, not a reference"});
        return lower_associated_block(build, expression);
    }
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Lambda>())
        return lower_lambda(build, expression);
    if (expected.reference_access) return bind_reference(build, expression, expected);
    const auto integer_kind = context.expressions.kind<frontend::ast::expr::Integer>();
    const auto boolean_kind = context.expressions.kind<frontend::ast::expr::Boolean>();
    const auto nullptr_kind = context.expressions.kind<frontend::ast::expr::Nullptr>();
    const auto string_kind = context.expressions.kind<frontend::ast::expr::String>();
    const auto reference_kind = context.expressions.kind<frontend::ast::expr::Reference>();
    const auto member_kind = context.expressions.kind<frontend::ast::expr::MemberAccess>();
    const auto subscript_kind = context.expressions.kind<frontend::ast::expr::Subscript>();
    const auto call_kind = context.expressions.kind<frontend::ast::expr::Call>();
    const auto new_kind = context.expressions.kind<frontend::ast::expr::New>();
    const auto binary_kind = context.expressions.kind<frontend::ast::expr::Binary>();
    const auto conversion_kind = context.expressions.kind<frontend::ast::expr::Conversion>();
    const auto size_of_kind = context.expressions.kind<frontend::ast::expr::SizeOf>();
    const auto align_of_kind = context.expressions.kind<frontend::ast::expr::AlignOf>();
    const auto unary_kind = context.expressions.kind<frontend::ast::expr::Unary>();
    const auto result_dispatch_kind = context.expressions.kind<frontend::ast::expr::ResultDispatch>();
    if (frontend::ast::is_meta_numeric(context, expression)) {
        try {
            const auto meta = frontend::ast::evaluate_meta_numeric(context, interner, expression);
            Type type = expected;
            if (meta.boolean) type = builtin_type(frontend::Token::Kind::kw_bool);
            else if (type == Type{}) type = builtin_type(frontend::Token::Kind::kw_i32);
            Function::Instruction instruction {};
            instruction.type = type;
            instruction.span = expression.span;
            if (meta.boolean) {
                instruction.kind = Function::Instruction::Kind::Boolean;
                instruction.boolean = !meta.numerator.isZero();
            } else if (is_floating_type(type)) {
                instruction.kind = Function::Instruction::Kind::Floating;
                instruction.integer = meta.decimal();
            } else {
                auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(type));
                const auto* definition = program.find(type.class_type);
                if (!bits || type.pointer_depth || (definition && (definition->scoped_enum || definition->unscoped_enum)))
                    throw std::invalid_argument("numeric literal requires a concrete numeric context");
                instruction.kind = Function::Instruction::Kind::Integer;
                instruction.integer = meta.converted_integer(bits, signed_type);
            }
            instruction.result = make_value(build, type, expression.span);
            auto result = instruction.result;
            append_instruction(build, std::move(instruction));
            return result;
        } catch (const std::exception& e) {
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, e.what()});
        }
    }
    if (expression.kind == result_dispatch_kind) {
        return lower_result_dispatch(build, context.expressions.get<frontend::ast::expr::ResultDispatch>(expression),
                                     expression.span, expected);
    }
    if (expression.kind == context.expressions.kind<frontend::ast::expr::CountOf>()) {
        const auto name = context.expressions.get<frontend::ast::expr::CountOf>(expression).pack;
        auto count = pack_cardinality(name, {build.template_arguments, build.template_parameters, build.owner_class}, expression.span);
        if (!count) return std::unexpected(count.error());
        const Type type = builtin_type(frontend::Token::Kind::kw_usize);
        if (expected != Type{} && expected != type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "pack cardinality requires usize"});
        const auto result = make_value(build, type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::Integer;
        instruction.result = result;
        instruction.type = type;
        instruction.span = expression.span;
        instruction.integer = std::to_string(*count);
        append_instruction(build, std::move(instruction));
        return result;
    }
    if (expression.kind == size_of_kind || expression.kind == align_of_kind) {
        const frontend::ast::Type::ID operand_syntax = expression.kind == size_of_kind
            ? context.expressions.get<frontend::ast::expr::SizeOf>(expression).type
            : context.expressions.get<frontend::ast::expr::AlignOf>(expression).type;
        auto operand_type = resolve_body_type(build, operand_syntax, expression.span);
        if (!operand_type) {
            return std::unexpected(operand_type.error());
        }

        if (auto completed = complete_class(*operand_type, expression.span); !completed) return std::unexpected(completed.error());
        if (is_void_type(*operand_type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "cannot measure void"});

        const Type result_type = builtin_type(frontend::Token::Kind::kw_usize);
        if (result_type == Type{} || (expected != Type{} && expected != result_type)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "type query result requires usize"});
        }

        const Value::ID result = make_value(build, result_type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = expression.kind == size_of_kind
            ? Function::Instruction::Kind::SizeOf : Function::Instruction::Kind::AlignOf;
        instruction.result = result;
        instruction.type = result_type;
        instruction.operand_type = *operand_type;
        instruction.span = expression.span;
        append_instruction(build, std::move(instruction));
        return result;
    }

    if (expression.kind == unary_kind) {
        return lower_unary_expression(build, expression, expected);
    }

    if (expression.kind == new_kind) {
        return lower_placement_construction(build, context.expressions.get<frontend::ast::expr::New>(expression),
                                            expression.span);
    }

    if (expression.kind == boolean_kind) {
        const auto& literal = context.expressions.get<frontend::ast::expr::Boolean>(expression);
        const Type type = builtin_type(frontend::Token::Kind::kw_bool);
        if (expected != Type{} && expected != type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "boolean literal has the wrong type"});
        }

        const Value::ID result = make_value(build, type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::Boolean;
        instruction.result = result;
        instruction.type = type;
        instruction.span = expression.span;
        instruction.boolean = literal.value;
        append_instruction(build, std::move(instruction));
        return result;
    }
    if (expression.kind == nullptr_kind) {
        if (expected.pointer_depth == 0) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "nullptr requires a pointer context"});
        }

        const Value::ID result = make_value(build, expected, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::NullPointer;
        instruction.result = result;
        instruction.type = expected;
        instruction.span = expression.span;
        append_instruction(build, std::move(instruction));
        return result;
    }
    if (expression.kind == string_kind) {
        const auto& string = context.expressions.get<frontend::ast::expr::String>(expression);
        if (string.decoded) {
            const auto type = builtin_type(frontend::Token::Kind::kw_char, 1);
            auto result = make_value(build, type, expression.span);
            Function::Instruction constant{};
            constant.kind = Function::Instruction::Kind::String;
            constant.result = result; constant.type = type; constant.span = expression.span;
            constant.pointer_constant = PointerConstant{.code_units = *string.decoded,
                .source_file = expression.span.file, .source_offset = expression.span.offset};
            append_instruction(build, std::move(constant));
            return result;
        }
        const auto spelling = interner.find(string.value);
        const auto encoding = frontend::string_literal_encoding(spelling);
        // Reject malformed narrow code units while checking the program, not
        // only when the backend emits a storage object for this expression.
        if (encoding == frontend::StringLiteralEncoding::narrow && !frontend::decode_narrow_string(spelling))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "invalid narrow string literal code-unit encoding"});
        const bool wide=frontend::utf16_string_literal(spelling);
        if (encoding==frontend::StringLiteralEncoding::wide &&
            (wide?!frontend::decode_wide_string_units(spelling):!frontend::decode_wide_string_bytes(spelling)))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError,expression.span,
                "invalid wide string literal code-unit encoding"});
        if (encoding == frontend::StringLiteralEncoding::unrecognized)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "invalid string literal encoding prefix"});
        const auto type = builtin_type(wide ? frontend::Token::Kind::kw_wchar : frontend::Token::Kind::kw_char, 1);
        const Value::ID result = make_value(build, type, expression.span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::String;
        instruction.result = result;
        instruction.type = type;
        instruction.span = expression.span;
        instruction.string_literal = std::string{interner.find(string.value)};
        append_instruction(build, std::move(instruction));
        return result;
    }
    SubscriptReceiver subscript_receiver;
    if (expression.kind == subscript_kind) {
        const auto& subscript = context.expressions.get<frontend::ast::expr::Subscript>(expression);
        if (subscript.object.kind == reference_kind) {
            const auto name = context.expressions.get<frontend::ast::expr::Reference>(subscript.object).name;
            for (usize i = 0; i < build.template_parameters.size() && i < build.template_arguments.size(); ++i) {
                if (build.template_parameters[i].name != name ||
                    build.template_parameters[i].kind != frontend::ast::TemplateParameterList::Parameter::Kind::Value ||
                    build.template_arguments[i].kind != TemplateArgument::Kind::Pack) continue;
                if (!frontend::ast::is_meta_numeric(context, subscript.index))
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "pack index must be a compile-time integer"});
                usize index{};
                try {
                    const auto numeric = frontend::ast::evaluate_meta_numeric(context, interner, subscript.index);
                    const auto digits = numeric.converted_integer(64, false);
                    index = std::stoull(digits);
                } catch (const std::exception&) {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "invalid pack index"});
                }
                const auto& pack = build.template_arguments[i].elements;
                if (index >= pack.size() || pack[index].kind != TemplateArgument::Kind::Value)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "pack index is out of bounds"});
                return lower_template_value(pack[index]);
            }
        }
        auto overloaded = lower_class_subscript(build, expression, subscript_receiver);
        if (!overloaded) return std::unexpected(overloaded.error());
        if (overloaded->has_value()) {
            const auto value = **overloaded;
            if (!value || build.raised_outcomes.contains(value)) return value;
            Type type = build.value_types.at(value);
            if (!type.reference_access) return value;
            const bool readonly = type.reference_access == 1;
            type.reference_access = 0;
            type.remove_pointers();
            const auto loaded = make_value(build, type, expression.span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load; load.result = loaded;
            load.type = type; load.arguments = {value}; load.span = expression.span;
            append_instruction(build, std::move(load));
            build.designated_values.emplace(loaded, value);
            if (readonly) build.readonly_designations.insert(loaded);
            return loaded;
        }
    }
    if (expression.kind == member_kind && build.function.abstract_contract) {
        // Direct opaque-handle fields remain proof-only facts. An explicit
        // native pointer member chain is ordinary checked record inspection.
        auto member_expression=expression;
        bool native_record=false;
        while (member_expression.kind==member_kind) {
            const auto member=context.expressions.get<frontend::ast::expr::MemberAccess>(member_expression);
            native_record |= member.indirect;
            member_expression=member.object;
        }
        if (!native_record) return lower_abstract_field(build,expression);
    }
    if (expression.kind == member_kind || expression.kind == subscript_kind) {
        auto lvalue = lower_lvalue(build, expression, {}, expression.kind == subscript_kind ? &subscript_receiver : nullptr);
        if (!lvalue) {
            return std::unexpected(lvalue.error());
        }

        const Value::ID result = make_value(build, lvalue->type, expression.span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.result = result;
        load.type = lvalue->type;
        load.span = expression.span;
        load.arguments.push_back(lvalue->address);
        append_instruction(build, std::move(load));
        build.designated_values.emplace(result, lvalue->address);
        if (lvalue->readonly) build.readonly_designations.insert(result);
        return result;
    }
    if (expression.kind == reference_kind) {
        const auto& reference = context.expressions.get<frontend::ast::expr::Reference>(expression);
        if (const auto* binding = lookup_local(build.scopes, build.lookup_scope_floor, reference.name, LocalLookupMode::read)) {
            sources.mark(expression.span, reference.name, binding->parameter ? core::SemanticKind::parameter : core::SemanticKind::variable, false, binding->declaration, type_definition(binding->type));
            if (binding->relocated)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "use of relocated binding"});
            if (!binding->address) {
                if (binding->borrowed) build.designated_values.try_emplace(binding->value);
                return binding->value;
            }

            const Value::ID result = make_value(build, binding->type, expression.span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load;
            load.result = result;
            load.type = binding->type;
            load.span = expression.span;
            const auto designation=snapshot_owned_local_address(build,binding->address,expression.span);
            load.arguments.push_back(designation);
            append_instruction(build, std::move(load));
            build.designated_values.emplace(result, designation);
            if (binding->readonly) build.readonly_designations.insert(result);
            const auto* def = program.find(binding->type.class_type);
            if (expected != Type{} && expected != binding->type && !binding->type.pointer_depth && def && def->unscoped_enum)
                return convert_implicit(build, result, expected, expression.span);
            return result;
        }

        for (usize n = build.template_parameters.size(); n > 0; --n) {
            const usize i = n - 1;
            if (build.template_parameters[i].name != reference.name) continue;
            if (i >= build.template_arguments.size() || build.template_arguments[i].kind != TemplateArgument::Kind::Value) break;
            // The substituted parameter denotes a concrete value, not an
            // untyped literal. Preserve its declared type here, then let the
            // outer expression apply the same conversion rules as any value.
            return lower_template_value(build.template_arguments[i]);
        }

        auto constant = lookup_constant(reference.name, build.function.name, expression.span);
        if (!constant) return std::unexpected(constant.error());
        if (*constant) {
            auto evaluated = evaluate_constant(**constant);
            if (!evaluated) return std::unexpected(evaluated.error());
            const auto& declared = context.qualified_constants.at(**constant);
            sources.mark(expression.span, declared.name, core::SemanticKind::variable, false,
                sources.declaration_name(declared.span, declared.name, core::SemanticKind::variable),
                type_definition(evaluated->type));
            const auto result = make_value(build, evaluated->type, expression.span);
            Function::Instruction instruction {};
            instruction.kind = evaluated->pointer ? (evaluated->pointer->null ? Function::Instruction::Kind::NullPointer : Function::Instruction::Kind::String)
                : evaluated->type == builtin_type(frontend::Token::Kind::kw_bool) ? Function::Instruction::Kind::Boolean : Function::Instruction::Kind::Integer;
            instruction.pointer_constant = evaluated->pointer;
            instruction.result = result;
            instruction.type = evaluated->type;
            instruction.span = expression.span;
            instruction.boolean = evaluated->integer != "0";
            instruction.integer = evaluated->integer;
            append_instruction(build, std::move(instruction));
            return result;
        }
        auto global = lookup_global(build, reference.name, expression.span);
        if (!global) return std::unexpected(global.error());
        if (*global) {
            const auto location = **global;
            auto value = make_value(build, location.type, expression.span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load;
            load.result = value;
            load.type = location.type;
            load.arguments = {location.address};
            load.span = expression.span;
            append_instruction(build, std::move(load));
            build.designated_values.emplace(value, location.address);
            return value;
        }

        if (const auto* def = program.find(expected.class_type); def && def->function_signature && expected.pointer_depth == 1)
            return lower_function_address(build, reference.name, expected, expression.span);

        const std::string_view qualified_name{interner.find(reference.name)};
        const auto& enum_declarations = context.declarations.pool<frontend::ast::decl::Class>();
        const frontend::ast::decl::Class* enum_owner = nullptr;
        std::string enum_value;
        usize best_rank = 0;
        bool ambiguous = false;
        std::string function_name{interner.find(build.function.name)};
        if (build.lookup_scope_floor) {
            for (const auto& declaration : context.declarations.pool<frontend::ast::decl::Function>())
                if (declaration.span.file == expression.span.file && declaration.span.offset <= expression.span.offset &&
                    expression.span.offset - declaration.span.offset < declaration.span.length) {
                    function_name = interner.find(declaration.name);
                    break;
                }
        }
        for (const auto& decl : enum_declarations) {
            if (!decl.unscoped_enum || decl.incomplete) continue;
            const auto full = interner.find(decl.name);
            auto split = full.rfind("::");
            std::string prefix = split == std::string_view::npos ? std::string{} : std::string(full.substr(0, split + 2));
            for (const auto& [name, value] : decl.enumerators) {
                std::string member{interner.find(name)};
                usize rank = 0;
                if (qualified_name == prefix + member) rank = 1;
                if (qualified_name == member && !prefix.empty() && function_name.starts_with(prefix))
                    rank = prefix.size() + 1;
                if (!rank) continue;
                frontend::ast::Declaration::ID id{context.declarations.kind<frontend::ast::decl::Class>(),
                    frontend::ast::Declaration::Index{static_cast<u32>(decl.id.index() + 1)}, decl.span};
                if (!declaration_is_visible(id, expression.span.file, expression.span.offset)) continue;
                if (rank == best_rank) ambiguous = true;
                if (rank > best_rank) {
                    enum_owner = &decl;
                    enum_value = value;
                    best_rank = rank;
                    ambiguous = false;
                }
            }
        }
        if (ambiguous)
            return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, expression.span, "ambiguous unscoped enumerator"});
        if (enum_owner) {
            InstanceKey key{};
            key.declaration = {context.declarations.kind<frontend::ast::decl::Class>(),
                frontend::ast::Declaration::Index{static_cast<u32>(enum_owner->id.index() + 1)}};
            key.definition_lookup = {enum_owner->span.file, enum_owner->span.offset};
            auto [request, inserted] = request_instance(std::move(key), expression.span);
            Type type{ensure_class_slot(request), 0};
            const auto value = make_value(build, type, expression.span);
            Function::Instruction constant{};
            constant.kind = Function::Instruction::Kind::Integer;
            constant.result = value;
            constant.type = type;
            constant.integer = enum_value;
            constant.span = expression.span;
            append_instruction(build, std::move(constant));
            if (expected != Type{} && expected != type) return convert_implicit(build, value, expected, expression.span);
            return value;
        }
        const usize separator = qualified_name.rfind("::");
        if (separator != std::string_view::npos) {
            const std::string spelling{qualified_name.substr(0, separator)};
            const std::string constant_name{qualified_name.substr(separator + 2)};
            std::string class_name = spelling;
            // Relative type qualifiers follow the same enclosing-scope walk
            // as other named types and globals. E.g. in std::atomic::fence,
            // order::seq_cst names std::atomic::order::seq_cst.
            auto scope = function_name;
            auto parent = scope.rfind("::");
            scope = parent == std::string::npos ? "" : scope.substr(0, parent + 2);
            while (!scope.empty()) {
                const auto candidate = scope + spelling;
                const auto kind = context.declarations.kind<frontend::ast::decl::Class>();
                bool visible = false;
                for (usize index = 0; index < enum_declarations.size(); ++index) {
                    const auto& decl = enum_declarations[index];
                    if (decl.specialization || interner.find(decl.name) != candidate) continue;
                    if (declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, decl.span},
                            expression.span.file, expression.span.offset)) {
                        visible = true;
                        break;
                    }
                }
                if (visible) { class_name = candidate; break; }
                scope.resize(scope.size() - 2);
                parent = scope.rfind("::");
                scope = parent == std::string::npos ? "" : scope.substr(0, parent + 2);
            }
            // An enum may first be used through a qualified enumerator, before
            // any declaration has required its underlying nominal type.
            const auto& declarations = context.declarations.pool<frontend::ast::decl::Class>();
            for (usize index = 0; index < declarations.size(); ++index) {
                const auto& decl = declarations[index];
                if (decl.enum_base == frontend::Token::Kind::none || decl.unscoped_enum || decl.incomplete || interner.find(decl.name) != class_name) continue;
                frontend::ast::Declaration::ID id{context.declarations.kind<frontend::ast::decl::Class>(),
                    frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, decl.span};
                if (!declaration_is_visible(id, expression.span.file, expression.span.offset)) continue;
                InstanceKey key{};
                key.declaration = {id.kind, id.index};
                key.definition_lookup = {decl.span.file, decl.span.offset};
                auto [request, inserted] = request_instance(std::move(key), expression.span);
                ensure_class_slot(request);
            }

            for (const ClassDefinition& definition : program.classes) {
                if (definition.unscoped_enum || interner.find(definition.name) != class_name) {
                    continue;
                }
                if (definition.declaration.index &&
                    !declaration_is_visible(definition.declaration, expression.span.file, expression.span.offset)) {
                    continue;
                }

                for (const ClassDefinition::Constant& constant : definition.constants) {
                    if (interner.find(constant.name) != constant_name) {
                        continue;
                    }
                    sources.mark(expression.span, constant.name, core::SemanticKind::enum_member, false,
                        sources.declaration_name(definition.span, constant.name, core::SemanticKind::enum_member),
                        type_definition(constant.type));
                    if (expected != Type{} && expected != constant.type) {
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                                           "static constant has the wrong type"});
                    }

                    const Value::ID result = make_value(build, constant.type, expression.span);
                    Function::Instruction instruction{};
                    instruction.kind = Function::Instruction::Kind::Integer;
                    instruction.result = result;
                    instruction.type = constant.type;
                    instruction.span = expression.span;
                    instruction.integer = constant.integer;
                    append_instruction(build, std::move(instruction));
                    return result;
                }
            }
        }

        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "unknown local name '" + std::string{interner.find(reference.name)} + "'"});
    }

    if (expression.kind == binary_kind) {
        return lower_binary_expression(build, expression, expected);
    }

    if (expression.kind == conversion_kind) {
        return lower_conversion_expression(build, expression, expected);
    }

    if (expression.kind == call_kind) {
        return lower_call_expression(build, expression, expected);
    }
    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, expression.span, "expression kind is not lowerable yet"});
}

} // namespace intermediate
