#pragma once

#include "driver/daemon/shell_help.hpp"
#include <algorithm>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace driver::daemon {

struct TerminalCompletionContext {
    std::string_view selected;
    std::span<const std::string> targets, runnable, profiles, platforms, history;
};

inline bool completion_space(char ch) { return ch == ' ' || ch == '\t'; }

// The command reference owns command names and argument categories. History
// enriches suggestions but never executes them or edits the command in place.
inline std::vector<std::string> terminal_completions(std::string_view input,
    const TerminalCompletionContext& context) {
    std::vector<std::string> result;
    if (input.empty()) return result;
    const auto add = [&](std::string value) {
        if (value != input && value.starts_with(input) &&
            std::find(result.begin(), result.end(), value) == result.end())
            result.push_back(std::move(value));
    };
    for (auto at = context.history.rbegin(); at != context.history.rend(); ++at) add(*at);

    std::vector<std::string_view> words;
    auto fragment_start = input.size();
    std::size_t offset = 0;
    while (offset < input.size()) {
        if (completion_space(input[offset])) { ++offset; continue; }
        const auto start = offset;
        while (offset < input.size() && !completion_space(input[offset])) ++offset;
        if (offset == input.size()) fragment_start = start;
        else words.push_back(input.substr(start, offset - start));
    }
    const auto prefix = input.substr(0, fragment_start);
    const auto offer = [&](std::string_view token, bool trailing = false) {
        auto value = std::string(prefix) + std::string(token);
        if (trailing) value += ' ';
        add(std::move(value));
    };
    const auto names = [&](std::span<const std::string> candidates, bool prefer_selected = false) {
        if (prefer_selected && std::find(candidates.begin(), candidates.end(), context.selected) != candidates.end())
            offer(context.selected);
        for (const auto& candidate : candidates) offer(candidate);
    };
    if (words.empty()) {
        for (const auto& entry : shell_help)
            offer(entry.command, entry.completion != ShellCompletionKind::none);
        offer("quit");
        return result;
    }
    const auto entry = std::find_if(std::begin(shell_help), std::end(shell_help),
        [&](const auto& item) { return item.command == words.front(); });
    if (entry == std::end(shell_help)) return result;
    using Kind = ShellCompletionKind;
    if (entry->completion == Kind::run && words.size() == 2) {
        if (words[1] == "--tests") names(context.targets, true);
        else if (words[1] == "--inline") names(context.runnable, true);
        return result;
    }
    if (words.size() != 1) return result;
    switch (entry->completion) {
    case Kind::none: break;
    case Kind::target: names(context.targets, true); break;
    case Kind::target_list: names(context.targets, true); offer("list"); break;
    case Kind::run:
        names(context.runnable, true);
        offer("--inline", true); offer("--tests", true); offer("list"); break;
    case Kind::profile: names(context.profiles); offer("list"); break;
    case Kind::platform: names(context.platforms); offer("list"); break;
    case Kind::copy: offer("diagnostics"); offer("log"); break;
    case Kind::view: offer("workspace"); offer("log"); offer("help"); break;
    case Kind::command:
        for (const auto& command : shell_help) offer(command.command);
        offer("quit"); break;
    }
    return result;
}

class TerminalCompletionCycle {
public:
    void reset() { matches.clear(); index = 0; }

    std::string accept(std::string_view input, std::size_t cursor,
        const TerminalCompletionContext& context) {
        if (cursor != input.size()) { reset(); return {}; }
        if (matches.empty()) matches = terminal_completions(input, context);
        if (matches.empty()) return {};
        auto chosen = matches[index];
        if (matches.size() == 1) reset();
        else index = (index + 1) % matches.size();
        return chosen;
    }

private:
    std::vector<std::string> matches;
    std::size_t index{};
};

} // namespace driver::daemon
