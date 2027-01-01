#include "intermediate/type_resolution.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include "frontend/source_registration.hpp"
#include "frontend/source.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace intermediate {

core::Result<Type> ast_lowerer::materialize_type(const CanonicalType& type, SourceSpan use_span) {
    if (!type.class_type) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span,
                                           "template type argument has no registered class identity"});
    }
    return Type{type.class_type, type.pointer_depth, type.reference_access, type.mutable_pointers};
}

core::Result<usize> ast_lowerer::size_of_type(Type type, SourceSpan use_span) const {
    if (type.pointer_depth > 0) {
        return program.target_layout.pointer_size;
    }

    if (initializer_list_element(type).class_type) return 2 * program.target_layout.pointer_size;
    switch (builtin_kind(type)) {
    case frontend::Token::Kind::kw_bool:
    case frontend::Token::Kind::kw_i08:
    case frontend::Token::Kind::kw_u08:
    case frontend::Token::Kind::kw_char:
        return 1;
    case frontend::Token::Kind::kw_i16:
    case frontend::Token::Kind::kw_u16:
    case frontend::Token::Kind::kw_wchar:
        return 2;
    case frontend::Token::Kind::kw_i32:
    case frontend::Token::Kind::kw_u32:
    case frontend::Token::Kind::kw_f32:
    case frontend::Token::Kind::kw_dchar:
        return 4;
    case frontend::Token::Kind::kw_i64:
    case frontend::Token::Kind::kw_u64:
    case frontend::Token::Kind::kw_f64:
        return 8;
    case frontend::Token::Kind::kw_i128:
    case frontend::Token::Kind::kw_u128:
        return 16;
    case frontend::Token::Kind::kw_ptrdiff:
    case frontend::Token::Kind::kw_usize:
        return program.target_layout.pointer_size;
    default:
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, use_span,
                                           "sizeof is not implemented for this type"});
    }
}

core::Result<usize> ast_lowerer::alignment_of_type(Type type, SourceSpan use_span) const {
    if (type.pointer_depth > 0) {
        return program.target_layout.pointer_alignment;
    }
    if (initializer_list_element(type).class_type) return program.target_layout.pointer_alignment;

    switch (builtin_kind(type)) {
    case frontend::Token::Kind::kw_bool:
    case frontend::Token::Kind::kw_i08:
    case frontend::Token::Kind::kw_u08:
    case frontend::Token::Kind::kw_char:
        return alignof(u08);
    case frontend::Token::Kind::kw_i16:
    case frontend::Token::Kind::kw_u16:
    case frontend::Token::Kind::kw_wchar:
        return alignof(u16);
    case frontend::Token::Kind::kw_i32:
    case frontend::Token::Kind::kw_u32:
    case frontend::Token::Kind::kw_f32:
    case frontend::Token::Kind::kw_dchar:
        return alignof(u32);
    case frontend::Token::Kind::kw_i64:
    case frontend::Token::Kind::kw_u64:
    case frontend::Token::Kind::kw_f64:
        return alignof(u64);
    case frontend::Token::Kind::kw_ptrdiff:
    case frontend::Token::Kind::kw_usize:
        return program.target_layout.pointer_alignment;
    case frontend::Token::Kind::kw_i128:
    case frontend::Token::Kind::kw_u128:
        return program.target_layout.integer128_alignment;
    default:
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, use_span,
                                           "alignof is not implemented for this type"});
    }
}

CanonicalType ast_lowerer::canonical_type(Type type) const {
    return CanonicalType{type.class_type, type.pointer_depth, type.reference_access, type.mutable_pointers};
}

Value::ID ast_lowerer::make_value(FunctionBuild& build, Type type, SourceSpan) {
    if (build.next_value == 0) {
        throw std::overflow_error("IR value storage exhausted");
    }

    const Value::ID value{build.next_value++};
    build.value_types.emplace(value, std::move(type));
    return value;
}

SourceSpan ast_lowerer::type_definition(Type type) const {
    const auto* cls = program.find(type.class_type);
    if (!cls || !cls->span.file || cls->result_type) return {};
    auto name = sources.declaration_name(cls->span, cls->name, core::SemanticKind::class_name);
    if (!name.file) name = sources.declaration_name(cls->span, cls->name, core::SemanticKind::enum_name);
    return name;
}
void ast_lowerer::describe_local(LocalBinding& binding, SourceSpan span, core::SemanticKind kind) {
    binding.declaration = sources.declaration_name(span, binding.name, kind);
    sources.mark_declared_type(binding.declaration, type_definition(binding.type));
}

