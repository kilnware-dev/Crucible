#pragma once

#include "core/identifier.hpp"
#include "core/diagnostic.hpp"
#include "core/identifier_table.hpp"
#include "core/types.hpp"
#include "core/diagnostic.hpp"
#include "frontend/token.hpp"
#include "frontend/ast/expr/expression.hpp"

#include <vector>
#include <string>

namespace frontend::ast {

struct Type {
    using ID = identifier<Type>;
};

enum class TypeKind : u08 {
    Error,
    Builtin,
    Function,
    Dependent
};

struct TypeRecord {
    TypeKind kind;
    usize payload_index;
};

struct BuiltinType {
    Token::Kind kind;
};

struct FunctionType {
    std::vector<Type::ID> parameters;
    Type::ID result;
};

struct TypeSyntax;

struct DependentType {
    identifier<TypeSyntax> syntax;
};

struct TypeSyntax {
    using ID = identifier<TypeSyntax>;

    enum class Kind : u08 {
        Named,
        Function,
        TemplateParameter,
        Pointer,
        ValueLiteral,
        ValueParameter,
        ValuePattern,
        Union,
        Transport,
        InitializerList
    };

    Kind kind;
    IdentifierTable::Symbol name;
    SourceSpan span;
    Token::Kind builtin{Token::Kind::none};
    u32 pointer_depth{};
    // Qualifiers on written pointer components (bit 0 = first written '*').
    // The leading qualifier belongs to the base component, not the last pointer.
    u64 mutable_pointer_components{};
    u64 const_pointer_components{};
    bool pack_expansion{};
    Expression::ID value_pattern;
    std::vector<Type::ID> template_arguments;
    Token::Kind reference_kind{Token::Kind::none};
    Token::Kind qualifier{Token::Kind::none};
    IdentifierTable::Symbol qualifier_source;
    std::string function_abi;
    std::string lookup_scope;
    IdentifierTable::Symbol member_type;
    IdentifierTable::Symbol value_name;
    std::string value_lookup_scope;
    struct Suffix {
        Token::Kind kind;
        Expression::ID index;
    };
    std::vector<Suffix> suffixes;
    Token::Kind immediate_qualifier() const {
        if (pointer_depth<=1) return qualifier;
        if (pointer_depth>65) return Token::Kind::none;
        const auto bit=u64{1}<<(pointer_depth-2);
        if (mutable_pointer_components&bit) return Token::Kind::kw_mut;
        if (const_pointer_components&bit) return Token::Kind::kw_const;
        // Indexed declarations retain their established qualifier rule.
        for (const auto& suffix:suffixes)
            if (suffix.kind==Token::Kind::punc_lbracket) return qualifier;
        return Token::Kind::none;
    }
};

class TypeStorage {
public:
    TypeStorage();
    Type::ID add_error();
    Type::ID add_builtin(BuiltinType type);
    Type::ID builtin_id(Token::Kind kind) const;
    Type::ID add_function(FunctionType type);
    Type::ID add_dependent(DependentType type);

    usize storage_bytes() const noexcept;
    const TypeRecord& get(Type::ID id) const;
    const BuiltinType& builtin(Type::ID id) const;
    const FunctionType& function(Type::ID id) const;
    const DependentType& dependent(Type::ID id) const;

private:
    std::vector<TypeRecord> records;
    std::vector<BuiltinType> builtins;
    std::vector<FunctionType> functions;
    std::vector<DependentType> dependents;
};

struct TypeSyntaxRecord {
    TypeSyntax::ID id;
    TypeSyntax syntax;
};

class TypeSyntaxStorage {
public:
    TypeSyntax::ID add(TypeSyntax syntax);
    const TypeSyntax& get(TypeSyntax::ID id) const;
    TypeSyntax& mutable_get(TypeSyntax::ID id);
    usize storage_bytes() const noexcept { return records.size()*sizeof(TypeSyntaxRecord); }

private:
    std::vector<TypeSyntaxRecord> records;
};

} // namespace frontend::ast
