#include "driver/daemon/detail.hpp"
#include "driver/daemon/runtime.hpp"
#include "driver/daemon/shell_batch.hpp"
#include "driver/daemon/private_check_image.hpp"
#include "driver/daemon/shell_progress.hpp"
#include "driver/daemon/test_progress.hpp"
#include "core/native_target.hpp"
#include "driver/daemon/persistent_builds.hpp"

namespace driver::daemon {

ShellPreparedTarget prepare_shell_target(const Manifest& manifest, const std::optional<std::string>& manifest_snapshot,
    const std::string& selected, std::string_view operation, ShellDependencyGraph& graph,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<void(const std::string&)>& invalidate_foreign,
    const std::function<bool(const std::string&, const Message&)>& publication_current,
    const ProgressReporter& report_progress) {
    const auto started = Clock::now();
    const auto finish = [&](ShellPreparedTarget result) {
        result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
        // Includes graph discovery, validating/building dependencies, the target
        // itself, and the final freshness fence. Cached runs are measured too.
        std::cout << '[' << operation << "] " << selected << " took ";
        if (result.elapsed.count() == 0) std::cout << "<1 ms";
        else std::cout << result.elapsed.count() << " ms";
        std::cout << '\n' << std::flush;
        return result;
    };
    const auto progress = [&](std::string_view op, std::size_t complete, std::size_t total,
        std::string_view stage, std::string_view target) {
        if (report_progress) report_progress(op, complete, total, stage, target);
        else write_progress(std::cout, op, complete, total, stage, target);
    };
    const auto ensure_manifest = [&] {
        if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
            throw std::runtime_error("manifest changed during batch compilation");
    };
    ensure_manifest();
    if (operation == "check") {
        const auto print_check = [](const Message& result) {
            const auto& f = result.fields;
            std::cout << (f[2] == "ready" ? (f[0] == "0" ? "Check succeeded" : "Check failed") : f[2]) << '\n';
            if (!f[4].empty()) std::cout << f[4] << '\n';
            if (!f[3].empty()) std::cout << f[3] << '\n';
            std::cout << std::flush;
            return static_cast<int>(number(f[0]));
        };
        graph.refresh(selected, true);
        const auto closure = graph.dependency_order(selected);
        std::map<std::string, std::string> checked;
        Message result{};
        for (const auto& name : closure) {
            progress(operation, checked.size(), closure.size(), "Checking target", name);
            result = request({"source-check", name});
            if (result.fields[2] != "ready" || result.fields[0] != "0") {
                if (name != selected) std::cerr << "dependency check failed: " << name << '\n';
                const auto code = print_check(result);
                // A failed prerequisite blocks checking the selected target;
                // it is not a diagnostic verdict about that target.
                return finish({name != selected && code != 3 ? 2 : code});
            }
            checked.emplace(name, result.fields[1]);
        }
        ensure_manifest();
        for (const auto& [name, revision] : checked) {
            const auto state = request({"source-check-result", name});
            if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != revision)
                throw std::runtime_error("dependency inputs changed during static check: " + name);
            if (name == selected) result = state;
        }
        progress(operation, closure.size(), closure.size(), "Ready", selected);
        return finish({print_check(result), {}, result.fields[1]});
    }
    std::map<std::string, std::string> built;
    std::size_t total{};
    progress(operation, 0, 0, "Resolving dependencies for", selected);
    for (;;) {
        graph.refresh(selected, true);
        const auto prerequisites = graph.dependency_order(selected);
        total = prerequisites.size();
        bool published = false;
        for (const auto& name : prerequisites) {
            if (name == selected || graph.source_contract(name)) continue;
            if (auto existing = built.find(name); existing != built.end()) {
                auto state = request({"artifact", name});
                if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != existing->second)
                    throw std::runtime_error("dependency inputs changed during batch compilation: " + name);
                continue;
            }
            if (publication_current) {
                auto state = request({"artifact", name});
                if (state.fields[2] == "ready" && state.fields[0] == "0" &&
                    !state.fields[5].empty() && publication_current(name, state)) {
                    built.emplace(name, state.fields[1]);
                    progress(operation, built.size(), total, "Reused", name);
                    continue;
                }
            }
            progress(operation, built.size(), total, "Building dependency", name);
            auto result = request({"build", name});
            if (result.fields[2] == "ready" && result.fields[0] == "0")
                result = request({"artifact", name});
            if (result.fields[2] != "ready" || result.fields[0] != "0") {
                invalidate_foreign(name);
                std::cerr << "dependency build failed: " << name << '\n';
                print(result);
                return finish({2});
            }
            ensure_manifest();
            progress(operation, built.size(), total, "Publishing", name);
            if (publish(name, result).empty())
                throw std::runtime_error("dependency produced no artifact: " + name);
            built.emplace(name, result.fields[1]);
            // A new CBI may reveal further prerequisites. Never depend on
            // stale discovery results from before it was published.
            published = true;
            break;
        }
        if (!published) break;
        if (built.size() > max_projects)
            throw std::runtime_error("batch dependency limit exceeded");
    }
    // Source-only contracts need no published CBI. Validate them after
    // their native prerequisites so failure cannot satisfy a rejected
    // consumer. A contract depending on the selected native target is
    // part of that target's source cycle and is validated in its build.
    std::map<std::string, std::string> checked_contracts;
    for (const auto& name : graph.dependency_order(selected)) {
        if (name == selected || !graph.source_contract(name)) continue;
        const auto contract_dependencies = graph.dependency_order(name);
        if (std::find(contract_dependencies.begin(), contract_dependencies.end(), selected) != contract_dependencies.end())
            continue;
        progress(operation, built.size() + checked_contracts.size(), total, "Checking contract", name);
        auto result = request({"check", name});
        if (result.fields[2] == "ready") result = request({"check-result", name});
        if (result.fields[2] != "ready" || result.fields[0] != "0") {
            std::cerr << "dependency check failed: " << name << '\n';
            print(result);
            return finish({2});
        }
        checked_contracts.emplace(name, result.fields[1]);
    }
    ensure_manifest();
    const bool building = operation == "build";
    const auto complete = built.size() + checked_contracts.size();
    progress(operation, complete, total, building ? "Preparing target" : "Checking target", selected);
    auto result = request({std::string(operation), selected});
    if (result.fields[2] == "ready")
        result = request({building ? "artifact" : "check-result", selected});
    ensure_manifest();
    // Compilation snapshots include imported artifacts, but not the
    // source files that produced those artifacts. Recheck prerequisite
    // revisions before accepting even a diagnostic result; an edit to
    // a dependency cannot masquerade as a selected-target rejection.
    for (const auto& [name, revision] : built) {
        auto state = request({"artifact", name});
        if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != revision)
            throw std::runtime_error("dependency inputs changed during batch compilation: " + name);
    }
    for (const auto& [name, revision] : checked_contracts) {
        auto state = request({"check-result", name});
        if (state.fields[2] != "ready" || state.fields[0] != "0" || state.fields[1] != revision)
            throw std::runtime_error("dependency inputs changed during batch compilation: " + name);
    }
    if (result.fields[2] != "ready") { print(result); return finish({3}); }
    if (building && result.fields[0] != "0") invalidate_foreign(selected);
    std::filesystem::path artifact;
    if (building && result.fields[0] == "0") {
        artifact = publish(selected, result);
        if (artifact.empty()) throw std::runtime_error("batch build produced no artifact");
    }
    progress(operation, result.fields[0] == "0" ? total : complete, total,
        result.fields[0] == "0" ? "Ready" : "Failed", selected);
    return finish({print(result), std::move(artifact), result.fields[1]});
}

