#include "driver/daemon/terminal/view.hpp"
#include "driver/daemon/terminal/input.hpp"
#include "driver/daemon/terminal/frame.hpp"
#include "driver/daemon/terminal/workspace.hpp"
#include "driver/daemon/terminal/completion.hpp"
#include "driver/daemon/terminal/theme.hpp"
#include "driver/daemon/terminal/log.hpp"
#include "driver/daemon/terminal/selection.hpp"
#include "driver/daemon/shell_help.hpp"
#include "driver/daemon/shell_progress.hpp"

#include <algorithm>
#include <deque>
#include <condition_variable>
#include <thread>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <streambuf>

namespace driver::daemon {

struct TerminalView::Impl {
    enum class Mode { workspace, help };
    enum class Focus { input, log, diagnostics, help };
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
    std::size_t diagnostic_start{}, diagnostic_max{}, diagnostic_page{1};
    std::string displayed_diagnostic_target;
    bool split_view{};
    std::map<std::string, std::string> targets, diagnostic_text;
    struct Duration { std::string operation; std::chrono::milliseconds elapsed; };
    std::map<std::string, Duration> durations;
    std::string last_duration_target, last_diagnostic_target;
    std::optional<TerminalTestProgress> test_progress;
    std::chrono::steady_clock::time_point test_updated_at{};
    std::condition_variable_any animation_wake;
    std::jthread animation;
    std::vector<std::string> target_names, runnable_targets, profiles, platforms;
    std::string project, selected, profile, platform, stage_text, working_target, input;
    std::string operation{"workspace"};
    std::size_t complete{}, total{}, cursor{}, history_index{};
    bool automatic{};
    Mode mode{Mode::workspace};
    Focus focus{Focus::input};
    TerminalSelection selection;
    std::string selection_key, selection_caption, copy_notice;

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
        animation = std::jthread([this](std::stop_token stop) {
            std::unique_lock lock(mutex);
            const auto running = [&] { return active && test_progress && !test_progress->finished; };
            while (!stop.stop_requested()) {
                animation_wake.wait(lock, stop, running);
                if (stop.stop_requested()) break;
                animation_wake.wait_for(lock, stop, std::chrono::milliseconds(100), [&] { return !running(); });
                if (!stop.stop_requested() && running()) draw();
            }
        });
    }

    ~Impl() {
        if (!enabled) return;
        animation.request_stop();
        animation_wake.notify_all();
        if (animation.joinable()) animation.join();
        std::cout.rdbuf(output.original);
        std::cerr.rdbuf(error.original);
        std::clog.rdbuf(logging.original);
        terminal.leave();
    }

    void push(std::string row) {
        lines.push_back(std::move(row));
        ++log_generation;
        if (lines.size() > 4000) lines.pop_front();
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
        if (new_line && !(test_progress && !test_progress->finished)) draw();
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
        if (stage_text.starts_with("Failed") || stage_text.starts_with("Tests failed")) return TerminalTone::failure;
        if (stage_text.starts_with("Ready") || stage_text.starts_with("Settled") ||
            stage_text.starts_with("Reused") || stage_text.starts_with("Tests passed") ||
            stage_text.starts_with("Analysis complete")) return TerminalTone::success;
        return stage_text.empty() ? TerminalTone::subdued : TerminalTone::accent;
    }

    std::string diagnostic_target() const {
        if (const auto current = diagnostic_text.find(selected); current != diagnostic_text.end()) return current->first;
        if (const auto latest = diagnostic_text.find(last_diagnostic_target); latest != diagnostic_text.end()) return latest->first;
        return diagnostic_text.empty() ? std::string{} : diagnostic_text.begin()->first;
    }

    // Keep diagnostic source text separate from the log: wrapping or clipping
    // the small inspection panel cannot change the verbatim clipboard value.
    std::deque<std::string> diagnostic_lines(const std::string& name) const {
        std::deque<std::string> result;
        auto at = diagnostic_text.find(name);
        if (at == diagnostic_text.end()) return result;
        std::string line;
        for (const char ch : at->second) {
            if (ch == '\n') { result.push_back(std::move(line)); line.clear(); }
            else if (ch == '\t') line += "    ";
            else if (static_cast<unsigned char>(ch) >= 32 && ch != 127) line.push_back(ch);
        }
        if (!line.empty()) result.push_back(std::move(line));
        // Output accompanying a compiler diagnostic can include ordinary
        // status prose. Start with the first actual diagnostic header.
        if (std::any_of(result.begin(), result.end(), [](const auto& text) { return tree_gutter(text).has_value(); })) return result;
        const auto first = std::find_if(result.begin(), result.end(), [](const auto& text) {
            const auto tone = output_tone(text);
            return tone == TerminalTone::failure || tone == TerminalTone::warning;
        });
        if (first != result.end()) result.erase(result.begin(), first);
        return result;
    }

