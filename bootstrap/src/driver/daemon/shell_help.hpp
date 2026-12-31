#pragma once

#include <ostream>
#include <string_view>

namespace driver::daemon {

inline void print_usage(std::ostream& out) {
    out << "Crucible -- Cinnabar workspace compiler\n\n"
        "Usage:\n"
        "  crucible [cinnabar.yaml]                 Open the interactive workspace terminal.\n"
        "  crucible --plain [manifest]               Use the plain text console instead.\n"
        "  crucible [--plain] --no-lsp [manifest]    Open a shell without an LSP listener.\n"
        "  crucible --incremental-native [manifest] Select resident incremental native emission for the workspace.\n"
        "  crucible --editor <manifest>             Open an editor session; automatically build on open and save.\n"
        "  crucible --batch build <manifest> <target>  Build a target and its prerequisites, then exit.\n"
        "  crucible --batch check <manifest> <target>  Validate source and static proofs without running tests.\n"
        "  crucible --batch test <manifest> <target>   Build if needed and run native tests.\n"
        "  crucible test-suite [--jobs N]           Compile and run the embedded compiler regression catalog (development builds).\n"
        "  crucible --enable-mcp <manifest>         Expose an MCP workspace endpoint.\n"
        "  crucible --mcp --workspace <identity>    Connect to an existing MCP workspace.\n"
        "  crucible --version                       Show compiler, language and CBI versions.\n"
        "  crucible --help                          Show this help and exit.\n\n"
        "Examples:\n"
        "  crucible\n"
        "  crucible ../Rutile/cinnabar.yaml\n"
        "  crucible --batch build cinnabar.yaml 01_triangle\n\n"
        "State proofs are enabled by default; only an explicit profile proofs: false disables them.\n"
        "At the crucible> prompt, enter help for commands or help <command> for details.\n";
}

enum class ShellCompletionKind { none, target, target_list, run, profile, platform, view, copy, command };

struct ShellCommandHelp {
    std::string_view command, usage, summary, detail;
    ShellCompletionKind completion{ShellCompletionKind::none};
};

inline constexpr ShellCommandHelp shell_help[] = {
    {"build", "build [target]", "Build a native artifact and its dependencies.",
        "With no target, builds the selected target. The workspace also builds saved targets automatically on open and save.\n"
        "Use 'build list' to list available targets. Reuses valid artifacts. Example: build 01_triangle", ShellCompletionKind::target_list},
    {"check", "check [target]", "Validate source and static proofs.",
        "Checks semantics and state proofs without building, linking or executing the selected target. State proofs are on unless explicitly disabled in the active profile. Use test for runtime tests.\n"
        "Examples: check rt_vulkan; check list", ShellCompletionKind::target_list},
    {"test", "test [target]", "Run same-target runtime tests.",
        "Requires a native executable or library and tests: true in the active profile. Prepares the current generation, runs invalidated tests where independently certified, and keeps results in the terminal log. Otherwise runs all tests.\n"
        "Examples: test rt_vulkan; test list", ShellCompletionKind::target_list},
    {"run", "run [--inline | --tests] [target]", "Launch an existing artifact without building.",
        "Run defaults to the selected target. --inline runs in this console; --tests runs embedded tests in an already built test-enabled executable; use test for library tests.\n"
        "Both the shell and Visual Studio Run/F5 launch the last successful published build without recompiling.\n"
        "'run list' lists runnable executables.", ShellCompletionKind::run},
    {"list", "list", "List targets with their artifact kind and source entry.",
        "Use 'target <name>' to choose a default, or pass the name directly to build, check, test and run."},
    {"target", "target [name | list]", "Select a default target, or list targets.",
        "Selecting also opens the target for background work. Example: target 08_voxel_renderer", ShellCompletionKind::target_list},
    {"profile", "profile [name | list]", "Select a build profile, or list profiles.",
        "Profiles control optimization, debug information, test inclusion and state proofs (default on). Changing profile reopens targets. Example: profile release", ShellCompletionKind::profile},
    {"platform", "platform [name | list]", "Select a target platform, or list platforms.",
        "Lists the configured target triples. Changing platform reopens targets. Example: platform host", ShellCompletionKind::platform},
    {"status", "status [target]", "Show the current revision's readiness or diagnostics.",
        "Use 'stats' for detailed compiler work and cache counters.", ShellCompletionKind::target},
    {"test-evidence", "test-evidence [target]", "Inspect current test dependencies and runtime verdict.",
        "Shows resolved function dependencies, evidence digests, and independent verdict eligibility. Does not execute or skip tests.", ShellCompletionKind::target},
    {"proofs", "proofs [target]", "Read the current state-proof report.",
        "Available for targets with state proofs enabled (the default); never runs new code.", ShellCompletionKind::target},
    {"stats", "stats [target]", "Show phase timings and incremental-work counters.",
        "Includes validation passes, artifact requests, cache hits, lexing, parsing, lowering, optimization, code generation and linking.\n"
        "Example: stats rt_vulkan", ShellCompletionKind::target},
    {"open", "open <target>", "Keep another target active for background work.",
        "Usable workspace targets open automatically. Use open to reopen a closed target.", ShellCompletionKind::target},
    {"close", "close <target>", "Close an active non-library target.",
        "Closes the target's session; existing published output is not removed.", ShellCompletionKind::target},
    {"cancel", "cancel [target]", "Cancel queued work for an active non-library target.",
        "Cancels the current revision, not future edits. Defaults to the selected target.", ShellCompletionKind::target},
    {"info", "info", "Show the open workspace and active configuration.",
        "Includes manifest path, target, profile, platform, native emission mode, and output directory."},
    {"view", "view [workspace | help]", "Switch the interactive terminal view.",
        "Shift+Tab switches views; F1 opens help, F2 command input, F3 enters workspace selection. Tab completes commands in input or switches selection pane. Arrow keys move the cursor, Shift+arrows select, Ctrl+C copies without interrupting. "
        "Available only in the full-screen terminal.", ShellCompletionKind::view},
    {"copy", "copy [diagnostics | log]", "Copy the selected target diagnostic or full terminal log.",
        "Ctrl+Shift+C copies diagnostics in input mode. In selection mode, Ctrl+C copies the highlighted range (or current row). Use copy log to copy all retained output. Full-screen terminal only.", ShellCompletionKind::copy},
    {"help", "help [command]", "Show this command reference or detailed help.",
        "Example: help build", ShellCompletionKind::command},
    {"exit", "exit | quit", "Close the workspace console.",
        "Stops background work and leaves published artifacts on disk."},
};

inline bool print_shell_help(std::ostream& out, std::string_view command) {
    if (command == "quit") command = "exit";
    if (!command.empty()) {
        for (const auto& entry : shell_help) {
            if (entry.command != command) continue;
            out << entry.usage << "\n  " << entry.summary << "\n\n" << entry.detail << '\n';
            return true;
        }
        return false;
    }
    out << "\nWorkspace commands\n"
        "Optional [target] arguments default to the selected target.\n\n"
        "Build and test\n";
    for (const auto& entry : shell_help) {
        if (entry.command == "list") out << "\nWorkspace configuration\n";
        if (entry.command == "status") out << "\nInspect and control\n";
        if (entry.command == "help") out << "\nHelp and exit\n";
        out << "  " << entry.usage << '\n' << "    " << entry.summary << '\n';
    }
    out << "\nFor details and examples: help <command>\n\n";
    return true;
}

} // namespace driver::daemon
