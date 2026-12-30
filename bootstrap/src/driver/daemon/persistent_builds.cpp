#include "driver/daemon/persistent_builds.hpp"

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>
#include <nlohmann/json.hpp>

#include <array>
#include <fstream>
#include <set>
#include <stdexcept>

namespace driver::daemon {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::size_t format_version = 1;
constexpr std::size_t max_receipt_bytes = 16 * 1024 * 1024;
constexpr std::size_t max_input_bytes = 256 * 1024 * 1024;
constexpr std::size_t max_restored_bytes = 512 * 1024 * 1024;
constexpr std::size_t max_inputs = 32768, max_companions = 1024;
constexpr std::size_t max_path_bytes = 32768, max_extensions = 256;
constexpr std::size_t max_directory_visits = 65536;
// LLVM's incremental SHA256 counter is 32 bits. Larger products remain
// buildable; do not make a receipt with a truncated byte count.
constexpr std::uintmax_t max_product_bytes = 0xffffffffULL;

void require(bool condition) {
    if (!condition) throw std::runtime_error("invalid or stale build receipt");
}

std::string utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

fs::path decode_path(std::string_view value) {
    require(!value.empty() && value.size() <= max_path_bytes &&
        value.find('\0') == std::string_view::npos);
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
}

bool is_absolute_normal(const fs::path& path) {
    return path.is_absolute() && path == path.lexically_normal();
}

bool canonical_path(const fs::path& path) {
    std::error_code ec;
    return is_absolute_normal(path) && fs::weakly_canonical(path, ec) == path && !ec;
}

bool regular_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(fs::symlink_status(path, ec)) && !ec &&
        canonical_path(path);
}

bool missing_path(const fs::path& path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    return (!ec && status.type() == fs::file_type::not_found) ||
        ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory;
}

bool basename_only(const fs::path& path) {
    const auto value = utf8(path);
    return !value.empty() && value.size() <= max_path_bytes &&
        value != "." && value != ".." &&
        value.find_first_of("/\\:\0", 0, 4) == std::string::npos &&
        path == path.filename() && !path.has_root_path();
}

std::string hex(std::array<std::uint8_t, 32> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string value;
    value.reserve(bytes.size() * 2);
    for (auto byte : bytes) {
        value.push_back(digits[byte >> 4]);
        value.push_back(digits[byte & 15]);
    }
    return value;
}

void hash_bytes(llvm::SHA256& hash, std::string_view value) {
    hash.update(llvm::StringRef(value.data(), value.size()));
}

std::string digest(std::string_view value) {
    llvm::SHA256 hash;
    hash_bytes(hash, value);
    return hex(hash.final());
}

bool valid_digest(std::string_view value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string digest_file(const fs::path& path) {
    require(regular_file(path));
    const auto size = fs::file_size(path);
    require(size <= max_product_bytes);
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input));
    llvm::SHA256 hash;
    std::array<char, 65536> data{};
    std::uintmax_t read = 0;
    while (input) {
        input.read(data.data(), data.size());
        const auto count = static_cast<std::size_t>(input.gcount());
        require(count <= size - read);
        hash_bytes(hash, std::string_view(data.data(), count));
        read += count;
    }
    require(input.eof() && !input.bad() && read == size &&
        regular_file(path) && fs::file_size(path) == size);
    return hex(hash.final());
}

// Do not allocate an unbounded buffer for untrusted receipt inputs. We need
// these exact current bytes for coordinator polling after restoring a build.
std::string read_bytes(const fs::path& path, std::size_t limit) {
    require(regular_file(path));
    const auto size = fs::file_size(path);
    require(size <= limit);
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input));
    std::string result(static_cast<std::size_t>(size), '\0');
    input.read(result.data(), static_cast<std::streamsize>(result.size()));
    require(static_cast<std::size_t>(input.gcount()) == result.size() &&
        !input.bad() && input.peek() == std::char_traits<char>::eof() &&
        !input.bad() && regular_file(path) && fs::file_size(path) == size);
    return result;
}

void require_keys(const Json& value, std::initializer_list<std::string_view> names) {
    require(value.is_object() && value.size() == names.size());
    for (auto name : names) require(value.contains(std::string(name)));
}

std::string field_string(const Json& value, std::size_t limit = max_path_bytes) {
    require(value.is_string());
    const auto& text = value.get_ref<const std::string&>();
    require(text.size() <= limit);
    return text;
}

std::string field_digest(const Json& value) {
    auto hash = field_string(value, 64);
    require(valid_digest(hash));
    return hash;
}

