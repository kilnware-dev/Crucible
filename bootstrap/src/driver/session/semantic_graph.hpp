#pragma once

#include "intermediate/ast_lowerer.hpp"
#include "intermediate/source_rebase.hpp"
#include "driver/document_store.hpp"
#include "driver/test_runner.hpp"
#include "core/resident_budget.hpp"
#include "driver/session/semantic_ast.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <set>
#include <utility>

namespace driver {

// A retained semantic revision. Its exact source/import/lookup frontier is a
// conservative dependency certificate, not a hash of the previous artifact.
// Body queries may change length with exact, piecewise-remapped source
// anchors if the declaration frontier is intact. Every other edit is an ordinary full pass.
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
        std::vector<frontend::SourceFile::WarningSuppression> warnings;
    };
    static bool span_equal(SourceSpan lhs, SourceSpan rhs) {
        return lhs.file == rhs.file && lhs.offset == rhs.offset && lhs.length == rhs.length;
    }
    using Translation=intermediate::SourceRebase;
    static bool span_equal(SourceSpan lhs, SourceSpan rhs,const Translation* translation) {
        return (!translation || translation->span(lhs)) && span_equal(lhs,rhs);
    }
    static bool arguments_equal(const std::vector<intermediate::instantiation::TemplateArgument>& lhs,
        const std::vector<intermediate::instantiation::TemplateArgument>& rhs,const Translation* translation) {
        if (!translation) return lhs==rhs;
        auto rebased=lhs;
        return translation->arguments(rebased) && rebased==rhs;
    }
    static bool pointer_equal(std::optional<intermediate::PointerConstant> lhs,
        const std::optional<intermediate::PointerConstant>& rhs,const Translation* translation) {
        return (!translation || !lhs || translation->pointer(*lhs)) && lhs==rhs;
    }
    static bool declaration_equal(frontend::ast::Declaration::ID lhs, frontend::ast::Declaration::ID rhs,
        const Translation* translation) {
        return lhs.kind == rhs.kind && lhs.index == rhs.index && span_equal(lhs.span, rhs.span,translation);
    }
    static bool body_equal(const Body& lhs, const Body& rhs) {
        return lhs.declaration == rhs.declaration && lhs.name == rhs.name &&
            lhs.declaration_span.file == rhs.declaration_span.file && lhs.body_span.file == rhs.body_span.file;
    }
    static bool eligible_body(const Context& context, const frontend::SourceFileTable& sources,
        const Decl& fn, bool check_receivers) {
        if (fn.kind != Decl::Kind::Ordinary || fn.external ||
            fn.deleted || fn.forward_declaration || fn.infer_results || fn.infer_failures ||
            fn.defaulted || fn.execution_phase == frontend::Token::Kind::kw_meta || !fn.specialization_arguments.empty() || !fn.requirements.empty() ||
            !fn.concept_references.empty() || !fn.body.kind ||
            !context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty()) return false;
        if (fn.owner_class || fn.has_receiver) {
            // Only the source-only lane currently uses this additional query
            // shape. Require a concrete owner, a fixed const receiver, and
            // no virtual/override or meta-inline specialization. The meta
            // evaluator rejects member calls; receiver lowering re-observes
            // the owner's class instance and exact dependencies on replay.
            if (!check_receivers || !fn.owner_class || !fn.has_receiver || fn.receiver_mutable ||
                fn.receiver_deduced || fn.virtual_member || fn.override_member || fn.meta_inline ||
                fn.qualified_conversion || fn.implicit_constructor) return false;
            const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(fn.owner_class.index());
            if (owner.incomplete || owner.specialization || !owner.specialization_arguments.empty() ||
                !context.template_parameter_lists.at(owner.template_parameters.index()).parameters.empty() ||
                owner.constraint.explicit_constraint || !owner.constraint.requirements.empty() ||
                !owner.constraint.concept_references.empty()) return false;
        }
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
    static std::vector<Body> bodies(const Context& context, const frontend::SourceFileTable& sources,
        bool check_receivers) {
        std::vector<Body> result;
        for (const auto& fn : context.declarations.pool<Decl>())
            if (eligible_body(context, sources, fn, check_receivers)) result.push_back({fn.id.index(), fn.name, fn.span, fn.body.span});
        return result;
    }
    static bool same_class(const Class& a, const Class& b,const Translation* translation) {
        if (a.id != b.id || !declaration_equal(a.declaration,b.declaration,translation) || a.name != b.name ||
            !arguments_equal(a.template_arguments,b.template_arguments,translation) || !arguments_equal(a.primary_arguments,b.primary_arguments,translation) ||
            a.result_alternatives != b.result_alternatives || a.methods != b.methods ||
            !span_equal(a.span,b.span,translation) || a.exported != b.exported || a.incomplete != b.incomplete ||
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
            if (x.name != y.name || x.type != y.type || !span_equal(x.span,y.span,translation) ||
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
    static bool same_interface(const Function& a, const Function& b,const Translation* translation) {
        if (a.id!=b.id || !declaration_equal(a.declaration,b.declaration,translation) || a.name!=b.name ||
            a.return_type!=b.return_type || a.parameters.size()!=b.parameters.size() ||
            !span_equal(a.span,b.span,translation) || a.exported!=b.exported || a.external!=b.external ||
            a.function_abi!=b.function_abi || a.native_symbol!=b.native_symbol ||
            a.native_extern!=b.native_extern || a.c_variadic!=b.c_variadic ||
            !arguments_equal(a.template_arguments,b.template_arguments,translation) || !arguments_equal(a.owner_arguments,b.owner_arguments,translation) ||
            a.readonly_receiver!=b.readonly_receiver || a.dynamic_import!=b.dynamic_import ||
            a.program_lifetime_helper!=b.program_lifetime_helper || a.anonymous_lambda!=b.anonymous_lambda ||
            a.meta_inline!=b.meta_inline || a.inline_imported!=b.inline_imported) return false;
        for (usize i=0;i<a.parameters.size();++i) {
            const auto& x=a.parameters[i]; const auto& y=b.parameters[i];
            if (x.type!=y.type || x.name!=y.name || !span_equal(x.span,y.span,translation)) return false;
        }
        return true;
    }
    static bool same_instruction(const Function::Instruction& a, const Function::Instruction& b,const Translation* translation) {
        return a.kind==b.kind && a.result==b.result && a.type==b.type && span_equal(a.span,b.span,translation) &&
            a.integer==b.integer && a.boolean==b.boolean && a.string_literal==b.string_literal &&
            a.parameter_index==b.parameter_index && a.field_index==b.field_index &&
            a.result_alternative_index==b.result_alternative_index && a.callee==b.callee &&
            a.arguments==b.arguments && a.operation==b.operation && a.conversion==b.conversion &&
            a.operand_type==b.operand_type && pointer_equal(a.pointer_constant,b.pointer_constant,translation);
    }
    static bool same_body(const Function& a, const Function& b,const Translation* translation) {
        if (a.has_return != b.has_return || a.blocks.size()!=b.blocks.size() ||
            !a.debug_scopes.empty() || !b.debug_scopes.empty() || !a.debug_bindings.empty() || !b.debug_bindings.empty()) return false;
        if (a.blocks.shares_with(b.blocks)) return true;
        for (usize i=0;i<a.blocks.size();++i) {
            const auto& x=a.blocks[i]; const auto& y=b.blocks[i]; const auto& t=x.terminator; const auto& u=y.terminator;
            if (x.id!=y.id || t.kind!=u.kind || t.value!=u.value || t.condition!=u.condition ||
                t.target!=u.target || t.alternate_target!=u.alternate_target || !span_equal(t.span,u.span,translation) ||
                x.instructions.size()!=y.instructions.size() ||
                !std::equal(x.instructions.begin(),x.instructions.end(),y.instructions.begin(),
                    [&](const auto& a,const auto& b){return same_instruction(a,b,translation);}))
                return false;
        }
        return true;
    }
    struct Snapshot {
        std::shared_ptr<IdentifierTable> names;
        intermediate::Program program;
        Instantiator instances;
        std::shared_ptr<const ReplayState> state;
        std::shared_ptr<const RetainedAST> ast;
        std::vector<Body> editable;
        std::vector<Source> sources;
        DocumentStore::Capture inputs;
        usize charge{};
        std::vector<usize> function_charges;
        std::vector<NativeTest> tests;
        Snapshot(std::shared_ptr<IdentifierTable> names, intermediate::Program&& program, Instantiator&& instances,
                 std::shared_ptr<const ReplayState> state, std::shared_ptr<const RetainedAST> ast, std::vector<Body> editable, std::vector<Source> sources,
                 DocumentStore::Capture&& inputs, usize charge,std::vector<usize> function_charges,std::vector<NativeTest> tests):
            names(std::move(names)),program(std::move(program)),instances(std::move(instances)),state(std::move(state)),
            ast(std::move(ast)),editable(std::move(editable)),sources(std::move(sources)),inputs(std::move(inputs)),charge(charge),function_charges(std::move(function_charges)),tests(std::move(tests)) {}
        ~Snapshot() { core::ResidentBudget::release(charge); }
    };
    inline static std::atomic<u64> generation_counter{};
    std::shared_ptr<const Snapshot> last;
    mutable std::string frontend_failure, semantic_failure;
    bool check_receivers{};

    // Match the source-location intrinsic's byte/UTF-8 column convention.
    // The rebased source span must land on the same line and column, not
    // merely have the same total byte length or an equal number of newlines.
    static std::pair<usize, usize> source_coordinate(std::string_view text, usize offset) {
        usize line=1,column=1;
        for (usize index=0;index<std::min(offset,text.size());++index) {
            const auto ch=static_cast<unsigned char>(text[index]);
            if (ch=='\n') { ++line; column=1; }
            else if ((ch&0xC0)!=0x80) ++column;
        }
        return {line,column};
    }

    static bool unchanged(const DocumentSnapshot& a,const DocumentSnapshot& b) {
        return a.origin==b.origin && a.directory_extensions==b.directory_extensions &&
           ((!a.contents&&!b.contents)||(a.contents&&b.contents&&*a.contents==*b.contents));
    }
    static bool differences_in_bodies(std::string_view old, std::string_view current,
        frontend::SourceFile::ID file, const std::vector<Body>& before, const std::vector<Body>& after,
        std::set<usize>& dirty, intermediate::SourceRebase* translation = nullptr) {
        usize old_anchor=0,new_anchor=0;
        std::vector<usize> ordered;
        for (usize i=0;i<before.size();++i) if (before[i].body_span.file==file) ordered.push_back(i);
        std::sort(ordered.begin(),ordered.end(),[&](usize a,usize b) {
            return before[a].body_span.offset<before[b].body_span.offset;
        });
        for (usize i:ordered) {
            const auto& a=before[i];const auto& b=after[i];
            const auto x=a.body_span.offset,y=b.body_span.offset;
            const auto xe=x+a.body_span.length,ye=y+b.body_span.length;
            if (x<old_anchor || y<new_anchor || xe>old.size() || ye>current.size() ||
                x>=xe || y>=ye || old.substr(old_anchor,x-old_anchor)!=current.substr(new_anchor,y-new_anchor)) return false;
            const auto old_body=old.substr(x,xe-x),new_body=current.substr(y,ye-y);
            // AST block spans include trailing trivia up to the next token.
            // The successfully parsed ordinary block is the boundary proof.
            if (old_body!=new_body) {
                dirty.insert(a.declaration);
                if (translation) {
                    usize prefix=0,suffix=0;
                    while (prefix<old_body.size() && prefix<new_body.size() && old_body[prefix]==new_body[prefix]) ++prefix;
                    while (suffix<old_body.size()-prefix && suffix<new_body.size()-prefix &&
                        old_body[old_body.size()-suffix-1]==new_body[new_body.size()-suffix-1]) ++suffix;
                    translation->edits[file].push_back({x,xe,y,ye,prefix,suffix});
                }
            }
            old_anchor=xe;new_anchor=ye;
        }
        return old.substr(old_anchor)==current.substr(new_anchor);
    }

    static bool rebase_program(intermediate::Program& program,const intermediate::SourceRebase& translation,
        const std::set<usize>& dirty, frontend::ast::Declaration::Kind function_kind) {
        for (auto& cls:program.classes) {
            if (!translation.span(cls.span) || !translation.span(cls.declaration.span) ||
                !translation.arguments(cls.template_arguments) || !translation.arguments(cls.primary_arguments)) return false;
            for (auto& field:cls.fields) if (!translation.span(field.span)) return false;
        }
        for (auto& fn:program.functions) {
            if (!translation.span(fn.span) || !translation.span(fn.declaration.span) ||
                !translation.arguments(fn.template_arguments) || !translation.arguments(fn.owner_arguments)) return false;
            for (auto& parameter:fn.parameters) if (!translation.span(parameter.span)) return false;
            // The body query will lower these instructions from fresh syntax;
            // no need to guess source coordinates inside its changed region.
            if (fn.declaration.kind==function_kind && fn.declaration.index &&
                dirty.contains(fn.declaration.index.index())) continue;
            // Examine the immutable segments first. Bodies entirely outside
            // shifted source files need no copy at all. A body with any
            // affected anchor is copied only once by its mutable accessor.
            const auto& blocks=std::as_const(fn.blocks);
            const bool shifted_body=std::any_of(blocks.begin(),blocks.end(),[&](const auto& block) {
                return translation.shifts(block.terminator.span.file) ||
                    std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& op) {
                        return translation.shifts(op.span.file) ||
                            (op.pointer_constant && translation.shifts(op.pointer_constant->source_file));
                    });
            });
            if (!shifted_body) continue;
            for (auto& block:fn.blocks) {
                if (!translation.span(block.terminator.span)) return false;
                for (auto& op:block.instructions)
                    if (!translation.span(op.span) || (op.pointer_constant && !translation.pointer(*op.pointer_constant))) return false;
            }
        }
        for (auto& attribute:program.entity_attributes) if (!translation.span(attribute.span)) return false;
        return true;
    }
public:
    SemanticGraph() = default;
    explicit SemanticGraph(bool source_check_receivers) : check_receivers(source_check_receivers) {}
    std::shared_ptr<IdentifierTable> identifiers() const { return last ? last->names : nullptr; }
    void clear() { last.reset(); }
    const std::string& frontend_rejection() const { return frontend_failure; }
    const std::string& semantic_rejection() const { return semantic_failure; }
    const std::vector<NativeTest>* native_tests() const { return last ? &last->tests : nullptr; }
    u64 generation() const { return last && last->program.semantic_revision ? last->program.semantic_revision->generation : 0; }
    static u64 next_generation() { return generation_counter.fetch_add(1,std::memory_order_relaxed)+1; }

    struct ASTResult {
        Context context;
        frontend::ast::ast_builder::Environment environment;
        usize revisions{},files_parsed{},files_reused{};
        std::shared_ptr<const frontend::ast::RevisionRoots> roots;
        frontend::ParserStatistics statistics{};
        std::chrono::nanoseconds parsing{},construction{};
    };
    std::optional<ASTResult> replay_frontend(frontend::SourceFileTable& sources,
        const DocumentStore::Capture& inputs,std::stop_token stop) const;

    struct Result {
        intermediate::Program program;
        Instantiator instances;
        std::shared_ptr<const ReplayState> state;
        usize reused{}, rebuilt{};
        std::vector<Function::ID> changed;
        std::vector<Body> editable;
    };
    std::optional<Result> replay(Context& context, frontend::SourceFileTable& sources,
        const DocumentStore::Capture& inputs, const intermediate::Program& fresh, std::stop_token stop) const {
        semantic_failure.clear();
        const auto reject = [&](std::string reason) -> std::optional<Result> {
            semantic_failure = std::move(reason);
            return {};
        };
        if (!last || stop.stop_requested() || &sources.identifier_table()!=last->names.get()) return reject("no matching resident semantic snapshot");
        const auto& old=*last;
        if (old.program.target_triple!=fresh.target_triple || old.program.optimization!=fresh.optimization ||
            old.program.debug!=fresh.debug || old.program.linux_link!=fresh.linux_link ||
            old.program.runtime_libraries!=fresh.runtime_libraries) return reject("target configuration changed");
        if (old.program.native_links!=fresh.native_links || old.program.private_native_links!=fresh.private_native_links)
            return reject("logical native links changed");
        if (old.sources.size()!=sources.all().size()) return reject("source set changed");
        if (old.inputs.inputs.size()!=inputs.inputs.size()) return reject("captured input count changed: " + std::to_string(old.inputs.inputs.size()) + " -> " + std::to_string(inputs.inputs.size()));
        auto current_bodies=bodies(context,sources,check_receivers);
        // Editable declaration identities may not change. Exact bytes outside
        // their body spans (compared between stable anchors)
        // certify all positive and negative overload/import/layout inputs.
        if (old.editable.size()!=current_bodies.size() ||
            !std::equal(old.editable.begin(),old.editable.end(),current_bodies.begin(),body_equal)) return reject("editable declaration frontier changed");
        std::set<usize> dirty;
        intermediate::SourceRebase translation;
        std::map<std::filesystem::path,frontend::SourceFile::ID> changed_sources;
        for (usize i=0;i<old.sources.size();++i) {
            const auto& before=old.sources[i]; const auto& current=*sources.all()[i];
            if (before.path!=current.canonical_path) return reject("source identity changed: " + current.canonical_path.string());
            if (before.contents==current.contents) continue;
            if (!before.editable || !differences_in_bodies(before.contents,current.contents,current.id,old.editable,current_bodies,dirty,&translation)) return reject("edit outside supported function bodies: " + current.canonical_path.string());
            changed_sources.emplace(current.canonical_path,current.id);
        }
        for (const auto& [path,input]:inputs.inputs) {
            const auto before=old.inputs.inputs.find(path);
            if (before==old.inputs.inputs.end()) return reject("new captured input: " + path.string());
            if (unchanged(before->second,input)) continue;
            const auto changed=changed_sources.find(path);
            if (changed==changed_sources.end() || input.origin!=DocumentOrigin::disk ||
                before->second.origin!=DocumentOrigin::disk || !input.contents || !before->second.contents ||
                !differences_in_bodies(*before->second.contents,*input.contents,changed->second,old.editable,current_bodies,dirty)) return reject("captured dependency changed: " + path.string());
        }
        // Scope and declaration identity remain slot-stable because no
        // declaration outside a certified ordinary function body changed.
        const auto bodies_count=static_cast<usize>(std::count_if(old.program.functions.begin(),old.program.functions.end(),
            [](const auto& fn) { return !fn.external && !fn.blocks.empty(); }));
        if (dirty.empty()) return Result{old.program,old.instances,old.state,bodies_count,0,{},std::move(current_bodies)};
        // Metadata retaining local AST indices is not portable across a
        // body edit that changes expression/statement arena cardinalities.
        if (std::any_of(old.program.entity_attributes.begin(),old.program.entity_attributes.end(),[](const auto& entry) {
                return static_cast<bool>(entry.entity.expression_kind) || static_cast<bool>(entry.entity.statement_kind);
            })) return reject("local expression or statement metadata requires full lowering");
        // Verify even unchanged declarations' exact source anchors against
        // the new AST. Only changed body interiors may be unknown.
        for (usize i=0;i<old.editable.size();++i) {
            auto declaration=old.editable[i].declaration_span, body=old.editable[i].body_span;
            if (!translation.span(declaration) || !translation.span(body) ||
                !span_equal(declaration,current_bodies[i].declaration_span) ||
                !span_equal(body,current_bodies[i].body_span)) return reject("declaration anchors changed");
        }
        // A location constant is a value derived from its source coordinate,
        // not just a diagnostic span. Rebased but otherwise retained bodies
        // cannot keep old line/column values after edits in the same file.
        for (const auto& fn:old.program.functions) {
            if (fn.declaration.kind==context.declarations.kind<Decl>() && fn.declaration.index &&
                dirty.contains(fn.declaration.index.index())) continue;
            for (const auto& block:fn.blocks) for (const auto& op:block.instructions)
                if ((op.kind==Function::Instruction::Kind::String || op.kind==Function::Instruction::Kind::Integer) &&
                    op.boolean && translation.edits.contains(op.span.file)) {
                    auto rebased=op.span;
                    if (!check_receivers || !translation.span(rebased) ||
                        source_coordinate(old.sources.at(op.span.file.index()).contents,op.span.offset) !=
                        source_coordinate(sources.get(op.span.file).contents,rebased.offset))
                        return reject("source-location constant requires fresh lowering after source edit");
                }
        }
        const bool shifted=std::any_of(translation.edits.begin(),translation.edits.end(),[](const auto& file) {
            return std::any_of(file.second.begin(),file.second.end(),[](const auto& edit) {
                return edit.old_begin!=edit.new_begin || edit.old_end!=edit.new_end;
            });
        });
        std::vector<usize> dirty_ids(dirty.begin(),dirty.end());
        // Preserve the published previous revision; only the candidate is
        // copied/rebased. Comparison translates old source anchors on demand
        // rather than constructing a second deep copy of every IR body.
        const auto& baseline=old.program;
        auto candidate=baseline;
        auto instances=old.instances;
        auto state=old.state;
        const auto* comparison_translation=shifted?&translation:nullptr;
        if (shifted) {
            if (!rebase_program(candidate,translation,dirty,context.declarations.kind<Decl>()) ||
                !instances.rebase(translation)) return reject("cannot rebase resident program or instances");
            state=intermediate::ast_lowerer::rebase_replay(*old.state,translation);
            if (!state) return reject("cannot rebase resident semantic state");
        }
        auto replay_context=context;
        core::Diagnostics replay_diagnostics;
        intermediate::ast_lowerer lowerer(replay_context,sources,replay_diagnostics,instances,candidate);
        std::vector<Function::ID> rebuilt;
        std::string lowering_failure;
        if (!lowerer.replay_bodies(*state,dirty_ids,stop,rebuilt,&lowering_failure)) return reject("body replay: " + lowering_failure);
        if (replay_diagnostics.has_errors() || replay_diagnostics.has_warnings() || replay_diagnostics.has_information()) return reject("body replay produced diagnostics");
        if (candidate.classes.size()!=baseline.classes.size() ||
            !std::equal(baseline.classes.begin(),baseline.classes.end(),candidate.classes.begin(),
                [&](const auto& a,const auto& b){return same_class(a,b,comparison_translation);}) ||
            candidate.functions.size()!=baseline.functions.size() ||
            candidate.globals!=baseline.globals || candidate.named_storage.size()!=baseline.named_storage.size() ||
            candidate.startup_functions!=baseline.startup_functions ||
            candidate.thread_local_slots!=baseline.thread_local_slots ||
            candidate.thread_local_accessors!=baseline.thread_local_accessors ||
            candidate.attribute_values.size()!=baseline.attribute_values.size() ||
            candidate.entity_attributes.size()!=baseline.entity_attributes.size()) return reject("semantic declaration or storage shape changed");
        for (usize i=0;i<candidate.functions.size();++i) {
            const auto& before=baseline.functions[i]; const auto& after=candidate.functions[i];
            if (!same_interface(before,after,comparison_translation)) return reject("function interface changed: " + std::string(sources.identifier_table().find(after.name)));
            if (std::find(rebuilt.begin(),rebuilt.end(),after.id)==rebuilt.end() && !same_body(before,after,comparison_translation)) return reject("unchanged function body changed: " + std::string(sources.identifier_table().find(after.name)));
        }
        for (usize i=0;i<candidate.named_storage.size();++i) {
            const auto& a=candidate.named_storage[i]; const auto& b=baseline.named_storage[i];
            if (a.name!=b.name || a.import_library!=b.import_library || a.dynamic_import!=b.dynamic_import ||
                a.native_symbol!=b.native_symbol || a.external!=b.external) return reject("named storage changed");
        }
        for (usize i=0;i<candidate.attribute_values.size();++i) {
            const auto& a=candidate.attribute_values[i]; const auto& b=baseline.attribute_values[i];
            if (a.kind!=b.kind || a.type!=b.type || a.content!=b.content || a.entries!=b.entries) return reject("attribute value changed");
        }
        for (usize i=0;i<candidate.entity_attributes.size();++i) {
            const auto& a=candidate.entity_attributes[i]; const auto& b=baseline.entity_attributes[i];
            if (a.entity!=b.entity || a.key!=b.key || a.value!=b.value || !span_equal(b.span,a.span,comparison_translation)) return reject("attribute target changed");
        }
        // No other query's published product or dependency set was changed.
        // Keep the original reusable semantic maps, updating only body IR.
        return Result{std::move(candidate),std::move(instances),state,bodies_count-rebuilt.size(),rebuilt.size(),std::move(rebuilt),std::move(current_bodies)};
    }

    static usize function_charge(const Function& fn) {
        usize charge=sizeof(Function)+fn.parameters.size()*sizeof(Function::Parameter);
        for(const auto& block:fn.blocks) {
            charge+=sizeof(Function::BasicBlock)+block.instructions.size()*sizeof(Function::Instruction);
            for(const auto& op:block.instructions)
                charge+=op.arguments.size()*sizeof(intermediate::Value::ID)+op.string_literal.size()+op.integer.size();
        }
        return charge;
    }

    // Retention is bounded across targets. Commit only from a successfully
    // validated, uncancelled pass. Input snapshots remain immutable.
    struct Retention { usize bytes{}; bool stored{}; usize ast_bytes{}; };
    Retention publish(std::shared_ptr<IdentifierTable> names, intermediate::Program&& program,
        Instantiator&& instances, std::shared_ptr<const ReplayState> state,
        const Context& context, const frontend::SourceFileTable& sources, DocumentStore::Capture&& inputs,
        std::shared_ptr<const RetainedAST> ast = {}, Result* replay = nullptr, std::vector<NativeTest> tests = {},
        const core::ReclaimResident& reclaim = {}) {
        if (!state) return {};
        auto editable=replay?std::move(replay->editable):bodies(context,sources,check_receivers);
        std::vector<Source> files;
        usize charge=0;
        for (const auto& file:sources.all()) {
            charge+=file->contents.size();
            files.push_back({file->canonical_path,file->contents,
                !file->imported_library_source&&!file->interface_only&&!file->private_generated_source&&!file->foreign_source,file->warning_suppressions});
        }
        for (const auto& [path,input]:inputs.inputs) if (input.contents) charge+=input.contents->size();
        std::vector<usize> function_charges;
        if(replay&&last&&last->function_charges.size()==program.functions.size()) {
            function_charges=last->function_charges;
            for(auto id:replay->changed)if(id&&id.index()<program.functions.size())
                function_charges[id.index()]=function_charge(program.functions[id.index()]);
        } else {
            function_charges.reserve(program.functions.size());
            for(const auto& function:program.functions)function_charges.push_back(function_charge(function));
        }
        for(auto bytes:function_charges)charge+=bytes;
        charge+=function_charges.capacity()*sizeof(usize);
        for (const auto& test : tests) {
            charge += sizeof(NativeTest) + test.name.size();
            for (const auto& type : test.raised_types) charge += sizeof(std::string) + type.size();
        }
        charge+=program.classes.size()*sizeof(Class)+instances.requests().size()*sizeof(intermediate::instantiation::InstanceRequest);
        // Reserve headroom for maps, vectors, template argument identities and
        // retained symbol storage rather than treating raw IR bytes as total.
        const auto limit = core::ResidentBudget::limit();
        if (charge > limit / 2) { clear(); return {charge * 2, false}; }
        charge *= 2;
        if (ast && ast->charge > limit - charge) ast.reset();
        usize ast_bytes = ast ? ast->charge : 0;
        charge += ast_bytes;
        clear();
        bool admitted = core::ResidentBudget::acquire(charge);
        // Prefer useful semantic state to the optional AST snapshot; free an
        // inactive target only after this target's optional tier is dropped.
        if (!admitted && ast) {
            charge -= ast_bytes;
            ast_bytes = 0;
            ast.reset();
            admitted = core::ResidentBudget::acquire(charge);
        }
        if (!admitted && !core::ResidentBudget::acquire(charge, reclaim)) return {charge, false};
        try {
            last=std::make_shared<const Snapshot>(std::move(names),std::move(program),std::move(instances),std::move(state),std::move(ast),
                std::move(editable),std::move(files),std::move(inputs),charge,std::move(function_charges),std::move(tests));
        } catch (...) { core::ResidentBudget::release(charge); return {charge,false}; }
        return {charge,true,ast_bytes};
    }
};

} // namespace driver
