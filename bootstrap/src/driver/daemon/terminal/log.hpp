#pragma once

#include "driver/daemon/terminal/theme.hpp"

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

inline std::string take_words(std::string_view& text, std::size_t width) {
    auto part = clipped(text, width);
    if (part.size() == text.size() || part.empty()) return take_cells(text, width);
    if (text[part.size()] == ' ') {
        text.remove_prefix(part.size());
    } else if (const auto split = part.find_last_of(' '); split != std::string::npos &&
        part.find_first_not_of(' ') < split) {
        part.resize(split);
        text.remove_prefix(split);
    } else return take_cells(text, width);
    while (text.starts_with(' ')) text.remove_prefix(1);
    return part;
}

inline void append_wrapped(std::vector<std::string>& rows, std::string_view text, std::size_t width) {
    if (text.empty()) { rows.emplace_back(); return; }
    while (!text.empty()) rows.push_back(take_words(text, std::max<std::size_t>(width, 1)));
}

inline bool diagnostic_rule(std::string_view line) {
    const auto horizontal = utf8_text(u8"\u2500");
    const auto top = utf8_text(u8"\u256e");
    const auto bottom = utf8_text(u8"\u256f");
    if (!line.starts_with(horizontal)) return false;
    while (line.starts_with(horizontal)) line.remove_prefix(horizontal.size());
    return line == top || line == bottom;
}

struct TreeGutter {
    std::string first, continuation;
    std::string_view content;
};

inline std::optional<TreeGutter> tree_gutter(std::string_view line) {
    const auto vertical = utf8_text(u8"\u2502   ");
    const auto branch = utf8_text(u8"\u251c\u2500\u2500 ");
    const auto last = utf8_text(u8"\u2514\u2500\u2500 ");
    std::string indentation;
    while (line.starts_with(vertical) || line.starts_with("    ")) {
        const auto size = line.starts_with(vertical) ? vertical.size() : 4;
        indentation += line.substr(0, size);
        line.remove_prefix(size);
    }
    const bool more = line.starts_with(branch);
    if (!more && !line.starts_with(last)) return {};
    return TreeGutter{indentation + (more ? branch : last), indentation + (more ? vertical : "    "),
        line.substr(branch.size())};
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

struct TerminalLogRow {
    std::string gutter, text;
    TerminalTone tone = TerminalTone::text;
    bool connect_left{};
    std::size_t logical_line{}, logical_row{};

    std::string plain() const { return gutter + text; }
    std::optional<std::size_t> diagnostic_column() const {
        if (!diagnostic_gutter(gutter)) return {};
        return characters(std::string_view(gutter).substr(0, gutter.find(utf8_text(u8"\u2502"))));
    }
    std::string paint(const TerminalTheme& theme, std::size_t width) const {
        const auto prefix = clipped(gutter, width);
        const auto body = clipped(text, width - characters(prefix));
        return theme.border(prefix) + theme.paint(body, tone) +
            std::string(width - characters(prefix) - characters(body), ' ');
    }
};

inline bool diagnostic_marker(std::string_view content) {
    const auto marker = utf8_text(u8"\u203e");
    bool marked = false;
    while (!content.empty()) {
        if (content.starts_with(marker)) { content.remove_prefix(marker.size()); marked = true; }
        else if (content.front() == '~') { content.remove_prefix(1); marked = true; }
        else if (content.front() == ' ') content.remove_prefix(1);
        else return false;
    }
    return marked;
}

// Classify a logical row before wrapping, and keep source and marker rows
// paired. Every physical row has its own style and an uncoloured padding.
inline std::vector<TerminalLogRow> wrap_terminal_log(const std::deque<std::string>& lines, std::size_t width) {
    std::vector<TerminalLogRow> rows;
    auto severity = TerminalTone::failure;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto first_row = rows.size(), source_line = i;
        const auto mark_rows = [&] {
            for (auto k = first_row; k < rows.size(); ++k) {
                rows[k].logical_line = source_line;
                rows[k].logical_row = k - first_row;
            }
        };
        if (auto tree = tree_gutter(lines[i]); tree && width > 4) {
            if (characters(tree->first) >= width) {
                // Very deep harnesses still show their branch and status.
                tree->first = utf8_text(u8"\u2026") + tree->first.substr(tree->first.size() - utf8_text(u8"\u251c\u2500\u2500 ").size());
                tree->continuation = " " + tree->continuation.substr(tree->continuation.size() -
                    (tree->continuation.ends_with("    ") ? 4 : utf8_text(u8"\u2502   ").size()));
            }
            if (characters(tree->first) < width) {
                auto content = tree->content;
                const auto tone = output_tone(content);
                const auto available = width - characters(tree->first);
                bool first = true;
                do {
                    rows.push_back({first ? tree->first : tree->continuation, take_words(content, available), tone});
                    first = false;
                } while (!content.empty());
                mark_rows();
                continue;
            }
        }
        auto source = diagnostic_gutter(lines[i]);
        if (!source || characters(source->number) >= width) {
            auto tone = output_tone(lines[i]);
            const auto bottom = utf8_text(u8"\u256f");
            const bool rule = diagnostic_rule(lines[i]);
            if (rule) {
                tone = TerminalTone::border;
                if (lines[i].ends_with(bottom)) severity = TerminalTone::failure;
            } else if (tone == TerminalTone::failure || tone == TerminalTone::warning || tone == TerminalTone::subdued) {
                severity = tone;
            } else if (!lines[i].empty()) severity = TerminalTone::failure;
            std::vector<std::string> wrapped;
            append_wrapped(wrapped, lines[i], width);
            for (auto& text : wrapped) rows.push_back({{}, std::move(text), tone, rule && wrapped.size() == 1});
            mark_rows();
            continue;
        }
        auto content = source->content;
        std::string_view marker;
        if (source->numbered && i + 1 < lines.size()) {
            auto next = diagnostic_gutter(lines[i + 1]);
            if (next && !next->numbered && next->number.size() == source->number.size() &&
                diagnostic_marker(next->content)) {
                marker = next->content;
                ++i;
            }
        }
        const auto available = width - characters(source->number);
        const auto tone = !source->numbered && diagnostic_marker(content) ? severity : TerminalTone::text;
        bool first = true;
        do {
            auto text = take_cells(content, available);
            auto marked = take_cells(marker, available);
            rows.push_back({first ? source->number : source->continuation, std::move(text), tone});
            if (marked.find_first_not_of(' ') != std::string::npos)
                rows.push_back({source->continuation, std::move(marked), severity});
            first = false;
        } while (!content.empty() || !marker.empty());
        mark_rows();
    }
    return rows;
}

} // namespace driver::daemon
