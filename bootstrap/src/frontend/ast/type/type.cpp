#include "frontend/ast/type/type.hpp"
#include <utility>

#include <algorithm>
#include <array>
#include <stdexcept>

namespace frontend::ast {

static constexpr std::array builtin_tokens{
    Token::Kind::kw_void, Token::Kind::kw_bool,
    Token::Kind::kw_i08, Token::Kind::kw_i16, Token::Kind::kw_i32, Token::Kind::kw_i64, Token::Kind::kw_i128,
    Token::Kind::kw_u08, Token::Kind::kw_u16, Token::Kind::kw_u32, Token::Kind::kw_u64, Token::Kind::kw_u128,
    Token::Kind::kw_ptrdiff, Token::Kind::kw_usize, Token::Kind::kw_f32, Token::Kind::kw_f64,
    Token::Kind::kw_char, Token::Kind::kw_wchar, Token::Kind::kw_dchar
};

TypeStorage::TypeStorage() {
    for (Token::Kind kind : builtin_tokens) {
        add_builtin(BuiltinType{kind});
    }
}

Type::ID TypeStorage::add_error() {
    for (usize index = 0; index < records.size(); ++index) {
        if (records[index].kind == TypeKind::Error) {
            return Type::ID{static_cast<u32>(index + 1)};
        }
    }
    records.push_back(TypeRecord{TypeKind::Error, 0});
    return Type::ID{static_cast<u32>(records.size())};
}

Type::ID TypeStorage::add_builtin(BuiltinType type) {
    if (std::find(builtin_tokens.begin(), builtin_tokens.end(), type.kind) == builtin_tokens.end()) {
        throw std::invalid_argument("invalid builtin type");
    }
    for (usize index = 0; index < builtins.size(); ++index) {
        if (builtins[index].kind == type.kind) {
            for (usize record_index = 0; record_index < records.size(); ++record_index) {
                if (records[record_index].kind == TypeKind::Builtin && records[record_index].payload_index == index) {
                    return Type::ID{static_cast<u32>(record_index + 1)};
                }
            }
        }
    }
    builtins.push_back(type);
    records.push_back(TypeRecord{TypeKind::Builtin, builtins.size() - 1});
    return Type::ID{static_cast<u32>(records.size())};
}

Type::ID TypeStorage::builtin_id(Token::Kind kind) const {
    for (usize index = 0; index < records.size(); ++index) {
        const auto& record = records[index];
        if (record.kind == TypeKind::Builtin && builtins[record.payload_index].kind == kind) {
            return Type::ID{static_cast<u32>(index + 1)};
        }
    }
    throw std::invalid_argument("invalid builtin type");
}

Type::ID TypeStorage::add_function(FunctionType type) {
    for (usize index = 0; index < functions.size(); ++index) {
        const FunctionType& existing = functions[index];
        if (existing.result == type.result && existing.parameters == type.parameters) {
            for (usize record_index = 0; record_index < records.size(); ++record_index) {
                if (records[record_index].kind == TypeKind::Function && records[record_index].payload_index == index) {
                    return Type::ID{static_cast<u32>(record_index + 1)};
                }
            }
        }
    }
    functions.push_back(std::move(type));
    records.push_back(TypeRecord{TypeKind::Function, functions.size() - 1});
    return Type::ID{static_cast<u32>(records.size())};
}

Type::ID TypeStorage::add_dependent(DependentType type) {
    for (usize index = 0; index < dependents.size(); ++index) {
        if (dependents[index].syntax == type.syntax) {
            for (usize record_index = 0; record_index < records.size(); ++record_index) {
                if (records[record_index].kind == TypeKind::Dependent && records[record_index].payload_index == index) {
                    return Type::ID{static_cast<u32>(record_index + 1)};
                }
            }
        }
    }
    dependents.push_back(type);
    records.push_back(TypeRecord{TypeKind::Dependent, dependents.size() - 1});
    return Type::ID{static_cast<u32>(records.size())};
}

usize TypeStorage::storage_bytes() const noexcept {
    return records.size()*sizeof(TypeRecord)+builtins.size()*sizeof(BuiltinType)+
        functions.size()*sizeof(FunctionType)+dependents.size()*sizeof(DependentType);
}

const TypeRecord& TypeStorage::get(Type::ID id) const {
    if (!id || id.index() >= records.size()) {
        throw std::out_of_range("invalid semantic type ID");
    }
    return records[id.index()];
}

const BuiltinType& TypeStorage::builtin(Type::ID id) const {
    const TypeRecord& record = get(id);
    if (record.kind != TypeKind::Builtin) {
        throw std::invalid_argument("semantic type is not builtin");
    }
    return builtins.at(record.payload_index);
}

const FunctionType& TypeStorage::function(Type::ID id) const {
    const TypeRecord& record = get(id);
    if (record.kind != TypeKind::Function) {
        throw std::invalid_argument("semantic type is not a function");
    }
    return functions.at(record.payload_index);
}

const DependentType& TypeStorage::dependent(Type::ID id) const {
    const TypeRecord& record = get(id);
    if (record.kind != TypeKind::Dependent) {
        throw std::invalid_argument("semantic type is not dependent");
    }
    return dependents.at(record.payload_index);
}

TypeSyntax::ID TypeSyntaxStorage::add(TypeSyntax syntax) {
    const TypeSyntax::ID id{static_cast<u32>(records.size() + 1)};
    records.push_back(TypeSyntaxRecord{id, std::move(syntax)});
    return id;
}

TypeSyntax& TypeSyntaxStorage::mutable_get(TypeSyntax::ID id) {
    return const_cast<TypeSyntax&>(std::as_const(*this).get(id));
}

const TypeSyntax& TypeSyntaxStorage::get(TypeSyntax::ID id) const {
    if (!id || id.index() >= records.size()) {
        throw std::out_of_range("invalid written type syntax ID");
    }
    return records[id.index()].syntax;
}

} // namespace frontend::ast
