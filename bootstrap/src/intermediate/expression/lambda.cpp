#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/initializer_list.hpp"
#include "frontend/ast/expr/numeric.hpp"
#include "frontend/ast/expr/nullptr.hpp"

#include <algorithm>
#include <functional>
#include <string>

namespace intermediate {

const ast_lowerer::LambdaClosure* ast_lowerer::find_lambda(Type type) const {
    if (type.pointer_depth || type.reference_access) return nullptr;
    for (const auto& closure : lambda_closures)
        if (closure.type == type.class_type) return &closure;
    return nullptr;
}

ast_lowerer::LambdaClosure* ast_lowerer::find_lambda(Type type) {
    if (type.pointer_depth || type.reference_access) return nullptr;
    for (auto& closure : lambda_closures)
        if (closure.type == type.class_type) return &closure;
    return nullptr;
}

core::Result<Value::ID> ast_lowerer::lower_lambda(FunctionBuild& build, frontend::ast::Expression::ID expression) {
    using namespace frontend::ast;
    using Capture = expr::Lambda::Capture;
    using CK = expr::Lambda::CaptureKind;
    using I = Function::Instruction;
    using K = frontend::Token::Kind;
    const auto& lambda = context.expressions.get<expr::Lambda>(expression);
    auto error = [](SourceSpan span, std::string message) {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    auto local = [&](IdentifierTable::Symbol name) -> const LocalBinding* {
        for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend(); ++scope)
            for (auto binding = scope->rbegin(); binding != scope->rend(); ++binding)
                if (binding->name == name) return &*binding;
        return nullptr;
    };

    // Find free local names in lexical order. The walker respects each
    // declaration's point of introduction, nested blocks and nested lambdas.
    std::vector<Capture> captures;
    std::optional<CK> fallback;
    std::vector<IdentifierTable::Symbol> bound;
    for (const auto& param : lambda.parameters) bound.push_back(param.name);
    for (const auto& capture : lambda.captures) {
        if (!capture.name) fallback = capture.kind;
        else {
            captures.push_back(capture);
            bound.push_back(capture.name);
        }
    }
    std::vector<std::pair<IdentifierTable::Symbol, SourceSpan>> free_names;
    auto use = [&](IdentifierTable::Symbol name, SourceSpan span) {
        if (!name || std::find(bound.begin(), bound.end(), name) != bound.end()) return;
        if (!local(name)) return;
        if (std::none_of(free_names.begin(), free_names.end(), [&](const auto& item) { return item.first == name; }))
            free_names.emplace_back(name, span);
    };
    std::function<void(Expression::ID)> walk_expression;
    std::function<void(Statement::ID)> walk_statement;
    walk_expression = [&](Expression::ID id) {
        if (!id.kind || !id.index) return;
        const auto& pool = context.expressions;
        if (id.kind == pool.kind<expr::Reference>()) use(pool.get<expr::Reference>(id).name, id.span);
        else if (id.kind == pool.kind<expr::Binary>()) {
            const auto& e = pool.get<expr::Binary>(id);
            walk_expression(e.left); walk_expression(e.right);
        } else if (id.kind == pool.kind<expr::Unary>()) walk_expression(pool.get<expr::Unary>(id).operand);
        else if (id.kind == pool.kind<expr::Conversion>()) walk_expression(pool.get<expr::Conversion>(id).operand);
        else if (id.kind == pool.kind<expr::MemberAccess>()) walk_expression(pool.get<expr::MemberAccess>(id).object);
        else if (id.kind == pool.kind<expr::Subscript>()) {
            const auto& e = pool.get<expr::Subscript>(id);
            walk_expression(e.object); walk_expression(e.index);
        } else if (id.kind == pool.kind<expr::Call>()) {
            const auto& e = pool.get<expr::Call>(id);
            if (!e.receiver.index && !e.callee_expression.index) use(e.unqualified_name ? e.unqualified_name : e.source_name, id.span);
            walk_expression(e.receiver); walk_expression(e.callee_expression);
            for (auto arg : e.arguments) walk_expression(arg);
        } else if (id.kind == pool.kind<expr::InitializerList>()) {
            for (auto item : pool.get<expr::InitializerList>(id).elements) walk_expression(item);
        } else if (id.kind == pool.kind<expr::New>()) {
            const auto& e = pool.get<expr::New>(id);
            for (auto arg : e.arguments) walk_expression(arg);
            walk_expression(e.storage);
        } else if (id.kind == pool.kind<expr::ResultDispatch>()) {
            const auto& e = pool.get<expr::ResultDispatch>(id);
            walk_expression(e.operand);
            for (const auto& branch : e.branches) {
                const auto size = bound.size();
                if (branch.name) bound.push_back(branch.name);
                walk_expression(branch.expression); walk_statement(branch.statement);
                bound.resize(size);
            }
        } else if (id.kind == pool.kind<expr::AssociatedBlock>()) {
            const auto& associated = pool.get<expr::AssociatedBlock>(id);
            walk_expression(associated.operand);
            const auto size = bound.size();
            bound.push_back(sources.identifier_table().intern("this"));
            walk_statement(associated.body);
            bound.resize(size);
        } else if (id.kind == pool.kind<expr::Lambda>()) {
            const auto& inner = pool.get<expr::Lambda>(id);
            for (const auto& capture : inner.captures) {
                if (capture.kind == CK::Initialize) walk_expression(capture.initializer);
                else use(capture.name, capture.span);
            }
            const auto size = bound.size();
            for (const auto& capture : inner.captures) if (capture.name) bound.push_back(capture.name);
            for (const auto& param : inner.parameters) bound.push_back(param.name);
            walk_statement(inner.body);
            bound.resize(size);
        }
    };
    walk_statement = [&](Statement::ID id) {
        if (!id.kind || !id.index) return;
        const auto& pool = context.statements;
        const auto size = bound.size();
        if (id.kind == pool.kind<stmt::Block>()) {
            for (auto item : pool.get<stmt::Block>(id).statements) walk_statement(item);
        } else if (id.kind == pool.kind<stmt::Declaration>()) {
            const auto& declaration = pool.get<stmt::Declaration>(id).declaration;
            if (declaration.kind == context.declarations.kind<decl::Variable>()) {
                const auto& variable = context.declarations.get<decl::Variable>(declaration);
                walk_expression(variable.initializer);
                for (auto arg : variable.constructor_arguments) walk_expression(arg);
                walk_expression(variable.constructor_dispatch);
                bound.push_back(variable.name);
                return;
            }
        } else if (id.kind == pool.kind<stmt::Return>()) walk_expression(pool.get<stmt::Return>(id).expression);
        else if (id.kind == pool.kind<stmt::Expression>()) walk_expression(pool.get<stmt::Expression>(id).expression);
        else if (id.kind == pool.kind<stmt::Discard>()) walk_expression(pool.get<stmt::Discard>(id).expression);
        else if (id.kind == pool.kind<stmt::Conditional>()) {
            const auto& s = pool.get<stmt::Conditional>(id);
            walk_expression(s.condition); walk_statement(s.then_branch); walk_statement(s.else_branch);
        } else if (id.kind == pool.kind<stmt::For>()) {
            const auto& s = pool.get<stmt::For>(id);
            walk_expression(s.initializer);
            bound.push_back(s.variable_name);
            walk_expression(s.condition); walk_expression(s.increment); walk_statement(s.body);
        } else if (id.kind == pool.kind<stmt::MetaIteration>()) {
            walk_statement(pool.get<stmt::MetaIteration>(id).body);
        } else if (id.kind == pool.kind<stmt::While>()) {
            const auto& s = pool.get<stmt::While>(id);
            walk_expression(s.condition); walk_statement(s.body);
        } else if (id.kind == pool.kind<stmt::Switch>()) {
            const auto& s = pool.get<stmt::Switch>(id);
            walk_expression(s.selector); walk_statement(s.body);
        } else if (id.kind == pool.kind<stmt::SwitchLabel>()) walk_expression(pool.get<stmt::SwitchLabel>(id).value);
        bound.resize(size);
    };
    walk_statement(lambda.body);
    for (const auto& [name, span] : free_names) {
        if (!fallback) return error(span, "local variable is not captured by lambda");
        captures.push_back({name, *fallback, {}, span});
    }

    // Evaluate the capture initializers in the enclosing function, before
    // making the closure. Each owned value remains responsible for cleanup
    // until its ownership is transferred into the closure's storage.
    std::vector<LambdaCapture> fields;
    std::vector<Value::ID> values;
    std::vector<Value::ID> capture_storage;
    for (const auto& capture : captures) {
        Value::ID value {};
        Type type {};
        bool readonly = false;
        if (capture.kind == CK::Initialize) {
            const auto kind = capture.initializer.kind;
            if (kind == context.expressions.kind<expr::Reference>() ||
                kind == context.expressions.kind<expr::MemberAccess>() ||
                kind == context.expressions.kind<expr::Subscript>() ||
                (kind == context.expressions.kind<expr::Unary>() &&
                    context.expressions.get<expr::Unary>(capture.initializer).operation == K::punc_star)) {
                FunctionBuild probe = build;
                auto source = lower_lvalue(probe, capture.initializer);
                if (source) readonly = source->readonly;
            }
            auto initial = lower_expression(build, capture.initializer);
            if (!initial) return initial;
            auto copied = copy_for_value(build, *initial, capture.span);
            if (!copied) return copied;
            value = *copied;
        } else {
            const auto* binding = local(capture.name);
            if (!binding || binding->relocated) return error(capture.span, "capture must name a live enclosing local");
            readonly = binding->readonly || (build.readonly_receiver &&
                sources.identifier_table().find(capture.name) == "this");
            auto reference = context.expressions.emplace<expr::Reference>(capture.span, expr::Reference{capture.name});
            if (capture.kind == CK::Reference) {
                if (!binding->address) return error(capture.span, "reference capture requires an addressable object");
                auto location = lower_lvalue(build, reference);
                if (!location) return std::unexpected(location.error());
                type = location->type;
                ++type.pointer_depth;
                auto address = qualify_reference(build, location->address, type, capture.span);
                if (!address) return address;
                value = *address;
            } else {
                if (capture.kind == CK::Relocate)
                    reference = context.expressions.emplace<expr::Unary>(capture.span, expr::Unary {K::punc_dollar, reference});
                auto initial = lower_expression(build, reference);
                if (!initial) return initial;
                auto copied = copy_for_value(build, *initial, capture.span);
                if (!copied) return copied;
                value = *copied;
            }
        }
        if (!value) return error(capture.span, "lambda capture initializer must produce a value");
        if (capture.kind != CK::Reference) type = build.value_types.at(value);
        if (is_void_type(type) || (capture.kind != CK::Reference && type.reference_access))
            return error(capture.span, "invalid lambda capture type");
        if (auto complete = complete_class(type, capture.span); !complete) return std::unexpected(complete.error());
        Value::ID storage_address {};
        if (capture.kind != CK::Reference && !type.pointer_depth && builtin_kind(type) == K::none) {
            auto storage = allocate_local(build, {}, type, value, capture.span);
            if (!storage) return std::unexpected(storage.error());
            storage_address = *storage;
        }
        fields.push_back({capture, type, readonly});
        values.push_back(value);
        capture_storage.push_back(storage_address);
    }
    // Closure type identity must survive inference probes, unlike generated
    // Function::IDs. Use the lexical expression and its semantic context.
    const auto closure_mutabilities = lexical_mutabilities(build);
    LambdaClosure* closure = nullptr;
    for (auto& candidate : lambda_closures) {
        if (candidate.expression.kind == expression.kind && candidate.expression.index == expression.index &&
            candidate.enclosing_lookup.file == instantiation_lookup.file &&
            candidate.enclosing_lookup.offset == instantiation_lookup.offset &&
            candidate.enclosing_readonly_receiver == build.readonly_receiver &&
            candidate.owner == build.owner_class && candidate.mutabilities == closure_mutabilities &&
            candidate.enclosing_arguments == build.template_arguments &&
            candidate.meta_expansion_path == build.meta_expansion_path && candidate.captures.size() == fields.size() &&
            std::equal(candidate.captures.begin(), candidate.captures.end(), fields.begin(), [](const auto& a, const auto& b) {
                return a.syntax.name == b.syntax.name && a.storage_type == b.storage_type && a.readonly == b.readonly;
            })) {
            closure = &candidate;
            break;
        }
    }
    if (!closure) {
        ClassDefinition definition {};
        definition.id = Class::ID {static_cast<u32>(program.classes.size() + 1)};
        definition.name = sources.identifier_table().intern("$lambda." + std::to_string(definition.id.index()));
        definition.span = expression.span;
        definition.layout_complete = true;
        definition.lambda_closure = true;
        for (const auto& field : fields) definition.fields.push_back({field.syntax.name, field.storage_type, field.syntax.span});
        const auto id = definition.id;
        program.classes.push_back(std::move(definition));
        lambda_closures.push_back({id, instantiation_lookup, build.readonly_receiver, expression, fields,
            build.template_parameters, build.template_arguments, build.owner_class, closure_mutabilities, {}, build.meta_expansion_path});
        closure = &lambda_closures.back();
    }
    const Type type {closure->type, 0};
    const Type pointer {closure->type, 1};
    const auto address = make_value(build, pointer, expression.span);
    I allocation {};
    allocation.kind = I::Kind::Allocate; allocation.type = pointer; allocation.operand_type = type;
    allocation.result = address; allocation.span = expression.span;
    append_instruction(build, std::move(allocation));
    const auto zero = make_value(build, type, expression.span);
    I init {};
    init.kind = I::Kind::ZeroInitialize; init.type = type; init.result = zero; init.span = expression.span;
    append_instruction(build, std::move(init));
    I initial_store {};
    initial_store.kind = I::Kind::Store; initial_store.type = type; initial_store.arguments = {address, zero};
    initial_store.span = expression.span;
    append_instruction(build, std::move(initial_store));
    for (usize index = 0; index < fields.size(); ++index) {
        auto slot_type = fields[index].storage_type;
        ++slot_type.pointer_depth;
        const auto slot = make_value(build, slot_type, fields[index].syntax.span);
        I field {};
        field.kind = I::Kind::FieldAddress; field.type = slot_type; field.operand_type = type;
        field.result = slot; field.field_index = index; field.arguments = {address}; field.span = fields[index].syntax.span;
        append_instruction(build, std::move(field));
        I store {};
        store.kind = I::Kind::Store; store.type = fields[index].storage_type;
        store.arguments = {slot, values[index]}; store.span = fields[index].syntax.span;
        append_instruction(build, std::move(store));
        // The temporary no longer owns this value. Remove its cleanup from
        // later control-flow joins; already emitted failure paths retain it.
        if (capture_storage[index]) {
            for (auto& scope : build.scopes)
                for (auto& binding : scope)
                    if (binding.address == capture_storage[index]) binding.relocated = true;
        }
    }
    if (!lambda.template_parameters) {
        auto signature = lambda_signature(*closure, {}, {}, expression.span);
        if (!signature) return std::unexpected(signature.error());
        const bool mutable_receiver = std::any_of(fields.begin(), fields.end(), [](const auto& field) {
            return field.syntax.kind != CK::Reference && !field.readonly;
        });
        auto compiled = compile_lambda(*closure, std::move(signature->first), std::move(signature->second), mutable_receiver);
        if (!compiled) return std::unexpected(compiled.error());
    }
    const auto result = make_value(build, type, expression.span);
    I load {};
    load.kind = I::Kind::Load; load.type = type; load.result = result;
    load.arguments = {address}; load.span = expression.span;
    append_instruction(build, std::move(load));
    build.construction_storage.emplace(result, address);
    return result;
}

core::Result<std::pair<std::vector<Type>, std::vector<TemplateArgument>>> ast_lowerer::lambda_signature(
    const LambdaClosure& closure, std::span<const Type> actual, std::span<const Type> explicit_types, SourceSpan span) {
    using namespace frontend::ast;
    const auto& lambda = context.expressions.get<expr::Lambda>(closure.expression);
    auto error = [](SourceSpan span, std::string message) {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    std::vector<TemplateParameterList::Parameter> parameters = closure.enclosing_parameters;
    const usize enclosing = parameters.size();
    if (lambda.template_parameters) {
        const auto& generic = context.template_parameter_lists.at(lambda.template_parameters.index()).parameters;
        parameters.insert(parameters.end(), generic.begin(), generic.end());
    }
    const usize count = parameters.size() - enclosing;
    if (explicit_types.size() > count) return error(span, "too many lambda template arguments");
    auto arguments = closure.enclosing_arguments;
    arguments.resize(parameters.size());
    for (usize i = 0; i < explicit_types.size(); ++i)
        arguments[enclosing + i].type = canonical_type(explicit_types[i]);
    if (!actual.empty() && actual.size() != lambda.parameters.size()) return error(span, "incorrect lambda argument count");
    for (usize i = 0; i < actual.size(); ++i) {
        const auto* syntax = type_syntax(lambda.parameters[i].type);
        if (!syntax || syntax->kind != TypeSyntax::Kind::TemplateParameter || actual[i] == Type {}) continue;
        usize p = enclosing;
        while (p < parameters.size() && parameters[p].name != syntax->name) ++p;
        if (p == parameters.size() || p < enclosing + explicit_types.size()) continue;
        Type type = actual[i];
        const bool reference = syntax->reference_kind != frontend::Token::Kind::none;
        if (reference && type.reference_access) { type.remove_pointers(); type.reference_access = 0; }
        const u32 pointers = syntax->pointer_depth - (reference && syntax->pointer_depth ? 1 : 0);
        if (type.pointer_depth < pointers) return error(span, "lambda template argument does not match pointer pattern");
        type.remove_pointers(pointers);
        const auto deduced = canonical_type(type);
        if (arguments[p].type.class_type && arguments[p].type != deduced)
            return error(span, "conflicting lambda template argument deduction");
        arguments[p].type = deduced;
    }
    for (usize p = enclosing; p < parameters.size(); ++p) {
        if (arguments[p].type.class_type) continue;
        if (!parameters[p].default_type) return error(span, "cannot deduce lambda template parameter");
        auto type = resolve_type(parameters[p].default_type, {arguments, parameters, closure.owner, closure.mutabilities}, span);
        if (!type) return std::unexpected(type.error());
        arguments[p].type = canonical_type(*type);
    }
    std::vector<Type> types;
    for (const auto& param : lambda.parameters) {
        auto type = resolve_type(param.type, {arguments, parameters, closure.owner, closure.mutabilities}, param.span);
        if (!type) return std::unexpected(type.error());
        if (is_void_type(*type)) return error(param.span, "lambda parameter cannot be void");
        types.push_back(*type);
    }
    arguments.erase(arguments.begin(), arguments.begin() + enclosing);
    return std::pair {std::move(types), std::move(arguments)};
}

core::Result<Function::ID> ast_lowerer::compile_lambda(LambdaClosure& closure, std::vector<Type> parameter_types,
    std::vector<TemplateArgument> arguments, bool mutable_receiver, std::string native_abi) {
    using namespace frontend::ast;
    using I = Function::Instruction;
    using CK = expr::Lambda::CaptureKind;
    const auto& lambda = context.expressions.get<expr::Lambda>(closure.expression);
    const auto span = closure.expression.span;
    // A closure without state needs no hidden receiver and has exactly the
    // same physical calling convention as its native function pointer.
    if (closure.captures.empty()) mutable_receiver = false;
    for (const auto& instance : closure.instances) {
        if (instance.parameters == parameter_types && instance.arguments == arguments &&
            instance.mutable_receiver == mutable_receiver &&
            program.find(instance.function)->function_abi == native_abi) return instance.function;
    }
    FunctionBuild build {};
    build.function.id = Function::ID {static_cast<u32>(program.functions.size() + 1)};
    const auto id = build.function.id;
    program.functions.emplace_back();
    // Each native ABI variant is a separate internal function, not a cast
    // of an ordinary closure's code address. Ordinary calls and conversions
    // therefore keep their own independently lowered entry point.
    build.function.name = sources.identifier_table().intern(native_abi.empty()
        ? "$lambda.call." + std::to_string(closure.type.index())
        : "$lambda.system." + std::to_string(id.index()));
    build.function.function_abi = std::move(native_abi);
    build.function.span = span;
    build.function.anonymous_lambda = true;
    build.function.readonly_receiver = !mutable_receiver && !closure.captures.empty();
    build.function.template_arguments = arguments;
    build.function.blocks.push_back(Function::BasicBlock {.id = Function::BasicBlock::ID {1}});
    build.current_block = Function::BasicBlock::ID {1};
    build.scopes.emplace_back();
    build.template_parameters = closure.enclosing_parameters;
    build.template_arguments = closure.enclosing_arguments;
    build.meta_expansion_path = closure.meta_expansion_path;
    build.owner_class = closure.owner;
    build.mutabilities = closure.mutabilities;
    if (lambda.template_parameters) {
        const auto& generic = context.template_parameter_lists.at(lambda.template_parameters.index()).parameters;
        build.template_parameters.insert(build.template_parameters.end(), generic.begin(), generic.end());
        build.template_arguments.insert(build.template_arguments.end(), arguments.begin(), arguments.end());
    }
    DependentArgumentsGuard guard(active_dependent_arguments, build.template_arguments);
    auto result = resolve_body_type(build, lambda.result, span);
    if (!result) return std::unexpected(result.error());
    build.ordinary_return_type = *result;
    build.function.return_type = *result;
    build.deduce_lambda_result = lambda.deduce_result;
    auto parameter = [&](Type type, IdentifierTable::Symbol name, SourceSpan where) {
        const auto index = build.function.parameters.size();
        build.function.parameters.push_back({type, name, where});
        const auto value = make_value(build, type, where);
        I instruction {};
        instruction.kind = I::Kind::Parameter; instruction.type = type; instruction.result = value;
        instruction.parameter_index = index; instruction.span = where;
        append_instruction(build, std::move(instruction));
        return value;
    };
    if (!closure.captures.empty()) {
        const Type self {closure.type, 0};
        const Type pointer {closure.type, 1};
        const auto receiver = parameter(pointer, {}, span);
        for (usize i = 0; i < closure.captures.size(); ++i) {
            const auto& capture = closure.captures[i];
            auto slot_type = capture.storage_type;
            ++slot_type.pointer_depth;
            auto address = make_value(build, slot_type, capture.syntax.span);
            I field {};
            field.kind = I::Kind::FieldAddress; field.type = slot_type; field.result = address;
            field.operand_type = self; field.arguments = {receiver}; field.field_index = i; field.span = capture.syntax.span;
            append_instruction(build, std::move(field));
            auto type = capture.storage_type;
            const bool reference = capture.syntax.kind == CK::Reference;
            if (reference) {
                const auto value = make_value(build, type, capture.syntax.span);
                I load {};
                load.kind = I::Kind::Load; load.type = type; load.result = value;
                load.arguments = {address}; load.span = capture.syntax.span;
                append_instruction(build, std::move(load));
                address = value;
                type.remove_pointers();
            }
            build.scopes.back().push_back(LocalBinding {capture.syntax.name, {}, address, type,
                false, true, capture.readonly || (!reference && !mutable_receiver)});
            if (sources.identifier_table().find(capture.syntax.name) == "this")
                build.readonly_receiver = capture.readonly;
        }
    }
    for (usize i = 0; i < parameter_types.size(); ++i) {
        const auto& syntax = lambda.parameters[i];
        const auto type = parameter_types[i];
        const auto value = parameter(type, syntax.name, syntax.span);
        if (type.reference_access) {
            auto designated = type;
            designated.remove_pointers(); designated.reference_access = 0;
            build.scopes.back().push_back(LocalBinding {syntax.name, {}, value, designated,
                false, type.reference_access != 3, type.reference_access == 1});
            initialize_destruction_flag(build, build.scopes.back().back(), syntax.span);
        } else {
            auto binding = allocate_local(build, syntax.name, type, value, syntax.span);
            if (!binding) return std::unexpected(binding.error());
        }
        build.scopes.back().back().parameter = true;
    }
    auto lowered = lower_statement(build, lambda.body);
    if (!lowered) return std::unexpected(lowered.error());
    if (build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
        build.scopes.clear();
        auto returned = lower_return(build, {}, span);
        if (!returned) return std::unexpected(returned.error());
    }
    if (lambda.deduce_result) {
        using Term = Function::BasicBlock::Terminator;
        std::vector<Type> alternatives;
        auto returned_type = [&](const Term& term) {
            return term.value ? build.value_types.at(term.value) : builtin_type(frontend::Token::Kind::kw_void);
        };
        for (const auto& block : build.function.blocks) {
            if (block.terminator.kind != Term::Kind::Return) continue;
            const auto type = returned_type(block.terminator);
            if (std::find(alternatives.begin(), alternatives.end(), type) == alternatives.end())
                alternatives.push_back(type);
        }
        if (alternatives.size() > 1) {
            const auto name = sources.identifier_table().intern("$result." + std::to_string(program.classes.size()));
            const Type result {program.register_result_type(alternatives, name), 0};
            for (auto& block : build.function.blocks) {
                auto& term = block.terminator;
                if (term.kind != Term::Kind::Return) continue;
                const auto type = returned_type(term);
                const auto value = make_value(build, result, term.span);
                I construct {};
                construct.kind = I::Kind::MakeResult;
                construct.result = value;
                construct.type = result;
                construct.span = term.span;
                construct.result_alternative_index = std::find(alternatives.begin(), alternatives.end(), type) - alternatives.begin();
                if (term.value) construct.arguments.push_back(term.value);
                block.instructions.push_back(std::move(construct));
                term.value = value;
            }
            build.function.return_type = result;
        } else if (!alternatives.empty()) build.function.return_type = alternatives.front();
        else build.function.return_type = builtin_type(frontend::Token::Kind::kw_void);
    }
    program.functions.at(id.index()) = std::move(build.function);
    closure.instances.push_back({std::move(parameter_types), std::move(arguments), mutable_receiver, id});
    return id;
}

bool ast_lowerer::supported_lambda_pointer(Type target) const {
    const auto* definition = program.find(target.class_type);
    if (!definition || !definition->function_signature || target.pointer_depth != 1 ||
        definition->signature_types.empty()) return false;
    if (definition->function_abi.empty()) return true;
    // In addition to ordinary Cinnabar pointers, support the precise native
    // system callback shape used by CreateThread. Do not generalize to
    // aggregate ABI transport, C variadics, references or other signatures.
    using K = frontend::Token::Kind;
    const auto& signature = definition->signature_types;
    if (target.reference_access || definition->function_abi != "\"system\"" || signature.size() != 2)
        return false;
    const auto result = signature.front();
    auto context = signature.back();
    if (result.pointer_depth || result.reference_access || builtin_kind(result) != K::kw_u32 ||
        context.pointer_depth != 1 || context.reference_access || !context.mutable_pointee())
        return false;
    context.remove_pointers();
    return is_void_type(context);
}

core::Result<Value::ID> ast_lowerer::lambda_address(FunctionBuild& build, Type closure_type, Type target, SourceSpan span) {
    auto* closure = find_lambda(closure_type);
    if (!closure || !closure->captures.empty() || !supported_lambda_pointer(target))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "only a captureless lambda converts to a compatible native function pointer"});
    const auto* definition = program.find(target.class_type);
    const auto signature = definition->signature_types;
    const auto native_abi = definition->function_abi;
    const auto params = std::span<const Type>(signature).subspan(1);
    auto resolved = lambda_signature(*closure, params, {}, span);
    if (!resolved) return std::unexpected(resolved.error());
    if (!std::equal(params.begin(), params.end(), resolved->first.begin(), resolved->first.end()))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "lambda parameter types do not match function pointer"});
    auto fn = compile_lambda(*closure, std::move(resolved->first), std::move(resolved->second), false, native_abi);
    if (!fn) return std::unexpected(fn.error());
    if (program.find(*fn)->return_type != signature.front())
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "lambda return type does not match function pointer"});
    Function::Instruction address {};
    address.kind = Function::Instruction::Kind::FunctionAddress;
    address.type = target; address.result = make_value(build, target, span);
    address.callee = *fn; address.span = span;
    const auto result = address.result;
    append_instruction(build, std::move(address));
    return result;
}

