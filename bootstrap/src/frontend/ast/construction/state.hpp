#pragma once

#include "frontend/ast/builder.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/expr/new.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/declaration.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/stmt/loop_control.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/decl/class.hpp"
#include "frontend/token_name.hpp"
#include "frontend/source_registration.hpp"

#include <functional>
#include <algorithm>
#include <limits>
#include <string>
#include <stdexcept>

namespace frontend::ast {

struct planned_type {
    Token::Kind kind{Token::Kind::none};
    IdentifierTable::Symbol name;
    SourceSpan span;
    u32 pointer_depth{};
    // Qualifiers on written pointer components (bit 0 = first written '*').
    // The leading qualifier belongs to the base component, not the last pointer.
    u64 mutable_pointer_components{};
    u64 const_pointer_components{};
    Token::Kind reference_kind{Token::Kind::none};
    Token::Kind qualifier{Token::Kind::none};
    IdentifierTable::Symbol qualifier_source;
    std::vector<planned_type> template_arguments;
    bool pack_expansion{};
    syntax_node::ID value_pattern;
    bool inline_class{};
    bool function_type{};
    bool union_type{};
    std::string function_abi;
    std::string lookup_scope;
    IdentifierTable::Symbol member_type;
    IdentifierTable::Symbol value_name;
    std::string value_lookup_scope;
    std::vector<std::pair<Token::Kind, syntax_node::ID>> suffixes;
};

struct planned_template_parameter {
    TemplateParameterList::Parameter::Kind kind{TemplateParameterList::Parameter::Kind::Type};
    IdentifierTable::Symbol name;
    planned_type value_type;
    planned_type default_type;
    bool has_default{};
    bool pack{};
    SourceSpan span;
};

struct planned_parameter {
    IdentifierTable::Symbol name;
    planned_type type;
    syntax_node::ID default_expression;
    SourceSpan span;
};

struct planned_constructor_initializer {
    IdentifierTable::Symbol member;
    syntax_node::ID expression;
    SourceSpan span;
};

struct planned_field {
    IdentifierTable::Symbol name;
    planned_type type;
    SourceSpan span;
    bool private_member{};
    bool base{};
    syntax_node::ID name_expression{};
};

struct planned_statement {
    enum class Kind : u08 { Return, Raise, Yield, Block, Variable, Expression, Conditional, For, Discard, Break, Continue, While, Switch, SwitchLabel, MetaIteration, MetaLocalType };
    Kind kind;
    SourceSpan span;
    SourceSpan for_initializer_span;
    syntax_node::ID expression;
    syntax_node::ID syntax;
    Token::Kind type{Token::Kind::none};
    planned_type declared_type;
    IdentifierTable::Symbol name;
    IdentifierTable::Symbol iteration_pack;
    std::vector<syntax_node::ID> arguments;
    bool has_constructor_initializer{};
    syntax_node::ID constructor_dispatch;
    bool shared{};
    bool readonly_inferred{};
    bool thread_local_storage{};
    bool abandon{};
    std::vector<planned_statement> children;
    syntax_node::ID condition;
    syntax_node::ID increment;
    std::vector<planned_statement> alternate_children;
};

struct planned_requirement {
    syntax_node::ID expression;
    std::string scope;
    planned_type owner_type;
    IdentifierTable::Symbol name;
    IdentifierTable::Symbol required_member_type;
    bool type_requirement{};
    std::vector<planned_type> parameters;
    std::vector<planned_type> results;
    std::vector<planned_type> failures;
    bool any_additional_failures {};
    bool has_receiver{};
    bool receiver_mutable{};
    SourceSpan span;
};

struct planned_function {
    SourceSpan span;
    SourceSpan body_span;
    decl::Class::ID owner_class;
    decl::Function::Kind kind{decl::Function::Kind::Ordinary};
    IdentifierTable::Symbol name;
    std::string namespace_prefix;
    std::vector<planned_type> function_specialization_arguments;
    bool exported{};
    bool external{};
    bool abstract_contract{};
    bool implicit_constructor{};
    bool qualified_conversion{};
    bool qualified_member{};
    bool virtual_member{};
    bool meta_inline{};
    Token::Kind execution_phase{Token::Kind::none};
    bool override_member{};
    bool native_extern{};
    bool c_variadic{};
    std::string function_abi;
    bool discardable{};
    bool deleted{};
    bool defaulted{};
    bool private_member{};
    std::vector<planned_requirement> requirements;
    std::vector<planned_type> concept_references;
    std::vector<decl::Function::ConstraintTerm> constraint_terms;
    bool forward_declaration{};
    std::vector<planned_type> result_types;
    std::vector<planned_type> failure_types;
    bool infer_failures {};
    bool infer_results {};
    std::vector<planned_template_parameter> template_parameters;
    std::vector<planned_template_parameter> type_parameters;
    std::vector<planned_parameter> parameters;
    std::vector<planned_constructor_initializer> constructor_initializers;
    std::vector<planned_statement> statements;
    bool has_receiver{};
    bool receiver_mutable{};
    bool receiver_deduced{};
    SourceSpan receiver_span;
};

struct planned_class {
    std::vector<planned_type> specialization_arguments;
    bool specialization{};
    planned_function constraint;
    SourceSpan span;
    IdentifierTable::Symbol name;
    bool exported{};
    std::vector<planned_template_parameter> template_parameters;
    std::vector<planned_field> fields;
    std::vector<usize> method_indices;
    bool incomplete{};
    Token::Kind enum_base{Token::Kind::none};
    bool unscoped_enum{};
    bool untagged_union{};
    SourceSpan private_owner;
    std::vector<std::pair<IdentifierTable::Symbol, std::string>> enumerators;
    std::vector<SourceSpan> enumerator_spans;
};

struct planned_alias {
    IdentifierTable::Symbol name;
    planned_type target;
    SourceSpan span;
    bool exported{};
    std::vector<planned_type> alternatives;
    std::vector<planned_template_parameter> template_parameters;
    usize enclosing_parameter_count{};
    SourceSpan private_owner;
    decl::Class::ID enclosing_class;
};

struct ast_builder::build_state {
    ast_context& context;
    SourceFileTable& sources;
    core::Diagnostics& diagnostics;
    std::vector<EnvironmentEntry>& environment;
    const syntax_tree& tree;
    SourceFile::ID source_id;
    const SourceFile& source;
    const TokenBuffer& tokens;

