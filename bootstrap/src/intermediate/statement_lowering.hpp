#pragma once

#include "core/identifier_table.hpp"
#include "core/source_span.hpp"
#include "intermediate/type.hpp"

#include <span>
#include <vector>

namespace intermediate {

struct LocalBinding {
    IdentifierTable::Symbol name;
    Value::ID value;
    Value::ID address;
    Type type;
    bool relocated{};
    bool borrowed{};
    bool readonly{};
    bool parameter{};
    SourceSpan declaration{};
    Value::ID destruction_flag;
    bool owns_failure_storage{};
    Value::ID temporary_union_owner;
};

enum class LocalLookupMode { read, addressable, all };

// Read and existence lookup include addressless bindings. Address lookup
// deliberately preserves the existing search for the first addressable
// binding, including when a nearer binding has no storage.
inline const LocalBinding* lookup_local(std::span<const std::vector<LocalBinding>> scopes,
    usize lookup_scope_floor, IdentifierTable::Symbol name, LocalLookupMode mode) {
    const auto visible = scopes.subspan(lookup_scope_floor);
    for (auto scope = visible.rbegin(); scope != visible.rend(); ++scope) {
        for (auto binding = scope->rbegin(); binding != scope->rend(); ++binding) {
            if (binding->name == name && (mode != LocalLookupMode::addressable || binding->address)) {
                return &*binding;
            }
        }
    }
    return nullptr;
}

} // namespace intermediate
