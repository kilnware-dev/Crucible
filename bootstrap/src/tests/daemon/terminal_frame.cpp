#include "driver/daemon/terminal/completion.hpp"
#include "driver/daemon/terminal/theme.hpp"
#include "driver/daemon/terminal/frame.hpp"
#include "driver/daemon/terminal/log.hpp"
#include "driver/daemon/terminal/workspace.hpp"
#include "driver/daemon/terminal/selection.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("Terminal panes share exact border cells at every supported size") {
    using namespace driver::daemon;
    const auto joint_top = utf8_text(u8"\u252c");
    const auto joint_bottom = utf8_text(u8"\u2534");
    const auto vertical = utf8_text(u8"\u2502");
    const auto corner = utf8_text(u8"\u256f");
    for (std::size_t width : {16, 41, 42, 76, 109, 160}) {
        TerminalFrame frame(width, 24);
        auto top = frame.top("Crucible / Workspace", "TARGETS");
        auto pane = frame.pane("A long source line for clipping", "rt_vulkan ready");
        auto separator = frame.separator();
        auto command = frame.command(utf8_text(u8"\u754c") + std::string(200, 'x'));
        auto bottom = frame.bottom();
        for (const auto& line : {top, pane, separator, command, bottom})
            REQUIRE(characters(line) == width);
        REQUIRE(bottom.ends_with(corner));
        if (frame.split) {
            REQUIRE(characters(std::string_view(top).substr(0, top.find(joint_top))) == frame.left + 1);
            REQUIRE(characters(std::string_view(separator).substr(0, separator.find(joint_bottom))) == frame.left + 1);
            const auto inner = pane.find(vertical, vertical.size());
            REQUIRE(characters(std::string_view(pane).substr(0, inner)) == frame.left + 1);
        } else {
            REQUIRE(top.find(joint_top) == std::string::npos);
            REQUIRE(separator.find(joint_bottom) == std::string::npos);
        }
    }
}

TEST_CASE("Terminal word editing and wrapped diagnostic gutters preserve columns") {
    using namespace driver::daemon;
    const std::string command = "build 01_triangle";
    REQUIRE(previous_word(command, command.size()) == 6);
    REQUIRE(previous_word(command, 6) == 0);
    REQUIRE(next_word(command, 0) == 6);
    REQUIRE(next_word(command, 6) == command.size());
    const auto bar = utf8_text(u8"\u2502");
    const auto mark = utf8_text(u8"\u203e");
    std::deque<std::string> input{" 1  " + bar + " abcdefghijk", "    " + bar + "        " + mark + mark};
    const auto output = wrap_terminal_log(input, 12);
    REQUIRE(output.size() == 3);
    REQUIRE(output[0].plain() == " 1  " + bar + " abcdef");
    REQUIRE(output[1].plain() == "    " + bar + " ghijk");
    REQUIRE(output[2].plain() == "    " + bar + "  " + mark + mark);
    for (const auto& row : output) REQUIRE(characters(row.plain()) <= 12);
}

TEST_CASE("Terminal completion uses command metadata, workspace names and history") {
    using namespace driver::daemon;
    const std::vector<std::string> targets{"lib", "app", "another"};
    const std::vector<std::string> runnable{"app", "another"};
    const std::vector<std::string> profiles{"debug", "release"};
    const std::vector<std::string> platforms{"host", "linux"};
    const std::vector<std::string> history{"check lib", "check another"};
    const TerminalCompletionContext context{"app", targets, runnable, profiles, platforms, history};
    REQUIRE(terminal_completions("", context).empty());
    REQUIRE(terminal_completions("bui", context) == std::vector<std::string>{"build "});
    REQUIRE(terminal_completions("build ", context).front() == "build app");
    const auto runs = terminal_completions("run ", context);
    REQUIRE(std::find(runs.begin(), runs.end(), "run lib") == runs.end());
    REQUIRE(runs.front() == "run app");
    REQUIRE(terminal_completions("check ", context).front() == "check another");
    REQUIRE(terminal_completions("profile re", context) == std::vector<std::string>{"profile release"});
    REQUIRE(terminal_completions("platform li", context).front() == "platform linux");
    REQUIRE(terminal_completions("trust fr", context).empty());
    TerminalCompletionCycle cycle;
    REQUIRE(cycle.accept("bui", 3, context) == "build ");
    REQUIRE(cycle.accept("build ", 6, context) == "build app");
    REQUIRE(cycle.accept("build app", 9, context) == "build lib");
    REQUIRE(cycle.accept("build lib", 2, context).empty());
}

