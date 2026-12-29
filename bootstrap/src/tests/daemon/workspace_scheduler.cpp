#include "backend/llvm/backend.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/workspace_publication.hpp"
#include "driver/daemon/workspace_scheduler.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <iostream>

#ifdef __linux__
namespace {
using namespace driver;
using namespace driver::daemon;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Time = std::chrono::steady_clock;

struct WorkspaceFiles {
    fs::path root;
    WorkspaceFiles() {
        for (int attempt = 0; attempt < 20; ++attempt) {
            root = fs::canonical(fs::temp_directory_path()) /
                ("crucible-native-workspace-" + std::to_string(random_id()));
            if (fs::create_directory(root)) break;
            root.clear();
        }
        REQUIRE(!root.empty());
        write("cinnabar.yaml", R"(version: "2026.12"
default_target: app
targets:
  app:
    type: executable
    entry: app.cb
  aaa_broken:
    type: static
    entry: broken.cb
  base:
    type: static
    entry: base.cb
  blocked:
    type: executable
    entry: blocked.cb
  consumer:
    type: executable
    entry: consumer.cb
  zzz_other:
    type: executable
    entry: other.cb
)");
        write("base.cb", library(7));
        write("app.cb", app(0));
        write("consumer.cb", app(1));
        write("broken.cb", "module aaa_broken { export fn bad() -> i32 { return +; } }");
        write("blocked.cb",
            "include <aaa_broken>; import <aaa_broken>; fn main(i32 argc, char** argv) -> i32 { return bad(); }");
        write("other.cb", other(41));
    }

