#include "driver/command_line.hpp"
#include "core/noninteractive_crashes.hpp"
#include <iostream>
#include <string_view>

#ifdef CRUCIBLE_EMBED_TEST_SUITE
int run_conformance(int argc, char** argv);
#endif

int main(int argc, char* argv[]) {
    if (argc>=2 && std::string_view(argv[1])=="test-suite") {
#ifdef CRUCIBLE_EMBED_TEST_SUITE
        // The exact same compiler implementation linked below owns every
        // independent source check. No compiler subprocess or second test
        // executable participates; native runtime fixtures may execute their
        // own isolated products as demanded by their expectations.
        configure_noninteractive_crashes();
        return run_conformance(argc-1,argv+1);
#else
        std::cerr << "Crucible test-suite is not included in this compiler build. "
                     "Configure BUILD_TESTING=ON or CRUCIBLE_BUILD_CONFORMANCE=ON and build CrucibleTestSuite.\n";
        return 2;
#endif
    }
    if (noninteractive_crashes_requested()) configure_noninteractive_crashes();
    return run_command_line(argc, argv);
}