Value::ID ast_lowerer::register_expression_temporary(FunctionBuild& build, Type type, Value::ID address, SourceSpan span) {
    using I = Function::Instruction;
    const auto boolean = builtin_type(frontend::Token::Kind::kw_bool);
    auto pointer = type;
    ++pointer.pointer_depth;
    auto slot_type = pointer;
    ++slot_type.pointer_depth;
    auto flag_type = boolean;
    ++flag_type.pointer_depth;
    const auto slot = make_value(build, slot_type, span);
    const auto flag = make_value(build, flag_type, span);
    const auto inactive = make_value(build, boolean, span);
    // The pointer and activity flag dominate all branches. Actual construction
    // remains at the lambda expression, including in short-circuit operands.
    auto& entry = build.function.blocks.front().instructions;
    std::vector<I> setup;
    I allocation {};
    allocation.kind = I::Kind::Allocate; allocation.type = slot_type; allocation.operand_type = pointer;
    allocation.result = slot; allocation.span = span;
    setup.push_back(allocation);
    allocation.type = flag_type; allocation.operand_type = boolean; allocation.result = flag;
    setup.push_back(allocation);
    I constant {};
    constant.kind = I::Kind::Boolean; constant.type = boolean; constant.result = inactive; constant.span = span;
    setup.push_back(constant);
    I store {};
    store.kind = I::Kind::Store; store.type = boolean; store.arguments = {flag, inactive}; store.span = span;
    setup.push_back(store);
    // Hoisting these hidden slots must not move existing proof lifetime
    // endpoints to an earlier instruction. They remain attached to their
    // original operations, including scalar temporaries cleaned up above.
    const auto entry_id=build.function.blocks.front().id;
    for (auto& event:build.function.lifetime_ends) if (event.block==entry_id) event.before_instruction+=setup.size();
    for (auto& event:build.function.lifetime_transitions) if (event.block==entry_id) event.before_instruction+=setup.size();
    entry.insert(entry.begin(), setup.begin(), setup.end());
    build.entry_prefix_growth+=setup.size();
    I save {};
    save.kind = I::Kind::Store; save.type = pointer; save.arguments = {slot, address}; save.span = span;
    append_instruction(build, std::move(save));
    set_destruction_flag(build, flag, true, span);
    build.expression_temporaries.push_back({type, slot, flag, build.scopes.size(),
        build.scopes.empty() ? usize{0} : build.scopes.back().size()});
    return flag;
}

