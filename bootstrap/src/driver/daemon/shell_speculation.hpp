#pragma once

#include "driver/daemon/detail.hpp"
#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/manifest.hpp"
#include "driver/daemon/shell_graph.hpp"
#include "core/native_target.hpp"
#include <fstream>
#include <atomic>
#include <chrono>
#include <tuple>

namespace driver::daemon {

inline bool same_artifact(const std::filesystem::path& source, const std::filesystem::path& destination) {
    if (!std::filesystem::is_regular_file(source) || !std::filesystem::is_regular_file(destination) ||
        std::filesystem::file_size(source) != std::filesystem::file_size(destination)) return false;
    std::ifstream a(source, std::ios::binary), b(destination, std::ios::binary);
    return a && b && std::equal(std::istreambuf_iterator<char>(a), std::istreambuf_iterator<char>(),
                                std::istreambuf_iterator<char>(b), std::istreambuf_iterator<char>());
}

// Only explicitly published native prerequisites can feed a speculative
// consumer. This intentionally does not implement a private dependency graph.
class SpeculativeBuild {
public:
    struct Publication {
        std::string revision, profile, platform;
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files;
    };

    void forget(const std::string& target) { if (publications.erase(target)) ++publication_generation; }
    void record(const std::string& target, Publication receipt) {
        publications.insert_or_assign(target, std::move(receipt));
        ++publication_generation;
    }

    void consider(const Manifest& manifest, const std::optional<std::string>& manifest_snapshot,
        const std::string& selected, const std::string& profile, const std::string& platform,
        Coordinator& coordinator, const std::atomic_uint& pending_editor_inputs, ShellDependencyGraph& graph,
        const std::function<Message(std::vector<std::string>)>& request) {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        if (pending_editor_inputs.load(std::memory_order_acquire) != 0 || !coordinator.idle() ||
            manifest.targets.at(selected).kind != backend::ArtifactKind::executable ||
            !core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)) ||
            manifest.platforms.at(platform).linux_link != intermediate::LinuxLinkSettings{}) return;
        const auto state = request({"status", selected});
        const Key key {selected, profile, platform, state.fields[1], publication_generation};
        const auto now = Clock::now();
        if (key != observed) {
            observed = key;
            next_attempt = now + 300ms;
            return;
        }
        if (key == attempted || state.fields[2] != "ready" || state.fields[0] != "0" ||
            !state.fields[5].empty() || now < next_attempt) return;
        attempted = key;
        try {
            if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot) return;
            graph.invalidate_revisions();
            graph.refresh();
            const auto prerequisites = graph.dependency_order(selected);
            for (const auto& name : prerequisites) {
                if (name == selected) continue;
                if (graph.source_contract(name)) {
                    const auto checked = request({"check-result", name});
                    if (checked.fields[2] != "ready" || checked.fields[0] != "0") return;
                    continue;
                }
                const auto product = request({"artifact", name});
                const auto receipt = publications.find(name);
                if (product.fields[2] != "ready" || product.fields[0] != "0" || product.fields[5].empty() ||
                    receipt == publications.end() || receipt->second.revision != product.fields[1] ||
                    receipt->second.profile != profile || receipt->second.platform != platform ||
                    receipt->second.files.empty() ||
                    receipt->second.files.front().first.parent_path() != from_utf8(product.fields[5]).parent_path()) return;
                for (const auto& [source, destination] : receipt->second.files)
                    if (!same_artifact(source, destination)) return;
            }
            const auto checked = request({"check-result", selected});
            if (checked.fields[2] != "ready" || checked.fields[0] != "0" || checked.fields[1] != state.fields[1] ||
                pending_editor_inputs.load(std::memory_order_acquire) != 0 ||
                capture_manifest(manifest) != manifest_snapshot) return;
            const auto queued = request({"queue-build", selected, checked.fields[1]});
            // Queueing upgrades check-only to a new coordinator revision.
            // Never retry the same unsuccessful native revision on idle ticks.
            attempted = Key {selected, profile, platform, queued.fields[1], publication_generation};
        } catch (const std::exception&) {
            // Speculation is opportunistic; the explicit strict build reports
            // any dependency or manifest failure to the user on demand.
        }
    }

private:
    std::map<std::string, Publication> publications;
    std::uint64_t publication_generation{};
    using Key = std::tuple<std::string, std::string, std::string, std::string, std::uint64_t>;
    std::optional<Key> observed, attempted;
    std::chrono::steady_clock::time_point next_attempt{};
};

}
