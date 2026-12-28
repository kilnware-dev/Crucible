#pragma once

#include <filesystem>

namespace driver::daemon {

struct PrivateCheckImage {
    std::filesystem::path path;
    std::filesystem::path directory;
    ~PrivateCheckImage() {
        std::error_code error;
        if (!directory.empty()) std::filesystem::remove_all(directory, error);
        else if (!path.empty()) std::filesystem::remove(path, error);
    }
};

} // namespace driver::daemon
