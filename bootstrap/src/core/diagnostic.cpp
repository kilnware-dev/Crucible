#include "core/diagnostic.hpp"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>

namespace core {

static std::string_view severity_name(SourceLabelStyle style) {
    switch (style) {
    case SourceLabelStyle::primary: return "error";
    case SourceLabelStyle::secondary: return "note";
    case SourceLabelStyle::explanation: return "help";
    case SourceLabelStyle::insertion: return "help";
    }
    return "error";
}

static std::string error_message(const Error& error) {
    if (!error.message().empty()) {
        return error.message();
    }
    return error.code().message();
}

std::string render_diagnostics(std::string_view source, std::string_view filename, const Diagnostics& diagnostics, DiagnosticOptions options,
                               std::span<const SyntaxHighlight>, std::span<const DiagnosticSource> sources) {
    std::ostringstream output;
    const bool unicode = options.unicode;
    const std::string top = unicode ? "╮" : "+";
    const std::string bottom = unicode ? "╯" : "+";
    const std::string vertical = unicode ? "│" : "|";
    const std::string horizontal = unicode ? "─" : "-";
    const std::string overline = unicode ? "‾" : "~";
    const bool color = options.color_depth != DiagnosticColorDepth::none;
    const std::string red = color ? "\x1b[31m" : "";
    const std::string reset = color ? "\x1b[0m" : "";

    const auto render_one = [&](std::string_view heading, SourceSpan span, bool include_code) {
        if (!span.file || (!sources.empty() && std::none_of(sources.begin(), sources.end(),
                [&](const auto& entry) { return entry.id == span.file; }))) { output << heading << '\n'; return; }
        auto text_source = source;
        auto text_filename = filename;
        for (const auto& entry : sources) {
            if (span.file && entry.id == span.file) { text_source = entry.contents; text_filename = entry.filename; break; }
        }
        const usize start = std::min(span.offset, text_source.size());
        const usize end = start + std::min(span.length, text_source.size() - start);
        usize line_start = start;
        while (line_start > 0 && text_source[line_start - 1] != '\n') --line_start;
        usize line_end = start;
        while (line_end < text_source.size() && text_source[line_end] != '\n') ++line_end;
        usize line_number = 1;
        for (usize index = 0; index < line_start; ++index) {
            if (text_source[index] == '\n') {
                ++line_number;
            }
        }
        usize first_line_start = line_start;
        usize first_line = line_number;
        for (int count = 0; count < 2 && first_line_start > 0; ++count) {
            --first_line_start;
            while (first_line_start > 0 && text_source[first_line_start - 1] != '\n') --first_line_start;
            if (first_line > 1) {
                --first_line;
            }
        }
        usize last_line_end = line_end;
        usize last_line = line_number;
        for (int count = 0; count < 2 && last_line_end < text_source.size(); ++count) {
            if (text_source[last_line_end] == '\n') {
                ++last_line_end;
            }
            while (last_line_end < text_source.size() && text_source[last_line_end] != '\n') ++last_line_end;
            if (last_line < std::numeric_limits<usize>::max()) {
                ++last_line;
            }
        }
        const usize number_width = std::to_string(last_line).size() + 1;
        usize column_number = 1;
        for (usize index = line_start; index < start; ++index) {
            if ((static_cast<unsigned char>(text_source[index]) & 0xC0) != 0x80) {
                ++column_number;
            }
        }
        const auto line_prefix = [&](usize number) {
            output << std::setw(static_cast<int>(number_width)) << number << "  " << vertical << " ";
        };

        if (!text_filename.empty()) {
            output << text_filename << '(' << line_number << ',' << column_number << "): " << heading << '\n';
        } else {
            output << heading << '\n';
        }
        if (!text_filename.empty()) {
            output << '\n';
        }
        if (!include_code) {
            return;
        }
        for (usize i = 0; i < number_width + 2; ++i) output << horizontal;
        output << top << '\n';
        usize current = first_line_start;
        usize current_number = first_line;
        while (current <= last_line_end && current < text_source.size()) {
            usize current_end = current;
            while (current_end < text_source.size() && text_source[current_end] != '\n') ++current_end;
            const usize display_end = current_end > current && text_source[current_end - 1] == '\r' ? current_end - 1 : current_end;
            line_prefix(current_number);
            output << text_source.substr(current, display_end - current) << '\n';
            if (current == line_start) {
                const usize column = start - line_start;
                const usize span_end_on_line = std::clamp(end, line_start, current_end);
                const usize marked_end = std::max(column + 1, span_end_on_line - line_start);
                output << std::string(number_width + 2, ' ') << vertical << " ";
                output << std::string(column, ' ') << red;
                for (usize index = 0; index < std::max<usize>(1, marked_end - column); ++index) output << overline;
                output << reset << '\n';
            }
            if (current_end == text_source.size()) {
                break;
            }
            current = current_end + 1;
            ++current_number;
        }
        for (usize i = 0; i < number_width + 2; ++i) output << horizontal;
        output << bottom << '\n';
    };

    for (const Error& error : diagnostics.errors) {
        const std::string heading = "error " + std::string(diagnostic_code(static_cast<ErrorCode>(error.code().value()))) + ": " +
                                    std::string(error_message(error));
        render_one(heading, error.span(), true);
        for (const SourceLabel& label : error.labels()) {
            render_one(std::string(severity_name(label.style)) + ": " + label.message, label.span, true);
        }
        for (const std::string& note : error.notes()) output << "  = note: " << note << '\n';
        for (const std::string& help : error.help()) output << "  = help: " << help << '\n';
    }
    for (const Warning& warning : diagnostics.warnings) {
        render_one("warning " + std::string(warning_code(warning.code)) + ": " + warning.message, warning.span, true);
    }
    for (const Information& information : diagnostics.information) {
        render_one("info: " + information.message, information.span, true);
    }
    if (diagnostics.errors.empty() && diagnostics.warnings.empty() && diagnostics.information.empty() && !options.failure_message.empty()) {
        output << options.failure_message << '\n';
    }
    return output.str();
}

std::string render_diagnostics(std::string_view source, const Diagnostics& diagnostics, DiagnosticOptions options) {
    return render_diagnostics(source, {}, diagnostics, options);
}

static std::string json_escape(std::string_view value) {
    std::ostringstream output;
    for (unsigned char character : value) {
        switch (character) {
        case '"': output << "\\\""; break;
        case '\\': output << "\\\\"; break;
        case '\b': output << "\\b"; break;
        case '\f': output << "\\f"; break;
        case '\n': output << "\\n"; break;
        case '\r': output << "\\r"; break;
        case '\t': output << "\\t"; break;
        default:
            if (character < 0x20) {
                output << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<unsigned>(character) << std::dec;
            }
            else output << static_cast<char>(character);
        }
    }
    return output.str();
}

std::string render_diagnostics_json(std::span<const DiagnosticSource> sources, const Diagnostics& diagnostics, std::string_view) {
    std::ostringstream output;
    output << "{\"diagnostics\":[";
    bool first = true;
    const auto emit = [&](std::string_view severity, std::string_view code, std::string_view message, SourceSpan span) {
        if (!first) {
            output << ',';
        }
        first = false;
        output << "{\"severity\":\"" << severity << "\",\"code\":\"" << code << "\",\"message\":\"" << json_escape(message) << '"';
        for (const DiagnosticSource& source : sources) {
            if (!span.file || source.id != span.file) {
                continue;
            }
            // Visual Studio and LSP use zero-based lines and UTF-16 columns.
            // Calculate against this compilation's snapshot, not today's disk bytes.
            usize line = 0, column = 0;
            const auto start = std::min(span.offset, source.contents.size());
            for (usize index = 0; index < start; ++index) {
                const auto ch = static_cast<unsigned char>(source.contents[index]);
                if (ch == '\n') { ++line; column = 0; }
                else if ((ch & 0xc0) != 0x80) column += ch >= 0xf0 ? 2 : 1;
            }
            output << ",\"location\":{\"path\":\"" << json_escape(source.filename) << "\",\"start_byte\":" << span.offset
                   << ",\"end_byte\":" << span.offset + span.length
                   << ",\"line\":" << line << ",\"column\":" << column << '}';
            break;
        }
        output << '}';
    };
    for (const Error& error : diagnostics.errors) {
        emit("error", diagnostic_code(static_cast<ErrorCode>(error.code().value())), error_message(error), error.span());
        for (const auto& label : error.labels()) emit(severity_name(label.style), "CAT3001", label.message, label.span);
        for (const auto& note : error.notes()) emit("note", "CAT3001", note, error.span());
        for (const auto& help : error.help()) emit("help", "CAT3001", help, error.span());
    }
    for (const Warning& warning : diagnostics.warnings) emit("warning", warning_code(warning.code), warning.message, warning.span);
    for (const Information& information : diagnostics.information) emit("note", "CAT3001", information.message, information.span);
    output << "]}";
    return output.str();
}

} // namespace core
