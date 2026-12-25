#pragma once

#include "core/diagnostic.hpp"
#include "intermediate/class.hpp"
#include "intermediate/function.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include <deque>
#include <filesystem>
#include <vector>
#include <unordered_set>
#include <unordered_map>

namespace intermediate {

class ast_lowerer;

struct ClassInstanceSlots {
    std::vector<Class::ID> ids;
};

struct ClassInstance {
    static core::Result<void> lower(ast_lowerer& lowerer,
                                    instantiation::InstanceRequest::ID request);
};

struct Program {
    explicit Program(IdentifierTable& identifiers);

    std::deque<ClassDefinition> classes;
    std::vector<Function> functions;
    std::vector<Type> globals;
    std::unordered_set<usize> thread_local_slots;
    // Named TLS is accessed through its producer's per-thread initialization function.
    std::unordered_map<usize, Function::ID> thread_local_accessors;
    struct NamedStorage {
        IdentifierTable::Symbol name;
        std::string import_library;
        bool dynamic_import{};
        std::string native_symbol;
        bool external{};
    };
    std::vector<NamedStorage> named_storage;
    std::vector<Function::ID> startup_functions;
    std::string library_name;
    std::string optimization{"backend-default"};
    struct ForeignSource {std::filesystem::path path; std::string contents, compiler;};
    std::vector<ForeignSource> foreign_sources;
    std::vector<std::filesystem::path> native_include_paths;
    std::vector<std::filesystem::path> native_links;
    std::vector<std::filesystem::path> runtime_libraries;

    const Function* find(Function::ID id) const noexcept;
    const ClassDefinition* find(Class::ID id) const noexcept;
    const ClassDefinition* find_builtin(frontend::Token::Kind type) const noexcept;
    Class::ID register_builtin(frontend::Token::Kind type, IdentifierTable::Symbol name);
    Class::ID register_result_type(std::vector<Type> alternatives, IdentifierTable::Symbol name, bool failure_transport = false);
    Type result_storage_type(Type result, usize index) const;

private:
    IdentifierTable& identifiers;

    void register_builtin_constants(ClassDefinition& definition, frontend::Token::Kind type);
};

} // namespace intermediate
