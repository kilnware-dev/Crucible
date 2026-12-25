#ifdef NDEBUG
#undef NDEBUG
#endif
#include "core/noninteractive_crashes.hpp"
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

int main(int argc, char* argv[]) {
    configure_noninteractive_crashes();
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
