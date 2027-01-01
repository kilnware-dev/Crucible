#include "intermediate/lifetime_lowering.hpp"
#include "frontend/ast/decl/class.hpp"
#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/numeric_literal.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "intermediate/native_symbol.hpp"
#include <limits>

namespace intermediate {

void ast_lowerer::set_destruction_flag(FunctionBuild& build, Value::ID flag, bool live, SourceSpan span) {
    if (!flag) return;
    const auto type = builtin_type(frontend::Token::Kind::kw_bool);
    const auto value = make_value(build, type, span);
    Function::Instruction constant{};
    constant.kind = Function::Instruction::Kind::Boolean;
    constant.result = value;
    constant.type = type;
    constant.boolean = live;
    constant.span = span;
    append_instruction(build, std::move(constant));
    Function::Instruction store{};
    store.kind = Function::Instruction::Kind::Store;
    store.type = type;
    store.arguments = {flag, value};
    store.span = span;
    append_instruction(build, std::move(store));
}

void ast_lowerer::initialize_destruction_flag(FunctionBuild& build, LocalBinding& binding, SourceSpan span) {
    const auto* definition = program.find(binding.type.class_type);
    if (binding.borrowed || !binding.address || binding.type.pointer_depth || !definition ||
        definition->result_type || definition->builtin_type != frontend::Token::Kind::none) return;
    const auto type = builtin_type(frontend::Token::Kind::kw_bool);
    auto pointer = type;
    ++pointer.pointer_depth;
    binding.destruction_flag = make_value(build, pointer, span);
    Function::Instruction allocation{};
    allocation.kind = Function::Instruction::Kind::Allocate;
    allocation.result = binding.destruction_flag;
    allocation.type = pointer;
    allocation.operand_type = type;
    allocation.span = span;
    append_instruction(build, std::move(allocation));
    set_destruction_flag(build, binding.destruction_flag, true, span);
}

core::Result<Value::ID> ast_lowerer::lower_explicit_destruction(FunctionBuild& build,
    const frontend::ast::expr::Call& call, SourceSpan span) {
    if (!build.associated_scopes.empty())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "explicit destruction in an associated block is not supported"});
    auto location = call.indirect_receiver ? lower_arrow_receiver(build, call.receiver, span) : lower_lvalue(build, call.receiver);
    if (!location) return std::unexpected(location.error());
    auto type = location->type;
    auto address = location->address;
    if (type.pointer_depth == 1) {
        const auto pointer = make_value(build, type, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.result = pointer;
        load.type = type;
        load.arguments = {address};
        load.span = span;
        append_instruction(build, std::move(load));
        address = pointer;
        type.remove_pointers();
    }
    const auto* definition = program.find(type.class_type);
    bool dependent_match = false;
    const auto spelling = sources.identifier_table().find(call.source_name).substr(1);
    for (usize index = 0; index < build.template_parameters.size() && index < build.template_arguments.size(); ++index) {
        const auto& argument = build.template_arguments[index];
        if (sources.identifier_table().find(build.template_parameters[index].name) == spelling &&
            argument.kind == instantiation::TemplateArgument::Kind::Type &&
            argument.type.class_type == type.class_type && argument.type.pointer_depth == type.pointer_depth &&
            !argument.type.reference_access) dependent_match = true;
    }
    if (!definition || (!dependent_match && (type.pointer_depth || definition->array_element.class_type || definition->result_type ||
        definition->builtin_type != frontend::Token::Kind::none))) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "destructor requires a class object"});
    }
    auto name = sources.identifier_table().find(definition->name);
    const auto separator = name.rfind("::");
    if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
    if (!dependent_match && spelling != name) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "destructor name does not match object type"});
    }
    // An explicit destructor on a complete responsibility-bearing local
    // is the same proof transition as explicit discard: verify the source,
    // run the actual destructor body, then invalidate the object identity.
    bool direct=false;
    if (call.receiver.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
        for (auto scope=build.scopes.rbegin(); scope!=build.scopes.rend(); ++scope)
            for (const auto& binding:*scope)
                if (binding.address==address && !binding.borrowed && !binding.temporary_union_owner)
                    direct=true;
    }
    const auto mark=[&](Function::LifetimeEnd::Kind kind) {
        if (program.state_proofs) build.function.lifetime_ends.push_back({build.current_block,
            build.function.blocks.at(build.current_block.index()).instructions.size(),address,span,kind});
    };
    mark(direct?Function::LifetimeEnd::Kind::DirectRelinquish:Function::LifetimeEnd::Kind::Unsupported);
    auto destroyed = destroy_object(build, type, address, span);
    if (!destroyed) return std::unexpected(destroyed.error());
    if (direct) mark(Function::LifetimeEnd::Kind::Discard);
    if (call.receiver.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
        for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend(); ++scope) {
            for (auto& binding : *scope) {
                if (binding.address == address) {
                    set_destruction_flag(build, binding.destruction_flag, false, span);
                    if (!binding.borrowed) binding.relocated = true;
                    return Value::ID{};
                }
            }
        }
    }
    return Value::ID{};
}