void ast_lowerer::debug_binding(FunctionBuild& build, const LocalBinding& binding, usize parameter, Function::ID direct_constructor, bool generated_construction) {
    if (build.debug_scope_stack.empty() || build.debug_scope_stack.back().second != build.scopes.size() ||
        !build.meta_expansion_path.empty() || !build.associated_scopes.empty() ||
        binding.relocated || binding.type.pointer_depth>64 || binding.type.reference_access ||
        !binding.address || !binding.declaration.file || !binding.declaration.length) return;
    auto debug_type = binding.type;
    if (binding.borrowed) {
        // A declared reference names its actual SSA pointer from the successful
        // binding expression (including result dispatch), not a new local copy.
        if (parameter || direct_constructor || generated_construction || !program.state_proofs) return;
        const auto found = build.value_types.find(binding.address);
        if (found==build.value_types.end()) return;
        debug_type=found->second;
        if (!debug_type.pointer_depth || debug_type.pointer_depth>64 ||
            (debug_type.reference_access!=1 && debug_type.reference_access!=2)) return;
        auto designated=debug_type;
        designated.reference_access=0;
        designated.remove_pointers();
        if (designated!=binding.type) return;
    }
    using K = frontend::Token::Kind;
    if (!debug_type.pointer_depth) switch (builtin_kind(binding.type)) {
        case K::kw_bool: case K::kw_i08: case K::kw_i16: case K::kw_i32: case K::kw_i64:
        case K::kw_u08: case K::kw_u16: case K::kw_u32: case K::kw_u64:
        case K::kw_f32: case K::kw_f64: case K::kw_ptrdiff: case K::kw_usize: break;
        default: {
            // Only a successful direct source construction may describe a class
            // local. Inferred/relocated/dispatch storage is not a debug receipt.
            const auto* cls = program.find(binding.type.class_type);
            // The class layout may be completed only after this body is
            // lowered. Validate the final class definition in the backend.
            if ((!direct_constructor && !generated_construction) || parameter || !program.state_proofs || !cls || cls->builtin_type != K::none) return;
            break;
        }
    }
    const auto name = sources.identifier_table().find(binding.name);
    if (name.empty() || name.front() == '$') return;
    auto& bindings = build.function.debug_bindings;
    bindings.push_back({binding.name, debug_type, binding.address, binding.declaration,
        build.debug_scope_stack.back().first, bindings.size(), parameter,
        build.function.blocks.at(build.current_block.index()).instructions.size(), std::nullopt, false,
        build.current_block, {}, direct_constructor, generated_construction});
}

void ast_lowerer::exclude_debug_binding(FunctionBuild& build, Value::ID address, bool nonconsuming_reference) {
    for (auto& binding : build.function.debug_bindings) {
        if (binding.address != address) continue;
        if (binding.direct_constructor || binding.generated_construction || binding.type.reference_access) {
            if (nonconsuming_reference) continue;
            // Explicit relinquishment ends the old debugger location, never
            // retroactively hides the successfully constructed object.
            const auto position = build.function.blocks.at(build.current_block.index()).instructions.size();
            binding.ends.push_back({build.current_block, position});
        } else binding.excluded = true;
    }
}

core::Result<Value::ID> ast_lowerer::allocate_local(FunctionBuild& build, IdentifierTable::Symbol name, Type type,
                                                    Value::ID initial_value, SourceSpan span) {
    auto copied = copy_for_value(build, initial_value, span);
    if (!copied) return std::unexpected(copied.error());
    initial_value = *copied;
    if (auto found = build.construction_storage.find(initial_value); found != build.construction_storage.end()) {
        const auto address = found->second;
        build.construction_storage.erase(found);
        build.scopes.back().push_back(LocalBinding{name, {}, address, type});
        describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
        initialize_destruction_flag(build, build.scopes.back().back(), span);
        return address;
    }
    if (type.pointer_depth == std::numeric_limits<u32>::max()) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "local pointer depth exceeds the representable range"});
    }

    Type address_type = type;
    ++address_type.pointer_depth;
    const Value::ID address = make_value(build, address_type, span);
    Function::Instruction allocation{};
    allocation.kind = Function::Instruction::Kind::Allocate;
    allocation.result = address;
    allocation.type = address_type;
    allocation.operand_type = type;
    allocation.span = span;
    append_instruction(build, std::move(allocation));

    Function::Instruction store{};
    store.kind = Function::Instruction::Kind::Store;
    store.type = type;
    store.arguments = {address, initial_value};
    store.span = span;
    append_instruction(build, std::move(store));

    build.scopes.back().push_back(LocalBinding{name, initial_value, address, type});
    describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
    initialize_destruction_flag(build, build.scopes.back().back(), span);
    return address;
}

} // namespace intermediate
