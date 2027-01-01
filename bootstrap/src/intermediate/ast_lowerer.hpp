#pragma once

#include "core/diagnostic.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/new.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/visibility_cache.hpp"
#include "intermediate/expression_lowering.hpp"
#include "intermediate/function_instance.hpp"
#include "intermediate/lvalue_lowering.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/program.hpp"
#include "intermediate/type_resolution.hpp"

#include <span>
#include <stop_token>
#include <optional>
#include <unordered_map>
#include <vector>

namespace intermediate {

using instantiation::CanonicalType;
using instantiation::InstanceKey;
using instantiation::InstanceRequest;
using instantiation::Instantiator;
using instantiation::TemplateArgument;

class ast_lowerer {
public:
    ast_lowerer(frontend::ast::ast_context& context, frontend::SourceFileTable& sources,
                core::Diagnostics& diagnostics, intermediate::instantiation::Instantiator& instantiator,
                Program& program);

    // A replay belongs to one failed ordinary root. Its partial IR is never
    // a compilation result; only the out-of-band outcome is inspected.
    struct DiagnosticReplay {
        enum class Outcome { unavailable, error, frontier, complete, cancelled };
        InstanceKey root;
        std::vector<frontend::ast::Statement::ID> failed;
        const core::Error& original;
        Outcome outcome{Outcome::unavailable};
        frontend::ast::Statement::ID statement{};
        std::optional<core::Error> error;
    };
    void set_diagnostic_replay(DiagnosticReplay& replay) { diagnostic_replay = &replay; }

    using RootFilter = std::function<bool(const Program&, const instantiation::InstanceKey&)>;
    // Finalize already-lowered roots before the Program is moved. A finalizer
    // may request further instances through ordinary lowering operations.
    using Finalize = std::function<core::Result<void>(ast_lowerer&, Program&)>;
    core::Result<Program> lower(std::stop_token stop = {}, const RootFilter& retain_root = {}, const Finalize& finalize = {});
    // Owned, pointer-free query products. Source/AST arenas are revision-local.
    struct ReplayState;
    std::shared_ptr<const ReplayState> capture_replay() const;
    static std::shared_ptr<const ReplayState> rebase_replay(const ReplayState& previous,const SourceRebase& translation);
    bool replay_bodies(const ReplayState& previous, std::span<const usize> dirty_declarations,
        std::stop_token stop, std::vector<Function::ID>& rebuilt, std::string* rejection = nullptr);


    struct TestOutcomeAdapter {
        Function::ID status_function;
        std::vector<std::string> raised_types;
    };
    core::Result<TestOutcomeAdapter> lower_native_test_status(Function::ID test, SourceSpan span);
    struct TestHarnessLifecycle { Function::ID initialize, destroy; };
    core::Result<TestHarnessLifecycle> lower_native_test_harness(Class::ID type, Class::ID parent, SourceSpan span);

private:
    friend struct ClassInstance;
    friend struct lifetime_lowering;

