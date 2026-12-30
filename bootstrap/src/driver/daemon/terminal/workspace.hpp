#pragma once

#include "driver/daemon/terminal/frame.hpp"
#include <chrono>
#include <cstddef>
#include <string>

namespace driver::daemon {

// A split workspace always allocates the same progress rows. Only the screen
// dimensions and number of targets determine the diagnostics divider; neither
// a long stage name nor a new diagnostic can move the targets.
struct TerminalWorkspaceLayout {
    static constexpr std::size_t selected_row = 0;
    static constexpr std::size_t profile_row = 1;
    static constexpr std::size_t operation_row = 2;
    static constexpr std::size_t bar_row = 3;
    static constexpr std::size_t detail_begin = 4;
    static constexpr std::size_t detail_count = 3;
    static constexpr std::size_t targets_heading = detail_begin + detail_count;
    static constexpr std::size_t targets_begin = targets_heading + 1;

    TerminalFrame frame;
    std::size_t body, target_rows{}, diagnostics_heading{}, diagnostics_begin{}, diagnostics_rows{};
    std::size_t compact_status_rows{};

    TerminalWorkspaceLayout(std::size_t width, std::size_t height, std::size_t target_count)
        : frame(width, height), body(height > 4 ? height - 4 : 0) {
        if (frame.split) {
            // Leave room for the divider and at least one diagnostic row,
            // even if the workspace has hundreds of targets.
            const auto remaining = body - targets_begin;
            const auto target_budget = std::max<std::size_t>(1, (remaining - 1) / 2);
            target_rows = std::min(std::max<std::size_t>(target_count, 1), target_budget);
            diagnostics_heading = targets_begin + target_rows;
            diagnostics_begin = diagnostics_heading + 1;
            diagnostics_rows = body - diagnostics_begin;
        } else {
            // A narrow or very short console cannot reserve a full right
            // pane. Keep at least one content row and a fixed compact header.
            compact_status_rows = body > 1 ? std::min<std::size_t>(5, body - 1) : 0;
        }
    }
};

inline std::string terminal_duration(std::chrono::milliseconds elapsed) {
    const auto ms = std::max<std::chrono::milliseconds::rep>(0, elapsed.count());
    if (ms < 1000) return std::to_string(ms) + "ms";
    const auto seconds = ms / 1000;
    if (seconds >= 60) return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
    const auto hundredths = (ms % 1000) / 10;
    return std::to_string(seconds) + "." + (hundredths < 10 ? "0" : "") + std::to_string(hundredths) + "s";
}

inline std::string terminal_ellipsis(std::string_view text, std::size_t width) {
    std::string safe;
    for (const unsigned char ch : text) {
        if (ch == '\t') safe += ' ';
        else if (ch >= 32 && ch != 127) safe += static_cast<char>(ch);
    }
    text = safe;
    if (characters(text) <= width) return safe;
    if (width <= 1) return clipped(text, width);
    return clipped(text, width - 1) + utf8_text(u8"…");
}

} // namespace driver::daemon
