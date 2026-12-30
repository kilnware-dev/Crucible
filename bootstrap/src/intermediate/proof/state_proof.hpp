#pragma once

#include "intermediate/program.hpp"
#include "intermediate/object_layout.hpp"
#include "frontend/source.hpp"
#include <stop_token>

namespace intermediate::proof {

struct Verification {
    std::vector<core::Error> diagnostics;
    std::string report;
    std::map<usize,ScalarContract> scalar_contracts;
    std::map<usize,ByteContract> byte_contracts;
    std::map<usize,std::string> record_contracts;
    bool cancelled{};
};

// Experimental, fail-closed proof profile. No codegen instructions or
// runtime checks are added. Unsupported operations are diagnosed.
Verification verify(const Program& program, const frontend::SourceFileTable& sources,
                    const IdentifierTable& identifiers, const ObjectLayouts& layouts, std::stop_token stop = {}, bool static_contracts = false);

} // namespace intermediate::proof