core::Result<LValue> ast_lowerer::relocate_location(FunctionBuild& build, frontend::ast::Expression::ID operand, bool explicit_lifetime_end, bool consuming_call) {
    if (program.state_proofs && !explicit_lifetime_end && !consuming_call)
        build.function.lifetime_ends.push_back({build.current_block,
            build.function.blocks.at(build.current_block.index()).instructions.size(), {}, operand.span,
            Function::LifetimeEnd::Kind::Unsupported});
    if (!build.associated_scopes.empty()) {
        auto root = operand;
        while (root.kind == context.expressions.kind<frontend::ast::expr::MemberAccess>())
            root = context.expressions.get<frontend::ast::expr::MemberAccess>(root).object;
        bool borrowed_root = false;
        if (root.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
            auto info = inspect_argument(build, root);
            if (!info) return std::unexpected(info.error());
            const auto name = context.expressions.get<frontend::ast::expr::Reference>(root).name;
            for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend(); ++scope) {
                auto binding = std::find_if(scope->rbegin(), scope->rend(), [&](const LocalBinding& b) { return b.name == name; });
                if (binding != scope->rend()) { borrowed_root = binding->borrowed; break; }
            }
        }
        if (borrowed_root || root.kind != context.expressions.kind<frontend::ast::expr::Reference>())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, operand.span,
                "cannot relocate the associated receiver or its subobjects"});
    }
    auto location = lower_lvalue(build, operand);
    if (!location) return std::unexpected(location.error());
    if (location->readonly && (operand.kind == context.expressions.kind<frontend::ast::expr::MemberAccess>() ||
        operand.kind == context.expressions.kind<frontend::ast::expr::Subscript>()))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, operand.span, "cannot relocate an immutable subobject"});
    exclude_debug_binding(build, location->address);
    if (program.state_proofs && consuming_call) {
        using End=Function::LifetimeEnd::Kind;
        auto event=operand.kind==context.expressions.kind<frontend::ast::expr::MemberAccess>()?End::MemberRelinquish:End::Unsupported;
        if (operand.kind==context.expressions.kind<frontend::ast::expr::Subscript>() ||
            (operand.kind==context.expressions.kind<frontend::ast::expr::Unary>() &&
             context.expressions.get<frontend::ast::expr::Unary>(operand).operation==frontend::Token::Kind::punc_star))
            event=End::IndirectRelinquish;
        if (operand.kind==context.expressions.kind<frontend::ast::expr::Reference>()) {
            const auto name=context.expressions.get<frontend::ast::expr::Reference>(operand).name;
            if (const auto* local=lookup_local(build.scopes,build.lookup_scope_floor,name,LocalLookupMode::addressable)) {
                if (!local->temporary_union_owner)
                    event=local->borrowed?End::IndirectRelinquish:End::DirectRelinquish;
                // A dispatch binding can designate its branch's anonymous
                // owner. Relocating it transfers that real responsibility,
                // unlike an arbitrary borrowed reference.
                if (local->temporary_union_owner) for (auto scope=build.scopes.rbegin();scope!=build.scopes.rend();++scope)
                    for (const auto& owner:*scope) {
                        if (owner.address!=local->temporary_union_owner || owner.borrowed || owner.relocated) continue;
                        if (owner.address==location->address && owner.type==location->type) {
                            event=End::DirectRelinquish;
                            continue;
                        }
                        const auto* sum=program.find(owner.type.class_type);
                        if (!sum || !sum->result_type || sum->failure_transport || owner.type.pointer_depth) continue;
                        const auto trivial=[&](Type type) {
                            const auto k=builtin_kind(type);
                            return !type.reference_access && (type.pointer_depth || (k!=frontend::Token::Kind::none && k!=frontend::Token::Kind::kw_void));
                        };
                        // Recursively generated moves of a bounded ordinary
                        // record tree have an actual field-wise transition.
                        // In particular an empty stateless member is a real
                        // nested object, not grounds to discard ownership of
                        // the enclosing sum. Arbitrary custom move bodies,
                        // arrays, unions and virtual subobjects remain out of
                        // this small generated-move proof slice.
                        usize nodes=0;
                        const auto generated=[&](auto&& self,Type type,usize depth)->core::Result<bool> {
                            if (++nodes>64 || depth>16 || type.reference_access) return false;
                            if (trivial(type)) return true;
                            // This is an optional proof classification, not a
                            // source-level request to make a hidden field type
                            // visible. The enclosing completed layout already
                            // validated its by-value fields. If the class does
                            // not have a known layout, leave the event unsupported.
                            const auto* cls=program.find(type.class_type);
                            if (!cls || !cls->layout_complete || cls->incomplete || cls->untagged_union || cls->result_type ||
                                cls->array_element.class_type || cls->function_signature || !cls->virtual_slots.empty() ||
                                cls->builtin_type!=frontend::Token::Kind::none) return false;
                            const auto fields=cls->fields; // move resolution can instantiate additional classes
                            auto selected=move_constructor(type,operand.span);
                            if (!selected) return false;
                            if (*selected && !function(*selected).defaulted) return false;
                            for (const auto& field:fields) {
                                auto supported=self(self,field.type,depth+1);
                                if (!supported) return std::unexpected(supported.error());
                                if (!*supported) return false;
                            }
                            return true;
                        };
                        auto supported=generated(generated,location->type,0);
                        if (!supported) return std::unexpected(supported.error());
                        if (*supported) event=End::SumPayloadRelinquish;
                    }
            }
        }
        build.function.lifetime_ends.push_back({build.current_block,
            build.function.blocks.at(build.current_block.index()).instructions.size(),location->address,operand.span,event});
    }
    if (operand.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
        auto name = context.expressions.get<frontend::ast::expr::Reference>(operand).name;
        for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend(); ++scope) {
            for (auto& binding : *scope) {
                if (binding.name != name) continue;
                if (binding.relocated)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, operand.span, "object already relocated"});
                if (binding.temporary_union_owner) {
                    const auto owner = binding.temporary_union_owner;
                    for (auto& owner_binding : *scope)
                        if (owner_binding.address == owner) {
                            owner_binding.relocated = true;
                            binding.relocated = true;
                            return location;
                        }
                }
                // An ordinary reference does not carry responsibility. Indirect relocation is
                // valid when the designated complete object has no existing bearer at runtime.
                if (binding.borrowed) return location;
                binding.relocated = true;
                return location;
            }
        }
    }
    return location;
}

void ast_lowerer::free_failure_storage(FunctionBuild& build, Value::ID address, SourceSpan span) {
    Function::Instruction release{};
    release.kind = Function::Instruction::Kind::FreePayload;
    release.arguments = {address};
    release.span = span;
    append_instruction(build, std::move(release));
}

core::Result<void> ast_lowerer::destroy_result_alternative(FunctionBuild& build, Value::ID result, Type type,
    usize index, Type alternative, SourceSpan span) {
    auto payload = lower_result_payload(build, result, type, index, span);
    if (!payload) return std::unexpected(payload.error());
    if (program.result_storage_type(type, index) != alternative) {
        auto destroyed = destroy_object(build, alternative, *payload, span);
        if (!destroyed) return destroyed;
        free_failure_storage(build, *payload, span);
    } else {
        auto destroyed = destroy_unused_value(build, *payload, span);
        if (!destroyed) return destroyed;
    }
    return {};
}

core::Result<ast_lowerer::TestOutcomeAdapter> ast_lowerer::lower_native_test_status(Function::ID test, SourceSpan span) {
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    using K = frontend::Token::Kind;
    const auto invalid = [&](std::string message) -> core::Result<TestOutcomeAdapter> {
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, std::move(message)});
    };
    const auto* function = program.find(test);
    if (!function || function->external || function->blocks.empty())
        return invalid("invalid native test outcome adapter target");
    const auto transport = function->return_type;
    const auto* definition = program.find(transport.class_type);
    const auto ordinary = builtin_type(K::kw_void);
    if (transport.pointer_depth || transport.reference_access || !definition ||
        !definition->result_type || definition->result_alternatives.size() < 2 ||
        definition->result_alternatives.front() != ordinary)
        return invalid("native test outcome adapter requires concrete returned or raised alternatives and ordinary void");
    const auto alternatives = definition->result_alternatives;
    const auto parameters = function->parameters;
    if (alternatives.size() > static_cast<usize>(std::numeric_limits<i32>::max()) ||
        program.functions.size() >= std::numeric_limits<u32>::max())
        return invalid("too many native test outcome alternatives or functions");

    // Reserve our slot before payload cleanup can request more functions.
    const Function::ID id {static_cast<u32>(program.functions.size() + 1)};
    program.functions.push_back(Function {.id = id});
    FunctionBuild build {};
    build.function.id = id;
    const auto symbol = "$crucible.test.outcome." + std::to_string(id.index() + 1);
    // A native symbol or foreign ABI would expose the adapter in a shared
    // library. Keep the synthetic name as an ordinary internal function.
    build.function.name = sources.identifier_table().intern(symbol);
    build.function.return_type = build.ordinary_return_type = builtin_type(K::kw_i32);
    build.function.has_return = true;
    add_block(build);
    std::vector<Value::ID> arguments;
    build.function.parameters = parameters;
    for (usize index = 0; index < parameters.size(); ++index) {
        const auto value = make_value(build, parameters[index].type, span);
        append_instruction(build, I {.kind = I::Kind::Parameter, .result = value,
            .type = parameters[index].type, .span = span, .parameter_index = index});
        arguments.push_back(value);
    }
    const auto result = make_value(build, transport, span);
    append_instruction(build, I {.kind = I::Kind::Call, .result = result, .type = transport, .span = span, .callee = test, .arguments = std::move(arguments)});
    const auto return_status = [&](usize index) {
        const auto status = make_value(build, build.ordinary_return_type, span);
        append_instruction(build, I {.kind = I::Kind::Integer, .result = status,
            .type = build.ordinary_return_type, .span = span, .integer = std::to_string(index)});
        build.function.blocks.at(build.current_block.index()).terminator =
            Term {.kind = Term::Kind::Return, .value = status, .span = span};
    };

    TestOutcomeAdapter adapter {.status_function = id};
    for (usize index = 1; index < alternatives.size(); ++index) {
        if (cancellation.stop_requested())
            return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span, "compilation cancelled"});
        // The ordinary diagnostic spelling omits non-type and pack values.
        // Use the canonical semantic identity so distinct failures stay distinct.
        adapter.raised_types.push_back(NativeMangler(program, sources.identifier_table()).type(alternatives[index]));
        const auto origin = build.current_block;
        const auto matched = add_block(build);
        const auto following = add_block(build);
        build.current_block = origin;
        const auto condition = make_value(build, builtin_type(K::kw_bool), span);
        I check {};
        check.kind = I::Kind::ResultAlternativeCheck;
        check.result = condition;
        check.type = builtin_type(K::kw_bool);
        check.operand_type = transport;
        check.result_alternative_index = index;
        check.arguments = {result};
        check.span = span;
        append_instruction(build, std::move(check));
        build.function.blocks.at(origin.index()).terminator = Term {
            .kind = Term::Kind::ConditionalBranch, .condition = condition,
            .target = matched, .alternate_target = following, .span = span};
        build.current_block = matched;
        auto destroyed = destroy_result_alternative(build, result, transport, index, alternatives[index], span);
        if (!destroyed) return std::unexpected(destroyed.error());
        return_status(index);
        build.current_block = following;
    }
    // Slot zero carries ordinary void and owns no payload.
    return_status(0);
    program.functions.at(id.index()) = std::move(build.function);
    return adapter;
}

