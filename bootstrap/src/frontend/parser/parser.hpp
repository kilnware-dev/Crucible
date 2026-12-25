#pragma once

#include "frontend/parser/tree.hpp"
#include "frontend/token.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace frontend {

struct parse_failure {
    usize token_index{};
    std::vector<Token::Kind> expected;
    usize byte_offset{};
    std::string context;
    std::string detail;
};

struct ParserStatistics {
    std::uint64_t tokens = 0;
    std::uint64_t descent_files = 0;
    std::uint64_t descent_nodes = 0;

};

struct parse_result {
    syntax_tree tree;
    std::vector<syntax_node::ID> roots;
    std::optional<parse_failure> failure;
    ParserStatistics statistics;
};

// Parse a Cinnabar translation unit with the handwritten parser.
parse_result parse_source(const TokenBuffer& tokens);

} // namespace frontend
