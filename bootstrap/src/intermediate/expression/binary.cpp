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
#include "frontend/ast/expr/member_access.hpp"
#include "frontend/ast/expr/initializer_list.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace intermediate {

core::Result<Value::ID> ast_lowerer::lower_abstract_field(FunctionBuild& build,
    frontend::ast::Expression::ID member_expression, frontend::ast::Expression::ID assigned) {
    const auto member = context.expressions.get<frontend::ast::expr::MemberAccess>(member_expression);
    const auto invalid = [&](std::string message) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, member_expression.span, std::move(message)});
    };
    if (!build.function.abstract_contract || member.indirect || member.name_expression.kind)
        return invalid("abstract fields require direct access within a native abstract contract");
    auto receiver = lower_expression(build, member.object);
    if (!receiver) return receiver;
    if (!*receiver) return invalid("abstract field requires an opaque handle value");
    const auto type = build.value_types.at(*receiver);
    if (type.pointer_depth != 1 || type.reference_access)
        return invalid("abstract field requires an opaque handle value");
    usize index = 0;
    for (; index < program.abstract_fields.size(); ++index) {
        const auto& field = program.abstract_fields[index];
        if (field.owner == type.class_type && field.name == member.member &&
            frontend::declaration_visible_at(sources, field.span, field.exported, member_expression.span, true)) break;
    }
    if (index == program.abstract_fields.size())
        return invalid("no visible abstract field for this opaque handle type");
    const auto field_type = program.abstract_fields[index].type;
    Function::Instruction effect{};
    effect.kind = assigned.kind ? Function::Instruction::Kind::AbstractFieldWrite : Function::Instruction::Kind::AbstractFieldRead;
    effect.type = field_type;
    effect.operand_type = type;
    effect.span = member_expression.span;
    effect.field_index = index;
    effect.arguments.push_back(*receiver);
    if (assigned.kind) {
        auto value = lower_expression(build, assigned, field_type);
        if (!value) return value;
        if (!*value || build.value_types.at(*value) != field_type)
            return invalid("abstract field assignment requires the declared field type");
        effect.arguments.push_back(*value);
        append_instruction(build, std::move(effect));
        return Value::ID{};
    }
    effect.result = make_value(build, field_type, member_expression.span);
    const auto result = effect.result;
    append_instruction(build, std::move(effect));
    return result;
}