    using SK = core::SemanticKind;
    std::string active_namespace_prefix;
    std::string active_type_scope;
    std::vector<planned_template_parameter> active_type_parameters;
    // Lexical meta binders use an internal name so a nested binder can shadow
    // an enclosing template parameter without changing its instance identity.
    std::vector<std::pair<IdentifierTable::Symbol, IdentifierTable::Symbol>> meta_type_bindings;
    IdentifierTable::Symbol meta_type_name(IdentifierTable::Symbol name) const {
        for (auto binding = meta_type_bindings.rbegin(); binding != meta_type_bindings.rend(); ++binding)
            if (binding->first == name) return binding->second;
        return name;
    }
    usize planning_meta_iterations{};
    struct planned_global {
        planned_statement variable;
        std::string scope;
        bool exported{};
        bool private_member{};
        IdentifierTable::Symbol owner;
        std::string foreign_abi;
        bool external{};
    };
    std::vector<planned_global> globals;
    struct planned_constant {
        IdentifierTable::Symbol name;
        planned_type type;
        syntax_node::ID initializer;
        SourceSpan span;
        std::string scope;
        bool exported {};
    };
    std::vector<planned_constant> constants;
    std::vector<planned_function> functions;
    struct planned_literal_function {
        IdentifierTable::Symbol prefix, parameter;
        std::string scope;
        SourceSpan span, body_span;
        std::vector<planned_statement> statements;
        bool exported{};
    };
    std::vector<planned_literal_function> literal_functions;
    std::vector<planned_class> classes;
    std::vector<planned_alias> aliases;
    std::vector<planned_function> concepts;
    struct LocalTypeName {
        IdentifierTable::Symbol name;
        IdentifierTable::Symbol qualified;
        SourceSpan declaration;
        SourceSpan scope;
    };
    std::vector<LocalTypeName> local_types;
    IdentifierTable::Symbol local_type_name(IdentifierTable::Symbol name, SourceSpan use);


