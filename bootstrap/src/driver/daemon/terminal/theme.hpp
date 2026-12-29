#pragma once

#include "driver/daemon/terminal/frame.hpp"
#include <cstdlib>

namespace driver::daemon {

enum class TerminalTone { text, border, accent, subdued, success, failure, warning, suggestion, selected };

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
        if (cells <= 3 || label.empty()) return border(TerminalFrame::horizontal(cells));
        auto text = clipped(label, cells - 3);
        return border(TerminalFrame::horizontal(1)) + " " + paint(text, TerminalTone::accent) + " " +
            border(TerminalFrame::horizontal(cells - characters(text) - 3));
    }

    std::string top(const TerminalFrame& frame, std::string_view left, std::string_view right) const {
        return border(utf8_text(u8"\u256d")) + heading(left, frame.left) +
            (frame.split ? border(utf8_text(u8"\u252c")) + heading(right, frame.right) : std::string{}) +
            border(utf8_text(u8"\u256e"));
    }

    std::string pane(const TerminalFrame& frame, std::string_view left, TerminalTone left_tone,
        std::string_view right, TerminalTone right_tone) const {
        auto bar = border(utf8_text(u8"\u2502"));
        return bar + paint(padded(left, frame.left), left_tone) +
            (frame.split ? bar + paint(padded(right, frame.right), right_tone) : std::string{}) + bar;
    }

    std::string command(const TerminalFrame& frame, std::string_view input, std::string_view suggestion) const {
        const auto inside = frame.width - 2;
        const auto prompt = std::string_view(" > ");
        auto typed = clipped(input, inside - prompt.size());
        const auto used = prompt.size() + characters(typed);
        auto ghost = clipped(suggestion, inside - used);
        auto bar = border(utf8_text(u8"\u2502"));
        return bar + paint(prompt, TerminalTone::accent) + typed + paint(ghost, TerminalTone::suggestion) +
            std::string(inside - used - characters(ghost), ' ') + bar;
    }
};

inline TerminalTone target_tone(std::string_view state) {
    if (state == "ready" || state == "checked") return TerminalTone::success;
    if (state == "failed") return TerminalTone::failure;
    if (state == "cancelled") return TerminalTone::warning;
    if (state == "checking" || state == "building") return TerminalTone::accent;
    return TerminalTone::subdued;
}

inline TerminalTone output_tone(std::string_view line) {
    if (line.find("error CAT") != std::string_view::npos || line.find("Build failed") != std::string_view::npos ||
        line.starts_with("FAIL ") || line.find(utf8_text(u8"\u203e")) != std::string_view::npos)
        return TerminalTone::failure;
    if (line.find("warning ") != std::string_view::npos) return TerminalTone::warning;
    if (line.starts_with("PASS ") || line.find("Build succeeded") != std::string_view::npos)
        return TerminalTone::success;
    if (line.starts_with("> ")) return TerminalTone::accent;
    return TerminalTone::text;
}

} // namespace driver::daemon
