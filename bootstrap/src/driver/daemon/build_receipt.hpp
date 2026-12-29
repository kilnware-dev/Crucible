#pragma once

#include "driver/compilation_session.hpp"

namespace driver::daemon {

// Everything required to restore the validated state of an exact published
// build, without re-running the compiler or inventing a validation result.
struct BuildReceipt {
    std::vector<DocumentSnapshot> inputs;
    std::optional<StaticTestPlan> static_test_plan;
    std::string diagnostics, structured_diagnostics;
    std::string validation_diagnostics, validation_structured_diagnostics;
};

} // namespace driver::daemon
