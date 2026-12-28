#pragma once
#include "driver/compilation_session.hpp"
#include <atomic>
#include <mutex>
#include <nlohmann/json.hpp>

namespace driver::daemon {
// Private compiler inputs and source contents never cross the MCP boundary.
struct EditorDiagnostic {
    std::filesystem::path path;
    nlohmann::json item;
    std::shared_ptr<const std::string> input;
};

using EditorInspectionDocuments = std::map<std::filesystem::path, std::pair<int, std::string_view>>;
std::vector<EditorDiagnostic> collect_editor_diagnostics(const CompilationResult& primary,
    const std::vector<CompilationResult>& supplemental, const EditorInspectionDocuments& documents, bool full_workspace);

struct EditorInspection {
    std::string target, profile, platform;
    // Serialized public data only. Private dependency witnesses are retained separately.
    std::string payload;
    std::vector<DocumentSnapshot> inputs;
    bool available{};
};

std::shared_ptr<const EditorInspection> make_editor_inspection(
    const std::filesystem::path& workspace, std::string target, std::string profile, std::string platform,
    const EditorInspectionDocuments& documents, const CompilationResult& primary,
    const std::vector<CompilationResult>& supplemental, const std::vector<EditorDiagnostic>& diagnostics);

class EditorInspectionStore {
public:
    std::uint64_t begin();
    void pending(std::uint64_t epoch, std::uint64_t generation);
    void publish(std::uint64_t epoch, std::uint64_t generation, std::shared_ptr<const EditorInspection> snapshot);
    void disconnect(std::uint64_t epoch);
    nlohmann::json inspect(const std::atomic_uint& pending_inputs, std::string_view target,
        std::string_view profile, std::string_view platform, std::string_view expected_epoch = {},
        std::string_view expected_generation = {}) const;
private:
    struct State {
        std::uint64_t epoch{}, generation{};
        bool connected{}, pending{};
        std::shared_ptr<const EditorInspection> snapshot;
    };
    mutable std::mutex mutex;
    std::shared_ptr<const State> state = std::make_shared<State>();
};
}
