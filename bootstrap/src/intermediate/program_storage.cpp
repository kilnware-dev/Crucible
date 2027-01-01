#include "intermediate/ast_lowerer.hpp"
#include "intermediate/source_global_projection.hpp"
#include "intermediate/attribute_value.hpp"
#include "intermediate/debug_view.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/meta.hpp"
#include "frontend/ast/stmt/conditional.hpp"
#include "frontend/ast/stmt/expression.hpp"
#include "intermediate/expression_lowering.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/numeric.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/narrow_string.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "core/integer_literal.hpp"
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>
#include <functional>

#include <algorithm>
#include <string>

namespace intermediate {

core::Result<std::optional<usize>> ast_lowerer::lookup_constant(IdentifierTable::Symbol name,
    IdentifierTable::Symbol enclosing, SourceSpan span) {
    auto& names = sources.identifier_table();
    const std::string spelling(names.find(name));
    std::string scope(names.find(enclosing));
    auto separator = scope.rfind("::");
    scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    for (;;) {
        std::optional<usize> result;
        const auto candidate = scope + spelling;
        for (usize index = 0; index < context.qualified_constants.size(); ++index) {
            const auto& constant = context.qualified_constants[index];
            if (names.find(constant.name) != candidate ||
                !frontend::declaration_visible_at(sources, constant.span, constant.exported, span, true)) continue;
            if (result)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "ambiguous qualified constant"});
            result = index;
        }
        // A nearer ordinary variable stops lookup of an outer meta constant.
        for (const auto& global : context.globals) {
            if (names.find(global.name) == candidate &&
                frontend::declaration_visible_at(sources, global.declaration.span, global.exported, span, true)) {
                if (result)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "ambiguous constant and variable name"});
                return std::optional<usize>{};
            }
        }
        if (result || scope.empty()) return result;
        scope.resize(scope.size() - 2);
        separator = scope.rfind("::");
        scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    }
}

core::Result<void> ast_lowerer::validate_constants() {
    constant_values.resize(context.qualified_constants.size());
    evaluating_constants.resize(context.qualified_constants.size(), false);
    for (usize index = 0; index < context.qualified_constants.size(); ++index) {
        const auto& constant = context.qualified_constants[index];
        for (usize prior = 0; prior < index; ++prior) {
            const auto& previous = context.qualified_constants[prior];
            if (previous.name == constant.name &&
                (frontend::declaration_visible_at(sources, previous.span, previous.exported, constant.span, true) ||
                 frontend::declaration_visible_at(sources, constant.span, constant.exported, previous.span, true)))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, constant.span, "duplicate qualified constant declaration"});
        }
        for (const auto& global : context.globals) {
            if (global.name == constant.name &&
                (frontend::declaration_visible_at(sources, global.declaration.span, global.exported, constant.span, true) ||
                 frontend::declaration_visible_at(sources, constant.span, constant.exported, global.declaration.span, true)))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, constant.span, "constant and variable have the same name"});
        }
        auto evaluated = evaluate_constant(index);
        if (!evaluated) return std::unexpected(evaluated.error());
    }
    return {};
}

core::Result<void> ast_lowerer::validate_attributes() {
    using Kind = AttributeValue::Kind;
    using K = frontend::Token::Kind;
    // The existing scalar evaluator is value-oriented. Metadata additionally
    // preserves the identity of a qualified constant named directly by an
    // attribute, even when two separate constants have equal contents.
    std::vector<AttributeValue::ID> constant_references(context.qualified_constants.size());
    const auto evaluate = [&](frontend::ast::Expression::ID expression,
                              const frontend::ast::AttributeOccurrence& occurrence, bool key)
        -> core::Result<AttributeValue::ID> {
        std::optional<usize> referenced;
        if (expression.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
            const auto name = context.expressions.get<frontend::ast::expr::Reference>(expression).name;
            if (std::find(occurrence.runtime_names.begin(), occurrence.runtime_names.end(), name) != occurrence.runtime_names.end() ||
                std::find(occurrence.dependent_names.begin(), occurrence.dependent_names.end(), name) != occurrence.dependent_names.end())
                return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, expression.span,
                    "attribute expression depends on a lexical runtime or template binding"});
            auto constant = lookup_constant(name, occurrence.enclosing, expression.span);
            if (!constant) return std::unexpected(constant.error());
            referenced = *constant;
            if (referenced && constant_references[*referenced]) {
                const auto reference = constant_references[*referenced];
                if (key && program.attribute_values.at(reference.index()).kind == Kind::Null)
                    return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, expression.span,
                        "null attribute key semantics are not specified"});
                return reference;
            }
        }
        AttributeValue value{};
        if (frontend::ast::is_meta_numeric(context, expression)) {
            try {
                auto numeric = frontend::ast::evaluate_meta_numeric(context, sources.identifier_table(), expression);
                if (numeric.boolean) {
                    value.kind = Kind::Boolean;
                    value.type = builtin_type(K::kw_bool);
                    value.content = numeric.numerator.isZero() ? "0" : "1";
                } else {
                    // Preserve exact meta numeric semantics, including fractions.
                    // Canonical reduced rational content makes 2.0 and 2, or
                    // 1/2 and 0.5, equal without choosing a runtime float type.
                    auto n = numeric.numerator, d = numeric.denominator;
                    auto a = n.isNegative() ? -n : n;
                    auto b = d;
                    while (!b.isZero()) {
                        auto remainder = a.urem(b);
                        a = b;
                        b = remainder;
                    }
                    n = n.sdiv(a);
                    d = d.udiv(a);
                    llvm::SmallString<48> numerator, denominator;
                    n.toString(numerator, 10, true);
                    value.kind = Kind::Number;
                    value.content = numerator.str().str();
                    if (!d.isOne()) {
                        d.toString(denominator, 10, false);
                        value.content += "/" + denominator.str().str();
                    }
                }
            } catch (const std::exception& error) {
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span,
                    "invalid meta numeric attribute value: " + std::string(error.what())});
            }
        } else {
            auto evaluated = evaluate_constant_expression(expression, {}, occurrence.enclosing, {}, expression.span, {}, {}, &occurrence);
            if (!evaluated) return std::unexpected(evaluated.error());
            value.type = evaluated->type;
            if (evaluated->pointer) {
                if (evaluated->pointer->null) {
                    if (key) return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, expression.span,
                        "null attribute key semantics are not specified"});
                    value.kind = Kind::Null;
                } else {
                    value.kind = Kind::String;
                    value.content = evaluated->pointer->code_units;
                }
            } else {
                const auto kind = builtin_kind(evaluated->type);
                const auto* cls = program.find(evaluated->type.class_type);
                value.kind = kind == K::kw_bool ? Kind::Boolean :
                    cls && cls->scoped_enum ? Kind::Enumeration : Kind::Number;
                value.content = evaluated->integer;
            }
        }
        if (program.attribute_values.size() >= std::numeric_limits<u32>::max())
            return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, expression.span,
                "attribute value capacity exceeded"});
        program.attribute_values.push_back(std::move(value));
        const AttributeValue::ID reference{static_cast<u32>(program.attribute_values.size())};
        if (referenced) constant_references[*referenced] = reference;
        return reference;
    };
    const auto evaluate_table=[&](auto&& self,const std::vector<frontend::ast::AttributeOccurrence::TableEntry>& entries,
        const frontend::ast::AttributeOccurrence& occurrence)->core::Result<AttributeValue::ID> {
        AttributeValue table;table.kind=Kind::Table;
        for (const auto& entry:entries) {
            auto key=evaluate(entry.key,occurrence,true);if (!key) return std::unexpected(key.error());
            for (const auto& [prior,_]:table.entries) if (attribute_keys_equal(program.attribute_values.at(prior.index()),program.attribute_values.at(key->index())))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError,entry.key.span,"duplicate attribute table key"});
            auto value=entry.table?self(self,*entry.table,occurrence):evaluate(entry.value,occurrence,false);
            if (!value) return std::unexpected(value.error());
            table.entries.emplace_back(*key,*value);
        }
        if (program.attribute_values.size()>=std::numeric_limits<u32>::max())
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,occurrence.span,"attribute value capacity exceeded"});
        program.attribute_values.push_back(std::move(table));
        return AttributeValue::ID{static_cast<u32>(program.attribute_values.size())};
    };
    for (const auto& occurrence : context.attributes) {
        auto key = evaluate(occurrence.key, occurrence, true);
        if (!key) return std::unexpected(key.error());
        AttributeValue::ID value;
        if (occurrence.table || occurrence.value.kind) {
            auto evaluated = occurrence.table?evaluate_table(evaluate_table,*occurrence.table,occurrence):evaluate(occurrence.value, occurrence, false);
            if (!evaluated) return std::unexpected(evaluated.error());
            value = *evaluated;
        }
        auto registered = register_entity_attribute(occurrence.target, *key, value, occurrence.span);
        if (!registered) return registered;
        const auto& attribute=program.entity_attributes.back();
        if (is_debug_view(program,attribute)) {
            auto view=read_debug_view(program,attribute);
            if (!view) return std::unexpected(view.error());
        }
    }
    return {};
}