    std::string last_duration() const {
        auto duration = durations.find(last_duration_target);
        if (duration == durations.end()) duration = durations.find(selected);
        if (duration == durations.end()) duration = durations.find(working_target);
        if (duration == durations.end()) return {};
        auto title = duration->second.operation;
        if (!title.empty() && title.front() >= 'a' && title.front() <= 'z') title.front() -= 'a' - 'A';
        return title + " " + terminal_duration(duration->second.elapsed) +
            (duration->first == selected ? std::string{} : " / " + duration->first);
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
        TerminalWorkspaceLayout geometry(width, height, targets.size(), mode != Mode::help);
        const auto& layout = geometry.frame;
        split_view = layout.split;
        if (!split_view && focus == Focus::diagnostics) { focus = Focus::log; selection.reset(); }
        const auto target_heading = "TARGETS " + std::to_string(targets.size()) +
            (geometry.target_rows < targets.size() ? " (" + std::to_string(geometry.target_rows) + " shown)" : "");
        row(1, theme.top(layout, "Crucible / " + project, target_heading));
        const auto body = geometry.body;
        const auto left_width = layout.left - 2;
        const auto right_width = layout.split ? layout.right - 2 : left_width;
        const auto tabs = terminal_tabs(mode == Mode::help);
        std::optional<std::pair<std::size_t,std::size_t>> selection_cursor;
        const auto selection_needs_snapshot = [&](std::string_view key,std::size_t cells) {
            return !selection.initialized || selection.width != cells || selection_key != key;
        };
        const auto selection_snapshot = [&](std::vector<TerminalSelection::Row> rows, std::string key,
                std::size_t cells, std::size_t start, std::size_t page) {
            selection_key=std::move(key);
            selection.begin(std::move(rows),cells,start,page);
            copy_notice.clear();
        };

        // A background build cannot replace the progress of a running test
        // process or a completed test verdict. An explicit operation duration,
        // new test run, or different selected target clears the old summary.
        const bool showing_tests = test_progress.has_value();
        const auto current_complete = showing_tests ? test_progress->completed : complete;
        const auto current_total = showing_tests ? test_progress->total : total;
        const bool known = showing_tests ? test_progress->totals_known : current_total != 0;
        auto tone = progress_tone();
        std::string heading = operation;
        std::string stage = stage_text.empty() ? "Idle" : stage_text + (working_target.empty() ? "" : " " + working_target);
        std::string counters, elapsed = last_duration();
        if (showing_tests) {
            const auto& tests = *test_progress;
            heading = "Tests " + tests.target;
            if (!tests.finished) tone = TerminalTone::working;
            else if (tests.successful == false || tests.failed || tests.blocked || (known && tests.completed < tests.total) || (!tests.successful && stage_text.starts_with("Tests failed")))
                tone = TerminalTone::failure;
            else if (tests.successful == true || known || stage_text.starts_with("Tests passed")) tone = TerminalTone::success;
            else tone = TerminalTone::subdued;
            stage = tests.finished ? (tone == TerminalTone::failure ? "Tests failed" : tone == TerminalTone::success ? "Tests passed" : "Tests complete") :
                tests.current.empty() ? "Running tests" : tests.current;
            counters = "P " + std::to_string(tests.passed) + " F " + std::to_string(tests.failed) + " R " + std::to_string(tests.reused);
            if (tests.blocked) counters += " B " + std::to_string(tests.blocked);
            if (known) counters += " Left " + std::to_string(tests.total - std::min(tests.completed, tests.total));
            const auto live_elapsed = tests.elapsed + (tests.finished ? std::chrono::milliseconds{} :
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - test_updated_at));
            const auto last = tests.last.count() == 0 ?
                (tests.passed || tests.failed ? std::string("<1ms") : utf8_text(u8"\u2014")) : terminal_duration(tests.last);
            elapsed = "Elapsed " + terminal_duration(live_elapsed) + " / Last " + last;
            if (characters(elapsed) > right_width) elapsed = terminal_duration(live_elapsed) + " / last " + last;
            if (characters(counters) > right_width) {
                counters = "P" + std::to_string(tests.passed) + " F" + std::to_string(tests.failed) + " R" + std::to_string(tests.reused);
                if (tests.blocked) counters += " B" + std::to_string(tests.blocked);
                if (known) counters += " L" + std::to_string(tests.total - std::min(tests.completed, tests.total));
            }
        } else if (heading.empty()) heading = "workspace";
        if (!heading.empty() && heading.front() >= 'a' && heading.front() <= 'z') heading.front() -= 'a' - 'A';
        // Keep counts at the start of the row so long target names do not
        // consume the only visible progress numbers.
        if (known) heading = std::to_string(current_complete) + "/" + std::to_string(current_total) + " " + heading;
        const auto bar_width = std::min<std::size_t>(right_width, 28);
        const auto filled = known && current_total ? static_cast<std::size_t>(
            static_cast<long double>(std::min(current_complete, current_total)) * bar_width / current_total) : 0;
        const std::string bar = repeat_glyph(utf8_text(u8"\u2501"), filled) +
            repeat_glyph(utf8_text(u8"\u2500"), bar_width - filled);
        const auto profile_text = profile + " / " + platform + (automatic ? " / build" : " / editor");