TEST_CASE("Terminal theme separates pane colors and preserves uncolored frame geometry") {
    using namespace driver::daemon;
    const TerminalFrame frame(76, 24);
    const TerminalTheme monochrome{false}, palette{true};
    REQUIRE(monochrome.top(frame, "Workspace", "Targets") == frame.top("Workspace", "Targets"));
    REQUIRE(monochrome.pane(frame, "Error", TerminalTone::failure, "Ready", TerminalTone::success)
        == frame.pane("Error", "Ready"));
    REQUIRE(monochrome.command(frame, "bui", "ld ") == frame.command("build "));
    const auto row = palette.pane(frame, "Error", TerminalTone::failure, "Ready", TerminalTone::success);
    REQUIRE(row.find("\x1b[31mError") != std::string::npos);
    REQUIRE(row.find("\x1b[32mReady") != std::string::npos);
    REQUIRE(palette.command(frame, "bui", "ld ").find("\x1b[2;90mld \x1b[0m") != std::string::npos);
    REQUIRE(target_tone("ready") == TerminalTone::success);
    REQUIRE(target_tone("failed") == TerminalTone::failure);
    REQUIRE(target_tone("not built") == TerminalTone::warning);
    REQUIRE(target_tone("building") == TerminalTone::working);
    REQUIRE(target_glyph("ready") != target_glyph("not built"));
    REQUIRE(target_glyph("building") != target_glyph("failed"));
    REQUIRE(output_tone("error CAT1006: missing symbol") == TerminalTone::failure);
}

TEST_CASE("Diagnostic severity follows every wrapped message and marker, never the source or border") {
    using namespace driver::daemon;
    const auto bar = utf8_text(u8"\u2502");
    const auto mark = utf8_text(u8"\u203e");
    const std::deque<std::string> input{"source.cb(1,1): warning CAT1234: a very long warning message",
        "", " 1  " + bar + " error CAT1006 is a string in source",
        "    " + bar + " " + repeat_glyph(mark, 28),
        "────╯", "error CAT1006: a long unresolved name", "next unrelated output"};
    const TerminalTheme palette{true}, monochrome{false};
    for (const auto width : {12, 24, 76}) {
        auto rows = wrap_terminal_log(input, width);
        bool seen_warning = false, seen_source = false, seen_marker = false, seen_error = false;
        for (const auto& row : rows) {
            const auto styled = row.paint(palette, width);
            REQUIRE(row.paint(monochrome, width) == padded(row.plain(), width));
            if (row.tone == TerminalTone::warning && row.gutter.empty()) seen_warning = true;
            if (row.tone == TerminalTone::warning && !row.gutter.empty()) {
                seen_marker = true;
                REQUIRE(styled.starts_with("\x1b[90m"));
                REQUIRE(styled.find("\x1b[0m\x1b[33m") != std::string::npos);
            }
            if (!row.gutter.empty() && row.tone == TerminalTone::text) {
                seen_source = true;
                REQUIRE(styled.find("\x1b[31m") == std::string::npos);
                REQUIRE(styled.find("\x1b[33m") == std::string::npos);
            }
            if (row.tone == TerminalTone::failure) seen_error = true;
        }
        REQUIRE(seen_warning);
        REQUIRE(seen_source);
        REQUIRE(seen_marker);
        REQUIRE(seen_error);
        REQUIRE(rows.back().tone == TerminalTone::text);
    }
    const auto rows = wrap_terminal_log({"error CAT1006: this message wraps multiple times", "ordinary output"}, 12);
    REQUIRE(rows.size() > 4);
    for (std::size_t i = 0; i < rows.size() - 2; ++i) REQUIRE(rows[i].tone == TerminalTone::failure);
}

