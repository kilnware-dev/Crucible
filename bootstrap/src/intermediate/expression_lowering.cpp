#include "intermediate/expression_lowering.hpp"
#include "frontend/ast/expr/numeric.hpp"
#include "core/intrinsic.hpp"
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
#include <string>
#include <string_view>
#include <utility>

namespace intermediate {

std::optional<std::vector<usize>> ast_lowerer::public_base_path(Class::ID source, Class::ID target) const {
    std::vector<std::pair<std::vector<usize>, bool>> paths;
    std::vector<usize> path;
    const auto visit = [&](auto&& self, Class::ID current, bool accessible) -> void {
        if (current == target) { paths.emplace_back(path, accessible); return; }
        const auto* definition = program.find(current);
        if (!definition || paths.size() > 1) return;
        for (usize i = 0; i < definition->fields.size(); ++i) {
            const auto& field = definition->fields[i];
            if (!field.base) continue;
            path.push_back(i);
            self(self, field.type.class_type, accessible && !field.private_member);
            path.pop_back();
        }
    };
    visit(visit, source, true);
    if (paths.size() != 1 || !paths.front().second) return std::nullopt;
    return paths.front().first;
}

Value::ID ast_lowerer::snapshot_owned_local_address(FunctionBuild& build, Value::ID address, SourceSpan span) {
    if (!program.state_proofs || !address) return address;
    bool owner=false;
    for (const auto& scope:build.scopes) for (const auto& binding:scope)
        if (binding.address==address && !binding.borrowed && !binding.parameter && !binding.owns_failure_storage &&
            !binding.temporary_union_owner && binding.destruction_flag && !binding.type.pointer_depth) owner=true;
    if (!owner) return address;
    // The compiler-owned lexical slot may later be rebound to a replacement
    // generation. A source evaluation that captures its current designation
    // must keep its own SSA identity, not observe that future rebinding.
    const auto type=build.value_types.at(address);
    const auto snapshot=make_value(build,type,span);
    Function::Instruction identity{};identity.kind=Function::Instruction::Kind::Conversion;
    identity.result=snapshot;identity.type=type;identity.operand_type=type;
    identity.arguments={address};identity.span=span;
    append_instruction(build,std::move(identity));
    return snapshot;
}

core::Result<Value::ID> ast_lowerer::qualify_reference(FunctionBuild& build, Value::ID value, Type target, SourceSpan span) {
    if (!value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference requires a designation"});
    // Nonconsuming class reference qualification preserves the allocation.
    // The backend checks actual alias uses and lifetime changes before emitting
    // a location. Scalar reference exclusions and all relocations stay intact.
    exclude_debug_binding(build, value, target.reference_access != 3);
    Type source = build.value_types.at(value);
    if (source.class_type != target.class_type && source.pointer_depth == 1 && target.pointer_depth == 1 &&
        target.reference_access != 3 && !(target.reference_access == 2 && source.reference_access == 1)) {
        auto path = public_base_path(source.class_type, target.class_type);
        if (path) {
            for (auto index : *path) {
                const auto& base = program.find(source.class_type)->fields[index];
                Type pointer = base.type;
                ++pointer.pointer_depth;
                pointer.reference_access = source.reference_access;
                const auto address = make_value(build, pointer, span);
                Function::Instruction field{};
                field.kind = Function::Instruction::Kind::FieldAddress;
                field.type = pointer;
                field.operand_type = Type{source.class_type, 0};
                field.result = address;
                field.field_index = index;
                field.span = span;
                field.arguments = {value};
                append_instruction(build, std::move(field));
                value = address;
                source = pointer;
            }
        }
    }
    auto source_object=source,target_object=target;
    if (source_object.pointer_depth) source_object.remove_pointers();
    if (target_object.pointer_depth) target_object.remove_pointers();
    if (source.class_type != target.class_type || source.pointer_depth != target.pointer_depth ||
        source_object.mutable_pointers!=target_object.mutable_pointers ||
        (target.reference_access == 2 && source.reference_access == 1))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference qualification would grant mutable access or change its type"});
    if (source == target) return snapshot_owned_local_address(build,value,span);
    const auto result = make_value(build, target, span);
    Function::Instruction conversion{};
    conversion.kind = Function::Instruction::Kind::Conversion;
    conversion.conversion = Function::Instruction::ConversionKind::Identity;
    conversion.type = target;
    conversion.operand_type = source;
    conversion.result = result;
    conversion.span = span;
    conversion.arguments = {value};
    append_instruction(build, std::move(conversion));
    return result;
}

core::Result<Value::ID> ast_lowerer::bind_reference(FunctionBuild& build, frontend::ast::Expression::ID expression, Type target) {
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
        if (unary.operation == frontend::Token::Kind::punc_at) {
            expression = unary.operand;
        }
    }
    if (expression.kind == context.expressions.kind<frontend::ast::expr::New>() ||
        expression.kind == context.expressions.kind<frontend::ast::expr::ResultDispatch>() ||
        expression.kind == context.expressions.kind<frontend::ast::expr::Call>()) {
        auto value = expression.kind == context.expressions.kind<frontend::ast::expr::ResultDispatch>()
            ? lower_result_dispatch(build, context.expressions.get<frontend::ast::expr::ResultDispatch>(expression), expression.span, target)
            : lower_expression(build, expression);
        if (!value) return value;
        if (!*value || !build.value_types.at(*value).pointer_depth ||
            (expression.kind != context.expressions.kind<frontend::ast::expr::New>() && !build.value_types.at(*value).reference_access))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "reference requires a reference-valued initializer"});
        return qualify_reference(build, *value, target, expression.span);
    }
    auto location = lower_lvalue(build, expression);
    if (!location) return std::unexpected(location.error());
    return bind_reference_location(build, *location, target, expression.span);
}

