#pragma once

#include "types.hpp"

#include <array>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <utility>

namespace detail {

    inline constexpr u16 kInvalidTrieIndex = std::numeric_limits<u16>::max();
    inline constexpr usize kTrieAlphabetSize = 256;

    template <typename Value>
    struct TrieEntry {
        std::string_view key;
        Value value;
    };

    template <typename Value>
    struct TrieMatch {
        usize length = 0;
        Value value{};
        bool matched = false;
    };

} // namespace detail

template <typename Value, usize Capacity = 128>
class Trie {
    static_assert(Capacity > 1 && Capacity < std::numeric_limits<u16>::max());

    public:
    using Entry = detail::TrieEntry<Value>;
    using Match = detail::TrieMatch<Value>;

    constexpr Trie() = default;

    constexpr Trie(std::initializer_list<Entry> entries) {
        for (const Entry& entry : entries) {
            insert(entry.key, entry.value);
        }
    }

    [[nodiscard]] constexpr Match lookup_longest(std::string_view input) const noexcept {
        Match best{};
        u16 node_index = 0;
        for (usize index = 0; index < input.size(); ++index) {
            const unsigned char character = static_cast<unsigned char>(input[index]);
            const u16 child_index = find_child(node_index, character);
            if (child_index == detail::kInvalidTrieIndex) {
                break;
            }
            node_index = child_index;
            if (nodes_[node_index].terminal) {
                best.length = index + 1;
                best.value = nodes_[node_index].value;
                best.matched = true;
            }
        }
        return best;
    }

    [[nodiscard]] constexpr bool contains_exact(std::string_view input) const noexcept {
        const Match match = lookup_longest(input);
        return match.matched && match.length == input.size();
    }

    [[nodiscard]] constexpr bool starts_with(unsigned char character) const noexcept {
        return find_child(0, character) != detail::kInvalidTrieIndex;
    }

    [[nodiscard]] constexpr usize node_count() const noexcept { return node_count_; }

    private:
    struct Node {
        u16 first_edge = detail::kInvalidTrieIndex;
        Value value{};
        bool terminal = false;
    };

    struct Edge {
        unsigned char character = 0;
        u16 target = detail::kInvalidTrieIndex;
        u16 next = detail::kInvalidTrieIndex;
    };

    constexpr void insert(std::string_view key, Value value) {
        u16 node_index = 0;
        for (char raw_character : key) {
            const unsigned char character = static_cast<unsigned char>(raw_character);
            u16 child_index = find_child(node_index, character);
            if (child_index == detail::kInvalidTrieIndex) {
                if (node_count_ >= Capacity) {
                    throw "trie capacity exceeded";
                }
                child_index = static_cast<u16>(node_count_);
                ++node_count_;
                edges_[edge_count_] = Edge{
                    .character = character,
                    .target = child_index,
                    .next = nodes_[node_index].first_edge,
                };
                nodes_[node_index].first_edge = static_cast<u16>(edge_count_);
                ++edge_count_;
            }
            node_index = child_index;
        }
        nodes_[node_index].value = value;
        nodes_[node_index].terminal = true;
    }

    [[nodiscard]] constexpr u16 find_child(u16 node_index, unsigned char character) const noexcept {
        u16 edge_index = nodes_[node_index].first_edge;
        while (edge_index != detail::kInvalidTrieIndex) {
            const Edge& edge = edges_[edge_index];
            if (edge.character == character) {
                return edge.target;
            }
            edge_index = edge.next;
        }
        return detail::kInvalidTrieIndex;
    }

    std::array<Node, Capacity> nodes_{};
    std::array<Edge, Capacity - 1> edges_{};
    usize node_count_ = 1;
    usize edge_count_ = 0;
};

template <typename Value>
Trie(std::initializer_list<detail::TrieEntry<Value>>) -> Trie<Value>;

