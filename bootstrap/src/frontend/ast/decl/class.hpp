#pragma once

#include "frontend/ast/decl/declaration.hpp"
#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/type/type.hpp"

#include <vector>
#include <string>
#include <utility>

namespace frontend::ast::decl {

struct Class {
    using ID = identifier<Class>;

    struct Field {
        IdentifierTable::Symbol name;
        Type::ID type;
        SourceSpan span;
        bool private_member{};
        bool base{};
        Expression::ID name_expression{};
    };

    ID id;
    IdentifierTable::Symbol name;
    TemplateParameterList::ID template_parameters;
    std::vector<Type::ID> specialization_arguments;
    bool specialization{};
    Function constraint;
    std::vector<Field> fields;
    std::vector<Function::ID> methods;
    bool exported{};
    bool incomplete{};
    Token::Kind enum_base{Token::Kind::none};
    bool unscoped_enum{};
    bool untagged_union{};
    std::vector<std::pair<IdentifierTable::Symbol, std::string>> enumerators;
    SourceSpan span;
    SourceSpan private_owner;

};

} // namespace frontend::ast::decl