core::Result<Value::ID> ast_lowerer::bind_reference_location(FunctionBuild& build, LValue location, Type target, SourceSpan span) {
    if (!location.address || !target.reference_access)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference requires a designation"});
    if (target.reference_access == 2 && location.readonly)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "cannot bind mutable reference to immutable designation"});
    Type wanted = target;
    wanted.reference_access = 0;
    wanted.remove_pointers();
    // Compare the entire designated type, including every pointer's mutability.
    // A reference to a pointer is never a reference conversion between pointees.
    if (location.type != wanted && (location.type.pointer_depth || wanted.pointer_depth ||
        !public_base_path(location.type.class_type, wanted.class_type)))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference initializer has the wrong designated type"});
    return qualify_reference(build, location.address, target, span);
}

core::Result<Value::ID> ast_lowerer::bind_call_reference(FunctionBuild& build, const CallArgument& argument, Type target, SourceSpan span) {
    if ((target.reference_access == 2) != argument.marked || (target.reference_access == 3) != argument.consuming)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference argument has the wrong access marker"});
    if (argument.consuming) {
        auto source = relocate_location(build, argument.expression, false, true);
        if (!source) return std::unexpected(source.error());
        return bind_reference_location(build, *source, target, span);
    }
    return bind_reference_location(build, argument.location, target, span);
}

core::Result<ast_lowerer::CallArgument> ast_lowerer::inspect_argument(FunctionBuild& build, frontend::ast::Expression::ID expression) {
    CallArgument info{expression};
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
        if (unary.operation == frontend::Token::Kind::punc_dollar) {
            info.consuming = true;
            info.expression = unary.operand;
        } else if (unary.operation == frontend::Token::Kind::punc_at) {
            info.marked = true;
            info.expression = unary.operand;
        }
    }
    if (info.marked) {
        // Evaluate the marked designation once. The selected reference
        // parameter will use this address, not evaluate the operand again.
        auto location = lower_lvalue(build, info.expression);
        if (!location) return std::unexpected(location.error());
        if (!location->address || location->readonly)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "mutable argument requires a mutable designation"});
        info.location = *location;
        info.location.address=snapshot_owned_local_address(build,info.location.address,expression.span);
        return info;
    }
    if (info.expression.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
        const auto name = context.expressions.get<frontend::ast::expr::Reference>(info.expression).name;
        if (const auto* binding = lookup_local(build.scopes, build.lookup_scope_floor, name, LocalLookupMode::all)) {
            if (binding->relocated) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "use of relocated argument"});
            info.location = {snapshot_owned_local_address(build,binding->address,expression.span), binding->type, binding->readonly};
            return info;
        }
        auto global = lookup_global(build, name, expression.span);
        if (!global) return std::unexpected(global.error());
        if (*global) {
            info.location = **global;
            return info;
        }
    }
    return info;
}