core::Result<Value::ID> ast_lowerer::lower_binary_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    const auto integer_kind = context.expressions.kind<frontend::ast::expr::Integer>();
    const auto nullptr_kind = context.expressions.kind<frontend::ast::expr::Nullptr>();
    const auto binary = context.expressions.get<frontend::ast::expr::Binary>(expression);
    using K = frontend::Token::Kind;
    if (build.function.abstract_contract && binary.operation == K::punc_equal &&
        binary.left.kind == context.expressions.kind<frontend::ast::expr::MemberAccess>())
        return lower_abstract_field(build, binary.left, binary.right);
    if ((binary.operation == K::punc_plusequal || binary.operation == K::punc_minusequal) &&
        binary.left.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
        const auto name = context.expressions.get<frontend::ast::expr::Reference>(binary.left).name;
        if (!lookup_local(build.scopes, build.lookup_scope_floor, name, LocalLookupMode::addressable)) {
            const auto spelling = sources.identifier_table().find(name);
            std::string scope(sources.identifier_table().find(build.function.name));
            const auto separator = scope.rfind("::");
            scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
            std::optional<usize> selected;
            for (;;) {
                const auto candidate = scope + std::string(spelling);
                // Ordinary declarations in a nearer lexical scope hide an
                // enclosing proof-only space; never redirect a native write.
                const bool runtime_shadow = std::any_of(context.globals.begin(),context.globals.end(),
                    [&](const auto& global) {
                        return sources.identifier_table().find(global.name)==candidate &&
                            frontend::declaration_visible_at(sources,global.declaration.span,global.exported,expression.span,true);
                    }) || std::any_of(context.qualified_constants.begin(),context.qualified_constants.end(),
                    [&](const auto& constant) {
                        return sources.identifier_table().find(constant.name)==candidate &&
                            frontend::declaration_visible_at(sources,constant.span,constant.exported,expression.span,true);
                    });
                if (runtime_shadow) break;
                for (usize index = 0; index < context.abstract_spaces.size(); ++index) {
                    const auto& space = context.abstract_spaces[index];
                    if (sources.identifier_table().find(space.name) == candidate &&
                        frontend::declaration_visible_at(sources, space.span, space.exported, expression.span, true)) {
                        selected = index;
                        break;
                    }
                }
                if (selected || scope.empty()) break;
                scope.resize(scope.size() - 2);
                const auto parent = scope.rfind("::");
                scope.resize(parent == std::string::npos ? 0 : parent + 2);
            }
            if (selected) {
                if (!build.function.abstract_contract)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                        "abstract memory is not addressable runtime storage"});
                const bool addition = binary.operation == K::punc_plusequal;
                frontend::ast::Expression::ID address_expression = binary.right;
                frontend::ast::Expression::ID extent_expression{};
                frontend::ast::Expression::ID alignment_expression{};
                if (addition) {
                    if (binary.right.kind != context.expressions.kind<frontend::ast::expr::InitializerList>())
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                            "abstract memory addition requires { pointer, size } or { pointer, size, alignment }"});
                    const auto& elements = context.expressions.get<frontend::ast::expr::InitializerList>(binary.right).elements;
                    if (elements.size() != 2 && elements.size() != 3)
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                            "abstract memory addition requires { pointer, size } or { pointer, size, alignment }"});
                    address_expression = elements[0]; extent_expression = elements[1];
                    if (elements.size() == 3) alignment_expression = elements[2];
                }
                auto address = lower_expression(build,address_expression);
                if (!address) return address;
                if (!*address || build.value_types.at(*address).pointer_depth != 1 ||
                    build.value_types.at(*address).reference_access)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                        "abstract memory operation requires a pointer value"});
                Function::Instruction effect{};
                effect.kind = addition ? Function::Instruction::Kind::AbstractMemoryAdd : Function::Instruction::Kind::AbstractMemoryRemove;
                effect.type = builtin_type(K::kw_void);
                effect.field_index = *selected;
                effect.span = expression.span;
                effect.arguments.push_back(*address);
                if (addition) {
                    const auto length_type = builtin_type(K::kw_usize);
                    auto extent = lower_expression(build,extent_expression,length_type);
                    if (!extent) return extent;
                    if (!*extent || build.value_types.at(*extent) != length_type)
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                            "abstract memory extent requires usize"});
                    effect.arguments.push_back(*extent);
                    if (alignment_expression.kind) {
                        auto alignment = lower_expression(build,alignment_expression,length_type);
                        if (!alignment) return alignment;
                        if (!*alignment || build.value_types.at(*alignment) != length_type)
                            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                "abstract memory alignment requires usize"});
                        effect.arguments.push_back(*alignment);
                    }
                }
                append_instruction(build,std::move(effect));
                return Value::ID{};
            }
        }
    }
    if (binary.operation == frontend::Token::Kind::punc_question) {
        auto condition = lower_expression(build, binary.left, builtin_type(frontend::Token::Kind::kw_bool));
        if (!condition) return condition;
        return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, expression.span,
            "conditional expression result semantics are not implemented"});
    }
    if (binary.operation == frontend::Token::Kind::punc_ampersandampersand ||
        binary.operation == frontend::Token::Kind::punc_pipepipe) {
        const Type type = builtin_type(frontend::Token::Kind::kw_bool);
        auto left = lower_expression(build, binary.left, type);
        if (!left) return left;
        Type address_type = type;
        ++address_type.pointer_depth;
        const auto address = make_value(build, address_type, expression.span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = address;
        allocation.type = address_type;
        allocation.operand_type = type;
        allocation.span = expression.span;
        append_instruction(build, std::move(allocation));
        const auto store = [&](Value::ID value) {
            Function::Instruction instruction{};
            instruction.kind = Function::Instruction::Kind::Store;
            instruction.type = type;
            instruction.span = expression.span;
            instruction.arguments = {address, value};
            append_instruction(build, std::move(instruction));
        };
        store(*left);
        const auto origin = build.current_block;
        const auto rhs = add_block(build);
        const auto merge = add_block(build);
        const bool conjunction = binary.operation == frontend::Token::Kind::punc_ampersandampersand;
        build.function.blocks.at(origin.index()).terminator = Function::BasicBlock::Terminator {
            .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch,
            .condition = *left,
            .target = conjunction ? rhs : merge,
            .alternate_target = conjunction ? merge : rhs,
            .span = expression.span
        };
        build.current_block = rhs;
        auto right = lower_expression(build, binary.right, type);
        if (!right) return right;
        store(*right);
        build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator {
            .kind = Function::BasicBlock::Terminator::Kind::Branch,
            .target = merge,
            .span = expression.span
        };
        build.current_block = merge;
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.result = make_value(build, type, expression.span);
        load.type = type;
        load.span = expression.span;
        load.arguments = {address};
        const auto result = load.result;
        append_instruction(build, std::move(load));
        // The short-circuit merge slot is not a source-level object and its
        // address cannot escape. Its lifetime ends after extracting the value.
        if (program.state_proofs)
            build.function.lifetime_ends.push_back({build.current_block,
                build.function.blocks.at(build.current_block.index()).instructions.size(),address,expression.span});
        return result;
    }
    auto compound_operation = frontend::Token::Kind::none;
    switch (binary.operation) {
    case frontend::Token::Kind::punc_plusequal: compound_operation = frontend::Token::Kind::punc_plus; break;
    case frontend::Token::Kind::punc_minusequal: compound_operation = frontend::Token::Kind::punc_minus; break;
    case frontend::Token::Kind::punc_starequal: compound_operation = frontend::Token::Kind::punc_star; break;
    case frontend::Token::Kind::punc_slashequal: compound_operation = frontend::Token::Kind::punc_slash; break;
    case frontend::Token::Kind::punc_percentequal: compound_operation = frontend::Token::Kind::punc_percent; break;
    case frontend::Token::Kind::punc_ampersandequal: compound_operation = frontend::Token::Kind::punc_ampersand; break;
    case frontend::Token::Kind::punc_pipeequal: compound_operation = frontend::Token::Kind::punc_pipe; break;
    case frontend::Token::Kind::punc_caretequal: compound_operation = frontend::Token::Kind::punc_caret; break;
    case frontend::Token::Kind::punc_lchevron_lchevron_equal: compound_operation = frontend::Token::Kind::punc_lchevron_lchevron; break;
    case frontend::Token::Kind::punc_rchevron_rchevron_equal: compound_operation = frontend::Token::Kind::punc_rchevron_rchevron; break;
    default: break;
    }
    if (compound_operation != frontend::Token::Kind::none) {
        auto location = lower_lvalue(build, binary.left);
        if (!location) return std::unexpected(location.error());
        if (location->readonly || !is_integer_type(location->type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "compound assignment requires a mutable integer designation"});
        auto right = lower_expression(build, binary.right, location->type);
        if (!right) return right;
        if (!*right || build.value_types.at(*right) != location->type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "compound assignment operand has the wrong type"});
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.type = location->type;
        load.result = make_value(build, location->type, expression.span);
        load.span = expression.span;
        load.arguments = {location->address};
        const auto left = load.result;
        append_instruction(build, std::move(load));
        Function::Instruction operation{};
        operation.kind = Function::Instruction::Kind::Binary;
        operation.type = location->type;
        operation.operand_type = location->type;
        operation.result = make_value(build, location->type, expression.span);
        operation.span = expression.span;
        operation.operation = compound_operation;
        operation.arguments = {left, *right};
        const auto result = operation.result;
        append_instruction(build, std::move(operation));
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = location->type;
        store.span = expression.span;
        store.arguments = {location->address, result};
        append_instruction(build, std::move(store));
        return result;
    }
    if (binary.operation == frontend::Token::Kind::punc_equal) {
        auto lvalue = lower_lvalue(build, binary.left);
        if (!lvalue) {
            return std::unexpected(lvalue.error());
        }
        for (const auto& associated : build.associated_scopes)
            if (lvalue->address == build.scopes[associated.index].front().address)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                    "cannot replace the associated receiver"});
        if (lvalue->readonly) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "assignment through immutable designation"});
        if (auto completed = complete_class(lvalue->type, expression.span); !completed) return std::unexpected(completed.error());
        if (!lvalue->type.pointer_depth && builtin_kind(lvalue->type) == frontend::Token::Kind::none) {
            const auto* definition = program.find(lvalue->type.class_type);
            const auto name = std::string(sources.identifier_table().find(definition->name)) + "::operator=";
            if (std::any_of(definition->methods.begin(), definition->methods.end(), [&](auto id) {
                return sources.identifier_table().find(function(id).name) == name;
            })) {
                frontend::ast::expr::Call call {};
                call.source_name = sources.identifier_table().intern("operator=");
                call.arguments = {binary.right};
                return lower_member_call(build, call, expression.span, {}, {}, {}, false, *lvalue, true);
            }
        }
        // The compiler-owned local binding's stable address is distinct
        // from the actual old designation captured for this assignment.
        // Evaluate the snapshot before the RHS, so nested replacement or
        // relocation cannot silently renew an already evaluated alias.
        Value::ID lexical_replacement_owner{};
        if (program.state_proofs && binary.left.kind==context.expressions.kind<frontend::ast::expr::Reference>() &&
            !lvalue->type.pointer_depth && builtin_kind(lvalue->type)==frontend::Token::Kind::none) {
            const auto name=context.expressions.get<frontend::ast::expr::Reference>(binary.left).name;
            const auto* binding=lookup_local(build.scopes,build.lookup_scope_floor,name,LocalLookupMode::addressable);
            const auto* definition=program.find(lvalue->type.class_type);
            if (binding && binding->address==lvalue->address && !binding->borrowed && !binding->parameter && !binding->readonly &&
                !binding->relocated && !binding->owns_failure_storage && !binding->temporary_union_owner && binding->destruction_flag &&
                definition && !definition->result_type && !definition->untagged_union && !definition->array_element.class_type && definition->virtual_slots.empty()) {
                usize owners=0,allocations=0;
                for (const auto& scope:build.scopes) for (const auto& candidate:scope)
                    if (candidate.address==binding->address) ++owners;
                for (const auto& block:build.function.blocks) for (const auto& ins:block.instructions)
                    if (ins.result==binding->address && ins.kind==Function::Instruction::Kind::Allocate && !ins.boolean && ins.operand_type==binding->type) ++allocations;
                if (owners==1 && allocations==1) {
                    const auto snapshot=snapshot_owned_local_address(build,binding->address,expression.span);
                    if (snapshot!=binding->address) {lexical_replacement_owner=binding->address;lvalue->address=snapshot;}
                }
            }
        }
        auto value = lower_union_initializer(build, binary.right, lvalue->type);
        if (!value) {
            return std::unexpected(value.error());
        }
        if (build.value_types.at(*value) != lvalue->type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, binary.right.span,
                                               "assigned value has the wrong type"});
        }

        using I = Function::Instruction;
        using Term = Function::BasicBlock::Terminator;
        const bool object = !lvalue->type.pointer_depth &&
            builtin_kind(lvalue->type) == frontend::Token::Kind::none;
        if (object) {
            for (const auto& scope : build.scopes) {
                for (const auto& binding : scope) {
                    if (binding.address == (lexical_replacement_owner?lexical_replacement_owner:lvalue->address) && binding.relocated)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span,
                            "assignment source evaluation relocated the destination"});
                }
            }
            // A built-in member assignment is destruction followed by
            // construction in the same member storage, not a write through
            // the old member's ended subobject identities. Use a fresh
            // assignment-only designation (the native conversion is an
            // identity) so old pointers/references cannot be rebound when
            // proof establishes the replacement's fresh lifetime.
            const auto* replacement_type=program.find(lvalue->type.class_type);
            const bool member_replacement=program.state_proofs &&
                binary.left.kind==context.expressions.kind<frontend::ast::expr::MemberAccess>() &&
                replacement_type && !replacement_type->result_type && !replacement_type->untagged_union &&
                !replacement_type->array_element.class_type && replacement_type->virtual_slots.empty();
            if (member_replacement) {
                const auto address_type=build.value_types.at(lvalue->address);
                const auto fresh=make_value(build,address_type,expression.span);
                I identity{};identity.kind=I::Kind::Conversion;identity.result=fresh;
                identity.type=address_type;identity.operand_type=address_type;
                identity.arguments={lvalue->address};identity.span=expression.span;
                append_instruction(build,std::move(identity));
                lvalue->address=fresh;
            }
            const auto destroy_for_assignment=[&]()->core::Result<void> {
                auto destroyed=destroy_object(build,lvalue->type,lvalue->address,expression.span);
                if (!destroyed) return destroyed;
                if (lexical_replacement_owner) {
                    const auto point=build.function.blocks.at(build.current_block.index()).instructions.size();
                    build.function.lifetime_ends.push_back({build.current_block,point,lexical_replacement_owner,expression.span,
                        Function::LifetimeEnd::Kind::ReplaceLocal,0,lvalue->address});
                } else if (member_replacement) {
                    const auto point=build.function.blocks.at(build.current_block.index()).instructions.size();
                    build.function.lifetime_ends.push_back({build.current_block,point,lvalue->address,expression.span,
                        Function::LifetimeEnd::Kind::ReplaceMember});
                    build.function.lifetime_transitions.push_back({build.current_block,point,lvalue->address,{},lvalue->type,expression.span,true});
                }
                return {};
            };
            const auto found = build.designated_values.find(*value);
            if (found != build.designated_values.end()) {
                auto allowed = implicit_copyable(lvalue->type, expression.span);
                if (!allowed) return std::unexpected(allowed.error());
                if (!*allowed) return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span,
                    "built-in assignment from a designation requires an implicitly copyable type"});
                const auto source = found->second;
                if (source) {
                    // Evaluate both designations once, then skip exact self-assignment.
                    const auto origin = build.current_block;
                    const auto replace = add_block(build);
                    const auto done = add_block(build);
                    build.current_block = origin;
                    const auto boolean = builtin_type(frontend::Token::Kind::kw_bool);
                    const auto same = make_value(build, boolean, expression.span);
                    I compare{};
                    compare.kind = I::Kind::Binary; compare.result = same; compare.type = boolean;
                    compare.operand_type = build.value_types.at(lvalue->address);
                    compare.operation = frontend::Token::Kind::punc_equalequal;
                    compare.arguments = {lvalue->address, source}; compare.span = expression.span;
                    append_instruction(build, std::move(compare));
                    build.function.blocks.at(origin.index()).terminator = Term {
                        .kind = Term::Kind::ConditionalBranch, .condition = same,
                        .target = done, .alternate_target = replace, .span = expression.span};
                    build.current_block = replace;
                    auto destroyed = destroy_for_assignment();
                    if (!destroyed) return std::unexpected(destroyed.error());
                    // A fallible copy after destruction would require tracking an
                    // unoccupied destination on its failure paths. Reject for now.
                    auto copied = copy_object(build, lvalue->type, lvalue->address, source, expression.span, false, true);
                    if (!copied) return std::unexpected(copied.error());
                    build.function.blocks.at(build.current_block.index()).terminator = Term {
                        .kind = Term::Kind::Branch, .target = done, .span = expression.span};
                    build.current_block = done;
                } else {
                    auto copied = copy_for_value(build, *value, expression.span);
                    if (!copied) return copied;
                    value = *copied;
                    auto destroyed = destroy_for_assignment();
                    if (!destroyed) return std::unexpected(destroyed.error());
                    I store{};
                    store.kind = I::Kind::Store; store.type = lvalue->type;
                    store.arguments = {lvalue->address, *value}; store.span = expression.span;
                    append_instruction(build, std::move(store));
                }
            } else {
                consume_associated_value(build, *value, expression.span);
                auto destroyed = destroy_for_assignment();
                if (!destroyed) return std::unexpected(destroyed.error());
                I store{};
                store.kind = I::Kind::Store; store.type = lvalue->type;
                store.arguments = {lvalue->address, *value}; store.span = expression.span;
                append_instruction(build, std::move(store));
                // The fresh RHS construction is consumed by this actual
                // representation transfer, not independently destroyed.
                // Prove the destination received its complete value before
                // retiring the temporary's old storage/aliases. A lexical
                // or associated owner cannot masquerade as this temporary.
                if (lexical_replacement_owner) {
                    const auto temporary=build.construction_storage.find(*value);
                    if (temporary!=build.construction_storage.end() && temporary->second!=lexical_replacement_owner &&
                        !build.failure_storage.contains(temporary->second)) {
                        bool local=false;
                        for (const auto& scope:build.scopes) for (const auto& binding:scope)
                            if (binding.address==temporary->second) local=true;
                        if (!local) {
                            const auto point=build.function.blocks.at(build.current_block.index()).instructions.size();
                            build.function.lifetime_ends.push_back({build.current_block,point,temporary->second,expression.span,
                                Function::LifetimeEnd::Kind::TransferTemporary,0,lvalue->address});
                            build.construction_storage.erase(temporary);
                        }
                    }
                }
            }
            const auto result = make_value(build, lvalue->type, expression.span);
            I load{};
            load.kind = I::Kind::Load; load.type = lvalue->type; load.result = result;
            load.arguments = {lvalue->address}; load.span = expression.span;
            append_instruction(build, std::move(load));
            build.designated_values.emplace(result, lvalue->address);
            return result;
        }
        I store{};
        store.kind = I::Kind::Store;
        store.type = lvalue->type;
        store.span = expression.span;
        store.arguments = {lvalue->address, *value};
        append_instruction(build, std::move(store));
        return *value;
    }

    const bool comparison = binary.operation == frontend::Token::Kind::punc_equalequal ||
                            binary.operation == frontend::Token::Kind::punc_exclamationequal ||
                            binary.operation == frontend::Token::Kind::punc_lchevron ||
                            binary.operation == frontend::Token::Kind::punc_rchevron ||
                            binary.operation == frontend::Token::Kind::punc_lchevron_equal ||
                            binary.operation == frontend::Token::Kind::punc_rchevron_equal;
    Value::ID contextual_right{};
    Type contextual_left = comparison ? Type{} : expected;
    if ((comparison && binary.left.kind == nullptr_kind) ||
        (frontend::ast::is_meta_numeric(context, binary.left) && !frontend::ast::is_meta_numeric(context, binary.right))) {
        auto right = lower_expression(build, binary.right);
        if (!right) return right;
        contextual_right = *right;
        contextual_left = build.value_types.at(*right);
    }
    auto left = lower_expression(build, binary.left, contextual_left);
    if (!left) {
        return std::unexpected(left.error());
    }

    if (!*left) return std::unexpected(core::Error{core::ErrorCode::SemanticError, binary.left.span,
        "binary operator requires a value operand"});
    Type left_type = build.value_types.at(*left);
    {
        auto object_type = left_type;
        if (object_type.reference_access) { object_type.remove_pointers(); object_type.reference_access = 0; }
        const auto* cls = program.find(object_type.class_type);
        if (!object_type.pointer_depth && cls && cls->builtin_type == frontend::Token::Kind::none &&
            !cls->result_type && !cls->array_element.class_type && !cls->function_signature) {
            auto receiver = operator_receiver(build, *left, expression.span);
            if (!receiver) return std::unexpected(receiver.error());
            frontend::ast::expr::Call call{};
            std::string_view spelling;
            using K = frontend::Token::Kind;
            switch (binary.operation) {
            case K::punc_plus: spelling = "+"; break;
            case K::punc_minus: spelling = "-"; break;
            case K::punc_star: spelling = "*"; break;
            case K::punc_slash: spelling = "/"; break;
            case K::punc_percent: spelling = "%"; break;
            case K::punc_ampersand: spelling = "&"; break;
            case K::punc_pipe: spelling = "|"; break;
            case K::punc_caret: spelling = "^"; break;
            case K::punc_equalequal: spelling = "=="; break;
            case K::punc_exclamationequal: spelling = "!="; break;
            case K::punc_lchevron: spelling = "<"; break;
            case K::punc_rchevron: spelling = ">"; break;
            case K::punc_lchevron_equal: spelling = "<="; break;
            case K::punc_rchevron_equal: spelling = ">="; break;
            default: break;
            }
            if (spelling.empty())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "unsupported class binary operator"});
            call.source_name = sources.identifier_table().intern("operator" + std::string(spelling));
            call.arguments = {binary.right};
            auto result = lower_member_call(build, call, expression.span, {}, {}, {}, false, *receiver, true);
            if (!result) return result;
            return read_designation(build, *result, expression.span);
        }
    }
    const auto* left_definition = program.find(left_type.class_type);
    if ((binary.operation == frontend::Token::Kind::punc_ampersand || binary.operation == frontend::Token::Kind::punc_pipe ||
         binary.operation == frontend::Token::Kind::punc_caret) && left_definition && left_definition->scoped_enum &&
        !left_definition->unscoped_enum && !left_type.pointer_depth) {
        auto right = contextual_right ? core::Result<Value::ID>{contextual_right} : lower_expression(build, binary.right);
        if (!right) return right;
        const Value::ID operands[] = {*left, *right};
        return lower_free_bitwise_operator(build, binary.operation, operands, expression.span);
    }
    if (const auto* def = program.find(left_type.class_type); def && def->unscoped_enum && !left_type.pointer_depth) {
        left_type = builtin_type(def->builtin_type);
        left = convert_implicit(build, *left, left_type, expression.span);
        if (!left) return left;
    }
    Type right_expected = comparison ? left_type : expected;
    if (frontend::ast::is_meta_numeric(context, binary.right) && !comparison)
        right_expected = left_type.pointer_depth ? builtin_type(frontend::Token::Kind::kw_usize) : left_type;
    auto right = contextual_right ? core::Result<Value::ID>{contextual_right} : lower_expression(build, binary.right, right_expected);
    if (!right) {
        return std::unexpected(right.error());
    }

    Type right_type = build.value_types.at(*right);
    const auto* right_definition = program.find(right_type.class_type);
    if (left_definition && right_definition && left_definition != right_definition &&
        (left_definition->scoped_enum || left_definition->unscoped_enum) &&
        (right_definition->scoped_enum || right_definition->unscoped_enum))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "operation between distinct enumerations"});
    if (const auto* def = program.find(right_type.class_type); def && def->unscoped_enum && !right_type.pointer_depth) {
        right_type = builtin_type(def->builtin_type);
        right = convert_implicit(build, *right, right_type, expression.span);
        if (!right) return right;
    }
    if (comparison && left_type.pointer_depth && right_type.pointer_depth &&
        left_type.class_type == right_type.class_type && left_type.pointer_depth == right_type.pointer_depth &&
        left_type.mutable_pointers != right_type.mutable_pointers) {
        auto common = left_type;
        common.mutable_pointers &= right_type.mutable_pointers;
        // A common comparison type must not expose a writable outer slot
        // above any differing inner qualification.
        const auto different=left_type.mutable_pointers ^ right_type.mutable_pointers;
        for (u32 level=0;level<64;++level) {
            const auto bit=u64{1}<<level;
            if (different & bit) {common.mutable_pointers &= bit-1;break;}
        }
        left = convert_implicit(build, *left, common, expression.span);
        if (!left) return left;
        right = convert_implicit(build, *right, common, expression.span);
        if (!right) return right;
        left_type = right_type = common;
    }
    const bool pointer_retreat=binary.operation==frontend::Token::Kind::punc_minus &&
        left_type.pointer_depth>0 && is_integer_type(right_type);
    if (pointer_retreat || (binary.operation == frontend::Token::Kind::punc_plus &&
        ((left_type.pointer_depth > 0 && is_integer_type(right_type)) ||
         (right_type.pointer_depth > 0 && is_integer_type(left_type))))) {
        const Type pointer_type = left_type.pointer_depth > 0 ? left_type : right_type;
        if (expected != Type{} && pointer_type != expected && !implicit_conversion_rank(pointer_type, expected)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "pointer arithmetic result has the wrong type"});
        }
        if (const auto* def = program.find(pointer_type.class_type); def && def->function_signature && pointer_type.pointer_depth == 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "function pointer arithmetic is invalid"});
        Type element_type = pointer_type;
        element_type.remove_pointers();
        if (pointer_retreat && is_void_type(element_type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,"pointer retreat requires an object element type"});
        if (auto completed = complete_class(element_type, expression.span); !completed) return std::unexpected(completed.error());
        const Value::ID result = make_value(build, pointer_type, expression.span);
        Function::Instruction offset{};
        offset.kind = Function::Instruction::Kind::PointerOffset;
        if (pointer_retreat) {
            offset.operation=frontend::Token::Kind::punc_minus;
            const auto index_kind=builtin_kind(right_type);
            using K=frontend::Token::Kind;
            offset.boolean=index_kind==K::kw_i08 || index_kind==K::kw_i16 || index_kind==K::kw_i32 ||
                index_kind==K::kw_i64 || index_kind==K::kw_i128 || index_kind==K::kw_ptrdiff;
        }
        offset.result = result;
        offset.type = pointer_type;
        offset.operand_type = element_type;
        offset.span = expression.span;
        offset.arguments = left_type.pointer_depth > 0 ? std::vector<Value::ID>{*left, *right}
                                                       : std::vector<Value::ID>{*right, *left};
        append_instruction(build, std::move(offset));
        return result;
    }

    if (const auto* def = program.find(left_type.class_type); def && def->scoped_enum && !left_type.pointer_depth && !comparison)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "arithmetic on scoped enum is prohibited"});
    if (binary.operation == frontend::Token::Kind::punc_minus && left_type.pointer_depth && left_type == right_type) {
        auto element = left_type;
        element.remove_pointers();
        const auto* definition = program.find(element.class_type);
        if (is_void_type(element) || (definition && definition->function_signature && !element.pointer_depth))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "pointer difference requires pointers to objects"});
        auto completed = complete_class(element, expression.span);
        if (!completed) return std::unexpected(completed.error());
        const auto result_type = builtin_type(frontend::Token::Kind::kw_ptrdiff);
        const auto result = make_value(build, result_type, expression.span);
        Function::Instruction instruction {};
        instruction.kind = Function::Instruction::Kind::Binary;
        instruction.result = result;
        instruction.type = result_type;
        instruction.operand_type = left_type;
        instruction.operation = binary.operation;
        instruction.span = expression.span;
        instruction.arguments = {*left, *right};
        append_instruction(build, std::move(instruction));
        return result;
    }
    const bool pointer_comparison = comparison && left_type.pointer_depth > 0 && left_type == right_type;
    if ((left_type.pointer_depth || right_type.pointer_depth) && !pointer_comparison)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "invalid pointer operation"});
    const bool shift = binary.operation == frontend::Token::Kind::punc_lchevron_lchevron ||
        binary.operation == frontend::Token::Kind::punc_rchevron_rchevron;
    if ((left_type != right_type && !(shift && is_integer_type(left_type) && is_integer_type(right_type))) || (builtin_kind(left_type) == frontend::Token::Kind::none && !pointer_comparison) ||
        (builtin_kind(left_type) == frontend::Token::Kind::kw_void && !pointer_comparison)) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "binary operator operands must have the same scalar type"});
    }

    if ((binary.operation == frontend::Token::Kind::punc_ampersand ||
         binary.operation == frontend::Token::Kind::punc_pipe ||
         binary.operation == frontend::Token::Kind::punc_caret ||
         binary.operation == frontend::Token::Kind::punc_lchevron_lchevron ||
         binary.operation == frontend::Token::Kind::punc_rchevron_rchevron) && !is_integer_type(left_type))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "bitwise and shift operators require integer operands"});

    const bool any_comparison = comparison ||
                            binary.operation == frontend::Token::Kind::punc_lchevron ||
                            binary.operation == frontend::Token::Kind::punc_rchevron ||
                            binary.operation == frontend::Token::Kind::punc_lchevron_equal ||
                            binary.operation == frontend::Token::Kind::punc_rchevron_equal;
    const bool logical = binary.operation == frontend::Token::Kind::punc_ampersandampersand ||
                         binary.operation == frontend::Token::Kind::punc_pipepipe;
    const bool arithmetic = binary.operation == frontend::Token::Kind::punc_plus ||
                            binary.operation == frontend::Token::Kind::punc_minus ||
                            binary.operation == frontend::Token::Kind::punc_star ||
                            binary.operation == frontend::Token::Kind::punc_slash ||
                            binary.operation == frontend::Token::Kind::punc_percent ||
                            binary.operation == frontend::Token::Kind::punc_ampersand ||
                            binary.operation == frontend::Token::Kind::punc_pipe ||
                            binary.operation == frontend::Token::Kind::punc_caret ||
                            binary.operation == frontend::Token::Kind::punc_lchevron_lchevron ||
                            binary.operation == frontend::Token::Kind::punc_rchevron_rchevron;
    if (!any_comparison && !logical && !arithmetic) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, expression.span,
                                           "this binary operator has no IR operation yet"});
    }

    if (any_comparison || logical) {
        if (logical && builtin_kind(left_type) != frontend::Token::Kind::kw_bool) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                               "logical operators require boolean operands"});
        }
    } else if (builtin_kind(left_type) == frontend::Token::Kind::kw_bool) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "arithmetic operators do not accept boolean operands"});
    }

    const Type result_type = any_comparison || logical
        ? builtin_type(frontend::Token::Kind::kw_bool)
        : left_type;
    const Value::ID result = make_value(build, result_type, expression.span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::Binary;
    instruction.result = result;
    instruction.type = result_type;
    instruction.span = expression.span;
    instruction.operation = binary.operation;
    instruction.operand_type = left_type;
    instruction.arguments = {*left, *right};
    append_instruction(build, std::move(instruction));
    return result;
}

