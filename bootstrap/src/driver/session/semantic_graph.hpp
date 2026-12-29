#pragma once

#include "intermediate/ast_lowerer.hpp"
#include "driver/document_store.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <set>

namespace driver {

// A retained semantic revision. Its exact source/import/lookup frontier is a
// conservative dependency certificate, not a hash of the previous artifact.
// Today body queries may change within stable source coordinates with the
// declaration frontier intact. Every other edit is an ordinary full pass.
class SemanticGraph {
    using Function = intermediate::Function;
    using Class = intermediate::ClassDefinition;
    using Context = frontend::ast::ast_context;
    using Decl = frontend::ast::decl::Function;
    using Instantiator = intermediate::instantiation::Instantiator;
    using ReplayState = intermediate::ast_lowerer::ReplayState;
    struct Body {
        usize declaration;
        IdentifierTable::Symbol name;
        SourceSpan declaration_span, body_span;
    };
    struct Source {
        std::filesystem::path path;
        std::string contents;
        bool editable{};
    };
    static bool span_equal(SourceSpan lhs, SourceSpan rhs) {
        return lhs.file == rhs.file && lhs.offset == rhs.offset && lhs.length == rhs.length;
    }
    static bool declaration_equal(frontend::ast::Declaration::ID lhs, frontend::ast::Declaration::ID rhs) {
        return lhs.kind == rhs.kind && lhs.index == rhs.index && span_equal(lhs.span, rhs.span);
    }
    static bool body_equal(const Body& lhs, const Body& rhs) {
        return lhs.declaration == rhs.declaration && lhs.name == rhs.name &&
            span_equal(lhs.declaration_span, rhs.declaration_span) && span_equal(lhs.body_span, rhs.body_span);
    }
    static bool eligible_body(const Context& context, const frontend::SourceFileTable& sources, const Decl& fn) {
        if (fn.kind != Decl::Kind::Ordinary || fn.owner_class || fn.has_receiver || fn.external ||
            fn.deleted || fn.forward_declaration || fn.infer_results || fn.infer_failures ||
            fn.defaulted || !fn.specialization_arguments.empty() || !fn.requirements.empty() ||
            !fn.concept_references.empty() || !fn.body.kind ||
            !context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty()) return false;
        const auto& file = sources.get(fn.span.file);
        if (file.imported_library_source || file.interface_only || file.foreign_source || file.private_generated_source)
            return false;
        if (!fn.body.span.file || fn.body.span.file != fn.span.file || !fn.body.span.length) return false;
        using K = frontend::Token::Kind;
        const auto end = fn.body.span.offset + fn.body.span.length;
        const auto& tokens = file.tokens;
        // Don't replay local semantic-shaping or synthesized-source constructs
        // until their own query dependencies have an independent identity.
        usize first=0, last=tokens.size();
        while (first<last) {
            const auto middle=first+(last-first)/2;
            if (tokens[middle].offset<fn.body.span.offset) first=middle+1;
            else last=middle;
        }
        for (usize i=first;i<tokens.size();++i) {
            const auto& token = tokens[i];
            if (token.offset >= end) break;
            switch (token.kind) {
            case K::kw_meta: case K::kw_shared: case K::kw_thread_local:
            case K::kw_class: case K::kw_using: case K::kw_template: case K::kw_concept:
            case K::kw_fn: case K::punc_hash: case K::kw_include: case K::kw_import:
                return false;
            default: break;
            }
            if (token.kind == K::identifier && i + 1 < tokens.size() &&
                tokens[i+1].kind == K::string_literal && token.offset + token.length == tokens[i+1].offset)
                return false;
        }
        return true;
    }
    static std::vector<Body> bodies(const Context& context, const frontend::SourceFileTable& sources) {
        std::vector<Body> result;
        for (const auto& fn : context.declarations.pool<Decl>())
            if (eligible_body(context, sources, fn)) result.push_back({fn.id.index(), fn.name, fn.span, fn.body.span});
        return result;
    }
    static bool same_class(const Class& a, const Class& b) {
        if (a.id != b.id || !declaration_equal(a.declaration,b.declaration) || a.name != b.name ||
            a.template_arguments != b.template_arguments || a.primary_arguments != b.primary_arguments ||
            a.result_alternatives != b.result_alternatives || a.methods != b.methods ||
            !span_equal(a.span,b.span) || a.exported != b.exported || a.incomplete != b.incomplete ||
            a.function_signature != b.function_signature || a.function_abi != b.function_abi ||
            a.signature_types != b.signature_types || a.scoped_enum != b.scoped_enum ||
            a.unscoped_enum != b.unscoped_enum || a.untagged_union != b.untagged_union ||
            a.result_type != b.result_type || a.failure_transport != b.failure_transport ||
            a.array_count != b.array_count || a.array_element != b.array_element ||
            a.initializer_list_element != b.initializer_list_element || a.layout_complete != b.layout_complete ||
            a.layout_resolving != b.layout_resolving || a.builtin_type != b.builtin_type ||
            a.fields.size() != b.fields.size() || a.constants.size() != b.constants.size() ||
            a.virtual_slots.size() != b.virtual_slots.size()) return false;
        for (usize i=0;i<a.fields.size();++i) {
            const auto& x=a.fields[i]; const auto& y=b.fields[i];
            if (x.name != y.name || x.type != y.type || !span_equal(x.span,y.span) ||
                x.base != y.base || x.private_member != y.private_member) return false;
        }
        for (usize i=0;i<a.constants.size();++i) {
            const auto& x=a.constants[i]; const auto& y=b.constants[i];
            if (x.name != y.name || x.type != y.type || x.integer != y.integer) return false;
        }
        for (usize i=0;i<a.virtual_slots.size();++i) {
            const auto& x=a.virtual_slots[i]; const auto& y=b.virtual_slots[i];
            if (x.origin!=y.origin || x.implementation!=y.implementation || x.implementation_owner!=y.implementation_owner ||
                x.path!=y.path || x.signature!=y.signature || x.implementation_path!=y.implementation_path ||
                x.result_path!=y.result_path) return false;
        }
        return true;
    }
    static bool same_interface(const Function& a, const Function& b) {
        if (a.id!=b.id || !declaration_equal(a.declaration,b.declaration) || a.name!=b.name ||
            a.return_type!=b.return_type || a.parameters.size()!=b.parameters.size() ||
            !span_equal(a.span,b.span) || a.exported!=b.exported || a.external!=b.external ||
            a.function_abi!=b.function_abi || a.native_symbol!=b.native_symbol ||
            a.native_extern!=b.native_extern || a.c_variadic!=b.c_variadic ||
            a.template_arguments!=b.template_arguments || a.owner_arguments!=b.owner_arguments ||
            a.readonly_receiver!=b.readonly_receiver || a.dynamic_import!=b.dynamic_import ||
            a.program_lifetime_helper!=b.program_lifetime_helper || a.anonymous_lambda!=b.anonymous_lambda ||
            a.meta_inline!=b.meta_inline || a.inline_imported!=b.inline_imported) return false;
        for (usize i=0;i<a.parameters.size();++i) {
            const auto& x=a.parameters[i]; const auto& y=b.parameters[i];
            if (x.type!=y.type || x.name!=y.name || !span_equal(x.span,y.span)) return false;
        }
        return true;
    }
    static bool same_instruction(const Function::Instruction& a, const Function::Instruction& b) {
        return a.kind==b.kind && a.result==b.result && a.type==b.type && span_equal(a.span,b.span) &&
            a.integer==b.integer && a.boolean==b.boolean && a.string_literal==b.string_literal &&
            a.parameter_index==b.parameter_index && a.field_index==b.field_index &&
            a.result_alternative_index==b.result_alternative_index && a.callee==b.callee &&
            a.arguments==b.arguments && a.operation==b.operation && a.conversion==b.conversion &&
            a.operand_type==b.operand_type && a.pointer_constant==b.pointer_constant;
    }
    static bool same_body(const Function& a, const Function& b) {
        if (a.has_return != b.has_return || a.blocks.size()!=b.blocks.size() ||
            !a.debug_scopes.empty() || !b.debug_scopes.empty() || !a.debug_bindings.empty() || !b.debug_bindings.empty()) return false;
        for (usize i=0;i<a.blocks.size();++i) {
            const auto& x=a.blocks[i]; const auto& y=b.blocks[i]; const auto& t=x.terminator; const auto& u=y.terminator;
            if (x.id!=y.id || t.kind!=u.kind || t.value!=u.value || t.condition!=u.condition ||
                t.target!=u.target || t.alternate_target!=u.alternate_target || !span_equal(t.span,u.span) ||
                x.instructions.size()!=y.instructions.size() ||
                !std::equal(x.instructions.begin(),x.instructions.end(),y.instructions.begin(),same_instruction))
                return false;
        }
        return true;
    }
    struct Snapshot {
        std::shared_ptr<IdentifierTable> names;
        intermediate::Program program;
        Instantiator instances;
        std::shared_ptr<const ReplayState> state;
        std::vector<Body> editable;
        std::vector<Source> sources;
        DocumentStore::Capture inputs;
        usize charge{};
        Snapshot(std::shared_ptr<IdentifierTable> names, const intermediate::Program& program, const Instantiator& instances,
                 std::shared_ptr<const ReplayState> state, std::vector<Body> editable, std::vector<Source> sources,
                 const DocumentStore::Capture& inputs, usize charge):
            names(std::move(names)),program(program),instances(instances),state(std::move(state)),
            editable(std::move(editable)),sources(std::move(sources)),inputs(inputs),charge(charge) {}
        ~Snapshot(){ retained.fetch_sub(charge, std::memory_order_relaxed); }
    };
    inline static std::atomic<usize> retained{};
    std::shared_ptr<const Snapshot> last;
    static constexpr usize project_limit=96*1024*1024, aggregate_limit=192*1024*1024;

