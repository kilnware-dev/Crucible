#pragma once
#include "driver/compilation_session.hpp"
#include "driver/daemon/build_receipt.hpp"
#include "driver/daemon/protocol.hpp"
#include <functional>

namespace driver::daemon {
// Serialized revision coordinator, independent of the platform transport.
class Coordinator {
public:
    Coordinator(ArtifactEmitter emitter, std::filesystem::path artifact_directory, std::filesystem::path installed_provider = {},
                core::DiagnosticOptions options = {core::DiagnosticFormat::json},
                std::function<void()> wake = {}, bool automatic_builds = true,
                std::function<void(std::string_view, CompilationStage)> foreground_progress = {},
                bool workspace_builds = false, bool incremental_native = false,
                std::function<void(std::string_view, const CompilationResult&)> completed_compilation = {});
    ~Coordinator();
    bool shutdown() const;
    bool idle() const;
    struct ActiveWork {
        std::string target;
        std::uint64_t revision;
        bool check_only;
        CompilationStage stage;
        bool operator==(const ActiveWork&) const = default;
    };
    std::optional<ActiveWork> active_work() const;
    void tick(std::string_view target = {});
    void defer(std::string_view target);
    void collect();
    void interrupt_active_build();
    // Passive editor changes only interrupt explicitly requested editing snapshots.
    void interrupt_editor_build();
    std::vector<std::string> notify_saved_document(const std::filesystem::path& path);
    // Passive launch observation: never polls sources or queues work.
    struct LaunchState {
        enum class Phase { idle, pending, succeeded, failed, cancelled };
        Phase phase{Phase::idle};
        std::string revision;
        std::filesystem::path artifact;
        std::string message;
    };
    LaunchState launch_state(std::string_view target) const;
    bool disk_build_revision(std::string_view target, std::string_view revision) const;
    bool editing_build_pending(std::string_view target) const;
    bool saved_build_requested(std::string_view target) const;
    bool build_blocked(std::string_view target) const;
    bool explicit_build_current(std::string_view target, std::string_view revision) const;
    void request_disk_dependency(std::string_view target);
    // A blocked dependency cannot cause a pending target to starve unrelated work.
    void block_build(std::string_view target, std::string message, std::vector<DocumentSnapshot> inputs = {});
    void unblock_build(std::string_view target);
    void publication_failed(std::string_view target, std::string message);
    std::optional<BuildReceipt> capture_build_receipt(std::string_view target, std::string_view revision);
    bool restore_build(std::string_view target, BuildReceipt receipt,
        const std::filesystem::path& artifact, const std::vector<std::filesystem::path>& companions,
        const std::vector<std::string>& output_hashes);
    Message handle(const Message& request);
    // In-process editor owner already serialized the mutation with the workspace.
    // Wire clients must still supply an exact project revision.
    void update_editor_document(std::string_view target, const std::filesystem::path& path,
        std::uint64_t version, const std::optional<std::string>& contents);
    std::map<std::string, std::string> ready_build_revisions() const;
    bool external_work_pending(std::string_view target, std::string_view revision) const;
    std::string state_proofs(std::string_view target, std::string_view revision);
    std::string build_diagnostics(std::string_view target, std::string_view revision);
    std::shared_ptr<const std::string> read_input(std::string_view target, const std::filesystem::path& path, bool disk_only = false) const;
    std::unique_ptr<CompilationSession> editor_session(std::string_view target) const;
private:
    class Impl;
    std::unique_ptr<Impl> impl;
};
}
