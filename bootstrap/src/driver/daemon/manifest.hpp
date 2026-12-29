#pragma once
#include "backend/llvm/backend.hpp"
#include "frontend/library/interface.hpp"
#include <map>
#include <optional>
#include <string_view>
#include "frontend/preprocessor.hpp"
#include <string>
#include <vector>

namespace driver::daemon {
struct ManifestTarget {
    backend::ArtifactKind kind{backend::ArtifactKind::executable};
    std::filesystem::path entry, manifest_file;
    std::vector<std::filesystem::path> source_paths, sources, include_paths;
    std::vector<std::filesystem::path> library_paths;
    std::vector<std::string> link_targets;
    std::filesystem::path foreign_link, foreign_runtime;
};
struct ManifestPlatform {
    std::string triple;
    std::vector<frontend::library::Provider> providers;
    std::vector<std::filesystem::path> sources;
    frontend::GlobalDefines defines;
    std::set<std::string> types;
    bool inherit_target_types{false};
    intermediate::LinuxLinkSettings linux_link;
};
struct Manifest {
    std::filesystem::path file, output_directory, extends;
    std::vector<std::filesystem::path> subfolders, manifest_files;
    bool format_declared{}, local_configuration{};
    std::string name, version, description, default_target;
    std::map<std::string, ManifestTarget> targets;
    std::map<std::string, std::string> frontends;
    std::map<std::string, std::string> interface_generators;
    std::vector<frontend::library::Provider> providers;
    std::string default_profile{"debug"}, default_platform{"host"};
    std::map<std::string, ManifestPlatform> platforms{{"host", {"host", {}}}};
    std::map<std::string, std::string> profiles{{"debug", "O0"}, {"release", "O2"}};
    std::map<std::string, bool> profile_tests, profile_debug, profile_proofs;
};
// Schema 1 deliberately accepts a strict YAML mapping/sequence subset.
// Reject unsupported YAML syntax rather than silently misinterpreting it.
Manifest read_manifest(const std::filesystem::path& file);
std::string target_name(std::string_view id);
std::filesystem::path target_directory(std::string_view id);
std::optional<std::string> capture_manifest(const Manifest& manifest);
void select_platform(Manifest& manifest, const std::string& platform);
std::string artifact_kind_name(backend::ArtifactKind kind);
backend::ArtifactKind parse_artifact_kind(std::string_view kind);
std::string artifact_extension(backend::ArtifactKind kind, std::string_view triple = "host");
}
