#ifdef NDEBUG
#undef NDEBUG
#endif
#include "core/noninteractive_crashes.hpp"
#include "driver/daemon/terminal/view.hpp"
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <string_view>

struct TestStartReporter : Catch::EventListenerBase {
    using Catch::EventListenerBase::EventListenerBase;

    void testCaseStarting(Catch::TestCaseInfo const& info) override {
        std::cerr << "START " << info.name << std::endl;
    }
};
CATCH_REGISTER_LISTENER(TestStartReporter)

int run_conformance(int argc, char** argv);

int main(int argc, char* argv[]) {
    configure_noninteractive_crashes();
    if (argc >= 2 && std::string_view(argv[1]) == "--conformance")
        return run_conformance(argc - 1, argv + 1);
    if (argc == 2 && std::string_view(argv[1]) == "--crucible-terminal-probe") {
        driver::daemon::TerminalView terminal(true);
        if (!terminal.enabled()) return 2;
        terminal.configure("TerminalTest", "app", "debug", "host", false,
            {"app", "lib", "pending", "unbuilt"}, {"app"}, {"debug", "release"}, {"host"});
        terminal.target_state("lib", "failed");
        terminal.target_state("app", "ready");
        terminal.target_state("pending", "building");
        std::cout << "error CAT1006: this message wraps multiple times and remains red until the final continuation\n"
                     "────╮\n 1  │ abcdefghijklmnopqrstuvwxyz\n    │  ‾‾‾‾‾‾‾‾\n────╯\nordinary output\n";
        terminal.diagnostics("app", "error CAT1006: copy this Unicode diagnostic: ─‾\n");
        terminal.status("Build", 1, 2, "Ready", "app");
        std::string command;
        if (!terminal.read(command) || command != "build app") return 3;
        std::cout << "Accepted build app\n";
        for (int i = 0; i < 50; ++i) std::cout << "Scrollable log record " << i << " with wrapping words around the terminal edge\n";
        std::cout << "LOG TAIL SENTINEL\n";
        if (!terminal.read(command) || command != "run app") return 4;
        std::cout << "Accepted run app\n";
        terminal.operation_duration("check", "app", std::chrono::milliseconds(1234));
        terminal.test_status({"app", "nested harness / a much longer currently running test", 2, 5, 1, 0, 1, 0,
            std::chrono::milliseconds(123), std::chrono::milliseconds(10), false});
        if (!terminal.read(command) || command != "progress") return 6;
        terminal.test_status({"app", "short", 5, 5, 3, 1, 1, 0, std::chrono::milliseconds(2345),
            std::chrono::milliseconds(25), true, true, false});
        std::cout << "├── nested harness\n│   └── FAIL invariant (25ms)\n";
        std::string diagnostics = "├── nested harness\n│   └── FAIL invariant (25ms)\n";
        for (int i = 0; i < 50; ++i) diagnostics += "Diagnostic record " + std::to_string(i) + "\n";
        diagnostics += "DIAGNOSTIC TAIL SENTINEL\n";
        terminal.diagnostics("app", diagnostics);
        if (!terminal.read(command) || command != "clear") return 7;
        terminal.diagnostics("app", "");
        if (!terminal.read(command) || command != "exit") return 5;
        return 0;
    }
#ifdef _MSC_VER
    // Exercised in a subprocess by the runner self-test: never a Catch case
    // which would intentionally abort the regular test run.
    if (argc == 2 && std::string_view(argv[1]) == "--crucible-assert-probe") {
        _wassert(L"crucible assertion probe", L"crucible_test", 1);
        return 0; // A report that silently continues is a test failure.
    }
#ifdef _DEBUG
    if (argc == 2 && std::string_view(argv[1]) == "--crucible-debug-assert-probe") {
        _ASSERTE(false && "crucible debug assertion probe");
        return 0; // A report that silently continues is a test failure.
    }
#endif
    if (argc == 2 && std::string_view(argv[1]) == "--crucible-abort-probe") {
        std::cerr << "crucible abort probe" << std::endl;
        std::abort();
    }
#endif
    return Catch::Session().run(argc, argv);
}