        std::vector<std::string> right(body, std::string(right_width, ' '));
        std::vector<bool> right_connect(body);
        std::optional<std::size_t> right_gutter, left_gutter;
        const auto put_right = [&](std::size_t at, std::string_view text, TerminalTone style = TerminalTone::text) {
            if (at < right.size()) right[at] = theme.paint(padded(terminal_ellipsis(text, right_width), right_width), style);
        };
        std::string diagnostic_heading;
        if (layout.split) {
            put_right(TerminalWorkspaceLayout::profile_row, profile_text, TerminalTone::subdued);
            put_right(geometry.operation_row, heading, tone);
            put_right(geometry.bar_row, bar, tone);
            // Exactly three reserved rows under the bar, even when idle.
            put_right(geometry.detail_begin, stage, tone);
            put_right(geometry.detail_begin + 1, counters, TerminalTone::text);
            put_right(geometry.detail_begin + 2, elapsed, TerminalTone::subdued);
            auto target = targets.begin();
            const auto active_target = targets.find(selected);
            for (std::size_t i = 0; i < geometry.target_rows; ++i) {
                // Leave the selected target as the last item in the compact
                // list, directly above its diagnostic panel.
                if (i + 1 == geometry.target_rows && active_target != targets.end()) target = active_target;
                else if (target == active_target) ++target;
                if (target == targets.end()) break;
                const auto marker = target->first == selected ? "> " : "  ";
                const auto selected_tone = target->first == selected ? TerminalTone::selected : TerminalTone::text;
                const auto label = terminal_ellipsis(marker + target->first, right_width - 2);
                right[geometry.targets_begin + i] = theme.paint(target_glyph(target->second), target_tone(target->second)) + " " +
                    theme.paint(padded(label, right_width - 2), selected_tone);
                ++target;
            }
            const auto name = diagnostic_target();
            diagnostic_heading = "Diagnostics" + (name.empty() ? std::string{} : " / " + name);
            auto diagnostic_rows = wrap_terminal_log(diagnostic_lines(name), right_width);
            if (displayed_diagnostic_target != name) diagnostic_start = 0;
            displayed_diagnostic_target = name;
            diagnostic_page = geometry.diagnostics_rows;
            diagnostic_max = diagnostic_rows.size() > diagnostic_page ? diagnostic_rows.size() - diagnostic_page : 0;
            diagnostic_start = std::min(diagnostic_start, diagnostic_max);
            if (diagnostic_max) diagnostic_heading += " " + std::to_string(diagnostic_start + 1) + "/" +
                std::to_string(diagnostic_rows.size());
            if (focus == Focus::diagnostics) {
                if (selection_needs_snapshot("diagnostics",right_width)) {
                    std::vector<TerminalSelection::Row> snapshot;
                    for (const auto& item : diagnostic_rows) snapshot.push_back({item.plain(),item.tone});
                    selection_caption=name;
                    selection_snapshot(std::move(snapshot), "diagnostics", right_width, diagnostic_start, diagnostic_page);
                } else selection.resize_page(diagnostic_page);
                diagnostic_heading="Diagnostics"+(selection_caption.empty()?std::string{}:" / "+selection_caption);
                if (selection.maximum()) diagnostic_heading+=" "+std::to_string(selection.start+1)+"/"+std::to_string(selection.rows.size());
                if (selection.rows.empty()) put_right(geometry.diagnostics_begin,"No diagnostics",TerminalTone::subdued);
                else {
                    for (std::size_t i=0; i<diagnostic_page; ++i) {
                        const auto index=selection.start+i, at=geometry.diagnostics_begin+i;
                        right[at]=selection.paint(index,theme);
                        if (at+1==body && index<selection.rows.size())
                            if (auto gutter=diagnostic_gutter(selection.rows[index].text))
                                right_gutter=characters(gutter->number)-2;
                    }
                    selection_cursor=std::pair{geometry.diagnostics_begin+2+selection.cursor.row-selection.start,
                        layout.left+4+std::min(right_width-1,selection.column())};
                }
            } else if (diagnostic_rows.empty()) put_right(geometry.diagnostics_begin, "No diagnostics", TerminalTone::subdued);
            else {
                const auto count = std::min(diagnostic_rows.size() - diagnostic_start, diagnostic_page);
                for (std::size_t i = 0; i < count; ++i) {
                    const auto at = geometry.diagnostics_begin + i;
                    auto& item = diagnostic_rows[diagnostic_start + i];
                    right[at] = item.paint(theme, right_width);
                    right_connect[at] = item.connect_left;
                    if (at + 1 == body) right_gutter = item.diagnostic_column();
                }
            }
        }

