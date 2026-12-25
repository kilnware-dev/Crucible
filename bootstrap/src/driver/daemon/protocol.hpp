#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace driver::daemon {
// Fixed little-endian lengths, bounded binary fields, and a versioned frame.
// A connection carries one request and one response; no native pointers.
inline constexpr std::uint32_t protocol_version = 1;
inline constexpr std::size_t max_frame = 8 * 1024 * 1024;
inline constexpr std::size_t max_fields = 64;

struct Message {
    std::uint64_t id{};
    std::vector<std::string> fields;
};

inline void put_u64(std::string& out, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) out.push_back(static_cast<char>((value >> (i * 8)) & 255));
}

inline std::uint64_t get_u64(std::string_view& in) {
    if (in.size() < 8) throw std::runtime_error("truncated daemon message");
    std::uint64_t value{};
    for (unsigned i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[i])) << (i * 8);
    in.remove_prefix(8);
    return value;
}

inline std::string encode(const Message& message) {
    if (message.fields.size() > max_fields) throw std::runtime_error("too many message fields");
    std::string data;
    put_u64(data, protocol_version);
    put_u64(data, message.id);
    put_u64(data, message.fields.size());
    for (const auto& field : message.fields) {
        if (field.size() > max_frame || data.size() + 8 + field.size() > max_frame)
            throw std::runtime_error("daemon frame too large");
        put_u64(data, field.size());
        data += field;
    }
    return data;
}

inline Message decode(std::string_view data) {
    if (get_u64(data) != protocol_version) throw std::runtime_error("incompatible daemon protocol version");
    Message message;
    message.id = get_u64(data);
    auto count = get_u64(data);
    if (count > max_fields) throw std::runtime_error("too many message fields");
    for (std::uint64_t i = 0; i < count; ++i) {
        auto size = get_u64(data);
        if (size > data.size()) throw std::runtime_error("truncated daemon field");
        message.fields.emplace_back(data.substr(0, static_cast<std::size_t>(size)));
        data.remove_prefix(static_cast<std::size_t>(size));
    }
    if (!data.empty()) throw std::runtime_error("trailing bytes in daemon message");
    return message;
}
}
