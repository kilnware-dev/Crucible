#include "driver/daemon/terminal/view.hpp"
#include "driver/daemon/terminal/input.hpp"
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

static std::size_t previous_character(std::string_view text, std::size_t offset) {
    if (!offset) return 0;
    do { --offset; } while (offset && (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80);
    return offset;
}

static std::size_t next_character(std::string_view text, std::size_t offset) {
    if (offset >= text.size()) return text.size();
    do { ++offset; } while (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80);
    return offset;
}

static std::size_t characters(std::string_view text) {
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(),
        [](unsigned char ch) { return (ch & 0xc0) != 0x80; }));
}

static std::string clipped(std::string_view text, std::size_t width) {
    std::size_t end = 0;
    for (std::size_t count = 0; end < text.size() && count < width; ++count)
        end = next_character(text, end);
    return std::string(text.substr(0, end));
}

static std::string padded(std::string_view text, std::size_t width) {
    auto result = clipped(text, width);
    result.append(width - std::min(width, characters(result)), ' ');
    return result;
}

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
    bool enabled{}, active{};
    std::mutex mutex;
    LogBuffer output, error, logging;
    std::deque<std::string> lines;
    std::vector<std::string> help_lines, history, displayed_rows, wrapped_log;
    std::size_t log_width{}, log_generation{}, wrapped_generation{}, displayed_width{};
    std::map<std::string, std::string> targets;
    std::string project, selected, profile, platform, progress_text, input;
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

    const std::vector<std::string>& log_rows(std::size_t width) {
        if (width == log_width && wrapped_generation == log_generation) return wrapped_log;
        log_width = width;
        wrapped_generation = log_generation;
        wrapped_log.clear();
        auto& result = wrapped_log;
        for (const auto& line : lines) {
            if (line.empty()) { result.emplace_back(); continue; }
            std::string_view rest(line);
            while (!rest.empty()) {
                auto part = clipped(rest, std::max<std::size_t>(width, 1));
                rest.remove_prefix(part.size());
                result.push_back(std::move(part));
            }
        }
        return result;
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
        const auto row = [&](std::size_t y, std::string_view text, std::string_view color = {}) {
            screen.at(y - 1) = std::string(color) + clipped(text, width) + "\x1b[0m";
        };
        row(1, " CRUCIBLE  /  " + project + "  |  " + selected + "  |  " + profile + " / " + platform +
            (automatic ? "  |  build" : "  |  editor"), "\x1b[1;36m");
        std::string tabs = mode == Mode::workspace ? " [WORKSPACE] " : "  Workspace  ";
        tabs += mode == Mode::log ? " [LOG] " : "  Log  ";
        tabs += mode == Mode::help ? " [HELP] " : "  Help  ";
        row(2, tabs, "\x1b[1m");
        row(3, progress_text.empty() ? " Idle" : progress_text, "\x1b[36m");
        const auto body = height - 5;
        if (mode == Mode::workspace && width >= 72) {
            const auto left_width = std::min<std::size_t>(36, width / 3);
            const auto& logs = log_rows(width - left_width - 3);
            scroll = std::min(scroll, logs.size() > body - 1 ? logs.size() - (body - 1) : 0);
            const auto log_end = logs.size() - scroll;
            const auto log_start = log_end > body - 1 ? log_end - (body - 1) : 0;
            row(4, padded(" TARGETS", left_width) + " | RECENT OUTPUT", "\x1b[1m");
            auto target = targets.begin();
            if (auto active_target = targets.find(selected); active_target != targets.end()) {
                const auto index = static_cast<std::size_t>(std::distance(targets.begin(), active_target));
                if (index >= body - 1) std::advance(target, index - (body - 2));
            }
            for (std::size_t i = 0; i < body - 1; ++i) {
                std::string entry;
                if (target != targets.end()) {
                    entry = (target->first == selected ? "> " : "  ") + target->first + "  " + target->second;
                    ++target;
                }
                std::string log_line;
                if (log_start + i < log_end) log_line = logs[log_start + i];
                row(5 + i, padded(entry, left_width) + " | " + log_line);
            }
        } else if (mode == Mode::workspace) {
            auto target = targets.begin();
            for (std::size_t i = 0; i < body; ++i) {
                std::string entry;
                if (target != targets.end()) {
                    entry = (target->first == selected ? "> " : "  ") + target->first + "  " + target->second;
                    ++target;
                }
                row(4 + i, entry);
            }
        } else {
            const auto& content = mode == Mode::help ? help_lines : log_rows(width);
            std::size_t start{}, end = content.size();
            const auto max_scroll = content.size() > body ? content.size() - body : 0;
            scroll = std::min(scroll, max_scroll);
            if (mode == Mode::help) start = scroll;
            else {
                end -= scroll;
                start = end > body ? end - body : 0;
            }
            for (std::size_t i = 0; i < body; ++i)
                row(4 + i, start + i < end ? std::string_view(content[start + i]) : std::string_view{});
        }
        row(height - 1, " Tab views  F1 help  F2 workspace  F3 log  PgUp/PgDn scroll  Enter command", "\x1b[90m");
        const auto offset = [&] {
            std::size_t start = 0;
            while (characters(std::string_view(input).substr(start, cursor - start)) + 4 >= width && start < cursor)
                start = next_character(input, start);
            return start;
        }();
        row(height, " > " + input.substr(offset), "\x1b[1m");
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
        frame << "\x1b[" << height << ';' << (4 + characters(std::string_view(input).substr(offset, cursor - offset))) << 'H';
        if (repaint) frame << "\x1b[?25h";
        terminal.write(frame.str());
    }

    void choose(Mode value) { mode = value; scroll = 0; draw(); }

    void progress(std::string_view op, std::size_t finished, std::size_t count,
        std::string_view stage, std::string_view target) {
        operation = op;
        complete = finished;
        total = count;
        std::ostringstream text;
        write_progress(text, op, finished, count, stage, target);
        progress_text = text.str();
        if (!progress_text.empty() && progress_text.back() == '\n') progress_text.pop_back();
        draw();
    }

    bool read(std::string& command) {
        using K = TerminalKeyKind;
        for (;;) {
            const auto key = terminal.read_key();
            std::lock_guard lock(mutex);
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
            case K::left: cursor = previous_character(input, cursor); break;
            case K::right: cursor = next_character(input, cursor); break;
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
            case K::tab: choose(mode == Mode::workspace ? Mode::log : mode == Mode::log ? Mode::help : Mode::workspace); break;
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
    std::string_view platform, bool automatic, const std::vector<std::string>& targets) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    if (impl->profile != profile || impl->platform != platform) {
        impl->targets.clear();
        impl->progress_text.clear();
    }
    impl->project = project; impl->selected = selected; impl->profile = profile;
    impl->platform = platform; impl->automatic = automatic;
    for (const auto& target : targets) impl->targets.try_emplace(target, "idle");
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
