#pragma once

#include "driver/daemon/detail.hpp"

namespace driver::daemon::workspace_inputs {

inline bool within(const std::filesystem::path& path, const std::filesystem::path& parent) {
    auto part = path.begin();
    for (const auto& directory : parent)
        if (part == path.end() || *part++ != directory) return false;
    return true;
}

inline bool project_product(const ProjectSettings& settings, const std::filesystem::path& path) {
    if (!settings.generated_interface_cache.empty() && within(path, settings.generated_interface_cache)) return true;
    return std::any_of(settings.project_libraries.begin(), settings.project_libraries.end(),
        [&](const auto& library) { return within(path, library.second); });
}

inline bool observes(const ProjectSettings& settings, const std::vector<DocumentSnapshot>& inputs,
    const std::filesystem::path& path) {
    if (path == settings.entry) return true;
    if (std::any_of(inputs.begin(), inputs.end(), [&](const auto& input) {
        return input.path == path ||
            (input.origin == DocumentOrigin::directory && within(path, input.path));
    })) return true;
    const auto source_root = [&](const auto& root) {
        std::error_code error;
        return path == root || (std::filesystem::is_directory(root, error) && !error && within(path, root));
    };
    return std::any_of(settings.sources.begin(), settings.sources.end(), source_root) ||
        std::any_of(settings.include_paths.begin(), settings.include_paths.end(), source_root);
}

inline bool equal_bytes(const std::optional<std::string>& bytes,
    const std::shared_ptr<const std::string>& contents) {
    return static_cast<bool>(bytes) == static_cast<bool>(contents) &&
        (!bytes || *bytes == *contents);
}

inline DocumentSnapshot disk_snapshot(DocumentSnapshot input) {
    if (input.origin == DocumentOrigin::directory) {
        if (std::filesystem::is_directory(input.path))
            input.contents = std::make_shared<const std::string>(
                DocumentStore::directory_listing(input.path, input.directory_extensions));
        else input.contents.reset();
    } else {
        const auto bytes = read_disk(input.path);
        input.origin = bytes ? DocumentOrigin::disk : DocumentOrigin::missing;
        input.contents = bytes ? std::make_shared<const std::string>(std::move(*bytes)) : nullptr;
    }
    input.version = 0;
    return input;
}

inline std::optional<std::vector<DocumentSnapshot>> disk_equivalent(std::vector<DocumentSnapshot> inputs) {
    try {
        for (auto& input : inputs) {
            if (input.origin != DocumentOrigin::editor && input.origin != DocumentOrigin::deleted) continue;
            const auto bytes = read_disk(input.path);
            if (!equal_bytes(bytes, input.contents)) return {};
            input.origin = bytes ? DocumentOrigin::disk : DocumentOrigin::missing;
            input.version = 0;
        }
        if (!current_inputs(inputs)) return {};
        return inputs;
    } catch (const std::exception&) { return {}; }
}

} // namespace driver::daemon::workspace_inputs
