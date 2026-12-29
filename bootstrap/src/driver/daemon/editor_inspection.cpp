#include "driver/daemon/editor_inspection.hpp"
#include "driver/daemon/detail.hpp"

namespace driver::daemon {
std::vector<EditorDiagnostic> collect_editor_diagnostics(const CompilationResult& primary,
    const std::vector<CompilationResult>& supplemental, const EditorInspectionDocuments& documents, bool full_workspace) {
    std::vector<EditorDiagnostic> reports;
    const auto collect = [&](const CompilationResult& source) {
        if (source.structured_diagnostics.empty()) { return; }
        const auto parsed = nlohmann::json::parse(source.structured_diagnostics);
        for (const auto& diagnostic : parsed.at("diagnostics")) {
            if (!diagnostic.contains("location")) { reports.push_back({{}, diagnostic, {}}); continue; }
            auto path = path_field(diagnostic.at("location").at("path").get<std::string>());
            std::shared_ptr<const std::string> input;
            for (const auto& captured : source.inputs) {
                if (captured.path == path && captured.contents) { input = captured.contents; break; }
            }
            reports.push_back({std::move(path), diagnostic, std::move(input)});
        }
    };
    collect(primary);
    for (const auto& other : supplemental) {
        if (full_workspace && std::none_of(documents.begin(), documents.end(), [&](const auto& doc) {
            return other.direct_semantic.contains(doc.first);
        })) { continue; }
        collect(other);
    }
    return reports;
}

std::shared_ptr<const EditorInspection> make_editor_inspection(
    const std::filesystem::path& workspace, std::string target, std::string profile, std::string platform,
    const EditorInspectionDocuments& documents, const CompilationResult& primary,
    const std::vector<CompilationResult>& supplemental, const std::vector<EditorDiagnostic>& diagnostics) {
    using Json = nlohmann::json;
    auto snapshot = std::make_shared<EditorInspection>();
    snapshot->target = std::move(target);
    snapshot->profile = std::move(profile);
    snapshot->platform = std::move(platform);
    constexpr std::size_t max_inputs = 1024, max_bytes = 16 * 1024 * 1024;
    std::size_t bytes{};
    const auto add_inputs = [&](const std::vector<DocumentSnapshot>& inputs) {
        for (const auto& input : inputs) {
            if (std::any_of(snapshot->inputs.begin(), snapshot->inputs.end(), [&](const auto& prior) {
                return prior.path == input.path && prior.origin == input.origin && prior.contents == input.contents &&
                    prior.directory_extensions == input.directory_extensions;
            })) { continue; }
            if (snapshot->inputs.size() >= max_inputs || (input.contents && input.contents->size() > max_bytes - bytes)) {
                return false;
            }
            if (input.contents) { bytes += input.contents->size(); }
            snapshot->inputs.push_back(input);
        }
        return true;
    };
    if (!add_inputs(primary.inputs)) { return snapshot; }
    for (const auto& other : supplemental) {
        if (!add_inputs(other.inputs)) { return snapshot; }
    }
    if (documents.size() > 128 || diagnostics.size() > 1024 || primary.status == CompilationStatus::cancelled) {
        return snapshot;
    }
    const auto root = frontend::SourceFileTable::canonicalize(workspace);
    auto output = Json::array();
    std::size_t omitted_documents{}, omitted_diagnostics{}, marks_count{}, diagnostic_bytes{};
    std::set<std::filesystem::path> exposed_documents;
    const auto relative_to_workspace = [&](const std::filesystem::path& path) {
        const auto relative = path.lexically_relative(root);
        return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
    };
    for (const auto& [path, document] : documents) {
        const auto canonical = frontend::SourceFileTable::canonicalize(path);
        auto child = canonical.begin();
        bool contained = true;
        for (auto part = root.begin(); part != root.end(); ++part, ++child) {
            if (child == canonical.end() || *child != *part) { contained = false; break; }
        }
        if (!contained || child == canonical.end()) { ++omitted_documents; continue; }
        const auto registered = std::any_of(snapshot->inputs.begin(), snapshot->inputs.end(), [&](const auto& input) {
            return input.path == canonical && input.origin == DocumentOrigin::editor && input.contents &&
                *input.contents == document.second;
        });
        if (!registered) { ++omitted_documents; continue; }
        exposed_documents.insert(canonical);
        auto item = Json{{"path", path_text(canonical.lexically_relative(root))}, {"version", document.first},
            {"diagnostics", Json::array()}, {"semanticMarks", Json::array()}, {"semanticAvailable", false}};
        const auto& text = document.second;
        for (const auto& diagnostic : diagnostics) {
            if (diagnostic.path != canonical) { continue; }
            if (!diagnostic.input || *diagnostic.input != text) { ++omitted_diagnostics; continue; }
            const auto& location = diagnostic.item.at("location");
            const auto begin = location.at("start_byte").get<std::size_t>();
            const auto end = location.at("end_byte").get<std::size_t>();
            if (begin > end || end > text.size()) { ++omitted_diagnostics; continue; }
            auto message = diagnostic.item.value("message", "");
            if (message.size() > 4096 || message.size() > 256 * 1024 - diagnostic_bytes) { return snapshot; }
            diagnostic_bytes += message.size();
            for (const auto& input : snapshot->inputs) {
                if (relative_to_workspace(input.path)) { continue; }
                const auto external_path = path_text(input.path);
                if (!external_path.empty() && message.find(external_path) != std::string::npos) {
                    message = "Diagnostic references an external dependency; message withheld.";
                    break;
                }
            }
            auto report = Json{{"severity", diagnostic.item.value("severity", "error")},
                {"code", diagnostic.item.value("code", "")}, {"message", std::move(message)},
                {"startByte", begin}, {"endByte", end}};
            auto& reports = item["diagnostics"];
            if (std::find(reports.begin(), reports.end(), report) == reports.end()) { reports.push_back(std::move(report)); }
        }
        const CompilationResult* selected = nullptr;
        if (primary.direct_semantic.contains(canonical)) { selected = &primary; }
        else for (const auto& other : supplemental) {
            if (other.direct_semantic.contains(canonical)) { selected = &other; break; }
        }
        if (selected) {
            const auto captured = std::find_if(selected->inputs.begin(), selected->inputs.end(), [&](const auto& input) {
                return input.path == canonical && input.contents && *input.contents == text;
            });
            if (captured != selected->inputs.end()) {
                auto marks = selected->semantic.find(canonical);
                if (marks != selected->semantic.end()) {
                    item["semanticAvailable"] = true;
                    // The compiler's stable categories, expressed as names rather than ordinals.
                    static constexpr std::string_view kinds[]{"keyword", "type", "class", "function", "method", "variable",
                        "parameter", "property", "namespace", "enum", "enumMember", "typeParameter", "string", "number",
                        "comment", "operator", "controlKeyword"};
                    for (const auto& mark : marks->second) {
                        auto kind = static_cast<std::size_t>(mark.kind);
                        if (mark.offset > text.size() || mark.length > text.size() - mark.offset || kind >= std::size(kinds)) {
                            item["semanticAvailable"] = false;
                            item["semanticMarks"] = Json::array();
                            break;
                        }
                        if (++marks_count > 8192) { return snapshot; }
                        item["semanticMarks"].push_back({{"offset", mark.offset}, {"length", mark.length},
                            {"kind", kinds[kind]}, {"declaration", mark.declaration}});
                    }
                }
            }
        }
        output.push_back(std::move(item));
    }
    // Count diagnostics outside the open document set; never expose their paths.
    for (const auto& diagnostic : diagnostics) {
        if (!exposed_documents.contains(diagnostic.path)) { ++omitted_diagnostics; }
    }
    const bool diagnostic_limit_reached = std::any_of(diagnostics.begin(), diagnostics.end(), [](const auto& diagnostic) {
        return diagnostic.item.value("message", "") ==
            "semantic diagnostic limit reached; remaining function roots were not checked";
    });
    const auto analysis_status = primary.status == CompilationStatus::success ? "success" :
        primary.status == CompilationStatus::diagnostics_error ? "diagnostics_error" : "input_error";
    auto payload = Json{{"outcome", primary.exit_code()}, {"analysisStatus", analysis_status}, {"diagnosticLimitReached", diagnostic_limit_reached}, {"offsetEncoding", "UTF-8 bytes"},
        {"documents", std::move(output)}, {"omittedDocuments", omitted_documents},
        {"omittedDiagnostics", omitted_diagnostics}, {"scope", "accepted editor analysis of open workspace documents"}};
    snapshot->payload = payload.dump(-1, ' ', false, Json::error_handler_t::replace);
    if (snapshot->payload.size() > 512 * 1024) { snapshot->payload.clear(); return snapshot; }
    snapshot->available = true;
    return snapshot;
}

std::uint64_t EditorInspectionStore::begin() {
    std::lock_guard lock(mutex);
    auto next = std::make_shared<State>();
    next->epoch = state->epoch + 1;
    next->connected = true;
    state = next;
    return next->epoch;
}

void EditorInspectionStore::pending(std::uint64_t epoch, std::uint64_t generation) {
    std::lock_guard lock(mutex);
    if (!state->connected || state->epoch != epoch || generation < state->generation) { return; }
    state = std::make_shared<State>(State{epoch, generation, true, true, {}});
}

void EditorInspectionStore::publish(std::uint64_t epoch, std::uint64_t generation,
    std::shared_ptr<const EditorInspection> snapshot) {
    std::lock_guard lock(mutex);
    if (!state->connected || !state->pending || state->epoch != epoch || state->generation != generation) { return; }
    state = std::make_shared<State>(State{epoch, generation, true, false, std::move(snapshot)});
}

void EditorInspectionStore::disconnect(std::uint64_t epoch) {
    std::lock_guard lock(mutex);
    if (state->epoch != epoch) { return; }
    state = std::make_shared<State>(State{epoch, state->generation, false, false, {}});
}

nlohmann::json EditorInspectionStore::inspect(const std::atomic_uint& pending_inputs, std::string_view target,
    std::string_view profile, std::string_view platform, std::string_view expected_epoch,
    std::string_view expected_generation) const {
    using Json = nlohmann::json;
    std::shared_ptr<const State> captured;
    {
        std::lock_guard lock(mutex);
        captured = state;
    }
    Json result{{"target", target}, {"editorEpoch", std::to_string(captured->epoch)},
        {"editorGeneration", std::to_string(captured->generation)}, {"scope", "editor analysis"}};
    if (pending_inputs.load(std::memory_order_acquire) != 0 || captured->pending) {
        result["state"] = "pending";
        return result;
    }
    if ((!expected_epoch.empty() && expected_epoch != std::to_string(captured->epoch)) ||
        (!expected_generation.empty() && expected_generation != std::to_string(captured->generation))) {
        result["state"] = "stale";
        return result;
    }
    const auto& snapshot = captured->snapshot;
    if (!captured->connected || !snapshot || !snapshot->available) {
        result["state"] = "unavailable";
        return result;
    }
    if (snapshot->target != target || snapshot->profile != profile || snapshot->platform != platform ||
        !current_inputs(snapshot->inputs, {}, Clock::now() + 250ms)) {
        result["state"] = "stale";
        return result;
    }
    // Prepare the result outside all compiler and store locks.
    auto data = Json::parse(snapshot->payload);
    {
        std::lock_guard lock(mutex);
        if (captured != state || pending_inputs.load(std::memory_order_acquire) != 0) {
            result["state"] = "stale";
            return result;
        }
    }
    result.update(data);
    result["state"] = "ready";
    result["profile"] = profile;
    result["platform"] = platform;
    return result;
}
}