core::Result<void> ast_lowerer::destroy_unused_value(FunctionBuild& build, Value::ID value, SourceSpan span) {
    // Ignoring a borrowed designation does not acquire its destruction
    // responsibility, even if expression lowering has read its object value.
    if (!value || build.designated_values.contains(value)) return {};
    consume_associated_value(build, value, span);
    Type type = build.value_types.at(value);
    const auto* definition = program.find(type.class_type);
    if (!definition || type.pointer_depth || definition->builtin_type != frontend::Token::Kind::none) return {};
    if (definition->result_type) {
        const auto alternatives = definition->result_alternatives;
        const auto origin = build.current_block;
        const auto continuation = add_block(build);
        build.current_block = origin;
        for (usize index = 0; index < alternatives.size(); ++index) {
            const auto test = build.current_block;
            const auto matched = add_block(build);
            const auto next = index + 1 == alternatives.size() ? continuation : add_block(build);
            // add_block changes the insertion point; define the tag test in its own block.
            build.current_block = test;
            const auto condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
            Function::Instruction check{};
            check.kind = Function::Instruction::Kind::ResultAlternativeCheck;
            check.result = condition; check.type = builtin_type(frontend::Token::Kind::kw_bool);
            check.operand_type = type; check.result_alternative_index = index;
            check.span = span; check.arguments = {value};
            append_instruction(build, std::move(check));
            build.function.blocks.at(test.index()).terminator = Function::BasicBlock::Terminator{
                .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = condition,
                .target = matched, .alternate_target = next, .span = span};
            build.current_block = matched;
            auto destroyed = destroy_result_alternative(build, value, type, index, alternatives[index], span);
            if (!destroyed) return destroyed;
            build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
                .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
            build.current_block = next;
        }
        build.current_block = continuation;
        return {};
    }
    if (auto found = build.construction_storage.find(value); found != build.construction_storage.end()) {
        auto address = found->second;
        build.construction_storage.erase(found);
        return destroy_object(build, type, address, span);
    }
    Type pointer = type;
    ++pointer.pointer_depth;
    auto address = make_value(build, pointer, span);
    Function::Instruction allocation{};
    allocation.kind = Function::Instruction::Kind::Allocate; allocation.result = address;
    allocation.type = pointer; allocation.operand_type = type; allocation.span = span;
    append_instruction(build, std::move(allocation));
    Function::Instruction store{};
    store.kind = Function::Instruction::Kind::Store; store.type = type; store.span = span;
    store.arguments = {address, value};
    append_instruction(build, std::move(store));
    return destroy_object(build, type, address, span);
}

core::Result<void> ast_lowerer::result_lifetime(FunctionBuild& build, Type type, Value::ID destination, Value::ID source,
    SourceSpan span, ResultLifetimeOperation operation) {
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    const auto* definition = program.find(type.class_type);
    if (!definition || !definition->result_type || definition->failure_transport)
        return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span, "invalid tagged-union lifetime operation"});
    const auto alternatives = definition->result_alternatives;
    auto field_address = [&](Value::ID object, Type field_type, usize index, bool construction = false) {
        ++field_type.pointer_depth;
        const auto address = make_value(build, field_type, span);
        I field {};
        field.kind = I::Kind::FieldAddress;
        field.result = address; field.type = field_type; field.operand_type = type;
        field.field_index = index; field.arguments = {object}; field.span = span;
        // Destination addresses participate in the actual field-wise copy
        // or move. The native GEP is unchanged; proof transfer distinguishes
        // fresh tag/payload construction from observing an initialized sum.
        field.boolean = construction;
        append_instruction(build, std::move(field));
        return address;
    };
    const auto tag_type = builtin_type(frontend::Token::Kind::kw_u32);
    const auto tag_address = field_address(source, tag_type, 0);
    const auto tag = make_value(build, tag_type, span);
    I load {};
    load.kind = I::Kind::Load; load.result = tag; load.type = tag_type;
    load.arguments = {tag_address}; load.span = span;
    append_instruction(build, std::move(load));
    if (operation != ResultLifetimeOperation::Destroy) {
        const auto address = field_address(destination, tag_type, 0, true);
        I store {};
        store.kind = I::Kind::Store; store.type = tag_type;
        store.arguments = {address, tag}; store.span = span;
        append_instruction(build, std::move(store));
    }
    const auto origin = build.current_block;
    const auto continuation = add_block(build);
    build.current_block = origin;
    for (usize index = 0; index < alternatives.size(); ++index) {
        const auto test = build.current_block;
        const auto matched = add_block(build);
        const auto next = index + 1 == alternatives.size() ? continuation : add_block(build);
        build.current_block = test;
        const auto literal = make_value(build, tag_type, span);
        I constant {};
        constant.kind = I::Kind::Integer; constant.result = literal; constant.type = tag_type;
        constant.integer = std::to_string(index); constant.span = span;
        append_instruction(build, std::move(constant));
        const auto boolean = builtin_type(frontend::Token::Kind::kw_bool);
        const auto condition = make_value(build, boolean, span);
        I compare {};
        compare.kind = I::Kind::Binary; compare.result = condition; compare.type = boolean;
        compare.operand_type = tag_type; compare.operation = frontend::Token::Kind::punc_equalequal;
        compare.arguments = {tag, literal}; compare.span = span;
        append_instruction(build, std::move(compare));
        build.function.blocks.at(test.index()).terminator = Term {
            .kind = Term::Kind::ConditionalBranch, .condition = condition,
            .target = matched, .alternate_target = next, .span = span};
        build.current_block = matched;
        const auto payload = alternatives[index];
        if (!is_void_type(payload)) {
            const auto payload_source = field_address(source, payload, index + 1);
            if (operation == ResultLifetimeOperation::Destroy) {
                auto destroyed = destroy_object(build, payload, payload_source, span);
                if (!destroyed) return destroyed;
                // The active alternative is a subobject of the sum, not an
                // ordinary field of its opaque representation. End that
                // payload after its destructor and constituent cleanup.
                if (program.state_proofs) build.function.lifetime_ends.push_back({
                    build.current_block, build.function.blocks.at(build.current_block.index()).instructions.size(),
                    source, span, Function::LifetimeEnd::Kind::DestroyMember, index + 1});
            } else {
                const auto payload_destination = field_address(destination, payload, index + 1, true);
                if (operation == ResultLifetimeOperation::Move) {
                    auto moved = move_object(build, payload, payload_destination, payload_source, span);
                    if (!moved) return moved;
                } else {
                    auto copied = copy_object(build, payload, payload_destination, payload_source, span, false, true);
                    if (!copied) return std::unexpected(copied.error());
                }
            }
        }
        build.function.blocks.at(build.current_block.index()).terminator = Term {
            .kind = Term::Kind::Branch, .target = continuation, .span = span};
        build.current_block = next;
    }
    build.current_block = continuation;
    return {};
}

