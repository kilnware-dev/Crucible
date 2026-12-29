#pragma once

#include "frontend/source.hpp"
#include <memory>

namespace frontend {

// Only use after source registration has completed. Captures import closures
// for this immutable graph, never across source revisions.
class VisibilityCache {
public:
    explicit VisibilityCache(const SourceFileTable& sources);
    ~VisibilityCache();
    bool visible_at(SourceSpan declaration, bool exported, SourceSpan use, bool allow_forward = false) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace frontend
