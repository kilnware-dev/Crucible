#pragma once

#include "core/types.hpp"
#include "core/source_span.hpp"

#include <deque>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace core {

template <typename Category, typename... Payloads>
class TypedPool {
public:
    using ID = typename Category::ID;

    template <typename T>
    static consteval usize type_index() {
        static_assert((std::is_same_v<T, Payloads> || ...), "Payload type is not registered in this pool");

        usize index = 0;
        static_cast<void>(((std::is_same_v<T, Payloads> || (++index, false)) || ...));
        return index;
    }

    template <typename T>
    static typename Category::Kind kind() {
        return typename Category::Kind{static_cast<u32>(type_index<T>() + 1)};
    }

    template <typename T>
    std::deque<T>& pool() {
        return std::get<type_index<T>()>(pools);
    }

    template <typename T>
    const std::deque<T>& pool() const {
        return std::get<type_index<T>()>(pools);
    }

    template <typename T, typename... Arguments>
    ID emplace(SourceSpan span, Arguments&&... arguments) {
        std::deque<T>& storage = pool<T>();
        if (storage.size() >= std::numeric_limits<u32>::max()) {
            throw std::overflow_error("AST payload pool exhausted");
        }

        storage.emplace_back(std::forward<Arguments>(arguments)...);
        return ID{kind<T>(), typename Category::Index{static_cast<u32>(storage.size())}, span};
    }

    template <typename T>
    T& get(ID id) {
        validate<T>(id);
        return pool<T>().at(id.index.index());
    }

    template <typename T>
    const T& get(ID id) const {
        validate<T>(id);
        return pool<T>().at(id.index.index());
    }

    template <typename Visitor>
    bool visit(ID id, Visitor&& visitor) {
        if (!contains(id)) return false;
        usize position=0;
        return std::apply([&](auto&... pool) {
            return ((position++ == id.kind.index() && visitor(pool.at(id.index.index()))) || ...);
        },pools);
    }

    usize storage_bytes() const noexcept {
        return std::apply([](const auto&... pool) {
            return (usize{} + ... + (pool.size()*sizeof(typename std::remove_cvref_t<decltype(pool)>::value_type)));
        },pools);
    }

    bool contains(ID id) const noexcept {
        if (!id.kind || !id.index || id.kind.index() >= sizeof...(Payloads)) {
            return false;
        }
        usize position = 0;
        return std::apply([&](const auto&... pool) {
            return ((position++ == id.kind.index() && id.index.index() < pool.size()) || ...);
        }, pools);
    }

private:
    template <typename T>
    static void validate(ID id) {
        if (!id.kind || !id.index || id.kind.index() != type_index<T>()) {
            throw std::invalid_argument("AST ID does not identify the requested payload type");
        }
    }

    std::tuple<std::deque<Payloads>...> pools;
};

} // namespace core
