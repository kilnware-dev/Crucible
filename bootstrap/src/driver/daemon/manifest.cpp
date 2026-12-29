#include "driver/daemon/manifest.hpp"
#include "core/native_target.hpp"
#include "frontend/edition.hpp"
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <algorithm>
#include <fstream>
#include <set>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace driver::daemon {
namespace {
std::string_view trim(std::string_view value) {
    auto begin = value.find_first_not_of(" \r\n");
    if (begin == std::string_view::npos)return {};
    auto end = value.find_last_not_of(" \r\n"); return value.substr(begin, end - begin + 1);
}
std::string_view strip_comment(std::string_view value) {
    char quote{};
    for (std::size_t i = 0; i<value.size(); ++i) {
        char c = value[i];
        if (quote) {
            if (c == '\\'&&quote == '"') { if (i + 1<value.size())++i; continue; }
            if (c == quote) {
                if (quote == '\''&&i + 1<value.size() && value[i + 1] == '\'') { ++i; continue; }
                quote = 0;
            }
        } else if ((c == '\'' || c == '"') && (i == 0 || value[i - 1] == ' ' || value[i - 1] == ':')) quote = c;
        else if (c == '#'&&(i == 0 || value[i - 1] == ' '))return value.substr(0, i);
    }
    if (quote)throw std::runtime_error("unclosed quoted scalar");
    return value;
}
std::string scalar(std::string_view value) {
    value = trim(value); if (value.empty())throw std::runtime_error("expected scalar value");
    if (value.front() == '"' || value.front() == '\'') {
        char quote = value.front(); std::string result;
        for (std::size_t i = 1; i<value.size(); ++i) {
            char c = value[i];
            if (c == quote) {
                if (quote == '\''&&i + 1<value.size() && value[i + 1] == '\'') { result += '\''; ++i; continue; }
                if (!trim(value.substr(i + 1)).empty())throw std::runtime_error("trailing quoted scalar content");
                return result;
            }
            if (c == '\\'&&quote == '"') {
                if (++i >= value.size())throw std::runtime_error("invalid escape");
                switch (value[i]) {
                    case '"':result += '"'; break; case '\\':result += '\\'; break;
                    case 'n':result += '\n'; break; case 't':result += '\t'; break;
                    default:throw std::runtime_error("unsupported quoted YAML escape");
                }
            } else result += c;
        }
        throw std::runtime_error("unterminated quoted scalar");
    }
    if (std::string_view("[]{}&*!|>@`%").find(value.front()) != std::string_view::npos ||
       value.find(": ") != std::string_view::npos || value == "null" || value == "~")
        throw std::runtime_error("unsupported YAML scalar; quote literal strings");
    return std::string(value);
}
bool valid_type_name(std::string_view value) {
    for (;;) {
        auto separator = value.find("::");
        if (!frontend::valid_define(value.substr(0, separator)))return false;
        if (separator == std::string_view::npos)return true;
        value.remove_prefix(separator + 2);
    }
}
bool valid_id(std::string_view value) {
    if (value.empty() || value.size()>64 || value == "." || value == "..")return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a'&&c <= 'z') || (c >= 'A'&&c <= 'Z') || (c >= '0'&&c <= '9') || c == '_' || c == '-' || c == '.';
    });
}
std::pair<std::string, std::string_view> mapping(std::string_view value) {
    auto colon = value.find(':');
    if (colon == std::string_view::npos)throw std::runtime_error("expected key: value");
    auto key = std::string(trim(value.substr(0, colon)));
    if (!valid_id(key))throw std::runtime_error("invalid YAML mapping key");
    return {key, trim(value.substr(colon + 1))};
}
std::filesystem::path resolved(const std::filesystem::path& parent, std::string_view value) {
    if (value.empty() || value.find_first_of("\r\n\0", 0, 3) != std::string_view::npos)throw std::runtime_error("invalid manifest path");
    std::filesystem::path path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
    return std::filesystem::weakly_canonical(parent / path);
}
bool supported_triple(const std::string& triple) {
    return core::supported_target_triple(core::resolve_target_triple(triple));
}
bool inside(const std::filesystem::path& child, const std::filesystem::path& directory) {
    auto relative = child.lexically_relative(directory);
    return !relative.empty() && !relative.is_absolute()&&*relative.begin() != "..";
}

