#pragma once
#include "driver/daemon/daemon.hpp"
#include "driver/daemon/local_transport.hpp"
#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/manifest.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/source.hpp"
#include "frontend/source_registration.hpp"
#include <set>
#include <cerrno>
#include <limits>
#include <charconv>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <thread>
#include <condition_variable>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <conio.h>
#include <io.h>
#include <fcntl.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifndef _WIN32
extern char** environ;
#endif

namespace driver::daemon {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr std::size_t max_projects = 128, max_documents = 128, max_editor_bytes = 16 * 1024 * 1024;
std::uint64_t number(std::string_view text) {
    std::uint64_t value{};
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())throw std::runtime_error("invalid numeric revision/version");
    return value;
}
std::filesystem::path from_utf8(std::string_view value) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
}
std::filesystem::path path_field(std::string_view value) {
    if (value.empty() || value.find('\0') != std::string_view::npos)throw std::runtime_error("invalid path");
    auto path = from_utf8(value);
    if (!path.is_absolute())throw std::runtime_error("daemon paths must be absolute");
    return frontend::SourceFileTable::canonicalize(path);
}
std::string path_text(const std::filesystem::path& path) {
    auto u8 = path.u8string(); return {reinterpret_cast<const char*>(u8.data()), u8.size()};
}
std::string absolute(std::string_view value) { return path_text(std::filesystem::absolute(from_utf8(value))); }
std::uint64_t random_id() {
    std::random_device random;
    return (static_cast<std::uint64_t>(random()) << 32) ^ static_cast<std::uint64_t>(random());
}
std::optional<std::string> read_disk(const std::filesystem::path& path, std::size_t limit = std::numeric_limits<std::size_t>::max()) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)return {};
    // The full-pass compiler owns source size policy. Editor protocol input is
    // independently bounded and never reads an arbitrarily large client buffer.
    std::ifstream input(path, std::ios::binary);
    if (!input)return {};
    std::string contents;
    char data[16384];
    while (input) {
        input.read(data, sizeof(data));
        auto n = static_cast<std::size_t>(input.gcount());
        if (n>limit - contents.size())throw std::runtime_error("source buffer exceeds configured limit");
        contents.append(data, n);
    }
    if (input.bad())return {};
    return contents;
}
bool current_inputs(const std::vector<DocumentSnapshot>& inputs, std::stop_token stop = {},
    Clock::time_point deadline = Clock::time_point::max()) {
    for (const auto& input:inputs) {
        if (stop.stop_requested() || (deadline != Clock::time_point::max() && Clock::now() >= deadline)) return false;
        if (input.origin == DocumentOrigin::editor || input.origin == DocumentOrigin::deleted)continue;
        if (deadline != Clock::time_point::max()) {
            std::error_code canonical_error;
            if (std::filesystem::weakly_canonical(input.path, canonical_error) != input.path || canonical_error) return false;
        }
        if (input.origin == DocumentOrigin::directory) {
            try { const bool exists = std::filesystem::is_directory(input.path); if (exists != static_cast<bool>(input.contents) || (exists && DocumentStore::directory_listing(input.path, input.directory_extensions, deadline,
                deadline == Clock::time_point::max() ? std::numeric_limits<std::size_t>::max() : 16384) != *input.contents))return false; } catch (...) { return false; }
            continue;
        }
        std::error_code ec;
        const bool regular = std::filesystem::is_regular_file(input.path, ec) && !ec;
        std::ifstream disk;
        if (regular)disk.open(input.path, std::ios::binary);
        if (static_cast<bool>(disk.is_open()) != static_cast<bool>(input.contents))return false;
        if (!input.contents)continue;
        char data[16384];
        std::size_t offset = 0;
        while (disk) {
            if (stop.stop_requested() || (deadline != Clock::time_point::max() && Clock::now() >= deadline)) return false;
            disk.read(data, sizeof(data));
            auto n = static_cast<std::size_t>(disk.gcount());
            if (n>input.contents->size() - offset || input.contents->compare(offset, n, data, n) != 0)return false;
            offset += n;
        }
        if (disk.bad() || offset != input.contents->size())return false;
    }
    return !stop.stop_requested() && (deadline == Clock::time_point::max() || Clock::now() < deadline);
}

} // namespace
} // namespace driver::daemon