core::Result<void> ast_lowerer::destroy_object(FunctionBuild& build, Type type, Value::ID address, SourceSpan span) {
    const auto* definition = program.find(type.class_type);
    if (type.pointer_depth || !definition || definition->builtin_type != frontend::Token::Kind::none || definition->untagged_union) return {};
    const auto proof_check=[&](Function::LifetimeEnd::Kind kind,usize index=0) {
        if (program.state_proofs) build.function.lifetime_ends.push_back({build.current_block,
            build.function.blocks.at(build.current_block.index()).instructions.size(),address,span,kind,index});
    };
    proof_check(Function::LifetimeEnd::Kind::CheckDestroy);
    if (definition->result_type) {
        if (definition->failure_transport) return {};
        return result_lifetime(build, type, {}, address, span, ResultLifetimeOperation::Destroy);
    }
    if (definition->array_element.class_type) {
        const auto element = definition->array_element;
        const auto count = definition->array_count;
        auto pointer = element;
        ++pointer.pointer_depth;
        for (usize index = count; index > 0; --index) {
            const auto slot = make_value(build, pointer, span);
            Function::Instruction field{};
            field.kind = Function::Instruction::Kind::FieldAddress;
            field.result = slot;
            field.type = pointer;
            field.operand_type = type;
            field.field_index = index - 1;
            field.arguments = {address};
            field.span = span;
            append_instruction(build, std::move(field));
            auto destroyed = destroy_object(build, element, slot, span);
            if (!destroyed) return destroyed;
            proof_check(Function::LifetimeEnd::Kind::DestroyMember,index-1);
        }
        return {};
    }
    // A completed enclosing layout already validated its by-value fields in
    // their declaration and instantiation contexts. Lifetime operations do
    // not perform a new source-level lookup of those field types.
    auto completed = definition->layout_complete ? core::Result<void>{} : complete_class(type, span);
    if (!completed) return completed;
    auto slots = initialize_virtual_slots(build, type, address, span);
    if (!slots) return slots;
    definition = program.find(type.class_type);
    for (auto method_id : definition->methods) {
        const auto& method = function(method_id);
        if (method.kind != frontend::ast::decl::Function::Kind::Destructor) continue;
        InstanceKey key{};
        key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
            frontend::ast::Declaration::Index{static_cast<u32>(method_id.index() + 1)}};
        key.owner_arguments = definition->template_arguments;
        key.definition_lookup = {method.span.file, method.span.offset};
        const auto [request, inserted] = request_instance(std::move(key), span);
        Function::Instruction call{};
        call.kind = Function::Instruction::Kind::Call;
        call.type = builtin_type(frontend::Token::Kind::kw_void);
        call.span = span;
        call.callee = ensure_function_slot(request);
        call.arguments = {address};
        append_instruction(build, std::move(call));
        break;
    }
    // A destructor body does not replace destruction of its live members.
    // End each member at its actual destruction point, including trivial
    // members whose endpoint emits no native instruction.
    const auto fields = definition->fields;
    for (usize index = fields.size(); index > 0; --index) {
        const auto& field = fields[index - 1];
        const auto* member = program.find(field.type.class_type);
        if (field.type.pointer_depth || !member || member->builtin_type != frontend::Token::Kind::none) {
            proof_check(Function::LifetimeEnd::Kind::DestroyMember,index-1);
            continue;
        }
        Type pointer = field.type;
        ++pointer.pointer_depth;
        auto field_address = make_value(build, pointer, span);
        Function::Instruction access{};
        access.kind = Function::Instruction::Kind::FieldAddress;
        access.result = field_address;
        access.type = pointer;
        access.operand_type = type;
        access.field_index = index - 1;
        access.span = span;
        access.arguments = {address};
        append_instruction(build, std::move(access));
        // Member destruction is executed at the enclosing lifetime endpoint,
        // not at the field declaration. Carry the actual initiating span
        // so the debugger can step into the member destructor from that expression.
        auto destroyed = destroy_object(build, field.type, field_address, span);
        if (!destroyed) return destroyed;
        proof_check(Function::LifetimeEnd::Kind::DestroyMember,index-1);
    }
    return {};
}

core::Result<frontend::ast::decl::Function::ID> ast_lowerer::copy_constructor(Type type, SourceSpan span) {
    using FunctionID = frontend::ast::decl::Function::ID;
    if (type.pointer_depth || builtin_kind(type) != frontend::Token::Kind::none) return FunctionID {};
    const auto* definition = program.find(type.class_type);
    if (definition && !definition->layout_complete) {
        auto completed = complete_class(type, span);
        if (!completed) return std::unexpected(completed.error());
        definition = program.find(type.class_type);
    }
    if (!definition || !definition->declaration.index || definition->result_type) return FunctionID {};
    const auto snapshot = *definition;
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(snapshot.declaration.index.index());
    const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    FunctionID selected {};
    for (auto id : snapshot.methods) {
        const auto& method = function(id);
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor || !method.has_receiver ||
            !method.receiver_mutable || !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
        const auto& args = context.parameter_lists.at(method.parameters.index()).types;
        if (args.size() != 1) continue;
        LookupGuard guard(instantiation_lookup, parameters.empty() ? SourceSpan {} : usage_lookup(span));
        auto source = resolve_type(args.front(), TypeSubstitution {snapshot.template_arguments, parameters, owner.id}, method.span);
        if (!source) return std::unexpected(source.error());
        if (source->class_type != type.class_type || source->pointer_depth != 1 || source->reference_access != 1) continue;
        if (selected) return std::unexpected(core::Error {core::ErrorCode::AmbiguousSyntax, span, "ambiguous copy constructor"});
        selected = id;
    }
    return selected;
}