TEST_CASE("Terminal prose wraps at words and diagnostic rules connect only exact gutters") {
    using namespace driver::daemon;
    std::vector<std::string> rows;
    append_wrapped(rows, "abc def ghi jkl", 8);
    REQUIRE(rows == std::vector<std::string>{"abc def", "ghi jkl"});
    const auto rule = utf8_text(u8"\u2500\u2500\u2500\u256e");
    const auto logical = wrap_terminal_log({rule, "not " + rule, " 1  │ abc def ghi"}, 12);
    REQUIRE(logical.front().connect_left);
    REQUIRE_FALSE(logical[1].connect_left);
    REQUIRE_FALSE(logical.back().connect_left);
    REQUIRE(logical.back().gutter == "    │ ");
}

TEST_CASE("Inset panes retain exact frame cells and bridge only structural diagnostic rules") {
    using namespace driver::daemon;
    const auto bar = utf8_text(u8"\u2502");
    const auto bridge = utf8_text(u8"\u251c\u2500");
    const auto rule = utf8_text(u8"\u2500\u2500\u256e");
    const TerminalTheme mono{false};
    for (const auto width : {15, 41, 42, 76, 110}) {
        TerminalFrame frame(width, 24);
        const auto normal = mono.pane(frame, std::string(200, 'a'), TerminalTone::text,
            std::string(200, 'b'), TerminalTone::text);
        const auto connected = mono.inset_panes(frame, padded(rule, frame.left - 2),
            frame.split ? padded("right", frame.right - 2) : std::string{}, true);
        REQUIRE(characters(normal) == width);
        REQUIRE(characters(connected) == width);
        REQUIRE(normal.starts_with(bar + " a"));
        REQUIRE(normal.ends_with(" " + bar));
        REQUIRE(connected.starts_with(bridge + rule));
        if (frame.split) REQUIRE(normal.find(" " + bar + " b") != std::string::npos);
    }
}


TEST_CASE("Workspace progress reserves three rows and diagnostics retain a fixed panel") {
    using namespace driver::daemon;
    using namespace std::chrono_literals;
    for (std::size_t width = 15; width < 161; ++width) {
        for (std::size_t height = 6; height < 61; ++height) {
            for (std::size_t count : {0, 1, 100}) {
                const TerminalWorkspaceLayout layout(width, height, count);
                if (layout.frame.split) {
                    REQUIRE(layout.detail_begin == layout.bar_row + 1);
                    REQUIRE(layout.targets_begin == layout.detail_begin + 3 + layout.section_gap);
                    REQUIRE(layout.frame.right >= layout.frame.left);
                    if (width >= 92) REQUIRE(layout.frame.right * 100 >= (width - 3) * 55);
                    REQUIRE(layout.diagnostics_rows >= layout.target_rows);
                    REQUIRE(layout.diagnostics_heading == layout.targets_begin + layout.target_rows + layout.section_gap);
                    REQUIRE(layout.operation_row == (layout.body >= 15 ? 2 : 1));
                    REQUIRE(layout.diagnostics_rows >= 1);
                    REQUIRE(layout.diagnostics_begin + layout.diagnostics_rows == layout.body);
                    const TerminalTheme mono{false};
                    const auto row = mono.right_divider(layout.frame, std::string(layout.frame.left - 2, ' '), "Diagnostics");
                    REQUIRE(characters(row) == width);
                } else REQUIRE(layout.compact_status_rows < layout.body);
            }
        }
    }
    REQUIRE(terminal_duration(0ms) == "0ms");
    REQUIRE(terminal_duration(123ms) == "123ms");
    REQUIRE(terminal_duration(1234ms) == "1.23s");
    REQUIRE(terminal_duration(62000ms) == "1m 2s");
    REQUIRE(terminal_ellipsis("ABCDEF", 5) == "ABCD…");
}

