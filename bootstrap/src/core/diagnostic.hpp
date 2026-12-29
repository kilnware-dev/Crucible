#pragma once

#include "identifier.hpp"
#include "source_span.hpp"
#include "types.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace frontend {
    struct SourceFile;
}

namespace core {
    enum class ErrorCode {
        UnexpectedToken = 1,
        UnexpectedEOF,
        ExpectedToken,
        InvalidIntegerLiteral,
        UnregisteredExpression,
        SemanticError,
        UnsupportedFeature,
        AmbiguousSyntax,
        ConceptNotSatisfied,
        StateProofFailed,
    };
    struct ErrorCodeDescriptor {
        ErrorCode code;
        std::string_view diagnostic_code;
        std::string_view message;
    };

    inline constexpr std::array error_code_descriptors{
        ErrorCodeDescriptor{ErrorCode::UnexpectedToken, "CAT1001", "Unexpected token"},
        ErrorCodeDescriptor{ErrorCode::UnexpectedEOF, "CAT1002", "Unexpected end of input"},
        ErrorCodeDescriptor{ErrorCode::ExpectedToken, "CAT1003", "Expected token"},
        ErrorCodeDescriptor{ErrorCode::InvalidIntegerLiteral, "CAT1004", "Invalid integer literal"},
        ErrorCodeDescriptor{ErrorCode::UnregisteredExpression, "CAT1005", "Unregistered expression"},
        ErrorCodeDescriptor{ErrorCode::SemanticError, "CAT1006", "Semantic error"},
        ErrorCodeDescriptor{ErrorCode::UnsupportedFeature, "CAT1007", "Unsupported feature"},
        ErrorCodeDescriptor{ErrorCode::AmbiguousSyntax, "CAT1008", "Ambiguous syntax"},
        ErrorCodeDescriptor{ErrorCode::ConceptNotSatisfied, "CAT1009", "Concept not satisfied"},
        ErrorCodeDescriptor{ErrorCode::StateProofFailed, "CAT1010", "State proof failed"},
    };

    inline constexpr const ErrorCodeDescriptor* find_error_code_descriptor(int value) noexcept {
        for (const ErrorCodeDescriptor& descriptor : error_code_descriptors) {
            if (static_cast<int>(descriptor.code) == value) {
                return &descriptor;
            }
        }
        return nullptr;
    }

    inline constexpr std::string_view diagnostic_code(ErrorCode code) noexcept {
        const ErrorCodeDescriptor* descriptor = find_error_code_descriptor(static_cast<int>(code));
        return descriptor == nullptr ? "CAT1099" : descriptor->diagnostic_code;
    }

    class ErrorCategory final : public std::error_category {
      public:
        const char* name() const noexcept override { return "crucible"; }
        std::string message(int value) const override {
            const ErrorCodeDescriptor* descriptor = find_error_code_descriptor(value);
            return descriptor == nullptr ? "Unknown compiler error" : std::string(descriptor->message);
        }
    };

    inline const std::error_category& error_category() noexcept {
        static ErrorCategory category;
        return category;
    }

    inline std::error_code make_error_code(ErrorCode code) noexcept { return {static_cast<int>(code), error_category()}; }


    enum class SourceLabelStyle { primary, secondary, explanation, insertion };

    struct SourceLabel {
        SourceSpan span;
        std::string message;
        SourceLabelStyle style = SourceLabelStyle::secondary;
    };

    struct DiagnosticSuggestion {
        std::string message;
        SourceSpan insertion_point;
        std::string insertion;
        bool machine_applicable = true;
    };

    enum class DiagnosticFormat { rich, compact, plain, json };
    enum class SyntaxHighlightStyle { keyword, function_keyword, return_keyword, type_name, literal, identifier };
    // Stable compiler-facing token categories; the LSP owns their wire encoding.
    enum class SemanticKind { keyword, type, class_name, function, method, variable, parameter,
                              property, namespace_name, enum_name, enum_member, type_parameter,
                              string, number, comment, operator_token, control_keyword };
    struct SemanticHighlight {
        usize offset, length;
        SemanticKind kind;
        bool declaration{};
        SourceSpan definition{}, type_definition{};
        bool conflicting_definition{}, conflicting_type{};
    };
    enum class DiagnosticColorDepth { none, ansi16, ansi256, truecolor };

