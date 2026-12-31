#pragma once
#include "intermediate/program.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/source_registration.hpp"

namespace intermediate {
// No initializer expression or constructor is duplicated or reordered.
// This first projection is deliberately limited to trivial default storage.
inline bool source_global_projection_eligible(const Program& program,const frontend::ast::ast_context& context,
    const frontend::SourceFileTable& sources,usize slot,bool imported) {
    if (slot>=context.globals.size() || slot>=program.globals.size()) return false;
    const auto& global=context.globals[slot];
    const auto& variable=context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
    if (!sources.contains(global.declaration.span.file)) return false;
    const auto& file=sources.get(global.declaration.span.file);
    if (global.exported || global.external || global.owner || !global.foreign_abi.empty() ||
        file.interface_only || file.foreign_source || file.private_generated_source || file.library_dynamic ||
        frontend::symbol_context(file,global.declaration.span.offset) || file.imported_library_source!=imported ||
        file.library_owner.empty()==imported || !variable.type || variable.initializer.kind ||
        variable.has_constructor_initializer || !variable.constructor_arguments.empty() || variable.constructor_dispatch.kind ||
        variable.shared) return false;
    const auto type=program.globals[slot];const auto* cls=program.find(type.class_type);
    if (!cls || type.reference_access) return false;
    // A same-thread TLS pointer starts as a real null pointer. Later
    // writes to it carry the actual owner graph in the consumer State;
    // no independent live graph is synthesized by this projection.
    if (type.pointer_depth) return type.pointer_depth==1 && !cls->function_signature &&
        (variable.thread_local_storage || cls->incomplete);
    using K=frontend::Token::Kind;
    switch (cls->builtin_type) {
    case K::kw_bool:case K::kw_i08:case K::kw_u08:case K::kw_i16:case K::kw_u16:
    case K::kw_i32:case K::kw_u32:case K::kw_i64:case K::kw_u64:case K::kw_usize:case K::kw_ptrdiff:
    case K::kw_char:case K::kw_wchar:case K::kw_dchar:return true;
    default:return false;
    }
}
}
