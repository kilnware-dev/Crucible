#include "intermediate/native_symbol.hpp"
#include "driver/compilation_session.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/ast/builder.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/ast_lowerer.hpp"

#include <algorithm>
#include <set>
#include <vector>
#include <atomic>
#include <exception>
#include <thread>

#include "driver/session/parsing.hpp"

namespace driver {

CompilationStatus parse_target_sources(frontend::SourceFileTable& sources,
    frontend::ast::ast_builder& builder, const CompileRequest& request, core::Diagnostics& diagnostics, CompilationPhaseTimings& phase_timings) {

    std::vector<std::pair<frontend::SourceFile::ID, ParseCache::Result>> parsed_files;
    std::vector<const frontend::SourceFile*> parse_inputs;
    for (const auto& file : sources.all())
        if (!file->interface_only && !file->foreign_source) parse_inputs.push_back(file.get());

    // Each parser owns its syntax tree and statistics; token buffers are immutable.
    // Join all parsers before entering
    // the environment-indexing/AST phase, which mutates the shared interner.
    std::vector<ParseCache::Result> parallel_results(parse_inputs.size());
    std::vector<bool> reused(parse_inputs.size(), false);
    auto* cache = request.parse_cache;
    const auto cache_start = std::chrono::steady_clock::now();
    if (cache) {
        phase_timings.syntax_cache_enabled = true;
        phase_timings.syntax_cache_entries_before = cache->size();
        phase_timings.syntax_cache_bytes_before = cache->retained_bytes();
    }
    const auto evictions_before = cache ? cache->evictions() : 0;
    struct CacheStats {
        ParseCache* cache;
        CompilationPhaseTimings& timings;
        std::size_t before;
        ~CacheStats() {
            if (!cache) return;
            timings.syntax_cache_entries_after = cache->size();
            timings.syntax_cache_bytes_after = cache->retained_bytes();
            timings.syntax_cache_evicted = cache->evictions() - before;
        }
    } cache_stats{cache, phase_timings, evictions_before};
    if (cache) {
        std::set<std::filesystem::path> paths;
        for (const auto* input : parse_inputs) paths.insert(input->canonical_path);
        cache->retain_paths(paths);
        for (usize index = 0; index < parse_inputs.size(); ++index) {
            const auto& file = *parse_inputs[index];
            parallel_results[index] = cache->find(file.canonical_path, file.contents);
            reused[index] = static_cast<bool>(parallel_results[index]);
        }
        phase_timings.syntax_cache_work += std::chrono::steady_clock::now() - cache_start;
    }
    if (request.semantic_highlighting && parse_inputs.size() > 1) {
        const auto started = std::chrono::steady_clock::now();

        std::vector<std::exception_ptr> failures(parse_inputs.size());
        std::atomic<usize> next_file{};
        const auto count = std::min<usize>({parse_inputs.size(), 4, std::max(1u, std::thread::hardware_concurrency())});
        std::vector<std::jthread> workers;
        workers.reserve(count);
        for (usize worker = 0; worker < count; ++worker) {
            workers.emplace_back([&] {
                while (!request.cancellation.stop_requested()) {
                    auto index = next_file.fetch_add(1, std::memory_order_relaxed);
                    if (index >= parse_inputs.size()) break;
                    if (reused[index]) continue;
                    try {
                        parallel_results[index] = std::make_shared<const frontend::parse_result>(frontend::parse_source(parse_inputs[index]->tokens));
                    } catch (...) { failures[index] = std::current_exception(); }
                }
            });
        }
        for (auto& worker : workers) worker.join();
        phase_timings.parsing += std::chrono::steady_clock::now() - started;
        if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
        for (const auto& failure : failures) if (failure) std::rethrow_exception(failure);
    }
    for (usize index = 0; index < parse_inputs.size(); ++index) {
        if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
        const frontend::SourceFile& source_file = *parse_inputs[index];
        const auto parsing_started = std::chrono::steady_clock::now();
        const bool already_parsed = static_cast<bool>(parallel_results[index]);
        auto parsed_owner = already_parsed ? std::move(parallel_results[index])
            : std::make_shared<const frontend::parse_result>(frontend::parse_source(source_file.tokens));
        const auto& parsed = *parsed_owner;
        if (!already_parsed) phase_timings.parsing += std::chrono::steady_clock::now() - parsing_started;
        if (reused[index]) ++phase_timings.files_reused;
        else {
            ++phase_timings.files_parsed;
            phase_timings.parser_statistics.tokens += parsed.statistics.tokens;
            phase_timings.parser_statistics.descent_files += parsed.statistics.descent_files;
            phase_timings.parser_statistics.descent_nodes += parsed.statistics.descent_nodes;
            if (cache && !parsed.roots.empty() && !parsed.failure) {
                const auto started = std::chrono::steady_clock::now();
                if (cache->remember(source_file.canonical_path, source_file.contents, parsed_owner))
                    ++phase_timings.syntax_cache_admitted;
                else ++phase_timings.syntax_cache_bypassed;
                phase_timings.syntax_cache_work += std::chrono::steady_clock::now() - started;
            }
        }
        if (parsed.roots.empty()) {
            const auto report = [&](const frontend::parse_result& parsed, const frontend::TokenBuffer& tokens) {
            const usize token_index = parsed.failure ? std::min<usize>(parsed.failure->token_index, tokens.size() - 1)
                                                     : tokens.size() - 1;
            const frontend::Token& token = tokens[token_index];
            const usize position = token.offset + (parsed.failure ? parsed.failure->byte_offset : 0);
            const usize length = token.kind == frontend::Token::Kind::end_of_file ? 0 : token.length;
            // A missing import target belongs to the import, not the next declaration.
            if (token_index > 0 && tokens[token_index - 1].kind == frontend::Token::Kind::kw_import &&
                token.kind != frontend::Token::Kind::string_literal && token.kind != frontend::Token::Kind::punc_lchevron) {
                const auto& keyword = tokens[token_index - 1];
                diagnostics.errors.emplace_back(core::ErrorCode::UnexpectedToken,
                    SourceSpan{keyword.offset, keyword.length, source_file.id},
                    "missing import target; expected a quoted file path or '<module>' after 'import'");
                return;
            }
            std::string message = token.kind == frontend::Token::Kind::end_of_file ? "unexpected end of file" : "unexpected token";
            if (token.kind != frontend::Token::Kind::end_of_file && token.offset < source_file.contents.size()) {
                auto spelling = source_file.contents.substr(token.offset, std::min<usize>(token.length, 48));
                std::replace(spelling.begin(), spelling.end(), '\n', ' ');
                std::replace(spelling.begin(), spelling.end(), '\r', ' ');
                message += " '" + spelling + "'";
            }
            if (parsed.failure && !parsed.failure->detail.empty()) {
                message += "; " + parsed.failure->detail;
            }
            if (parsed.failure && !parsed.failure->expected.empty()) {
                message += "; expected ";
                const auto is_builtin_type = [](frontend::Token::Kind expected) {
                    switch (expected) {
                    case frontend::Token::Kind::kw_void:
                    case frontend::Token::Kind::kw_bool:
                    case frontend::Token::Kind::kw_i08:
                    case frontend::Token::Kind::kw_i16:
                    case frontend::Token::Kind::kw_i32:
                    case frontend::Token::Kind::kw_i64:
                    case frontend::Token::Kind::kw_i128:
                    case frontend::Token::Kind::kw_u08:
                    case frontend::Token::Kind::kw_u16:
                    case frontend::Token::Kind::kw_u32:
                    case frontend::Token::Kind::kw_u64:
                    case frontend::Token::Kind::kw_u128:
                    case frontend::Token::Kind::kw_ptrdiff:
                    case frontend::Token::Kind::kw_usize:
                    case frontend::Token::Kind::kw_f32:
                    case frontend::Token::Kind::kw_f64:
                    case frontend::Token::Kind::kw_char:
                    case frontend::Token::Kind::kw_wchar:
                    case frontend::Token::Kind::kw_dchar:
                        return true;
                    default:
                        return false;
                    }
                };
                const usize builtin_type_count = static_cast<usize>(std::count_if(
                    parsed.failure->expected.begin(), parsed.failure->expected.end(), is_builtin_type));
                const bool summarize_type = builtin_type_count >= 12 &&
                    std::find(parsed.failure->expected.begin(), parsed.failure->expected.end(), frontend::Token::Kind::identifier) !=
                        parsed.failure->expected.end();
                std::vector<std::string> expected_names;
                if (summarize_type) {
                    expected_names.push_back("type");
                }
                for (frontend::Token::Kind expected : parsed.failure->expected) {
                    if (summarize_type && (is_builtin_type(expected) || expected == frontend::Token::Kind::identifier)) {
                        continue;
                    }
                    std::string name{frontend::token_name(expected)};
                    bool quote_name = true;
                    switch (expected) {
                    case frontend::Token::Kind::punc_plusplus: name = "++"; break;
                    case frontend::Token::Kind::punc_minusminus: name = "--"; break;
                    case frontend::Token::Kind::punc_equalequal: name = "=="; break;
                    case frontend::Token::Kind::punc_exclamationequal: name = "!="; break;
                    case frontend::Token::Kind::punc_lchevron_equal: name = "<="; break;
                    case frontend::Token::Kind::punc_rchevron_equal: name = ">="; break;
                    case frontend::Token::Kind::punc_ampersandampersand: name = "&&"; break;
                    case frontend::Token::Kind::punc_pipepipe: name = "||"; break;
                    case frontend::Token::Kind::punc_plusequal: name = "+="; break;
                    case frontend::Token::Kind::punc_minusequal: name = "-="; break;
                    case frontend::Token::Kind::punc_starequal: name = "*="; break;
                    case frontend::Token::Kind::punc_slashequal: name = "/="; break;
                    case frontend::Token::Kind::punc_percentequal: name = "%="; break;
                    case frontend::Token::Kind::punc_ampersandequal: name = "&="; break;
                    case frontend::Token::Kind::punc_pipeequal: name = "|="; break;
                    case frontend::Token::Kind::punc_caretequal: name = "^="; break;
                    case frontend::Token::Kind::punc_lchevron_lchevron: name = "<<"; break;
                    case frontend::Token::Kind::punc_rchevron_rchevron: name = ">>"; break;
                    case frontend::Token::Kind::punc_lchevron_lchevron_equal: name = "<<="; break;
                    case frontend::Token::Kind::punc_rchevron_rchevron_equal: name = ">>="; break;
                    case frontend::Token::Kind::punc_spaceship: name = "<=>"; break;
                    case frontend::Token::Kind::punc_questionquestion: name = "??"; break;
                    case frontend::Token::Kind::punc_dotstar: name = ".*"; break;
                    case frontend::Token::Kind::punc_at: name = "@"; break;
                    case frontend::Token::Kind::punc_dollar: name = "$"; break;
                    case frontend::Token::Kind::punc_arrow: name = "->"; break;
                    case frontend::Token::Kind::punc_arrowstar: name = "->*"; break;
                    case frontend::Token::Kind::punc_left_arrow: name = "<-"; break;
                    case frontend::Token::Kind::punc_coloncolon: name = "::"; break;
                    case frontend::Token::Kind::punc_ellipsis: name = "..."; break;
                    case frontend::Token::Kind::punc_plus: name = "+"; break;
                    case frontend::Token::Kind::punc_minus: name = "-"; break;
                    case frontend::Token::Kind::punc_star: name = "*"; break;
                    case frontend::Token::Kind::punc_slash: name = "/"; break;
                    case frontend::Token::Kind::punc_percent: name = "%"; break;
                    case frontend::Token::Kind::punc_ampersand: name = "&"; break;
                    case frontend::Token::Kind::punc_pipe: name = "|"; break;
                    case frontend::Token::Kind::punc_caret: name = "^"; break;
                    case frontend::Token::Kind::punc_tilde: name = "~"; break;
                    case frontend::Token::Kind::punc_exclamation: name = "!"; break;
                    case frontend::Token::Kind::punc_lchevron: name = "<"; break;
                    case frontend::Token::Kind::punc_rchevron: name = ">"; break;
                    case frontend::Token::Kind::punc_equal: name = "="; break;
                    case frontend::Token::Kind::punc_dot: name = "."; break;
                    case frontend::Token::Kind::punc_comma: name = ","; break;
                    case frontend::Token::Kind::punc_semicolon: name = ";"; break;
                    case frontend::Token::Kind::punc_colon: name = ":"; break;
                    case frontend::Token::Kind::punc_question: name = "?"; break;
                    case frontend::Token::Kind::punc_lbracket: name = "["; break;
                    case frontend::Token::Kind::punc_rbracket: name = "]"; break;
                    case frontend::Token::Kind::punc_lbrace: name = "{"; break;
                    case frontend::Token::Kind::punc_rbrace: name = "}"; break;
                    case frontend::Token::Kind::punc_lparen: name = "("; break;
                    case frontend::Token::Kind::punc_rparen: name = ")"; break;
                    case frontend::Token::Kind::end_of_file: name = "end of file"; quote_name = false; break;
                    default:
                        if (name.starts_with("kw_")) name.erase(0, 3);
                        std::replace(name.begin(), name.end(), '_', ' ');
                        break;
                    }
                    expected_names.push_back(quote_name ? "'" + name + "'" : name);
                }
                for (usize index = 0; index < expected_names.size(); ++index) {
                    if (index > 0) {
                        message += index + 1 == expected_names.size() ? " or " : ", ";
                    }
                    message += expected_names[index];
                }
            }
            if (parsed.failure && !parsed.failure->context.empty()) {
                message += " while parsing " + parsed.failure->context;
                const auto actual_name = frontend::token_name(token.kind);
                if (actual_name.starts_with("kw_") &&
                    parsed.failure->expected == std::vector<frontend::Token::Kind>{frontend::Token::Kind::identifier})
                    message += "; '" + std::string(actual_name.substr(3)) + "' is a reserved keyword, not an identifier";
            }
            const bool missing_closer = parsed.failure &&
                std::find(parsed.failure->expected.begin(), parsed.failure->expected.end(), frontend::Token::Kind::punc_rparen) !=
                    parsed.failure->expected.end() && token.kind == frontend::Token::Kind::punc_semicolon;
            const bool missing_token = parsed.failure && parsed.failure->expected.size() == 1 &&
                (parsed.failure->expected.front() == frontend::Token::Kind::punc_semicolon ||
                 parsed.failure->expected.front() == frontend::Token::Kind::kw_shared);
            diagnostics.errors.emplace_back(token.kind == frontend::Token::Kind::end_of_file || missing_closer
                                                ? core::ErrorCode::UnexpectedEOF
                                                : missing_token ? core::ErrorCode::ExpectedToken : core::ErrorCode::UnexpectedToken,
                                            SourceSpan{position, length, source_file.id}, std::move(message));
            };
            report(parsed, source_file.tokens);
            // Recover only for diagnostics: never feed repaired tokens to the AST.
            // Drop a malformed semicolon-terminated item without crossing a brace.
            // Preserve original offsets and stop if recovery cannot make progress.
            std::optional<frontend::TokenBuffer> working{source_file.tokens.slice(0, source_file.tokens.size())};
            auto failure = parsed.failure;
            for (usize recovered = 0; recovered < 16 && failure; ++recovered) {
                if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
                const auto& tokens = *working;
                using K = frontend::Token::Kind;
                const usize at = failure->token_index;
                if (at >= tokens.size() || tokens[at].kind == K::end_of_file) break;
                usize begin = at;
                while (begin > 0) {
                    const auto kind = tokens[begin - 1].kind;
                    if (kind == K::punc_semicolon || kind == K::punc_lbrace || kind == K::punc_rbrace) break;
                    --begin;
                }
                usize end = at;
                while (end < tokens.size() && tokens[end].kind != K::punc_semicolon &&
                       tokens[end].kind != K::punc_lbrace && tokens[end].kind != K::punc_rbrace &&
                       tokens[end].kind != K::end_of_file) ++end;
                if (end == tokens.size() || tokens[end].kind != K::punc_semicolon) break;
                const auto removed_end = tokens[end].offset;
                auto repaired = tokens.slice(0, begin);
                for (usize i = end + 1; i < tokens.size(); ++i) repaired.push_back(tokens[i]);
                // TokenBuffer borrows an interner and is not assignable.
                auto next = frontend::parse_source(repaired);
                if (!next.roots.empty() || !next.failure || next.failure->token_index >= repaired.size() ||
                    repaired[next.failure->token_index].offset <= removed_end) break;
                report(next, repaired);
                failure = next.failure;
                // Replace the working buffer without rebinding its interner.
                working.emplace(std::move(repaired));
            }
            continue;
        }
        if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
        auto indexed = builder.index_environment(parsed.tree, parsed.roots.front(), source_file.id);
        if (!indexed) diagnostics.errors.push_back(indexed.error());
        parsed_files.emplace_back(source_file.id, std::move(parsed_owner));
    }
    if (diagnostics.has_errors() && !request.semantic_highlighting) return CompilationStatus::diagnostics_error;
    for (auto& [file, parsed] : parsed_files) {
        if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
        ++phase_timings.ast_files_built;
        const auto ast_started = std::chrono::steady_clock::now();
        auto built = builder.build(parsed->tree, parsed->roots.front(), file);
        phase_timings.ast_construction += std::chrono::steady_clock::now() - ast_started;
        if (!built) {
            diagnostics.errors.push_back(built.error());
        } else sources.get(file).completion_parsed = true;
    }

    if (request.cancellation.stop_requested()) return CompilationStatus::cancelled;
    if (diagnostics.has_errors()) return CompilationStatus::diagnostics_error;
    return CompilationStatus::success;
}

} // namespace driver