core::Result<bool> ast_lowerer::implicit_copyable(Type type, SourceSpan span) {
    using K = frontend::Token::Kind;
    if (type.reference_access == 3) return false;
    if (type.pointer_depth || builtin_kind(type) != K::none) return true;
    auto selected = copy_constructor(type, span);
    if (!selected) return std::unexpected(selected.error());
    const auto* def = program.find(type.class_type);
    if (!def || def->incomplete || def->function_signature || def->untagged_union) return false;
    const auto definition = *def;
    if (*selected) {
        const auto& method = function(*selected);
        return method.implicit_constructor && method.body.kind;
    }
    for (auto id : definition.methods) {
        const auto& method = function(id);
        if (method.kind == frontend::ast::decl::Function::Kind::Destructor)
            return false;
    }
    if (definition.result_type) {
        // Result transports cannot be representation copied when a payload
        // requires independent object construction or destruction.
        if (definition.failure_transport) return false;
        for (auto alternative : definition.result_alternatives) {
            if (is_void_type(alternative)) continue;
            auto allowed = implicit_copyable(alternative, span);
            if (!allowed || !*allowed) return allowed;
        }
    }
    for (const auto& member : definition.fields) {
        auto allowed = implicit_copyable(member.type, member.span);
        if (!allowed || !*allowed) return allowed;
    }
    return true;
}

void ast_lowerer::consume_associated_value(FunctionBuild& build, Value::ID value, SourceSpan span) {
    if (auto pending = build.associated_temporaries.find(value); pending != build.associated_temporaries.end()) {
        set_destruction_flag(build, pending->second, false, span);
        build.associated_temporaries.erase(pending);
    }
}

core::Result<Value::ID> ast_lowerer::copy_for_value(FunctionBuild& build, Value::ID value, SourceSpan span) {
    consume_associated_value(build, value, span);
    if (!value || !build.designated_values.contains(value)) return value;
    const auto type = build.value_types.at(value);
    if (type.pointer_depth || builtin_kind(type) != frontend::Token::Kind::none) return value;
    auto allowed = implicit_copyable(type, span);
    if (!allowed) return std::unexpected(allowed.error());
    if (!*allowed)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span,
            "implicit copy is unavailable; use explicit construction or relocation"});
    auto source = build.designated_values.at(value);
    if (!source) {
        auto pointer = type;
        ++pointer.pointer_depth;
        source = make_value(build, pointer, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = source; allocation.type = pointer; allocation.operand_type = type; allocation.span = span;
        append_instruction(build, std::move(allocation));
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type; store.arguments = {source, value}; store.span = span;
        append_instruction(build, std::move(store));
    }
    return copy_value(build, type, source, span);
}

core::Result<Value::ID> ast_lowerer::copy_object(FunctionBuild& build, Type type, Value::ID destination, Value::ID source,
    SourceSpan span, bool placement, bool subobject) {
    using K = frontend::Token::Kind;
    using I = Function::Instruction;
    const bool scalar = type.pointer_depth || builtin_kind(type) != K::none;
    if (!scalar) {
        auto selected = copy_constructor(type, span);
        if (!selected) return std::unexpected(selected.error());
        const auto* def = program.find(type.class_type);
        if (!def || def->function_signature || def->incomplete || def->untagged_union)
            return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span, "cannot copy this object type"});
        const auto definition = *def;
        if (definition.result_type) {
            auto copied = result_lifetime(build, type, destination, source, span, ResultLifetimeOperation::Copy);
            if (!copied) return std::unexpected(copied.error());
        } else {
            if (*selected) {
                const auto& method = function(*selected);
                if ((method.private_member && build.owner_class != method.owner_class) || !method.body.kind)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected copy constructor is inaccessible or deleted"});
                if (!method.defaulted) {
                    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(definition.declaration.index.index());
                    const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
                    const TypeSubstitution substitution {definition.template_arguments, parameters, owner.id};
                    const auto ordinary = builtin_type(K::kw_void);
                    if (subobject) {
                        auto transport = resolve_transport(method, ordinary, substitution, span);
                        if (!transport) return std::unexpected(transport.error());
                        if (*transport != ordinary)
                            return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span,
                                "fallible generated subobject copying is not yet lowered"});
                    }
                    Type source_type = type;
                    ++source_type.pointer_depth;
                    source_type.reference_access = 1;
                    auto reference = qualify_reference(build, source, source_type, span);
                    if (!reference) return std::unexpected(reference.error());
                    InstanceKey key {};
                    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
                        frontend::ast::Declaration::Index {static_cast<u32>(selected->index() + 1)}};
                    key.owner_arguments = definition.template_arguments;
                    key.definition_lookup = {method.span.file, method.span.offset};
                    const auto [request, inserted] = request_instance(std::move(key), span);
                    auto result_type = subobject ? ordinary : type;
                    if (placement) ++result_type.pointer_depth;
                    return emit_constructor_call(build, method, substitution, ensure_function_slot(request),
                        {destination, *reference}, result_type, placement, span);
                }
            } else {
                // User-provided destruction suppresses automatic copying unless
                // the programmer explicitly supplies a copy operation.
                for (auto id : definition.methods) {
                    const auto& method = function(id);
                    if (method.kind == frontend::ast::decl::Function::Kind::Destructor)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "class has no copy constructor"});
                }
            }
            const auto element=definition.array_element;
            if (definition.layout_complete && definition.array_count && element.class_type &&
                !element.pointer_depth && !element.reference_access && definition.virtual_slots.empty() &&
                frontend::numeric_integer_kind(builtin_kind(element)).first) {
                // A compiler-owned primitive integral array has no element
                // copy constructor effects. Use its actual typed aggregate
                // load/store, not synthesized element stores, so ordinary
                // native code and proof snapshot semantics are identical.
                const auto snapshot=make_value(build,type,span);
                I load{};load.kind=I::Kind::Load;load.result=snapshot;load.type=type;
                load.span=span;load.arguments={source};append_instruction(build,std::move(load));
                I store{};store.kind=I::Kind::Store;store.type=type;
                store.span=span;store.arguments={destination,snapshot};append_instruction(build,std::move(store));
            } else {
                struct OwnerGuard {
                    FunctionBuild& build;
                    frontend::ast::decl::Class::ID saved;
                    ~OwnerGuard() { build.owner_class = saved; }
                } guard {build, build.owner_class};
                if (definition.declaration.index)
                    build.owner_class = frontend::ast::decl::Class::ID {static_cast<u32>(definition.declaration.index.index() + 1)};
                for (usize index = 0; index < definition.fields.size(); ++index) {
                    const auto& member = definition.fields[index];
                    auto pointer = member.type;
                    ++pointer.pointer_depth;
                    auto address = [&](Value::ID object) {
                        const auto result = make_value(build, pointer, member.span);
                        I field {};
                        field.kind = I::Kind::FieldAddress;
                        field.result = result;
                        field.type = pointer;
                        field.operand_type = type;
                        field.field_index = index;
                        field.span = member.span;
                        field.arguments = {object};
                        append_instruction(build, std::move(field));
                        return result;
                    };
                    const auto target = address(destination);
                    const auto origin = address(source);
                    auto copied = copy_object(build, member.type, target, origin, member.span, false, true);
                    if (!copied) return std::unexpected(copied.error());
                }
            }
        }
    } else {
        const auto value = make_value(build, type, span);
        I load {};
        load.kind = I::Kind::Load; load.result = value; load.type = type;
        load.span = span; load.arguments = {source};
        append_instruction(build, std::move(load));
        I store {};
        store.kind = I::Kind::Store; store.type = type; store.span = span;
        store.arguments = {destination, value};
        append_instruction(build, std::move(store));
    }
    auto slots = initialize_virtual_slots(build, type, destination, span);
    if (!slots) return std::unexpected(slots.error());
    if (subobject) return Value::ID {};
    if (placement) return destination;
    const auto value = make_value(build, type, span);
    I load {};
    load.kind = I::Kind::Load; load.result = value; load.type = type;
    load.span = span; load.arguments = {destination};
    append_instruction(build, std::move(load));
    build.construction_storage.emplace(value, destination);
    return value;
}

