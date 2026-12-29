#include "driver/daemon/terminal/view.hpp"
#include "driver/daemon/terminal/input.hpp"
#include "driver/daemon/terminal/frame.hpp"
#include "driver/daemon/terminal/completion.hpp"
#include "driver/daemon/terminal/theme.hpp"
#include "driver/daemon/terminal/log.hpp"
#include "driver/daemon/shell_help.hpp"
#include "driver/daemon/shell_progress.hpp"

#include <algorithm>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <streambuf>

namespace driver::daemon {

struct TerminalView::Impl {
    enum class Mode { workspace, log, help };
    struct LogBuffer : std::streambuf {
        Impl& owner;
        std::streambuf* original;
        std::string pending;
        LogBuffer(Impl& owner, std::streambuf* original) : owner(owner), original(original) {}
        std::streamsize xsputn(const char* data, std::streamsize size) override {
            owner.append(*this, std::string_view(data, static_cast<std::size_t>(size)));
            return size;
        }
        int_type overflow(int_type value) override {
            if (traits_type::eq_int_type(value, traits_type::eof())) return traits_type::not_eof(value);
            char ch = traits_type::to_char_type(value);
            owner.append(*this, std::string_view(&ch, 1));
            return value;
        }
        int sync() override { return 0; }
    };

    TerminalInput terminal;
    TerminalTheme theme;
    TerminalCompletionCycle completion;
    bool enabled{}, active{};
    std::mutex mutex;
    LogBuffer output, error, logging;
    std::deque<std::string> lines;
    std::vector<std::string> help_lines, history, displayed_rows;
    std::vector<TerminalLogRow> wrapped_log;
    std::size_t log_width{}, log_generation{}, wrapped_generation{}, displayed_width{};
    std::map<std::string, std::string> targets, diagnostic_text;
    std::vector<std::string> target_names, runnable_targets, profiles, platforms;
    std::string project, selected, profile, platform, stage_text, working_target, input;
    std::string operation{"workspace"};
    std::size_t complete{}, total{}, cursor{}, history_index{}, scroll{};
    bool automatic{};
    Mode mode{Mode::workspace};

    explicit Impl(bool requested) : terminal(requested), output(*this, std::cout.rdbuf()),
        error(*this, std::cerr.rdbuf()), logging(*this, std::clog.rdbuf()) {
        enabled = terminal.enabled() && terminal.enter();
        if (!enabled) return;
        active = true;
        std::ostringstream help;
        print_shell_help(help, {});
        auto text = help.str();
        std::istringstream reader(text);
        for (std::string row; std::getline(reader, row);) help_lines.push_back(std::move(row));
        std::cout.rdbuf(&output);
        std::cerr.rdbuf(&error);
        std::clog.rdbuf(&logging);
    }

    ~Impl() {
        if (!enabled) return;
        std::cout.rdbuf(output.original);
        std::cerr.rdbuf(error.original);
        std::clog.rdbuf(logging.original);
        terminal.leave();
    }

    void push(std::string row) {
        lines.push_back(std::move(row));
        ++log_generation;
        if (lines.size() > 4000) lines.pop_front();
        if (scroll && mode != Mode::help) ++scroll;
    }

