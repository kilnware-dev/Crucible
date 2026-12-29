#pragma once

#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/manifest.hpp"

namespace driver::daemon {

// Owns dependency discovery and its revision cache for a single shell workspace.
// Calls are serialized by the shell owner, including editor and batch callers.
class ShellDependencyGraph {
public:
    ShellDependencyGraph(const Manifest& manifest, Coordinator& coordinator,
        const std::map<std::string, std::string>& active, const std::string& profile,
        const std::string& platform, const std::filesystem::path& installed_provider, bool batch, bool disk_only = false)
        : manifest(manifest), coordinator(coordinator), active(active), profile(profile), platform(platform),
          installed_provider(installed_provider), batch(batch), disk_only(disk_only) {}

    bool library_target(const std::string& name) const;
    bool source_contract(const std::string& name) const;
    bool static_tests_enabled(const std::string& name) const;
    void refresh(std::string_view root = {}, bool verify_inputs = false);
    std::vector<std::string> dependency_order(const std::string& target) const;
    void invalidate_revisions() { graph_revisions.clear(); }
    const std::vector<std::string>& ordered_targets() const { return library_order; }
    const std::map<std::string, std::string>& errors() const { return graph_errors; }
    std::vector<DocumentSnapshot> observed_inputs(const std::string& target) const;

private:
    std::filesystem::path build_root() const;
    const Manifest& manifest;
    Coordinator& coordinator;
    const std::map<std::string, std::string>& active;
    const std::string& profile;
    const std::string& platform;
    const std::filesystem::path& installed_provider;
    bool batch, disk_only;
    std::vector<std::string> library_order;
    std::map<std::string, std::vector<std::string>> edges;
    // Exact bytes (including absent candidates) from strict discovery. A
    // pending revision or a changed external descriptor must not reuse edges.
    using DiscoveryInputs = std::map<std::filesystem::path, std::shared_ptr<const std::string>>;
    std::map<std::string, DiscoveryInputs> discovery_inputs;
    std::map<std::string, DiscoveryInputs> observed;
    std::map<std::string, std::string> graph_revisions;
    std::map<std::string, std::string> graph_errors;
    std::map<std::string, std::string> batch_discovery_errors;
};

bool tests_enabled(const Manifest& manifest, const std::string& profile, backend::ArtifactKind kind);
std::vector<std::string> workspace_targets(const Manifest& manifest, std::string_view selected,
    std::string_view profile, std::string_view platform, std::size_t limit = 128);

} // namespace driver::daemon
