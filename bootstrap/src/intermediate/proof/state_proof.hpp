#pragma once

#include "intermediate/program.hpp"
#include "frontend/source.hpp"
#include <stop_token>

namespace intermediate::proof {

struct Verification {
    std::vector<core::Error> diagnostics;
    std::string report;
    bool cancelled{};
};

// Experimental, fail-closed proof profile. No codegen instructions or
// runtime checks are added. Unsupported operations are diagnosed.
Verification verify(const Program& program, const frontend::SourceFileTable& sources,
                    const IdentifierTable& identifiers, std::stop_token stop = {});

} // namespace intermediate::proof
