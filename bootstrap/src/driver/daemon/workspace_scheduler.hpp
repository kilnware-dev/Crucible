#pragma once

#include "driver/daemon/shell_graph.hpp"

namespace driver::daemon {

// One workspace scheduler serves both the interactive shell and the editor.
// Dependency ordering is computed from disk, except for explicit editing
// builds whose complete graph is owned by the explicit request.
class WorkspaceScheduler {
public:
    enum class Admission { waiting, settled, build, editing };

    static std::vector<std::string> order(const ShellDependencyGraph& graph,
        const Coordinator& coordinator, const std::map<std::string, std::string>& active,
        const std::string& selected) {
        std::vector<std::string> result;
        std::set<std::string> included;
        const auto append = [&](const std::string& target) {
            if (active.contains(target) && included.insert(target).second) result.push_back(target);
        };
        // Finish a user-requested editing snapshot before unrelated background work.
        for (const auto& [target, revision] : active)
            if (coordinator.editing_build_pending(target)) append(target);
        try {
            for (const auto& target : graph.dependency_order(selected)) append(target);
        } catch (const std::exception&) {}
        for (const auto& target : graph.ordered_targets()) append(target);
        // Discovery failures must settle and be reported, not disappear from
        // the work list or prevent other targets from being built.
        for (const auto& [target, message] : graph.errors()) append(target);
        return result;
    }

    template<class Request, class Published>
    static Admission admit(const std::string& target, ShellDependencyGraph& graph,
        Coordinator& coordinator, const std::map<std::string, std::string>& active,
        Request&& request, Published&& published) {
        auto state = request({"status", target});
        if (!coordinator.disk_build_revision(target, state.fields[1]))
            return state.fields[2] == "pending" ? Admission::editing : Admission::settled;
        if (state.fields[2] == "cancelled" ||
            (state.fields[2] == "ready" && !coordinator.build_blocked(target))) return Admission::settled;

        const auto fail = [&](std::string message) {
            coordinator.block_build(target, std::move(message), graph.observed_inputs(target));
            return Admission::settled;
        };
        if (auto error = graph.errors().find(target); error != graph.errors().end())
            return fail(error->second);
        std::vector<std::string> prerequisites;
        try { prerequisites = graph.dependency_order(target); }
        catch (const std::exception& error) { return fail(error.what()); }

        for (const auto& dependency : prerequisites) {
            if (dependency == target || graph.source_contract(dependency)) continue;
            if (!active.contains(dependency)) return fail("dependency is not active: " + dependency);
            auto input = request({"status", dependency});
            if (input.fields[2] == "pending") {
                coordinator.defer(target);
                return Admission::waiting;
            }
            if (!coordinator.disk_build_revision(dependency, input.fields[1])) {
                // A passive consumer must never link a CBI produced by an
                // unsaved explicitly built dependency. A real open/save
                // request may rebuild that prerequisite from disk.
                if (coordinator.saved_build_requested(target)) {
                    coordinator.request_disk_dependency(dependency);
                    coordinator.defer(target);
                    return Admission::waiting;
                }
                return fail("dependency requires a saved build: " + dependency);
            }
            if (input.fields[0] != "0" || input.fields[2] != "ready")
                return fail("dependency build failed: " + dependency);
            if (input.fields[5].empty()) {
                coordinator.request_disk_dependency(dependency);
                coordinator.defer(target);
                return Admission::waiting;
            }
            if (!published(dependency, input)) {
                coordinator.defer(target);
                return Admission::waiting;
            }
        }
        coordinator.unblock_build(target);
        return Admission::build;
    }
};

} // namespace driver::daemon