core::Result<void> ast_lowerer::cleanup_expression_temporary(FunctionBuild& build,
    const FunctionBuild::ExpressionTemporary& temporary, SourceSpan span) {
    if (!temporary.active_flag) {
        // Trivial materializations and backing storage with separately
        // registered element destruction require only a proof endpoint.
        // Short-circuiting or a failed construction may skip the allocation.
        if (program.state_proofs) build.function.lifetime_ends.push_back({build.current_block,
            build.function.blocks.at(build.current_block.index()).instructions.size(),temporary.pointer_slot,span,
            Function::LifetimeEnd::Kind::ConditionalScope});
        return {};
    }
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    const auto boolean = builtin_type(frontend::Token::Kind::kw_bool);
    const auto origin = build.current_block;
    const auto destroy = add_block(build);
    const auto done = add_block(build);
    build.current_block = origin;
    const auto active = make_value(build, boolean, span);
    I load {};
    load.kind = I::Kind::Load; load.type = boolean; load.result = active;
    load.arguments = {temporary.active_flag}; load.span = span;
    append_instruction(build, std::move(load));
    build.function.blocks.at(origin.index()).terminator = Term {
        .kind = Term::Kind::ConditionalBranch, .condition = active, .target = destroy, .alternate_target = done, .span = span};
    build.current_block = destroy;
    auto pointer = temporary.type;
    ++pointer.pointer_depth;
    const auto address = make_value(build, pointer, span);
    I stored {};
    stored.kind = I::Kind::Load; stored.type = pointer; stored.result = address;
    stored.arguments = {temporary.pointer_slot}; stored.span = span;
    append_instruction(build, std::move(stored));
    auto destroyed = destroy_object(build, temporary.type, address, span);
    if (!destroyed) return destroyed;
    set_destruction_flag(build, temporary.active_flag, false, span);
    build.function.blocks.at(build.current_block.index()).terminator = Term {
        .kind = Term::Kind::Branch, .target = done, .span = span};
    build.current_block = done;
    return {};
}