core::Result<ast_lowerer::EvaluatedConstant> ast_lowerer::evaluate_constant(usize index) {
    const auto& constant = context.qualified_constants.at(index);
    const auto error = [&](const char* message) {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, constant.span, message});
    };
    if (constant_values.size() < context.qualified_constants.size()) {
        constant_values.resize(context.qualified_constants.size());
        evaluating_constants.resize(context.qualified_constants.size(), false);
    }
    if (constant_values.at(index)) {
        instantiator.observe_dependencies(constant_values[index]->dependencies);
        return *constant_values[index];
    }
    if (evaluating_constants.at(index)) return error("cyclic qualified constant initializer");
    std::vector<InstanceRequest::ID> dependencies;
    auto capture = instantiator.capture_dependencies(dependencies);
    evaluating_constants[index] = true;
    struct Reset {
        std::vector<bool>& flags;
        usize index;
        ~Reset() { flags[index] = false; }
    } reset {evaluating_constants, index};
    auto target = resolve_type(constant.type, {}, constant.span);
    if (!target) return std::unexpected(target.error());

    auto result = evaluate_constant_expression(constant.initializer, *target, constant.name, {}, constant.span);
    if (result) {
        result->dependencies = dependencies;
        constant_values[index] = *result;
    }
    return result;
}

core::Result<std::optional<ast_lowerer::EvaluatedConstant>> ast_lowerer::lookup_enum_constant(
    IdentifierTable::Symbol name, IdentifierTable::Symbol enclosing, SourceSpan span) {
    auto& names = sources.identifier_table();
    const std::string spelling(names.find(name));
    const auto separator = spelling.rfind("::");
    if (separator == std::string::npos) return std::optional<EvaluatedConstant>{};
    const auto owner = spelling.substr(0, separator);
    const auto member = spelling.substr(separator + 2);
    std::string scope(names.find(enclosing));
    auto parent = scope.rfind("::");
    scope = parent == std::string::npos ? std::string{} : scope.substr(0, parent + 2);
    for (;;) {
        auto selected = lookup_class(names.intern(scope + owner), span, true);
        if (selected) {
            const auto& declaration = context.declarations.pool<frontend::ast::decl::Class>().at(selected->index());
            if (declaration.enum_base == frontend::Token::Kind::none || declaration.unscoped_enum)
                return std::optional<EvaluatedConstant>{};
            for (const auto& [enumerator, integer] : declaration.enumerators) {
                if (names.find(enumerator) != member) continue;
                InstanceKey key{};
                key.declaration = {context.declarations.kind<frontend::ast::decl::Class>(),
                    frontend::ast::Declaration::Index{static_cast<u32>(selected->index() + 1)}};
                key.definition_lookup = {declaration.span.file, declaration.span.offset};
                auto [request, inserted] = request_instance(std::move(key), span);
                return std::optional<EvaluatedConstant>{EvaluatedConstant{Type{ensure_class_slot(request), 0}, integer}};
            }
            return std::optional<EvaluatedConstant>{};
        }
        if (scope.empty()) return std::optional<EvaluatedConstant>{};
        scope.resize(scope.size() - 2);
        parent = scope.rfind("::");
        scope.resize(parent == std::string::npos ? 0 : parent + 2);
    }
}

core::Result<ast_lowerer::EvaluatedConstant> ast_lowerer::evaluate_constant_operator(frontend::Token::Kind operation,
    std::span<const EvaluatedConstant> operands, IdentifierTable::Symbol enclosing, SourceSpan span) {
    using namespace frontend::ast;
    const auto error = [&](const char* message) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, message});
    };
    if (constant_operator_depth >= 128) return error("recursive constant operator evaluation exceeded its depth limit");
    struct DepthGuard { usize& depth; ~DepthGuard() { --depth; } } guard{constant_operator_depth};
    ++constant_operator_depth;
    auto formation = formation_context(usage_lookup(span));
    FormationContextGuard formation_guard(dependent_formation_context, formation);
    std::vector<Type> types;
    for (const auto& operand : operands) types.push_back(operand.type);
    auto selected = select_free_bitwise_operator(operation, types, enclosing, span);
    if (!selected) return std::unexpected(selected.error());
    const auto& declaration = function(selected->declaration);
    if (declaration.infer_failures || !declaration.failure_types.empty() || declaration.infer_results ||
        declaration.body.kind != context.statements.kind<stmt::Block>())
        return error("constant operator requires a concrete, infallible definition");
    const auto& block = context.statements.get<stmt::Block>(declaration.body);
    if (block.statements.size() != 1 || block.statements.front().kind != context.statements.kind<stmt::Return>())
        return error("constant operator body must be a single pure return expression");
    const auto& returned = context.statements.get<stmt::Return>(block.statements.front());
    if (returned.raised || returned.yielded || !returned.expression.kind)
        return error("constant operator must return a value");
    const auto& parameters = context.parameter_lists.at(declaration.parameters.index());
    if (parameters.types.size() != operands.size()) return error("constant operator requires exact value parameters");
    const auto& templates = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    TypeSubstitution substitution{selected->arguments, templates, {}, selected->mutabilities};
    LookupGuard lookup_guard(instantiation_lookup, usage_lookup(span));
    DependentArgumentsGuard dependent_guard(active_dependent_arguments, selected->arguments);
    std::vector<std::pair<IdentifierTable::Symbol, EvaluatedConstant>> locals;
    for (usize index = 0; index < operands.size(); ++index) {
        auto type = resolve_type(parameters.types[index], substitution, declaration.span);
        if (!type) return std::unexpected(type.error());
        if (*type != operands[index].type || type->reference_access)
            return error("constant operator requires exact by-value operand types");
        locals.emplace_back(parameters.names[index], operands[index]);
    }
    auto result_type = resolve_function_result(declaration, substitution, declaration.span);
    if (!result_type) return std::unexpected(result_type.error());
    return evaluate_constant_expression(returned.expression, *result_type, declaration.name, substitution,
        span, declaration.span, locals);
}

core::Result<usize> ast_lowerer::pack_cardinality(IdentifierTable::Symbol name,
    TypeSubstitution substitution, SourceSpan span) const {
    for (usize n = substitution.parameters.size(); n > 0; --n) {
        const usize index = n - 1;
        if (substitution.parameters[index].name != name) continue;
        if (!substitution.parameters[index].pack || index >= substitution.arguments.size() ||
            substitution.arguments[index].kind != TemplateArgument::Kind::Pack) break;
        return substitution.arguments[index].elements.size();
    }
    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
        "#countof requires a bound template parameter pack"});
}

