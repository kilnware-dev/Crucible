#include "driver/daemon/terminal/input.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace driver::daemon {

struct TerminalInput::Impl {
    bool available{}, active{};
    std::pair<int, int> last_size{};
#ifdef _WIN32
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD in_mode{}, out_mode{};
    wchar_t high_surrogate{};
#else
    termios original{};
#endif
};

TerminalInput::TerminalInput(bool requested) : impl(std::make_unique<Impl>()) {
    if (!requested) return;
#ifdef _WIN32
    impl->available = GetConsoleMode(impl->in, &impl->in_mode) &&
        GetConsoleMode(impl->out, &impl->out_mode);
#else
    const auto* term = std::getenv("TERM");
    impl->available = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) &&
        (!term || std::strcmp(term, "dumb") != 0) && tcgetattr(STDIN_FILENO, &impl->original) == 0;
#endif
}

TerminalInput::~TerminalInput() { leave(); }
bool TerminalInput::enabled() const { return impl->available; }

bool TerminalInput::enter() {
    if (!impl->available) return false;
    if (impl->active) return true;
#ifdef _WIN32
    const auto output = impl->out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    const auto input = (impl->in_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT |
        ENABLE_QUICK_EDIT_MODE | ENABLE_VIRTUAL_TERMINAL_INPUT)) | ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    if (!SetConsoleMode(impl->out, output) || !SetConsoleMode(impl->in, input)) {
        SetConsoleMode(impl->out, impl->out_mode);
        SetConsoleMode(impl->in, impl->in_mode);
        impl->available = false;
        return false;
    }
#else
    auto raw = impl->original;
    raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | ISIG));
    raw.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL));
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
        impl->available = false;
        return false;
    }
#endif
    impl->active = true;
    impl->last_size = size();
    write("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H");
    return true;
}

void TerminalInput::leave() {
    if (!impl->active) return;
    write("\x1b[0m\x1b[?25h\x1b[?1049l");
#ifdef _WIN32
    SetConsoleMode(impl->in, impl->in_mode);
    SetConsoleMode(impl->out, impl->out_mode);
#else
    tcsetattr(STDIN_FILENO, TCSANOW, &impl->original);
#endif
    impl->active = false;
}

std::pair<int, int> TerminalInput::size() const {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (GetConsoleScreenBufferInfo(impl->out, &info))
        return {info.srWindow.Right - info.srWindow.Left + 1, info.srWindow.Bottom - info.srWindow.Top + 1};
#else
    winsize size{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col && size.ws_row)
        return {size.ws_col, size.ws_row};
#endif
    return {80, 24};
}

void TerminalInput::write(std::string_view text) const {
    while (!text.empty()) {
#ifdef _WIN32
        // The entire rendered frame is UTF-8. Use the Unicode console API
        // rather than splitting a multibyte character across byte writes.
        const auto count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
        if (!count) return;
        std::wstring wide(static_cast<std::size_t>(count), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), count);
        std::wstring_view rest(wide);
        while (!rest.empty()) {
            DWORD written{};
            const auto part = static_cast<DWORD>(std::min<std::size_t>(rest.size(), 16384));
            if (!WriteConsoleW(impl->out, rest.data(), part, &written, nullptr) || !written) return;
            rest.remove_prefix(written);
        }
        return;
#else
        auto written = ::write(STDOUT_FILENO, text.data(), text.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return;
        text.remove_prefix(static_cast<std::size_t>(written));
#endif
    }
}

std::string TerminalInput::copy_text(std::string_view text) const {
    if (!impl->active || text.empty()) return "No text to copy";
#ifdef _WIN32
    std::string windows_text;
    for (char ch : text) {
        if (ch == '\n' && !windows_text.ends_with('\r')) windows_text += '\r';
        windows_text += ch;
    }
    text = windows_text;
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return "Clipboard text is too large";
    const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!count) return "Clipboard text is not valid UTF-8";
    const auto memory = GlobalAlloc(GMEM_MOVEABLE, (static_cast<std::size_t>(count) + 1) * sizeof(wchar_t));
    if (!memory) return "Could not allocate clipboard text";
    auto* wide = static_cast<wchar_t*>(GlobalLock(memory));
    if (!wide) { GlobalFree(memory); return "Could not lock clipboard text"; }
    const auto written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide, count);
    wide[count] = 0;
    GlobalUnlock(memory);
    // Own the clipboard with a window in this process, even under ConPTY.
    const auto owner = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    bool copied = false;
    if (written == count && owner && OpenClipboard(owner)) {
        copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
        CloseClipboard();
    }
    if (owner) DestroyWindow(owner);
    if (!copied) GlobalFree(memory);
    return copied ? "Copied to clipboard" : "Clipboard unavailable; retry the copy command";
