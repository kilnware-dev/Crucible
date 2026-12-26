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

    u64 mutable_pointers {};
    bool mutable_pointee() const {
        return pointer_depth && pointer_depth <= 64 && (mutable_pointers & (u64 {1} << (pointer_depth - 1)));
    }
    void set_mutable_pointee(bool value) {
        if (!pointer_depth || pointer_depth > 64) return;
        const auto bit = u64 {1} << (pointer_depth - 1);
        if (value) mutable_pointers |= bit;
        else mutable_pointers &= ~bit;
    }
    void remove_pointers(u32 count = 1) {
        pointer_depth -= count;
        if (pointer_depth < 64) mutable_pointers &= (u64 {1} << pointer_depth) - 1;
    }

    bool operator==(const Type& other) const {
        return class_type == other.class_type && pointer_depth == other.pointer_depth &&
            reference_access == other.reference_access && mutable_pointers == other.mutable_pointers;
    }
};

} // namespace intermediate
