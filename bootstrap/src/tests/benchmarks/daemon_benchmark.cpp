#include "driver/daemon/coordinator.hpp"
#include <iostream>
#include <fstream>
#include <iterator>
#include <chrono>
// Standalone benchmark for the supplied parse_stress/main.cb project.
// Build with CRUCIBLE_DAEMON_BENCHMARK_MAIN and link compiler/session/daemon sources.
#ifdef CRUCIBLE_DAEMON_BENCHMARK_MAIN
int main(int argc, char** argv) {
    if (argc != 2) { std::cerr<<"usage: daemon-benchmark <parse_stress/main.cb>\n"; return 2; }
    using namespace driver::daemon;
    auto entry = std::filesystem::absolute(argv[1]);
    Coordinator c(nullptr, entry.parent_path());
    auto call = [&](std::vector<std::string> fields) {
        auto start = std::chrono::steady_clock::now();
        auto response = c.handle({1, std::move(fields)});
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        std::cout<<"request_us="<<us<<" code="<<response.fields[0] << " state="<<response.fields[2] << " rev="<<response.fields[1] << "\n"<<response.fields[7] << std::flush;
        return response;
    };
    auto opened = call({"open", "stress", entry.string()});
    auto initial = call({"check", "stress", opened.fields[1]});
    for (int i = 0; i<3; i++)call({"check", "stress", initial.fields[1]});
    auto file = entry.parent_path() / "chunk_00.cb";
    std::ifstream input(file, std::ios::binary);
    std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    auto index = source.find("= 0;"); if (index == std::string::npos)return 2;
    source.replace(index, 4, "= 1;");
    auto edited = call({"update", "stress", initial.fields[1], file.string(), "1", source});
    auto after = call({"check", "stress", edited.fields[1]});
    return initial.fields[0] == "0"&&after.fields[0] == "0" ? 0:1;
}

#endif