#else
    // OSC 52 is an explicit terminal clipboard request; the terminal may
    // disable this capability. No external program or temporary file is used.
    if (text.size() > 75000) return "Text exceeds terminal clipboard limit; use --plain to copy the complete output";
    static constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    for (std::size_t i = 0; i < text.size(); i += 3) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = i + 1 < text.size() ? static_cast<unsigned char>(text[i+1]) : 0;
        const auto c = i + 2 < text.size() ? static_cast<unsigned char>(text[i+2]) : 0;
        encoded += alphabet[a >> 2];
        encoded += alphabet[((a & 3) << 4) | (b >> 4)];
        encoded += i + 1 < text.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=';
        encoded += i + 2 < text.size() ? alphabet[c & 63] : '=';
    }
    write("\x1b]52;c;" + encoded + "\x07");
    return "Clipboard requested; if unsupported, use terminal selection or --plain";
#endif
}

TerminalKey TerminalInput::read_key() {
    using K = TerminalKeyKind;
#ifdef _WIN32
    for (;;) {
        const auto dimensions = size();
        if (dimensions != impl->last_size) { impl->last_size = dimensions; return {K::resize, {}}; }
        const auto ready = WaitForSingleObject(impl->in, 100);
        if (ready == WAIT_TIMEOUT) continue;
        if (ready != WAIT_OBJECT_0) return {K::eof, {}};
        INPUT_RECORD event{};
        DWORD count{};
        if (!ReadConsoleInputW(impl->in, &event, 1, &count) || !count) return {K::eof, {}};
        if (event.EventType == WINDOW_BUFFER_SIZE_EVENT) return {K::resize, {}};
        if (event.EventType != KEY_EVENT || !event.Event.KeyEvent.bKeyDown) continue;
        const auto& key = event.Event.KeyEvent;
        const bool control = (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
        const bool shift = (key.dwControlKeyState & SHIFT_PRESSED) != 0;
        if (control && (key.dwControlKeyState & SHIFT_PRESSED) && key.wVirtualKeyCode == 'C') return {K::copy, {}};
        switch (key.wVirtualKeyCode) {
        case VK_RETURN: return {K::enter, {}};
        case VK_BACK: return {(control || key.uChar.UnicodeChar == 127) ? K::erase_word : K::backspace, {}};
        case VK_DELETE: return {control ? K::erase_next_word : K::erase, {}};
        case VK_LEFT: return {control ? K::word_left : K::left, {}, shift};
        case VK_RIGHT: return {control ? K::word_right : K::right, {}, shift};
        case VK_UP: return {K::up, {}, shift};
        case VK_DOWN: return {K::down, {}, shift};
        case VK_HOME: return {K::home, {}, shift};
        case VK_END: return {K::end, {}, shift};
        case VK_PRIOR: return {K::page_up, {}, shift};
        case VK_NEXT: return {K::page_down, {}, shift};
        case VK_TAB: return {(key.dwControlKeyState & SHIFT_PRESSED) ? K::cycle_view : K::tab, {}};
        case VK_F1: return {K::help, {}};
        case VK_F2: return {K::workspace, {}};
        case VK_F3: return {K::log, {}};
        case VK_ESCAPE: return {K::escape, {}};
        }
        const wchar_t value = key.uChar.UnicodeChar;
        if (value == 3) return {K::interrupt, {}};
        if (value == 23 || value == 127) return {K::erase_word, {}};
        if (value == 4 || value == 26) return {K::eof, {}};
        if (value < 32) continue;
        if (value >= 0xd800 && value <= 0xdbff) { impl->high_surrogate = value; continue; }
        wchar_t utf16[2]{value, 0};
        int length = 1;
        if (impl->high_surrogate && value >= 0xdc00 && value <= 0xdfff) {
            utf16[0] = impl->high_surrogate;
            utf16[1] = value;
            length = 2;
        }
        impl->high_surrogate = 0;
        char utf8[8]{};
        const auto n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, utf16, length, utf8, sizeof(utf8), nullptr, nullptr);
        if (n > 0) return {K::text, std::string(utf8, n)};
    }
#else
    const auto byte = []() -> int {
        unsigned char ch{};
        for (;;) {
            auto n = ::read(STDIN_FILENO, &ch, 1);
            if (n == 1) return ch;
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
    };
    for (;;) {
        const auto dimensions = size();
        if (dimensions != impl->last_size) { impl->last_size = dimensions; return {K::resize, {}}; }
        pollfd ready{STDIN_FILENO, POLLIN, 0};
        const auto count = poll(&ready, 1, 100);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || (ready.revents & (POLLERR | POLLHUP | POLLNVAL))) return {K::eof, {}};
        if (count > 0) break;
    }
    int ch = byte();
    switch (ch) {
    case -1: case 4: return {K::eof, {}};
    case 3: return {K::interrupt, {}};
    case '\r': case '\n': return {K::enter, {}};
    case 23: return {K::erase_word, {}};
    case 8: return {impl->original.c_cc[VERASE] == 8 ? K::backspace : K::erase_word, {}};
    case 127: return {K::backspace, {}};
    case '\t': return {K::tab, {}};
    case 27: {
        std::string escape;
        for (int i = 0; i < 10; ++i) {
            pollfd ready{STDIN_FILENO, POLLIN, 0};
            if (poll(&ready, 1, 25) <= 0) break;
            auto next = byte();
            if (next < 0) break;
            escape.push_back(static_cast<char>(next));
            if (escape.size() > 1 && ((next >= 'A' && next <= 'Z') || next == '~' || next == 'u')) break;
        }
        if (escape == "[99;6u" || escape == "[67;6u" || escape == "[27;6;67~" || escape == "[27;6;99~") return {K::copy, {}};
        if (escape == "[1;2A" || escape == "[2A") return {K::up, {}, true};
        if (escape == "[1;2B" || escape == "[2B") return {K::down, {}, true};
        if (escape == "[1;2C" || escape == "[2C") return {K::right, {}, true};
        if (escape == "[1;2D" || escape == "[2D") return {K::left, {}, true};
        if (escape == "[1;2H") return {K::home, {}, true};
        if (escape == "[1;2F") return {K::end, {}, true};
        if (escape == "[5;2~") return {K::page_up, {}, true};
        if (escape == "[6;2~") return {K::page_down, {}, true};
        if (escape == "[A") return {K::up, {}};
        if (escape == "[B") return {K::down, {}};
        if (escape == "[C") return {K::right, {}};
        if (escape == "[D") return {K::left, {}};
        if (escape == "[Z") return {K::cycle_view, {}};
        if (escape == "[1;5D" || escape == "[5D") return {K::word_left, {}};
        if (escape == "[1;5C" || escape == "[5C") return {K::word_right, {}};
        if (escape == "[127;5u" || escape == "[27;5;127~") return {K::erase_word, {}};
        if (escape == "[3;5~") return {K::erase_next_word, {}};
        if (escape == "[H" || escape == "OH") return {K::home, {}};
        if (escape == "[F" || escape == "OF") return {K::end, {}};
        if (escape == "[3~") return {K::erase, {}};
        if (escape == "[5~") return {K::page_up, {}};
        if (escape == "[6~") return {K::page_down, {}};
        if (escape == "OP" || escape == "[11~") return {K::help, {}};
        if (escape == "OQ" || escape == "[12~") return {K::workspace, {}};
        if (escape == "OR" || escape == "[13~") return {K::log, {}};
        return {escape.empty() ? K::escape : K::ignored, {}};
    }
    default: {
        if (ch < 32) return {K::ignored, {}};
        std::string text(1, static_cast<char>(ch));
        const int length = ch < 0x80 ? 1 : (ch & 0xe0) == 0xc0 ? 2 :
            (ch & 0xf0) == 0xe0 ? 3 : (ch & 0xf8) == 0xf0 ? 4 : 0;
        if (!length) return {K::ignored, {}};
        for (int i = 1; i < length; ++i) {
            const auto next = byte();
            if (next < 0 || (next & 0xc0) != 0x80) return {K::ignored, {}};
            text.push_back(static_cast<char>(next));
        }
        return {K::text, std::move(text)};
    }
    }
#endif
}

} // namespace driver::daemon
