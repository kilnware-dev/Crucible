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
        bool base{};
        bool private_member{};
    };

    Class::ID id;
    frontend::ast::Declaration::ID declaration;
    IdentifierTable::Symbol name;
    std::vector<intermediate::instantiation::TemplateArgument> template_arguments;
    std::vector<intermediate::instantiation::TemplateArgument> primary_arguments;
    std::vector<Type> result_alternatives;
    std::vector<Field> fields;
    struct VirtualSlot {
        frontend::ast::decl::Function::ID origin;
        frontend::ast::decl::Function::ID implementation;
        Class::ID implementation_owner;
        std::vector<usize> path; // From the complete object to the declaring interface's slot.
        Type signature;
        std::vector<usize> implementation_path; // From the complete object to the final overrider.
        std::vector<usize> result_path; // From the overrider's result to the declaring interface's result.
    };
    std::vector<VirtualSlot> virtual_slots;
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
    bool untagged_union{};
    bool result_type{};
    bool failure_transport{};
    usize array_count{};
    Type array_element;
    // A runtime, nonowning braced-list view: fields are readonly element*
    // and usize count. The semantic element identity is not inferred from layout.
    Type initializer_list_element{};
    // Synthesized closure record, with captures stored in its semantic fields.
    bool lambda_closure{};
    bool layout_complete{};
    bool layout_resolving{};
    frontend::Token::Kind builtin_type{frontend::Token::Kind::none};
};

} // namespace intermediate