core::Result<ast_lowerer::EvaluatedConstant> ast_lowerer::evaluate_constant_expression(
    frontend::ast::Expression::ID expression, Type target, IdentifierTable::Symbol enclosing,
    TypeSubstitution substitution, SourceSpan span, SourceSpan dependent_lookup,
    std::span<const std::pair<IdentifierTable::Symbol, EvaluatedConstant>> locals,
    const frontend::ast::AttributeOccurrence* attribute, const FunctionBuild* runtime_caller) {
    using K = frontend::Token::Kind;
    using frontend::ast::Expression;
    constexpr unsigned width = 258;
    const auto error = [&](const char* message) {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, message});
    };
    const auto bits = [&](Type type) -> unsigned {
        if (type.pointer_depth || type.reference_access) return 0;
        switch (builtin_kind(type)) {
        case K::kw_bool: return 1;
        case K::kw_i08: case K::kw_u08: case K::kw_char: return 8;
        case K::kw_i16: case K::kw_u16: case K::kw_wchar: return 16;
        case K::kw_i32: case K::kw_u32: case K::kw_dchar: return 32;
        case K::kw_i64: case K::kw_u64: return 64;
        case K::kw_i128: case K::kw_u128: return 128;
        case K::kw_usize: case K::kw_ptrdiff: return program.target_layout.pointer_size * 8;
        default: return 0;
        }
    };
    const auto signed_type = [&](Type type) {
        switch (builtin_kind(type)) {
        case K::kw_i08: case K::kw_i16: case K::kw_i32: case K::kw_i64:
        case K::kw_i128: case K::kw_ptrdiff: return true;
        default: return false;
        }
    };
    const auto readonly_char_pointer = [&](Type type) {
        return type.pointer_depth == 1 && !type.reference_access && !type.mutable_pointee() && builtin_kind(type) == K::kw_char;
    };
    if (target != Type{} && !bits(target) && !readonly_char_pointer(target) && !is_void_type(target))
        return error("qualified constant evaluator requires an integral, Boolean or readonly char pointer value");
    struct Number { llvm::APInt value; Type type; std::optional<PointerConstant> pointer; };
    const auto parse = [&](std::string digits) -> core::Result<llvm::APInt> {
        auto radix = core::normalize_integer_digits(digits);
        const bool negative = !digits.empty() && digits.front() == '-';
        if (negative || (!digits.empty() && digits.front() == '+')) digits.erase(0, 1);
        llvm::APInt magnitude;
        if (digits.empty() || llvm::StringRef(digits).getAsInteger(radix, magnitude) || magnitude.getActiveBits() >= width - 1)
            return error("invalid or excessively wide integer constant");
        auto value = magnitude.zextOrTrunc(width);
        return negative ? -value : value;
    };
    const auto scoped_enum = [&](Type type) {
        const auto* cls = program.find(type.class_type);
        return cls && cls->scoped_enum && !cls->unscoped_enum && !type.pointer_depth && !type.reference_access;
    };
    const auto as_constant = [&](const Number& number) {
        if (number.pointer) return EvaluatedConstant{number.type, {}, number.pointer};
        llvm::SmallString<48> digits;
        number.value.toString(digits, 10, true);
        return EvaluatedConstant{number.type, digits.str().str()};
    };
    const auto from_constant = [&](const EvaluatedConstant& constant) -> core::Result<Number> {
        if (constant.pointer) return Number{llvm::APInt(width, 0), constant.type, constant.pointer};
        auto number = parse(constant.integer);
        if (!number) return std::unexpected(number.error());
        return Number{*number, constant.type};
    };
    const auto fit = [&](Number number, Type type, bool explicit_conversion) -> core::Result<Number> {
        if (is_void_type(type) || is_void_type(number.type)) {
            if (is_void_type(type) && type == number.type) return number;
            return error("void meta result is not a value");
        }
        if (number.pointer || readonly_char_pointer(type)) {
            if (!number.pointer || !readonly_char_pointer(type) ||
                (number.type != type && !number.pointer->null))
                return error("constant pointer conversion requires a readonly char pointer value");
            number.type = type;
            return number;
        }
        if (number.type != type && (scoped_enum(number.type) || scoped_enum(type))) {
            if (!explicit_conversion || (scoped_enum(number.type) && scoped_enum(type)) ||
                (scoped_enum(number.type) && !is_integer_type(type)) ||
                (scoped_enum(type) && number.type != Type{} && !is_integer_type(number.type)))
                return error("enumeration constant requires an explicit integer conversion");
        }
        if (!bits(type)) return error("constant conversion requires an integer or Boolean type");
        if (number.type != Type{} && number.type != type && !explicit_conversion)
            return error("constant initializer has a different concrete type");
        if (builtin_kind(type) == K::kw_bool) {
            if (number.type != type && !explicit_conversion) return error("Boolean constant requires a Boolean initializer");
            return Number {llvm::APInt(width, !number.value.isZero()), type};
        }
        const unsigned n = bits(type);
        const auto minimum = signed_type(type) ? llvm::APInt::getSignedMinValue(n).sext(width) : llvm::APInt(width, 0);
        const auto maximum = signed_type(type) ? llvm::APInt::getSignedMaxValue(n).sext(width) : llvm::APInt::getMaxValue(n).zext(width);
        if (number.value.slt(minimum) || number.value.sgt(maximum)) {
            if (!explicit_conversion || signed_type(type)) return error("integer constant is out of range");
            number.value = number.value.trunc(n).zext(width);
        }
        number.type = type;
        return number;
    };
    std::function<core::Result<Number>(Expression::ID)> evaluate;
    evaluate = [&](Expression::ID id) -> core::Result<Number> {
        using namespace frontend::ast;
        if (cancellation.stop_requested()) return error("compilation cancelled");
        if (constant_function_depth && ++constant_function_steps > 100000)
            return error("meta function execution budget exceeded");
        if (id.kind == context.expressions.kind<expr::MetaIntrinsic>()) {
            const auto& intrinsic = context.expressions.get<expr::MetaIntrinsic>(id);
            if (!constant_function_depth || intrinsic.operation != K::kw_error || intrinsic.arguments.size() != 1)
                return error("meta intrinsic is outside supported function evaluation");
            auto message = evaluate(intrinsic.arguments.front());
            if (!message) return message;
            if (!message->pointer || message->pointer->null)
                return error("#error requires compile-time text");
            core::Error diagnostic{core::ErrorCode::SemanticError, span, message->pointer->code_units};
            diagnostic.add_label(id.span, "meta diagnostic");
            return std::unexpected(std::move(diagnostic));
        }
        if (id.kind == context.expressions.kind<expr::Call>()) {
            auto call = context.expressions.get<expr::Call>(id);
            if (call.execution_phase == K::kw_exec)
                return error("exec call cannot establish a compile-time value");
            if (call.receiver.index || call.callee_expression.index || call.type_owner || call.explicit_template_list || call.mutable_receiver ||
                !call.source_name)
                return error("meta evaluation currently requires a direct ordinary non-template function call");
            const auto name = call.unqualified_name ? call.unqualified_name : call.source_name;
            if ((runtime_caller && lookup_local(runtime_caller->scopes, runtime_caller->lookup_scope_floor, name, LocalLookupMode::all)) ||
                std::any_of(locals.begin(), locals.end(), [&](const auto& local) { return local.first == name; }))
                return error("meta call cannot invoke a local runtime or indirect callee");
            call.execution_phase = K::kw_meta;
            std::vector<Number> values;
            std::vector<Type> types;
            std::vector<CallArgument> designations;
            for (auto operand : call.arguments) {
                auto value = evaluate(operand);
                if (!value) return value;
                if (is_void_type(value->type)) return error("void meta result cannot be a call argument");
                types.push_back(value->type);
                designations.push_back({.expression = operand});
                values.push_back(std::move(*value));
            }
            auto selected = visible_candidates(id, call, types, designations);
            if (!selected) return std::unexpected(selected.error());
            const auto& match = selected->front();
            const auto& declaration = function(match.declaration);
            const auto& parameters = context.parameter_lists.at(declaration.parameters.index());
            if (declaration.deleted || declaration.external || declaration.owner_class || declaration.c_variadic ||
                declaration.execution_phase == K::kw_exec || declaration.infer_results || declaration.infer_failures ||
                !declaration.failure_types.empty() || !declaration.function_abi.empty() || !match.arguments.empty() ||
                !context.template_parameter_lists.at(declaration.template_parameters.index()).parameters.empty() ||
                declaration.body.kind != context.statements.kind<stmt::Block>() ||
                values.size() != parameters.types.size() || declaration.return_alternatives.size() > 1)
                return error("selected function is not supported by compile-time evaluation");
            if (constant_function_depth >= 128) return error("meta function recursion depth exceeded");
            if (!constant_function_depth) constant_function_steps = 0;
            ++constant_function_depth;
            struct DepthGuard { usize& depth; ~DepthGuard() { --depth; } } guard{constant_function_depth};
            std::vector<std::pair<IdentifierTable::Symbol, EvaluatedConstant>> arguments;
            for (usize index = 0; index < values.size(); ++index) {
                auto type = resolve_type(parameters.types[index], {}, declaration.span);
                if (!type) return std::unexpected(type.error());
                if (type->reference_access || (!bits(*type) && !readonly_char_pointer(*type)))
                    return error("meta function currently accepts only integral, Boolean and readonly text values");
                auto value = fit(values[index], *type, false);
                if (!value) return value;
                arguments.emplace_back(parameters.names[index], as_constant(*value));
            }
            auto returned = resolve_function_result(declaration, {}, declaration.span);
            if (!returned) return std::unexpected(returned.error());
            if (!bits(*returned) && !readonly_char_pointer(*returned) && !is_void_type(*returned))
                return error("meta function result must be integral, Boolean, readonly text or void");
            const auto evaluate_body = [&](Expression::ID expression, Type destination) {
                return evaluate_constant_expression(expression, destination, declaration.name, {}, span,
                    declaration.span, arguments);
            };
            std::function<core::Result<std::optional<EvaluatedConstant>>(Statement::ID)> execute;
            execute = [&](Statement::ID statement) -> core::Result<std::optional<EvaluatedConstant>> {
                if (cancellation.stop_requested() || ++constant_function_steps > 100000)
                    return error("meta function execution budget exceeded or cancelled");
                if (statement.kind == context.statements.kind<stmt::Block>()) {
                    for (auto child : context.statements.get<stmt::Block>(statement).statements) {
                        auto result = execute(child);
                        if (!result || *result) return result;
                    }
                    return std::optional<EvaluatedConstant>{};
                }
                if (statement.kind == context.statements.kind<stmt::Conditional>()) {
                    const auto& condition = context.statements.get<stmt::Conditional>(statement);
                    auto value = evaluate_body(condition.condition, builtin_type(K::kw_bool));
                    if (!value) return std::unexpected(value.error());
                    const auto branch = value->integer == "0" ? condition.else_branch : condition.then_branch;
                    return branch.kind ? execute(branch) : core::Result<std::optional<EvaluatedConstant>>(std::optional<EvaluatedConstant>{});
                }
                if (statement.kind == context.statements.kind<stmt::Return>()) {
                    const auto& result = context.statements.get<stmt::Return>(statement);
                    if (result.raised || result.yielded) return error("meta failure and yield are not supported");
                    if (!result.expression.kind) {
                        if (!is_void_type(*returned)) return error("non-void meta function requires a return value");
                        return std::optional<EvaluatedConstant>{EvaluatedConstant{*returned, "0"}};
                    }
                    auto value = evaluate_body(result.expression, *returned);
                    if (!value) return std::unexpected(value.error());
                    return std::optional<EvaluatedConstant>{std::move(*value)};
                }
                if (statement.kind == context.statements.kind<stmt::Expression>()) {
                    const auto& statement_expression = context.statements.get<stmt::Expression>(statement);
                    auto value = evaluate_body(statement_expression.expression, builtin_type(K::kw_void));
                    if (!value) return std::unexpected(value.error());
                    return std::optional<EvaluatedConstant>{};
                }
                return error("statement is not supported in meta function evaluation");
            };
            sources.mark(id.span, declaration.name, core::SemanticKind::function, false,
                sources.declaration_name(declaration.span, declaration.name, core::SemanticKind::function));
            auto result = execute(declaration.body);
            if (!result) return std::unexpected(result.error());
            if (*result) return from_constant(**result);
            if (!is_void_type(*returned)) return error("meta function did not return a value");
            return Number{llvm::APInt(width, 0), *returned};
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::CountOf>()) {
            auto count = pack_cardinality(context.expressions.get<frontend::ast::expr::CountOf>(id).pack,
                                          substitution, id.span);
            if (!count) return std::unexpected(count.error());
            return Number{llvm::APInt(width, *count), builtin_type(K::kw_usize)};
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::String>()) {
            auto decoded = frontend::decode_narrow_string(sources.identifier_table().find(
                context.expressions.get<frontend::ast::expr::String>(id).value));
            if (!decoded) return error("expected a valid narrow string literal");
            return Number{llvm::APInt(width, 0), builtin_type(K::kw_char, 1),
                PointerConstant{.code_units = std::move(*decoded), .source_file = id.span.file, .source_offset = id.span.offset}};
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Nullptr>())
            return Number{llvm::APInt(width, 0), {}, PointerConstant{.null = true}};
        if (id.kind == context.expressions.kind<frontend::ast::expr::Integer>()) {
            auto value = parse(std::string(sources.identifier_table().find(context.expressions.get<frontend::ast::expr::Integer>(id).digits)));
            if (!value) return std::unexpected(value.error());
            return Number {*value, {}};
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Boolean>())
            return Number {llvm::APInt(width, context.expressions.get<frontend::ast::expr::Boolean>(id).value), builtin_type(K::kw_bool)};
        if (id.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
            const auto name = context.expressions.get<frontend::ast::expr::Reference>(id).name;
            if (runtime_caller && lookup_local(runtime_caller->scopes, runtime_caller->lookup_scope_floor, name, LocalLookupMode::all))
                return error("meta expression depends on a runtime local");
            if (attribute) {
                const auto spelling = sources.identifier_table().find(name);
                const auto qualified = spelling.find("::");
                const auto depends = std::any_of(attribute->dependent_names.begin(), attribute->dependent_names.end(),
                    [&](auto binding) {
                        return binding == name || (qualified != std::string_view::npos &&
                            spelling.substr(0, qualified) == sources.identifier_table().find(binding));
                    });
                // A qualified namespace reference is not rejected merely
                // because its final component equals a local variable name.
                const auto runtime = std::find(attribute->runtime_names.begin(),
                    attribute->runtime_names.end(), name) != attribute->runtime_names.end();
                if (depends || runtime)
                    return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, id.span,
                        "attribute expression depends on a lexical runtime or template binding"});
            }
            for (const auto& [local_name, value] : locals)
                if (name == local_name) return from_constant(value);
            for (usize n = 0; n < substitution.parameters.size() && n < substitution.arguments.size(); ++n) {
                const auto& parameter = substitution.parameters[n];
                const auto& argument = substitution.arguments[n];
                if (parameter.name != name || argument.kind != TemplateArgument::Kind::Value) continue;
                auto type = materialize_type(argument.type, id.span);
                if (!type) return std::unexpected(type.error());
                if (argument.pointer) return Number{llvm::APInt(width, 0), *type, argument.pointer};
                const auto count = bits(*type);
                if (!count) return error("invalid value parameter type");
                llvm::APInt value(count, 0);
                for (usize byte = 0; byte < argument.value.size(); ++byte)
                    value |= llvm::APInt(count, argument.value[byte]).shl(static_cast<unsigned>(byte * 8));
                return Number {signed_type(*type) ? value.sext(width) : value.zext(width), *type};
            }
            auto lookup_name = name;
            auto lookup_span = id.span;
            const std::string spelling(sources.identifier_table().find(name));
            const auto separator = spelling.find("::");
            if (separator != std::string::npos) {
                const auto owner = sources.identifier_table().intern(spelling.substr(0, separator));
                for (usize n = 0; n < substitution.parameters.size() && n < substitution.arguments.size(); ++n) {
                    const auto& argument = substitution.arguments[n];
                    if (substitution.parameters[n].name != owner || argument.kind != TemplateArgument::Kind::Type) continue;
                    auto target = materialize_type(argument.type, id.span);
                    if (!target) return std::unexpected(target.error());
                    const auto* cls = program.find(target->class_type);
                    if (!cls) return error("dependent constant owner is not a class");
                    lookup_name = sources.identifier_table().intern(std::string(sources.identifier_table().find(cls->name)) + spelling.substr(separator));
                    if (dependent_lookup.file) lookup_span = dependent_lookup;
                    break;
                }
            }
            auto found = lookup_constant(lookup_name, enclosing, lookup_span);
            if (!found) return std::unexpected(found.error());
            if (!*found) {
                auto enumerator = lookup_enum_constant(lookup_name, enclosing, lookup_span);
                if (!enumerator) return std::unexpected(enumerator.error());
                if (*enumerator) return from_constant(**enumerator);
                return error("constant initializer refers to an unavailable constant");
            }
            auto other = evaluate_constant(**found);
            if (!other) return std::unexpected(other.error());
            return from_constant(*other);
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Conversion>()) {
            const auto& conversion = context.expressions.get<frontend::ast::expr::Conversion>(id);
            auto value = evaluate(conversion.operand);
            if (!value) return value;
            auto type = resolve_type(conversion.target, substitution, id.span);
            if (!type) return std::unexpected(type.error());
            return fit(*value, *type, true);
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
            const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(id);
            auto value = evaluate(unary.operand);
            if (!value) return value;
            if (is_void_type(value->type)) return error("void meta result is not a value");
            if (value->pointer) return error("constant pointer arithmetic is unsupported");
            if (unary.operation == K::punc_exclamation && value->type == builtin_type(K::kw_bool))
                return Number {llvm::APInt(width, value->value.isZero()), value->type};
            if (value->type == builtin_type(K::kw_bool)) return error("invalid Boolean constant operation");
            if (scoped_enum(value->type)) {
                if (unary.operation != K::punc_tilde) return error("arithmetic on scoped enumerations is prohibited");
                const EvaluatedConstant operands[] = {as_constant(*value)};
                auto result = evaluate_constant_operator(unary.operation, operands, enclosing, id.span);
                if (!result) return std::unexpected(result.error());
                return from_constant(*result);
            }
            switch (unary.operation) {
            case K::punc_plus: break;
            case K::punc_minus: value->value = -value->value; break;
            case K::punc_tilde: value->value = ~value->value; break;
            default: return error("invalid unary constant operation");
            }
            if (value->type != Type{}) {
                if (!signed_type(value->type)) value->value = value->value.trunc(bits(value->type)).zext(width);
                return fit(*value, value->type, false);
            }
            return value;
        }
        if (id.kind == context.expressions.kind<frontend::ast::expr::Binary>()) {
            const auto& binary = context.expressions.get<frontend::ast::expr::Binary>(id);
            auto left = evaluate(binary.left);
            if (!left) return left;
            if (binary.operation == K::punc_ampersandampersand || binary.operation == K::punc_pipepipe) {
                if (left->type != builtin_type(K::kw_bool)) return error("logical constant requires Boolean operands");
                if ((binary.operation == K::punc_ampersandampersand && left->value.isZero()) ||
                    (binary.operation == K::punc_pipepipe && !left->value.isZero())) return left;
                auto right = evaluate(binary.right);
                if (!right) return right;
                if (right->type != left->type) return error("logical constant requires Boolean operands");
                return right;
            }
            auto right = evaluate(binary.right);
            if (!right) return right;
            if (is_void_type(left->type) || is_void_type(right->type)) return error("void meta result is not a value");
            if (left->pointer || right->pointer) return error("constant pointer operations are unsupported");
            if (scoped_enum(left->type) || scoped_enum(right->type)) {
                const bool comparison = binary.operation == K::punc_equalequal || binary.operation == K::punc_exclamationequal ||
                    binary.operation == K::punc_lchevron || binary.operation == K::punc_rchevron ||
                    binary.operation == K::punc_lchevron_equal || binary.operation == K::punc_rchevron_equal;
                if (!comparison) {
                    if (binary.operation != K::punc_ampersand && binary.operation != K::punc_pipe && binary.operation != K::punc_caret)
                        return error("arithmetic on scoped enumerations is prohibited");
                    const EvaluatedConstant operands[] = {as_constant(*left), as_constant(*right)};
                    auto result = evaluate_constant_operator(binary.operation, operands, enclosing, id.span);
                    if (!result) return std::unexpected(result.error());
                    return from_constant(*result);
                }
                if (left->type != right->type) return error("operation between distinct enumerations or integers");
            }
            const bool shift = binary.operation == K::punc_lchevron_lchevron || binary.operation == K::punc_rchevron_rchevron;
            const auto type = left->type != Type{} ? left->type : (shift ? Type{} : right->type);
            if (type != Type{}) {
                auto contextual = fit(*left, type, false);
                if (!contextual) return contextual;
                left = contextual;
                if (!shift) {
                    contextual = fit(*right, type, false);
                    if (!contextual) return contextual;
                    right = contextual;
                }
            }
            const auto a = left->value, b = right->value;
            const auto boolean = [&](bool result) { return Number {llvm::APInt(width, result), builtin_type(K::kw_bool)}; };
            llvm::APInt result(width, 0);
            bool overflow = false;
            switch (binary.operation) {
            case K::punc_equalequal: return boolean(a == b);
            case K::punc_exclamationequal: return boolean(a != b);
            case K::punc_lchevron: return boolean(a.slt(b));
            case K::punc_lchevron_equal: return boolean(a.sle(b));
            case K::punc_rchevron: return boolean(a.sgt(b));
            case K::punc_rchevron_equal: return boolean(a.sge(b));
            case K::punc_plus: result = a.sadd_ov(b, overflow); break;
            case K::punc_minus: result = a.ssub_ov(b, overflow); break;
            case K::punc_star: result = a.smul_ov(b, overflow); break;
            case K::punc_slash: case K::punc_percent:
                if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes())) return error("invalid constant division");
                if (type == Type{} && binary.operation == K::punc_slash && !a.srem(b).isZero())
                    return error("nonintegral meta constant quotient");
                result = binary.operation == K::punc_slash ? a.sdiv(b) : a.srem(b);
                break;
            case K::punc_ampersand: result = a & b; break;
            case K::punc_pipe: result = a | b; break;
            case K::punc_caretequal: return error("assignment is not a constant operation");
            case K::punc_caret: result = a ^ b; break;
            case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron: {
                const auto limit = type == Type{} ? width : bits(type);
                if (b.isNegative() || b.getLimitedValue(limit) >= limit) return error("invalid constant shift count");
                const auto count = static_cast<unsigned>(b.getZExtValue());
                result = binary.operation == K::punc_lchevron_lchevron ? a.shl(count) : a.ashr(count);
                if (type == Type{} && binary.operation == K::punc_lchevron_lchevron && result.ashr(count) != a)
                    return error("meta integer expression exceeds evaluator width");
                if (type != Type{} && binary.operation == K::punc_lchevron_lchevron) {
                    result = signed_type(type) ? result.trunc(bits(type)).sext(width) : result.trunc(bits(type)).zext(width);
                }
                break;
            }
            default: return error("expression is not an integer constant operation");
            }
            if (overflow) return error("meta integer expression exceeds evaluator width");
            if (type == builtin_type(K::kw_bool)) return error("invalid Boolean constant arithmetic");
            if (type != Type{}) {
                if (!signed_type(type)) result = result.trunc(bits(type)).zext(width);
                return fit(Number {result, type}, type, false);
            }
            return Number {result, {}};
        }
        return error("initializer is not a supported constant expression");
    };
    auto value = evaluate(expression);
    if (!value) return std::unexpected(value.error());
    auto converted = target == Type{} ? value : fit(*value, target, false);
    if (!converted) return std::unexpected(converted.error());
    return as_constant(*converted);
}


