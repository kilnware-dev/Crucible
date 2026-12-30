#pragma once

#include "frontend/token.hpp"
#include <algorithm>
#include <limits>
#include <optional>
#include <vector>

namespace intermediate::proof {
// Portable, bounded, value-only inferred state transitions. No producer
// region IDs, parser/IR IDs, source spans or textual proof reports cross CBI.
struct ScalarRange { i64 low{}, high{}; };
struct ScalarCase {
    std::vector<ScalarRange> arguments;
    ScalarRange result;
    std::optional<usize> result_argument;
};
struct ScalarContract {
    frontend::Token::Kind result{};
    std::vector<frontend::Token::Kind> parameters;
    std::vector<ScalarCase> cases;
};
inline std::optional<ScalarRange> scalar_contract_domain(frontend::Token::Kind kind) {
    using K=frontend::Token::Kind;
    switch (kind) {
    case K::kw_bool:return ScalarRange{0,1};
    case K::kw_i08:return ScalarRange{-128,127};
    case K::kw_i16:return ScalarRange{-32768,32767};
    case K::kw_i32:return ScalarRange{std::numeric_limits<i32>::min(),std::numeric_limits<i32>::max()};
    case K::kw_i64:return ScalarRange{std::numeric_limits<i64>::min(),std::numeric_limits<i64>::max()};
    case K::kw_u08:return ScalarRange{0,255};
    case K::kw_u16:return ScalarRange{0,65535};
    case K::kw_u32:return ScalarRange{0,std::numeric_limits<u32>::max()};
    default:return {};
    }
}
// Check total input coverage without enumerating values. Subtract each
// admitted argument box from the full Cartesian domain, bounding growth.
// A malformed or excessively complex contract is not a trusted transition.
inline bool scalar_contract_total(const ScalarContract& contract) {
    using Box=std::vector<ScalarRange>;
    if (contract.parameters.size()>16 || contract.cases.empty() || contract.cases.size()>128) return false;
    Box domain;
    for (auto type:contract.parameters) {auto range=scalar_contract_domain(type);if (!range) return false;domain.push_back(*range);}
    auto result_domain=scalar_contract_domain(contract.result);if (!result_domain) return false;
    for (const auto& branch:contract.cases) {
        if (branch.arguments.size()!=domain.size() || branch.result.low>branch.result.high ||
            branch.result.low<result_domain->low || branch.result.high>result_domain->high) return false;
        for (usize i=0;i<domain.size();++i) if (branch.arguments[i].low>branch.arguments[i].high ||
            branch.arguments[i].low<domain[i].low || branch.arguments[i].high>domain[i].high) return false;
        if (branch.result_argument) {
            const auto i=*branch.result_argument;
            if (i>=domain.size() || contract.parameters[i]!=contract.result || branch.result.low!=branch.arguments[i].low ||
                branch.result.high!=branch.arguments[i].high) return false;
        }
    }
    std::vector<Box> uncovered{domain};
    for (const auto& branch:contract.cases) {
        std::vector<Box> next;
        for (auto box:uncovered) {
            bool intersects=true;
            Box intersection=box;
            for (usize i=0;i<box.size();++i) {
                intersection[i]={std::max(box[i].low,branch.arguments[i].low),std::min(box[i].high,branch.arguments[i].high)};
                if (intersection[i].low>intersection[i].high) {intersects=false;break;}
            }
            if (!intersects) next.push_back(std::move(box));
            else for (usize i=0;i<box.size();++i) {
                if (box[i].low<intersection[i].low) {auto lower=box;lower[i].high=intersection[i].low-1;next.push_back(std::move(lower));}
                if (box[i].high>intersection[i].high) {auto upper=box;upper[i].low=intersection[i].high+1;next.push_back(std::move(upper));}
                box[i]=intersection[i];
            }
            if (next.size()>4096) return false;
        }
        uncovered=std::move(next);
        if (uncovered.empty()) return true;
    }
    return uncovered.empty();
}
} // namespace intermediate::proof
