#include "core/noninteractive_crashes.hpp"

int run_conformance(int argc, char** argv);

int main(int argc, char** argv) {
    configure_noninteractive_crashes();
    return run_conformance(argc, argv);
}