    void append(LogBuffer& sink, std::string_view bytes) {
        std::lock_guard lock(mutex);
        if (!active) {
            sink.original->sputn(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            sink.original->pubsync();
            return;
        }
        bool new_line = false;
        for (char ch : bytes) {
            if (ch == '\n') {
                push(std::move(sink.pending));
                sink.pending.clear();
                new_line = true;
            } else if (ch == '\t') {
                sink.pending += "    ";
            } else if (static_cast<unsigned char>(ch) >= 32 && ch != 127) {
                sink.pending.push_back(ch);
            }
        }
        if (new_line) draw();
    }

    const std::vector<TerminalLogRow>& log_rows(std::size_t width) {
        if (width == log_width && wrapped_generation == log_generation) return wrapped_log;
        log_width = width;
        wrapped_generation = log_generation;
        wrapped_log = wrap_terminal_log(lines, width);
        return wrapped_log;
    }

    TerminalCompletionContext completion_context() const {
        return {selected, target_names, runnable_targets, profiles, platforms, history};
    }

    std::string ghost() const {
        if (cursor != input.size()) return {};
        auto suggestions = terminal_completions(input, completion_context());
        if (suggestions.empty()) return {};
        return suggestions.front().substr(input.size());
    }

    TerminalTone progress_tone() const {
        if (stage_text.starts_with("Failed")) return TerminalTone::failure;
        if (stage_text.starts_with("Ready") || stage_text.starts_with("Settled") ||
            stage_text.starts_with("Reused")) return TerminalTone::success;
        return stage_text.empty() ? TerminalTone::subdued : TerminalTone::accent;
    }

    void draw() {
        if (!active) return;
        auto [columns, rows] = terminal.size();
        if (columns < 16 || rows < 6) return;
        // Leave the last column unused so a wrapped bottom-row command
        // cannot scroll the alternate screen.
        const auto width = static_cast<std::size_t>(columns - 1);
        const auto height = static_cast<std::size_t>(rows);
        // Layout the entire logical screen, then update only dirty terminal
        // rows. Editing a command should not redraw the log or status panes.
        std::vector<std::string> screen(height);
        const auto row = [&](std::size_t y, std::string text) {
            screen.at(y - 1) = std::move(text);
        };
        TerminalFrame layout(width, height);
        row(1, theme.top(layout, "Crucible / " + project, "TARGETS"));
        const auto body = height - 4;
        const auto left_width = layout.left - 2;
        const auto right_width = layout.split ? layout.right - 2 : left_width;
        std::string tabs = mode == Mode::workspace ? "[WORKSPACE] " : "Workspace ";
        tabs += mode == Mode::log ? " [LOG] " : " Log ";
        tabs += mode == Mode::help ? " [HELP]" : " Help";
        struct Line { std::string text; TerminalTone tone; std::string glyph; };
        std::vector<Line> side;
        const auto side_line = [&](std::string text, TerminalTone tone = TerminalTone::text) {
            side.push_back({std::move(text), tone, {}});
        };
        side_line(selected, TerminalTone::selected);
        side_line(profile + " / " + platform + (automatic ? " / build" : " / editor"), TerminalTone::subdued);
        side_line("");
        const auto tone = progress_tone();
        if (!stage_text.empty()) {
            side_line(operation + (total ? " " + std::to_string(complete) + "/" + std::to_string(total) : ""), tone);
            if (total && layout.split && layout.right > 4) {
                const auto bar_width = std::min<std::size_t>(right_width, 20);
                const auto filled = std::min(complete, total) * bar_width / total;
                side_line(repeat_glyph(utf8_text(u8"\u2501"), filled) +
                    repeat_glyph(utf8_text(u8"\u2500"), bar_width - filled), tone);
            }
            std::vector<std::string> stages;
            append_wrapped(stages, stage_text + " " + working_target,
                right_width);
            for (auto& stage : stages) side_line(std::move(stage), tone);
        } else side_line("Idle", TerminalTone::subdued);
        side_line(target_glyph("ready") + " built " + target_glyph("not built") + " none", TerminalTone::subdued);
        side_line(target_glyph("building") + " work " + target_glyph("failed") + " error", TerminalTone::subdued);
        const auto space_for_targets = body > side.size() ? body - side.size() : 0;
        auto target = targets.begin();
        if (auto active_target = targets.find(selected); active_target != targets.end() && space_for_targets) {
            const auto index = static_cast<std::size_t>(std::distance(targets.begin(), active_target));
            if (index >= space_for_targets) std::advance(target, index - (space_for_targets - 1));
        }
        for (std::size_t i = 0; i < space_for_targets && target != targets.end(); ++i, ++target) {
            const auto marker = target->first == selected ? "> " : "  ";
            side.push_back({marker + target->first, target_tone(target->second), target_glyph(target->second)});
        }

        std::vector<std::string> left{tabs};
        append_wrapped(left, left_width < 30 ? "F1 Help F2 Workspace F3 Log" :
            "Tab complete  Shift+Tab views  F1 Help  F2 Workspace  F3 Log  Copy log", left_width);
        if (!layout.split) {
            left.push_back(selected + " / " + profile + " / " + platform);
            if (!stage_text.empty()) append_wrapped(left, stage_text + " " + working_target, left_width);
        }
        const auto& log = log_rows(left_width);
        std::vector<std::string> wrapped_help;
        if (mode == Mode::help) for (const auto& line : help_lines) append_wrapped(wrapped_help, line, left_width);
        const auto content_size = mode == Mode::help ? wrapped_help.size() : log.size();
        const auto available = body > left.size() ? body - left.size() : 0;
        const auto max_scroll = content_size > available ? content_size - available : 0;
        scroll = std::min(scroll, max_scroll);
        std::size_t start{}, end = content_size;
        if (mode == Mode::help) start = scroll;
        else {
            end -= scroll;
            start = end > available ? end - available : 0;
        }
        for (std::size_t i = 0; i < body; ++i) {
            const auto index = i >= left.size() ? start + i - left.size() : end;
            std::string right;
            if (layout.split) {
                if (i < side.size() && !side[i].glyph.empty()) {
                    const auto& entry = side[i];
                    const auto selected_tone = entry.text.starts_with("> ") ? TerminalTone::selected : TerminalTone::text;
                    right = theme.paint(entry.glyph, entry.tone) + " " +
                        theme.paint(padded(entry.text, right_width - 2), selected_tone);
                } else right = i < side.size() ? theme.paint(padded(side[i].text, right_width), side[i].tone) :
                    std::string(right_width, ' ');
            }
            std::string first;
            const bool connection = mode != Mode::help && index < end && log[index].connect_left;
            if (mode != Mode::help && index < end) first = log[index].paint(theme, left_width);
            else {
                const auto value = i < left.size() ? std::string_view(left[i]) :
                    index < end ? std::string_view(wrapped_help[index]) : std::string_view{};
                const auto tone = i == 0 ? TerminalTone::accent : i == 1 ? TerminalTone::subdued : TerminalTone::text;
                first = theme.paint(padded(value, left_width), tone);
            }
            row(i + 2, theme.inset_panes(layout, first, right, connection));
        }
        row(height - 2, theme.border(layout.separator()));
        const auto offset = [&] {
            std::size_t start = 0;
            while (characters(std::string_view(input).substr(start, cursor - start)) + 6 >= width && start < cursor)
                start = next_character(input, start);
            return start;
        }();
        row(height - 1, theme.command(layout, std::string_view(input).substr(offset), ghost()));
        row(height, theme.border(layout.bottom()));
        std::ostringstream frame;
        const bool full = displayed_rows.size() != screen.size() || displayed_width != width;
        displayed_width = width;
        bool repaint = full;
        if (full) frame << "\x1b[?25l\x1b[2J";
        for (std::size_t i = 0; i < screen.size(); ++i) {
            if (!full && screen[i] == displayed_rows[i]) continue;
            if (!repaint) { frame << "\x1b[?25l"; repaint = true; }
            frame << "\x1b[" << i + 1 << ";1H\x1b[2K" << screen[i];
        }
        displayed_rows = std::move(screen);
        frame << "\x1b[" << height - 1 << ';' << (5 + characters(std::string_view(input).substr(offset, cursor - offset))) << 'H';
        if (repaint) frame << "\x1b[?25h";
        terminal.write(frame.str());
    }

    void choose(Mode value) { mode = value; scroll = 0; draw(); }

    void progress(std::string_view op, std::size_t finished, std::size_t count,
        std::string_view stage, std::string_view target) {
        operation = op;
        complete = finished;
        total = count;
        stage_text = stage;
        working_target = target;
        draw();
    }

    void copy(std::string_view what) {
        std::string text;
        if (what == "log") {
            for (const auto& line : lines) text += line + '\n';
        } else if (auto at = diagnostic_text.find(selected); at != diagnostic_text.end()) text = at->second;
        push(terminal.copy_text(text));
        draw();
    }

    bool read(std::string& command) {
        using K = TerminalKeyKind;
        for (;;) {
            const auto key = terminal.read_key();
            std::lock_guard lock(mutex);
            if (key.kind != K::tab && key.kind != K::resize && key.kind != K::ignored) completion.reset();
            switch (key.kind) {
            case K::eof: return false;
            case K::enter:
                command = input;
                if (!command.empty()) {
                    if (history.empty() || history.back() != command) history.push_back(command);
                    if (history.size() > 256) history.erase(history.begin());
                    push("> " + command);
                }
                history_index = history.size();
                input.clear(); cursor = 0;
                draw(); return true;
            case K::text: input.insert(cursor, key.text); cursor += key.text.size(); break;
            case K::backspace:
                if (cursor) { auto previous = previous_character(input, cursor); input.erase(previous, cursor - previous); cursor = previous; }
                break;
            case K::erase:
                if (cursor < input.size()) input.erase(cursor, next_character(input, cursor) - cursor);
                break;
            case K::erase_word: {
                const auto previous = previous_word(input, cursor);
                input.erase(previous, cursor - previous);
                cursor = previous;
                break;
            }
            case K::erase_next_word: input.erase(cursor, next_word(input, cursor) - cursor); break;
            case K::word_left: cursor = previous_word(input, cursor); break;
            case K::word_right: cursor = next_word(input, cursor); break;
            case K::left: cursor = previous_character(input, cursor); break;
            case K::right:
                if (cursor == input.size()) {
                    const auto suffix = ghost();
                    input += suffix;
                    cursor = input.size();
                } else cursor = next_character(input, cursor);
                break;
            case K::home: cursor = 0; break;
            case K::end: cursor = input.size(); break;
            case K::up:
                if (history_index > 0) input = history[--history_index];
                cursor = input.size(); break;
            case K::down:
                if (history_index < history.size()) ++history_index;
                input = history_index < history.size() ? history[history_index] : std::string{};
                cursor = input.size(); break;
            case K::page_up:
                if (mode == Mode::help) scroll = scroll > 5 ? scroll - 5 : 0;
                else scroll += 5;
                break;
            case K::page_down:
                if (mode == Mode::help) scroll += 5;
                else scroll = scroll > 5 ? scroll - 5 : 0;
                break;
            case K::tab: {
                const auto chosen = completion.accept(input, cursor, completion_context());
                if (!chosen.empty()) { input.assign(chosen); cursor = input.size(); }
                break;
            }
            case K::cycle_view:
                choose(mode == Mode::workspace ? Mode::log : mode == Mode::log ? Mode::help : Mode::workspace);
                break;
            case K::copy: copy(mode == Mode::log ? "log" : "diagnostics"); break;
            case K::help: choose(Mode::help); break;
            case K::workspace: choose(Mode::workspace); break;
            case K::log: choose(Mode::log); break;
            case K::escape: case K::interrupt: input.clear(); cursor = 0; break;
            default: break;
            }
            draw();
        }
    }
};

TerminalView::TerminalView(bool requested) : impl(std::make_unique<Impl>(requested)) {}
TerminalView::~TerminalView() = default;
bool TerminalView::enabled() const { return impl->enabled; }

void TerminalView::configure(std::string_view project, std::string_view selected, std::string_view profile,
    std::string_view platform, bool automatic, const std::vector<std::string>& targets,
    const std::vector<std::string>& runnable, const std::vector<std::string>& profiles,
    const std::vector<std::string>& platforms) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    if (impl->profile != profile || impl->platform != platform) {
        impl->targets.clear();
        impl->diagnostic_text.clear();
        impl->stage_text.clear();
        impl->working_target.clear();
        impl->complete = impl->total = 0;
    }
    impl->project = project; impl->selected = selected; impl->profile = profile;
    impl->platform = platform; impl->automatic = automatic;
    impl->target_names = targets;
    impl->runnable_targets = runnable;
    impl->profiles = profiles;
    impl->platforms = platforms;
    impl->completion.reset();
    for (const auto& target : targets) impl->targets.try_emplace(target, "not built");
    impl->draw();
}

void TerminalView::target_state(std::string_view target, std::string_view state) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    auto& previous = impl->targets[std::string(target)];
    if (previous == state) return;
    previous = state;
    impl->draw();
}

