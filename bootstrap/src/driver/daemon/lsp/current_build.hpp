#pragma once

#include "driver/daemon/protocol.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace driver::daemon {

// A warm editor launch may reuse the entire graph only when every private
// artifact is current and its exact public publication is still present.
using CurrentBuildGraph = std::vector<std::pair<std::string, Message>>;

inline std::optional<CurrentBuildGraph> current_build_graph(
    const std::vector<std::string>& order,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<bool(const std::string&, const Message&)>& publication_current) {
    CurrentBuildGraph graph;
    for (const auto& target : order) {
        auto state = request({"artifact", target});
        if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[5].empty() ||
            !publication_current(target, state)) return {};
        graph.emplace_back(target, std::move(state));
    }
    if (graph.empty()) return {};
    return graph;
}

// Revalidate the captured dependency revisions and exact input bytes at the
// final fence. Unlike publishing each prerequisite, this never changes one
// dependency while another is being checked.
inline bool current_build_graph_matches(const CurrentBuildGraph& graph,
    const std::function<Message(std::vector<std::string>)>& request) {
    for (const auto& [target, original] : graph) {
        const auto current = request({"artifact", target});
        if (current.fields[2] != "ready" || current.fields[0] != "0" ||
            current.fields[1] != original.fields[1] ||
            current.fields[5] != original.fields[5]) return false;
    }
    return true;
}

} // namespace driver::daemon