core::Result<Value::ID> ast_lowerer::copy_value(FunctionBuild& build, Type type, Value::ID source, SourceSpan span) {
    const auto destination = allocate_construction_storage(build, type, span, true);
    return copy_object(build, type, destination, source, span);
}

core::Result<std::optional<LValue>> ast_lowerer::copy_source(FunctionBuild& build, frontend::ast::Expression::ID expression, Type type) {
    using namespace frontend::ast;
    const bool indirect = expression.kind == context.expressions.kind<expr::Unary>() &&
        context.expressions.get<expr::Unary>(expression).operation == frontend::Token::Kind::punc_star;
    if (!indirect && expression.kind != context.expressions.kind<expr::Reference>() &&
        expression.kind != context.expressions.kind<expr::MemberAccess>() &&
        expression.kind != context.expressions.kind<expr::Subscript>()) return std::optional<LValue> {};
    if (expression.kind == context.expressions.kind<expr::Reference>()) {
        auto info = inspect_argument(build, expression);
        if (!info) return std::unexpected(info.error());
        if (!info->location.address || info->location.type != type) return std::optional<LValue> {};
        auto source = lower_lvalue(build, expression);
        if (!source) return std::unexpected(source.error());
        return std::optional<LValue> {*source};
    }
    // Testing a differently typed constructor argument must not emit its
    // evaluation twice. The real designation is evaluated only on a match.
    FunctionBuild probe = build;
    auto candidate = lower_lvalue(probe, expression);
    if (!candidate || candidate->type != type) return std::optional<LValue> {};
    auto source = lower_lvalue(build, expression);
    if (!source) return std::unexpected(source.error());
    return std::optional<LValue> {*source};
}

core::Result<frontend::ast::decl::Function::ID> ast_lowerer::move_constructor(Type type, SourceSpan span) {
    const auto* definition = program.find(type.class_type);
    if (!definition || type.pointer_depth || definition->builtin_type != frontend::Token::Kind::none)
        return frontend::ast::decl::Function::ID{};
    const auto stable = *definition;
    definition = &stable;
    frontend::ast::decl::Function::ID selected{};
    if (!definition->array_element.class_type && definition->declaration.index) {
        const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(definition->declaration.index.index());
        const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
        for (auto id : definition->methods) {
            const auto& method = function(id);
            if (method.kind != frontend::ast::decl::Function::Kind::Constructor) continue;
            const auto& args = context.parameter_lists.at(method.parameters.index()).types;
            if (args.size() != 1 || reference_kind(args.front()) != frontend::Token::Kind::punc_dollar) continue;
            LookupGuard guard(instantiation_lookup, parameters.empty() ? SourceSpan{} : usage_lookup(span));
            auto argument = resolve_type(args.front(), TypeSubstitution{definition->template_arguments, parameters, owner.id}, method.span);
            if (!argument) return std::unexpected(argument.error());
            if (argument->class_type != type.class_type || argument->pointer_depth != 1) continue;
            if (selected) return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "ambiguous move constructor"});
            selected = id;
        }
    }
    return selected;
}

core::Result<std::vector<Type>> ast_lowerer::move_failures(Type type, SourceSpan span) {
    std::vector<Type> failures;
    if (type.pointer_depth || builtin_kind(type) != frontend::Token::Kind::none) return failures;
    auto complete = complete_class(type, span);
    if (!complete) return std::unexpected(complete.error());
    const auto definition = *program.find(type.class_type);
    if (definition.untagged_union)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "untagged union has no generated move"});
    auto selected = move_constructor(type, span);
    if (!selected) return std::unexpected(selected.error());
    if (*selected) {
        const auto& method = function(*selected);
        if (!method.body.kind)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected move constructor is deleted"});
        if (!method.defaulted) {
            const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
            const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
            const auto ordinary = builtin_type(frontend::Token::Kind::kw_void);
            auto transport = resolve_transport(method, ordinary, {definition.template_arguments, parameters, owner.id}, span);
            if (!transport) return std::unexpected(transport.error());
            if (*transport != ordinary) {
                const auto& alternatives = program.find(transport->class_type)->result_alternatives;
                failures.assign(alternatives.begin() + 1, alternatives.end());
            }
            return failures;
        }
    }
    const auto append = [&](Type child, SourceSpan site) -> core::Result<void> {
        if (is_void_type(child)) return {};
        auto nested = move_failures(child, site);
        if (!nested) return std::unexpected(nested.error());
        for (auto failure : *nested)
            if (std::find(failures.begin(), failures.end(), failure) == failures.end()) failures.push_back(failure);
        return {};
    };
    if (definition.result_type) {
        for (auto alternative : definition.result_alternatives)
            if (auto added = append(alternative, span); !added) return std::unexpected(added.error());
    } else if (definition.array_element.class_type) {
        if (definition.array_count)
            if (auto added = append(definition.array_element, span); !added) return std::unexpected(added.error());
    } else for (const auto& member : definition.fields)
        if (auto added = append(member.type, member.span); !added) return std::unexpected(added.error());
    return failures;
}

core::Result<void> ast_lowerer::move_object(FunctionBuild& build, Type type, Value::ID destination, Value::ID source, SourceSpan span) {
    auto outcome = move_object_outcome(build, type, destination, source, span);
    if (!outcome) return std::unexpected(outcome.error());
    if (*outcome) {
        auto finished = finish_call(build, *outcome, build.value_types.at(*outcome), builtin_type(frontend::Token::Kind::kw_void), span);
        if (!finished) return std::unexpected(finished.error());
        if (build.raised_outcomes.contains(*outcome))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "move failure requires dispatch on the construction expression"});
    }
    return {};
}