std::vector<std::string> path_strings(const std::vector<fs::path>& paths) {
    require(paths.size() <= max_inputs);
    std::vector<std::string> result;
    result.reserve(paths.size());
    for (const auto& path : paths) {
        require(is_absolute_normal(path));
        auto text = utf8(path);
        require(text.size() <= max_path_bytes);
        result.push_back(std::move(text));
    }
    return result;
}

std::vector<fs::path> field_paths(const Json& value) {
    require(value.is_array() && value.size() <= max_inputs);
    std::vector<fs::path> paths;
    paths.reserve(value.size());
    for (const auto& item : value) {
        auto path = decode_path(field_string(item));
        require(is_absolute_normal(path));
        paths.push_back(std::move(path));
    }
    return paths;
}

Json encode_plan(const std::optional<StaticTestPlan>& plan) {
    if (!plan) return nullptr;
    require(!plan->library_name.empty() && !plan->target_triple.empty() &&
        plan->library_name.size() <= max_path_bytes && plan->target_triple.size() <= max_path_bytes &&
        plan->library_name.find('\0') == std::string::npos && plan->target_triple.find('\0') == std::string::npos);
    return {{"library", plan->library_name}, {"triple", plan->target_triple},
        {"native_links", path_strings(plan->native_links)}, {"runtime_libraries", path_strings(plan->runtime_libraries)}};
}

std::optional<StaticTestPlan> decode_plan(const Json& value) {
    if (value.is_null()) return {};
    require_keys(value, {"library", "triple", "native_links", "runtime_libraries"});
    StaticTestPlan plan{field_string(value.at("library")), field_string(value.at("triple")),
        field_paths(value.at("native_links")), field_paths(value.at("runtime_libraries"))};
    (void)encode_plan(plan);
    return plan;
}

void validate_plan(const std::optional<StaticTestPlan>& plan, const std::set<fs::path>& verified) {
    if (!plan) return;
    // A cached test plan must not introduce a native link or runtime that
    // the original successful build did not capture and verify.
    for (const auto& path : plan->native_links) require(verified.contains(path));
    for (const auto& path : plan->runtime_libraries) require(verified.contains(path));
}

std::shared_ptr<const std::string> read_snapshot(const DocumentSnapshot& input, std::size_t& total) {
    require(canonical_path(input.path));
    std::shared_ptr<const std::string> bytes;
    switch (input.origin) {
        case DocumentOrigin::disk:
            require(input.directory_extensions.empty());
            bytes = std::make_shared<const std::string>(read_bytes(input.path,
                std::min(max_input_bytes, max_restored_bytes - total)));
            break;
        case DocumentOrigin::missing:
            require(input.directory_extensions.empty() && missing_path(input.path));
            break;
        case DocumentOrigin::directory:
            require(input.directory_extensions.size() <= max_extensions);
            if (!missing_path(input.path)) {
                std::error_code ec;
                require(fs::is_directory(fs::symlink_status(input.path, ec)) && !ec);
                bytes = std::make_shared<const std::string>(DocumentStore::directory_listing(input.path,
                    input.directory_extensions, std::chrono::steady_clock::time_point::max(), max_directory_visits));
            }
            break;
        default: require(false);
    }
    require(canonical_path(input.path));
    if (bytes) {
        require(bytes->size() <= max_input_bytes && bytes->size() <= max_restored_bytes - total);
        total += bytes->size();
    }
    return bytes;
}

Json encode_input(const DocumentSnapshot& input, std::size_t& total) {
    const auto address = utf8(input.path);
    require(address.size() <= max_path_bytes);
    const auto current = read_snapshot(input, total);
    require(static_cast<bool>(current) == static_cast<bool>(input.contents) &&
        (!current || *current == *input.contents));
    for (const auto& ext : input.directory_extensions)
        require(ext.size() <= max_path_bytes && ext.find('\0') == std::string::npos);
    const char* origin = input.origin == DocumentOrigin::disk ? "disk" :
        input.origin == DocumentOrigin::directory ? "directory" : "missing";
    return {{"path", address}, {"origin", origin}, {"extensions", input.directory_extensions},
        {"sha256", current ? Json(digest(*current)) : Json(nullptr)}};
}

DocumentSnapshot decode_input(const Json& value, std::size_t& total) {
    require_keys(value, {"path", "origin", "extensions", "sha256"});
    DocumentSnapshot input;
    input.path = decode_path(field_string(value.at("path")));
    const auto origin = field_string(value.at("origin"), 16);
    require(origin == "disk" || origin == "directory" || origin == "missing");
    input.origin = origin == "disk" ? DocumentOrigin::disk :
        origin == "directory" ? DocumentOrigin::directory : DocumentOrigin::missing;
    const auto& extensions = value.at("extensions");
    require(extensions.is_array() && extensions.size() <= max_extensions);
    for (const auto& ext : extensions) {
        auto name = field_string(ext);
        require(name.find('\0') == std::string::npos && input.directory_extensions.insert(std::move(name)).second);
    }
    input.contents = read_snapshot(input, total);
    const auto& hash = value.at("sha256");
    if (hash.is_null()) require(!input.contents);
    else require(input.contents && digest(*input.contents) == field_digest(hash));
    return input;
}

