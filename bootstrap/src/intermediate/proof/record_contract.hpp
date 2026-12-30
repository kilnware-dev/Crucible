#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace intermediate::proof {
// A bounded producer transition, not source text or native code. Fully typed
// witnesses and SSA operands are independently checked against the consumer's
// resolved semantic types before replay. No producer region/IR identities
// escape the transition: instruction results are local numbered registers.
using RecordJson = nlohmann::json;

inline std::optional<RecordJson> decode_record_contract(std::string_view text) {
    if (text.empty() || text.size()>65536) return {};
    try {
        bool excessive=false;
        auto value=RecordJson::parse(text,[&](int depth,RecordJson::parse_event_t,RecordJson&) {
            if (depth>12) excessive=true;
            return !excessive;
        });
        if (excessive || !value.is_object() || value.size()!=7 ||
            !value.contains("name") || !value["name"].is_string() ||
            !value.contains("readonly") || !value["readonly"].is_boolean() ||
            !value.contains("receiver") || !value["receiver"].is_boolean() ||
            !value.contains("parameters") || !value["parameters"].is_array() || value["parameters"].size()>16 ||
            !value.contains("result") || !value["result"].is_object() ||
            !value.contains("operations") || !value["operations"].is_array() || value["operations"].size()>256 ||
            !value.contains("return") || !value["return"].is_number_unsigned()) return {};
        const auto typed=[](const RecordJson& type) {
            return type.is_object() && type.size()==8 && type.contains("name") && type["name"].is_string() &&
                type.contains("builtin") && type["builtin"].is_number_unsigned() &&
                type.contains("pointer") && type["pointer"].is_number_unsigned() &&
                type.contains("reference") && type["reference"].is_number_unsigned() &&
                type.contains("mutable") && type["mutable"].is_number_unsigned() &&
                type.contains("bytes") && type["bytes"].is_number_unsigned() &&
                type.contains("alignment") && type["alignment"].is_number_unsigned() &&
                type.contains("fields") && type["fields"].is_array() && type["fields"].size()<=64;
        };
        if (!typed(value["result"])) return {};
        for (const auto& parameter:value["parameters"]) if (!typed(parameter)) return {};
        for (const auto& op:value["operations"]) {
            if (!op.is_object() || op.size()!=7 || !op.contains("kind") || !op["kind"].is_string() ||
                !op.contains("register") || !op["register"].is_number_unsigned() ||
                !op.contains("type") || !op.contains("object") ||
                (!op["type"].is_null() && !typed(op["type"])) ||
                (!op["object"].is_null() && !typed(op["object"])) ||
                !op.contains("operands") || !op["operands"].is_array() || op["operands"].size()>2 ||
                !op.contains("index") || !op["index"].is_number_unsigned() ||
                !op.contains("literal") || !op["literal"].is_string() || op["literal"].get_ref<const std::string&>().size()>128) return {};
            for (const auto& operand:op["operands"]) if (!operand.is_number_unsigned()) return {};
        }
        // Canonical encoding also rejects duplicate JSON members (parser
        // normally keeps the last value), ambiguous spellings and extra text.
        if (value.dump()!=text) return {};
        return value;
    } catch (const nlohmann::json::exception&) { return {}; }
}
} // namespace intermediate::proof
