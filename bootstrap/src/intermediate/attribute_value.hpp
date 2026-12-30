#pragma once

#include "intermediate/type.hpp"

#include <string>
#include <utility>
#include <vector>

namespace intermediate {

// Metadata refers to a value pool entry. Equality of keys is deliberately
// separate from reference identity and ordinary runtime pointer equality.
struct AttributeValue {
    using ID = identifier<AttributeValue>;
    enum class Kind : u08 { Number, Boolean, String, Enumeration, Null, Table };

    Kind kind{};
    Type type;
    std::string content;
    std::vector<std::pair<ID,ID>> entries;
};

inline bool attribute_keys_equal(const AttributeValue& left, const AttributeValue& right) {
    if (left.kind != right.kind) return false;
    if (left.kind == AttributeValue::Kind::Enumeration && left.type != right.type) return false;
    return left.content == right.content;
}

} // namespace intermediate
