#pragma once

#include "frontend/ast/storage.hpp"
#include "frontend/ast/attribute.hpp"
#include "frontend/ast/type/type.hpp"
#include "frontend/ast/decl/function_instance.hpp"
#include "core/identifier_table.hpp"

#include <vector>

namespace frontend::ast {

struct ResolvedReference {
    Expression::ID expression;
    Declaration::ID declaration;
};

struct ResolvedCall {
    Expression::ID expression;
    decl::FunctionInstance::ID instance;
};

struct TypeAlias {
    IdentifierTable::Symbol name;
    Type::ID target;
    SourceSpan span;
    bool exported{};
    std::vector<Type::ID> alternatives;
    TemplateParameterList::ID template_parameters;
    usize enclosing_parameter_count{};
    SourceSpan private_owner;
    decl::Class::ID enclosing_class;
};

struct NamedConcept {
    IdentifierTable::Symbol name;
    SourceSpan span;
    bool exported{};
    TemplateParameterList::ID parameters;
    std::vector<decl::Function::OperationRequirement> requirements;
};

struct ast_context {
    ExpressionStorage expressions;
    StatementStorage statements;
    DeclarationStorage declarations;
    TypeStorage types;
    TypeSyntaxStorage type_syntax;
    std::vector<TemplateParameterList> template_parameter_lists;
    std::vector<ParameterList> parameter_lists;
    // Exact lexical body construction scope, indexed by function declaration.
    std::vector<std::string> function_body_scopes;
    std::vector<ResolvedReference> resolved_references;
    std::vector<ResolvedCall> resolved_calls;
    std::vector<TypeAlias> type_aliases;
    std::vector<NamedConcept> concepts;
    struct LiteralFunction {
        IdentifierTable::Symbol prefix, parameter;
        std::string scope;
        SourceSpan span;
        Statement::ID body;
        bool exported{};
    };
    std::vector<LiteralFunction> literal_functions;
    std::vector<AttributeOccurrence> attributes;
    struct Global {
        Declaration::ID declaration;
        Statement::ID initializer;
        IdentifierTable::Symbol name;
        IdentifierTable::Symbol owner;
        bool exported{};
        bool private_member{};
        std::string foreign_abi;
        bool external{};
    };
    std::vector<Global> globals;
    // Compiler-only memory spaces are independent of runtime named storage.
    struct AbstractSpace {
        IdentifierTable::Symbol name;
        SourceSpan span;
        bool exported{};
        bool external{};
    };
    std::vector<AbstractSpace> abstract_spaces;
    struct AbstractClass {
        IdentifierTable::Symbol name;
        Type::ID target;
        SourceSpan span;
        bool exported{};
        struct Field { IdentifierTable::Symbol name; Type::ID type; SourceSpan span; };
        std::vector<Field> fields;
    };
    std::vector<AbstractClass> abstract_classes;
    struct QualifiedConstant {
        IdentifierTable::Symbol name;
        Type::ID type;
        Expression::ID initializer;
        SourceSpan span;
        bool exported {};
    };
    std::vector<QualifiedConstant> qualified_constants;
};

} // namespace frontend::ast