    frontend::ast::ast_context& context;
    frontend::SourceFileTable& sources;
    core::Diagnostics& diagnostics;
    intermediate::instantiation::Instantiator& instantiator;
    Program& program;
    std::stop_token cancellation;
    DiagnosticReplay* diagnostic_replay{};
    core::Result<void> lower_recovery_body(FunctionBuild& build,
        const frontend::ast::decl::Function& declaration, DiagnosticReplay& replay);
    SourceSpan instantiation_lookup{};
    std::span<const SourceSpan> dependent_formation_context{};
    std::span<const TemplateArgument> active_dependent_arguments{};
    struct DependentArgumentsGuard {
        std::span<const TemplateArgument>& slot;
        std::span<const TemplateArgument> previous;
        DependentArgumentsGuard(std::span<const TemplateArgument>& slot, std::span<const TemplateArgument> next)
            : slot(slot), previous(slot) { slot = next; }
        ~DependentArgumentsGuard() { slot = previous; }
    };
    struct FormationContextGuard {
        std::span<const SourceSpan>& slot;
        std::span<const SourceSpan> previous;
        FormationContextGuard(std::span<const SourceSpan>& slot, std::span<const SourceSpan> next)
            : slot(slot), previous(slot) { slot = next; }
        ~FormationContextGuard() { slot = previous; }
    };
    std::vector<SourceSpan> formation_context(SourceSpan span) const;
    bool dependent_class_visible(Class::ID id, SourceSpan use) const;
    void record_dependent_class(Class::ID id, SourceSpan use);
    void record_dependent_result(Type type, SourceSpan use);
    struct LookupGuard {
        SourceSpan& slot;
        SourceSpan previous;
        LookupGuard(SourceSpan& slot, SourceSpan next) : slot(slot), previous(slot) { slot = next; }
        ~LookupGuard() { slot = previous; }
        LookupGuard(const LookupGuard&) = delete;
    };
    SourceSpan usage_lookup(SourceSpan span) const {
        return instantiation_lookup.file ? instantiation_lookup : span;
    }
    std::pair<InstanceRequest::ID, bool> request_instance(InstanceKey key, SourceSpan span = {});
    bool alias_is_visible(const frontend::ast::TypeAlias& alias, SourceSpan span) const;
    bool type_syntax_depends_on_parameters(frontend::ast::Type::ID type, TypeSubstitution substitution) const;
    bool specialization_visible_at_formation(frontend::ast::Declaration::ID declaration) const;
    core::Result<std::optional<Type>> resolve_member_class(Type owner, IdentifierTable::Symbol member,
        SourceSpan span, bool require_definition, bool dependent_owner = false);
    struct DependentMemberClass {
        Class::ID id;
        SourceSpan formation;
        SourceSpan lexical_scope;
    };
    std::vector<DependentMemberClass> dependent_member_classes;
    bool selected_member_alias_visible(const frontend::ast::TypeAlias& alias,
        const ClassDefinition& owner, SourceSpan span, bool dependent_owner) const;
    struct LambdaCapture {
        frontend::ast::expr::Lambda::Capture syntax;
        Type storage_type;
        bool readonly{};
    };
    struct LambdaInstance {
        std::vector<Type> parameters;
        std::vector<TemplateArgument> arguments;
        bool mutable_receiver{};
        Function::ID function;
    };
    struct LambdaClosure {
        Class::ID type;
        SourceSpan enclosing_lookup;
        bool enclosing_readonly_receiver{};
        frontend::ast::Expression::ID expression;
        std::vector<LambdaCapture> captures;
        std::vector<frontend::ast::TemplateParameterList::Parameter> enclosing_parameters;
        std::vector<TemplateArgument> enclosing_arguments;
        frontend::ast::decl::Class::ID owner;
        std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
        std::vector<LambdaInstance> instances;
        std::vector<std::pair<IdentifierTable::Symbol, usize>> meta_expansion_path;
    };
    std::deque<LambdaClosure> lambda_closures;
    core::Result<Value::ID> lower_union_initializer(FunctionBuild& build, frontend::ast::Expression::ID expression, Type target);
    core::Result<Value::ID> lower_expression_body(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    core::Result<Value::ID> lower_initializer_list(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    std::optional<usize> initializer_list_conversion_rank(FunctionBuild& caller, frontend::ast::Expression::ID expression, Type target);
    core::Result<Type> array_type(Type element, usize count, SourceSpan use_span);
    Value::ID allocate_construction_storage(FunctionBuild& build, Type type, SourceSpan span, bool failure_storage = false);
    core::Result<Value::ID> lower_associated_block(FunctionBuild& build, frontend::ast::Expression::ID expression);
    void consume_associated_value(FunctionBuild& build, Value::ID value, SourceSpan span);
    Value::ID register_expression_temporary(FunctionBuild& build, Type type, Value::ID address, SourceSpan span);
    core::Result<void> cleanup_expression_temporary(FunctionBuild& build, const FunctionBuild::ExpressionTemporary& temporary, SourceSpan span);
    core::Result<void> cleanup_expression_temporaries(FunctionBuild& build, SourceSpan span, bool clear);
    const LambdaClosure* find_lambda(Type type) const;
    LambdaClosure* find_lambda(Type type);
    core::Result<Value::ID> lower_lambda(FunctionBuild& build, frontend::ast::Expression::ID expression);
    core::Result<Value::ID> lower_lambda_call(FunctionBuild& build, Value::ID callee,
        std::span<const frontend::ast::Expression::ID> arguments, SourceSpan span,
        bool mutable_receiver = false, std::span<const frontend::ast::Type::ID> explicit_arguments = {});
    bool supported_lambda_pointer(Type target) const;
    core::Result<Value::ID> lambda_address(FunctionBuild& build, Type closure, Type target, SourceSpan span);
    core::Result<Function::ID> compile_lambda(LambdaClosure& closure, std::vector<Type> parameter_types,
        std::vector<TemplateArgument> arguments, bool mutable_receiver, std::string native_abi = {});
    core::Result<std::pair<std::vector<Type>, std::vector<TemplateArgument>>> lambda_signature(
        const LambdaClosure& closure, std::span<const Type> actual, std::span<const Type> explicit_types, SourceSpan span);
    std::vector<Function::ID> instance_to_function;
    ClassInstanceSlots instance_to_class;

    // Function and class declaration names are fixed by AST construction
    // before lowering; instance creation adds IR entities, not AST declarations.
    // Buckets preserve declaration-pool order and cache no visibility decisions.
    struct DeclarationNames {
        std::unordered_map<IdentifierTable::Symbol, std::vector<usize>, IdentifierTable::Symbol::Hash> by_name;
        template<typename Pool>
        explicit DeclarationNames(const Pool& declarations) {
            for (usize index = 0; index < declarations.size(); ++index)
                by_name[declarations[index].name].push_back(index);
        }
        std::span<const usize> find(IdentifierTable::Symbol name) const {
            auto found = by_name.find(name);
            if (found == by_name.end()) return {};
            return found->second;
        }
    };
    const DeclarationNames function_names, class_names;
    const frontend::VisibilityCache visibility;

    // Canonical declaration per target-wide class identity; visibility remains file-local.
    std::vector<frontend::ast::decl::Class::ID> canonical_classes;
    struct ClassSelection {
        frontend::ast::decl::Class::ID primary, selected;
        std::vector<TemplateArgument> arguments, bindings;
        bool formation_selected{};
    };
    std::vector<ClassSelection> class_selections;
    core::Result<ClassSelection> select_class_specialization(frontend::ast::decl::Class::ID primary,
        const std::vector<TemplateArgument>& arguments, SourceSpan span, bool dependent);
    core::Result<TemplateArgument> resolve_value_argument(frontend::ast::Type::ID syntax,
        Type expected, TypeSubstitution substitution, SourceSpan span);
    core::Result<TemplateArgument> resolve_value_argument(frontend::ast::Type::ID syntax,
        Type expected, TypeSubstitution substitution, SourceSpan span, bool default_argument);
    core::Result<TemplateArgument> resolve_template_default(const frontend::ast::TemplateParameterList::Parameter& parameter,
        TypeSubstitution substitution);
    const ClassSelection* selected_class(frontend::ast::decl::Class::ID declaration,
        std::span<const TemplateArgument> bindings) const;
    core::Result<void> index_class_identities();
    core::Result<EntityIdentity> canonical_attribute_entity(const frontend::ast::EntitySite& site);
    core::Result<void> register_entity_attribute(const frontend::ast::EntitySite& site,
        AttributeValue::ID key, AttributeValue::ID value, SourceSpan span);
    bool same_function_signature(const CandidateMatch& lhs, const CandidateMatch& rhs);
    core::Result<frontend::ast::decl::Class::ID> lookup_class(IdentifierTable::Symbol name,
        SourceSpan span, bool require_definition) const;
    std::string diagnostic_type(Type type) const;
    Function::ID ensure_function_slot(intermediate::instantiation::InstanceRequest::ID request);
    core::Result<void> lower_instance(intermediate::instantiation::InstanceRequest::ID request,
        std::vector<Type>* failure_probe = nullptr, std::vector<Type>* result_probe = nullptr);
    struct FailureInference {
        std::vector<Type> inferred;
        std::vector<Type> ordinary;
        std::vector<InstanceRequest::ID> dependencies;
        usize round {};
        bool active {};
        bool stable {};
    };
    std::unordered_map<InstanceKey, FailureInference, InstanceKey::Hash> inferred_failures;
    usize inference_round {};
    usize inference_generation {};
    bool inference_running {};
    core::Result<FailureInference*> infer_interfaces(const frontend::ast::decl::Function& declaration,
        TypeSubstitution substitution, SourceSpan span);
    core::Result<std::vector<Type>> infer_failure_set(const frontend::ast::decl::Function& declaration,
        TypeSubstitution substitution, SourceSpan span);
    core::Result<void> probe_failure_set(const InstanceKey& key, FailureInference& state, SourceSpan span);
    void include_inferred_result(FunctionBuild& build, Type type);
    core::Result<void> include_inferred_failure(FunctionBuild& build, Type type, SourceSpan span);
    void record_discardable_operation(FunctionBuild& build, SourceSpan span, bool discardable);
    core::Result<void> lower_unused_expression(FunctionBuild& build, frontend::ast::Expression::ID expression);
    core::Result<void> lower_unused_expression_body(FunctionBuild& build, frontend::ast::Expression::ID expression);
    core::Result<void> emit_return(FunctionBuild& build, Value::ID value, SourceSpan span, usize failure_index = 0);
    core::Result<void> lower_raise(FunctionBuild& build, frontend::ast::Expression::ID expression, SourceSpan span);
    core::Result<Type> resolve_transport(const frontend::ast::decl::Function& declaration, Type ordinary,
        TypeSubstitution substitution, SourceSpan span, const std::vector<Type>* provisional = nullptr);
    core::Result<Value::ID> split_captured_arrow_outcome(FunctionBuild& build, Value::ID outcome, SourceSpan span);
    core::Result<Value::ID> merge_captured_arrow_outcomes(FunctionBuild& build, Value::ID ordinary, SourceSpan span);
    core::Result<Value::ID> finish_call(FunctionBuild& build, Value::ID value, Type transport, Type ordinary, SourceSpan span, Value::ID failed_storage = {});
    core::Result<void> lower_return(FunctionBuild& build, frontend::ast::Expression::ID expression, SourceSpan span);
    core::Result<void> lower_statement(FunctionBuild& build, frontend::ast::Statement::ID statement);
    core::Result<void> lower_variable(FunctionBuild& build, const frontend::ast::decl::Variable& variable, SourceSpan span);
    core::Result<void> lower_variable_body(FunctionBuild& build, const frontend::ast::decl::Variable& variable, SourceSpan span);
    core::Result<void> lower_shared_variable(FunctionBuild& build, const frontend::ast::decl::Variable& variable, SourceSpan span);
    core::Result<void> lower_global_variables();
    struct EvaluatedConstant {
        Type type;
        std::string integer;
        std::optional<PointerConstant> pointer;
        std::vector<InstanceRequest::ID> dependencies;
    };
    usize constant_operator_depth{};
    usize constant_function_depth{};
    usize constant_function_steps{};
    core::Result<std::optional<EvaluatedConstant>> lookup_enum_constant(IdentifierTable::Symbol name,
        IdentifierTable::Symbol enclosing, SourceSpan span);
    core::Result<EvaluatedConstant> evaluate_constant_operator(frontend::Token::Kind operation,
        std::span<const EvaluatedConstant> operands, IdentifierTable::Symbol enclosing, SourceSpan span);

    std::vector<std::optional<EvaluatedConstant>> constant_values;
    std::vector<bool> evaluating_constants;
    core::Result<std::optional<usize>> lookup_constant(IdentifierTable::Symbol name, IdentifierTable::Symbol enclosing, SourceSpan span);
    core::Result<EvaluatedConstant> evaluate_constant(usize index);
    core::Result<usize> pack_cardinality(IdentifierTable::Symbol name,
        TypeSubstitution substitution, SourceSpan span) const;
    core::Result<EvaluatedConstant> evaluate_constant_expression(frontend::ast::Expression::ID expression,
        Type target, IdentifierTable::Symbol enclosing, TypeSubstitution substitution, SourceSpan span, SourceSpan dependent_lookup = {},
        std::span<const std::pair<IdentifierTable::Symbol, EvaluatedConstant>> locals = {},
        const frontend::ast::AttributeOccurrence* attribute = nullptr,
        const FunctionBuild* runtime_caller = nullptr);
    core::Result<IdentifierTable::Symbol> evaluate_identifier(frontend::ast::Expression::ID expression,
        IdentifierTable::Symbol enclosing, TypeSubstitution substitution, SourceSpan span);
    core::Result<void> validate_constants();
    core::Result<void> validate_attributes();
    // Program/thread storage belongs to the semantic specialization, not to
    // a separately lowered implementation of its body at a lookup use site.
    struct SharedStorage {
        frontend::ast::Declaration::ID function;
        SourceSpan declaration;
        std::vector<TemplateArgument> arguments;
        std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
        std::vector<std::pair<IdentifierTable::Symbol, usize>> meta_expansion_path;
        bool readonly_receiver{};
        usize guard_slot{};
        usize value_slot{};
    };
    std::vector<SharedStorage> shared_storage;
    core::Result<void> promote_program_storage(FunctionBuild& build, LocalBinding& binding, usize slot, SourceSpan span,
        bool thread_local_storage = false);
    Value::ID global_address(FunctionBuild& build, usize slot, Type type, SourceSpan span);
    core::Result<std::optional<LValue>> lookup_global(FunctionBuild& build, IdentifierTable::Symbol name, SourceSpan span);
    core::Result<void> lower_for_statement(FunctionBuild& build, frontend::ast::Statement::ID statement);
    core::Result<bool> lower_trivial_lifetime_range(FunctionBuild& build, frontend::ast::Statement::ID statement);
    bool is_void_initializer(frontend::ast::Expression::ID expression) const;
    core::Result<void> lower_switch_statement(FunctionBuild& build, frontend::ast::Statement::ID statement);
    core::Result<void> lower_while_statement(FunctionBuild& build, frontend::ast::Statement::ID statement);
    core::Result<void> lower_object_construction(FunctionBuild& build,
        const frontend::ast::decl::Variable& variable, Type type, SourceSpan span);
    core::Result<Value::ID> emit_constructor_call(FunctionBuild& build,
        const frontend::ast::decl::Function& constructor, TypeSubstitution substitution,
        Function::ID callee, std::vector<Value::ID> arguments, Type result_type, bool placement, SourceSpan span,
        std::optional<SourceSpan> dependent_result_formation = {});
    core::Result<Value::ID> lower_class_constructor_call(FunctionBuild& build,
        const frontend::ast::expr::Call& call, SourceSpan span, std::optional<Type> resolved = {});
    core::Result<Value::ID> lower_member_call(FunctionBuild& build,
        const frontend::ast::expr::Call& call, SourceSpan span, Type constructed = {}, Value::ID destination = {},
        Type construction_result = {}, bool placement = false,
        std::optional<LValue> resolved_receiver = {}, bool operator_notation = false);
    core::Result<Value::ID> lower_class_conversion(FunctionBuild& build, Value::ID operand, Type target, SourceSpan span, bool implicit = false);
    core::Result<frontend::ast::decl::Function::ID> select_conversion_function(Type source, Type target, SourceSpan span, bool implicit);
    core::Result<std::vector<Type>> default_construction_failures(Type type, SourceSpan span);
    core::Result<Value::ID> lower_generated_default(FunctionBuild& build, Type type, SourceSpan span);
    core::Result<Value::ID> lower_value_initialization(FunctionBuild& build, Type type, SourceSpan span);
    core::Result<Value::ID> lower_placement_construction(FunctionBuild& build,
        const frontend::ast::expr::New& construction, SourceSpan span);
    core::Result<Value::ID> lower_result_dispatch(FunctionBuild& build,
        const frontend::ast::expr::ResultDispatch& dispatch, SourceSpan span, Type expected = {});
    core::Result<void> lower_yield(FunctionBuild& build, frontend::ast::Expression::ID expression, SourceSpan span);
    core::Result<void> emit_dispatch_yield(FunctionBuild& build, Value::ID value, SourceSpan span, bool finish_expression = false);
    void free_failure_storage(FunctionBuild& build, Value::ID address, SourceSpan span);
    core::Result<Value::ID> dispatch_result(FunctionBuild& build, const frontend::ast::expr::ResultDispatch& dispatch, Value::ID result, SourceSpan span, Type expected = {});
    core::Result<Value::ID> lower_result_payload(FunctionBuild& build, Value::ID result,
        Type result_type, usize alternative_index, SourceSpan span);
    frontend::Token::Kind reference_kind(frontend::ast::Type::ID type) const;
    void initialize_destruction_flag(FunctionBuild& build, LocalBinding& binding, SourceSpan span);
    void set_destruction_flag(FunctionBuild& build, Value::ID flag, bool live, SourceSpan span);
    core::Result<Value::ID> lower_explicit_destruction(FunctionBuild& build, const frontend::ast::expr::Call& call, SourceSpan span);
    core::Result<void> destroy_unused_value(FunctionBuild& build, Value::ID value, SourceSpan span);
    core::Result<void> destroy_result_alternative(FunctionBuild& build, Value::ID result, Type type,
        usize index, Type alternative, SourceSpan span);
    core::Result<void> destroy_object(FunctionBuild& build, Type type, Value::ID address, SourceSpan span);
    enum class ResultLifetimeOperation { Copy, Move, Destroy };
    core::Result<void> result_lifetime(FunctionBuild& build, Type type, Value::ID destination, Value::ID source,
        SourceSpan span, ResultLifetimeOperation operation);
    core::Result<frontend::ast::decl::Function::ID> move_constructor(Type type, SourceSpan span);
    core::Result<std::vector<Type>> move_failures(Type type, SourceSpan span);
    core::Result<Value::ID> move_object_outcome(FunctionBuild& build, Type type, Value::ID destination, Value::ID source, SourceSpan span);
    core::Result<Value::ID> finish_move(FunctionBuild& build, Type type, Value::ID destination, Value::ID source, SourceSpan span, bool placement = false);
    core::Result<void> move_object(FunctionBuild& build, Type type, Value::ID destination, Value::ID source, SourceSpan span);
    core::Result<frontend::ast::decl::Function::ID> copy_constructor(Type type, SourceSpan span);
    core::Result<bool> implicit_copyable(Type type, SourceSpan span);
    core::Result<Value::ID> copy_object(FunctionBuild& build, Type type, Value::ID destination, Value::ID source,
        SourceSpan span, bool placement = false, bool subobject = false);
    core::Result<Value::ID> copy_value(FunctionBuild& build, Type type, Value::ID source, SourceSpan span);
    core::Result<std::optional<LValue>> copy_source(FunctionBuild& build, frontend::ast::Expression::ID expression, Type type);
    core::Result<Value::ID> copy_for_value(FunctionBuild& build, Value::ID value, SourceSpan span);
    core::Result<LValue> relocate_location(FunctionBuild& build, frontend::ast::Expression::ID operand, bool explicit_lifetime_end = false, bool consuming_call = false);
    core::Result<void> complete_class(Type type, SourceSpan span);
    core::Result<void> destroy_local_binding(FunctionBuild& build, const LocalBinding& binding, SourceSpan span);
    core::Result<void> lower_scope_destruction(FunctionBuild& build, usize first_scope, SourceSpan span);
    core::Result<void> lower_transfer_destruction(FunctionBuild& build, usize first_scope, usize first_temporary, SourceSpan span);
    core::Result<void> propagate_result_alternative(FunctionBuild& build, Value::ID result,
        Type result_type, usize alternative_index, SourceSpan span);
    core::Result<Value::ID> lower_unary_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    core::Result<Value::ID> lower_abstract_field(FunctionBuild& build,
        frontend::ast::Expression::ID member, frontend::ast::Expression::ID assigned = {});
    core::Result<Value::ID> lower_binary_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    core::Result<Value::ID> lower_conversion_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    core::Result<Value::ID> lower_call_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    core::Result<frontend::ast::Expression::ID> expand_literal_function(FunctionBuild& build, frontend::ast::Expression::ID expression);
    core::Result<Value::ID> lower_expression_raw(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected);
    core::Result<Value::ID> lower_expression(FunctionBuild& build, frontend::ast::Expression::ID expression,
                                             Type expected = Type{});
    // Either an existing designation or a once-evaluated rvalue receiver.
    // Raw pointer/array indexing reuses the same receiver if no overload applies.
    struct SubscriptReceiver {
        std::optional<LValue> designation;
        Value::ID evaluated{};
    };
    core::Result<std::optional<Value::ID>> lower_class_subscript(FunctionBuild& build, frontend::ast::Expression::ID expression,
        SubscriptReceiver& receiver);
    core::Result<LValue> operator_receiver(FunctionBuild& build, Value::ID value, SourceSpan span);
    core::Result<Value::ID> lower_class_increment(FunctionBuild& build, const LValue& location,
        frontend::Token::Kind operation, bool postfix, SourceSpan span);
    core::Result<Value::ID> lower_pointer_operator(FunctionBuild& build, Value::ID value, const char* name, SourceSpan span);
    core::Result<Value::ID> lower_dereference(FunctionBuild& build, Value::ID value, SourceSpan span);
    core::Result<LValue> lower_arrow_receiver(FunctionBuild& build, frontend::ast::Expression::ID expression, SourceSpan span);
    core::Result<Value::ID> read_designation(FunctionBuild& build, Value::ID value, SourceSpan span);
    core::Result<LValue> lower_lvalue(FunctionBuild& build, frontend::ast::Expression::ID expression,
        std::optional<LValue> resolved_member = {}, const SubscriptReceiver* resolved_subscript = nullptr);
    SourceSpan type_definition(Type type) const;
    void describe_local(LocalBinding& binding, SourceSpan span, core::SemanticKind kind);
    void debug_binding(FunctionBuild& build, const LocalBinding& binding, usize parameter = 0, Function::ID direct_constructor = {}, bool generated_construction = false);
    void exclude_debug_binding(FunctionBuild& build, Value::ID address, bool nonconsuming_reference = false);
    core::Result<Value::ID> allocate_local(FunctionBuild& build, IdentifierTable::Symbol name, Type type,
                                           Value::ID initial_value, SourceSpan span);
    core::Result<CandidateMatch> select_free_bitwise_operator(frontend::Token::Kind operation,
        std::span<const Type> operands, IdentifierTable::Symbol enclosing, SourceSpan span);
    core::Result<Value::ID> lower_free_bitwise_operator(FunctionBuild& build, frontend::Token::Kind operation,
        std::span<const Value::ID> operands, SourceSpan span);
    struct CallArgument {
        frontend::ast::Expression::ID expression;
        LValue location;
        bool marked{};
        bool consuming{};
        IdentifierTable::Symbol function_name;
    };
    bool requires_explicit_argument_transfer(Type target, const CallArgument& argument);
    std::optional<usize> argument_conversion_rank(Type source, Type target, const CallArgument& argument, bool user_defined = true, FunctionBuild* caller = nullptr);
    struct ConstructorConversion {
        frontend::ast::decl::Function::ID declaration;
        Type parameter;
        std::vector<TemplateArgument> arguments;
        std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
    };
    core::Result<ConstructorConversion> select_implicit_constructor(Type source, Type target, SourceSpan span, const CallArgument* argument = nullptr);
    core::Result<Value::ID> lower_constructor_conversion(FunctionBuild& build, Value::ID operand, Type target,
        const ConstructorConversion& selected, SourceSpan span, LValue source_location = {}, Value::ID temporary_flag = {});
    void suggest_import(core::Error& error, SourceSpan definition, SourceSpan use, bool exported) const;
    core::Result<CallArgument> inspect_argument(FunctionBuild& build, frontend::ast::Expression::ID expression);
    core::Result<Value::ID> bind_call_reference(FunctionBuild& build, const CallArgument& argument,
        Type target, SourceSpan span);
    core::Result<std::optional<bool>> global_mutability(IdentifierTable::Symbol name,
        IdentifierTable::Symbol enclosing, frontend::ast::decl::Class::ID owner, SourceSpan span);
    std::vector<std::pair<IdentifierTable::Symbol, bool>> lexical_mutabilities(const FunctionBuild& build);
    core::Result<Type> resolve_body_type(FunctionBuild& build, frontend::ast::Type::ID type, SourceSpan span);
    core::Result<bool> qualifier_is_mutable(const frontend::ast::TypeSyntax& syntax,
        TypeSubstitution substitution, SourceSpan span);
    core::Result<std::vector<std::pair<IdentifierTable::Symbol, bool>>> signature_mutabilities(
        const frontend::ast::decl::Function& declaration, std::span<const std::pair<IdentifierTable::Symbol, bool>> initial);
    core::Result<std::vector<std::pair<IdentifierTable::Symbol, bool>>> deduce_mutabilities(
        const frontend::ast::decl::Function& declaration, std::span<const CallArgument> arguments, bool mutable_receiver);
    struct ExplicitFunctionSpecialization {
        frontend::ast::decl::Function::ID primary, specialization;
        std::vector<TemplateArgument> arguments;
    };
    std::vector<ExplicitFunctionSpecialization> function_specializations;
    std::optional<Type> c_variadic_argument_type(Type source, bool promote) const;
    core::Result<std::vector<CandidateMatch>> visible_candidates(frontend::ast::Expression::ID expression,
                                                                  const frontend::ast::expr::Call& call,
                                                                  std::span<const Type> argument_types, std::span<const CallArgument> designations, FunctionBuild* caller = nullptr);
    core::Result<const frontend::ast::NamedConcept*> lookup_concept(IdentifierTable::Symbol, SourceSpan) const;
    struct ActiveConcept {
        const frontend::ast::NamedConcept* declaration;
        std::vector<TemplateArgument> arguments;
        instantiation::LookupPoint lookup;
        usize negation_depth;
    };
    std::vector<ActiveConcept> active_concepts;
    struct ConceptKey {
        const frontend::ast::NamedConcept* declaration;
        std::vector<TemplateArgument> arguments;
        instantiation::LookupPoint lookup;
        bool operator==(const ConceptKey&) const = default;
        struct Hash {
            usize operator()(const ConceptKey& key) const noexcept {
                usize hash = std::hash<const frontend::ast::NamedConcept*>{}(key.declaration);
                instantiation::combine_hash(hash, key.lookup.file.index());
                instantiation::combine_hash(hash, key.lookup.offset);
                for (const auto& argument : key.arguments)
                    instantiation::combine_hash(hash, instantiation::hash_argument(argument));
                return hash;
            }
        };
    };
    std::unordered_map<ConceptKey, std::vector<core::SourceLabel>, ConceptKey::Hash> completed_concepts;
    usize concept_cache_epoch{};
    usize concept_cache_class_count{};
    usize concept_cache_function_count{};
    usize concept_layout_depth{};
    void invalidate_concepts() {
        completed_concepts.clear();
        ++concept_cache_epoch;
    }
    usize concept_negation_depth{};
    bool constraint_implies(const frontend::ast::decl::Function& left, const frontend::ast::decl::Function& right) const;
    core::Result<std::vector<core::SourceLabel>> unsatisfied_requirements(
        const frontend::ast::decl::Function& declaration, TypeSubstitution substitution);
    const frontend::ast::TypeSyntax* type_syntax(frontend::ast::Type::ID type) const;
    Type intern_function_signature(std::string abi, std::vector<Type> signature, u32 pointers);
    core::Result<Type> initializer_list_type(Type element, SourceSpan span);
    Type initializer_list_element(Type type) const;
    core::Result<std::pair<frontend::ast::Declaration::ID, Type>> select_function_address(IdentifierTable::Symbol name, Type expected, SourceSpan span);
    core::Result<Value::ID> lower_indirect_call(FunctionBuild& build, Value::ID callee,
        std::span<const frontend::ast::Expression::ID> arguments, SourceSpan span);
    core::Result<Value::ID> lower_function_address(FunctionBuild& build, IdentifierTable::Symbol name, Type expected, SourceSpan span);
    core::Result<Type> resolve_indexed_type(frontend::ast::Type::ID type, const frontend::ast::TypeSyntax& syntax,
        TypeSubstitution substitution, SourceSpan use_span);
    core::Result<Type> resolve_storage_type(frontend::ast::Type::ID type, TypeSubstitution substitution, SourceSpan use_span, bool ignore_suffixes = false);
    core::Result<Value::ID> bind_reference(FunctionBuild& build, frontend::ast::Expression::ID expression, Type target);
    core::Result<Value::ID> bind_reference_location(FunctionBuild& build, LValue location, Type target, SourceSpan span);
    core::Result<void> initialize_virtual_slots(FunctionBuild& build, Type type, Value::ID object, SourceSpan span);
    core::Result<Value::ID> virtual_slot_address(FunctionBuild& build, Type type, Value::ID object, const std::vector<usize>& path, SourceSpan span);
    std::optional<std::vector<usize>> public_base_path(Class::ID source, Class::ID target) const;
    core::Result<Value::ID> qualify_reference(FunctionBuild& build, Value::ID value, Type target, SourceSpan span);
    Value::ID snapshot_owned_local_address(FunctionBuild& build, Value::ID address, SourceSpan span);
    core::Result<Type> resolve_type(frontend::ast::Type::ID type, TypeSubstitution substitution, SourceSpan use_span);
    core::Result<std::vector<frontend::ast::Expression::ID>> expand_arguments(FunctionBuild& build,
        const std::vector<frontend::ast::Expression::ID>& arguments);
    core::Result<Type> resolve_parameter_at(const frontend::ast::ParameterList& list, usize index,
        TypeSubstitution substitution, SourceSpan span);
    usize expanded_parameter_count(const frontend::ast::ParameterList& list, TypeSubstitution substitution) const;
    core::Result<Type> resolve_function_result(const frontend::ast::decl::Function& declaration,
        TypeSubstitution substitution, SourceSpan use_span, const std::vector<Type>* provisional = nullptr);
    core::Result<Type> materialize_type(const intermediate::instantiation::CanonicalType& type, SourceSpan use_span);
    core::Result<usize> size_of_type(Type type, SourceSpan use_span) const;
    core::Result<usize> alignment_of_type(Type type, SourceSpan use_span) const;
    Type builtin_type(frontend::Token::Kind type, u32 pointer_depth = 0) const;
    frontend::Token::Kind builtin_kind(Type type) const;
    bool is_integer_type(Type type) const;
    bool is_floating_type(Type type) const;
    bool is_floating_literal(frontend::ast::Expression::ID expression) const;
    bool is_void_type(Type type) const;
    std::optional<usize> implicit_conversion_rank(Type source, Type target, bool user_defined = true, SourceSpan use = {});
    core::Result<Value::ID> convert_implicit(FunctionBuild& build, Value::ID value, Type target, SourceSpan span, LValue source_location = {}, Value::ID temporary_flag = {});
    Class::ID ensure_class_slot(intermediate::instantiation::InstanceRequest::ID request);
    intermediate::instantiation::CanonicalType canonical_type(Type type) const;
    Value::ID make_value(FunctionBuild& build, Type type, SourceSpan span);
    void append_instruction(FunctionBuild& build, Function::Instruction instruction);
    Function::BasicBlock::ID add_block(FunctionBuild& build);
    bool declaration_is_visible(frontend::ast::Declaration::ID declaration, frontend::SourceFile::ID use_file,
                                usize use_offset) const;
    const frontend::ast::decl::Function& function(frontend::ast::decl::Function::ID id) const;
    frontend::ast::decl::Function& function(frontend::ast::decl::Function::ID id);
};

} // namespace intermediate