Json output_entry(const fs::path& path, const fs::path& parent) {
    require(path.parent_path() == parent && basename_only(path.filename()));
    return {{"name", utf8(path.filename())}, {"sha256", digest_file(path)}};
}

fs::path restore_output(const Json& value, const fs::path& parent, std::string& hash) {
    require_keys(value, {"name", "sha256"});
    auto name = decode_path(field_string(value.at("name")));
    require(basename_only(name));
    const auto path = parent / name;
    hash = field_digest(value.at("sha256"));
    require(digest_file(path) == hash);
    return path;
}

Json parse_receipt(std::string_view contents) {
    // Reject duplicate object keys and deeply nested untrusted receipt data.
    std::vector<std::set<std::string>> objects;
    return Json::parse(contents, [&](int depth, Json::parse_event_t event, Json& value) {
        require(depth <= 12);
        if (event == Json::parse_event_t::object_start) objects.emplace_back();
        else if (event == Json::parse_event_t::key)
            require(!objects.empty() && objects.back().insert(value.get<std::string>()).second);
        else if (event == Json::parse_event_t::object_end) {
            require(!objects.empty());
            objects.pop_back();
        }
        return true;
    });
}

bool write_receipt(const fs::path& path, const std::string& data) {
    require(data.size() <= max_receipt_bytes && canonical_path(path));
    fs::create_directories(path.parent_path());
    require(canonical_path(path) && (missing_path(path) || regular_file(path)));
    llvm::SmallString<256> temporary;
    int fd = -1;
    auto model = utf8(path) + ".tmp-%%%%%%%%";
    if (llvm::sys::fs::createUniqueFile(model, fd, temporary)) return false;
    bool wrote = false;
    {
        llvm::raw_fd_ostream out(fd, true);
        out << data;
        out.close();
        wrote = !out.has_error();
        if (!wrote) out.clear_error();
    }
    // Never unlink the old receipt before writing the new one. On failure,
    // only remove the uniquely created temporary, never another output.
    struct RemoveTemporary {
        llvm::StringRef name;
        bool active = true;
        ~RemoveTemporary() { if (active) (void)llvm::sys::fs::remove(name); }
    } cleanup{temporary.str()};
    if (wrote && canonical_path(path) && (missing_path(path) || regular_file(path)) &&
        !llvm::sys::fs::rename(temporary, utf8(path))) {
        cleanup.active = false;
        return true;
    }
    return false;
}
} // namespace

std::optional<std::string> PersistentBuilds::compiler_fingerprint() noexcept {
    try {
        static int image_anchor;
        const auto executable = llvm::sys::fs::getMainExecutable("", &image_anchor);
        require(!executable.empty());
        return digest_file(fs::canonical(decode_path(executable)));
    } catch (...) { return {}; }
}

std::string PersistentBuilds::configuration_key(std::string_view compiler_hash,
    std::string_view manifest_snapshot, std::string_view profile,
    std::string_view platform, std::string_view target, std::string_view extra_context) {
    llvm::SHA256 hash;
    for (auto field : {std::string_view("crucible-build-receipt-v1"), compiler_hash,
         manifest_snapshot, profile, platform, target, extra_context}) {
        const auto length = std::to_string(field.size()) + ":";
        hash_bytes(hash, length);
        hash_bytes(hash, field);
    }
    return hex(hash.final());
}