core::Result<std::vector<std::pair<IdentifierTable::Symbol, bool>>> ast_lowerer::signature_mutabilities(
    const frontend::ast::decl::Function& declaration, std::span<const std::pair<IdentifierTable::Symbol, bool>> initial) {
    using K = frontend::Token::Kind;
    auto result = std::vector<std::pair<IdentifierTable::Symbol, bool>>(initial.begin(), initial.end());
    const auto& params = context.parameter_lists.at(declaration.parameters.index());
    const auto uses_auto = [&](auto&& self, frontend::ast::Type::ID id) -> bool {
        const auto* syntax = type_syntax(id);
        if (!syntax) return false;
        if (syntax->qualifier == K::kw_auto) return true;
        return std::any_of(syntax->template_arguments.begin(), syntax->template_arguments.end(),
            [&](auto child) { return self(self, child); });
    };
    const auto any_auto = [&](const auto& list) {
        return std::any_of(list.begin(), list.end(), [&](auto id) { return uses_auto(uses_auto, id); });
    };
    if (!declaration.receiver_deduced && !any_auto(params.types) &&
        !any_auto(declaration.return_alternatives) && !any_auto(declaration.failure_types)) return result;
    const auto find = [&](IdentifierTable::Symbol name) {
        return std::find_if(result.begin(), result.end(), [&](const auto& entry) { return entry.first == name; });
    };
    const auto set = [&](IdentifierTable::Symbol name, bool mut) {
        if (name && find(name) == result.end()) result.emplace_back(name, mut);
    };
    if (declaration.has_receiver && !declaration.receiver_deduced)
        set(sources.identifier_table().intern("this"), declaration.receiver_mutable);
    for (usize i = 0; i < params.types.size(); ++i) {
        const auto* syntax = type_syntax(params.types[i]);
        if (syntax && syntax->immediate_qualifier() == K::kw_auto) continue;
        const bool pointer = syntax && syntax->pointer_depth && syntax->reference_kind == K::none;
        const bool mut = pointer || !syntax || (syntax->reference_kind == K::punc_ampersand
            ? syntax->immediate_qualifier() == K::kw_mut
            : syntax->qualifier != K::kw_const);
        set(params.names[i], mut);
        if (pointer)
            set(sources.identifier_table().intern("*" + std::string(sources.identifier_table().find(params.names[i]))),
                syntax->immediate_qualifier() == K::kw_mut);
    }
    const auto add_globals = [&](auto&& self, frontend::ast::Type::ID id) -> core::Result<void> {
        const auto* syntax = type_syntax(id);
        if (!syntax) return {};
        if (syntax->qualifier == K::kw_auto && syntax->qualifier_source && find(syntax->qualifier_source) == result.end() &&
            std::find(params.names.begin(), params.names.end(), syntax->qualifier_source) == params.names.end() &&
            !(declaration.has_receiver && syntax->qualifier_source == sources.identifier_table().intern("this"))) {
            auto global = global_mutability(syntax->qualifier_source, declaration.name, declaration.owner_class, declaration.span);
            if (!global) return std::unexpected(global.error());
            if (!*global) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                "auto mutability source is not visible"});
            set(syntax->qualifier_source, **global);
        }
        for (auto part : syntax->template_arguments) {
            auto checked = self(self, part);
            if (!checked) return checked;
        }
        return {};
    };
    for (const auto* list : {&params.types, &declaration.return_alternatives, &declaration.failure_types})
        for (auto id : *list) {
            auto checked = add_globals(add_globals, id);
            if (!checked) return std::unexpected(checked.error());
        }
    for (usize pass = 0; pass < params.types.size(); ++pass)
        for (usize i = 0; i < params.types.size(); ++i) {
            const auto* syntax = type_syntax(params.types[i]);
            if (!syntax || syntax->qualifier != K::kw_auto || find(params.names[i]) != result.end()) continue;
            const auto source = find(syntax->qualifier_source);
            if (source != result.end()) set(params.names[i], source->second);
        }
    return result;
}