Value::ID ast_lowerer::global_address(FunctionBuild& build, usize slot, Type type, SourceSpan span) {
    auto pointer = type;
    ++pointer.pointer_depth;
    pointer.reference_access = 0;
    const auto value = make_value(build, pointer, span);
    Function::Instruction address{};
    address.kind = Function::Instruction::Kind::GlobalAddress;
    address.result = value;
    address.type = pointer;
    address.operand_type = type;
    address.field_index = slot;
    address.span = span;
    append_instruction(build, std::move(address));
    return value;
}

core::Result<std::optional<LValue>> ast_lowerer::lookup_global(FunctionBuild& build,
    IdentifierTable::Symbol name, SourceSpan span) {
    auto& names = sources.identifier_table();
    const std::string spelling(names.find(name));
    std::string scope(names.find(build.function.name));
    auto separator = scope.rfind("::");
    scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    for (;;) {
        const auto candidate = scope + spelling;
        for (const auto& space : context.abstract_spaces)
            if (names.find(space.name)==candidate &&
                frontend::declaration_visible_at(sources,space.span,space.exported,span,true))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,
                    "abstract memory is not addressable runtime storage"});
        // A nearer meta constant is not storage and hides an outer variable.
        for (const auto& constant : context.qualified_constants)
            if (names.find(constant.name) == candidate &&
                frontend::declaration_visible_at(sources, constant.span, constant.exported, span, true))
                return std::optional<LValue>{};
        std::optional<usize> selected;
        for (usize index = 0; index < context.globals.size(); ++index) {
            const auto& global = context.globals[index];
            if (names.find(global.name) != candidate ||
                !frontend::declaration_visible_at(sources, global.declaration.span, global.exported, span, true))
                continue;
            // Compatible foreign redeclarations designate the same native
            // object; ordinary imports from different owners do not.
            if (selected) {
                const auto& prior = context.globals[*selected];
                if (prior.foreign_abi.empty() || prior.foreign_abi != global.foreign_abi)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "ambiguous global variable"});
            } else selected = index;
        }
        if (selected) {
            const auto index = *selected;
            const auto& global = context.globals[index];
            const auto definition = global.declaration.span;
            if (global.private_member) {
                const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
                if (!build.owner_class || classes.at(build.owner_class.index()).name != global.owner)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "shared member is private"});
            }
            const auto type = program.globals.at(index);
            if (type == Type{})
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "global type is not yet known"});
            const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
            const auto* syntax = type_syntax(variable.type);
            bool readonly = variable.readonly_inferred ||
                (syntax && !syntax->pointer_depth && syntax->qualifier == frontend::Token::Kind::kw_const);
            if (syntax && !syntax->pointer_depth && syntax->qualifier == frontend::Token::Kind::kw_auto) {
                auto mut = global_mutability(name, build.function.name, build.owner_class, span);
                if (!mut) return std::unexpected(mut.error());
                if (*mut) readonly = !**mut;
            }
            Value::ID address;
            if (const auto accessor = program.thread_local_accessors.find(index); accessor != program.thread_local_accessors.end()) {
                auto pointer = type;
                ++pointer.pointer_depth;
                pointer.reference_access = 0;
                address = make_value(build, pointer, span);
                Function::Instruction call{};
                call.kind = Function::Instruction::Kind::Call;
                call.type = pointer;
                call.result = address;
                call.callee = accessor->second;
                call.span = span;
                append_instruction(build, std::move(call));
            } else address = global_address(build, index, type, span);
            auto designated = type;
            if (type.reference_access) {
                readonly = type.reference_access == 1;
                const auto slot_address = address;
                address = make_value(build, type, span);
                Function::Instruction load{};
                load.kind = Function::Instruction::Kind::Load;
                load.type = type;
                load.result = address;
                // The slot contains the reference's designated address.
                load.arguments = {slot_address};
                load.span = span;
                append_instruction(build, std::move(load));
                designated.reference_access = 0;
                designated.remove_pointers();
            }
            sources.mark(span, variable.name, core::SemanticKind::variable, false,
                sources.declaration_name(definition, variable.name, core::SemanticKind::variable), type_definition(designated));
            return std::optional<LValue>{LValue{address, designated, readonly}};
        }
        if (scope.empty()) break;
        scope.resize(scope.size() - 2);
        separator = scope.rfind("::");
        scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
    }
    return std::optional<LValue>{};
}