    static bool unchanged(const DocumentSnapshot& a,const DocumentSnapshot& b) {
        return a.origin==b.origin && a.directory_extensions==b.directory_extensions &&
           ((!a.contents&&!b.contents)||(a.contents&&b.contents&&*a.contents==*b.contents));
    }
    static bool differences_in_bodies(std::string_view old, std::string_view current,
        frontend::SourceFile::ID file, const std::vector<Body>& editable, std::set<usize>& dirty) {
        if (old.size()!=current.size()) return false;
        for (usize i=0;i<old.size();++i) {
            if (old[i]==current[i]) continue;
            const auto at=std::find_if(editable.begin(),editable.end(),[&](const Body& body) {
                // Keep opening and closing delimiters and the lexical scope
                // intact, not only the declaration spelling.
                return body.body_span.file==file && i>body.body_span.offset &&
                    i+1<body.body_span.offset+body.body_span.length;
            });
            if (at==editable.end()) return false;
            dirty.insert(at->declaration);
        }
        return true;
    }
public:
    std::shared_ptr<IdentifierTable> identifiers() const { return last ? last->names : nullptr; }
    void clear() { last.reset(); }

    struct Result {
        intermediate::Program program;
        Instantiator instances;
        std::shared_ptr<const ReplayState> state;
        usize reused{}, rebuilt{};
    };
    std::optional<Result> replay(Context& context, frontend::SourceFileTable& sources,
        const DocumentStore::Capture& inputs, const intermediate::Program& fresh, std::stop_token stop) const {
        if (!last || stop.stop_requested() || &sources.identifier_table()!=last->names.get()) return {};
        const auto& old=*last;
        if (old.program.target_triple!=fresh.target_triple || old.program.optimization!=fresh.optimization ||
            old.program.debug!=fresh.debug || old.program.linux_link!=fresh.linux_link ||
            old.program.native_links!=fresh.native_links || old.program.private_native_links!=fresh.private_native_links ||
            old.program.runtime_libraries!=fresh.runtime_libraries || old.sources.size()!=sources.all().size() ||
            old.inputs.inputs.size()!=inputs.inputs.size()) return {};
        const auto current_bodies=bodies(context,sources);
        // Editable body metadata may not change, even if an apparent edit is
        // just a lexical/body transition. Exact bytes outside these spans
        // certify all positive and negative overload/import/layout inputs.
        if (old.editable.size()!=current_bodies.size() ||
            !std::equal(old.editable.begin(),old.editable.end(),current_bodies.begin(),body_equal)) return {};
        std::set<usize> dirty;
        std::map<std::filesystem::path,frontend::SourceFile::ID> changed_sources;
        for (usize i=0;i<old.sources.size();++i) {
            const auto& before=old.sources[i]; const auto& current=*sources.all()[i];
            if (before.path!=current.canonical_path) return {};
            if (before.contents==current.contents) continue;
            if (!before.editable || !differences_in_bodies(before.contents,current.contents,current.id,current_bodies,dirty)) return {};
            changed_sources.emplace(current.canonical_path,current.id);
        }
        for (const auto& [path,input]:inputs.inputs) {
            const auto before=old.inputs.inputs.find(path);
            if (before==old.inputs.inputs.end()) return {};
            if (unchanged(before->second,input)) continue;
            const auto changed=changed_sources.find(path);
            if (changed==changed_sources.end() || input.origin!=DocumentOrigin::disk ||
                before->second.origin!=DocumentOrigin::disk || !input.contents || !before->second.contents ||
                !differences_in_bodies(*before->second.contents,*input.contents,changed->second,current_bodies,dirty)) return {};
        }
        // Scope and declaration identity remain slot-stable because no
        // declaration outside a certified ordinary function body changed.
        const auto bodies_count=static_cast<usize>(std::count_if(old.program.functions.begin(),old.program.functions.end(),
            [](const auto& fn) { return !fn.external && !fn.blocks.empty(); }));
        if (dirty.empty()) return Result{old.program,old.instances,old.state,bodies_count,0};
        // Metadata retaining local AST indices is not portable across a
        // body edit that changes expression/statement arena cardinalities.
        if (std::any_of(old.program.entity_attributes.begin(),old.program.entity_attributes.end(),[](const auto& entry) {
                return static_cast<bool>(entry.entity.expression_kind) || static_cast<bool>(entry.entity.statement_kind);
            })) return {};
        std::vector<usize> dirty_ids(dirty.begin(),dirty.end());
        auto candidate=old.program;
        auto instances=old.instances;
        auto replay_context=context;
        core::Diagnostics replay_diagnostics;
        intermediate::ast_lowerer lowerer(replay_context,sources,replay_diagnostics,instances,candidate);
        std::vector<Function::ID> rebuilt;
        if (!lowerer.replay_bodies(*old.state,dirty_ids,stop,rebuilt) ||
            replay_diagnostics.has_errors() || replay_diagnostics.has_warnings() || replay_diagnostics.has_information()) return {};
        if (candidate.classes.size()!=old.program.classes.size() ||
            !std::equal(candidate.classes.begin(),candidate.classes.end(),old.program.classes.begin(),same_class) ||
            candidate.functions.size()!=old.program.functions.size() ||
            candidate.globals!=old.program.globals || candidate.named_storage.size()!=old.program.named_storage.size() ||
            candidate.startup_functions!=old.program.startup_functions ||
            candidate.thread_local_slots!=old.program.thread_local_slots ||
            candidate.thread_local_accessors!=old.program.thread_local_accessors ||
            candidate.attribute_values.size()!=old.program.attribute_values.size() ||
            candidate.entity_attributes.size()!=old.program.entity_attributes.size()) return {};
        for (usize i=0;i<candidate.functions.size();++i) {
            const auto& before=old.program.functions[i]; const auto& after=candidate.functions[i];
            if (!same_interface(before,after)) return {};
            if (std::find(rebuilt.begin(),rebuilt.end(),after.id)==rebuilt.end() && !same_body(before,after)) return {};
        }
        for (usize i=0;i<candidate.named_storage.size();++i) {
            const auto& a=candidate.named_storage[i]; const auto& b=old.program.named_storage[i];
            if (a.name!=b.name || a.import_library!=b.import_library || a.dynamic_import!=b.dynamic_import ||
                a.native_symbol!=b.native_symbol || a.external!=b.external) return {};
        }
        for (usize i=0;i<candidate.attribute_values.size();++i) {
            const auto& a=candidate.attribute_values[i]; const auto& b=old.program.attribute_values[i];
            if (a.kind!=b.kind || a.type!=b.type || a.content!=b.content) return {};
        }
        for (usize i=0;i<candidate.entity_attributes.size();++i) {
            const auto& a=candidate.entity_attributes[i]; const auto& b=old.program.entity_attributes[i];
            if (a.entity!=b.entity || a.key!=b.key || a.value!=b.value || !span_equal(a.span,b.span)) return {};
        }
        // No other query's published product or dependency set was changed.
        // Keep the original reusable semantic maps, updating only body IR.
        return Result{std::move(candidate),std::move(instances),old.state,bodies_count-rebuilt.size(),rebuilt.size()};
    }

