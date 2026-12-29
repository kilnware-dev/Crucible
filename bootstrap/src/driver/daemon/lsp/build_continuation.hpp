#pragma once

#include "driver/daemon/protocol.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <nlohmann/json.hpp>

namespace driver::daemon {

struct PendingBuild {
    nlohmann::json id;
    std::string target;
    std::vector<std::string> order;
    std::uint64_t configuration{};
    std::size_t next{};
    std::optional<std::string> waiting_revision;
    std::map<std::string, std::string> finished;
    nlohmann::json diagnostics = nlohmann::json::array();
    bool save_triggered{};
    unsigned save_attempt{};
    bool adopted_save{};
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point request_started = started;
    std::size_t pending_polls{};
    std::size_t manifest_checks{};
    std::size_t prerequisite_checks{};

    // Keep the native continuation, not a stale response or a prior
    // request ID. The normal exact publication fences still apply.
    bool adopt_saved(const nlohmann::json& request_id, const std::string& selected,
        const std::vector<std::string>& requested_order, std::uint64_t generation, bool clean) {
        if (!save_triggered || !clean || target != selected || order != requested_order ||
            configuration != generation) return false;
        id = request_id;
        request_started = std::chrono::steady_clock::now();
        save_triggered = false;
        save_attempt = 0;
        adopted_save = true;
        return true;
    }

    nlohmann::json timings() const {
        const auto now = std::chrono::steady_clock::now();
        const auto micros = [&](auto start) {
            return std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
        };
        return {{"continuationUs", micros(started)}, {"requestUs", micros(request_started)},
            {"adoptedSave", adopted_save}, {"pendingPolls", pending_polls},
            {"manifestChecks", manifest_checks}, {"prerequisiteChecks", prerequisite_checks}};
    }
};

enum class WaitingBuild { not_waiting, pending, changed, complete };

// When a worker is still running, exact manifest and dependency reads
// cannot lead to a publication or successful response. Read only current
// status here; completion always goes through those strict checks.
inline WaitingBuild observe_waiting_build(PendingBuild& build,
    const std::function<Message(std::vector<std::string>)>& request,
    std::optional<Message>& state) {
    if (!build.waiting_revision) return WaitingBuild::not_waiting;
    state = request({"status", build.order.at(build.next)});
    if (state->fields[1] != *build.waiting_revision) return WaitingBuild::changed;
    if (state->fields[2] == "pending") {
        ++build.pending_polls;
        return WaitingBuild::pending;
    }
    return WaitingBuild::complete;
}

inline bool matching_ready_artifact(const Message& expected, const Message& actual) {
    return actual.fields[0] == "0" && actual.fields[2] == "ready" &&
        actual.fields[1] == expected.fields[1] && !actual.fields[5].empty() &&
        actual.fields[5] == expected.fields[5];
}

} // namespace driver::daemon