core::Result<std::vector<std::pair<IdentifierTable::Symbol, bool>>> ast_lowerer::deduce_mutabilities(
    const frontend::ast::decl::Function& declaration, std::span<const CallArgument> arguments, bool mutable_receiver) {
    using K = frontend::Token::Kind;
    std::vector<std::pair<IdentifierTable::Symbol, bool>> result;
    if (declaration.receiver_deduced) result.emplace_back(sources.identifier_table().intern("this"), mutable_receiver);
    const auto& params = context.parameter_lists.at(declaration.parameters.index());
    usize position = 0;
    for (; position < params.types.size(); ++position)
        if (const auto* syntax = type_syntax(params.types[position]); syntax && syntax->pack_expansion) break;
    const bool pack = position < params.types.size();
    const usize fixed = params.types.size() - (pack ? 1 : 0);
    if ((!pack && arguments.size() > fixed) ||
        (arguments.size() < fixed && (params.defaults.size() < fixed || !params.defaults[arguments.size()].kind)))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, declaration.span, "argument count does not match"});
    const usize count = pack && arguments.size() >= fixed ? arguments.size() - fixed : 0;
    const auto declared_index = [&](usize i) {
        if (!pack || i < position) return i;
        if (i < position + count) return position;
        return i - count + 1;
    };
    for (usize i = 0; i < arguments.size(); ++i) {
        const auto j = declared_index(i);
        const auto* syntax = type_syntax(params.types[j]);
        if (syntax && syntax->qualifier == K::kw_auto && syntax->qualifier_source == params.names[j])
            result.emplace_back(params.names[j], arguments[i].marked);
    }
    auto completed = signature_mutabilities(declaration, result);
    if (!completed) return completed;
    result = std::move(*completed);
    for (usize i = 0; i < arguments.size(); ++i) {
        const auto* syntax = type_syntax(params.types[declared_index(i)]);
        if (!syntax || syntax->reference_kind != K::punc_ampersand) {
            if (arguments[i].marked) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "unexpected mutable argument marker"});
            continue;
        }
        bool mut = syntax->immediate_qualifier() == K::kw_mut;
        if (syntax->immediate_qualifier() == K::kw_auto) {
            const auto it = std::find_if(result.begin(), result.end(), [&](const auto& entry) { return entry.first == syntax->qualifier_source; });
            if (it == result.end()) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "undeduced mutability source"});
            mut = it->second;
        }
        if (!arguments[i].location.address || (mut && (!arguments[i].marked || arguments[i].location.readonly)) ||
            (arguments[i].marked && !mut))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "reference argument does not satisfy its mutability qualifier"});
    }
    return result;
}

core::Result<Value::ID> ast_lowerer::lower_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    if (cancellation.stop_requested())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "compilation cancelled"});
    const bool full = build.expression_depth++ == 0;
    auto value = lower_expression_body(build, expression, expected);
    --build.expression_depth;
    if (value && full && *value) consume_associated_value(build, *value, expression.span);
    if (value && full && !build.expression_temporaries.empty() && build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
        auto cleanup = cleanup_expression_temporaries(build, expression.span, true);
        if (!cleanup) return std::unexpected(cleanup.error());
    }
    return value;
}

core::Result<Value::ID> ast_lowerer::lower_union_initializer(FunctionBuild& build, frontend::ast::Expression::ID expression, Type target) {
    const auto* definition = program.find(target.class_type);
    if (target.pointer_depth || !definition || !definition->result_type || definition->failure_transport)
        return lower_expression(build, expression, target);
    const auto alternatives = definition->result_alternatives;
    auto value = lower_expression(build, expression);
    if (!value) return value;
    auto type = *value ? build.value_types.at(*value) : builtin_type(frontend::Token::Kind::kw_void);
    if (type == target) return value;
    const auto alternative = std::find(alternatives.begin(), alternatives.end(), type);
    if (alternative == alternatives.end())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "tagged-union initializer does not match an alternative"});
    auto payload = copy_for_value(build, *value, expression.span);
    if (!payload) return payload;
    auto result = make_value(build, target, expression.span);
    Function::Instruction construct{};
    construct.kind = Function::Instruction::Kind::MakeResult;
    construct.result = result;
    construct.type = target;
    construct.result_alternative_index = static_cast<usize>(alternative - alternatives.begin());
    construct.span = expression.span;
    if (*payload) construct.arguments.push_back(*payload);
    append_instruction(build, std::move(construct));
    return result;
}

std::optional<usize> ast_lowerer::initializer_list_conversion_rank(FunctionBuild& caller,
    frontend::ast::Expression::ID expression, Type target) {
    const auto element = initializer_list_element(target);
    if (!element.class_type || expression.kind != context.expressions.kind<frontend::ast::expr::InitializerList>())
        return std::nullopt;
    const auto syntax_elements = context.expressions.get<frontend::ast::expr::InitializerList>(expression).elements;
    // Probe the expressions only in a separate build, without evaluating them
    // in the actual caller or consuming its locals. Numeric and null literals
    // are contextual in precisely the same way as other call arguments.
    FunctionBuild probe = caller;
    std::vector<Type> inferred_failures, inferred_results;
    if (caller.failure_probe) { inferred_failures = *caller.failure_probe; probe.failure_probe = &inferred_failures; }
    if (caller.result_probe) { inferred_results = *caller.result_probe; probe.result_probe = &inferred_results; }
    ++probe.expression_depth;
    auto expanded = expand_arguments(probe, syntax_elements);
    if (!expanded) return std::nullopt;
    usize worst_rank = 0;
    for (const auto item : *expanded) {
        auto argument = inspect_argument(probe, item);
        if (!argument || argument->marked) return std::nullopt;
        Type source{};
        if (!frontend::ast::is_meta_numeric(context, argument->expression) &&
            argument->expression.kind != context.expressions.kind<frontend::ast::expr::Nullptr>()) {
            auto value = lower_expression(probe, item);
            if (!value || !*value) return std::nullopt;
            // A returned ordinary reference is a designation from which the
            // backing element is initialized, not a reference-valued element.
            value = read_designation(probe, *value, item.span);
            if (!value || !*value) return std::nullopt;
            source = probe.value_types.at(*value);
            if (!argument->location.address) {
                if (auto location = probe.designated_values.find(*value); location != probe.designated_values.end())
                    argument->location = {location->second, source, probe.readonly_designations.contains(*value)};
            }
        }
        auto rank = argument_conversion_rank(source, element, *argument);
        if (!rank) return std::nullopt;
        worst_rank = std::max(worst_rank, *rank);
    }
    return worst_rank;
}

