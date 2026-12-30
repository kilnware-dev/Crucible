#pragma once

#include "driver/daemon/build_receipt.hpp"

#include <string_view>

namespace driver::daemon {

struct RestoredBuild {
    BuildReceipt receipt;
    std::filesystem::path artifact;
    std::vector<std::filesystem::path> companions;
    // Exact SHA256 strings, in the order artifact, companions.
    std::vector<std::string> output_hashes;
};

class PersistentBuilds {
public:
    // The executing image, not its release label or modification time.
    static std::optional<std::string> compiler_fingerprint() noexcept;
    static std::string configuration_key(std::string_view compiler_hash,
        std::string_view manifest_snapshot, std::string_view profile,
        std::string_view platform, std::string_view target,
        std::string_view extra_context = {});

    // If source_products is supplied, it contains the private build outputs
    // in the order primary, companions. Each must still exactly match the
    // corresponding published output. Missing/stale/unpersistable data is a
    // cache miss, never a build failure.
    static bool store(const std::filesystem::path& receipt_path,
        std::string_view configuration_key, const BuildReceipt& receipt,
        const std::filesystem::path& primary_public_path,
        const std::vector<std::filesystem::path>& public_companion_paths,
        const std::vector<std::filesystem::path>& source_products = {}) noexcept;

    // Verify a private restore copy before adopting it into the coordinator.
    static std::optional<std::string> product_fingerprint(const std::filesystem::path& path) noexcept;
    static bool matches_product(const std::filesystem::path& path, std::string_view hash) noexcept;

    static std::optional<RestoredBuild> load(const std::filesystem::path& receipt_path,
        std::string_view configuration_key,
        const std::filesystem::path& expected_primary_path) noexcept;
};

} // namespace driver::daemon