TEST_CASE("Test tree branches retain severity and indentation across wrapped rows") {
    using namespace driver::daemon;
    const auto rows = wrap_terminal_log({"├── harness", "│   ├── FAIL very long test name", "│   └── PASS ok", "└── final"}, 16);
    REQUIRE(rows.front().plain() == "├── harness");
    REQUIRE(rows[1].gutter == "│   ├── ");
    REQUIRE(rows[1].tone == TerminalTone::failure);
    REQUIRE(rows[2].gutter == "│   │   ");
    REQUIRE(rows[2].tone == TerminalTone::failure);
    REQUIRE(std::any_of(rows.begin(), rows.end(), [](const auto& row) { return row.tone == TerminalTone::success; }));
    for (const auto& row : rows) REQUIRE(characters(row.plain()) <= 16);
    const auto deep = wrap_terminal_log({"│   │   │   └── FAIL long name"}, 12);
    REQUIRE(deep.front().gutter == "…└── ");
    REQUIRE(deep.back().tone == TerminalTone::failure);
    for (const auto& row : deep) REQUIRE(characters(row.plain()) <= 12);
}

TEST_CASE("Terminal footer joins a clipped diagnostic gutter and headings retain a rule") {
    using namespace driver::daemon;
    const auto joint = utf8_text(u8"\u2534");
    const auto rule = utf8_text(u8"\u2500");
    const TerminalFrame frame(90, 24);
    const auto left = wrap_terminal_log({" 93 " + utf8_text(u8"\u2502") + " source"}, 30);
    REQUIRE(left.front().diagnostic_column() == 4);
    auto separator = frame.separator(left.front().diagnostic_column(), 2);
    REQUIRE(characters(separator) == frame.width);
    REQUIRE(characters(std::string_view(separator).substr(0, separator.find(joint))) == 6);
    auto second = separator.find(joint, separator.find(joint) + joint.size());
    REQUIRE(characters(std::string_view(separator).substr(0, second)) == frame.left + 1);
    auto third = separator.find(joint, second + joint.size());
    REQUIRE(characters(std::string_view(separator).substr(0, third)) == frame.left + 5);
    REQUIRE(TerminalFrame::heading("Diagnostics / very long target name", 20).ends_with(rule));
    REQUIRE(TerminalFrame::heading("Diagnostics / very long target name", 20).find(utf8_text(u8"\u2026")) != std::string::npos);
}

TEST_CASE("Terminal tab slots remain fixed and help suppresses the split pane") {
    using namespace driver::daemon;
    REQUIRE(characters(terminal_tabs(false)) == characters(terminal_tabs(true)));
    REQUIRE(terminal_tabs(false).find("Help") == terminal_tabs(true).find("HELP"));
    REQUIRE_FALSE(TerminalWorkspaceLayout(100,30,8,false).frame.split);
}

TEST_CASE("Terminal keyboard selection copies stable UTF8 text across rows and scrolls the cursor") {
    using namespace driver::daemon;
    using K=TerminalKeyKind;
    TerminalSelection selection;
    const auto wide=utf8_text(u8"\u754c");
    selection.begin({{"ab"+wide+"c",TerminalTone::text},{"def",TerminalTone::failure},{"ghi",TerminalTone::text}},10,0,2);
    selection.move(K::right,false);
    selection.move(K::right,true);
    selection.move(K::right,true);
    REQUIRE(selection.copy()=="b"+wide);
    REQUIRE(selection.column()==4);
    selection.move(K::right,true);
    selection.move(K::right,true); // cross a physical row
    selection.move(K::right,true);
    REQUIRE(selection.copy()=="b"+wide+"c\nd");
    REQUIRE(selection.paint(0,TerminalTheme{false}).find("\x1b[7m")!=std::string::npos);
    selection.move(K::down,true);
    REQUIRE(selection.start==1);
    REQUIRE(selection.selected());
    selection.move(K::home,false);
    REQUIRE_FALSE(selection.selected());
    REQUIRE(selection.copy()=="ghi");
    selection.reset();
    REQUIRE(selection.copy().empty());
}
