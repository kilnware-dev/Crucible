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
    static constexpr std::size_t profile_row = 0;
    static constexpr std::size_t detail_count = 3;
    std::size_t operation_row = 1, bar_row = 2, detail_begin = 3;
    std::size_t targets_begin = detail_begin + detail_count, section_gap{};

    TerminalFrame frame;
    std::size_t body, target_rows{}, diagnostics_heading{}, diagnostics_begin{}, diagnostics_rows{};
    std::size_t compact_status_rows{};

    TerminalWorkspaceLayout(std::size_t width, std::size_t height, std::size_t target_count, bool allow_split = true)
        : frame(width, height, allow_split), body(height > 4 ? height - 4 : 0) {
        if (frame.split) {
            // Targets are a compact list, not half the inspection space.
            // After reserving the divider, give diagnostics the majority.
            // Tall consoles can afford real whitespace between the profile,
            // workspace progress, target rows and diagnostics. Short windows
            // keep their compact guaranteed minimum diagnostics area.
            if (body >= 15) {
                ++operation_row; ++bar_row; ++detail_begin;
                targets_begin = detail_begin + detail_count + 1;
                section_gap = 1;
            }
            const auto remaining = body - targets_begin - section_gap;
            const auto target_budget = std::max<std::size_t>(1, (remaining - 1) / 3);
            target_rows = std::min(target_count, target_budget);
            diagnostics_heading = targets_begin + target_rows + section_gap;
            diagnostics_begin = diagnostics_heading + 1;
            diagnostics_rows = body - diagnostics_begin;
        } else {
            // A narrow or very short console cannot reserve a full right
            // pane. Keep at least one content row and a fixed compact header.
            compact_status_rows = body > 1 ? std::min<std::size_t>(5, body - 1) : 0;
        }
    }
};

inline std::string terminal_tabs(bool help) {
    // Both positions have a fixed bracket-or-space slot; switching view
    // changes the marker, never the neighbouring label's column.
    return std::string(help ? " Workspace " : "[WORKSPACE]") + "  " +
        (help ? "[HELP]" : " Help ");
}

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
    return clipped(text, width - 1) + utf8_text(u8"\u2026");
}

} // namespace driver::daemon
