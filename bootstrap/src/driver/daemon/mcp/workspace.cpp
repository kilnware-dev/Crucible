#include "driver/daemon/mcp/workspace.hpp"
#include "driver/daemon/detail.hpp"
#include <nlohmann/json.hpp>

namespace driver::daemon {
Message inspect_mcp_workspace(const Message& query, const std::atomic_uint& pending_editor_inputs,
    const std::string& identity, const Manifest& manifest, const std::string& selected,
    const std::string& profile, const std::string& platform,
    const std::map<std::string, std::string>& active, Coordinator& coordinator) {
    using Json = nlohmann::json;
    Json result;
    bool failed = false;
    try {
        const auto& f = query.fields;
        if (f.size() < 2 || f[0] != identity) { throw std::runtime_error("invalid workspace request"); }
        result = {{"workspace", identity}, {"version", 1}};
        if (f[1] == "workspace" && f.size() == 2) {
            result["name"] = manifest.name;
            result["target"] = selected;
            result["profile"] = profile;
            result["platform"] = platform;
            result["targets"] = Json::array();
            for (const auto& [name, target] : manifest.targets) {
                result["targets"].push_back({{"name", name}, {"kind", artifact_kind_name(target.kind)}, {"active", active.contains(name)}});
            }
        } else if (((f[1] == "status" || f[1] == "diagnostics") && f.size() == 4) ||
            (f[1] == "state_proofs" && (f.size() == 4 || f.size() == 7))) {
            if (!manifest.targets.contains(f[2]) || !active.contains(f[2])) {
                throw std::runtime_error("target is not active in this workspace");
            }
            result["target"] = f[2];
            result["editorAnalysis"] = "not included; use editor_analysis";
            if (pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                result["state"] = "pending";
            } else {
                const auto state = coordinator.handle({query.id, {"status", f[2]}}).fields;
                result["revision"] = state[1];
                result["state"] = state[2];
                if (!f[3].empty() && f[3] != state[1]) {
                    result["state"] = "stale";
                } else if (state[2] == "ready") {
                    result["exitCode"] = number(state[0]);
                    if (f[1] == "state_proofs") {
                        auto report = coordinator.state_proofs(f[2], state[1]);
                        const auto checked = coordinator.handle({query.id, {"status", f[2]}}).fields;
                        if (checked[1] != state[1] || checked[2] != "ready" ||
                            pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                            result["state"] = "stale";
                            result.erase("exitCode");
                        } else if (report.empty()) result["proofReport"] = nullptr;
                        else {
                            auto proof = Json::parse(report);
                            const auto root = frontend::SourceFileTable::canonicalize(manifest.file.parent_path());
                            // Like diagnostics, do not disclose provider paths
                            // outside the attached workspace via this endpoint.
                            for (auto list : {"functions", "points", "trustedPrimitives"}) if (proof.contains(list))
                                for (auto& item : proof[list]) if (item.contains("location") &&
                                    item["location"].contains("file")) {
                                    auto& location = item["location"];
                                    auto path = path_field(location["file"].get<std::string>());
                                    auto relative = path.lexically_relative(root);
                                    if (relative.empty() || *relative.begin() == ".." || relative.is_absolute()) {
                                        location.erase("file"); location["external"] = true;
                                    } else location["file"] = path_text(relative);
                                }
                            if (f.size()==7) {
                                auto file=std::filesystem::path{};
                                if (!f[5].empty()) {
                                    file=from_utf8(f[5]).lexically_normal();
                                    if (file.is_absolute() || file.empty() || *file.begin()=="..")
                                        throw std::runtime_error("proof source must be workspace-relative");
                                }
                                const auto offset=f[6].empty() ? std::optional<u64>{} : std::optional<u64>{number(f[6])};
                                for (auto list : {"functions","points"}) if (proof.contains(list)) {
                                    auto filtered=Json::array();
                                    for (auto& item:proof[list]) {
                                        if (!f[4].empty() && item.value("function","")!=f[4]) continue;
                                        const auto location=item.value("location",Json::object());
                                        if (!file.empty() && location.value("file","")!=path_text(file)) continue;
                                        if (offset) {
                                            const auto first=location.value("offset",u64{0});
                                            const auto length=location.value("length",u64{0});
                                            if (*offset<first || (*offset-first>=length && *offset!=first)) continue;
                                        }
                                        filtered.push_back(std::move(item));
                                    }
                                    proof[list]=std::move(filtered);
                                }
                            }
                            result["proofReport"] = std::move(proof);
                        }
                    } else if (f[1] == "diagnostics") {
                        auto diagnostics = coordinator.build_diagnostics(f[2], state[1]);
                        const auto verified = coordinator.handle({query.id, {"status", f[2]}}).fields;
                        if (verified[1] != state[1] || verified[2] != "ready" ||
                            pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                            result["state"] = "stale";
                            result.erase("exitCode");
                        } else {
                            result["scope"] = "completed build/check";
                            result["diagnostics"] = nullptr;
                            if (!diagnostics.empty()) {
                                const auto root = frontend::SourceFileTable::canonicalize(manifest.file.parent_path());
                                auto items = Json::array();
                                std::size_t omitted = 0;
                                const auto parsed = Json::parse(diagnostics);
                                for (const auto& item : parsed.at("diagnostics")) {
                                    // Expose only diagnostics with a source location within the
                                    // selected workspace, not external provider source or snippets.
                                    if (!item.contains("location") || !item.at("location").contains("path")) {
                                        ++omitted;
                                        continue;
                                    }
                                    const auto path = path_field(item.at("location").at("path").get<std::string>());
                                    auto child = path.begin();
                                    bool contained = true;
                                    for (auto part = root.begin(); part != root.end(); ++part, ++child) {
                                        if (child == path.end() || *child != *part) {
                                            contained = false;
                                            break;
                                        }
                                    }
                                    if (!contained) { ++omitted; continue; }
                                    const auto& location = item.at("location");
                                    items.push_back({{"severity", item.value("severity", "error")},
                                        {"code", item.value("code", "")}, {"message", item.value("message", "")},
                                        {"location", {{"path", path_text(path.lexically_relative(root))},
                                            {"line", location.value("line", 0)}, {"column", location.value("column", 0)},
                                            {"start_byte", location.value("start_byte", 0)}, {"end_byte", location.value("end_byte", 0)}}}});
                                }
                                result["diagnostics"] = std::move(items);
                                result["omittedDiagnostics"] = omitted;
                            }
                        }
                    } else {
                        result["timings"] = state[7];
                    }
                }
                if (pending_editor_inputs.load(std::memory_order_acquire) != 0) {
                    result["state"] = "pending";
                    result.erase("exitCode");
                    result.erase("timings");
                    result.erase("diagnostics");
                    result.erase("omittedDiagnostics");
                    result.erase("proofReport");
                }
            }
        } else {
            throw std::runtime_error("unsupported read-only workspace request");
        }
    } catch (const std::exception& e) {
        failed = true;
        result = {{"error", e.what()}};
    }
    auto payload = result.dump(-1, ' ', false, Json::error_handler_t::replace);
    if (payload.size() > 1024 * 1024) {
        failed = true;
        payload = R"({"error":"workspace response exceeds limit"})";
    }
    return {query.id, {failed ? "1" : "0", std::move(payload)}};
}
void serve_mcp_workspace(Listener& listener, std::stop_token stop, std::mutex& mutex,
    const std::atomic_uint& pending_editor_inputs, const std::string& identity,
    const Manifest& manifest, const std::string& selected, const std::string& profile,
    const std::string& platform, const std::map<std::string, std::string>& active, Coordinator& coordinator,
    const EditorInspectionStore& inspection) {
    while (!stop.stop_requested()) {
        try {
            auto connection = listener.accept(250ms);
            if (!connection) { continue; }
            auto query = connection->receive(2s);
            Message reply;
            if (query.fields.size() >= 2 && query.fields[1] == "editor_analysis") {
                std::string chosen, selected_profile, selected_platform;
                bool allowed = false;
                {
                    std::lock_guard lock(mutex);
                    const auto& f = query.fields;
                    allowed = f.size() == 5 && f[0] == identity && f[2] == selected &&
                        manifest.targets.contains(f[2]) && active.contains(f[2]) &&
                        f[3].size() <= 20 && f[4].size() <= 20 &&
                        f[3].find_first_not_of("0123456789") == std::string::npos &&
                        f[4].find_first_not_of("0123456789") == std::string::npos &&
                        (f[3].empty() == f[4].empty());
                    if (allowed) { chosen = selected; selected_profile = profile; selected_platform = platform; }
                }
                if (!allowed) {
                    reply = {query.id, {"1", R"({"error":"invalid selected editor analysis request"})"}};
                } else {
                    auto result = inspection.inspect(pending_editor_inputs, chosen, selected_profile, selected_platform,
                        query.fields[3], query.fields[4]);
                    result["workspace"] = identity;
                    result["version"] = 1;
                    auto payload = result.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                    if (payload.size() > 1024 * 1024) {
                        reply = {query.id, {"1", R"({"error":"workspace response exceeds limit"})"}};
                    } else { reply = {query.id, {"0", std::move(payload)}}; }
                }
            } else {
                std::lock_guard lock(mutex);
                reply = inspect_mcp_workspace(query, pending_editor_inputs, identity, manifest, selected, profile, platform, active, coordinator);
            }
            connection->send(reply, 2s);
            connection->await_confirmation(2s);
        } catch (const std::exception& e) {
            std::cerr << "MCP workspace: " << e.what() << '\n';
        }
    }
}
}
