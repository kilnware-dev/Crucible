#pragma once

#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>

struct TempProject {
    std::filesystem::path dir;
    TempProject() {
        std::random_device random;
        for (int attempt = 0; attempt < 20; ++attempt) {
            dir = std::filesystem::temp_directory_path() /
                ("crucible-test-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (std::filesystem::create_directory(dir)) return;
        }
        throw std::runtime_error("could not create test project");
    }
    TempProject(const TempProject&) = delete;
    TempProject& operator=(const TempProject&) = delete;
    ~TempProject() {
        std::error_code error;
        std::filesystem::remove_all(dir, error);
    }
    void write(std::string_view name, std::string_view text) {
        std::ofstream out(dir / name, std::ios::binary);
        out << text;
        if (!out) throw std::runtime_error("cannot write fixture");
    }
};
