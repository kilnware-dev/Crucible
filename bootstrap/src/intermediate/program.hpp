#pragma once

#include "core/diagnostic.hpp"
#include "frontend/ast/attribute.hpp"
#include "intermediate/attribute_value.hpp"
#include "intermediate/class.hpp"
#include "intermediate/function.hpp"
#include "intermediate/proof/scalar_contract.hpp"
#include "intermediate/proof/byte_contract.hpp"
#include "intermediate/proof/thread_contract.hpp"
#include <map>
#include <set>
#include "intermediate/instantiation/instantiator.hpp"

#include <deque>
#include <memory>
#include <filesystem>
#include <optional>
#include <vector>
#include <unordered_set>
#include <unordered_map>

namespace intermediate {

class ast_lowerer;

struct ClassInstanceSlots {
    std::vector<Class::ID> ids;
    std::vector<instantiation::InstanceRequest::ID> requests;
    // Layouts are lazy semantic queries. Keep their dependency witnesses in
    // stable storage while recursively forming other classes.
    std::deque<std::vector<instantiation::InstanceRequest::ID>> layout_dependencies;
};

struct ClassInstance {
    static core::Result<void> lower(ast_lowerer& lowerer,
                                    instantiation::InstanceRequest::ID request);
};

// Semantic identity for a metadata-bearing entity, independent of the source
// span where an attribute was written. Declaration IDs have been canonicalized
// by the semantic lowerer. Structural children use owner identity + ordinal.
struct EntityIdentity {
    frontend::ast::EntitySite::Kind kind{};
    instantiation::DeclarationIdentity declaration;
    usize index{};
    IdentifierTable::Symbol scope;
    frontend::ast::Expression::Kind expression_kind;
    frontend::ast::Expression::Index expression_index;
    frontend::ast::Statement::Kind statement_kind;
    frontend::ast::Statement::Index statement_index;
    frontend::ast::EntitySite::Kind owner_kind{};
    usize owner_index{};
    bool operator==(const EntityIdentity&) const = default;
};

struct EntityAttribute {
    EntityIdentity entity;
    AttributeValue::ID key;
    // Invalid ID means a present attribute with no metadata value. An
    // explicit null-valued expression still has a valid AttributeValue ID.
    AttributeValue::ID value;
    SourceSpan span;
};

struct LinuxLinkSettings {
    std::filesystem::path linker, sysroot;
    // Paths in the target filesystem, not the bootstrap host.
    std::string crt_directory, dynamic_linker;
    bool operator==(const LinuxLinkSettings&) const = default;
};

struct TargetLayout {
    usize pointer_size{sizeof(void*)};
    usize pointer_alignment{alignof(void*)};
    usize integer128_alignment{alignof(u64)};
};

struct Program {
    explicit Program(IdentifierTable& identifiers);

    std::deque<ClassDefinition> classes;
    std::vector<Function> functions;
    std::vector<Type> globals;
    std::vector<AttributeValue> attribute_values;
    std::vector<EntityAttribute> entity_attributes;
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
    std::vector<IdentifierTable::Symbol> abstract_spaces; // proof-only, never emitted as named storage
    struct AbstractField {
        Class::ID owner;
        IdentifierTable::Symbol name;
        Type type;
        SourceSpan span;
        bool exported{};
    };
    std::vector<AbstractField> abstract_fields;
    std::vector<Function::ID> startup_functions;
    std::string library_name;
    std::string optimization{"backend-default"};
    bool debug{};
    bool state_proofs{};
    std::map<std::string,proof::ScalarContract> imported_scalar_contracts;
    std::map<usize,proof::ScalarContract> exported_scalar_contracts;
    std::map<std::string,proof::ByteContract> imported_byte_contracts;
    std::map<usize,proof::ByteContract> exported_byte_contracts;
    std::map<std::string,std::string> imported_record_contracts;
    std::map<usize,std::string> exported_record_contracts;
    std::map<std::string,proof::ThreadContract> imported_thread_contracts;
    std::map<usize,proof::ThreadContract> exported_thread_contracts;
    std::map<std::filesystem::path,std::shared_ptr<const std::string>> verified_thread_archives;
    // Source-only storage never has a producer native symbol. It is
    // materialized once, only by the final executable, under its owner/name.
    bool materialize_source_globals{};
    std::set<std::pair<std::string,std::string>> source_global_declarations;
    std::set<usize> materialized_source_global_slots, omitted_source_global_slots;
    // Exact compiler-lowered, straight-line declaration initializer slice.
    // Only the ordinary immutable record projection consumes these ranges.
    struct SourceGlobalInitializer {
        Function::ID function;
        Function::BasicBlock::ID block;
        usize begin{}, end{};
    };
    std::map<usize,SourceGlobalInitializer> source_global_initializers;
    std::map<std::filesystem::path,std::shared_ptr<const std::string>> verified_source_global_archives;
    struct DebugSource {
        std::filesystem::path path;
        std::shared_ptr<const std::string> raw;
    };
    std::unordered_map<usize, DebugSource> debug_sources;
    std::string target_triple{"host"};
    TargetLayout target_layout;
    std::optional<LinuxLinkSettings> linux_link;
    struct ForeignSource {std::filesystem::path path; std::string contents, compiler;};
    std::vector<ForeignSource> foreign_sources;
    std::vector<std::shared_ptr<const std::string>> native_objects;
    std::vector<std::filesystem::path> native_include_paths;
    std::vector<std::filesystem::path> native_links, private_native_links;
    std::vector<std::filesystem::path> runtime_libraries;
    // Optional resident semantic generation certificate. A downstream native
    // consumer must match base to its own last committed generation before
    // reusing raw lowering state. Zero base means a full semantic pass.
    struct SemanticRevision {
        u64 base{}, generation{};
        std::vector<Function::ID> rebuilt;
    };
    std::optional<SemanticRevision> semantic_revision;


    const Function* find(Function::ID id) const noexcept;
    const ClassDefinition* find(Class::ID id) const noexcept;
    const ClassDefinition* find_builtin(frontend::Token::Kind type) const noexcept;
    Class::ID register_builtin(frontend::Token::Kind type, IdentifierTable::Symbol name);
    Class::ID register_result_type(std::vector<Type> alternatives, IdentifierTable::Symbol name, bool failure_transport = false);
    Type result_storage_type(Type result, usize index) const;

private:
    IdentifierTable& identifiers;

};

} // namespace intermediate
