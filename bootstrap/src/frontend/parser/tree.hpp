#pragma once

#include "frontend/parser/node.hpp"

#include <span>
#include <vector>
#include <stdexcept>

namespace frontend {

struct split_position {
    usize token_index;
    Token::Kind remainder;
};

struct source_position {
    usize token_index;
    usize byte_offset;
};

// A borrowed reference to an actual syntax node. No production, capture,
// or separately allocated match data is needed when traversing the tree.
struct syntax_child {
    syntax_node::ID id;
    const syntax_node& value;

    bool is_token() const { return value.kind == syntax_kind::token; }
    usize begin() const { return value.begin; }
    usize end() const { return value.end; }
};

class syntax_children {
public:
    syntax_children(std::span<const syntax_node::ID> ids, const std::vector<syntax_node>& nodes)
        : ids(ids), nodes(nodes) {}

    usize size() const { return ids.size(); }
    bool empty() const { return ids.empty(); }
    syntax_child operator[](usize i) const {
        auto id = ids[i];
        return {id, nodes.at(id.index())};
    }
    syntax_child at(usize i) const {
        if (i >= size()) throw std::out_of_range("syntax child index");
        return (*this)[i];
    }
    syntax_child front() const { return at(0); }
    syntax_child back() const { return at(size() - 1); }

    struct iterator {
        const syntax_children* view;
        usize index;
        syntax_child operator*() const { return (*view)[index]; }
        iterator& operator++() { ++index; return *this; }
        bool operator!=(const iterator& other) const { return index != other.index; }
    };
    iterator begin() const { return {this, 0}; }
    iterator end() const { return {this, size()}; }

private:
    std::span<const syntax_node::ID> ids;
    const std::vector<syntax_node>& nodes;
};

struct syntax_tree {
    std::vector<syntax_node::ID> edges;
    std::vector<syntax_node> nodes;
    usize token_count{};
    std::vector<split_position> split_positions;
    struct WarningSuppression {
        usize identifier_token;
        usize begin_token;
        usize end_token;
    };
    std::vector<WarningSuppression> warning_suppressions;
    // The target stays the existing declaration syntax node; attributes are
    // parsed expression subtrees, not an extra layer around that declaration.
    struct Attribute {
        syntax_node::ID target;
        syntax_node::ID syntax;
        syntax_node::ID key;
        syntax_node::ID value; // Invalid for an attribute with no value expression.
    };
    std::vector<Attribute> attributes;

    const syntax_node& get(syntax_node::ID id) const { return nodes.at(id.index()); }

    std::span<const syntax_node::ID> child_ids(syntax_node::ID id) const {
        const auto& node = get(id);
        return std::span<const syntax_node::ID>(edges).subspan(node.first_child, node.child_count);
    }
    syntax_children children(syntax_node::ID id) const {
        return {child_ids(id), nodes};
    }

    source_position position(usize value) const {
        if (value <= token_count) return {value, 0};
        return {split_positions.at(value - token_count - 1).token_index, 1};
    }
};

} // namespace frontend
