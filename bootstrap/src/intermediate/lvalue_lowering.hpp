#pragma once

#include "intermediate/type.hpp"

namespace intermediate {

struct LValue {
    Value::ID address;
    Type type;
    bool readonly{};
};

} // namespace intermediate
