#pragma once
#include "intermediate/program.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/source_registration.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace intermediate {
// A public ordinary record declaration is only a projection candidate here.
// Its actual resolved layout, initializer and constructor IR are checked
// after lowering, before a native storage symbol can be omitted.
inline bool source_global_record_candidate(const Program& program,const frontend::ast::ast_context& context,
    usize slot) {
    if (slot>=context.globals.size() || slot>=program.globals.size()) return false;
    const auto& global=context.globals[slot];
    const auto& variable=context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
    if (!global.exported || !variable.type || variable.thread_local_storage || variable.shared ||
        variable.initializer.kind || !variable.has_constructor_initializer || variable.constructor_dispatch.kind ||
        context.types.get(variable.type).kind!=frontend::ast::TypeKind::Dependent) return false;
    const auto& syntax=context.type_syntax.get(context.types.dependent(variable.type).syntax);
    return syntax.qualifier==frontend::Token::Kind::kw_const && !syntax.pointer_depth &&
        !program.globals[slot].pointer_depth && !program.globals[slot].reference_access;
}

// No initializer expression or constructor is duplicated or reordered.
// Only private default storage and a checked public immutable record
// initializer slice may be source-only.
inline bool source_global_projection_eligible(const Program& program,const frontend::ast::ast_context& context,
    const frontend::SourceFileTable& sources,usize slot,bool imported) {
    if (slot>=context.globals.size() || slot>=program.globals.size()) return false;
    const auto& global=context.globals[slot];
    const auto& variable=context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
    if (!sources.contains(global.declaration.span.file)) return false;
    const auto& file=sources.get(global.declaration.span.file);
    if (global.external || global.owner || !global.foreign_abi.empty() ||
        file.interface_only || file.foreign_source || file.private_generated_source || file.library_dynamic ||
        frontend::symbol_context(file,global.declaration.span.offset) || file.imported_library_source!=imported ||
        file.library_owner.empty()==imported || !variable.type) return false;
    if (source_global_record_candidate(program,context,slot)) return true;
    if (global.exported || variable.initializer.kind ||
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

// Prove the omitted runtime initializer cannot observe or modify anything
// except its one fresh scalar-only record and local scalar temporaries.
// The verifier separately checks the actual construction and value state;
// this classifier establishes only nonobservability of relocating it.
inline bool source_global_record_initializer(const Program& program,usize slot) {
    using K=frontend::Token::Kind;
    using I=Function::Instruction;
    using T=Function::BasicBlock::Terminator;
    const auto* trace_value=std::getenv("CRUCIBLE_SOURCE_GLOBAL_TRACE");
    const bool trace=trace_value && *trace_value;
    const auto reject=[&](int line) {
        if (trace) std::fprintf(stderr,"SOURCE_GLOBAL_TRACE slot=%zu line=%d\n",slot,line);
        return false;
    };
    if (slot>=program.globals.size()) return reject(__LINE__);
    const auto object=program.globals[slot];
    const auto* cls=program.find(object.class_type);
    const auto scalar=[&](Type type) {
        if (type.pointer_depth || type.reference_access) return false;
        const auto* base=program.find(type.class_type);
        if (!base) return false;
        switch(base->builtin_type) {
        case K::kw_bool:case K::kw_i08:case K::kw_u08:case K::kw_i16:case K::kw_u16:
        case K::kw_i32:case K::kw_u32:case K::kw_i64:case K::kw_u64:case K::kw_usize:case K::kw_ptrdiff:
        case K::kw_char:case K::kw_wchar:case K::kw_dchar:return true;
        default:return false;
        }
    };
    if (!cls || object.pointer_depth || object.reference_access || cls->incomplete || cls->builtin_type!=K::none ||
        cls->function_signature || cls->result_type || cls->untagged_union || cls->array_count ||
        cls->lambda_closure || !cls->virtual_slots.empty() || cls->fields.empty() ||
        !std::all_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field){return !field.base && scalar(field.type);}))
        return reject(__LINE__);
    const auto own_receiver=[&](Type type) {
        return type.class_type==object.class_type && type.pointer_depth==1 && type.reference_access!=3;
    };
    const auto pure_constructor=[&](const Function& fn) {
        const auto* result=program.find(fn.return_type.class_type);
        if (trace) std::fprintf(stderr,"SOURCE_GLOBAL_TRACE slot=%zu ctor=%zu external=%d ABI=%s symbol=%s params=%zu blocks=%zu lifetime_transitions=%zu\n",
            slot,fn.id?fn.id.index():0,fn.external,fn.function_abi.c_str(),fn.native_symbol.c_str(),fn.parameters.size(),fn.blocks.size(),fn.lifetime_transitions.size());
        if (fn.external || fn.native_extern || fn.abstract_contract || !fn.native_symbol.empty() ||
            !fn.function_abi.empty() || !result || result->builtin_type!=K::kw_void ||
            fn.return_type.pointer_depth || fn.return_type.reference_access || fn.parameters.empty() ||
            !own_receiver(fn.parameters[0].type) || fn.blocks.empty() || !fn.lifetime_transitions.empty() ||
            !std::all_of(fn.parameters.begin()+1,fn.parameters.end(),[&](const auto& p){return scalar(p.type);})) return reject(__LINE__);
        // A relocation endpoint can carry an actual destination SSA
        // operand even where no value-producing runtime instruction does.
        // This pure constructor slice may not transfer such a lifetime.
        for (const auto& event:fn.lifetime_ends) if (event.relocation_destination) return reject(__LINE__);
        std::map<usize,Type> values;
        std::set<usize> pointer_slots,seen;
        auto current=fn.blocks.front().id;
        while (current && current.index()<fn.blocks.size() && seen.insert(current.index()).second) {
            const auto& block=fn.blocks.at(current.index());
            for (const auto& ins:block.instructions) {
                if (trace) std::fprintf(stderr,"SOURCE_GLOBAL_TRACE ctor block=%zu kind=%u type=%zu depth=%u result=%zu args=%zu\n",
                    current.index(),static_cast<unsigned>(ins.kind),ins.type.class_type?ins.type.class_type.index():0,
                    ins.type.pointer_depth,ins.result?ins.result.index():0,ins.arguments.size());
                for (auto arg:ins.arguments) if (!arg || !values.contains(arg.index())) return reject(__LINE__);
                switch(ins.kind) {
                case I::Kind::Parameter:
                    if (ins.parameter_index>=fn.parameters.size() ||
                        !(scalar(ins.type) || (ins.parameter_index==0 && own_receiver(ins.type)))) return reject(__LINE__);
                    break;
                case I::Kind::Allocate:
                    if (ins.boolean || !(scalar(ins.operand_type) || own_receiver(ins.operand_type))) return reject(__LINE__);
                    if (own_receiver(ins.operand_type)) pointer_slots.insert(ins.result.index());
                    break;
                case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
                    if (!scalar(ins.type)) return reject(__LINE__);
                    break;
                case I::Kind::Load:
                    if (!(scalar(ins.type) || (own_receiver(ins.type) && ins.arguments.size()==1 &&
                          pointer_slots.contains(ins.arguments.front().index())))) return reject(__LINE__);
                    break;
                case I::Kind::Store:
                    if (!(scalar(ins.type) || (own_receiver(ins.type) && ins.arguments.size()==2 &&
                          pointer_slots.contains(ins.arguments.front().index())))) return reject(__LINE__);
                    break;
                case I::Kind::FieldAddress:
                    if (ins.operand_type.class_type!=object.class_type || ins.operand_type.pointer_depth ||
                        ins.field_index>=cls->fields.size() || ins.arguments.size()!=1 ||
                        !own_receiver(values.at(ins.arguments.front().index()))) return reject(__LINE__);
                    break;
                case I::Kind::Conversion:
                    if (ins.arguments.size()!=1) return reject(__LINE__);
                    if (!(scalar(ins.type) && scalar(values.at(ins.arguments.front().index()))) &&
                        !(own_receiver(ins.type) && own_receiver(values.at(ins.arguments.front().index())))) return reject(__LINE__);
                    break;
                default:return reject(__LINE__);
                }
                if (ins.result) values.emplace(ins.result.index(),ins.type);
            }
            if (block.terminator.kind==T::Kind::Return)
                return (!block.terminator.value && seen.size()==fn.blocks.size()) || reject(__LINE__);
            if (block.terminator.kind!=T::Kind::Branch) return reject(__LINE__);
            current=block.terminator.target;
        }
        return reject(__LINE__);
    };
    const auto found=program.source_global_initializers.find(slot);
    if (found==program.source_global_initializers.end()) return reject(__LINE__);
    const auto& range=found->second;
    const auto* startup=program.find(range.function);
    if (trace) std::fprintf(stderr,"SOURCE_GLOBAL_TRACE slot=%zu startup=%zu block=%zu begin=%zu end=%zu\n",
        slot,range.function?range.function.index():0,range.block?range.block.index():0,range.begin,range.end);
    if (!startup || !range.block || range.block.index()>=startup->blocks.size()) return reject(__LINE__);
    const auto& block=startup->blocks.at(range.block.index());
    if (range.begin>=range.end || range.end>block.instructions.size()) return reject(__LINE__);
    std::map<usize,Type> values;
    std::set<usize> receiver_aliases;
    unsigned designations=0,constructors=0;
    for (usize index=range.begin;index<range.end;++index) {
        const auto& ins=block.instructions[index];
        if (trace) std::fprintf(stderr,"SOURCE_GLOBAL_TRACE startup ins=%zu kind=%u type=%zu depth=%u result=%zu args=%zu\n",
            index,static_cast<unsigned>(ins.kind),ins.type.class_type?ins.type.class_type.index():0,
            ins.type.pointer_depth,ins.result?ins.result.index():0,ins.arguments.size());
        for (auto arg:ins.arguments) if (!arg || !values.contains(arg.index())) return reject(__LINE__);
        switch(ins.kind) {
        case I::Kind::GlobalAddress:
            if (++designations!=1 || !ins.boolean || ins.operation!=K::kw_const ||
                ins.field_index!=slot || !ins.result || !own_receiver(ins.type)) return reject(__LINE__);
            receiver_aliases.insert(ins.result.index());
            break;
        case I::Kind::Allocate:
            if (ins.boolean || !scalar(ins.operand_type)) return reject(__LINE__);
            break;
        case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
        case I::Kind::Load:case I::Kind::Store:
            if (!scalar(ins.type)) return reject(__LINE__);
            for (auto arg:ins.arguments) if (receiver_aliases.contains(arg.index())) return reject(__LINE__);
            break;
        case I::Kind::Conversion:
            if (ins.arguments.size()!=1) return reject(__LINE__);
            if (receiver_aliases.contains(ins.arguments.front().index()) && own_receiver(ins.type))
                receiver_aliases.insert(ins.result.index());
            else if (!scalar(ins.type) || !scalar(values.at(ins.arguments.front().index()))) return reject(__LINE__);
            break;
        case I::Kind::Call: {
            const auto* constructor=program.find(ins.callee);
            if (++constructors!=1 || ins.result || !constructor || ins.arguments.empty() ||
                !receiver_aliases.contains(ins.arguments.front().index()) || !pure_constructor(*constructor)) return reject(__LINE__);
            for (usize n=1;n<ins.arguments.size();++n) if (!scalar(values.at(ins.arguments[n].index()))) return reject(__LINE__);
            break;
        }
        default:return reject(__LINE__);
        }
        if (ins.result) values.emplace(ins.result.index(),ins.type);
    }
    if (designations!=1 || constructors!=1) return reject(__LINE__);
    // Semantic relocation endpoints also consume actual destinations.
    // Do not elide a declaration slice that establishes one of these
    // operands, or that itself contains a relocation lifetime transition.
    for (const auto& event:startup->lifetime_ends)
        if (event.relocation_destination &&
            (values.contains(event.relocation_destination.index()) ||
             (event.block==range.block && event.before_instruction>=range.begin &&
              event.before_instruction<=range.end))) return reject(__LINE__);
    // No result/address/local from this slice may survive in another
    // initializer, branch or runtime cleanup, even if its value is immutable.
    for (const auto& other:startup->blocks) {
        if ((other.terminator.value && values.contains(other.terminator.value.index())) ||
            (other.terminator.condition && values.contains(other.terminator.condition.index()))) return reject(__LINE__);
        for (usize index=0;index<other.instructions.size();++index) {
            if (other.id==range.block && index>=range.begin && index<range.end) continue;
            for (auto arg:other.instructions[index].arguments)
                if (arg && values.contains(arg.index())) return reject(__LINE__);
        }
    }
    return true;
}
}