core::Result<Value::ID> ast_lowerer::finish_move(FunctionBuild& build, Type type, Value::ID destination, Value::ID source, SourceSpan span, bool placement) {
    auto outcome = move_object_outcome(build, type, destination, source, span);
    if (!outcome) return outcome;
    if (program.state_proofs && !*outcome) {
        // A generated non-failing relocation ends the source only after the
        // actual destination fields have been initialized. A user-defined
        // consuming constructor already ends it through its call boundary.
        auto selected=move_constructor(type,span);
        if (!selected) return std::unexpected(selected.error());
        if (!*selected || function(*selected).defaulted) {
            using End=Function::LifetimeEnd::Kind;
            auto ending=End::Discard;
            for (const auto& event:build.function.lifetime_ends) if (event.address==source) {
                if (event.kind==End::MemberRelinquish) ending=End::MemberEnd;
                if (event.kind==End::SumPayloadRelinquish) ending=End::SumPayloadEnd;
            }
            Function::LifetimeEnd endpoint{build.current_block,
                build.function.blocks.at(build.current_block.index()).instructions.size(),source,span,ending};
            if (ending==End::SumPayloadEnd) endpoint.relocation_destination=destination;
            build.function.lifetime_ends.push_back(std::move(endpoint));
        }
    }
    if (*outcome) {
        auto finished = finish_call(build, *outcome, build.value_types.at(*outcome), builtin_type(frontend::Token::Kind::kw_void),
            span, build.failure_storage.contains(destination) ? destination : Value::ID{});
        if (!finished) return finished;
        if (build.raised_outcomes.contains(*outcome)) {
            auto result_type = type;
            if (placement) ++result_type.pointer_depth;
            build.constructor_outcomes.emplace(*outcome, FunctionBuild::ConstructorOutcome {result_type, destination, placement});
            return *outcome;
        }
    }
    if (placement) return destination;
    auto value = make_value(build, type, span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load; load.result = value;
    load.type = type; load.span = span; load.arguments = {destination};
    append_instruction(build, std::move(load));
    build.construction_storage.emplace(value, destination);
    return value;
}

core::Result<Value::ID> ast_lowerer::move_object_outcome(FunctionBuild& build, Type type, Value::ID destination, Value::ID source, SourceSpan span) {
    const auto* definition = program.find(type.class_type);
    if (!definition)
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "cannot move this object type"});
    if (!type.pointer_depth && definition->untagged_union)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "untagged union has no generated move"});
    if (!type.pointer_depth && definition->result_type) {
        auto failures = move_failures(type, span);
        if (!failures) return std::unexpected(failures.error());
        if (!failures->empty()) return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span, "fallible tagged-union moves require active-payload cleanup"});
        auto moved = result_lifetime(build, type, destination, source, span, ResultLifetimeOperation::Move);
        if (!moved) return std::unexpected(moved.error());
        return Value::ID{};
    }
    if (type.pointer_depth || definition->builtin_type != frontend::Token::Kind::none) {
        auto value = make_value(build, type, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load; load.result = value;
        load.type = type; load.span = span; load.arguments = {source};
        append_instruction(build, std::move(load));
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store; store.type = type;
        store.span = span; store.arguments = {destination, value};
        append_instruction(build, std::move(store));
        return Value::ID{};
    }
    // A completed enclosing layout already validated its by-value fields in
    // their declaration and instantiation contexts. Lifetime operations do
    // not perform a new source-level lookup of those field types.
    auto completed = definition->layout_complete ? core::Result<void>{} : complete_class(type, span);
    if (!completed) return std::unexpected(completed.error());
    const auto completed_definition = *program.find(type.class_type);
    definition = &completed_definition;
    auto selection = move_constructor(type, span);
    if (!selection) return std::unexpected(selection.error());
    const auto selected = *selection;
    if (selected) {
        const auto& method = function(selected);
        if (method.private_member && build.owner_class != method.owner_class)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected move constructor is private"});
        if (!method.body.kind)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected move constructor is deleted"});
        if (!method.defaulted) {
            InstanceKey key{};
            key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
                frontend::ast::Declaration::Index{static_cast<u32>(selected.index() + 1)}};
            key.owner_arguments = definition->template_arguments;
            key.definition_lookup = {method.span.file, method.span.offset};
            const auto [request, inserted] = request_instance(std::move(key), span);
            const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
            const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
            const auto ordinary = builtin_type(frontend::Token::Kind::kw_void);
            auto transport = resolve_transport(method, ordinary, {definition->template_arguments, parameters, owner.id}, span);
            if (!transport) return std::unexpected(transport.error());
            Function::Instruction call{};
            call.kind = Function::Instruction::Kind::Call;
            call.type = *transport; call.span = span; call.callee = ensure_function_slot(request);
            call.arguments = {destination, source};
            if (*transport != ordinary) call.result = make_value(build, *transport, span);
            const auto result = call.result;
            append_instruction(build, std::move(call));
            return result;
        }
    }
    // Generated move runs in the enclosing class's access context. The source
    // destructor does not run for the generated operation; custom subobject
    // moves own their source reference and perform their ordinary cleanup.
    struct OwnerGuard {
        FunctionBuild& build;
        frontend::ast::decl::Class::ID saved;
        ~OwnerGuard() { build.owner_class = saved; }
    } guard {build, build.owner_class};
    if (definition->declaration.index)
        build.owner_class = frontend::ast::decl::Class::ID {static_cast<u32>(definition->declaration.index.index() + 1)};
    const auto fields = definition->fields;
    auto failures = move_failures(type, span);
    if (!failures) return std::unexpected(failures.error());
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    const auto ordinary = builtin_type(frontend::Token::Kind::kw_void);
    Type transport = ordinary;
    Value::ID outcome_address{};
    Function::BasicBlock::ID continuation{};
    if (!failures->empty()) {
        auto alternatives = *failures;
        alternatives.insert(alternatives.begin(), ordinary);
        transport = Type{program.register_result_type(std::move(alternatives),
            sources.identifier_table().intern("$failure." + std::to_string(program.classes.size())), true), 0};
        auto pointer = transport; ++pointer.pointer_depth;
        outcome_address = make_value(build, pointer, span);
        I allocate{};
        allocate.kind = I::Kind::Allocate; allocate.result = outcome_address;
        allocate.type = pointer; allocate.operand_type = transport; allocate.span = span;
        append_instruction(build, std::move(allocate));
        const auto origin = build.current_block;
        continuation = add_block(build);
        build.current_block = origin;
    }
    const auto complete_outcome = [&](usize index, Value::ID payload) {
        auto outcome = make_value(build, transport, span);
        I make{};
        make.kind = I::Kind::MakeResult; make.result = outcome; make.type = transport;
        make.result_alternative_index = index; make.span = span;
        if (payload) make.arguments = {payload};
        append_instruction(build, std::move(make));
        I store{};
        store.kind = I::Kind::Store; store.type = transport; store.arguments = {outcome_address, outcome}; store.span = span;
        append_instruction(build, std::move(store));
        build.function.blocks.at(build.current_block.index()).terminator = Term {
            .kind = Term::Kind::Branch, .target = continuation, .span = span};
    };
    const auto field_address = [&](Value::ID object, usize index) {
        auto pointer = fields[index].type; ++pointer.pointer_depth;
        const auto address = make_value(build, pointer, span);
        I access{};
        access.kind = I::Kind::FieldAddress;
        access.result = address; access.type = pointer; access.operand_type = type;
        access.field_index = index; access.span = span; access.arguments = {object};
        append_instruction(build, std::move(access));
        return address;
    };
    for (usize index = 0; index < fields.size(); ++index) {
        const auto& field = fields[index];
        auto target = field_address(destination, index);
        auto origin = field_address(source, index);
        auto moved = move_object_outcome(build, field.type, target, origin, field.span);
        if (!moved) return moved;
        if (!*moved) continue;
        const auto inner = build.value_types.at(*moved);
        const auto alternatives = program.find(inner.class_type)->result_alternatives;
        for (usize alternative = 1; alternative < alternatives.size(); ++alternative) {
            const auto test = build.current_block;
            const auto failure = add_block(build);
            const auto next = add_block(build);
            build.current_block = test;
            const auto condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
            I check{};
            check.kind = I::Kind::ResultAlternativeCheck; check.result = condition;
            check.type = builtin_type(frontend::Token::Kind::kw_bool); check.operand_type = inner;
            check.result_alternative_index = alternative; check.arguments = {*moved}; check.span = span;
            append_instruction(build, std::move(check));
            build.function.blocks.at(test.index()).terminator = Term {
                .kind = Term::Kind::ConditionalBranch, .condition = condition,
                .target = failure, .alternate_target = next, .span = span};
            build.current_block = failure;
            // Earlier destination members are live; the failed member is
            // responsible for its own partial destination and source cleanup.
            for (usize prior = index; prior > 0; --prior) {
                auto destroyed = destroy_object(build, fields[prior - 1].type, field_address(destination, prior - 1), span);
                if (!destroyed) return std::unexpected(destroyed.error());
            }
            // Later source members have not transferred their obligations.
            for (usize remaining = fields.size(); remaining > index + 1; --remaining) {
                auto destroyed = destroy_object(build, fields[remaining - 1].type, field_address(source, remaining - 1), span);
                if (!destroyed) return std::unexpected(destroyed.error());
            }
            auto payload = lower_result_payload(build, *moved, inner, alternative, span);
            if (!payload) return payload;
            const auto found = std::find(failures->begin(), failures->end(), alternatives[alternative]);
            if (found == failures->end())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "inconsistent generated move failure set"});
            complete_outcome(static_cast<usize>(found - failures->begin()) + 1, *payload);
            build.current_block = next;
        }
    }
    auto slots = initialize_virtual_slots(build, type, destination, span);
    if (!slots) return std::unexpected(slots.error());
    if (transport == ordinary) return Value::ID{};
    complete_outcome(0, {});
    build.current_block = continuation;
    const auto result = make_value(build, transport, span);
    I load{};
    load.kind = I::Kind::Load; load.result = result; load.type = transport;
    load.arguments = {outcome_address}; load.span = span;
    append_instruction(build, std::move(load));
    return result;
}