core::Result<Value::ID> ast_lowerer::lower_free_bitwise_operator(FunctionBuild& build,
    frontend::Token::Kind operation, std::span<const Value::ID> operands, SourceSpan span) {
    std::vector<Type> types;
    for (auto value : operands) {
        if (!value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "operator requires a value operand"});
        types.push_back(build.value_types.at(value));
    }
    auto selected = select_free_bitwise_operator(operation, types, build.function.name, span);
    if (!selected) return std::unexpected(selected.error());
    const auto& declaration = function(selected->declaration);
    const auto& parameters = context.parameter_lists.at(declaration.parameters.index());
    const auto& templates = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    const TypeSubstitution substitution{selected->arguments, templates, {}, selected->mutabilities};
    auto formation = formation_context(usage_lookup(span));
    FormationContextGuard formation_guard(dependent_formation_context, formation);
    LookupGuard lookup_guard(instantiation_lookup, usage_lookup(span));
    DependentArgumentsGuard dependent_guard(active_dependent_arguments, selected->arguments);
    std::vector<Value::ID> arguments;
    for (usize index = 0; index < operands.size(); ++index) {
        auto type = resolve_parameter_at(parameters, index, substitution, declaration.span);
        if (!type) return std::unexpected(type.error());
        if (type->reference_access) return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
            "reference-bound free bitwise operator is not lowered yet"});
        auto converted = convert_implicit(build, operands[index], *type, span);
        if (!converted) return converted;
        auto copied = copy_for_value(build, *converted, span);
        if (!copied) return std::unexpected(copied.error());
        arguments.push_back(*copied);
    }
    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(selected->declaration.index() + 1)}};
    key.template_arguments = selected->arguments;
    key.mutabilities = selected->mutabilities;
    key.definition_lookup = {declaration.span.file, declaration.span.offset};
    auto [request, inserted] = request_instance(std::move(key), span);
    const auto callee = ensure_function_slot(request);
    auto result_type = resolve_function_result(declaration, substitution, declaration.span);
    if (!result_type) return std::unexpected(result_type.error());
    auto transport = resolve_transport(declaration, *result_type, substitution, declaration.span);
    if (!transport) return std::unexpected(transport.error());
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::Call;
    instruction.result = is_void_type(*transport) ? Value::ID{} : make_value(build, *transport, span);
    instruction.type = *transport;
    instruction.span = span;
    instruction.callee = callee;
    instruction.arguments = std::move(arguments);
    const auto result = instruction.result;
    record_discardable_operation(build, span, declaration.discardable);
    append_instruction(build, std::move(instruction));
    return finish_call(build, result, *transport, *result_type, span);
}

} // namespace intermediate
