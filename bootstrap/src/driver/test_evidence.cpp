#include "driver/test_evidence.hpp"
#include "driver/test_runner.hpp"
#include "intermediate/native_symbol.hpp"
#include <llvm/Support/SHA256.h>
#include <llvm/ADT/StringRef.h>
#include <algorithm>
#include <functional>
#include <limits>
#include <unordered_set>

namespace driver {
namespace {
using namespace intermediate;
using K=frontend::Token::Kind;
using I=Function::Instruction;
using Term=Function::BasicBlock::Terminator;

void add(std::string& bytes,std::string_view value) {
    const auto size=static_cast<u64>(value.size());
    for (unsigned i=0;i<8;++i) bytes.push_back(static_cast<char>((size>>(i*8))&255));
    bytes.append(value);
}
template<class N>
void number(std::string& bytes,N value) { add(bytes,std::to_string(static_cast<u64>(value))); }
template<class T>
u64 wire(identifier<T> value) { return value?value.index()+1:0; }
std::string digest(std::string_view value) {
    llvm::SHA256 hash;hash.update(llvm::StringRef(value.data(),value.size()));
    const auto bytes=hash.final();std::string out;
    static constexpr char hex[]="0123456789abcdef";
    for (auto byte:bytes) {out.push_back(hex[byte>>4]);out.push_back(hex[byte&15]);}
    return out;
}
bool digest_valid(std::string_view value) {
    return value.size()==64 && std::all_of(value.begin(),value.end(),[](char c) {
        return (c>='0'&&c<='9')||(c>='a'&&c<='f');
    });
}
// Legacy runner only discovers standalone free functions. Harness-aware
// registrations must supply an explicit independence bit, default false.
template<class T>
bool standalone(const T& t) {
    if constexpr (requires { t.independently_reusable; }) return t.independently_reusable;
    return true;
}
bool integer_scalar(const Program& program,Type type) {
    if (type.pointer_depth || type.reference_access) return false;
    const auto* cls=program.find(type.class_type);
    if (!cls || cls->scoped_enum || cls->unscoped_enum) return false;
    switch (cls->builtin_type) {
    case K::kw_bool:case K::kw_i08:case K::kw_u08:case K::kw_i16:case K::kw_u16:
    case K::kw_i32:case K::kw_u32:case K::kw_i64:case K::kw_u64:case K::kw_i128:case K::kw_u128:
    case K::kw_usize:case K::kw_ptrdiff:case K::kw_char:case K::kw_wchar:case K::kw_dchar:case K::kw_void:
        return true;
    default:return false;
    }
}

class EvidenceBuilder {
    const Program& p;
    const IdentifierTable& ids;
    const frontend::SourceFileTable& sources;
    NativeMangler m;
    std::map<std::string,std::string> records, types, display;
    std::unordered_set<usize> visited, active, typed;
    std::string reason;
    std::size_t charge{}, call_depth{}, type_depth{};
    bool oversized{};
public:
    EvidenceBuilder(const Program& p,const IdentifierTable& ids,const frontend::SourceFileTable& sources)
        :p(p),ids(ids),sources(sources),m(p,ids) {}
    void disallow(std::string why) { if (reason.empty()) reason=std::move(why); }
    std::string function_key(const Function& fn) const {
        std::string key=m.function(fn);
        add(key,fn.native_symbol);
        if (fn.span.file) add(key,frontend::source_path_to_utf8(sources.get(fn.span.file).canonical_path));
        return key;
    }
    void type(std::string& output,Type t) {
        if (!t.class_type) {add(output,"<none>");return;}
        const auto* cls=p.find(t.class_type);
        if (!cls) {disallow("unresolved semantic type");add(output,"<unresolved>");return;}
        add(output,m.type(t));number(output,t.pointer_depth);number(output,t.reference_access);number(output,t.mutable_pointers);
        if (!typed.insert(cls->id.index()).second) return;
        if (++type_depth>128 || typed.size()>4096) {oversized=true;disallow("type dependency budget exhausted");--type_depth;return;}
        struct PopType { std::size_t& depth; ~PopType(){--depth;} } pop{type_depth};
        // A separate structural record covers each referenced nominal type
        // and recursively all layouts reachable through fields/results.
        std::string bytes;
        number(bytes,cls->builtin_type);number(bytes,cls->layout_complete);number(bytes,cls->incomplete);
        number(bytes,cls->array_count);number(bytes,cls->scoped_enum);number(bytes,cls->unscoped_enum);
        number(bytes,cls->result_type);number(bytes,cls->failure_transport);number(bytes,cls->untagged_union);
        number(bytes,cls->function_signature);add(bytes,cls->function_abi);number(bytes,cls->lambda_closure);
        type(bytes,cls->array_element);type(bytes,cls->initializer_list_element);
        number(bytes,cls->fields.size());
        for (const auto& field:cls->fields) {add(bytes,ids.find(field.name));type(bytes,field.type);number(bytes,field.base);number(bytes,field.private_member);}
        number(bytes,cls->result_alternatives.size());for (auto value:cls->result_alternatives) type(bytes,value);
        number(bytes,cls->signature_types.size());for (auto value:cls->signature_types) type(bytes,value);
        if (!cls->virtual_slots.empty()) disallow("virtual or dynamically dispatched layout");
        const auto key=m.type(Type{cls->id});
        charge+=bytes.size()+key.size();
        if (!types.emplace(key,std::move(bytes)).second) disallow("ambiguous semantic type identity");
    }
    void visit(const Function& fn) {
        if (!fn.id) {disallow("missing function identity");return;}
        if (active.contains(fn.id.index())) {disallow("recursive call termination not independently certified");return;}
        if (!visited.insert(fn.id.index()).second) return;
        active.insert(fn.id.index());
        struct RemoveActive { std::unordered_set<usize>& set; usize id; ~RemoveActive(){set.erase(id);} } remove_active{active,fn.id.index()};
        if (++call_depth>128) {oversized=true;disallow("function dependency depth exhausted");--call_depth;return;}
        struct PopCall { std::size_t& depth; ~PopCall(){--depth;} } pop{call_depth};
        if (visited.size()>4096 || typed.size()>4096 || charge>8*1024*1024) {oversized=true;disallow("dependency closure exceeds tracking budget");return;}
        std::string key=function_key(fn), bytes;
        add(bytes,key);add(bytes,fn.function_abi);number(bytes,fn.readonly_receiver);number(bytes,fn.native_extern);
        number(bytes,fn.external);number(bytes,fn.meta_inline);number(bytes,fn.c_variadic);number(bytes,fn.dynamic_import);
        type(bytes,fn.return_type);number(bytes,fn.parameters.size());
        for (const auto& arg:fn.parameters) type(bytes,arg.type);
        if (fn.external || fn.inline_imported || fn.blocks.empty() || !fn.function_abi.empty() || fn.native_extern)
            disallow("external or opaque call dependency");
        if (!integer_scalar(p,fn.return_type) || std::any_of(fn.parameters.begin(),fn.parameters.end(),[&](const auto& arg){return !integer_scalar(p,arg.type);}))
            disallow("non-scalar call boundary not independently certified");
        if (!fn.lifetime_transitions.empty()) disallow("placement construction or storage transition");
        // No address arithmetic, pointer values, I/O, ambient FP, indirect
        // dispatch, globals, or foreign observations can enter the initially
        // cacheable fragment. Actual local loads/stores are still proved by
        // Crucible before a build publishes any evidence.
        std::unordered_set<usize> allocations;
        std::vector<const Function*> callees;
        number(bytes,fn.blocks.size());
        for (const auto& block:fn.blocks) {
            number(bytes,wire(block.id));number(bytes,block.instructions.size());
            for (const auto& ins:block.instructions) {
                number(bytes,ins.kind);number(bytes,wire(ins.result));type(bytes,ins.type);type(bytes,ins.operand_type);
                add(bytes,ins.integer);number(bytes,ins.boolean);add(bytes,ins.string_literal);
                number(bytes,ins.parameter_index);number(bytes,ins.field_index);number(bytes,ins.result_alternative_index);
                number(bytes,ins.operation);number(bytes,ins.conversion);
                number(bytes,ins.arguments.size());for (auto arg:ins.arguments) number(bytes,wire(arg));
                if (ins.pointer_constant) {
                    number(bytes,1);number(bytes,ins.pointer_constant->null);add(bytes,ins.pointer_constant->code_units);
                    if (ins.pointer_constant->source_file) add(bytes,frontend::source_path_to_utf8(sources.get(ins.pointer_constant->source_file).canonical_path));
                    number(bytes,ins.pointer_constant->source_offset);
                } else number(bytes,0);
                if (ins.callee) {
                    if (auto* callee=p.find(ins.callee)) {add(bytes,function_key(*callee));callees.push_back(callee);}
                    else {add(bytes,"<missing>");disallow("missing call dependency");}
                } else add(bytes,"");
                switch (ins.kind) {
                case I::Kind::Parameter:case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
                case I::Kind::SizeOf:case I::Kind::AlignOf:
                    if (!integer_scalar(p,ins.type)) disallow("non-integer constant or parameter");
                    break;
                case I::Kind::Binary:case I::Kind::Conversion:
                    if (!integer_scalar(p,ins.type) || !integer_scalar(p,ins.operand_type)) disallow("address or non-integer arithmetic");
                    break;
                case I::Kind::Allocate:
                    if (ins.boolean || !integer_scalar(p,ins.operand_type) || !ins.result) disallow("non-scalar local allocation");
                    else allocations.insert(ins.result.index());
                    break;
                case I::Kind::Load:case I::Kind::Store:
                    if (!integer_scalar(p,ins.type) || ins.arguments.empty() || !ins.arguments.front() ||
                        !allocations.contains(ins.arguments.front().index())) disallow("access not proven to be a direct scalar local");
                    break;
                case I::Kind::Call:
                    if (!ins.callee || !integer_scalar(p,ins.type)) disallow("opaque or non-scalar call");
                    break;
                default:disallow("stateful or unsupported instruction");break;
                }
            }
            const auto& t=block.terminator;number(bytes,t.kind);number(bytes,wire(t.value));number(bytes,wire(t.condition));
            number(bytes,wire(t.target));number(bytes,wire(t.alternate_target));
            if (t.kind==Term::Kind::Terminate || t.kind==Term::Kind::Unreachable || t.kind==Term::Kind::None)
                disallow("non-normal or unestablished termination");
            // Do not assume unchecked/general loops terminate.
            if ((t.target && t.target.index()<=block.id.index()) || (t.alternate_target && t.alternate_target.index()<=block.id.index()))
                disallow("loop termination not independently certified");
        }
        number(bytes,fn.lifetime_ends.size());
        for (const auto& event:fn.lifetime_ends) {
            number(bytes,wire(event.block));number(bytes,event.before_instruction);number(bytes,wire(event.address));
            number(bytes,event.kind);number(bytes,event.member_index);number(bytes,wire(event.relocation_destination));
            if (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)
                disallow("non-local lifetime transition");
        }
        number(bytes,fn.lifetime_transitions.size());
        for (const auto& event:fn.lifetime_transitions) {
            number(bytes,wire(event.block));number(bytes,event.before_instruction);number(bytes,wire(event.address));
            number(bytes,wire(event.count));type(bytes,event.type);number(bytes,event.begin);
        }
        charge+=key.size()+bytes.size();
        display.emplace(key,m.function(fn));
        if (!records.emplace(std::move(key),std::move(bytes)).second) disallow("ambiguous function dependency identity");
        for (const auto* callee:callees) {
            if (oversized) break;
            visit(*callee);
        }
    }
    template<class T> void harness_dependencies(const T& test,std::string& record) {
        if constexpr (requires { test.harnesses; }) for (const auto& harness:test.harnesses) {
            disallow("shared harness or injected environment");
            type(record,Type{harness.type});
            if (harness.initialize) { if (const auto* init=p.find(harness.initialize)) visit(*init); else disallow("missing harness initializer"); }
            if (harness.destroy) { if (const auto* destroy=p.find(harness.destroy)) visit(*destroy); else disallow("missing harness destructor"); }
        }
    }
    TestEvidence evidence(const NativeTest& test) {
        TestEvidence out;out.name=test.name;
        const auto* fn=p.find(test.function);
        if (!fn) {out.unavailable_reason="missing test function";return out;}
        std::string identity=function_key(*fn);add(identity,test.name);out.identity=digest(identity);
        if (!standalone(test)) disallow("shared harness or injected environment");
        if (!p.state_proofs) disallow("state verification disabled");
        if (test.status_function) disallow("typed-failure adapter not independently certified");
        if (!p.globals.empty() || !p.startup_functions.empty() || !p.native_links.empty() ||
            !p.private_native_links.empty() || !p.native_objects.empty() || !p.foreign_sources.empty() ||
            !p.runtime_libraries.empty() || !p.thread_local_slots.empty())
            disallow("global, native, startup or thread environment");
        if (p.debug) disallow("debug execution environment");
        visit(*fn);
        if (test.status_function) if (const auto* adapter=p.find(test.status_function)) visit(*adapter);
        std::string certificate;
        harness_dependencies(test,certificate);
        add(certificate,"cinnabar-test-evidence-v1");add(certificate,out.identity);add(certificate,p.target_triple);
        add(certificate,p.optimization);number(certificate,p.target_layout.pointer_size);
        number(certificate,p.target_layout.pointer_alignment);number(certificate,p.target_layout.integer128_alignment);
        number(certificate,p.state_proofs);number(certificate,p.debug);
        number(certificate,records.size());
        for (const auto& [key,record]:records) {out.dependencies.push_back(display.at(key));add(certificate,key);add(certificate,record);}
        number(certificate,types.size());
        for (const auto& [key,record]:types) {add(certificate,key);add(certificate,record);}
        if (!oversized) out.dependency_digest=digest(certificate);
        out.reusable=reason.empty() && !oversized;
        out.unavailable_reason=std::move(reason);
        return out;
    }
};
}

std::vector<TestEvidence> build_test_evidence(const intermediate::Program& program,const std::vector<NativeTest>& tests,
    const frontend::SourceFileTable& sources,const IdentifierTable& identifiers) {
    std::vector<TestEvidence> result;result.reserve(tests.size());
    std::map<std::string,usize> seen;
    for (const auto& test:tests) {
        auto evidence=EvidenceBuilder(program,identifiers,sources).evidence(test);
        if (auto [old,inserted]=seen.emplace(evidence.identity,result.size());!inserted) {
            evidence.reusable=false;evidence.unavailable_reason="duplicate test identity";
            auto& previous=result[old->second];previous.reusable=false;previous.unavailable_reason=evidence.unavailable_reason;
        }
        result.push_back(std::move(evidence));
    }
    return result;
}

TestVerdictCache::Plan TestVerdictCache::select(const std::vector<TestEvidence>& tests,std::string artifact,std::string context) {
    Plan out;out.artifact_digest=std::move(artifact);out.execution_context=std::move(context);out.epoch=++epoch;
    out.valid=digest_valid(out.artifact_digest) && digest_valid(out.execution_context);
    std::set<std::string> current;
    for (const auto& test:tests) {
        if (test.identity.empty() || !current.insert(test.identity).second) {
            // Ambiguous identity cannot produce a selective plan.
            out.run.clear();out.reused.clear();out.evidence.clear();passes.clear();out.valid=false;
            return out;
        }
        out.evidence.emplace(test.identity,test);
        const auto old=passes.find(test.identity);
        const bool same=test.reusable && digest_valid(test.dependency_digest) &&
            digest_valid(out.artifact_digest) && digest_valid(out.execution_context) && old!=passes.end() &&
            old->second.dependency_digest==test.dependency_digest && old->second.execution_context==out.execution_context;
        if (same) out.reused.push_back(test.identity);
        else {out.run.push_back(test.identity);passes.erase(test.identity);}
    }
    std::erase_if(passes,[&](const auto& entry){return !current.contains(entry.first);});
    return out;
}

bool TestVerdictCache::record(const Plan& plan,std::string_view launched_digest,std::string_view context,
    const std::map<std::string,bool>& verdicts,bool completed_successfully) {
    if (!plan.valid || plan.epoch!=epoch || !completed_successfully || !digest_valid(launched_digest) || !digest_valid(context) ||
        launched_digest!=plan.artifact_digest || context!=plan.execution_context || verdicts.size()!=plan.run.size()) return false;
    for (const auto& identity:plan.run) {
        auto test=plan.evidence.find(identity);auto verdict=verdicts.find(identity);
        if (test==plan.evidence.end() || verdict==verdicts.end() || !verdict->second) return false;
    }
    for (const auto& identity:plan.run) {
        const auto& test=plan.evidence.at(identity);
        if (test.reusable && digest_valid(test.dependency_digest))
            passes.insert_or_assign(identity,Pass{test.dependency_digest,plan.execution_context,plan.artifact_digest});
    }
    ++epoch;
    return true;
}
} // namespace driver
