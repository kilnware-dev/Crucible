#pragma once

#include "driver/daemon/terminal/frame.hpp"

#include <deque>
#include <optional>
#include <vector>

namespace driver::daemon {

inline std::string take_cells(std::string_view& text, std::size_t width) {
    auto part = clipped(text, width);
    if (part.empty() && !text.empty()) {
        // A wide character cannot fit in a one-cell pane remainder.
        text.remove_prefix(next_character(text, 0));
        return "?";
    }
    text.remove_prefix(part.size());
    return part;
}

inline void append_wrapped(std::vector<std::string>& rows, std::string_view text, std::size_t width) {
    if (text.empty()) { rows.emplace_back(); return; }
    while (!text.empty()) {
        auto part = take_cells(text, std::max<std::size_t>(width, 1));
        rows.push_back(std::move(part));
    }
}

struct DiagnosticGutter {
    std::string number, continuation;
    std::string_view content;
    bool numbered{};
};

inline std::optional<DiagnosticGutter> diagnostic_gutter(std::string_view line) {
    const auto bar = utf8_text(u8"\u2502");
    const auto index = line.find(bar);
    if (index == std::string_view::npos || index == 0 || index > 16) return {};
    auto prefix = line.substr(0, index);
    if (!std::all_of(prefix.begin(), prefix.end(), [](char ch) {
        return ch == ' ' || (ch >= '0' && ch <= '9');
    })) return {};
    auto content = line.substr(index + bar.size());
    if (content.starts_with(" ")) content.remove_prefix(1);
    return DiagnosticGutter{std::string(prefix) + bar + " ", std::string(index, ' ') + bar + " ",
        content, prefix.find_first_not_of(' ') != std::string_view::npos};
}

// Wrap diagnostic source and underline in tandem. On narrower terminals the
// continuation keeps the line-number gutter; the marker remains immediately
// below the same source columns instead of wrapping independently.
inline std::vector<std::string> wrap_terminal_log(const std::deque<std::string>& lines, std::size_t width) {
    std::vector<std::string> rows;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        auto source = diagnostic_gutter(lines[i]);
        if (!source || characters(source->number) >= width) {
            append_wrapped(rows, lines[i], width);
            continue;
        }
        auto content = source->content;
        std::string_view marker;
        if (source->numbered && i + 1 < lines.size()) {
            auto next = diagnostic_gutter(lines[i + 1]);
            if (next && !next->numbered && next->number.size() == source->number.size() &&
                (next->content.find(utf8_text(u8"\u203e")) != std::string_view::npos ||
                 next->content.find('~') != std::string_view::npos)) {
                marker = next->content;
                ++i;
            }
        }
        const auto available = width - characters(source->number);
        bool first = true;
        do {
            auto text = take_cells(content, available);
            auto marked = take_cells(marker, available);
            rows.push_back((first ? source->number : source->continuation) + text);
            if (marked.find_first_not_of(' ') != std::string::npos)
                rows.push_back(source->continuation + marked);
            first = false;
        } while (!content.empty() || !marker.empty());
    }
    return rows;
}

} // namespace driver::daemon
