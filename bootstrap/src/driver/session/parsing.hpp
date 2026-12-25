#pragma once

#include "driver/compilation_session.hpp"
#include "frontend/ast/builder.hpp"

namespace driver {

CompilationStatus parse_target_sources(frontend::SourceFileTable& sources,
    frontend::ast::ast_builder& builder, const CompileRequest& request, core::Diagnostics& diagnostics, CompilationPhaseTimings& phase_timings);

} // namespace driver
