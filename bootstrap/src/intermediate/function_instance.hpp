#pragma once

#include "frontend/ast/context.hpp"
#include "intermediate/function.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/statement_lowering.hpp"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace intermediate {

struct FunctionBuild {
    struct DispatchTarget {
        Function::BasicBlock::ID origin;
        Function::BasicBlock::ID continuation;
        usize scope_depth {};
        Type type;
        Value::ID storage;
        bool has_expected {};
        bool reached {};
        bool construction {};
    };
    std::vector<DispatchTarget> dispatch_targets;
    struct LoopTargets {
        Function::BasicBlock::ID break_target;
        Function::BasicBlock::ID continue_target;
        usize scope_depth{};
        bool switch_target {};
        Function::BasicBlock::ID fallthrough_target;
        usize expression_temporary_floor{};
    };

    Function function;
    // Number of instructions prepended to the entry block by generated
    // hidden-temporary setup. Earlier declaration slices relocate with
    // that prefix, exactly as existing lifetime endpoints do.
    usize entry_prefix_growth{};
    Type ordinary_return_type;
    bool deduce_lambda_result{};
    bool deduced_lambda_result{};
    usize expression_depth{};
    usize expression_temporary_floor{};
    // Scope index of each active associated receiver, innermost last.
    struct AssociatedScope {
        usize index;
        bool permits_exit;
    };
    std::vector<AssociatedScope> associated_scopes;
    struct ExpressionTemporary {
        Type type;
        Value::ID pointer_slot; // direct trivial address if active_flag is absent
        Value::ID active_flag; // absent for proof-only trivial cleanup
        usize scope_depth{};
        usize binding_count{};
    };
    std::vector<ExpressionTemporary> expression_temporaries;
    std::unordered_map<Value::ID, Value::ID, Value::ID::Hash> associated_temporaries;
    std::vector<Type> failure_types;
    std::vector<Type>* failure_probe {};
    bool terminate_escaping_failure{};
    bool infer_failures {};
    std::vector<Type>* result_probe {};
    bool infer_results {};
    SourceSpan failure_capture{};
    bool arrow_dispatch_active{};
    struct CapturedArrowFailure {
        Type type;
        Value::ID payload;
        Function::BasicBlock::ID block;
    };
    std::vector<CapturedArrowFailure> captured_arrow_failures;
    Function::BasicBlock::ID arrow_capture_origin;
    std::unordered_set<Value::ID, Value::ID::Hash> mixed_arrow_outcomes;
    struct ConstructedMember { Type type; Value::ID address; };
    std::vector<ConstructedMember> constructed_members;
    struct ConstructorOutcome { Type type; Value::ID address; bool placement; };
    std::unordered_map<Value::ID, ConstructorOutcome, Value::ID::Hash> constructor_outcomes;
    std::unordered_set<Value::ID, Value::ID::Hash> raised_outcomes;
    // Successful value construction keeps its original designation.
    std::unordered_map<Value::ID, Value::ID, Value::ID::Hash> construction_storage;
    struct PreferredConstruction { SourceSpan span; Type type; Value::ID address; };
    std::optional<PreferredConstruction> preferred_construction;
    // Loads of existing objects are designations converted to values, not newly
    // constructed temporaries. Check the copy rule only at ownership boundaries.
    std::unordered_map<Value::ID, Value::ID, Value::ID::Hash> designated_values;
    std::unordered_set<Value::ID, Value::ID::Hash> readonly_designations;
    SourceSpan raise_operand{};
    std::unordered_set<Value::ID, Value::ID::Hash> failure_storage;
    std::vector<std::vector<LocalBinding>> scopes;
    // (AST scope index, semantic scope depth); non-AST scopes are not eligible.
    std::vector<std::pair<usize, usize>> debug_scope_stack;
    usize lookup_scope_floor{};
    std::unordered_map<IdentifierTable::Symbol, std::vector<IdentifierTable::Symbol>, IdentifierTable::Symbol::Hash> parameter_packs;
    std::unordered_map<Value::ID, Type, Value::ID::Hash> value_types;
    std::vector<frontend::ast::TemplateParameterList::Parameter> template_parameters;
    std::vector<instantiation::TemplateArgument> template_arguments;
    // Stable lexical expansion identity, including repeated equal pack elements.
    std::vector<std::pair<IdentifierTable::Symbol, usize>> meta_expansion_path;
    frontend::ast::decl::Class::ID owner_class;
    std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
    bool readonly_receiver{};
    bool discardable_root{};
    u32 next_value{1};
    Function::BasicBlock::ID current_block;
    std::vector<LoopTargets> loop_targets;
    bool root_block_pending{true};
    frontend::ast::Expression::ID temporary_scope_root;
};

struct DefaultArgumentScope {
    FunctionBuild& build;
    usize previous;
    // A default expression is evaluated in the calling function. Nested
    // defaults inherit its outer call site, but a separately instantiated
    // function body must never borrow that source context.
    inline static thread_local const FunctionBuild* active_build{};
    inline static thread_local SourceSpan active_site{};
    const FunctionBuild* previous_build;
    SourceSpan previous_site;
    explicit DefaultArgumentScope(FunctionBuild& state, SourceSpan call_site)
        : build(state), previous(state.lookup_scope_floor),
          previous_build(active_build), previous_site(active_site) {
        build.lookup_scope_floor = build.scopes.size();
        if (active_build != &state || !active_site.file) active_site = call_site;
        active_build = &state;
    }
    ~DefaultArgumentScope() {
        build.lookup_scope_floor = previous;
        active_build = previous_build;
        active_site = previous_site;
    }
    static SourceSpan caller(const FunctionBuild& state, SourceSpan ordinary_site) {
        return active_build == &state && active_site.file ? active_site : ordinary_site;
    }
};

} // namespace intermediate