void add_provider(std::vector<frontend::library::Provider>& paths, std::string_view item, const std::filesystem::path& parent) {
    if (paths.size() >= 64)throw std::runtime_error("too many providers");
    using Kind = frontend::library::Provider::Kind;
    if (item.starts_with("type:")) {
        auto type = scalar(item.substr(5));
        if (type != "directory")throw std::runtime_error("unknown provider type: "+type);
        paths.push_back({Kind::directory, {}});
    } else paths.push_back({Kind::directory, resolved(parent, scalar(item))});
}
void provider_field(std::vector<frontend::library::Provider>& paths, std::string_view value, const std::filesystem::path& parent) {
    auto [key, rest] = mapping(value);
    if (paths.empty() || key != "path" || !paths.back().path.empty())throw std::runtime_error("expected provider path field");
    paths.back().path = resolved(parent, scalar(rest));
}

}
std::string artifact_kind_name(backend::ArtifactKind kind) {
    switch (kind) {
    case backend::ArtifactKind::executable:return "executable";
    case backend::ArtifactKind::object:return "object";
    case backend::ArtifactKind::assembly:return "assembly";
    case backend::ArtifactKind::llvm_ir:return "llvm-ir";
    case backend::ArtifactKind::bitcode:return "bitcode";
    case backend::ArtifactKind::static_library:return "static";
    case backend::ArtifactKind::shared_library:return "shared";
    case backend::ArtifactKind::library_interface:return "interface";
    }
    throw std::runtime_error("invalid artifact kind");
}
backend::ArtifactKind parse_artifact_kind(std::string_view kind) {
    if (kind == "library-interface")return backend::ArtifactKind::library_interface;
    for (auto k:{backend::ArtifactKind::executable, backend::ArtifactKind::object, backend::ArtifactKind::assembly,
                backend::ArtifactKind::llvm_ir, backend::ArtifactKind::bitcode, backend::ArtifactKind::static_library, backend::ArtifactKind::shared_library, backend::ArtifactKind::library_interface})
        if (artifact_kind_name(k) == kind)return k;
    throw std::runtime_error("unknown target artifact kind");
}
std::string artifact_extension(backend::ArtifactKind kind, std::string_view spelling) {
    const bool windows = core::resolve_target_triple(spelling).isOSWindows();
    switch (kind) {
    case backend::ArtifactKind::executable: return windows ? ".exe" : "";
    case backend::ArtifactKind::object: return windows ? ".obj" : ".o";
    case backend::ArtifactKind::assembly: return ".s";
    case backend::ArtifactKind::llvm_ir: return ".ll";
    case backend::ArtifactKind::bitcode: return ".bc";
    case backend::ArtifactKind::static_library: return windows ? ".lib" : ".a";
    case backend::ArtifactKind::shared_library: return windows ? ".dll" : ".so";
    case backend::ArtifactKind::library_interface: return ".cbi";
    }
    throw std::runtime_error("invalid artifact extension");
}
static Manifest read_manifest_fragment(const std::filesystem::path& file) {
    Manifest manifest; manifest.file = std::filesystem::weakly_canonical(std::filesystem::absolute(file));
    std::ifstream input(manifest.file, std::ios::binary);
    if (!input)throw std::runtime_error("cannot open Cinnabar manifest: " + manifest.file.string());
    const auto parent = manifest.file.parent_path();
    manifest.output_directory = resolved(parent, ".build");
    std::string section, target, sequence;
    std::set<std::string> top, metadata, defaults, profile_names, platform_names;
    std::map<std::string, std::set<std::string>> platform_fields;
    std::string profile, platform;
    std::map<std::string, std::set<std::string>> target_fields;
    std::string line; std::size_t number{}, bytes{};
    while (std::getline(input, line)) {
        ++number; bytes += line.size() + 1;
        if (bytes>1024 * 1024)throw std::runtime_error("manifest exceeds 1 MiB");
        try {
            if (number == 1 && line.starts_with("\xef\xbb\xbf"))line.erase(0, 3);
            if (line.find('\t') != std::string::npos)throw std::runtime_error("use spaces, not tabs");
            auto content = strip_comment(line);
            if (trim(content).empty())continue;
            auto indent = content.find_first_not_of(' ');
            auto value = trim(content.substr(indent));
            if (indent == 0) {
                auto [key, rest] = mapping(value);
                if (!top.insert(key).second)throw std::runtime_error("duplicate top-level key");
                section = key; target.clear(); sequence.clear();
                if (key == "schema") { if (scalar(rest) != "1")throw std::runtime_error("unsupported manifest schema"); }
                else if (key == "version") {
                    const auto edition = scalar(rest);
                    if (edition != frontend::language_edition && edition != frontend::legacy_language_edition)
                        throw std::runtime_error("unsupported project format");
                }
                else if (key == "compiler") { (void)scalar(rest); /* temporary Crucible host does not launch another compiler */}
                else if (key == "extends")manifest.extends = resolved(parent, scalar(rest));
                else if (key == "subfolders") { if (!rest.empty() && rest != "[]")throw std::runtime_error("expected subfolder sequence"); if (rest == "[]")section.clear(); }
                else if (key == "default_target")manifest.default_target = scalar(rest);
                else if (key == "output-directory")manifest.output_directory = resolved(parent, scalar(rest));
                else if (key == "providers") { if (!rest.empty() && rest != "[]")throw std::runtime_error("expected directory sequence"); if (rest == "[]")section.clear(); }
                else if (key == "defaults" || key == "profiles" || key == "platforms" || key == "frontends" || key == "interface-generators") { if (!rest.empty())throw std::runtime_error("expected nested mapping"); if (key == "profiles") { manifest.profiles.clear(); manifest.profile_tests.clear(); manifest.profile_debug.clear(); manifest.profile_proofs.clear(); } if (key == "platforms")manifest.platforms.clear(); }
                else if (key == "project" || key == "targets") { if (!rest.empty())throw std::runtime_error("expected nested mapping"); }
                else throw std::runtime_error("unknown top-level key");
            } else if (indent == 2 && section == "subfolders" && value.starts_with("- ")) {
                auto folder = scalar(value.substr(2));
                if (!valid_id(folder))throw std::runtime_error("subfolder must be an immediate child directory name");
                auto child = resolved(parent, folder + "/cinnabar.yaml");
                if (child.parent_path().parent_path() != parent || child.parent_path().filename() != folder || child.filename() != "cinnabar.yaml")
                    throw std::runtime_error("subfolder escapes its declared directory");
                if (std::find(manifest.subfolders.begin(), manifest.subfolders.end(), child) != manifest.subfolders.end())throw std::runtime_error("duplicate subfolder");
                manifest.subfolders.push_back(std::move(child));
            } else if (indent == 2 && section == "providers"&&value.starts_with("- ")) {
                add_provider(manifest.providers, value.substr(2), parent);
            } else if (indent == 4 && section == "providers") {
                provider_field(manifest.providers, value, parent);
            } else if (indent == 2 && (section == "frontends" || section == "interface-generators")) {
                auto [extension, rest] = mapping(value);
                if (!frontend::valid_foreign_extension(extension))
                    throw std::runtime_error("invalid external tool extension");
                auto executable = scalar(rest);
                if (executable.empty() || executable.find_first_of("\r\n\0", 0, 3) != std::string::npos)
                    throw std::runtime_error("invalid external tool executable");
                if (std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(executable.data()), executable.size())).has_parent_path()) {
                    auto path = resolved(parent, executable).u8string();
                    executable.assign(reinterpret_cast<const char*>(path.data()), path.size());
                }
                auto& tools = section == "frontends" ? manifest.frontends : manifest.interface_generators;
                if (!tools.emplace(extension, executable).second)
                    throw std::runtime_error("duplicate external tool extension");
            } else if (indent == 2 && section == "defaults") {
                auto [key, rest] = mapping(value); if (!defaults.insert(key).second)throw std::runtime_error("duplicate default");
                if (key == "profile")manifest.default_profile = scalar(rest);
                else if (key == "platform")manifest.default_platform = scalar(rest);
                else throw std::runtime_error("unknown default");
            } else if (indent == 2 && section == "platforms") {
                auto [key, rest] = mapping(value); if (!rest.empty() || !platform_names.insert(key).second)throw std::runtime_error("invalid or duplicate platform");
                platform = key; sequence.clear(); manifest.platforms.emplace(key, ManifestPlatform{});
            } else if (indent == 4 && section == "platforms"&&!platform.empty()) {
                auto [key, rest] = mapping(value); if (!platform_fields[platform].insert(key).second)throw std::runtime_error("duplicate platform field");
                auto& definition = manifest.platforms.at(platform); sequence.clear();
                if (key == "triple")definition.triple = scalar(rest);
                else if (key == "linker") {
                    const auto spelling = scalar(rest);
                    if (spelling.empty())throw std::runtime_error("invalid linker path");
                    definition.linux_link.linker = std::filesystem::absolute(parent / std::filesystem::u8path(spelling)).lexically_normal();
                }
                else if (key == "sysroot")definition.linux_link.sysroot = resolved(parent, scalar(rest));
                else if (key == "crt-directory")definition.linux_link.crt_directory = scalar(rest);
                else if (key == "dynamic-linker")definition.linux_link.dynamic_linker = scalar(rest);
                else if (key == "inherit-target-types") {
                    auto flag = scalar(rest);
                    if (flag != "true"&&flag != "false")throw std::runtime_error("expected boolean inherit-target-types");
                    definition.inherit_target_types = flag == "true";
                }
                else if (key == "types") { if (!rest.empty() && rest != "[]")throw std::runtime_error("expected type sequence"); if (rest.empty())sequence = key; }
                else if (key == "defines") { if (!rest.empty() && rest != "[]")throw std::runtime_error("expected define sequence"); if (rest.empty())sequence = key; }
                else if (key == "sources") { if (!rest.empty() && rest != "[]")throw std::runtime_error("expected platform source sequence"); if (rest.empty())sequence = key; }
                else if (key == "providers") { if (!rest.empty() && rest != "[]")throw std::runtime_error("expected provider directory sequence"); if (rest.empty())sequence = key; }
                else throw std::runtime_error("unknown platform field");
            } else if (indent == 6 && section == "platforms"&&sequence == "types"&&value.starts_with("- ")) {
                auto name = scalar(value.substr(2));
                if (!valid_type_name(name) || !manifest.platforms.at(platform).types.insert(name).second)throw std::runtime_error("invalid or duplicate platform type: "+name);
            } else if (indent == 6 && section == "platforms"&&sequence == "defines"&&value.starts_with("- ")) {
                auto name = scalar(value.substr(2));
                if (!frontend::valid_define(name) || !manifest.platforms.at(platform).defines.insert(name).second)throw std::runtime_error("invalid or duplicate define: "+name);
            } else if (indent == 6 && section == "platforms"&&sequence == "sources"&&value.starts_with("- ")) {
                manifest.platforms.at(platform).sources.push_back(resolved(parent, scalar(value.substr(2))));
            } else if (indent == 6 && section == "platforms"&&sequence == "providers"&&value.starts_with("- ")) {
                add_provider(manifest.platforms.at(platform).providers, value.substr(2), parent);
            } else if (indent == 8 && section == "platforms"&&sequence == "providers") {
                provider_field(manifest.platforms.at(platform).providers, value, parent);
            } else if (indent == 2 && section == "profiles") {
                auto [key, rest] = mapping(value); if (!rest.empty() || !profile_names.insert(key).second)throw std::runtime_error("invalid or duplicate profile");
                profile = key; manifest.profiles.emplace(key, "");
            } else if (indent == 4 && section == "profiles"&&!profile.empty()) {
                auto [key, rest] = mapping(value); auto& optimization = manifest.profiles.at(profile);
                if (key == "debug") {
                    const auto flag = scalar(rest);
                    if ((flag != "true" && flag != "false") || !manifest.profile_debug.emplace(profile, flag == "true").second)
                        throw std::runtime_error("expected one Boolean debug setting");
                } else if (key == "proofs") {
                    const auto flag = scalar(rest);
                    if ((flag != "true" && flag != "false") || !manifest.profile_proofs.emplace(profile, flag == "true").second)
                        throw std::runtime_error("expected one Boolean proofs setting");
                } else if (key == "tests") {
                    const auto flag = scalar(rest);
                    if ((flag != "true" && flag != "false") || !manifest.profile_tests.emplace(profile, flag == "true").second)
                        throw std::runtime_error("expected one Boolean tests setting");
                } else {
                    if (key != "optimization" || !optimization.empty())throw std::runtime_error("expected one optimization setting");
                    optimization = scalar(rest); if (optimization != "O0"&&optimization != "O2")throw std::runtime_error("supported optimization levels: O0, O2");
                }
            } else if (indent == 2 && section == "project") {
                auto [key, rest] = mapping(value);
                if (!metadata.insert(key).second)throw std::runtime_error("duplicate project field");
                if (key == "name")manifest.name = scalar(rest);
                else if (key == "version")manifest.version = scalar(rest);
                else if (key == "description")manifest.description = scalar(rest);
                else throw std::runtime_error("unknown project field");
            } else if (indent == 2 && section == "targets") {
                auto [key, rest] = mapping(value);
                if (!rest.empty())throw std::runtime_error("expected target mapping");
                if (!manifest.targets.emplace(key, ManifestTarget{}).second)throw std::runtime_error("duplicate target");
                if (manifest.targets.size()>128)throw std::runtime_error("too many targets");
                target = key; sequence.clear();
            } else if (indent == 4 && section == "targets"&&!target.empty()) {
                auto [key, rest] = mapping(value);
                if (!target_fields[target].insert(key).second)throw std::runtime_error("duplicate target field");
                auto& definition = manifest.targets.at(target); sequence.clear();
                if (key == "entry")definition.entry = resolved(parent, scalar(rest));
                else if (key == "kind" || key == "type")definition.kind = parse_artifact_kind(scalar(rest));
                else if (key == "native-library")definition.foreign_link = resolved(parent, scalar(rest));
                else if (key == "runtime-library")definition.foreign_runtime = resolved(parent, scalar(rest));
                else if (key == "link-targets" || key == "source_paths" || key == "source-paths" || key == "library_paths" || key == "library-paths" || key == "sources" || key == "include-paths") {
                    if (rest == "[]")continue;
                    if (!rest.empty())throw std::runtime_error("expected block sequence or []");
                    sequence = key;
                } else throw std::runtime_error("unknown target field");
            } else if (indent == 6 && section == "targets"&&!target.empty() && !sequence.empty() && value.starts_with("- ")) {
                auto& definition = manifest.targets.at(target);
                if (sequence == "link-targets") { definition.link_targets.push_back(scalar(value.substr(2))); continue; }
                auto& paths = sequence == "sources" ? definition.sources:sequence == "include-paths" ? definition.include_paths:(sequence == "library_paths" || sequence == "library-paths") ? definition.library_paths:definition.source_paths;
                if (paths.size() >= 1024)throw std::runtime_error("too many target paths");
                paths.push_back(resolved(parent, scalar(value.substr(2))));
            } else throw std::runtime_error("unexpected YAML structure or indentation");
        } catch (const std::exception& e) { throw std::runtime_error(manifest.file.string() + ":" + std::to_string(number) + ": " + e.what()); }
    }
    if (input.bad())throw std::runtime_error("error reading manifest");
    manifest.format_declared = top.contains("schema") || top.contains("version");
    for (const auto* key : {"compiler", "output-directory", "providers", "defaults", "profiles", "platforms", "frontends", "interface-generators"})
        if (top.contains(key))manifest.local_configuration = true;
    for (auto& [name, target] : manifest.targets) target.manifest_file = manifest.file;
    return manifest;
}
static void validate_manifest(Manifest& manifest) {
    for (const auto& [extension, generator] : manifest.interface_generators) {
        if (manifest.frontends.contains(extension))
            throw std::runtime_error("ambiguous external tool extension: " + extension);
    }
    if (manifest.targets.empty())throw std::runtime_error("project requires at least one target");
    const auto parent = manifest.manifest_files.front().parent_path();
    std::set<std::string> libraries;
    for (const auto& [id, target] : manifest.targets) {
        if (target.kind == backend::ArtifactKind::library_interface || target.kind == backend::ArtifactKind::static_library || target.kind == backend::ArtifactKind::shared_library) {
            auto name = target_name(id);
            if (!frontend::library::valid_library_name(name) || !libraries.insert(name).second)
                throw std::runtime_error("invalid or duplicate project library name: " + name);
        }
    }
    if (manifest.name.empty())manifest.name = parent.filename().string();
    for (auto& [name, target]:manifest.targets) {
        for (const auto& link:target.link_targets) {
            if (link == name || !manifest.targets.contains(link) || manifest.targets.at(link).kind != backend::ArtifactKind::static_library)throw std::runtime_error("link-targets requires a distinct static library target: "+link);
            if (target.kind != backend::ArtifactKind::executable)throw std::runtime_error("link-targets currently requires an executable consumer");
        }
        if (target.entry.empty())throw std::runtime_error("target "+name + " requires entry");
        if (target.kind != backend::ArtifactKind::library_interface && (!target.foreign_link.empty() || !target.foreign_runtime.empty()))throw std::runtime_error("native library paths require an interface target");
        if (!target.foreign_runtime.empty() && target.foreign_link.empty())throw std::runtime_error("runtime-library requires native-library");
    }
    if (inside(parent, manifest.output_directory))throw std::runtime_error("output directory must not contain project root");
    for (const auto& [name, target]:manifest.targets) {
        if (inside(target.entry, manifest.output_directory))throw std::runtime_error("output directory contains source entry for "+name);
        for (const auto& source:target.sources)if (inside(source, manifest.output_directory) || inside(manifest.output_directory, source))throw std::runtime_error("source and output directories overlap: "+name);
    }
    for (const auto& provider:manifest.providers)if (provider.path.empty())throw std::runtime_error("provider requires path");
    for (const auto& [name, platform]:manifest.platforms) { if (platform.triple.empty())throw std::runtime_error("platform "+name + " needs triple"); for (const auto& provider:platform.providers)if (provider.path.empty())throw std::runtime_error("platform provider requires path"); }
    for (const auto& [name, platform]:manifest.platforms) {
        const auto& link = platform.linux_link;
        if (link == intermediate::LinuxLinkSettings{})continue;
        if (link.linker.empty() || link.sysroot.empty() || link.crt_directory.empty() || link.dynamic_linker.empty())
            throw std::runtime_error("Linux linking requires linker, sysroot, crt-directory and dynamic-linker: " + name);
        const auto triple = core::resolve_target_triple(platform.triple);
        if (!triple.isOSLinux() || !core::x64_windows_linux_target(triple))
            throw std::runtime_error("explicit Linux linker configuration requires an x86-64 Linux/GNU target: " + name);
    }
    for (auto& [name, platform]:manifest.platforms) {
        if (!platform.inherit_target_types)continue;
        if (platform.triple != "host")throw std::runtime_error("inherit-target-types requires host triple: "+name);
        const ManifestPlatform* match = nullptr;
        for (const auto& [candidate, definition]:manifest.platforms) {
            if (definition.triple == "host" || !core::native_target_matches(core::resolve_target_triple(definition.triple)))continue;
            if (match)throw std::runtime_error("ambiguous host target types: "+name);
            match = &definition;
        }
        if (!match)throw std::runtime_error("no matching host target types: "+name);
        platform.types.insert(match->types.begin(), match->types.end());
    }
    select_platform(manifest, manifest.default_platform);
    if (!manifest.profiles.contains(manifest.default_profile))throw std::runtime_error("default profile does not exist");
    for (const auto& [name, opt]:manifest.profiles)if (opt.empty())throw std::runtime_error("profile "+name + " needs optimization");
    if (manifest.default_target.empty())manifest.default_target = manifest.targets.begin()->first;
    if (!manifest.targets.contains(manifest.default_target))throw std::runtime_error("default_target does not exist");
}
std::string target_name(std::string_view id) {
    auto separator = id.rfind("::");
    return std::string(separator == std::string_view::npos ? id : id.substr(separator + 2));
}
std::filesystem::path target_directory(std::string_view id) {
    std::filesystem::path path;
    for (;;) {
        auto separator = id.find("::");
        auto component = id.substr(0, separator);
        if (!valid_id(component))throw std::runtime_error("invalid target identifier");
        path /= std::string(component);
        if (separator == std::string_view::npos)return path;
        id.remove_prefix(separator + 2);
    }
}
Manifest read_manifest(const std::filesystem::path& file) {
    std::vector<Manifest> ancestry{read_manifest_fragment(file)};
    std::set<std::filesystem::path> seen{ancestry.front().file};
    while (!ancestry.back().extends.empty()) {
        auto parent = read_manifest_fragment(ancestry.back().extends);
        if (!seen.insert(parent.file).second || ancestry.size() >= 64)throw std::runtime_error("manifest extension cycle or excessive depth");
        if (std::find(parent.subfolders.begin(), parent.subfolders.end(), ancestry.back().file) == parent.subfolders.end())
            throw std::runtime_error("extends must name a parent manifest listing this subfolder");
        ancestry.push_back(std::move(parent));
    }
    std::reverse(ancestry.begin(), ancestry.end());
    if (!ancestry.front().format_declared)throw std::runtime_error("root project format version is required");
    auto result = ancestry.front();
    result.file = ancestry.back().file;
    result.targets.clear();
    result.manifest_files.clear();
    result.default_target.clear();
    const auto root = ancestry.front().file.parent_path();
    const auto prefix_for = [&](const auto& path) {
        std::string prefix;
        if (path.parent_path() != root) {
            for (const auto& part : path.parent_path().lexically_relative(root)) {
                if (!valid_id(part.string()))throw std::runtime_error("invalid subfolder identifier");
                prefix += part.string() + "::";
            }
        }
        return prefix;
    };
    const auto append = [&](const Manifest& fragment) {
        if (fragment.file != ancestry.front().file && fragment.local_configuration)
            throw std::runtime_error("subfolder manifest inherits project-wide configuration: " + fragment.file.string());
        if (result.manifest_files.size() >= 128)throw std::runtime_error("too many project manifests");
        result.manifest_files.push_back(fragment.file);
        const auto prefix = prefix_for(fragment.file);
        for (const auto& [name, target] : fragment.targets) {
            auto id = prefix + name;
            if (id.size() > 128 || result.targets.size() >= 128 || !result.targets.emplace(id, target).second)
                throw std::runtime_error("duplicate, excessively long, or too many targets: " + id);
        }
    };
    for (const auto& fragment : ancestry)append(fragment);
    const auto visit = [&](auto&& self, const Manifest& parent, unsigned depth) -> void {
        if (depth >= 64)throw std::runtime_error("excessive manifest nesting");
        for (const auto& file : parent.subfolders) {
            if (!seen.insert(file).second)throw std::runtime_error("duplicate or cyclic subfolder manifest");
            auto child = read_manifest_fragment(file);
            if (child.extends != parent.file)throw std::runtime_error("subfolder manifest must extend its parent: " + file.string());
            append(child);
            self(self, child, depth + 1);
        }
    };
    visit(visit, ancestry.back(), 0);
    const auto resolve = [&](std::string prefix, const std::string& value) {
        for (;;) {
            auto candidate = prefix + value;
            if (result.targets.contains(candidate))return candidate;
            if (prefix.empty())break;
            prefix.resize(prefix.size() - 2);
            auto separator = prefix.rfind("::");
            prefix.resize(separator == std::string::npos ? 0 : separator + 2);
        }
        throw std::runtime_error("unknown project target: " + value);
    };
    for (auto& [name, target] : result.targets)
        for (auto& link : target.link_targets)link = resolve(prefix_for(target.manifest_file), link);
    const auto& selected = ancestry.back();
    if (!selected.name.empty())result.name = selected.name;
    if (!selected.version.empty())result.version = selected.version;
    if (!selected.description.empty())result.description = selected.description;
    auto prefix = prefix_for(selected.file);
    if (!selected.default_target.empty())result.default_target = resolve(prefix, selected.default_target);
    else if (!selected.targets.empty())result.default_target = prefix + selected.targets.begin()->first;
    else for (const auto& [id, target] : result.targets)if (id.starts_with(prefix)) { result.default_target = id; break; }
    validate_manifest(result);
    return result;
}
std::optional<std::string> capture_manifest(const Manifest& manifest) {
    std::string result;
    for (const auto& file : manifest.manifest_files) {
        std::ifstream input(file, std::ios::binary);
        if (!input)return std::nullopt;
        std::string bytes(1024 * 1024 + 1, '\0');
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (input.bad() || input.gcount() > 1024 * 1024)return std::nullopt;
        bytes.resize(static_cast<std::size_t>(input.gcount()));
        result += std::to_string(bytes.size()) + ":" + bytes;
    }
    return result;
}
void select_platform(Manifest& manifest, const std::string& platform) {
    auto found = manifest.platforms.find(platform);
    if (found == manifest.platforms.end())throw std::runtime_error("unknown platform: "+platform);
    if (!supported_triple(found->second.triple))throw std::runtime_error("unsupported platform triple: "+found->second.triple + " (supported: native builds and x86-64 Windows/MSVC or Linux/GNU cross objects)");
}
}