core::Result<Value::ID> ast_lowerer::lower_initializer_list(FunctionBuild& build,
    frontend::ast::Expression::ID expression, Type expected) {
    using I = Function::Instruction;
    const auto element = initializer_list_element(expected);
    if (!element.class_type)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "initializer-list argument requires a contextual initializer_list<T> value type"});
    const auto syntax_elements = context.expressions.get<frontend::ast::expr::InitializerList>(expression).elements;
    auto expanded = expand_arguments(build, syntax_elements);
    if (!expanded) return std::unexpected(expanded.error());
    const auto& elements = *expanded;
    const auto usize_type = builtin_type(frontend::Token::Kind::kw_usize);
    Type data_type = element;
    ++data_type.pointer_depth;
    // Access through a list never grants permission to mutate a backing element.
    data_type.set_mutable_pointee(false);
    auto allocate = [&](Type object, SourceSpan span) {
        auto pointer = object;
        ++pointer.pointer_depth;
        const auto address = make_value(build, pointer, span);
        I instruction{};
        instruction.kind = I::Kind::Allocate;
        instruction.result = address; instruction.type = pointer;
        instruction.operand_type = object; instruction.span = span;
        // The native backend hoists fixed-size storage into the entry. The
        // abstract lifetime starts at each evaluation, not at function entry.
        append_instruction(build, std::move(instruction));
        if (program.state_proofs) {
            // Nontrivial backing elements register their own destruction in
            // construction order. This earlier entry ends only the backing
            // storage, after the element cleanups (including failure paths).
            build.expression_temporaries.push_back({object, address, {}, build.scopes.size(),
                build.scopes.empty() ? usize{0} : build.scopes.back().size()});
        }
        return address;
    };
    auto field_address = [&](Value::ID object, Type object_type, Type field_type, usize index, SourceSpan span) {
        auto pointer = field_type;
        ++pointer.pointer_depth;
        auto result = make_value(build, pointer, span);
        I field{};
        field.kind = I::Kind::FieldAddress; field.type = pointer;
        field.operand_type = object_type; field.result = result;
        field.span = span; field.field_index = index; field.arguments = {object};
        append_instruction(build, std::move(field));
        return result;
    };
    auto store = [&](Value::ID destination, Type type, Value::ID value, SourceSpan span) {
        I instruction{};
        instruction.kind = I::Kind::Store; instruction.type = type;
        instruction.span = span; instruction.arguments = {destination, value};
        append_instruction(build, std::move(instruction));
    };
    Value::ID data{};
    if (elements.empty()) {
        data = make_value(build, data_type, expression.span);
        I null{};
        null.kind = I::Kind::NullPointer; null.type = data_type;
        null.result = data; null.span = expression.span;
        append_instruction(build, std::move(null));
    } else {
        auto backing_type = array_type(element, elements.size(), expression.span);
        if (!backing_type) return std::unexpected(backing_type.error());
        const auto backing = allocate(*backing_type, expression.span);
        for (usize index = 0; index < elements.size(); ++index) {
            const auto item = elements[index];
            const auto destination = field_address(backing, *backing_type, element, index, item.span);
            if (index == 0) {
                auto readonly_data = qualify_reference(build, destination, data_type, item.span);
                if (!readonly_data) return readonly_data;
                data = *readonly_data;
            }
            // Construct a single backing element. Never register the complete
            // array as live: a later element may raise before finishing.
            struct DestinationGuard {
                FunctionBuild& build;
                std::optional<FunctionBuild::PreferredConstruction> previous;
                ~DestinationGuard() { build.preferred_construction = previous; }
            } guard{build, build.preferred_construction};
            build.preferred_construction = FunctionBuild::PreferredConstruction{item.span, element, destination};
            auto value = lower_expression(build, item, element);
            if (!value) return value;
            if (!*value || build.value_types.at(*value) != element || build.raised_outcomes.contains(*value))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, item.span,
                    "initializer-list element does not initialize its contextual element type"});
            auto copied = copy_for_value(build, *value, item.span);
            if (!copied) return copied;
            if (!*copied || build.value_types.at(*copied) != element || build.raised_outcomes.contains(*copied))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, item.span,
                    "initializer-list element copy did not establish its contextual element type"});
            // Direct construction, copying, or moving can target the array
            // slot itself. Only a value with different storage needs a store.
            const auto storage = build.construction_storage.find(*copied);
            if (storage == build.construction_storage.end() || storage->second != destination)
                store(destination, element, *copied, item.span);
            if (storage != build.construction_storage.end()) build.construction_storage.erase(storage);
            if (!element.pointer_depth && builtin_kind(element) == frontend::Token::Kind::none)
                register_expression_temporary(build, element, destination, item.span);
        }
    }
    const auto size = make_value(build, usize_type, expression.span);
    I constant{};
    constant.kind = I::Kind::Integer; constant.result = size;
    constant.type = usize_type; constant.integer = std::to_string(elements.size());
    constant.span = expression.span;
    append_instruction(build, std::move(constant));
    const auto view = allocate(expected, expression.span);
    store(field_address(view, expected, data_type, 0, expression.span), data_type, data, expression.span);
    store(field_address(view, expected, usize_type, 1, expression.span), usize_type, size, expression.span);
    const auto result = make_value(build, expected, expression.span);
    I load{};
    load.kind = I::Kind::Load; load.type = expected;
    load.result = result; load.span = expression.span; load.arguments = {view};
    append_instruction(build, std::move(load));
    return result;
}