        std::vector<std::string> left;
        std::vector<TerminalTone> left_tones;
        const auto left_line = [&](std::string text, TerminalTone style) {
            left.push_back(terminal_ellipsis(text, left_width));
            left_tones.push_back(style);
        };
        if (mode == Mode::help || layout.split) {
            if (body>1) left_line(tabs, TerminalTone::accent);
            if (body>2) left_line(mode == Mode::help ? "F2 Workspace  F3 Select  Shift+arrows select" :
                "Tab complete  F1 Help  F2 Input  F3 Select", TerminalTone::subdued);
            if (body > left.size()+1) left_line("",TerminalTone::text);
        } else {
            // A narrow viewport keeps a compact, dimension-dependent header;
            // the complete scrolling log remains available in the same view.
            const auto slots = geometry.compact_status_rows;
            if (slots >= 5) left_line(tabs, TerminalTone::accent);
            if (slots >= 4) left_line(selected + " / " + profile + " / " + platform, TerminalTone::subdued);
            if (slots >= 3) left_line(heading + " " + repeat_glyph(utf8_text(u8"\u2501"), std::min<std::size_t>(filled, 8)), tone);
            if (slots >= 2) left_line(stage + (counters.empty() ? "" : " / " + counters), tone);
            if (slots >= 1) left_line(elapsed.empty() ? heading + " / " + stage : elapsed, elapsed.empty() ? tone : TerminalTone::subdued);
            if (body > left.size()+1) left_line("",TerminalTone::text);
        }
        const auto& log = log_rows(left_width);
        std::vector<std::string> wrapped_help;
        if (mode == Mode::help) for (const auto& line : help_lines) append_wrapped(wrapped_help, line, left_width);
        const auto content_size = mode == Mode::help ? wrapped_help.size() : log.size();
        const auto available = body > left.size() ? body - left.size() : 0;
        const auto maximum=content_size>available?content_size-available:0;
        const auto start=mode==Mode::help?std::size_t{}:maximum;
        const auto end=std::min(content_size,start+available);
        const bool selecting_left = focus == Focus::log || focus == Focus::help;
        if (selecting_left) {
            const auto key=mode==Mode::help?"help":"log";
            if (selection_needs_snapshot(key,left_width)) {
                std::vector<TerminalSelection::Row> snapshot;
                if (mode == Mode::help) for (const auto& item : wrapped_help) snapshot.push_back({item,TerminalTone::text});
                else for (const auto& item : log) snapshot.push_back({item.plain(),item.tone});
                selection_snapshot(std::move(snapshot),key,left_width,start,available);
            } else selection.resize_page(available);
            if (available && !selection.rows.empty()) selection_cursor = std::pair{2+left.size()+selection.cursor.row-selection.start,
                3+std::min(left_width-1,selection.column())};
        }
        for (std::size_t i = 0; i < body; ++i) {
            const auto index = i >= left.size() ? start + i - left.size() : end;
            std::string first;
            const bool selection_content = selecting_left && i >= left.size();
            const auto selection_index = selection_content ? selection.start+i-left.size() : 0;
            const bool connection = selection_content ? selection_index<selection.rows.size() &&
                diagnostic_rule(selection.rows[selection_index].text) : mode != Mode::help && index < end && log[index].connect_left;
            if (selection_content) {
                first=selection.paint(selection_index,theme);
                if (i+1==body && selection_index<selection.rows.size())
                    if (auto gutter=diagnostic_gutter(selection.rows[selection_index].text))
                        left_gutter=characters(gutter->number)-2;
            } else if (mode != Mode::help && index < end) {
                first = log[index].paint(theme, left_width);
                if (i + 1 == body) left_gutter = log[index].diagnostic_column();
            }
            else {
                const auto value = i < left.size() ? std::string_view(left[i]) :
                    index < end ? std::string_view(wrapped_help[index]) : std::string_view{};
                const auto style = i < left_tones.size() ? left_tones[i] : TerminalTone::text;
                first = theme.paint(padded(value, left_width), style);
            }
            if (layout.split && i == geometry.diagnostics_heading)
                row(i + 2, theme.right_divider(layout, first, diagnostic_heading, connection));
            else row(i + 2, theme.inset_panes(layout, first, layout.split ? right[i] : std::string{}, connection,
                layout.split && right_connect[i]));
        }
        row(height - 2, theme.border(layout.separator(left_gutter, right_gutter)));
        const auto offset = [&] {
            std::size_t start = 0;
            while (characters(std::string_view(input).substr(start, cursor - start)) + 6 >= width && start < cursor)
                start = next_character(input, start);
            return start;
        }();
        if (focus == Focus::input) row(height - 1, theme.command(layout, std::string_view(input).substr(offset), ghost()));
        else {
            const auto focused = focus == Focus::log ? "LOG" : focus == Focus::diagnostics ? "DIAGNOSTICS" : "HELP";
            const auto hint = std::string("[") + focused + utf8_text(u8" SELECT] \u2190\u2191\u2192\u2193 Shift+arrows select") +
                (layout.split && focus != Focus::help ? "  Tab pane" : "") + "  Ctrl+C copy  Esc/F2 input";
            const auto label = copy_notice.empty() ? hint : copy_notice + "  |  " + hint;
            row(height - 1, theme.inset_panes(TerminalFrame(width, 6), theme.paint(padded(label, width - 4), TerminalTone::accent), {}));
        }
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
        if (focus == Focus::input) {
            frame << "\x1b[" << height - 1 << ';' << (5 + characters(std::string_view(input).substr(offset, cursor - offset))) << 'H';
            if (repaint) frame << "\x1b[?25h";
        } else if (selection_cursor) {
            frame << "\x1b[" << selection_cursor->first << ';' << selection_cursor->second << "H\x1b[?25h";
        } else frame << "\x1b[?25l";
        terminal.write(frame.str());
    }

    void choose(Mode value, Focus next = Focus::input) {
        mode = value;
        focus = next;
        selection.reset(); selection_key.clear(); selection_caption.clear(); copy_notice.clear();
        // Help always starts at its first row. The workspace follows live
        // output until a keyboard selection snapshot is entered again.
        draw();
    }

    void navigate(TerminalKeyKind key, bool extend = false) {
        copy_notice.clear();
        selection.move(key,extend);
        draw();
    }

    void copy_selection() {
        copy_notice=terminal.copy_text(selection.copy());
        draw();
    }

    void progress(std::string_view op, std::size_t finished, std::size_t count,
        std::string_view stage, std::string_view target) {
        if (op == "test" && stage == "Running tests") test_progress.reset();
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
        } else if (auto at = diagnostic_text.find(diagnostic_target()); at != diagnostic_text.end()) text = at->second;
        push(terminal.copy_text(text));
        draw();
    }

    bool read(std::string& command) {
        using K = TerminalKeyKind;
        for (;;) {
            const auto key = terminal.read_key();
            std::lock_guard lock(mutex);
            if (key.kind != K::tab && key.kind != K::resize && key.kind != K::ignored) completion.reset();
            if (focus != Focus::input) {
                switch (key.kind) {
                case K::eof: return false;
                case K::escape: case K::workspace: choose(Mode::workspace); break;
                case K::help: choose(Mode::help, Focus::help); break;
                case K::log: choose(mode, mode == Mode::help ? Focus::help : Focus::log); break;
                case K::tab:
                    if (split_view && focus != Focus::help)
                        choose(Mode::workspace,focus == Focus::log ? Focus::diagnostics : Focus::log);
                    break;
                case K::cycle_view:
                    if (mode == Mode::help) choose(Mode::workspace);
                    else choose(Mode::help,Focus::help);
                    break;
                case K::copy: case K::interrupt: copy_selection(); break;
                case K::left: case K::right: case K::word_left: case K::word_right:
                case K::up: case K::down: case K::page_up: case K::page_down: case K::home: case K::end:
                    draw(); navigate(key.kind,key.extend_selection); break;
                case K::resize: draw(); break;
                default: break;
                }
                continue;
            }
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
            case K::page_up: case K::page_down:
                choose(mode, mode == Mode::help ? Focus::help : Focus::log);
                navigate(key.kind,key.extend_selection);
                break;
            case K::tab: {
                const auto chosen = completion.accept(input, cursor, completion_context());
                if (!chosen.empty()) { input.assign(chosen); cursor = input.size(); }
                break;
            }
            case K::cycle_view:
                if (mode == Mode::workspace) choose(Mode::help, Focus::help);
                else choose(Mode::workspace);
                break;
            case K::copy: copy("diagnostics"); break;
            case K::help: choose(Mode::help, Focus::help); break;
            case K::workspace: choose(Mode::workspace); break;
            case K::log: choose(mode, mode == Mode::help ? Focus::help : Focus::log); break;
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
        impl->last_diagnostic_target.clear();
        impl->durations.clear();
        impl->last_duration_target.clear();
        impl->test_progress.reset();
        impl->stage_text.clear();
        impl->working_target.clear();
        impl->complete = impl->total = 0;
    }
    if (impl->selected != selected) {
        impl->diagnostic_start = 0;
        if (impl->test_progress && impl->test_progress->finished) impl->test_progress.reset();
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

void TerminalView::test_status(const TerminalTestProgress& progress) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    const bool immediate = !impl->test_progress || impl->test_progress->finished || progress.finished;
    impl->test_progress = progress;
    impl->test_updated_at = std::chrono::steady_clock::now();
    impl->animation_wake.notify_all();
    if (immediate) impl->draw();
}

void TerminalView::clear_completed_test_status() {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    if (!impl->test_progress || !impl->test_progress->finished) return;
    impl->test_progress.reset();
    impl->draw();
}

void TerminalView::operation_duration(std::string_view operation, std::string_view target, std::chrono::milliseconds elapsed) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    if (impl->test_progress && impl->test_progress->finished) impl->test_progress.reset();
    impl->last_duration_target = target;
    impl->durations.insert_or_assign(std::string(target), Impl::Duration{std::string(operation), elapsed});
    impl->draw();
}

void TerminalView::check_duration(std::string_view target, std::chrono::milliseconds elapsed) {
    operation_duration("check", target, elapsed);
}

void TerminalView::diagnostics(std::string_view target, std::string_view text) {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    const std::string key(target);
    if (text.empty()) {
        if (!impl->diagnostic_text.erase(key)) return;
        if (impl->last_diagnostic_target == key) impl->last_diagnostic_target.clear();
    } else {
        if (auto old = impl->diagnostic_text.find(key); old != impl->diagnostic_text.end() && old->second == text) return;
        impl->diagnostic_text.insert_or_assign(key, std::string(text));
        impl->last_diagnostic_target = key;
    }
    impl->draw();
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
    else if (name == "log") impl->choose(Impl::Mode::workspace,Impl::Focus::log);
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
    impl->animation_wake.notify_all();
    impl->terminal.leave();
}

void TerminalView::resume() {
    if (!enabled()) return;
    std::lock_guard lock(impl->mutex);
    impl->active = impl->terminal.enter();
    impl->animation_wake.notify_all();
    impl->displayed_rows.clear();
    impl->draw();
}

} // namespace driver::daemon
