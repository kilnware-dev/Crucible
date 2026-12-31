#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace driver::daemon {

enum class TerminalKeyKind {
    text, enter, backspace, erase, erase_word, erase_next_word, left, right, word_left, word_right,
    up, down, home, end,
    page_up, page_down, tab, cycle_view, workspace, log, help, copy, escape, interrupt, eof, resize, ignored
};

struct TerminalKey {
    TerminalKeyKind kind{TerminalKeyKind::ignored};
    std::string text;
    bool extend_selection{};
};

class TerminalInput {
public:
    explicit TerminalInput(bool requested);
    ~TerminalInput();
    bool enabled() const;
    bool enter();
    void leave();
    std::pair<int, int> size() const;
    void write(std::string_view text) const;
    TerminalKey read_key();
    std::string copy_text(std::string_view text) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace driver::daemon