core::Result<Value::ID> ast_lowerer::lower_expression_body(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    if (expression.kind == context.expressions.kind<frontend::ast::expr::InitializerList>())
        return lower_initializer_list(build, expression, expected);
    const Type boolean_type = builtin_type(frontend::Token::Kind::kw_bool);
    if (expected == boolean_type) {
        const auto null_kind = context.expressions.kind<frontend::ast::expr::Nullptr>();
        auto value = lower_expression_raw(build, expression, expression.kind == null_kind
            ? builtin_type(frontend::Token::Kind::kw_void, 1) :
            expression.kind == context.expressions.kind<frontend::ast::expr::ResultDispatch>() ? boolean_type : Type{});
        if (!value || !*value) return value;
        value = read_designation(build, *value, expression.span);
        if (!value || !*value) return value;
        const Type source = build.value_types.at(*value);
        if (source == boolean_type) return value;
        if (implicit_conversion_rank(source, boolean_type, true, expression.span))
            return convert_implicit(build, *value, boolean_type, expression.span);
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "operand cannot implicitly convert to bool"});
    }
    // A meta literal must obtain its concrete context from the selected
    // constructor parameter, never from an arbitrary default integer type.
    const auto* expected_class = program.find(expected.class_type);
    if (expected_class && expected_class->declaration.index && expected_class->builtin_type == frontend::Token::Kind::none &&
        !expected.pointer_depth && !expected.reference_access &&
        (frontend::ast::is_meta_numeric(context, expression) || expression.kind == context.expressions.kind<frontend::ast::expr::Nullptr>())) {
        auto info = inspect_argument(build, expression);
        if (!info) return std::unexpected(info.error());
        auto constructor = select_implicit_constructor({}, expected, expression.span, &*info);
        if (!constructor) return std::unexpected(constructor.error());
        if (constructor->declaration) {
            auto operand = lower_expression(build, expression, constructor->parameter);
            if (!operand) return operand;
            return lower_constructor_conversion(build, *operand, expected, *constructor, expression.span);
        }
    }
    // Boolean literals already have the concrete type bool. When an
    // ordinary user-defined conversion is available, lower the literal in
    // that intrinsic type before converting, rather than asking the literal
    // materializer to construct the destination type itself.
    const bool convert_boolean_literal = expression.kind == context.expressions.kind<frontend::ast::expr::Boolean>() &&
        expected != Type{} && !expected.reference_access &&
        implicit_conversion_rank(boolean_type, expected, true, expression.span).has_value();
    auto value = lower_expression_raw(build, expression, convert_boolean_literal ? Type{} : expected);
    if (!value || !*value || expected == Type{} || expected.reference_access) return value;
    Type designated = build.value_types.at(*value);
    if (!designated.reference_access) {
        if (find_lambda(designated)) {
            const auto* target = program.find(expected.class_type);
            if (target && target->function_signature && expected.pointer_depth == 1)
                return lambda_address(build, designated, expected, expression.span);
        }
        if (!implicit_conversion_rank(designated, expected, true, expression.span)) return value;
        return convert_implicit(build, *value, expected, expression.span);
    }
    designated.remove_pointers();
    designated.reference_access = 0;
    if (!implicit_conversion_rank(designated, expected, true, expression.span)) return value;
    auto loaded = make_value(build, designated, expression.span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load;
    load.type = designated; load.result = loaded;
    load.span = expression.span; load.arguments = {*value};
    append_instruction(build, std::move(load));
    build.designated_values.emplace(loaded, *value);
    return convert_implicit(build, loaded, expected, expression.span);
}