    std::vector<IdentifierTable::Symbol> attribute_runtime_names;
    std::vector<bool> attribute_consumed;
    std::optional<core::Error> attribute_error;
    void attach_attributes(EntitySite target, IdentifierTable::Symbol enclosing,
                           TemplateParameterList::ID parameters = {});
    void attach_template_attributes(EntitySite owner,
                           const std::vector<planned_template_parameter>& parameters,
                           usize first, IdentifierTable::Symbol enclosing, TemplateParameterList::ID list);
    IdentifierTable::Symbol attribute_scope() const;
    core::Result<void> check_attributes();
    void discard_attributes_in(SourceSpan span);
    SourceSpan span_of(syntax_node::ID node_id);
    void mark_token(usize index, SK kind, bool declaration = false);
    void mark_child(const syntax_child& cap, SK kind, bool declaration = false);
    std::unexpected<core::Error> unsupported(syntax_node::ID node_id, const char* message);
    IdentifierTable::Symbol qualified_symbol(syntax_node::ID node_id);
    IdentifierTable::Symbol qualify_symbol(IdentifierTable::Symbol name, const std::string& prefix);
    bool established_scope(std::string_view name);
    core::Result<planned_type> token_type(syntax_node::ID node_id);
    core::Result<planned_type> template_argument(const syntax_child& argument);
    core::Result<std::vector<planned_type>> template_arguments(syntax_node::ID node_id);
    core::Result<void> parse_alias(syntax_node::ID declaration_node, const std::string& namespace_prefix, bool exported_declaration,
                                   const std::vector<planned_template_parameter>& enclosing_parameters = {}, SourceSpan private_owner = {});
    core::Result<void> parse_class_constraint(syntax_node::ID head_id, planned_function& plan);
    bool is_type_parameter(IdentifierTable::Symbol name, const std::vector<planned_template_parameter>& parameters);
    Type::ID materialize_type(const planned_type& type, const std::vector<planned_template_parameter>& parameters);
    planned_type qualify_type(planned_type type, const std::string& prefix, const std::vector<planned_template_parameter>& parameters);
    core::Result<std::vector<planned_template_parameter>> parse_template_parameters(syntax_node::ID head_id, const std::string& namespace_prefix = {});
    core::Result<void> validate_expression(syntax_node::ID node_id);
    core::Result<void> validate_dispatch_branches(syntax_node::ID list_id);
    expr::ResultDispatch build_dispatch_branches(syntax_node::ID list_id, Expression::ID operand);
    std::vector<Expression::ID> build_arguments(syntax_node::ID list_id);
    Expression::ID build_expression(syntax_node::ID node_id);
    core::Result<planned_statement> plan_dynamic(syntax_node::ID item, std::string abi = {});
    core::Result<planned_statement> plan_variable(syntax_node::ID item);
    core::Result<std::vector<planned_statement>> plan_sequence(syntax_node::ID sequence_id, bool single_statement = false);
    core::Result<std::vector<planned_statement>> plan_block(syntax_node::ID block_id);
    core::Result<void> parse_requirements(syntax_node::ID requirement_id, const std::string& namespace_prefix, const std::vector<planned_template_parameter>& type_parameters, std::vector<planned_requirement>& requirements);
    core::Result<planned_function> parse_function(syntax_node::ID function_node, const std::string& namespace_prefix, bool exported, bool external, decl::Class::ID owner_class, const std::vector<planned_template_parameter>& enclosing_parameters);
    core::Result<void> parse_class(syntax_node::ID declaration_node, std::string namespace_prefix, bool exported_declaration, SourceSpan private_owner = {});
    core::Result<void> parse_enum(syntax_node::ID declaration_node, const std::string& namespace_prefix, bool exported_declaration, SourceSpan private_owner = {});
    TemplateParameterList::ID materialize_template_parameters(const std::vector<planned_template_parameter>& parameters, const std::vector<planned_template_parameter>& type_parameters);
    void materialize_requirements(const std::vector<planned_requirement>& requirements, const std::vector<planned_template_parameter>& parameters, std::vector<decl::Function::OperationRequirement>& out);
    Statement::ID build_block(SourceSpan block_span, const std::vector<planned_statement>& children);
    core::Result<void> parse_declarations(syntax_node::ID root);
    std::vector<Declaration::ID> materialize();
};

} // namespace frontend::ast