core::Result<void> ast_lowerer::promote_program_storage(FunctionBuild& build, LocalBinding& binding,
    usize slot, SourceSpan span, bool thread_local_storage) {
    if (!binding.address)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "program storage requires an address"});
    if (binding.borrowed) {
        auto type = binding.type;
        ++type.pointer_depth;
        type.reference_access = binding.readonly ? 1 : 2;
        program.globals.at(slot) = type;
        const auto target = global_address(build, slot, type, span);
        // This address establishes this declaration's program storage;
        // ordinary GlobalAddress instructions only designate existing storage.
        build.function.blocks.at(build.current_block.index()).instructions.back().boolean=true;
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type;
        store.arguments = {target, binding.address};
        store.span = span;
        append_instruction(build, std::move(store));
        return {};
    }
    // The existing initialization path constructs directly in the binding's
    // allocation. Change that allocation to a module storage address.
    bool found = false;
    for (auto& block : build.function.blocks) {
        for (auto& instruction : block.instructions) {
            if (instruction.result != binding.address || instruction.kind != Function::Instruction::Kind::Allocate) continue;
            instruction.kind = Function::Instruction::Kind::GlobalAddress;
            instruction.field_index = slot;
            instruction.boolean = true; // declaration initialization, not an ordinary use
            // Preserve declaration immutability in the initialization IR.
            // Independent library roots may retain a value only if its
            // declaration promises immutable storage after construction.
            if (!thread_local_storage && slot < program.named_storage.size() && binding.readonly &&
                !binding.type.pointer_depth && !binding.type.reference_access)
                instruction.operation = frontend::Token::Kind::kw_const;
            found = true;
        }
    }
    if (!found)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "program storage has no object allocation"});
    program.globals.at(slot) = binding.type;
    binding.borrowed = true;
    binding.destruction_flag = {};

    // Use the C runtime exit stack rather than a fixed destructor list:
    // lazy locals and eager globals can interleave during initialization.
    FunctionBuild cleanup{};
    cleanup.function.name = sources.identifier_table().intern("$program_cleanup");
    cleanup.function.return_type = builtin_type(frontend::Token::Kind::kw_void);
    cleanup.function.program_lifetime_helper = true;
    cleanup.function.span = span;
    cleanup.current_block = add_block(cleanup);
    const auto address = global_address(cleanup, slot, binding.type, span);
    auto destroyed = destroy_object(cleanup, binding.type, address, span);
    if (!destroyed) return destroyed;
    if (cleanup.function.blocks.size() == 1 && cleanup.function.blocks.front().instructions.size() == 1) return {};
    cleanup.function.blocks.at(cleanup.current_block.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::Return, .span = span};
    cleanup.function.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
    const auto callee = cleanup.function.id;
    program.functions.push_back(std::move(cleanup.function));
    Function::Instruction registration{};
    registration.kind = Function::Instruction::Kind::RegisterDestruction;
    registration.callee = callee;
    registration.field_index = slot;
    registration.boolean = thread_local_storage;
    registration.span = span;
    append_instruction(build, std::move(registration));
    return {};
}