core::Result<Value::ID> ast_lowerer::convert_implicit(FunctionBuild& build, Value::ID value, Type target, SourceSpan span, LValue source_location, Value::ID temporary_flag) {
    const Type source = build.value_types.at(value);
    if (find_lambda(source) && target.pointer_depth == 1) {
        const auto* target_definition = program.find(target.class_type);
        if (target_definition && target_definition->function_signature)
            return lambda_address(build, source, target, span);
    }
    const auto rank = implicit_conversion_rank(source, target, true, span);
    if (!rank) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
        "argument cannot be converted to the parameter type"});
    if (source == target) return value;
    if (*rank == 3) {
        CallArgument argument{};
        argument.expression.span = span;
        argument.location = source_location;
        if (const auto location = build.designated_values.find(value); location != build.designated_values.end())
            argument.location = {location->second, source, build.readonly_designations.contains(value)};
        auto constructor = select_implicit_constructor(source, target, span, &argument);
        if (!constructor) return std::unexpected(constructor.error());
        auto conversion = select_conversion_function(source, target, span, true);
        if (!conversion) return std::unexpected(conversion.error());
        if (*conversion && constructor->declaration)
            return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "ambiguous user-defined conversion"});
        if (constructor->declaration) return lower_constructor_conversion(build, value, target, *constructor, span, argument.location, temporary_flag);
        return lower_class_conversion(build, value, target, span, true);
    }
    Function::Instruction conversion{};
    conversion.kind = Function::Instruction::Kind::Conversion;
    conversion.conversion = Function::Instruction::ConversionKind::NumericPromotion;
    conversion.result = make_value(build, target, span);
    conversion.type = target;
    conversion.operand_type = source;
    conversion.arguments = {value};
    conversion.span = span;
    const auto result = conversion.result;
    append_instruction(build, std::move(conversion));
    return result;
}

core::Result<std::pair<frontend::ast::Declaration::ID, Type>> ast_lowerer::select_function_address(IdentifierTable::Symbol name,
                                                            Type expected, SourceSpan span) {
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
    const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
    const auto& names = sources.identifier_table();
    IdentifierTable::Symbol qualified{};
    if (names.find(name).find("::") == std::string_view::npos) {
        for (const auto& enclosing : declarations) {
            if (enclosing.span.file != span.file || span.offset < enclosing.span.offset ||
                span.offset >= enclosing.span.offset + enclosing.span.length) continue;
            const auto full = names.find(enclosing.name);
            const auto separator = full.rfind("::");
            if (separator != std::string_view::npos)
                qualified = sources.identifier_table().intern(std::string(full.substr(0, separator + 2)) + std::string(names.find(name)));
            break;
        }
    }
    frontend::ast::Declaration::ID selected{};
    Type selected_type{};
    bool variadic_address = false;
    for (usize index = 0; index < declarations.size(); ++index) {
        const auto& fn = declarations[index];
        const frontend::ast::Declaration::ID id{kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, fn.span};
        if ((fn.name != name && fn.name != qualified) || fn.owner_class ||
            fn.execution_phase == frontend::Token::Kind::kw_meta ||
            !context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty() ||
            !declaration_is_visible(id, span.file, span.offset)) continue;
        if (fn.c_variadic) { variadic_address = true; continue; }
        auto result = resolve_function_result(fn, {}, fn.span);
        if (!result) return std::unexpected(result.error());
        auto transport = resolve_transport(fn, *result, {}, fn.span);
        if (!transport) return std::unexpected(transport.error());
        std::vector<Type> signature{*transport};
        for (auto parameter : context.parameter_lists.at(fn.parameters.index()).types) {
            auto type = resolve_type(parameter, {}, fn.span);
            if (!type) return std::unexpected(type.error());
            signature.push_back(*type);
        }
        const Type pointer = intern_function_signature(fn.function_abi == core::intrinsic_binding ? "" : fn.function_abi, std::move(signature), 1);
        if (expected != Type{} && pointer != expected) continue;
        if (selected.index) {
            const auto& prior = context.declarations.get<frontend::ast::decl::Function>(selected);
            const bool same = pointer == selected_type && prior.name == fn.name &&
                prior.native_extern == fn.native_extern && prior.discardable == fn.discardable &&
                (prior.native_symbol.empty() || fn.native_symbol.empty() || prior.native_symbol == fn.native_symbol);
            const bool prior_declaration = prior.external || prior.forward_declaration;
            const bool next_declaration = fn.external || fn.forward_declaration;
            if (!same || (!prior_declaration && !next_declaration))
                return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "ambiguous function address"});
            if (next_declaration) continue;
        }
        selected = id;
        selected_type = pointer;
    }
    if (!selected.index)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, variadic_address ? "cannot take the address of a C variadic declaration" : "no compatible visible function for address"});
    if (context.declarations.get<frontend::ast::decl::Function>(selected).deleted)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected function is deleted"});
    if (context.declarations.get<frontend::ast::decl::Function>(selected).forward_declaration)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected declaration has no visible definition"});
    return std::pair{selected, selected_type};
}

