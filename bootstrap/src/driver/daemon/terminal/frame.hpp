#pragma once

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Unicode.h>
#include <algorithm>
#include <string>
#include <string_view>

namespace driver::daemon {

inline std::string utf8_text(std::u8string_view text) {
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

inline std::size_t previous_character(std::string_view text, std::size_t offset) {
    if (!offset) return 0;
    do { --offset; } while (offset && (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80);
    return offset;
}

inline std::size_t next_character(std::string_view text, std::size_t offset) {
    if (offset >= text.size()) return text.size();
    do { ++offset; } while (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80);
    return offset;
}

inline std::size_t characters(std::string_view text) {
    const auto width = llvm::sys::unicode::columnWidthUTF8(llvm::StringRef(text.data(), text.size()));
    if (width >= 0) return static_cast<std::size_t>(width);
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(),
        [](unsigned char ch) { return (ch & 0xc0) != 0x80; }));
}

inline bool word_space(char ch) { return ch == ' ' || ch == '\t'; }

inline std::size_t previous_word(std::string_view text, std::size_t offset) {
    while (offset && word_space(text[previous_character(text, offset)]))
        offset = previous_character(text, offset);
    while (offset && !word_space(text[previous_character(text, offset)]))
        offset = previous_character(text, offset);
    return offset;
}

inline std::size_t next_word(std::string_view text, std::size_t offset) {
    while (offset < text.size() && !word_space(text[offset])) offset = next_character(text, offset);
    while (offset < text.size() && word_space(text[offset])) offset = next_character(text, offset);
    return offset;
}

inline std::string clipped(std::string_view text, std::size_t width) {
    std::size_t end = 0, count = 0;
    while (end < text.size()) {
        const auto next = next_character(text, end);
        const auto cells = static_cast<unsigned char>(text[end]) < 0x80 ? 1 :
            characters(text.substr(end, next - end));
        if (cells > width - count) break;
        count += cells;
        end = next;
    }
    return std::string(text.substr(0, end));
}

inline std::string padded(std::string_view text, std::size_t width) {
    auto result = clipped(text, width);
    result.append(width - std::min(width, characters(result)), ' ');
    return result;
}

inline std::string repeat_glyph(std::string_view glyph, std::size_t count) {
    std::string result;
    result.reserve(glyph.size() * count);
    for (std::size_t i = 0; i < count; ++i) result += glyph;
    return result;
}

// Frame coordinates are cells, not UTF-8 bytes. Pane widths derive only
// from the actual terminal dimensions and therefore share exact junctions.
struct TerminalFrame {
    std::size_t width, height, left, right;
    bool split;

    TerminalFrame(std::size_t width, std::size_t height)
        : width(width), height(height), left(width - 2), right(0), split(width >= 64 && height >= 13) {
        if (split) {
            // Source diagnostics need more cells than the status/log pane.
            // Keep at least a balanced split when the overall width is small.
            const auto inner = width - 3;
            left = inner * (50 - std::min<std::size_t>(5, (width - 64) / 5)) / 100;
            right = width - 3 - left;
        }
    }

    static std::string horizontal(std::size_t count) {
        return repeat_glyph(utf8_text(u8"\u2500"), count);
    }

    static std::string heading(std::string_view label, std::size_t cells) {
        if (cells <= 3 || label.empty()) return horizontal(cells);
        auto text = clipped(label, cells - 3);
        return horizontal(1) + " " + text + " " + horizontal(cells - characters(text) - 3);
    }

    std::string top(std::string_view first, std::string_view second) const {
        return utf8_text(u8"\u256d") + heading(first, left) +
            (split ? utf8_text(u8"\u252c") + heading(second, right) : std::string{}) +
            utf8_text(u8"\u256e");
    }

    std::string pane(std::string_view first, std::string_view second = {}) const {
        const auto bar = utf8_text(u8"\u2502");
        return bar + " " + padded(first, left - 2) + " " +
            (split ? bar + " " + padded(second, right - 2) + " " : std::string{}) + bar;
    }

    std::string separator() const {
        return utf8_text(u8"\u251c") + horizontal(left) +
            (split ? utf8_text(u8"\u2534") + horizontal(right) : std::string{}) +
            utf8_text(u8"\u2524");
    }

    std::string command(std::string_view text) const {
        const auto bar = utf8_text(u8"\u2502");
        return bar + padded(" > " + std::string(text), width - 3) + " " + bar;
    }

    std::string bottom() const {
        return utf8_text(u8"\u2570") + horizontal(width - 2) + utf8_text(u8"\u256f");
    }
};

} // namespace driver::daemon
