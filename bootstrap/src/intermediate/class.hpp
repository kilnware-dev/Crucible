#pragma once

#include "frontend/ast/decl/function.hpp"
#include "intermediate/type.hpp"

#include <vector>
#include <string>

namespace intermediate {

struct ClassDefinition {
    struct Constant {
        IdentifierTable::Symbol name;
        Type type;
        std::string integer;
    };

    struct Field {
        IdentifierTable::Symbol name;
        Type type;
        SourceSpan span;
    };

    Class::ID id;
    frontend::ast::Declaration::ID declaration;
    IdentifierTable::Symbol name;
    std::vector<intermediate::instantiation::TemplateArgument> template_arguments;
    std::vector<intermediate::instantiation::TemplateArgument> primary_arguments;
    std::vector<Type> result_alternatives;
    std::vector<Field> fields;
    std::vector<Constant> constants;
    std::vector<frontend::ast::decl::Function::ID> methods;
    SourceSpan span;
    bool exported{};
    bool incomplete{};
    bool function_signature{};
    std::string function_abi;
    std::vector<Type> signature_types; // result followed by parameters
    bool scoped_enum{};
    bool unscoped_enum{};
    bool result_type{};
    bool failure_transport{};
    usize array_count{};
    Type array_element;
    bool layout_complete{};
    bool layout_resolving{};
    frontend::Token::Kind builtin_type{frontend::Token::Kind::none};
};

} // namespace intermediate