int run_shell_batch(const Manifest& manifest, const std::optional<std::string>& manifest_snapshot,
    const std::string& selected, std::string_view operation, const std::string& profile,
    const std::string& platform, ShellDependencyGraph& graph,
    const std::function<void()>& start_profile,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<void(const std::string&)>& invalidate_foreign) {
    if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
        throw std::runtime_error("manifest changed during batch compilation");
    start_profile();
    if (operation == "test") {
        const auto kind = manifest.targets.at(selected).kind;
        if (!tests_enabled(manifest, profile, kind))
            throw std::runtime_error("test execution requires an executable or library target and tests: true in the profile");
        if (!core::native_target_matches(core::resolve_target_triple(manifest.platforms.at(platform).triple)))
            throw std::runtime_error("cross-target execution is not supported");
        auto prepared = prepare_shell_target(manifest, manifest_snapshot, selected, "build", graph,
            request, publish, invalidate_foreign);
        if (prepared.status != 0) return prepared.status;
        auto current = request({"artifact",selected});
        if (current.fields[0] != "0" || current.fields[2] != "ready" ||
            current.fields[1] != prepared.revision || current.fields[5].empty() || prepared.artifact.empty())
            throw std::runtime_error("target inputs changed during test preparation");
        PrivateCheckImage image;
        if (graph.static_tests_enabled(selected)) {
            auto linked = request({"static-test-image", selected, prepared.revision});
            if (linked.fields[0] != "0" || linked.fields[5].empty()) return print(linked);
            image.path = from_utf8(linked.fields[5]);
            image.directory = image.path.parent_path();
        } else {
            // An ordinary one-shot test invocation executes every case.
            // Retain a private copy of the exact newly compiled generation in
            // the publication directory so linked runtime libraries remain visible.
            const auto source = from_utf8(current.fields[5]);
            const auto digest = PersistentBuilds::product_fingerprint(source);
            for (int attempt = 0; attempt < 20; ++attempt) {
                auto candidate = prepared.artifact;
                candidate += ".test-" + std::to_string(random_id());
                candidate += prepared.artifact.extension();
                std::error_code error;
                if (std::filesystem::copy_file(source, candidate, error)) {
                    image.path = std::move(candidate); break;
                }
                if (error != std::errc::file_exists)
                    throw std::filesystem::filesystem_error("could not capture batch test image", source, candidate, error);
            }
            if (image.path.empty() || !digest || !PersistentBuilds::matches_product(image.path, *digest))
                throw std::runtime_error("could not capture exact batch test image");
        }
        if (!manifest_snapshot || capture_manifest(manifest) != manifest_snapshot)
            throw std::runtime_error("manifest changed before test execution");
        const auto still_current = request({"artifact", selected});
        if (still_current.fields[0] != "0" || still_current.fields[2] != "ready" ||
            still_current.fields[1] != prepared.revision || still_current.fields[5] != current.fields[5])
            throw std::runtime_error("target inputs changed before test execution");
        TestProgress progress(std::cout,selected,false);
        const ProcessOutput output = [&](std::string_view bytes) { progress.write(bytes); };
        const auto code = kind == backend::ArtifactKind::executable ? execute_tests(image.path, {}, output) :
            execute_library_tests(image.path, std::filesystem::absolute(manifest.file).parent_path(), {}, output);
        progress.finish(code==0);
        std::cout << "[crucible] " << (code == 0 ? "Test passed" : "Test failed") << '\n';
        return code;
    }

    return prepare_shell_target(manifest, manifest_snapshot, selected, operation, graph,
        request, publish, invalidate_foreign).status;
}

} // namespace driver::daemon