core::Result<void> ast_lowerer::cleanup_expression_temporaries(FunctionBuild& build, SourceSpan span, bool clear) {
    const auto floor = build.expression_temporary_floor;
    for (usize index = build.expression_temporaries.size(); index > floor; --index) {
        auto destroyed = cleanup_expression_temporary(build, build.expression_temporaries[index - 1], span);
        if (!destroyed) return destroyed;
    }
    if (clear && build.expression_temporaries.size() > floor)
        build.expression_temporaries.resize(floor);
    return {};
}

core::Result<Value::ID> ast_lowerer::lower_lambda_call(FunctionBuild& build, Value::ID callee,
    std::span<const frontend::ast::Expression::ID> arguments, SourceSpan span, bool mutable_receiver,
    std::span<const frontend::ast::Type::ID> explicit_arguments) {
    using namespace frontend::ast;
    using I = Function::Instruction;
    auto* closure = find_lambda(build.value_types.at(callee));
    const auto& lambda = context.expressions.get<expr::Lambda>(closure->expression);
    auto error = [](SourceSpan where, std::string message) {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, where, std::move(message)});
    };
    if (arguments.size() != lambda.parameters.size()) return error(span, "incorrect lambda argument count");
    std::vector<Type> actual(arguments.size());
    std::vector<Type> explicit_types;
    for (auto argument : explicit_arguments) {
        auto type = resolve_body_type(build, argument, span);
        if (!type) return std::unexpected(type.error());
        explicit_types.push_back(*type);
    }
    // Probe only the types needed for deduction. Never emit real argument
    // evaluation in the deduction pass: their side effects and relocations
    // must occur once, left to right, after the signature is known.
    if (lambda.template_parameters) {
        const auto generic = context.template_parameter_lists.at(lambda.template_parameters.index()).parameters;
        for (usize i = 0; i < arguments.size(); ++i) {
            const auto* syntax = type_syntax(lambda.parameters[i].type);
            if (!syntax || syntax->kind != TypeSyntax::Kind::TemplateParameter) continue;
            const auto p = std::find_if(generic.begin(), generic.end(), [&](const auto& parameter) { return parameter.name == syntax->name; });
            if (p == generic.end() || static_cast<usize>(p - generic.begin()) < explicit_types.size()) continue;
            // Meta numeric operands and nullptr require an independently
            // determined concrete type, just as in ordinary generic calls.
            // A meta comparison already has Boolean type and can bind T.
            if (is_meta_numeric(context, arguments[i])) {
                try {
                    const auto meta = evaluate_meta_numeric(context, sources.identifier_table(), arguments[i]);
                    if (meta.boolean) actual[i] = builtin_type(frontend::Token::Kind::kw_bool);
                } catch (const std::exception& e) { return error(arguments[i].span, e.what()); }
                continue;
            }
            if (arguments[i].kind == context.expressions.kind<expr::Nullptr>() ||
                arguments[i].kind == context.expressions.kind<expr::InitializerList>()) continue;
            FunctionBuild probe = build;
            auto info = inspect_argument(probe, arguments[i]);
            if (!info) return std::unexpected(info.error());
            if (info->location.type != Type {}) actual[i] = info->location.type;
            else if (syntax->reference_kind != frontend::Token::Kind::none) {
                auto location = lower_lvalue(probe, info->expression);
                if (!location) return std::unexpected(location.error());
                actual[i] = location->type;
            } else {
                auto value = lower_expression(probe, arguments[i]);
                if (!value) return value;
                if (!*value) return error(arguments[i].span, "lambda argument requires a value");
                actual[i] = probe.value_types.at(*value);
            }
        }

    }
    auto signature = lambda_signature(*closure, actual, explicit_types, span);
    if (!signature) return std::unexpected(signature.error());
    const auto parameters = signature->first;
    const auto designated = build.designated_values.find(callee);
    Value::ID receiver {};
    bool temporary = false;
    if (!closure->captures.empty()) {
        if (designated != build.designated_values.end()) receiver = designated->second;
        if (receiver && mutable_receiver) {
            for (const auto& scope : build.scopes)
                for (const auto& binding : scope)
                    if (binding.address == receiver && binding.readonly)
                        return error(span, "mutable lambda call requires a mutable receiver");
        }
        if (!receiver) {
            if (designated != build.designated_values.end())
                return error(span, "borrowed closure has no addressable receiver");
            const auto type = build.value_types.at(callee);
            if (auto storage = build.construction_storage.find(callee); storage != build.construction_storage.end()) {
                receiver = storage->second;
                build.construction_storage.erase(storage);
            } else {
                auto pointer = type;
                ++pointer.pointer_depth;
                receiver = make_value(build, pointer, span);
                I allocation {};
                allocation.kind = I::Kind::Allocate; allocation.type = pointer; allocation.operand_type = type;
                allocation.result = receiver; allocation.span = span;
                append_instruction(build, std::move(allocation));
                I store {};
                store.kind = I::Kind::Store; store.type = type; store.arguments = {receiver, callee}; store.span = span;
                append_instruction(build, std::move(store));
            }
            register_expression_temporary(build, type, receiver, span);
            temporary = true;
        }
    }
    auto function = compile_lambda(*closure, parameters, std::move(signature->second), mutable_receiver);
    if (!function) return std::unexpected(function.error());
    I call {};
    call.kind = I::Kind::Call; call.type = program.find(*function)->return_type;
    call.callee = *function; call.span = span;
    if (temporary && call.type.reference_access)
        return error(span, "reference results from temporary closure receivers are not yet lowered");
    if (receiver) call.arguments.push_back(receiver);
    for (usize i = 0; i < arguments.size(); ++i) {
        const auto target = parameters[i];
        auto inspected = inspect_argument(build, arguments[i]);
        if (!inspected) return std::unexpected(inspected.error());
        const auto& info = *inspected;
        Value::ID value {};
        if (target.reference_access) {
            if ((target.reference_access == 2) != info.marked || (target.reference_access == 3) != info.consuming)
                return error(arguments[i].span, "lambda reference argument has the wrong access marker");
            auto location = target.reference_access == 3 ? relocate_location(build, info.expression, false, true) :
                info.marked ? core::Result<LValue>{info.location} : lower_lvalue(build, info.expression);
            if (!location) return std::unexpected(location.error());
            Type wanted = target; wanted.remove_pointers(); wanted.reference_access = 0;
            if (location->type != wanted || (target.reference_access == 2 && location->readonly))
                return error(arguments[i].span, "lambda reference argument has the wrong type or mutability");
            auto qualified = qualify_reference(build, location->address, target, arguments[i].span);
            if (!qualified) return qualified;
            value = *qualified;
        } else {
            if (info.marked) return error(arguments[i].span, "unexpected mutable argument marker");
            auto lowered = lower_expression(build, arguments[i], target);
            if (!lowered) return lowered;
            if (!*lowered || build.value_types.at(*lowered) != target)
                return error(arguments[i].span, "lambda argument has the wrong type");
            auto copied = copy_for_value(build, *lowered, arguments[i].span);
            if (!copied) return copied;
            value = *copied;
        }
        call.arguments.push_back(value);
    }
    if (!is_void_type(call.type)) call.result = make_value(build, call.type, span);
    const auto result = call.result;
    append_instruction(build, std::move(call));
    return result;
}

} // namespace intermediate
