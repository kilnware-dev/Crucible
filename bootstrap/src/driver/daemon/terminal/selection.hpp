#pragma once

#include "driver/daemon/terminal/input.hpp"
#include "driver/daemon/terminal/theme.hpp"
#include <compare>
#include <optional>
#include <vector>

namespace driver::daemon {

// Keyboard selection operates on a snapshot of the actual visible text
// rows (including wrapped diagnostic gutters). Background output can never
// move an anchor or silently replace copied content.
struct TerminalSelection {
    struct Row { std::string text; TerminalTone tone{TerminalTone::text}; };
    struct Position { std::size_t row{}, byte{}; auto operator<=>(const Position&) const = default; };
    std::vector<Row> rows;
    Position cursor;
    std::optional<Position> anchor;
    std::size_t start{}, page{1}, width{};
    bool initialized{};

    void reset() { *this = {}; }
    void begin(std::vector<Row> snapshot, std::size_t cells, std::size_t first, std::size_t visible) {
        rows = std::move(snapshot); width = cells; page = std::max<std::size_t>(1, visible);
        start = std::min(first, maximum()); cursor = {start, 0}; anchor.reset(); initialized = true;
    }
    std::size_t maximum() const { return rows.size() > page ? rows.size() - page : 0; }
    void resize_page(std::size_t visible) { page = std::max<std::size_t>(1, visible); follow(); }
    void follow() {
        if (rows.empty()) { cursor = {}; start = 0; return; }
        if (cursor.row < start) start = cursor.row;
        if (cursor.row >= start + page) start = cursor.row - page + 1;
        start = std::min(start, maximum());
    }
    bool selected() const { return anchor && *anchor != cursor; }
    void move(TerminalKeyKind key, bool extend) {
        using K = TerminalKeyKind;
        if (rows.empty()) return;
        if (extend) { if (!anchor) anchor = cursor; } else anchor.reset();
        const auto column = characters(std::string_view(rows[cursor.row].text).substr(0, cursor.byte));
        const auto vertical = [&](std::size_t to) {
            cursor.row = to;
            cursor.byte = clipped(rows[to].text, column).size();
        };
        switch (key) {
        case K::left: case K::word_left:
            if (cursor.byte) cursor.byte = key == K::word_left ? previous_word(rows[cursor.row].text, cursor.byte) : previous_character(rows[cursor.row].text, cursor.byte);
            else if (cursor.row) { --cursor.row; cursor.byte = rows[cursor.row].text.size(); }
            break;
        case K::right: case K::word_right:
            if (cursor.byte < rows[cursor.row].text.size()) cursor.byte = key == K::word_right ? next_word(rows[cursor.row].text, cursor.byte) : next_character(rows[cursor.row].text, cursor.byte);
            else if (cursor.row + 1 < rows.size()) { ++cursor.row; cursor.byte = 0; }
            break;
        case K::up: if (cursor.row) vertical(cursor.row - 1); break;
        case K::down: if (cursor.row + 1 < rows.size()) vertical(cursor.row + 1); break;
        case K::page_up: vertical(cursor.row > page ? cursor.row - page : 0); break;
        case K::page_down: vertical(std::min(rows.size() - 1, cursor.row + page)); break;
        case K::home: cursor.byte = 0; break;
        case K::end: cursor.byte = rows[cursor.row].text.size(); break;
        default: break;
        }
        follow();
    }
    std::size_t column() const {
        return rows.empty() ? 0 : characters(std::string_view(rows[cursor.row].text).substr(0, cursor.byte));
    }
    std::string copy() const {
        if (rows.empty()) return {};
        if (!selected()) return rows[cursor.row].text;
        const auto first = std::min(*anchor, cursor), last = std::max(*anchor, cursor);
        std::string result;
        for (auto r = first.row; r <= last.row; ++r) {
            if (r != first.row) result += '\n';
            const auto from = r == first.row ? first.byte : 0;
            const auto until = r == last.row ? last.byte : rows[r].text.size();
            result += std::string_view(rows[r].text).substr(from, until - from);
        }
        return result;
    }
    std::string paint(std::size_t row, const TerminalTheme& theme) const {
        if (row >= rows.size()) return std::string(width, ' ');
        const auto& text = rows[row].text;
        if (!selected()) return theme.paint(padded(text,width), rows[row].tone);
        const auto first = std::min(*anchor,cursor), last = std::max(*anchor,cursor);
        if (row < first.row || row > last.row) return theme.paint(padded(text,width), rows[row].tone);
        const auto from = row == first.row ? first.byte : 0;
        const auto until = row == last.row ? last.byte : text.size();
        return theme.paint(std::string_view(text).substr(0,from),rows[row].tone) +
            (until > from ? "\x1b[7m" + text.substr(from,until-from) + "\x1b[0m" : std::string{}) +
            theme.paint(std::string_view(text).substr(until),rows[row].tone) +
            std::string(width - std::min(width,characters(text)),' ');
    }
};

} // namespace driver::daemon
