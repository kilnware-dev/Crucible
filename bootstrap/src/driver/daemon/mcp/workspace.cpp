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
        } else if ((f[1] == "status" || f[1] == "diagnostics") && f.size() == 4) {
            if (!manifest.targets.contains(f[2]) || !active.contains(f[2])) {
                throw std::runtime_error("target is not active in this workspace");
            }
            result["target"] = f[2];
            result["editorAnalysis"] = "unavailable";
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
                    if (f[1] == "diagnostics") {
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
    const std::string& platform, const std::map<std::string, std::string>& active, Coordinator& coordinator) {
    while (!stop.stop_requested()) {
        try {
            auto connection = listener.accept(250ms);
            if (!connection) { continue; }
            auto query = connection->receive(2s);
            Message reply;
            {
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
