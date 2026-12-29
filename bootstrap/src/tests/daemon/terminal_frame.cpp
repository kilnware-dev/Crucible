#include "driver/daemon/terminal/frame.hpp"
#include "driver/daemon/terminal/log.hpp"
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
    REQUIRE(output[0] == " 1  " + bar + " abcdef");
    REQUIRE(output[1] == "    " + bar + " ghijk");
    REQUIRE(output[2] == "    " + bar + "  " + mark + mark);
    for (const auto& row : output) REQUIRE(characters(row) <= 12);
}
