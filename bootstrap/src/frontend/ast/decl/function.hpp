#pragma once

#include "core/identifier.hpp"
#include "core/identifier_table.hpp"
#include "frontend/ast/decl/declaration.hpp"
#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"
#include "frontend/ast/type/type.hpp"

#include <vector>
#include <string>

namespace frontend::ast {

class ast_builder;

struct TemplateParameterList {
    using ID = identifier<TemplateParameterList>;

    struct Parameter {
        enum class Kind : u08 { Type, Value };

        Kind kind{Kind::Type};
        IdentifierTable::Symbol name;
        Type::ID value_type;
        Type::ID default_type;
        SourceSpan span;
        bool pack{};
    };

    std::vector<Parameter> parameters;

};

struct ParameterList {
    using ID = identifier<ParameterList>;

    std::vector<Type::ID> types;
    std::vector<IdentifierTable::Symbol> names;
    std::vector<Expression::ID> defaults;
};

struct Constraint {
    using ID = identifier<Constraint>;

    enum class Kind : u08 {
        True,
        False,
        Predicate,
        Conjunction,
        Disjunction
    };

    Kind kind;
    usize payload_index;
};

} // namespace frontend::ast

namespace frontend::ast::decl {

struct Class;

struct Function {
    using ID = identifier<Function>;

    struct ConstructorInitializer {
        IdentifierTable::Symbol member;
        Expression::ID expression;
        SourceSpan span;
    };

    struct OperationRequirement {
        Expression::ID expression;
        IdentifierTable::Symbol expression_scope;
        Type::ID owner_type;
        IdentifierTable::Symbol name;
        IdentifierTable::Symbol required_member_type;
        std::vector<Type::ID> parameters;
        std::vector<Type::ID> results;
        std::vector<Type::ID> failures;
        bool any_additional_failures {};
        bool has_receiver{};
        bool receiver_mutable{};
        SourceSpan span;
    };

    enum class Kind : u08 { Ordinary, Constructor, Destructor, Operator };

    ID id;
    identifier<Class> owner_class;
    Kind kind{Kind::Ordinary};
    IdentifierTable::Symbol name;
    TemplateParameterList::ID template_parameters;
    ParameterList::ID parameters;
    std::vector<Type::ID> specialization_arguments;
    Type::ID return_type;
    std::vector<Type::ID> return_alternatives;
    std::vector<Type::ID> failure_types;
    bool infer_failures {};
    bool infer_results {};
    bool deleted {};
    Constraint::ID explicit_constraint;
    std::vector<OperationRequirement> requirements;
    struct ConceptReference {
        IdentifierTable::Symbol name;
        std::vector<Type::ID> arguments;
        SourceSpan span;
    };
    std::vector<ConceptReference> concept_references;
    struct ConstraintTerm {
        enum class Kind : u08 { Predicate, And, Or, Not };
        Kind kind;
        usize left;
        usize right{};
    };
    std::vector<ConstraintTerm> constraint_terms;
    bool forward_declaration{};
    bool private_member{};
    bool implicit_constructor{};
    bool qualified_conversion{};
    bool virtual_member{};
    bool meta_inline{};
    Token::Kind execution_phase{Token::Kind::none};
    bool inline_imported{};
    bool override_member{};
    bool defaulted{};
    Statement::ID body;
    std::vector<ConstructorInitializer> constructor_initializers;
    bool has_receiver{};
    bool receiver_mutable{};
    bool receiver_deduced{};
    bool exported{};
    bool external{};
    // A native declaration with a verifier-only body, never a second callable.
    bool abstract_contract{};
    std::string function_abi;
    bool discardable{};
    std::string native_symbol;
    bool native_extern{};
    bool c_variadic{};
    bool dynamic_import{};
    SourceSpan span;

};

} // namespace frontend::ast::decl