    ~WorkspaceFiles() {
        if (root.empty()) return;
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    static std::string library(int value) {
        return "module base { export fn value() -> i32 { return " + std::to_string(value) + "; } }";
    }
    static std::string app(int delta) {
        return "include <base>; import <base>; fn main(i32 argc, char** argv) -> i32 { return value() + " +
            std::to_string(delta) + "; }";
    }
    static std::string other(int value) {
        return "fn main(i32 argc, char** argv) -> i32 { return " + std::to_string(value) + "; }";
    }
    void write(std::string_view name, std::string_view text) const {
        std::ofstream out(root / name, std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        REQUIRE(out.good());
    }
    fs::path scratch(std::string_view name) const {
        auto path = root / name;
        REQUIRE(fs::create_directory(path));
        return path;
    }
};

// A serialized in-process host of the same workspace scheduler/graph/cache
// used by the shell. Only filesystem publication and pumping the scheduler
// are reproduced here; compilation and receipt restoration are real. This
// test needs no AF_UNIX listener or simulated native emitter.
class NativeWorkspace {
public:
    const Manifest manifest;
    const std::string selected, profile, platform;
    const std::optional<std::string> manifest_snapshot;
    const fs::path installed_provider;
    Coordinator coordinator;
    std::map<std::string, std::string> active;
    PublishedBuilds published;
    WorkspacePublicationCache persistent;
    ShellDependencyGraph graph;
    std::vector<std::string> emitted, restored;

    NativeWorkspace(const WorkspaceFiles& files, std::string_view scratch_name)
        : manifest(read_manifest(files.root / "cinnabar.yaml")), selected(manifest.default_target),
          profile(manifest.default_profile), platform(manifest.default_platform),
          manifest_snapshot(capture_manifest(manifest)),
          coordinator(&backend::compile, files.scratch(scratch_name), installed_provider,
              {core::DiagnosticFormat::json}, {}, false, {}, true),
          persistent(true, installed_provider), graph(manifest, coordinator, active, profile, platform, installed_provider, true, true) {
        REQUIRE(manifest_snapshot);
        fs::create_directories(build_root());
        for (const auto& name : workspace_targets(manifest, selected, profile, platform)) open(name);
        REQUIRE(active.size() == manifest.targets.size());
    }

    Message request(std::vector<std::string> fields) {
        return coordinator.handle({42, std::move(fields)});
    }
    Message status(const std::string& target) { return request({"status", target}); }

    fs::path build_root() const {
        auto root = manifest.output_directory / profile;
        return platform == "host" ? root : root / platform;
    }
    fs::path output(const std::string& target) const {
        return build_root() / (target_name(target) +
            artifact_extension(manifest.targets.at(target).kind, manifest.platforms.at(platform).triple));
    }

    std::optional<std::string> key(const std::string& target) const {
        return persistent.key(manifest_snapshot, manifest.file, profile, platform, target);
    }
    fs::path receipt_path(const std::string& target) const {
        return WorkspacePublicationCache::receipt_path(output(target));
    }
    bool present(const std::string& name, const Message& state) const {
        return !state.fields[5].empty() && published.publication_present(name, state.fields[1],
            profile, platform, from_utf8(state.fields[5]));
    }

    void open(const std::string& name) {
        const auto& target = manifest.targets.at(name);
        std::vector<std::string> fields{"open-target", name, artifact_kind_name(target.kind),
            path_text(target.entry)};
        fields.push_back("--library-paths");
        for (const auto& [library, definition] : manifest.targets)
            if (graph.library_target(library)) {
                fields.push_back("--project-library");
                fields.push_back(target_name(library));
                fields.push_back(path_text(build_root()));
            }
        fields.insert(fields.end(), {"--providers", "--target-triple", manifest.platforms.at(platform).triple,
            "--profile", profile + "/" + platform, manifest.profiles.at(profile)});
        if (manifest.profile_debug.contains(profile))
            fields.insert(fields.end(), {"--debug-info", manifest.profile_debug.at(profile) ? "true" : "false"});
        INFO("opening " << name);
        REQUIRE(request(std::move(fields)).fields[0] == "0");
        active.emplace(name, "");
    }

    void publish(const std::string& target, const Message& state) {
        REQUIRE(state.fields[0] == "0");
        REQUIRE(!state.fields[5].empty());
        auto artifact = from_utf8(state.fields[5]);
        auto destination = output(target);
        PublishedBuilds::Publication publication{state.fields[1], profile, platform, {}};
        const auto copy = [&](const fs::path& source, const fs::path& dest) {
            REQUIRE(fs::copy_file(source, dest, fs::copy_options::overwrite_existing));
            REQUIRE(same_artifact(source, dest));
            publication.files.emplace_back(source, dest);
        };
        copy(artifact, destination);
        std::vector<fs::path> companions;
        for (const auto& entry : fs::directory_iterator(artifact.parent_path()))
            if (entry.is_regular_file() && entry.path() != artifact) companions.push_back(entry.path());
        std::stable_sort(companions.begin(), companions.end(), [](const auto& a, const auto& b) {
            return (a.extension() == ".cbi") < (b.extension() == ".cbi");
        });
        for (const auto& companion : companions)
            copy(companion, destination.parent_path() / companion.filename());
        if (auto configuration_key = key(target))
            persistent.store(target, state, *configuration_key, receipt_path(target), destination, publication, coordinator);
        published.record(target, std::move(publication));
        emitted.push_back(target);
    }

    void pass() {
        graph.refresh();
        const auto order = WorkspaceScheduler::order(graph, coordinator, active, selected);
        for (const auto& name : order) {
            auto admission = WorkspaceScheduler::admit(name, graph, coordinator, active,
                [&](std::vector<std::string> fields) { return request(std::move(fields)); },
                [&](const std::string& target, const Message& state) { return present(target, state); });
            if (admission == WorkspaceScheduler::Admission::waiting) {
                coordinator.collect();
                continue;
            }
            if (admission == WorkspaceScheduler::Admission::build) {
                auto state = status(name);
                if (state.fields[2] == "pending")
                    if (auto configuration_key = key(name))
                        if (persistent.restore(name, state, *configuration_key, receipt_path(name), output(name),
                            profile, platform, coordinator, published)) restored.push_back(name);
                coordinator.tick(name);
            } else if (admission == WorkspaceScheduler::Admission::editing) coordinator.tick(name);
            else coordinator.collect();

            auto state = status(name);
            if (!coordinator.disk_build_revision(name, state.fields[1])) continue;
            if (state.fields[2] == "ready" && (state.fields[1] != active.at(name) ||
                    (state.fields[0] == "0" && !state.fields[5].empty() && !present(name, state)))) {
                if (!state.fields[5].empty()) state = request({"artifact", name});
                if (state.fields[2] != "ready") continue;
                if (graph.library_target(name) && state.fields[0] != "0") {
                    published.forget(name);
                    fs::remove(build_root() / (target_name(name) + ".cbi"));
                }
                if (state.fields[0] == "0" && !state.fields[5].empty() && !present(name, state))
                    publish(name, state);
                active.at(name) = state.fields[1];
            }
        }
    }

    void settle() {
        const auto deadline = Time::now() + 10s;
        do {
            pass();
            bool all_ready = coordinator.idle();
            for (const auto& [name, revision] : active) {
                const auto state = status(name);
                all_ready &= state.fields[2] == "ready" &&
                    (state.fields[0] != "0" || state.fields[5].empty() || present(name, state));
            }
            if (all_ready) return;
            std::this_thread::sleep_for(1ms);
        } while (Time::now() < deadline);
        for (const auto& [name, revision] : active) {
            const auto state = status(name);
            std::cerr << name << ": " << state.fields[0] << " " << state.fields[2] << " "
                << state.fields[4] << '\n' << state.fields[3] << state.fields[7] << '\n';
        }
        FAIL("native workspace scheduler failed to settle");
    }

    std::pair<std::uint64_t, std::uint64_t> counters(const std::string& name) {
        const auto text = request({"stats", name}).fields[7];
        const auto count = [&](std::string_view label) {
            auto start = text.find(label);
            REQUIRE(start != std::string::npos);
            return number(std::string_view(text).substr(start + label.size(),
                text.find_first_of(" \n", start + label.size()) - (start + label.size())));
        };
        return {count("validation_count="), count("artifact_requests=")};
    }

    void assert_launch(const std::string& target, int exit_code) {
        const auto before = counters(target);
        auto state = request({"run", target});
        INFO(target << ": " << state.fields[4] << '\n' << state.fields[3]);
        REQUIRE(state.fields[0] == "0");
        REQUIRE(!state.fields[5].empty());
        REQUIRE(published.publication_current(target, state.fields[1], profile, platform, from_utf8(state.fields[5])));
        REQUIRE(execute(output(target)) == exit_code);
        CHECK(counters(target) == before);
    }

    void assert_failed(const std::string& target) {
        const auto state = status(target);
        INFO(target << ": " << state.fields[4] << '\n' << state.fields[3]);
        REQUIRE(state.fields[2] == "ready");
        REQUIRE(state.fields[0] != "0");
        CHECK(state.fields[5].empty());
    }

    void overlay(const fs::path& path, std::uint64_t version, const std::string& text) {
        // The real LSP owner broadcasts unsaved document overlays to all
        // open targets. Only explicit editing requests may consume them.
        for (const auto& [target, revision] : active)
            coordinator.update_editor_document(target, path, version, text);
    }
};

std::int64_t elapsed_us(Time::time_point start) {
    return std::chrono::duration_cast<std::chrono::microseconds>(Time::now() - start).count();
}
}

TEST_CASE("Native workspace scheduler prioritizes selected dependencies, restores receipts, and builds only saved affected inputs") {
    WorkspaceFiles files;
    const auto cold_start = Time::now();
    std::int64_t cold_us{};
    const std::vector<std::string> good{"base", "app", "consumer", "zzz_other"};
    {
        NativeWorkspace cold(files, "cold-private");
        cold.settle();
        cold_us = elapsed_us(cold_start);
        REQUIRE(cold.emitted.size() == good.size());
        CHECK(cold.emitted.at(0) == "base");
        CHECK(cold.emitted.at(1) == "app");
        CHECK(cold.restored.empty());
        cold.assert_launch("app", 7);
        cold.assert_launch("consumer", 8);
        cold.assert_launch("zzz_other", 41);
        cold.assert_failed("aaa_broken");
        cold.assert_failed("blocked");
        for (const auto& name : good) {
            INFO(name);
            const auto counts = cold.counters(name);
            CHECK(counts == std::pair<std::uint64_t, std::uint64_t>{1, 1});
            REQUIRE(fs::is_regular_file(cold.receipt_path(name)));
        }
        REQUIRE(fs::is_regular_file(cold.build_root() / "base.cbi"));
    }

    const auto warm_start = Time::now();
    NativeWorkspace warm(files, "warm-private");
    warm.settle();
    const auto warm_us = elapsed_us(warm_start);
    CHECK(warm.emitted.empty());
    REQUIRE(warm.restored.size() == good.size());
    for (const auto& name : good) {
        INFO(name);
        CHECK(warm.counters(name) == std::pair<std::uint64_t, std::uint64_t>{0, 0});
    }
    warm.assert_launch("app", 7);
    warm.assert_launch("consumer", 8);
    warm.assert_launch("zzz_other", 41);
    warm.assert_failed("aaa_broken");
    warm.assert_failed("blocked");

    warm.overlay(files.root / "app.cb", 1, WorkspaceFiles::app(20));
    warm.overlay(files.root / "other.cb", 1, WorkspaceFiles::other(99));
    warm.settle();
    warm.assert_launch("app", 7);
    warm.assert_launch("zzz_other", 41);
    for (const auto& name : good) CHECK(warm.counters(name).second == 0);

    const auto save_start = Time::now();
    files.write("base.cb", WorkspaceFiles::library(9));
    const auto owners = warm.coordinator.notify_saved_document(files.root / "base.cb");
    REQUIRE(std::find(owners.begin(), owners.end(), "base") != owners.end());
    warm.settle();
    const auto save_us = elapsed_us(save_start);
    warm.assert_launch("app", 9);
    warm.assert_launch("consumer", 10);
    warm.assert_launch("zzz_other", 41);
    CHECK(warm.counters("zzz_other") == std::pair<std::uint64_t, std::uint64_t>{0, 0});
    for (const auto& name : {"base", "app", "consumer"}) {
        INFO(name);
        CHECK(warm.counters(name) == std::pair<std::uint64_t, std::uint64_t>{1, 1});
    }

    // Explicit Build uses the editing snapshot instead of the saved text.
    auto explicit_build = warm.request({"build", "app"});
    INFO(explicit_build.fields[4] << '\n' << explicit_build.fields[3]);
    REQUIRE(explicit_build.fields[0] == "0");
    CHECK_FALSE(warm.coordinator.disk_build_revision("app", explicit_build.fields[1]));
    warm.publish("app", explicit_build);
    warm.assert_launch("app", 29);
    CHECK(warm.counters("app") == std::pair<std::uint64_t, std::uint64_t>{2, 2});

    // Typing again or selecting Run neither replaces the deliberately built
    // image nor queues any additional validation or native artifact request.
    warm.overlay(files.root / "app.cb", 2, WorkspaceFiles::app(40));
    warm.settle();
    warm.assert_launch("app", 29);
    CHECK(warm.counters("app") == std::pair<std::uint64_t, std::uint64_t>{2, 2});
    warm.assert_launch("zzz_other", 41);
    CHECK(warm.counters("zzz_other") == std::pair<std::uint64_t, std::uint64_t>{0, 0});

    std::cout << "Native scheduler cold open: " << cold_us << " us; warm restart (4 restored): "
        << warm_us << " us; saved base + 2 native consumers: " << save_us
        << " us. Unaffected target performed no native requests.\n";
}
#endif
