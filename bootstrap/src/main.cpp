#include "driver/command_line.hpp"
#include "core/noninteractive_crashes.hpp"


int main(int argc, char* argv[]) {
    if (noninteractive_crashes_requested()) configure_noninteractive_crashes();
    return run_command_line(argc, argv);
}
