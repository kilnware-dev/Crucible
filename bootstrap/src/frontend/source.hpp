#pragma once

#include "core/diagnostic.hpp"
#include "core/retained_cache.hpp"
#include "frontend/lexer/lexer.hpp"
#include "frontend/preprocessor.hpp"
#include "frontend/meta_selection.hpp"

#include <deque>
#include <chrono>
#include <functional>
#include <memory>
#include <map>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace frontend {
    inline bool valid_foreign_extension(std::string_view ext) {
        return ext.size()>1 && ext.size() <= 16 && ext.front() == '.'&&ext != ".cb"&&ext != ".cbi"&&
            std::all_of(ext.begin() + 1, ext.end(), [](char c) { return (c >= 'a'&&c <= 'z') || (c >= 'A'&&c <= 'Z') || (c >= '0'&&c <= '9') || c == '_'; });
    }


    struct SourceFile {
        using ID = identifier<SourceFile>;

        struct Import {
            ID target;
            usize offset{};
            bool exported{};
        };

        struct ModuleImport {
            std::string name;
            usize offset{};
            bool exported{};
        };

        struct ModuleDefinition {
            std::string name;
            usize offset{};
            std::vector<Import> imports;
            std::vector<ModuleImport> modules;
            usize end{};
        };

        ID id;
        std::filesystem::path canonical_path;
        std::string contents;
        TokenBuffer tokens;
        std::vector<core::SyntaxHighlight> highlights;
        struct WarningSuppression {
            std::string identifier;
            usize begin;
            usize end;
        };
        std::vector<WarningSuppression> warning_suppressions;
        std::vector<Import> imports;
        std::vector<ModuleImport> module_imports;
        std::vector<ModuleDefinition> modules;
        bool interface_only{};
        bool completion_parsed{};
        bool foreign_source{};
        bool imported_library_source{};
        // Generated implementation sources are linked privately, never published in a shared CBI.
        bool private_generated_source{};
        std::string library_owner;
        bool library_dynamic{};
        std::map<usize, std::string> library_symbols;
        std::map<usize, core::SemanticHighlight> semantic;

        // Editor destinations are separate from visibility/registration edges.
        struct EditorLocation {
            std::filesystem::path path;
            usize offset{}, length{};
        };
        struct Directive {
            enum class Kind { file, library, module };
            Kind kind{};
            usize offset{}, length{};
            std::string name;
            EditorLocation destination;
        };
        std::vector<Directive> directives;
        // A project contract's compiler identity is virtual, but its source
        // belongs to a real file in the same captured editor snapshot.
        std::filesystem::path editor_source_path;

        const std::filesystem::path& diagnostic_path() const {
            return editor_source_path.empty() ? canonical_path : editor_source_path;
        }

        std::filesystem::path navigation_path() const {
            if (!editor_source_path.empty()) return editor_source_path;
            if (imported_library_source || interface_only) return {};
            return canonical_path;
        }
    };

    class SourceFileTable {
      public:
        // The interner owner must outlive this table and all token buffers it stores.
        using Reader = std::function<std::shared_ptr<const std::string>(const std::filesystem::path&)>;
        explicit SourceFileTable(IdentifierTable& interner, Reader reader = {}, std::map<std::string, std::string> frontends = {}, GlobalDefines defines = native_defines(),
                                 std::map<std::string, std::string> interface_generators = {})
            : interner(interner), reader(std::move(reader)), defines(std::move(defines)), frontends(std::move(frontends)),
              interface_generators(std::move(interface_generators)) {}
        // Type-only target requirements may query the same environment used
        // to select source dependencies. These names do not introduce runtime
        // class layouts or storage.
        bool has_target_type(std::string_view name) const { return defines.contains(std::string(name)); }
        const GlobalDefines& target_defines() const { return defines; }
        bool has_interface_generator(const std::filesystem::path& path) const {
            return interface_generators.contains(path.extension().string());
        }
        bool has_foreign_frontend(const std::filesystem::path& path) const {
            return frontends.contains(path.extension().string()) || has_interface_generator(path);
        }

        static std::filesystem::path canonicalize(const std::filesystem::path& path) {
            return std::filesystem::weakly_canonical(std::filesystem::absolute(path));
        }

        // If a snapshot reader is present, it is the authority for existence as
        // well as contents (unsaved files and deleted overlays are supported).
        bool source_exists(const std::filesystem::path& canonical) const {
            if (reader) return static_cast<bool>(reader(canonical));
            std::error_code error;
            return std::filesystem::is_regular_file(canonical, error) && !error;
        }

        usize lexed_files() const noexcept { return lexed_file_count; }
        usize lexed_tokens() const noexcept { return lexed_token_count; }
        usize raw_lexical_passes() const noexcept { return raw_pass_count; }
        usize raw_cached_relexes() const noexcept { return raw_relex_count; }
        usize raw_cached_scanned_tokens() const noexcept { return raw_scanned_count; }
        usize raw_uncached_passes() const noexcept { return raw_uncached_count; }
        usize final_cached_hits() const noexcept { return final_cached_count; }
        usize final_uncached_passes() const noexcept { return final_uncached_count; }
        std::chrono::nanoseconds preprocessing_duration() const noexcept { return preprocess_duration; }
        std::chrono::nanoseconds lexing_duration() const noexcept { return lex_duration; }
        SourceFileTable(const SourceFileTable&) = delete;
        SourceFileTable& operator=(const SourceFileTable&) = delete;
        SourceFileTable(SourceFileTable&&) = delete;
        SourceFileTable& operator=(SourceFileTable&&) = delete;

        // A compiler worker may retain raw lexical caches across immutable snapshots.
        // Separate preprocessing and final token streams; never reuse semantic IDs.
        // Pure lexical registration metadata: no resolved file IDs, paths,
        // library choices or negative lookup results survive a revision.
        struct DirectiveSyntax {
            std::vector<usize> includes, import_starts, inherited_exports;
            usize retained_bytes() const {return (includes.capacity()+import_starts.capacity()+inherited_exports.capacity())*sizeof(usize);}
        };
        struct ModuleSyntax {
            std::vector<SourceFile::ModuleDefinition> definitions;
            usize retained_bytes() const {
                usize bytes=definitions.capacity()*sizeof(SourceFile::ModuleDefinition);
                for(const auto& item:definitions) {
                    bytes+=item.name.capacity()+item.modules.capacity()*sizeof(SourceFile::ModuleImport);
                    for(const auto& child:item.modules)bytes+=child.name.capacity();
                }
                return bytes;
            }
        };
        struct LexicalEntry {
            LexicalCache raw, final;
            std::shared_ptr<const DirectiveSyntax> directives;
            std::shared_ptr<const ModuleSyntax> modules;
            usize retained_bytes() const { return raw.retained_bytes() + final.retained_bytes()+
                (directives?sizeof(DirectiveSyntax)+directives->retained_bytes():0)+
                (modules?sizeof(ModuleSyntax)+modules->retained_bytes():0); }
        };
        using LexicalCaches = RetainedCache<LexicalEntry>;
        LexicalCaches* lexical_caches{};
        std::stop_token cancellation;
        void check_cancelled() const {
            if (cancellation.stop_requested()) throw std::runtime_error("compilation cancelled");
        }
        void seal_snapshot() { reader = {}; lexical_caches = nullptr; cancellation = {}; }
        SourceFile::ID add(const std::filesystem::path& path, std::string contents, bool already_preprocessed = false) {
            check_cancelled();
            std::error_code error;
            const std::filesystem::path absolute = std::filesystem::absolute(path, error);
            if (error) {
                throw std::filesystem::filesystem_error("Could not make a source path absolute", path, error);
            }
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(absolute, error);
            if (error) {
                throw std::filesystem::filesystem_error("Could not canonicalize a source path", absolute, error);
            }

            std::optional<LexicalEntry> cached;
            if (lexical_caches && !has_foreign_frontend(canonical) && contents.size() <= 1024 * 1024) {
                cached = lexical_caches->take(canonical);
                if (!cached) cached.emplace();
            } else if (lexical_caches) lexical_caches->remove(canonical);
            auto* cache = cached ? &*cached : nullptr;
            if (!already_preprocessed && !has_foreign_frontend(canonical)) {
                const auto started = std::chrono::steady_clock::now();
                try { contents = select_meta_dependencies(preprocess(contents, defines), interner, defines, cache ? &cache->raw : nullptr); }
                catch (const std::exception& e) { throw std::runtime_error(canonical.string() + ": "+e.what()); }
                preprocess_duration += std::chrono::steady_clock::now() - started;
                ++raw_pass_count;
                if (cache) {
                    const auto scanned = cache->raw.relexed_tokens();
                    if (scanned) ++raw_relex_count;
                    raw_scanned_count += scanned;
                } else ++raw_uncached_count;
            }
            if (const auto found = files_by_path.find(canonical); found != files_by_path.end()) {
                SourceFile& existing = get(found->second);
                if (existing.contents != contents) {
                    throw std::logic_error("A canonical source path cannot identify different source contents");
                }
                if (cached && !cancellation.stop_requested()) lexical_caches->insert(canonical, std::move(*cached));
                return found->second;
            }
            if (files.size() >= std::numeric_limits<u32>::max()) {
                throw std::overflow_error("Source file table exhausted");
            }

            const SourceFile::ID id{static_cast<u32>(files.size() + 1)};
            const auto lex_started = std::chrono::steady_clock::now();
            const bool foreign = has_foreign_frontend(canonical);
            if (cache) {
                if(!cache->final.matches(contents)) {cache->directives.reset();cache->modules.reset();}
                cache->final.update(contents);
            }
            TokenBuffer tokens = foreign ? TokenBuffer(interner) :
                cache ? cache->final.copy_tokens(interner) : lex(contents, interner);
            if (!foreign) {
                lex_duration += std::chrono::steady_clock::now() - lex_started;
                const auto scanned = cache ? cache->final.relexed_tokens() : tokens.size();
                if (scanned) ++lexed_file_count;
                if (!cache) ++final_uncached_count;
                else if (!scanned) ++final_cached_count;
                lexed_token_count += scanned;
            }
            files.push_back(std::make_unique<SourceFile>(SourceFile{id, canonical, std::move(contents), std::move(tokens), {}, {}, {}}));
            files.back()->foreign_source = foreign;
            files_by_path.emplace(canonical, id);
            if (cached && !cancellation.stop_requested()) lexical_caches->insert(canonical, std::move(*cached));
            return id;
        }

        SourceFile::ID load(const std::filesystem::path& path) {
            check_cancelled();
            std::error_code error;
            const std::filesystem::path absolute = std::filesystem::absolute(path, error);
            if (error) {
                throw std::filesystem::filesystem_error("Could not make a source path absolute", path, error);
            }
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(absolute, error);
            if (error) {
                throw std::filesystem::filesystem_error("Could not canonicalize a source path", absolute, error);
            }
            if (const auto found = files_by_path.find(canonical); found != files_by_path.end()) {
                return found->second;
            }

            if (reader) {
                if (auto contents = reader(canonical)) return add(canonical, *contents);
                throw std::filesystem::filesystem_error("Could not open source file", canonical,
                    std::make_error_code(std::errc::no_such_file_or_directory));
            }
            std::ifstream input(canonical, std::ios::binary);
            if (!input) {
                throw std::filesystem::filesystem_error("Could not open source file", canonical,
                    std::make_error_code(std::errc::no_such_file_or_directory));
            }
            std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            return add(canonical, std::move(contents));
        }

        SourceFile& get(SourceFile::ID id) {
            if (!id || id.index() >= files.size()) {
                throw std::out_of_range("Invalid source file identifier");
            }
            return *files[id.index()];
        }

        const SourceFile& get(SourceFile::ID id) const {
            if (!id || id.index() >= files.size()) {
                throw std::out_of_range("Invalid source file identifier");
            }
            return *files[id.index()];
        }

        const std::deque<std::unique_ptr<SourceFile>>& all() const noexcept { return files; }
        using ModuleMembers = std::vector<SourceFile::ID>;
        using ModuleMap = std::map<std::string, std::vector<ModuleMembers>>;
        ModuleMap library_modules;
        std::map<std::string, ModuleMap> library_scopes;
        using ModuleLocations = std::map<std::string, std::vector<SourceFile::EditorLocation>>;
        std::map<std::string, std::filesystem::path> library_navigation_paths;
        ModuleLocations library_module_locations;
        std::map<std::string, ModuleLocations> library_scope_locations;
        const std::vector<std::string>& library_dependencies() const noexcept { return libraries; }
        bool is_private_generated_library(const std::string& name) const {
            return std::find(private_generated_libraries.begin(), private_generated_libraries.end(), name) != private_generated_libraries.end();
        }
        void add_private_generated_library(std::string name) { private_generated_libraries.push_back(std::move(name)); }
        bool is_source_library(const std::string& name) const {return std::find(source_libraries.begin(), source_libraries.end(), name) != source_libraries.end();}
        void add_source_library(std::string name) { if (!is_source_library(name))source_libraries.push_back(std::move(name)); }
        void add_native_binding(std::string name) { if (std::find(native_bindings.begin(), native_bindings.end(), name) == native_bindings.end())native_bindings.push_back(std::move(name)); }
        const auto& native_binding_names() const {return native_bindings;}
        void add_library_dependency(std::string name) {
            if (std::find(libraries.begin(), libraries.end(), name) == libraries.end()) {
                libraries.push_back(std::move(name));
            }
        }
        std::optional<SourceFile::ID> find(const std::filesystem::path& canonical_path) const {
            const auto found = files_by_path.find(canonical_path);
            return found == files_by_path.end() ? std::nullopt : std::optional<SourceFile::ID>(found->second);
        }
        bool contains(SourceFile::ID id) const { return id && id.index() < files.size(); }
        IdentifierTable& identifier_table() noexcept { return interner; }
        const IdentifierTable& identifier_table() const noexcept { return interner; }
        usize size() const noexcept { return files.size(); }

        bool collect_semantic{};
        // Find an AST-marked declaration token, not another same-spelled occurrence.
        SourceSpan declaration_name(SourceSpan span, IdentifierTable::Symbol name, core::SemanticKind kind) const {
            if (!collect_semantic || !contains(span.file) || !name) return {};
            const auto& file = get(span.file);
            auto spelling = interner.find(name);
            const auto separator = spelling.rfind("::");
            if (separator != std::string_view::npos) spelling.remove_prefix(separator + 2);
            auto begin = std::lower_bound(file.tokens.begin(), file.tokens.end(), span.offset,
                [](const Token& token, usize offset) { return token.offset < offset; });
            for (auto cursor = begin; cursor != file.tokens.end() && cursor->offset < span.offset + span.length; ++cursor) {
                const auto& token = *cursor;
                auto it = file.semantic.find(token.offset);
                if (it != file.semantic.end() && it->second.declaration && it->second.kind == kind &&
                    token.kind == Token::Kind::identifier && interner.find(token.text) == spelling)
                    return {token.offset, token.length, span.file};
            }
            return {};
        }
        void mark(SourceSpan span, IdentifierTable::Symbol name, core::SemanticKind kind, bool declaration = false,
                  SourceSpan definition = {}, SourceSpan type_definition = {}) {
            if (!collect_semantic || !contains(span.file) || !name) return;
            auto& file = get(span.file);
            auto spelling = interner.find(name);
            auto separator = spelling.rfind("::");
            if (separator != std::string_view::npos) spelling.remove_prefix(separator + 2);
            auto begin = std::lower_bound(file.tokens.begin(), file.tokens.end(), span.offset,
                [](const Token& token, usize offset) { return token.offset < offset; });
            for (auto it = begin; it != file.tokens.end() && it->offset < span.offset + span.length; ++it) {
                if (it->kind == Token::Kind::identifier && interner.find(it->text) == spelling) {
                    auto old = file.semantic.find(it->offset);
                    // Resolution can revisit synthesized expressions or aliases.
                    // Refine only a real AST source occurrence, never an incidental
                    // same-spelled token in a compiler-generated expression span.
                    if (old == file.semantic.end() || old->second.declaration ||
                        old->second.kind == core::SemanticKind::namespace_name) continue;
                    if (kind == core::SemanticKind::method && old->second.kind != core::SemanticKind::method) continue;
                    if (kind == core::SemanticKind::property && old->second.kind != core::SemanticKind::property) continue;
                    const auto merge = [](SourceSpan& saved, bool& conflicting, SourceSpan next) {
                        if (!next.file || conflicting) return;
                        if (!saved.file) saved = next;
                        else if (saved.file != next.file || saved.offset != next.offset || saved.length != next.length) {
                            saved = {}; conflicting = true;
                        }
                    };
                    merge(old->second.definition, old->second.conflicting_definition, definition);
                    merge(old->second.type_definition, old->second.conflicting_type, type_definition);
                    old->second.kind = kind;
                    old->second.declaration = declaration;
                    return;
                }
            }
        }
        void mark_declared_type(SourceSpan name, SourceSpan type_definition) {
            if (!collect_semantic || !contains(name.file) || !type_definition.file) return;
            auto& marks = get(name.file).semantic;
            auto it = marks.find(name.offset);
            if (it == marks.end() || !it->second.declaration || it->second.conflicting_type) return;
            auto& target = it->second.type_definition;
            if (target.file && (target.file != type_definition.file || target.offset != type_definition.offset)) {
                target = {}; it->second.conflicting_type = true;
            } else target = type_definition;
        }

      private:
        IdentifierTable& interner;
        Reader reader;
        const GlobalDefines defines;
        std::map<std::string, std::string> frontends, interface_generators;
        usize lexed_file_count{};
        usize lexed_token_count{};
        std::chrono::nanoseconds lex_duration{};
        std::chrono::nanoseconds preprocess_duration{};
        usize raw_pass_count{};
        usize raw_relex_count{};
        usize raw_scanned_count{};
        usize raw_uncached_count{};
        usize final_cached_count{};
        usize final_uncached_count{};
        std::deque<std::unique_ptr<SourceFile>> files;
        std::unordered_map<std::filesystem::path, SourceFile::ID> files_by_path;
        std::vector<std::string> native_bindings;
        std::vector<std::string> libraries, source_libraries, private_generated_libraries;
    };

    inline std::string source_path_to_utf8(const std::filesystem::path& path) {
        const std::u8string utf8 = path.u8string();
        return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    }

    inline bool warning_suppressed(const SourceFileTable& files, const core::Warning& warning) {
        if (!files.contains(warning.span.file)) return false;
        const auto& file = files.get(warning.span.file);
        return std::any_of(file.warning_suppressions.begin(), file.warning_suppressions.end(),
            [&](const auto& suppression) {
                return suppression.identifier == core::warning_code(warning.code) &&
                    warning.span.offset >= suppression.begin && warning.span.offset < suppression.end;
            });
    }

    inline std::string render_source_diagnostics(const SourceFileTable& files, const core::Diagnostics& input,
                                                 core::DiagnosticOptions options = {}) {
        auto diagnostics = input;
        std::erase_if(diagnostics.warnings, [&](const auto& warning) {
            return warning_suppressed(files, warning);
        });
        if (options.format == core::DiagnosticFormat::json) {
            std::vector<core::DiagnosticSource> sources;
            sources.reserve(files.size());
            for (const auto& file_entry : files.all()) {
                const SourceFile& file = *file_entry;
                sources.push_back(core::DiagnosticSource{file.id, file.contents, source_path_to_utf8(file.diagnostic_path())});
            }
            return core::render_diagnostics_json(sources, diagnostics, options.failure_message);
        }

        if (files.all().empty()) {
            return core::render_diagnostics({}, {}, diagnostics, options);
        }

        std::vector<core::DiagnosticSource> diagnostic_sources;
        for (const auto& entry : files.all()) diagnostic_sources.push_back({entry->id, entry->contents, source_path_to_utf8(entry->diagnostic_path())});
        std::ostringstream output;
        const SourceFile::ID fallback_file = files.all().front()->id;
        bool rendered_text = false;
        for (const auto& file_entry : files.all()) {
            const SourceFile& file = *file_entry;
            core::Diagnostics local;
            for (const core::Error& error : diagnostics.errors) {
                const bool has_known_owner = files.contains(error.span().file);
                if ((!error.span().file || !has_known_owner) ? file.id == fallback_file : error.span().file == file.id) {
                    local.errors.push_back(error);
                }
            }
            for (const core::Warning& warning : diagnostics.warnings) {
                const bool has_known_owner = files.contains(warning.span.file);
                if ((!warning.span.file || !has_known_owner) ? file.id == fallback_file : warning.span.file == file.id) {
                    local.warnings.push_back(warning);
                }
            }
            for (const core::Information& information : diagnostics.information) {
                const bool has_known_owner = files.contains(information.span.file);
                if ((!information.span.file || !has_known_owner) ? file.id == fallback_file : information.span.file == file.id) {
                    local.information.push_back(information);
                }
            }
            if (!local.has_errors() && !local.has_warnings() && !local.has_information()) {
                continue;
            }

            if (rendered_text) {
                output << '\n';
            }
            output << core::render_diagnostics(file.contents, source_path_to_utf8(file.diagnostic_path()), local, options, file.highlights, diagnostic_sources);
            rendered_text = true;
        }
        if (!rendered_text && !options.failure_message.empty()) {
            const SourceFile& file = *files.all().front();
            output << core::render_diagnostics(file.contents, source_path_to_utf8(file.diagnostic_path()), diagnostics, options, file.highlights);
        }
        return output.str();
    }

} // namespace frontend