core::Result<Value::ID> ast_lowerer::lower_function_address(FunctionBuild& build, IdentifierTable::Symbol name, Type expected, SourceSpan span) {
    auto match = select_function_address(name, expected, span);
    if (!match) return std::unexpected(match.error());
    const auto [selected, selected_type] = *match;
    const auto& declaration=context.declarations.get<frontend::ast::decl::Function>(selected);
    if (declaration.abstract_contract && !declaration.external)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,"abstract proof helper has no callable address"});
    const auto intrinsic=core::find_intrinsic(sources.identifier_table().find(declaration.name));
    if (declaration.function_abi == core::intrinsic_binding &&
        (core::abstract_proof_intrinsic(intrinsic) || core::checked_proof_intrinsic(intrinsic)))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,
            "a proof intrinsic has no callable address"});
    if (declaration.function_abi == core::intrinsic_binding && core::source_location_intrinsic(intrinsic))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,
            "a source-location intrinsic has no callable address"});
    sources.mark(span, name, core::SemanticKind::function, false, sources.declaration_name(declaration.span, name, core::SemanticKind::function));
    InstanceKey key{};
    key.declaration = {selected.kind, selected.index};
    key.definition_lookup = {selected.span.file, selected.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::FunctionAddress;
    instruction.callee = ensure_function_slot(request);
    instruction.type = selected_type;
    instruction.result = make_value(build, selected_type, span);
    instruction.span = span;
    const auto value = instruction.result;
    append_instruction(build, std::move(instruction));
    return value;
}

core::Result<Value::ID> ast_lowerer::lower_indirect_call(FunctionBuild& build, Value::ID callee,
    std::span<const frontend::ast::Expression::ID> arguments, SourceSpan span) {
    const auto pointer = build.value_types.at(callee);
    if (find_lambda(pointer)) return lower_lambda_call(build, callee, arguments, span);
    const auto* def = program.find(pointer.class_type);
    if (!def || !def->function_signature || pointer.pointer_depth != 1)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "called value is not a function pointer"});
    const auto signature = def->signature_types;
    if (signature.size() != arguments.size() + 1)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "incorrect indirect call argument count"});
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::IndirectCall;
    instruction.operand_type = pointer;
    instruction.type = signature.front();
    instruction.span = span;
    instruction.arguments.push_back(callee);
    for (usize i = 0; i < arguments.size(); ++i) {
        auto info = inspect_argument(build, arguments[i]);
        if (!info) return std::unexpected(info.error());
        if (requires_explicit_argument_transfer(signature[i + 1], *info))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, arguments[i].span,
                "passing an existing object by value requires explicit ownership transfer"});
        if (info->marked != (signature[i + 1].reference_access == 2))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, arguments[i].span, "argument has the wrong mutable access marker"});
        auto argument = info->marked ? bind_call_reference(build, *info, signature[i + 1], arguments[i].span)
                                     : lower_expression(build, arguments[i], signature[i + 1]);
        if (!argument) return argument;
        if (!*argument || build.value_types.at(*argument) != signature[i + 1])
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "incompatible indirect call argument"});
        auto copied = copy_for_value(build, *argument, arguments[i].span);
        if (!copied) return std::unexpected(copied.error());
        instruction.arguments.push_back(*copied);
    }
    if (!is_void_type(instruction.type))
        instruction.result = make_value(build, instruction.type, span);
    auto result = instruction.result;
    append_instruction(build, std::move(instruction));
    const auto* transport = program.find(signature.front().class_type);
    if (transport && transport->failure_transport && !signature.front().pointer_depth)
        return finish_call(build, result, signature.front(), transport->result_alternatives.front(), span);
    return result;
}

} // namespace intermediate
