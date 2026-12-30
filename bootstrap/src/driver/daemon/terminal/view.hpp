#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace driver::daemon {

// A runtime event snapshot, not inferred from arbitrary output text. Counts
// describe the actual run plan, including reused and blocked test verdicts.
struct TerminalTestProgress {
    std::string target, current;
    std::size_t completed{}, total{}, passed{}, failed{}, reused{}, blocked{};
    std::chrono::milliseconds elapsed{}, last{};
    bool finished{};
    bool totals_known{true};
    std::optional<bool> successful;
};

// Interactive presentation only. Compilation, revision control, and artifact
// publication continue to belong to the existing workspace coordinator.
class TerminalView {
public:
    explicit TerminalView(bool requested);
    ~TerminalView();
    bool enabled() const;
    void configure(std::string_view project, std::string_view selected, std::string_view profile,
        std::string_view platform, bool automatic, const std::vector<std::string>& targets,
        const std::vector<std::string>& runnable, const std::vector<std::string>& profiles,
        const std::vector<std::string>& platforms);
    void target_state(std::string_view target, std::string_view state);
    void status(std::string_view operation, std::size_t complete, std::size_t total,
        std::string_view stage, std::string_view target);
    void phase(std::string_view stage, std::string_view target);
    void test_status(const TerminalTestProgress& progress);
    void clear_completed_test_status();
    void operation_duration(std::string_view operation, std::string_view target, std::chrono::milliseconds elapsed);
    void check_duration(std::string_view target, std::chrono::milliseconds elapsed);
    void diagnostics(std::string_view target, std::string_view text);
    bool copy(std::string_view what);
    bool set_mode(std::string_view name);
    bool read(std::string& command);
    void suspend();
    void resume();
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace driver::daemon
