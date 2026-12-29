#pragma once

#include "driver/daemon/persistent_builds.hpp"
#include "driver/daemon/shell_publication.hpp"
#include <cstdlib>

namespace driver::daemon {

// Persistent receipts are optional acceleration, never authority to accept
// stale source or overwrite a public output. The coordinator owns all
// accepted artifact copies and their exact input snapshots.
class WorkspacePublicationCache {
    std::optional<std::string> compiler;
    std::string context;
    std::map<std::string, std::string> attempted;

public:
    WorkspacePublicationCache(bool enabled, const std::filesystem::path& provider, bool incremental_native = false) {
        if (!enabled) return;
        compiler = PersistentBuilds::compiler_fingerprint();
        context = path_text(provider);
        context += '\0';
        context += incremental_native ? "native-mode=incremental" : "native-mode=whole-program";
        for (const auto* name : {"PATH", "INCLUDE", "LIB", "LIBPATH", "CPATH", "LD_LIBRARY_PATH"}) {
            context += '\0'; context += name; context += '=';
            if (const auto* value = std::getenv(name)) context += value;
        }
    }

    void forget(const std::string& target) { attempted.erase(target); }
    bool attempted_revision(const std::string& target, const Message& state) const {
        auto found = attempted.find(target);
        return found != attempted.end() && found->second == state.fields[1];
    }
    std::optional<std::string> key(const std::optional<std::string>& manifest,
        const std::filesystem::path& manifest_path, const std::string& profile,
        const std::string& platform, const std::string& target) const {
        if (!compiler || !manifest) return {};
        return PersistentBuilds::configuration_key(*compiler, *manifest,
            profile, platform, target, context + '\0' + path_text(manifest_path));
    }

    static std::filesystem::path receipt_path(const std::filesystem::path& destination) {
        auto receipt = destination.parent_path() / ".crucible-receipts" / destination.filename();
        receipt += ".json";
        return receipt;
    }

    bool restore(const std::string& target, const Message& state, const std::string& key,
        const std::filesystem::path& receipt_path, const std::filesystem::path& destination,
        const std::string& profile, const std::string& platform, Coordinator& coordinator,
        PublishedBuilds& published, bool defer_publication = false) {
        if (attempted_revision(target, state)) return false;
        attempted.insert_or_assign(target, state.fields[1]);
        auto restored = PersistentBuilds::load(receipt_path, key, destination);
        if (!restored || !coordinator.restore_build(target, std::move(restored->receipt), restored->artifact,
            restored->companions, restored->output_hashes)) return false;
        auto ready = coordinator.handle({0, {"artifact", target}});
        if (ready.fields[0] != "0" || ready.fields[5].empty()) return false;
        if (defer_publication) return true;
        auto private_artifact = from_utf8(ready.fields[5]);
        PublishedBuilds::Publication receipt{ready.fields[1], profile, platform, {{private_artifact, destination}}, {}, destination};
        for (const auto& companion : restored->companions)
            receipt.files.emplace_back(private_artifact.parent_path() / companion.filename(), companion);
        published.record(target, std::move(receipt));
        return true;
    }

    void store(const std::string& target, const Message& state, const std::string& key,
        const std::filesystem::path& receipt_path, const std::filesystem::path& primary,
        const PublishedBuilds::Publication& publication, Coordinator& coordinator) const {
        auto receipt = coordinator.capture_build_receipt(target, state.fields[1]);
        if (!receipt) return;
        std::vector<std::filesystem::path> companions, sources{from_utf8(state.fields[5])};
        for (const auto& [source, destination] : publication.files) {
            if (source == sources.front()) continue;
            sources.push_back(source); companions.push_back(destination);
        }
        (void)PersistentBuilds::store(receipt_path, key, *receipt, primary, companions, sources);
    }
};

} // namespace driver::daemon