core::Result<void> ast_lowerer::destroy_local_binding(FunctionBuild& build, const LocalBinding& binding, SourceSpan span) {
    if (!binding.address) return {};
    for (auto& debug : build.function.debug_bindings) {
        // A reference can share the same SSA address as another designation.
        // Close only this source declaration's debugger location, never the
        // referent's owned storage or the location of another alias.
        if (debug.address != binding.address || debug.name != binding.name ||
            debug.declaration.file != binding.declaration.file ||
            debug.declaration.offset != binding.declaration.offset ||
            debug.declaration.length != binding.declaration.length) continue;
        const auto position = build.function.blocks.at(build.current_block.index()).instructions.size();
        debug.ends.push_back({build.current_block, position});
        if (!debug.end && build.function.blocks.size() == 1) debug.end = position;
    }
    if (binding.borrowed) return {};
    const auto end_storage = [&] {
        if (!program.state_proofs) return;
        const auto position=build.function.blocks.at(build.current_block.index()).instructions.size();
        build.function.lifetime_ends.push_back({build.current_block,position,binding.address,span});
        // The compiler's hidden destruction flag has the same scope as its
        // local. It must not be mistaken for an outstanding user object on
        // the next iteration of a loop.
        if (binding.destruction_flag)
            build.function.lifetime_ends.push_back({build.current_block,position,binding.destruction_flag,span});
    };
    if (binding.relocated) {
        if (binding.owns_failure_storage) free_failure_storage(build, binding.address, span);
        end_storage();
        return {};
    }
    Function::BasicBlock::ID continuation{};
    if (binding.destruction_flag) {
        const auto type = builtin_type(frontend::Token::Kind::kw_bool);
        const auto live = make_value(build, type, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.type = type;
        load.result = live;
        load.arguments = {binding.destruction_flag};
        load.span = span;
        append_instruction(build, std::move(load));
        const auto test = build.current_block;
        const auto cleanup = add_block(build);
        continuation = add_block(build);
        build.function.blocks.at(test.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = live,
            .target = cleanup, .alternate_target = continuation, .span = span};
        build.current_block = cleanup;
    }
    auto destroyed = destroy_object(build, binding.type, binding.address, span);
    if (!destroyed) return destroyed;
    if (binding.owns_failure_storage) free_failure_storage(build, binding.address, span);
    if (continuation) {
        build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
        build.current_block = continuation;
    }
    end_storage();
    return {};
}

core::Result<void> lifetime_lowering::lower_scope_destruction(ast_lowerer& lowerer, FunctionBuild& build,
                                                               usize first_scope, SourceSpan span) {
    if (first_scope > build.scopes.size())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "invalid lifetime scope range"});
    for (usize index = build.scopes.size(); index > first_scope; --index) {
        const auto& scope = build.scopes[index - 1];
        for (auto binding = scope.rbegin(); binding != scope.rend(); ++binding) {
            auto destroyed = lowerer.destroy_local_binding(build, *binding, span);
            if (!destroyed) return destroyed;
        }
    }
    return {};
}

core::Result<void> ast_lowerer::lower_transfer_destruction(FunctionBuild& build,
    usize first_scope, usize first_temporary, SourceSpan span) {
    if (first_scope > build.scopes.size())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "invalid lifetime scope range"});
    // Do not discard compile-time registry entries: another control-flow path
    // may still reach the normal expression cleanup. Runtime activity flags
    // ensure an escaped expression's objects are not destroyed again.
    usize scope_depth = build.scopes.size();
    usize binding_end = scope_depth ? build.scopes.back().size() : 0;
    auto destroy_bindings = [&](usize first) -> core::Result<void> {
        if (scope_depth <= first_scope) return {};
        const auto& scope = build.scopes[scope_depth - 1];
        while (binding_end > first) {
            auto destroyed = destroy_local_binding(build, scope[--binding_end], span);
            if (!destroyed) return destroyed;
        }
        return {};
    };
    auto leave_scope = [&]() -> core::Result<void> {
        auto destroyed = destroy_bindings(0);
        if (!destroyed) return destroyed;
        --scope_depth;
        binding_end = scope_depth ? build.scopes[scope_depth - 1].size() : 0;
        return {};
    };
    for (usize index = build.expression_temporaries.size(); index > first_temporary; --index) {
        const auto temporary = build.expression_temporaries[index - 1];
        // A handler may introduce locals after an earlier backing element was
        // established. Leave those scopes (or newer bindings in the same scope)
        // before destroying that element; preserve enclosing expression objects.
        while (scope_depth > first_scope && scope_depth > temporary.scope_depth) {
            auto destroyed = leave_scope();
            if (!destroyed) return destroyed;
        }
        if (scope_depth > first_scope && scope_depth == temporary.scope_depth) {
            auto destroyed = destroy_bindings(temporary.binding_count);
            if (!destroyed) return destroyed;
        }
        auto destroyed = cleanup_expression_temporary(build, temporary, span);
        if (!destroyed) return destroyed;
    }
    while (scope_depth > first_scope) {
        auto destroyed = leave_scope();
        if (!destroyed) return destroyed;
    }
    return {};
}

core::Result<void> ast_lowerer::lower_scope_destruction(FunctionBuild& build, usize first_scope, SourceSpan span) {
    return lifetime_lowering::lower_scope_destruction(*this, build, first_scope, span);
}

} // namespace intermediate
