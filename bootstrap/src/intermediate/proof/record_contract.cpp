#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/record_contract.hpp"
#include "intermediate/native_symbol.hpp"

#include <limits>
#include <charconv>

namespace intermediate::proof {
namespace {
using End=Function::LifetimeEnd::Kind;
using TK=Function::BasicBlock::Terminator::Kind;
using V=intermediate::Value::ID;

bool plain(Type t) { return !t.pointer_depth && !t.reference_access; }
Type object(Type t) { t.pointer_depth=0;t.reference_access=0;t.mutable_pointers=0;return t; }
usize wire(V id) { return id? id.index()+1:0; }
V id(usize number) { return V{static_cast<u32>(number)}; }
std::string suffix(std::string_view name) {
    auto split=name.rfind("::"); return std::string(split==std::string_view::npos?name:name.substr(split+2));
}
}

std::optional<Engine::Json> Engine::record_type_witness(Type type) const {
    const auto* cls=program.find(type.class_type);
    if (!cls || type.pointer_depth>1 || type.reference_access>2 ||
        (type.reference_access && type.pointer_depth!=1) ||
        type.mutable_pointers>1 || (!type.pointer_depth && type.mutable_pointers)) return {};
    auto base=object(type);
    const auto kind=builtin(base);
    Json fields=Json::array();
    u64 bytes=0, alignment=1;
    if (kind!=K::kw_void) {
        const auto size=native_size(base), align=native_alignment(base);
        if (!size || !align || *size<0 || *align<=0) return {};
        bytes=*size;alignment=*align;
    } else if (!plain(type)) return {};
    if (kind==K::none) {
        if (!record(base) || cls->lambda_closure || !cls->template_arguments.empty() || !cls->primary_arguments.empty() ||
            cls->fields.size()>64 || !cls->declaration.index || cls->id.index()>=layouts.size() ||
            !layouts[cls->id.index()] || layouts[cls->id.index()]->field_offsets.size()!=cls->fields.size()) return {};
        u64 end=0;
        for (usize index=0;index<cls->fields.size();++index) {
            const auto& field=cls->fields[index];
            if (field.base || !plain(field.type) || !scalar_contract_domain(builtin(field.type))) return {};
            auto width=native_size(field.type), align=native_alignment(field.type);
            const auto offset=layouts[cls->id.index()]->field_offsets[index];
            if (!width || !align || *width<=0 || *align<=0 || offset<end || offset>bytes ||
                static_cast<u64>(*width)>bytes-offset || offset%*align) return {};
            end=offset+*width;
            fields.push_back(Json::array({std::string(identifiers.find(field.name)),
                static_cast<unsigned>(builtin(field.type)),offset,static_cast<u64>(*width),static_cast<u64>(*align)}));
        }
    } else if (kind!=K::kw_void && (!scalar_contract_domain(kind) || cls->scoped_enum || cls->unscoped_enum)) return {};
    return Json{{"name",NativeMangler(program,identifiers).type(base)},{"builtin",static_cast<unsigned>(kind)},
        {"pointer",type.pointer_depth},{"reference",type.reference_access},{"mutable",type.mutable_pointers},
        {"bytes",bytes},{"alignment",alignment},{"fields",std::move(fields)}};
}

std::optional<std::string> Engine::infer_record_contract(const Function& fn) const {
    if (fn.external || fn.inline_imported || fn.meta_inline || fn.native_extern || fn.c_variadic ||
        !fn.function_abi.empty() || !fn.template_arguments.empty() || !fn.owner_arguments.empty() ||
        fn.parameters.size()>16 || fn.blocks.empty() || fn.blocks.size()>16 || !fn.lifetime_transitions.empty() || !fn.declaration.index) return {};
    if (fn.blocks[fn.blocks.size()-1].terminator.kind!=TK::Return || !plain(fn.return_type)) return {};
    usize instruction_count=fn.lifetime_ends.size()+2*fn.blocks.size();
    for (const auto& block:fn.blocks) instruction_count+=block.instructions.size();
    if (instruction_count>256) return {};
    for (const auto& event:fn.lifetime_ends) if (event.relocation_destination || !event.block || event.block.index()>=fn.blocks.size() ||
        event.before_instruction>fn.blocks[event.block.index()].instructions.size()) return {};
    auto result=record_type_witness(fn.return_type);
    if (!result) return {};
    Json params=Json::array(), ops=Json::array();
    bool has_record=record(fn.return_type);
    const bool receiver=!fn.parameters.empty() && identifiers.find(fn.parameters.front().name)=="this";
    for (const auto& parameter:fn.parameters) {
        const auto type=parameter.type;
        auto witness=record_type_witness(type);
        if (!witness || (type.pointer_depth && !record(object(type)))) return {};
        has_record|=record(object(type));
        params.push_back(std::move(*witness));
    }
    if (!has_record) return {};
    if (receiver) {
        const auto name=suffix(identifiers.find(fn.name));
        const auto* cls=program.find(fn.parameters.front().type.class_type);
        if (!cls || name==suffix(identifiers.find(cls->name)) || name.starts_with("~") || !fn.parameters.front().type.pointer_depth) return {};
    }
    std::map<usize,Type> locals;
    const auto append=[&](std::string_view name,usize reg,Json type,Json object_type,Json operands,usize index,std::string literal) {
        ops.push_back(Json{{"kind",name},{"register",reg},{"type",std::move(type)},{"object",std::move(object_type)},
            {"operands",std::move(operands)},{"index",index},{"literal",std::move(literal)}});
    };
    // By-value record parameter cleanup has a generated forward branch on
    // its local destruction flag. Retain the graph, never silently omit that
    // cleanup. The bounded slice permits register definitions only in the
    // entry block, so they dominate every possible later block.
    for (usize block_index=0;block_index<fn.blocks.size();++block_index) {
        const auto& block=fn.blocks[block_index];
        if (!block.id || block.id.index()!=block_index) return {};
        if (block_index) append("block",0,nullptr,nullptr,Json::array(),block_index+1,"");
        for (usize index=0;index<=block.instructions.size();++index) {
            for (const auto& event:fn.lifetime_ends) {
                if (event.block!=block.id || event.before_instruction!=index) continue;
                if (!event.address || !locals.contains(wire(event.address))) return {};
                std::string_view kind;
                switch (event.kind) {
                case End::Scope:kind="scope";break;
                case End::ConditionalScope:kind="conditional_scope";break;
                case End::CheckDestroy:kind="check_destroy";break;
                case End::DestroyMember:kind="destroy_member";break;
                default:return {};
                }
                append(kind,0,nullptr,nullptr,Json::array({wire(event.address)}),event.member_index,"");
            }
            if (index==block.instructions.size()) break;
            const auto& ins=block.instructions[index];
            if (block_index && ins.result) return {};
            auto type=record_type_witness(ins.type);
            if (!type) return {};
            Json operand_type=nullptr, operands=Json::array();
            for (auto operand:ins.arguments) if (!operand) return {}; else operands.push_back(wire(operand));
            usize arg=0;std::string literal;std::string_view kind;
            switch (ins.kind) {
            case I::Kind::Parameter:kind="parameter";arg=ins.parameter_index;break;
            case I::Kind::Integer:kind="integer";literal=ins.integer;break;
            case I::Kind::Boolean:kind="boolean";arg=ins.boolean;break;
            case I::Kind::ZeroInitialize:kind="zero";break;
            case I::Kind::Load:kind="load";break;
            case I::Kind::Store:kind="store";break;
            case I::Kind::FieldAddress:kind="field";arg=ins.field_index;break;
            case I::Kind::Allocate:
                if (ins.boolean || !ins.result) return {};
                kind="allocate";locals.emplace(wire(ins.result),ins.operand_type);break;
            case I::Kind::Conversion:kind="convert";arg=static_cast<usize>(ins.conversion);break;
            default:return {};
            }
            if (ins.kind==I::Kind::Allocate || ins.kind==I::Kind::FieldAddress || ins.kind==I::Kind::Conversion) {
                auto witness=record_type_witness(ins.operand_type);
                if (!witness) return {};
                operand_type=std::move(*witness);
            }
            append(kind,wire(ins.result),std::move(*type),std::move(operand_type),std::move(operands),arg,std::move(literal));
        }
        const auto& term=block.terminator;
        if (block_index+1==fn.blocks.size()) {
            if (term.kind!=TK::Return) return {};
        } else {
            const auto forward=[&](auto target) {return target && target.index()>block_index && target.index()<fn.blocks.size();};
            if (term.kind==TK::Branch && forward(term.target))
                append("branch",0,nullptr,nullptr,Json::array(),term.target.index()+1,"");
            else if (term.kind==TK::ConditionalBranch && forward(term.target) && forward(term.alternate_target) && term.condition)
                append("conditional_branch",0,nullptr,nullptr,Json::array({wire(term.condition)}),
                    term.target.index()+1,std::to_string(term.alternate_target.index()+1));
            else return {};
        }
    }
    auto encoded=Json{{"name",NativeMangler(program,identifiers).function(fn)},{"readonly",fn.readonly_receiver},
        {"receiver",receiver},{"parameters",std::move(params)},{"result",std::move(*result)},
        {"operations",std::move(ops)},{"return",wire(fn.blocks[fn.blocks.size()-1].terminator.value)}}.dump();
    try { (void)checked_record_program(fn,encoded,fn.span); }
    catch (const Failure&) { return {}; }
    return encoded;
}

Function Engine::checked_record_program(const Function& fn,const std::string& encoded,SourceSpan span) const {
    const auto invalid=[&]() { fail(span,"inferred CBI record contract does not match the call signature or checked layout"); };
    auto decoded=decode_record_contract(encoded);
    if (!decoded || !fn.function_abi.empty() || fn.native_extern || fn.c_variadic || fn.inline_imported ||
        !fn.template_arguments.empty() || !fn.owner_arguments.empty() || primitives.contains(fn.id.index()) ||
        !plain(fn.return_type)) invalid();
    const auto& c=*decoded;
    const bool receiver=!fn.parameters.empty() && identifiers.find(fn.parameters.front().name)=="this";
    if (c["name"]!=NativeMangler(program,identifiers).function(fn) || c["receiver"]!=receiver ||
        c["readonly"]!=fn.readonly_receiver || c["parameters"].size()!=fn.parameters.size()) invalid();
    const auto match=[&](Type type,const Json& witness) {
        auto actual=record_type_witness(type);return actual && *actual==witness;
    };
    if (!match(fn.return_type,c["result"])) invalid();
    if (receiver) {
        auto name=suffix(identifiers.find(fn.name));
        const auto* cls=program.find(fn.parameters.front().type.class_type);
        if (!cls || name==suffix(identifiers.find(cls->name)) || name.starts_with("~")) invalid();
    }
    std::map<std::string,Type> known;
    const auto remember=[&](Type type,const Json& witness) {
        auto [it,ok]=known.emplace(witness.dump(),type);
        if (!ok && it->second!=type) invalid();
    };
    remember(fn.return_type,c["result"]);
    bool has_record=record(fn.return_type);
    for (usize i=0;i<fn.parameters.size();++i) {
        auto type=fn.parameters[i].type;
        if (!match(type,c["parameters"][i]) || (type.pointer_depth && !record(object(type)))) invalid();
        has_record|=record(object(type));
        remember(type,c["parameters"][i]);
    }
    if (!has_record) invalid();
    const auto resolve=[&](const Json& witness)->Type {
        if (auto at=known.find(witness.dump());at!=known.end()) return at->second;
        if (!witness.is_object()) invalid();
        const auto p=witness["pointer"].get<u64>(),r=witness["reference"].get<u64>(),m=witness["mutable"].get<u64>();
        if (p>1 || r>2 || m>1) invalid();
        Type result;
        for (const auto& cls:program.classes) {
            if (!cls.id || witness["name"]!=NativeMangler(program,identifiers).type(Type{cls.id})) continue;
            const Type candidate{cls.id,static_cast<u32>(p),static_cast<u08>(r),m};
            if (!match(candidate,witness)) continue;
            if (result.class_type && result!=candidate) invalid();
            result=candidate;
        }
        if (!result.class_type) invalid();
        remember(result,witness);
        return result;
    };
    Function replay=fn;
    replay.external=false;replay.blocks={};replay.lifetime_ends.clear();replay.lifetime_transitions.clear();replay.span=span;
    Function::BasicBlock block;block.id=Function::BasicBlock::ID{1};
    struct Slot {Type type;bool writable{},local{};};
    std::map<usize,Slot> slots;
    const auto slot=[&](usize number)->Slot {
        if (auto at=slots.find(number);at!=slots.end()) return at->second;
        invalid();return {};
    };
    const auto scalar_value=[&](Type type) {return plain(type) && scalar_contract_domain(builtin(type)).has_value();};
    try {
        for (const auto& op:c["operations"]) {
            const auto name=op["kind"].get<std::string>();
            const auto reg=op["register"].get<u64>(),index=op["index"].get<u64>();
            if (reg>65536 || index>65536 || (reg && slots.contains(reg))) invalid();
            std::vector<V> operands;std::vector<Slot> types;
            for (const auto& operand:op["operands"]) {
                const auto n=operand.get<u64>();
                if (!n || n>65536) invalid();
                types.push_back(slot(n));operands.push_back(id(n));
            }
            const auto literal=op["literal"].get<std::string>();
            if (name!="integer" && name!="conditional_branch" && !literal.empty()) invalid();
            if (name=="block") {
                if (reg || !op["type"].is_null() || !op["object"].is_null() || !types.empty() ||
                    index!=block.id.index()+2 || index>16 || block.terminator.kind==TK::None) invalid();
                replay.blocks.push_back(std::move(block));
                block=Function::BasicBlock{};block.id=Function::BasicBlock::ID{static_cast<u32>(index)};
                continue;
            }
            if (block.terminator.kind!=TK::None || (block.id.index()!=0 && reg)) invalid();
            if (name=="branch" || name=="conditional_branch") {
                if (reg || !op["type"].is_null() || !op["object"].is_null() ||
                    index<=block.id.index()+1 || index>16) invalid();
                auto& term=block.terminator;
                term.kind=TK::Branch;term.target=Function::BasicBlock::ID{static_cast<u32>(index)};term.span=span;
                if (name=="conditional_branch") {
                    u64 alternate=0;auto [end,ec]=std::from_chars(literal.data(),literal.data()+literal.size(),alternate);
                    if (ec!=std::errc{} || end!=literal.data()+literal.size() || alternate<=block.id.index()+1 ||
                        alternate>16 || types.size()!=1 || !plain(types[0].type) || builtin(types[0].type)!=K::kw_bool) invalid();
                    term.kind=TK::ConditionalBranch;term.condition=operands[0];
                    term.alternate_target=Function::BasicBlock::ID{static_cast<u32>(alternate)};
                } else if (!types.empty()) invalid();
                continue;
            }
            if (name=="scope" || name=="conditional_scope" || name=="check_destroy" || name=="destroy_member") {
                if (reg || !op["type"].is_null() || !op["object"].is_null() || types.size()!=1 || !types.front().local) invalid();
                const auto base=object(types.front().type);
                auto kind=End::Scope;
                if (name=="conditional_scope") { if (!scalar_value(base)) invalid();kind=End::ConditionalScope; }
                if (name=="check_destroy") kind=End::CheckDestroy;
                if (name=="destroy_member") {
                    const auto* cls=program.find(base.class_type);
                    if (!record(base) || !cls || index>=cls->fields.size()) invalid();
                    kind=End::DestroyMember;
                } else if (index) invalid();
                replay.lifetime_ends.push_back({block.id,block.instructions.size(),operands[0],span,kind,static_cast<usize>(index)});
                continue;
            }
            I ins;ins.result=id(reg);ins.type=resolve(op["type"]);ins.span=span;ins.arguments=operands;
            Slot out{ins.type,false,false};
            const bool type_operand=name=="allocate" || name=="field" || name=="convert";
            if (type_operand) ins.operand_type=resolve(op["object"]);else if (!op["object"].is_null()) invalid();
            if (name=="parameter") {
                if (!reg || !types.empty() || index>=fn.parameters.size() || ins.type!=fn.parameters[index].type) invalid();
                ins.kind=I::Kind::Parameter;ins.parameter_index=index;
                out.writable=ins.type.pointer_depth && ((receiver && index==0)?!fn.readonly_receiver:
                    ins.type.reference_access==2 || (!ins.type.reference_access && ins.type.mutable_pointee()));
            } else if (name=="integer" || name=="boolean" || name=="zero") {
                if (!reg || !types.empty() || !scalar_value(ins.type) || (name=="boolean"?(builtin(ins.type)!=K::kw_bool || index>1):index!=0)) invalid();
                ins.kind=name=="integer"?I::Kind::Integer:name=="boolean"?I::Kind::Boolean:I::Kind::ZeroInitialize;
                ins.integer=literal;ins.boolean=index!=0;
            } else if (name=="allocate") {
                if (!reg || index || !types.empty() || ins.type.pointer_depth!=1 || ins.type.reference_access ||
                    object(ins.type)!=ins.operand_type || (!scalar_value(ins.operand_type) && !record(ins.operand_type))) invalid();
                ins.kind=I::Kind::Allocate;out.local=true;out.writable=true;
            } else if (name=="field") {
                const auto* cls=program.find(ins.operand_type.class_type);
                if (!reg || types.size()!=1 || types[0].type.pointer_depth!=1 || object(types[0].type)!=ins.operand_type ||
                    !record(ins.operand_type) || !cls || index>=cls->fields.size() || ins.type.pointer_depth!=1 ||
                    object(ins.type)!=cls->fields[index].type) invalid();
                ins.kind=I::Kind::FieldAddress;ins.field_index=index;out.writable=types[0].writable;
            } else if (name=="load") {
                if (!reg || index || types.size()!=1 || types[0].type.pointer_depth!=1 || object(types[0].type)!=ins.type ||
                    (!scalar_value(ins.type) && !record(ins.type))) invalid();
                ins.kind=I::Kind::Load;
            } else if (name=="store") {
                if (reg || index || types.size()!=2 || types[0].type.pointer_depth!=1 || !types[0].writable ||
                    object(types[0].type)!=ins.type || types[1].type!=ins.type || (!scalar_value(ins.type) && !record(ins.type))) invalid();
                ins.kind=I::Kind::Store;
            } else if (name=="convert") {
                if (!reg || types.size()!=1 || types[0].type!=ins.operand_type || !scalar_value(ins.type) ||
                    !scalar_value(ins.operand_type) || index>static_cast<u64>(I::ConversionKind::Explicit)) invalid();
                ins.kind=I::Kind::Conversion;ins.conversion=static_cast<I::ConversionKind>(index);
            } else invalid();
            if (reg) slots.emplace(reg,out);
            block.instructions.push_back(std::move(ins));
        }
        const auto ret=c["return"].get<u64>();
        if (block.terminator.kind!=TK::None || ret>65536 || (ret ? slot(ret).type!=fn.return_type : builtin(fn.return_type)!=K::kw_void)) invalid();
        block.terminator.kind=TK::Return;block.terminator.value=id(ret);block.terminator.span=span;
    } catch (const nlohmann::json::exception&) {invalid();}
    replay.blocks.push_back(std::move(block));
    for (const auto& candidate:replay.blocks) {
        const auto& term=candidate.terminator;
        if ((term.kind==TK::Branch || term.kind==TK::ConditionalBranch) &&
            (!term.target || term.target.index()>=replay.blocks.size())) invalid();
        if (term.kind==TK::ConditionalBranch && (!term.alternate_target || term.alternate_target.index()>=replay.blocks.size())) invalid();
    }
    return replay;
}

std::vector<Outcome> Engine::imported_record_call(const Function& fn,const std::string& encoded,State state,
    const std::vector<Value>& args,Id caller_frame,SourceSpan span) {
    if (args.size()!=fn.parameters.size()) fail(span,"inferred CBI record contract parameter count does not match the call");
    auto replay=checked_record_program(fn,encoded,span);
    guard_native_stack(span);
    auto paths=invoke(replay,std::move(state),args,caller_frame,span);
    for (auto& path:paths) path.state().effects.push_back("apply inferred CBI record transition for "+std::string(identifiers.find(fn.name)));
    return paths;
}
} // namespace intermediate::proof