core::Result<void> ast_lowerer::lower_global_variables() {
    program.globals.resize(context.globals.size());
    program.named_storage.reserve(context.globals.size());
    std::set<std::pair<std::string,std::string>> matched_source_globals;
    for (usize index = 0; index < context.globals.size(); ++index) {
        const auto& global = context.globals[index];
        const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
        const auto& source = sources.get(global.declaration.span.file);
        std::string native_symbol;
        if (!global.foreign_abi.empty()) {
            const std::string name(sources.identifier_table().find(global.name));
            const auto separator = name.rfind("::");
            native_symbol = separator == std::string::npos ? name : name.substr(separator + 2);
        }
        const bool imported = source.imported_library_source;
        program.named_storage.push_back({global.name, imported ? source.library_owner : "",
            source.library_dynamic, native_symbol, global.external});
        if (variable.type) {
            auto type = resolve_type(variable.type, {}, global.declaration.span);
            if (!type) return std::unexpected(type.error());
            program.globals[index] = *type;
        }
        const auto source_identity=std::pair{source.library_owner,std::string(sources.identifier_table().find(global.name))};
        if (imported && program.source_global_declarations.contains(source_identity)) {
            if (!matched_source_globals.insert(source_identity).second ||
                !source_global_projection_eligible(program,context,sources,index,true))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError,global.declaration.span,
                    "source-owned global must designate one eligible explicitly typed storage object"});
            if (program.materialize_source_globals) program.materialized_source_global_slots.insert(index);
        }
        if (!native_symbol.empty() && (program.globals[index] == Type{} || program.globals[index].reference_access))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, global.declaration.span,
                "foreign storage requires an explicit object type"});
        for (usize previous = 0; previous < index; ++previous) {
            const auto& prior = context.globals[previous];
            const auto& previous_storage = program.named_storage[previous];
            if (prior.name != global.name &&
                (native_symbol.empty() || previous_storage.native_symbol != native_symbol)) continue;
            if (native_symbol.empty() || previous_storage.native_symbol.empty()) {
                // A library owner is part of the identity of ordinary imported
                // storage (and of its native mangled name). Different owners
                // may export the same spelling without defining the same object.
                if (native_symbol.empty() && previous_storage.native_symbol.empty() &&
                    previous_storage.import_library != program.named_storage[index].import_library)
                    continue;
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, global.declaration.span, "duplicate global definition"});
            }
            const auto& prior_variable = context.declarations.get<frontend::ast::decl::Variable>(prior.declaration);
            const auto* prior_syntax = type_syntax(prior_variable.type);
            const auto* current_syntax = type_syntax(variable.type);
            const bool prior_readonly = prior_syntax && prior_syntax->qualifier == frontend::Token::Kind::kw_const;
            const bool readonly = current_syntax && current_syntax->qualifier == frontend::Token::Kind::kw_const;
            if (prior.foreign_abi != global.foreign_abi || program.globals[previous] != program.globals[index] ||
                prior_readonly != readonly)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, global.declaration.span,
                    "conflicting foreign variable declarations"});
            const auto& prior_source = sources.get(prior.declaration.span.file);
            if (!prior.external && !prior_source.imported_library_source && !global.external && !imported)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, global.declaration.span,
                    "duplicate foreign variable definition"});
        }
    }
    if (matched_source_globals!=program.source_global_declarations)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,{},"source-owned global declaration missing from retained source"});
    if (context.globals.empty()) return {};
    // Reserve all accessor IDs before lowering any initializer: an initializer
    // can refer to an explicitly typed TLS declared elsewhere.
    for (usize index = 0; index < context.globals.size(); ++index) {
        const auto& global = context.globals[index];
        const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
        if (!variable.thread_local_storage) continue;
        program.thread_local_slots.insert(index);
        const auto& named = program.named_storage[index];
        Function accessor{};
        accessor.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
        accessor.name = global.name;
        accessor.span = global.declaration.span;
        const bool source_materialized=program.materialized_source_global_slots.contains(index);
        accessor.external = !named.import_library.empty() && !source_materialized;
        accessor.dynamic_import = named.dynamic_import && !source_materialized;
        if (accessor.external) accessor.native_symbol = named.import_library + "::tls::" + std::string(sources.identifier_table().find(global.name));
        else accessor.native_symbol = "$tls::" + (source_materialized?named.import_library+"::":std::string{}) +
            std::string(sources.identifier_table().find(global.name));
        accessor.return_type = program.globals[index];
        ++accessor.return_type.pointer_depth;
        accessor.return_type.reference_access = 0;
        program.thread_local_accessors.emplace(index, accessor.id);
        program.functions.push_back(std::move(accessor));
    }
    FunctionBuild startup{};
    startup.function.return_type = builtin_type(frontend::Token::Kind::kw_void);
    startup.ordinary_return_type = startup.function.return_type;
    startup.function.program_lifetime_helper = true;
    startup.terminate_escaping_failure = true;
    startup.current_block = add_block(startup);
    startup.scopes.emplace_back();
    // These are local to the real startup builder. Overload probes may
    // copy a FunctionBuild, and other functions may hoist setup of their
    // own; neither can shift the actual startup declaration ranges.
    struct CapturedInitializer {
        usize slot;
        Program::SourceGlobalInitializer range;
        usize entry_prefix;
    };
    std::vector<CapturedInitializer> source_initializers;
    std::vector<usize> order;
    for (usize index = 0; index < context.globals.size(); ++index) order.push_back(index);
    std::stable_sort(order.begin(), order.end(), [&](usize left, usize right) {
        const bool l_source=program.materialized_source_global_slots.contains(left);
        const bool r_source=program.materialized_source_global_slots.contains(right);
        if (l_source!=r_source) return l_source; // dependency default storage before own source startup
        const auto l = context.globals[left].declaration.span;
        const auto r = context.globals[right].declaration.span;
        return l.file == r.file ? l.offset < r.offset : l.file.index() < r.file.index();
    });
    for (auto index : order) {
        const auto& global = context.globals[index];
        const bool imported = !program.named_storage[index].import_library.empty() &&
            !program.materialized_source_global_slots.contains(index);
        if (global.external || (imported && program.globals[index] != Type{})) continue;
        startup.function.name = global.name;
        startup.owner_class = {};
        if (global.owner) {
            for (const auto& cls : context.declarations.pool<frontend::ast::decl::Class>())
                if (cls.name == global.owner && !cls.incomplete) startup.owner_class = cls.id;
        }
        if (imported) {
            // Rich interfaces preserve syntax, not the inferred type. Lower
            // solely to determine the type; never emit the producer's initializer.
            FunctionBuild inference{};
            inference.terminate_escaping_failure = !program.thread_local_accessors.contains(index);
            inference.function.name = global.name;
            inference.function.return_type = startup.function.return_type;
            inference.ordinary_return_type = startup.ordinary_return_type;
            inference.owner_class = startup.owner_class;
            inference.current_block = add_block(inference);
            inference.scopes.emplace_back();
            auto inferred = lower_statement(inference, global.initializer);
            if (!inferred) return inferred;
            if (inference.scopes.back().empty())
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, global.declaration.span,
                    "global initializer does not establish a type/value"});
            program.globals[index] = inference.scopes.back().back().type;
            if (const auto accessor = program.thread_local_accessors.find(index); accessor != program.thread_local_accessors.end()) {
                auto& signature = program.functions.at(accessor->second.index()).return_type;
                signature = program.globals[index];
                ++signature.pointer_depth;
                signature.reference_access = 0;
            }
            continue;
        }
        if (const auto accessor = program.thread_local_accessors.find(index); accessor != program.thread_local_accessors.end()) {
            FunctionBuild initialize{};
            initialize.function = program.functions.at(accessor->second.index());
            initialize.ordinary_return_type = startup.ordinary_return_type;
            initialize.owner_class = startup.owner_class;
            initialize.current_block = add_block(initialize);
            initialize.scopes.emplace_back();
            const auto span = global.declaration.span;
            const auto bool_type = builtin_type(frontend::Token::Kind::kw_bool);
            const usize guard_slot = program.globals.size();
            program.globals.push_back(bool_type);
            program.thread_local_slots.insert(guard_slot);
            const auto guard = global_address(initialize, guard_slot, bool_type, span);
            const auto test = make_value(initialize, bool_type, span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load;
            load.result = test;
            load.type = bool_type;
            load.arguments = {guard};
            load.span = span;
            append_instruction(initialize, std::move(load));
            const auto origin = initialize.current_block;
            initialize.current_block = add_block(initialize);
            const auto first_use = initialize.current_block;
            auto initialized = lower_statement(initialize, global.initializer);
            if (!initialized) return initialized;
            auto promoted = promote_program_storage(initialize, initialize.scopes.back().back(), index, span, true);
            if (!promoted) return promoted;
            set_destruction_flag(initialize, guard, true, span);
            const auto initialized_block = initialize.current_block;
            const auto continuation = add_block(initialize);
            initialize.function.blocks.at(origin.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = test,
                .target = continuation, .alternate_target = first_use, .span = span};
            initialize.function.blocks.at(initialized_block.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
            initialize.current_block = continuation;
            const auto address = global_address(initialize, index, program.globals[index], span);
            initialize.function.return_type = initialize.value_types.at(address);
            initialize.function.blocks.at(continuation.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::Return, .value = address, .span = span};
            program.functions.at(accessor->second.index()) = std::move(initialize.function);
            continue;
        }
        const auto initializer_block=startup.current_block;
        const auto initializer_begin=startup.function.blocks.at(initializer_block.index()).instructions.size();
        const auto initializer_prefix=startup.entry_prefix_growth;
        auto initialized = lower_statement(startup, global.initializer);
        if (!initialized) return initialized;
        if (startup.scopes.back().empty()) {
            if (startup.function.blocks.at(startup.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None ||
                program.globals[index] == Type{})
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, global.declaration.span,
                    "global initializer does not establish a type/value"});
            startup.current_block = add_block(startup);
            startup.function.has_return = false;
            continue;
        }
        auto promoted = promote_program_storage(startup, startup.scopes.back().back(), index, global.declaration.span);
        if (!promoted) return promoted;
        // The narrow pure initializer must not itself hoist hidden
        // temporaries or span multiple blocks. Later unrelated declarations
        // may prepend their own entry setup; account for that at publication.
        if (startup.current_block==initializer_block && startup.entry_prefix_growth==initializer_prefix &&
            source_global_record_candidate(program,context,index))
            source_initializers.push_back({index,Program::SourceGlobalInitializer{
                {},initializer_block,initializer_begin,startup.function.blocks.at(initializer_block.index()).instructions.size()},
                initializer_prefix});
        startup.scopes.back().clear();
    }
    startup.function.name = sources.identifier_table().intern("$program_startup");
    startup.function.blocks.at(startup.current_block.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::Return};
    startup.function.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
    program.startup_functions.push_back(startup.function.id);
    for (auto& captured:source_initializers) {
        auto& initializer=captured.range;
        initializer.function=startup.function.id;
        if (initializer.block==startup.function.blocks.front().id) {
            const auto displacement=startup.entry_prefix_growth-captured.entry_prefix;
            initializer.begin+=displacement;
            initializer.end+=displacement;
        }
        program.source_global_initializers.insert_or_assign(captured.slot,initializer);
    }
    program.functions.push_back(std::move(startup.function));
    return {};
}

