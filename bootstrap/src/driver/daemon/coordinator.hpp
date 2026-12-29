#pragma once
#include "driver/compilation_session.hpp"
#include "driver/daemon/protocol.hpp"
#include <functional>

namespace driver::daemon {
// Serialized revision coordinator, independent of the platform transport.
class Coordinator {
public:
    Coordinator(ArtifactEmitter emitter, std::filesystem::path artifact_directory, std::filesystem::path installed_provider = {},
                core::DiagnosticOptions options = {core::DiagnosticFormat::json},
                std::function<void()> wake = {}, bool automatic_builds = true,
                std::function<void(std::string_view, CompilationStage)> foreground_progress = {});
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
    Message handle(const Message& request);
    // In-process editor owner already serialized the mutation with the workspace.
    // Wire clients must still supply an exact project revision.
    void update_editor_document(std::string_view target, const std::filesystem::path& path,
        std::uint64_t version, const std::optional<std::string>& contents);
    std::map<std::string, std::string> ready_build_revisions() const;
    bool external_work_pending(std::string_view target, std::string_view revision) const;
    std::string build_diagnostics(std::string_view target, std::string_view revision);
    std::shared_ptr<const std::string> read_input(std::string_view target, const std::filesystem::path& path) const;
    std::unique_ptr<CompilationSession> editor_session(std::string_view target) const;
private:
    class Impl;
    std::unique_ptr<Impl> impl;
};
}
