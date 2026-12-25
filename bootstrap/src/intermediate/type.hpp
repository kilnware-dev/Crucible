#pragma once

#include "core/identifier.hpp"
#include "frontend/ast/decl/declaration.hpp"
#include "frontend/token.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include <vector>

namespace intermediate {

struct Value {
    using ID = identifier<Value>;
};

struct Class {
    using ID = identifier<Class>;
};

struct Type {
    Class::ID class_type;
    u32 pointer_depth{};
    u08 reference_access{}; // 0: not a reference; 1: const; 2: mutable; 3: consuming

    bool operator==(const Type& other) const {
        return class_type == other.class_type && pointer_depth == other.pointer_depth && reference_access == other.reference_access;
    }
};

} // namespace intermediate