bool PersistentBuilds::store(const fs::path& receipt_path, std::string_view key,
    const BuildReceipt& receipt, const fs::path& primary, const std::vector<fs::path>& companions,
    const std::vector<fs::path>& source_products) noexcept {
    try {
        require(!key.empty() && key.size() <= max_path_bytes &&
            !receipt.inputs.empty() && receipt.inputs.size() <= max_inputs &&
            companions.size() <= max_companions &&
            (source_products.empty() || source_products.size() == companions.size() + 1));
        require(canonical_path(primary) && canonical_path(receipt_path) && primary != receipt_path);
        const auto parent = primary.parent_path();
        auto primary_json = output_entry(primary, parent);
        if (!source_products.empty())
            require(digest_file(source_products.front()) == field_digest(primary_json.at("sha256")));
        Json companion_json = Json::array();
        std::set<fs::path> outputs{primary};
        for (std::size_t i = 0; i < companions.size(); ++i) {
            const auto& path = companions[i];
            require(path != receipt_path && outputs.insert(path).second);
            auto entry = output_entry(path, parent);
            if (!source_products.empty())
                require(digest_file(source_products[i + 1]) == field_digest(entry.at("sha256")));
            companion_json.push_back(std::move(entry));
        }
        Json inputs = Json::array();
        std::set<fs::path> observed;
        std::size_t total = 0;
        for (const auto& input : receipt.inputs) {
            require(observed.insert(input.path).second);
            inputs.push_back(encode_input(input, total));
            if (input.origin == DocumentOrigin::disk) outputs.insert(input.path);
        }
        validate_plan(receipt.static_test_plan, outputs);
        require(receipt.diagnostics.size() + receipt.structured_diagnostics.size() <= max_receipt_bytes &&
            receipt.validation_diagnostics.size() + receipt.validation_structured_diagnostics.size() <= max_receipt_bytes);
        Json document{{"version", format_version}, {"configuration", key}, {"primary_path", utf8(primary)},
            {"primary", std::move(primary_json)}, {"companions", std::move(companion_json)},
            {"inputs", std::move(inputs)}, {"static_test_plan", encode_plan(receipt.static_test_plan)},
            {"diagnostics", receipt.diagnostics}, {"structured_diagnostics", receipt.structured_diagnostics},
            {"validation_diagnostics", receipt.validation_diagnostics},
            {"validation_structured_diagnostics", receipt.validation_structured_diagnostics}};
        return write_receipt(receipt_path, document.dump());
    } catch (...) { return false; }
}

std::optional<std::string> PersistentBuilds::product_fingerprint(const std::filesystem::path& path) noexcept {
    try { return digest_file(path); } catch (...) { return {}; }
}

bool PersistentBuilds::matches_product(const fs::path& path, std::string_view hash) noexcept {
    try { return valid_digest(hash) && digest_file(path) == hash; }
    catch (...) { return false; }
}

std::optional<RestoredBuild> PersistentBuilds::load(const fs::path& receipt_path,
    std::string_view key, const fs::path& expected_primary) noexcept {
    try {
        require(!key.empty() && key.size() <= max_path_bytes && canonical_path(expected_primary));
        const auto document = parse_receipt(read_bytes(receipt_path, max_receipt_bytes));
        require_keys(document, {"version", "configuration", "primary_path", "primary", "companions",
            "inputs", "static_test_plan", "diagnostics", "structured_diagnostics",
            "validation_diagnostics", "validation_structured_diagnostics"});
        require(document.at("version").is_number_unsigned() &&
            document.at("version").get<std::size_t>() == format_version &&
            field_string(document.at("configuration")) == key &&
            decode_path(field_string(document.at("primary_path"))) == expected_primary);
        RestoredBuild restored;
        const auto parent = expected_primary.parent_path();
        std::string hash;
        restored.artifact = restore_output(document.at("primary"), parent, hash);
        restored.output_hashes.push_back(std::move(hash));
        require(restored.artifact == expected_primary && restored.artifact != receipt_path);
        const auto& companions = document.at("companions");
        require(companions.is_array() && companions.size() <= max_companions);
        std::set<fs::path> outputs{restored.artifact};
        for (const auto& entry : companions) {
            auto path = restore_output(entry, parent, hash);
            require(path != receipt_path && outputs.insert(path).second);
            restored.companions.push_back(std::move(path));
            restored.output_hashes.push_back(std::move(hash));
        }
        const auto& inputs = document.at("inputs");
        require(inputs.is_array() && !inputs.empty() && inputs.size() <= max_inputs);
        std::set<fs::path> observed;
        std::size_t total = 0;
        for (const auto& entry : inputs) {
            auto input = decode_input(entry, total);
            require(observed.insert(input.path).second);
            if (input.origin == DocumentOrigin::disk) outputs.insert(input.path);
            restored.receipt.inputs.push_back(std::move(input));
        }
        restored.receipt.static_test_plan = decode_plan(document.at("static_test_plan"));
        validate_plan(restored.receipt.static_test_plan, outputs);
        restored.receipt.diagnostics = field_string(document.at("diagnostics"), max_receipt_bytes);
        restored.receipt.structured_diagnostics = field_string(document.at("structured_diagnostics"), max_receipt_bytes);
        restored.receipt.validation_diagnostics = field_string(document.at("validation_diagnostics"), max_receipt_bytes);
        restored.receipt.validation_structured_diagnostics = field_string(document.at("validation_structured_diagnostics"), max_receipt_bytes);
        return restored;
    } catch (...) { return {}; }
}

} // namespace driver::daemon
