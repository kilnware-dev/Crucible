#include "driver/daemon/mcp/server.hpp"
#include "driver/daemon/detail.hpp"
#include "core/version.hpp"
#include <nlohmann/json.hpp>

namespace driver::daemon {
int run_mcp_proxy(std::string_view workspace) {
    using Json = nlohmann::json;
    constexpr std::size_t limit = 1024 * 1024;
    if (workspace.empty() || workspace.size() > 20 || workspace.find_first_not_of("0123456789") != std::string_view::npos) {
        std::cerr << "Invalid MCP workspace identity\n";
        return 2;
    }
    const auto send = [](const Json& value) {
        std::cout << value.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n' << std::flush;
    };
    const auto error = [&](const Json& id, int code, const char* message) {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}});
    };
    const Json target_schema = {{"type", "object"}, {"additionalProperties", false},
        {"required", Json::array({"target"})}, {"properties", {
            {"target", {{"type", "string"}, {"maxLength", 128}}},
            {"revision", {{"type", "string"}, {"maxLength", 20}}}}}};
    const Json proof_schema = {{"type","object"},{"additionalProperties",false},
        {"required",Json::array({"target"})},{"properties",{
            {"target",{{"type","string"},{"maxLength",128}}},
            {"revision",{{"type","string"},{"maxLength",20}}},
            {"function",{{"type","string"},{"maxLength",256}}},
            {"file",{{"type","string"},{"maxLength",1024}}},
            {"offset",{{"type","integer"},{"minimum",0}}}
        }}};
    const Json editor_schema = {{"type", "object"}, {"additionalProperties", false},
        {"required", Json::array({"target"})}, {"properties", {
            {"target", {{"type", "string"}, {"maxLength", 128}}},
            {"editorEpoch", {{"type", "string"}, {"maxLength", 20}}},
            {"editorGeneration", {{"type", "string"}, {"maxLength", 20}}}}},
        {"dependentRequired", {{"editorEpoch", Json::array({"editorGeneration"})},
            {"editorGeneration", Json::array({"editorEpoch"})}}}};
    const Json tools = Json::array({
        {{"name", "workspace"}, {"description", "Describe the selected live Crucible workspace and its targets."},
            {"inputSchema", {{"type", "object"}, {"additionalProperties", false}}}, {"annotations", {{"readOnlyHint", true}}}},
        {{"name", "status"}, {"description", "Inspect current active target status and labelled last completed timings."},
            {"inputSchema", target_schema}, {"annotations", {{"readOnlyHint", true}}}},
        {{"name", "diagnostics"}, {"description", "Current revision completed build/check diagnostics only; not live editor analysis."},
            {"inputSchema", target_schema}, {"annotations", {{"readOnlyHint", true}}}},
        {{"name", "state_proofs"}, {"description", "Inspect inferred state requirements, transitions and facts for a current target, optionally at a function or source byte offset."},
            {"inputSchema", proof_schema}, {"annotations", {{"readOnlyHint", true}}}},
        {{"name", "editor_analysis"}, {"description", "Inspect the accepted LSP editor analysis of open workspace documents; no new compilation."},
            {"inputSchema", editor_schema}, {"annotations", {{"readOnlyHint", true}}}}
    });
    bool negotiated = false, initialized = false;
    for (;;) {
        std::string line;
        bool oversized = false;
        int ch;
        while ((ch = std::cin.get()) != EOF && ch != '\n') {
            if (line.size() == limit) { oversized = true; break; }
            line.push_back(static_cast<char>(ch));
        }
        if (oversized) { error(nullptr, -32600, "MCP message exceeds limit"); return 2; }
        if (ch == EOF) { return line.empty() ? 0 : 2; }
        Json request;
        try {
            request = Json::parse(line, [](int depth, Json::parse_event_t, Json&) {
                if (depth > 64) { throw std::runtime_error("MCP JSON nesting exceeds limit"); }
                return true;
            }, false);
        } catch (const std::exception&) {
            error(nullptr, -32700, "Invalid JSON or excessive nesting");
            continue;
        }
        if (request.is_discarded()) { error(nullptr, -32700, "Parse error"); continue; }
        if (!request.is_object() || request.value("jsonrpc", Json{}) != "2.0" ||
            !request.contains("method") || !request["method"].is_string()) {
            error(nullptr, -32600, "Invalid Request"); continue;
        }
        const bool notification = !request.contains("id");
        const auto id = request.value("id", Json(nullptr));
        if (!notification && !id.is_string() && !id.is_number_integer()) {
            error(nullptr, -32600, "Invalid request id"); continue;
        }
        const auto method = request["method"].get<std::string>();
        const auto params = request.value("params", Json::object());
        if (!params.is_object()) {
            if (!notification) { error(id, -32602, "Invalid params"); }
            continue;
        }
        if (notification) {
            if (method == "notifications/initialized" && negotiated) { initialized = true; }
            continue;
        }
        const auto reply = [&](Json result) { send({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}); };
        if (method == "ping") { reply(Json::object()); continue; }
        if (method == "initialize") {
            if (negotiated || !params.contains("protocolVersion") || !params["protocolVersion"].is_string() ||
                !params.contains("capabilities") || !params["capabilities"].is_object() ||
                !params.contains("clientInfo") || !params["clientInfo"].is_object()) {
                error(id, -32602, "Invalid initialize request"); continue;
            }
            const auto requested = params["protocolVersion"].get<std::string>();
            const auto version = requested == "2025-03-26" || requested == "2025-06-18" ? requested : "2025-11-25";
            negotiated = true;
            reply({{"protocolVersion", version}, {"capabilities", {{"tools", Json::object()}}},
                {"serverInfo", {{"name", "Crucible"}, {"version", crucible_version}}}});
            continue;
        }
        if (!initialized) { error(id, -32600, "Initialize MCP first"); continue; }
        if (method == "tools/list") { reply({{"tools", tools}}); continue; }
        if (method != "tools/call") { error(id, -32601, "Method not found"); continue; }
        const auto name = params.value("name", Json{});
        const auto args = params.value("arguments", Json::object());
        if (!name.is_string() || !args.is_object()) { error(id, -32602, "Invalid tool call"); continue; }
        std::vector<std::string> fields{std::string(workspace), name.get<std::string>()};
        if (name == "workspace") {
            if (!args.empty()) { error(id, -32602, "Unexpected arguments"); continue; }
        } else if (name == "state_proofs") {
            const auto target = args.value("target",Json{});
            const auto revision = args.value("revision",Json(""));
            const auto function = args.value("function",Json(""));
            const auto file = args.value("file",Json(""));
            const auto offset = args.value("offset",Json(nullptr));
            const auto valid_string=[](const Json& value,usize limit) {
                return value.is_string() && value.get_ref<const std::string&>().size()<=limit;
            };
            const auto count=usize{1}+args.contains("revision")+args.contains("function")+args.contains("file")+args.contains("offset");
            if (!valid_string(target,128) || target.get_ref<const std::string&>().empty() ||
                !valid_string(revision,20) || revision.get_ref<const std::string&>().find_first_not_of("0123456789")!=std::string::npos ||
                !valid_string(function,256) || !valid_string(file,1024) ||
                (!offset.is_null() && (!offset.is_number_unsigned() || file.get_ref<const std::string&>().empty())) ||
                args.size()!=count) { error(id,-32602,"Invalid proof target, revision or source position");continue; }
            fields.push_back(target.get<std::string>());fields.push_back(revision.get<std::string>());
            fields.push_back(function.get<std::string>());fields.push_back(file.get<std::string>());
            fields.push_back(offset.is_null() ? "" : std::to_string(offset.get<u64>()));
        } else if (name == "status" || name == "diagnostics") {
            const auto target = args.value("target", Json{});
            const auto revision = args.value("revision", Json(""));
            if (!target.is_string() || !revision.is_string() || args.size() > (args.contains("revision") ? 2 : 1) ||
                target.get_ref<const std::string&>().empty() || target.get_ref<const std::string&>().size() > 128 ||
                revision.get_ref<const std::string&>().size() > 20 ||
                revision.get_ref<const std::string&>().find_first_not_of("0123456789") != std::string::npos) {
                error(id, -32602, "Invalid target or revision"); continue;
            }
            fields.push_back(target.get<std::string>());
            fields.push_back(revision.get<std::string>());
        } else if (name == "editor_analysis") {
            const auto target = args.value("target", Json{});
            const auto epoch = args.value("editorEpoch", Json(""));
            const auto generation = args.value("editorGeneration", Json(""));
            const auto valid_revision = [](const Json& value) {
                return value.is_string() && value.get_ref<const std::string&>().size() <= 20 &&
                    value.get_ref<const std::string&>().find_first_not_of("0123456789") == std::string::npos;
            };
            const bool paired = args.contains("editorEpoch") && args.contains("editorGeneration");
            if (!target.is_string() || target.get_ref<const std::string&>().empty() ||
                target.get_ref<const std::string&>().size() > 128 || !valid_revision(epoch) || !valid_revision(generation) ||
                args.size() != (paired ? 3 : 1) ||
                (paired && (epoch.get_ref<const std::string&>().empty() || generation.get_ref<const std::string&>().empty()))) {
                error(id, -32602, "Invalid target or editor revision"); continue;
            }
            fields.push_back(target.get<std::string>());
            fields.push_back(epoch.get<std::string>());
            fields.push_back(generation.get<std::string>());
        } else { error(id, -32602, "Unknown tool"); continue; }
        bool failed = false;
        std::string content;
        try {
            auto connection = Connection::connect(workspace);
            const auto request_id = random_id();
            connection.send({request_id, std::move(fields)}, 2s);
            const auto response = connection.receive(5s);
            if (response.id != request_id || response.fields.size() != 2 || response.fields[1].size() > limit) {
                throw std::runtime_error("Invalid workspace response");
            }
            connection.confirm(2s);
            failed = response.fields[0] != "0";
            content = response.fields[1];
        } catch (const std::exception& e) {
            failed = true;
            content = e.what();
        }
        reply({{"content", Json::array({{{"type", "text"}, {"text", content}}})}, {"isError", failed}});
    }
}
}
