#pragma once

#include "core/diagnostic.hpp"
#include "frontend/ast/decl/declaration.hpp"
#include "frontend/token.hpp"
#include "frontend/source.hpp"
#include "intermediate/pointer_constant.hpp"
#include <optional>

#include <deque>
#include <functional>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

namespace intermediate {
struct Class;
struct SourceRebase;
}

namespace intermediate::instantiation {

struct DeclarationIdentity {
    frontend::ast::Declaration::Kind kind;
    frontend::ast::Declaration::Index index;

    bool operator==(const DeclarationIdentity&) const = default;
};

struct TemplateArgument;

struct CanonicalType {
    identifier<Class> class_type;
    u32 pointer_depth{};
    u08 reference_access{};
    u64 mutable_pointers {};

    bool operator==(const CanonicalType& other) const;
};

struct TemplateArgument {
    enum class Kind : u08 { Type, Value, Pack };

    Kind kind{Kind::Type};
    CanonicalType type{};
    std::vector<u08> value;
    std::vector<TemplateArgument> elements;
    std::optional<PointerConstant> pointer;

    bool operator==(const TemplateArgument& other) const;
};

void combine_hash(usize& seed, usize value) noexcept;
usize hash_type(const CanonicalType& type) noexcept;
usize hash_argument(const TemplateArgument& argument) noexcept;

struct LookupPoint {
    frontend::SourceFile::ID file;
    usize offset{};

    bool operator==(const LookupPoint&) const = default;
};

struct InstanceKey {
    DeclarationIdentity declaration;
    std::vector<TemplateArgument> owner_arguments;
    std::vector<TemplateArgument> template_arguments;
    LookupPoint definition_lookup;
    LookupPoint usage_lookup;
    std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;

    bool operator==(const InstanceKey&) const = default;

    struct Hash {
        usize operator()(const InstanceKey& key) const noexcept;
    };
};

struct InstanceRequest {
    using ID = identifier<InstanceRequest>;

    enum class State : u08 { Queued, Processing, Complete, Failed };

    ID id;
    InstanceKey key;
    State state{State::Queued};
    ID parent{};
    SourceSpan use_span{};
    std::vector<SourceSpan> formation_context;
    // The complete positive dependency set observed by this query, including
    // requests served by an already-completed query.
    std::vector<ID> dependencies;
};

class Instantiator {
public:
    using Processor = std::function<core::Result<void>(Instantiator&, InstanceRequest::ID)>;

    std::pair<InstanceRequest::ID, bool> request(InstanceKey key, SourceSpan use_span = {}, std::vector<SourceSpan> formation_context = {});
    core::Result<void> run(std::span<const InstanceKey> roots, const Processor& process);
    bool replay(InstanceRequest::ID id, const Processor& process, std::string* rejection = nullptr);
    bool rebase(const SourceRebase& translation);
    void record_dependencies(bool enabled) { record_edges = enabled; }
    // Memoized semantic queries must preserve the evidence they observed.
    // Collect requests independently of the active instance's deduplication.
    class DependencyCapture {
    public:
        DependencyCapture(Instantiator& owner, std::vector<InstanceRequest::ID>& dependencies);
        DependencyCapture(const DependencyCapture&) = delete;
        DependencyCapture& operator=(const DependencyCapture&) = delete;
        ~DependencyCapture();
    private:
        Instantiator* owner{};
    };
    DependencyCapture capture_dependencies(std::vector<InstanceRequest::ID>& dependencies) {
        return DependencyCapture(*this, dependencies);
    }
    void observe_dependencies(std::span<const InstanceRequest::ID> dependencies);
    const InstanceRequest& get(InstanceRequest::ID id) const;
    const InstanceRequest* find(const InstanceKey& key) const noexcept {
        const auto found = by_key.find(key);
        return found == by_key.end() ? nullptr : &instances[found->second.index()];
    }
    const std::vector<InstanceRequest>& requests() const noexcept;

private:
    std::vector<InstanceRequest> instances;
    std::unordered_map<InstanceKey, InstanceRequest::ID, InstanceKey::Hash> by_key;
    std::deque<InstanceRequest::ID> pending;
    InstanceRequest::ID active{};
    bool record_edges{};
    std::vector<std::vector<InstanceRequest::ID>*> dependency_captures;
    void edge(InstanceRequest::ID target);
};

} // namespace intermediate::instantiation
