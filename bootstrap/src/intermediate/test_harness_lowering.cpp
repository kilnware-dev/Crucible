#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/decl/class.hpp"

namespace intermediate {

core::Result<ast_lowerer::TestHarnessLifecycle> ast_lowerer::lower_native_test_harness(
    Class::ID harness, Class::ID parent, SourceSpan span) {
    using Decl = frontend::ast::decl::Function;
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    using K = frontend::Token::Kind;
    const auto fail = [&](std::string message) -> core::Result<TestHarnessLifecycle> {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    const Type object{harness};
    const Type receiver{harness, 1};
    const Type readonly_parent{parent, 1, 1};
    const Type mutable_parent{parent, 1, 2};
    Type parent_reference{};
    const auto ordinary = builtin_type(K::kw_void);
    const auto integer = builtin_type(K::kw_i32);
    if (auto completed = complete_class(object, span); !completed) return std::unexpected(completed.error());
    const auto owner = *program.find(harness);
    const auto& cls = context.declarations.pool<frontend::ast::decl::Class>().at(owner.declaration.index.index());
    const auto& params = context.template_parameter_lists.at(cls.template_parameters.index()).parameters;
    const TypeSubstitution substitution{owner.template_arguments, params, cls.id};
    frontend::ast::decl::Function::ID constructor{}, destructor{};
    for (const auto id : owner.methods) {
        const auto& method = function(id);
        if (method.deleted || method.private_member || !method.body.kind ||
            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
        const auto& parameters = context.parameter_lists.at(method.parameters.index());
        if (method.kind == Decl::Kind::Destructor) {
            if (destructor) return fail("test harness destructor is ambiguous");
            destructor = id;
        }
        if (method.kind != Decl::Kind::Constructor || parameters.types.size() != (parent ? 1u : 0u)) continue;
        if (parent) {
            auto parameter = resolve_parameter_at(parameters, 0, substitution, method.span);
            if (!parameter) return std::unexpected(parameter.error());
            if (*parameter != readonly_parent && *parameter != mutable_parent) continue;
            parent_reference = *parameter;
        }
        if (constructor) return fail("test harness constructor is ambiguous");
        constructor = id;
    }
    if (!constructor) return fail(parent ? "nested test harness requires an explicit constructor accepting enclosing& or mut enclosing&" :
        "outer test harness requires an explicit zero-argument constructor");
    if (!destructor) return fail("test harness requires an explicit destructor");
    const auto& ctor = function(constructor);
    const auto transport = resolve_transport(ctor, ordinary, substitution, ctor.span);
    if (!transport) return std::unexpected(transport.error());
    InstanceKey key{};
    key.declaration = {context.declarations.kind<Decl>(), frontend::ast::Declaration::Index{static_cast<u32>(constructor.index() + 1)}};
    key.owner_arguments = owner.template_arguments;
    key.definition_lookup = {ctor.span.file, ctor.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    static_cast<void>(inserted);
    const auto callee = ensure_function_slot(request);
    const auto reserve = [&](FunctionBuild& b, std::string kind, Type result) {
        b.function.id = Function::ID{static_cast<u32>(program.functions.size() + 1)};
        program.functions.push_back(Function{.id = b.function.id});
        b.function.name = sources.identifier_table().intern("$crucible.harness." + kind + "." + std::to_string(b.function.id.index()));
        b.function.return_type = b.ordinary_return_type = result;
        b.function.has_return = true;
        add_block(b);
    };
    const auto parameter = [&](FunctionBuild& b, Type type) {
        const auto index = b.function.parameters.size();
        b.function.parameters.push_back({.type = type});
        const auto value = make_value(b, type, span);
        append_instruction(b, I{.kind = I::Kind::Parameter, .result = value, .type = type, .span = span, .parameter_index = index});
        return value;
    };
    FunctionBuild initialize{};
    reserve(initialize, "initialize", integer);
    std::vector<Value::ID> args{parameter(initialize, receiver)};
    if (parent) args.push_back(parameter(initialize, parent_reference));
    const auto outcome = *transport == ordinary ? Value::ID{} : make_value(initialize, *transport, span);
    append_instruction(initialize, I{.kind = I::Kind::Call, .result = outcome, .type = *transport,
        .span = span, .callee = callee, .arguments = std::move(args)});
    const auto status = [&](usize code) {
        const auto value = make_value(initialize, integer, span);
        append_instruction(initialize, I{.kind = I::Kind::Integer, .result = value, .type = integer, .span = span,
            .integer = std::to_string(code)});
        initialize.function.blocks.at(initialize.current_block.index()).terminator = Term{.kind = Term::Kind::Return, .value = value, .span = span};
    };
    if (outcome) {
        const auto alternatives = program.find(transport->class_type)->result_alternatives;
        for (usize index = 1; index < alternatives.size(); ++index) {
            const auto prior = initialize.current_block;
            const auto failed = add_block(initialize), next = add_block(initialize);
            initialize.current_block = prior;
            const auto condition = make_value(initialize, builtin_type(K::kw_bool), span);
            append_instruction(initialize, I{.kind = I::Kind::ResultAlternativeCheck, .result = condition,
                .type = builtin_type(K::kw_bool), .span = span, .result_alternative_index = index,
                .arguments = {outcome}, .operand_type = *transport});
            initialize.function.blocks.at(prior.index()).terminator = Term{.kind = Term::Kind::ConditionalBranch,
                .condition = condition, .target = failed, .alternate_target = next, .span = span};
            initialize.current_block = failed;
            auto destroyed = destroy_result_alternative(initialize, outcome, *transport, index, alternatives[index], span);
            if (!destroyed) return std::unexpected(destroyed.error());
            status(index);
            initialize.current_block = next;
        }
    }
    status(0);
    const auto init_id = initialize.function.id;
    program.functions.at(init_id.index()) = std::move(initialize.function);
    FunctionBuild cleanup{};
    reserve(cleanup, "destroy", ordinary);
    const auto address = parameter(cleanup, receiver);
    auto destroyed = destroy_object(cleanup, object, address, span);
    if (!destroyed) return std::unexpected(destroyed.error());
    cleanup.function.blocks.at(cleanup.current_block.index()).terminator = Term{.kind = Term::Kind::Return, .span = span};
    const auto destroy_id = cleanup.function.id;
    program.functions.at(destroy_id.index()) = std::move(cleanup.function);
    return TestHarnessLifecycle{init_id, destroy_id};
}

} // namespace intermediate
