#pragma once

#include "core/types.hpp"
#include <optional>
#include <string>
#include <vector>

namespace intermediate::proof {

// A checked forwarding program, not a claim about a native thread's effects.
// Producer evidence binds this plan to exact compiler-emitted archive bytes.
// Consumer replay establishes every concrete spawn/join or abstract wait requirement again.
struct ThreadContract {
    enum class ArgumentKind { Parameter, Null, Integer };
    struct Argument {
        ArgumentKind kind{};
        usize parameter{};
        i64 number{};
    };
    std::string wrapper_signature;
    std::string callee_signature;
    std::string callee_abi;
    bool spawn{};
    bool abstract_wait{}; // distinct from a legacy primitive join; replay native abstract source
    std::optional<usize> callback_parameter;
    std::vector<Argument> arguments;
};

} // namespace intermediate::proof