core::Result<void> ast_lowerer::lower_shared_variable(FunctionBuild& build,
    const frontend::ast::decl::Variable& variable, SourceSpan span) {
    const auto bool_type = builtin_type(frontend::Token::Kind::kw_bool);
    // The local declaration span is its lexical identity, also in anonymous
    // lambdas. The substitution includes the enclosing and local template
    // arguments. Expansion ordinals distinguish repeated equal pack elements.
    const auto prior = std::find_if(shared_storage.begin(), shared_storage.end(), [&](const SharedStorage& entry) {
        return entry.function.kind == build.function.declaration.kind &&
            entry.function.index == build.function.declaration.index &&
            entry.declaration.file == span.file && entry.declaration.offset == span.offset &&
            entry.arguments == build.template_arguments && entry.mutabilities == build.mutabilities &&
            entry.meta_expansion_path == build.meta_expansion_path &&
            entry.readonly_receiver == build.function.readonly_receiver;
    });
    const bool reuse = prior != shared_storage.end();
    // A default-initialized, explicitly immutable primitive has a constant
    // all-zero representation. Its declaration performs no observable
    // initialization, so give it one preinitialized static slot rather
    // than a lazy guard/store on every first call. This is also safe for
    // concurrent readers of that immutable object.
    const auto* syntax=type_syntax(variable.type);
    if (!variable.thread_local_storage && syntax && syntax->qualifier==frontend::Token::Kind::kw_const &&
        !variable.initializer.kind && !variable.has_constructor_initializer && !variable.constructor_dispatch.kind) {
        auto resolved=resolve_body_type(build,variable.type,span);
        if (!resolved) return std::unexpected(resolved.error());
        const auto type=*resolved;
        const auto* cls=program.find(type.class_type);
        const auto kind=builtin_kind(type);
        if (!type.pointer_depth && !type.reference_access && cls && !cls->scoped_enum && !cls->unscoped_enum &&
            kind!=frontend::Token::Kind::none && kind!=frontend::Token::Kind::kw_void) {
            const auto slot=reuse?prior->value_slot:program.globals.size();
            if (reuse && (prior->guard_slot!=slot || program.globals.at(slot)!=type))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,"shared initialization storage shape changed"});
            if (!reuse) {
                program.globals.push_back(type);
                shared_storage.push_back({build.function.declaration,span,build.template_arguments,
                    build.mutabilities,build.meta_expansion_path,build.function.readonly_receiver,slot,slot});
            }
            const auto address=global_address(build,slot,type,span);
            // A non-initialization GlobalAddress with this marker designates
            // the immutable, statically initialized primitive directly.
            build.function.blocks.at(build.current_block.index()).instructions.back().operation=frontend::Token::Kind::kw_const;
            build.scopes.back().push_back(LocalBinding{variable.name,{},address,type,false,true,true});
            describe_local(build.scopes.back().back(),span,core::SemanticKind::variable);
            return {};
        }
    }
    if (reuse && prior->guard_slot==prior->value_slot)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,"shared initialization storage shape changed"});
    const usize guard_slot = reuse ? prior->guard_slot : program.globals.size();
    const usize prior_slot = reuse ? prior->value_slot : 0;
    if (!reuse) {
        program.globals.push_back(bool_type);
        if (variable.thread_local_storage) program.thread_local_slots.insert(guard_slot);
    }
    const auto guard = global_address(build, guard_slot, bool_type, span);
    const auto test = make_value(build, bool_type, span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load;
    load.result = test;
    load.type = bool_type;
    load.span = span;
    load.arguments = {guard};
    append_instruction(build, std::move(load));
    const auto origin = build.current_block;
    const auto initialize = add_block(build);
    build.current_block = initialize;
    auto initialized = lower_variable(build, variable, span);
    if (!initialized) return initialized;
    auto& binding = build.scopes.back().back();
    const usize slot = reuse ? prior_slot : program.globals.size();
    // References occupy a slot containing their designated address. Check the
    // exact slot type before promotion so one lookup context cannot silently
    // reinterpret storage established by another.
    Type storage = binding.type;
    if (binding.borrowed) {
        ++storage.pointer_depth;
        storage.reference_access = binding.readonly ? 1 : 2;
    }
    if (reuse) {
        if (program.globals.at(slot) != storage ||
            program.thread_local_slots.contains(slot) != variable.thread_local_storage)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "shared variable has conflicting storage types in the same specialization"});
    } else {
        program.globals.push_back(storage);
        if (variable.thread_local_storage) program.thread_local_slots.insert(slot);
    }
    auto promoted = promote_program_storage(build, binding, slot, span, variable.thread_local_storage);
    if (!promoted) return promoted;
    if (!reuse) shared_storage.push_back({build.function.declaration, span, build.template_arguments,
        build.mutabilities, build.meta_expansion_path, build.function.readonly_receiver, guard_slot, slot});
    set_destruction_flag(build, guard, true, span);
    const auto initialized_block = build.current_block;
    const auto continuation = add_block(build);
    build.function.blocks.at(initialized_block.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
    build.function.blocks.at(origin.index()).terminator = {
        .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = test,
        .target = continuation, .alternate_target = initialize, .span = span};
    build.current_block = continuation;
    const auto storage_type = program.globals.at(slot);
    binding.address = global_address(build, slot, storage_type, span);
    if (storage_type.reference_access) {
        const auto designated = make_value(build, storage_type, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.type = storage_type;
        load.result = designated;
        load.arguments = {binding.address};
        load.span = span;
        append_instruction(build, std::move(load));
        binding.address = designated;
    }
    binding.value = {};
    return {};
}

} // namespace intermediate