    struct SyntaxHighlight {
        SourceSpan span;
        SyntaxHighlightStyle style;
    };

    struct DiagnosticOptions {
        DiagnosticFormat format = DiagnosticFormat::rich;
        usize terminal_width = 0;
        DiagnosticColorDepth color_depth = DiagnosticColorDepth::none;
        bool hyperlinks = false;
        bool unicode = true;
        std::string_view failure_message;
    };

    class Error {
      public:
        Error(ErrorCode code, SourceSpan span, std::string message = {}, SourceLabelStyle span_style = SourceLabelStyle::primary)
            : _error_code(make_error_code(code)), _source_span(span), _user_message(std::move(message)), _source_span_style(span_style) {
            if (!_error_code) {
                throw std::invalid_argument("Error requires a nonzero error code");
            }
        }
        const std::error_code& code() const noexcept { return _error_code; }
        SourceSpan span() const noexcept { return _source_span; }
        SourceLabelStyle span_style() const noexcept { return _source_span_style; }
        const std::string& message() const noexcept { return _user_message; }
        const std::vector<SourceLabel>& labels() const noexcept { return _source_labels; }
        const std::vector<std::string>& notes() const noexcept { return _notes; }
        const std::vector<std::string>& help() const noexcept { return _help_messages; }
        const std::vector<DiagnosticSuggestion>& suggestions() const noexcept { return _fix_suggestions; }

        Error& add_label(SourceSpan span, std::string message, SourceLabelStyle style = SourceLabelStyle::secondary) {
            _source_labels.push_back(SourceLabel{span, std::move(message), style});
            return *this;
        }

        Error& append_message(std::string message) { _user_message += std::move(message); return *this; }

        Error& add_help(std::string message) {
            _help_messages.push_back(std::move(message));
            return *this;
        }

        Error& add_note(std::string message) {
            _notes.push_back(std::move(message));
            return *this;
        }

        Error& add_suggestion(std::string message, SourceSpan insertion_point, std::string insertion) {
            _fix_suggestions.push_back(DiagnosticSuggestion{std::move(message), insertion_point, std::move(insertion)});
            return *this;
        }

      private:
        std::error_code _error_code;
        SourceSpan _source_span;
        std::string _user_message;
        SourceLabelStyle _source_span_style;
        std::vector<SourceLabel> _source_labels;
        std::vector<std::string> _notes;
        std::vector<std::string> _help_messages;
        std::vector<DiagnosticSuggestion> _fix_suggestions;
    };

    enum class WarningCode {
        Generic = 2001
    };

    inline constexpr std::string_view warning_code(WarningCode code) noexcept {
        switch (code) {
        case WarningCode::Generic: return "CAT2001";
        }
        return "CAT2099";
    }

    inline constexpr bool known_warning_code(std::string_view identifier) noexcept {
        return identifier == warning_code(WarningCode::Generic);
    }

    struct Warning {
        SourceSpan span;
        std::string message;
        WarningCode code{WarningCode::Generic};
    };
    struct Information {
        SourceSpan span;
        std::string message;
    };
    struct Diagnostics {
        std::vector<Error> errors;
        std::vector<Warning> warnings;
        std::vector<Information> information;
        bool has_errors() const noexcept { return !errors.empty(); }
        bool has_warnings() const noexcept { return !warnings.empty(); }
        bool has_information() const noexcept { return !information.empty(); }
        bool ok() const noexcept { return errors.empty(); }
    };

    struct DiagnosticSource {
        identifier<frontend::SourceFile> id;
        std::string_view contents;
        std::string filename;
    };

    std::string render_diagnostics_json(std::span<const DiagnosticSource> sources, const Diagnostics& diagnostics,
                                        std::string_view failure_message = {});

    std::string render_diagnostics(std::string_view source, std::string_view filename, const Diagnostics& diagnostics, DiagnosticOptions options = {},
                                   std::span<const SyntaxHighlight> highlights = {}, std::span<const DiagnosticSource> sources = {});

    std::string render_diagnostics(std::string_view source, const Diagnostics& diagnostics, DiagnosticOptions options = {});
    template <typename T>
    using Result = std::expected<T, Error>;

} // namespace core

namespace std {
    template <>
    struct is_error_code_enum<core::ErrorCode> : true_type {};
} // namespace std