    // Retention is bounded across targets. Commit only from a successfully
    // validated, uncancelled pass. Input snapshots remain immutable.
    void publish(std::shared_ptr<IdentifierTable> names, const intermediate::Program& program,
        const Instantiator& instances, std::shared_ptr<const ReplayState> state,
        const Context& context, const frontend::SourceFileTable& sources, const DocumentStore::Capture& inputs) {
        if (!state) return;
        std::vector<Source> files;
        usize charge=0;
        for (const auto& file:sources.all()) {
            charge+=file->contents.size();
            files.push_back({file->canonical_path,file->contents,
                !file->imported_library_source&&!file->interface_only&&!file->private_generated_source&&!file->foreign_source});
        }
        for (const auto& [path,input]:inputs.inputs) if (input.contents) charge+=input.contents->size();
        for (const auto& fn:program.functions) {
            charge+=sizeof(Function)+fn.parameters.size()*sizeof(Function::Parameter);
            for (const auto& block:fn.blocks) {
                charge+=sizeof(Function::BasicBlock)+block.instructions.size()*sizeof(Function::Instruction);
                for (const auto& op:block.instructions)
                    charge+=op.arguments.size()*sizeof(intermediate::Value::ID)+op.string_literal.size()+op.integer.size();
            }
        }
        charge+=program.classes.size()*sizeof(Class)+instances.requests().size()*sizeof(intermediate::instantiation::InstanceRequest);
        // Reserve headroom for maps, vectors, template argument identities and
        // retained symbol storage rather than treating raw IR bytes as total.
        if (charge>project_limit/2) { clear(); return; }
        charge*=2;
        clear();
        const auto prior=retained.fetch_add(charge,std::memory_order_relaxed);
        if (prior+charge>aggregate_limit) { retained.fetch_sub(charge,std::memory_order_relaxed); return; }
        try {
            last=std::make_shared<const Snapshot>(std::move(names),program,instances,std::move(state),
                bodies(context,sources),std::move(files),inputs,charge);
        } catch (...) { retained.fetch_sub(charge,std::memory_order_relaxed); }
    }
};

} // namespace driver