void TerminalView::status(std::string_view operation, std::size_t complete, std::size_t total,
    std::string_view stage, std::string_view target) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    impl->progress(operation, complete, total, stage, target);
}

void TerminalView::phase(std::string_view stage, std::string_view target) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    const auto operation = impl->operation;
    impl->progress(operation, impl->complete, impl->total, stage, target);
}

void TerminalView::diagnostics(std::string_view target, std::string_view text) {
    if (!enabled() || text.empty()) return;
    std::lock_guard lock(impl->mutex);
    if (auto old = impl->diagnostic_text.find(std::string(target)); old != impl->diagnostic_text.end() && old->second == text) return;
    impl->diagnostic_text.insert_or_assign(std::string(target), std::string(text));
}

bool TerminalView::copy(std::string_view what) {
    if (!enabled() || (what != "log" && what != "diagnostics")) return false;
    std::lock_guard lock(impl->mutex);
    impl->copy(what);
    return true;
}

bool TerminalView::set_mode(std::string_view name) {
    if (!enabled()) return false;
    std::lock_guard lock(impl->mutex);
    if (name == "workspace") impl->choose(Impl::Mode::workspace);
    else if (name == "log") impl->choose(Impl::Mode::log);
    else if (name == "help") impl->choose(Impl::Mode::help);
    else return false;
    return true;
}

bool TerminalView::read(std::string& command) {
    if (!enabled()) return static_cast<bool>(std::getline(std::cin, command));
    if (!impl->active) return static_cast<bool>(std::getline(std::cin, command));
    return impl->read(command);
}

void TerminalView::suspend() {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    impl->active = false;
    impl->terminal.leave();
}

void TerminalView::resume() {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    impl->active = impl->terminal.enter();
    impl->displayed_rows.clear();
    impl->draw();
}

} // namespace driver::daemon
