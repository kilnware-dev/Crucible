#pragma once

#include "driver/daemon/terminal/frame.hpp"
#include <cstdlib>

namespace driver::daemon {

enum class TerminalTone { text, border, accent, subdued, success, failure, warning, suggestion, selected, working };

// Use the terminal's own 16-color palette. Selection and status are not
// dependent on color: their text and markers remain visible in NO_COLOR mode.
struct TerminalTheme {
    bool color = std::getenv("NO_COLOR") == nullptr;

    std::string paint(std::string_view text, TerminalTone tone) const {
        if (!color || text.empty() || tone == TerminalTone::text) return std::string(text);
        const auto style = [&]() -> std::string_view {
            switch (tone) {
            case TerminalTone::border: return "\x1b[90m";
            case TerminalTone::accent: return "\x1b[1;36m";
            case TerminalTone::working: return "\x1b[36m";
            case TerminalTone::subdued: return "\x1b[90m";
            case TerminalTone::success: return "\x1b[32m";
            case TerminalTone::failure: return "\x1b[31m";
            case TerminalTone::warning: return "\x1b[33m";
            case TerminalTone::suggestion: return "\x1b[2;90m";
            case TerminalTone::selected: return "\x1b[1;36m";
            case TerminalTone::text: return {};
            }
            return {};
        }();
        return std::string(style) + std::string(text) + "\x1b[0m";
    }

    std::string border(std::string_view text) const { return paint(text, TerminalTone::border); }

    std::string heading(std::string_view label, std::size_t cells) const {
        if (cells <= 4 || label.empty()) return border(TerminalFrame::horizontal(cells));
        auto text = TerminalFrame::heading_label(label, cells);
        return border(TerminalFrame::horizontal(1)) + " " + paint(text, TerminalTone::accent) + " " +
            border(TerminalFrame::horizontal(cells - characters(text) - 3));
    }

    std::string top(const TerminalFrame& frame, std::string_view left, std::string_view right) const {
        return border(utf8_text(u8"\u256d")) + heading(left, frame.left) +
            (frame.split ? border(utf8_text(u8"\u252c")) + heading(right, frame.right) : std::string{}) +
            border(utf8_text(u8"\u256e"));
    }

    // First/second contain already styled and cell-padded pane content.
    std::string inset_panes(const TerminalFrame& frame, std::string_view first,
        std::string_view second, bool connect_left = false, bool connect_right = false) const {
        const auto bar = border(utf8_text(u8"\u2502"));
        return (connect_left ? border(utf8_text(u8"\u251c\u2500")) : bar + " ") + std::string(first) + " " +
            (frame.split ? (connect_right ? border(utf8_text(u8"\u251c\u2500")) : bar + " ") + std::string(second) + " " : std::string{}) + bar;
    }

    // A heading divides only the right pane; the left log does not move.
    std::string right_divider(const TerminalFrame& frame, std::string_view first,
        std::string_view label, bool connect_left = false) const {
        const auto bar = border(utf8_text(u8"\u2502"));
        return (connect_left ? border(utf8_text(u8"\u251c\u2500")) : bar + " ") + std::string(first) + " " +
            border(utf8_text(u8"\u251c")) + heading(label, frame.right) + border(utf8_text(u8"\u2524"));
    }

    std::string pane(const TerminalFrame& frame, std::string_view left, TerminalTone left_tone,
        std::string_view right, TerminalTone right_tone) const {
        return inset_panes(frame, paint(padded(left, frame.left - 2), left_tone),
            frame.split ? paint(padded(right, frame.right - 2), right_tone) : std::string{});
    }

    std::string command(const TerminalFrame& frame, std::string_view input, std::string_view suggestion) const {
        const auto inside = frame.width - 3;
        const auto prompt = std::string_view(" > ");
        auto typed = clipped(input, inside - prompt.size());
        const auto used = prompt.size() + characters(typed);
        auto ghost = clipped(suggestion, inside - used);
        auto bar = border(utf8_text(u8"\u2502"));
        return bar + paint(prompt, TerminalTone::accent) + typed + paint(ghost, TerminalTone::suggestion) +
            std::string(inside - used - characters(ghost), ' ') + " " + bar;
    }
};

inline TerminalTone target_tone(std::string_view state) {
    if (state == "ready") return TerminalTone::success;
    if (state == "failed" || state == "errors") return TerminalTone::failure;
    if (state == "cancelled") return TerminalTone::warning;
    if (state == "analyzing" || state == "building" || state == "queued") return TerminalTone::working;
    return TerminalTone::warning;
}

inline std::string target_glyph(std::string_view state) {
    switch (target_tone(state)) {
#ifdef _WIN32
    // Classic Windows console fonts may lack geometric circle glyphs,
    // rendering status as indistinguishable tofu. These one-cell markers
    // preserve status even when colour is unavailable.
    case TerminalTone::success: return "+";
    case TerminalTone::failure: return "x";
    case TerminalTone::working: return "~";
    default: return "o";
#else
    case TerminalTone::success: return utf8_text(u8"\u25cf");
    case TerminalTone::failure: return utf8_text(u8"\u00d7");
    case TerminalTone::working: return utf8_text(u8"\u25d0");
    default: return utf8_text(u8"\u25cb");
#endif
    }
}

inline TerminalTone output_tone(std::string_view line) {
    auto heading = line;
    if (const auto location = line.find("): "); location != std::string_view::npos)
        heading = line.substr(location + 3);
    if (heading.starts_with("error ") || line.find("Build failed") != std::string_view::npos ||
        line.find("Analysis failed") != std::string_view::npos || heading.starts_with("FAIL "))
        return TerminalTone::failure;
    if (heading.starts_with("warning ")) return TerminalTone::warning;
    if (heading.starts_with("note:") || heading.starts_with("help:") || heading.starts_with("info:") ||
        line.starts_with("  = note:") || line.starts_with("  = help:")) return TerminalTone::subdued;
    if (heading.starts_with("PASS ") || line.find("Build succeeded") != std::string_view::npos)
        return TerminalTone::success;
    if (heading.starts_with("BLOCKED ")) return TerminalTone::warning;
    if (heading.starts_with("REUSED ")) return TerminalTone::subdued;
    if (line.starts_with("> ")) return TerminalTone::accent;
    return TerminalTone::text;
}

} // namespace driver::daemon
