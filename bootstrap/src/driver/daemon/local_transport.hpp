#pragma once
#include "driver/daemon/protocol.hpp"
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>

namespace driver::daemon {
class Connection {
public:
    class Impl;
    explicit Connection(std::unique_ptr<Impl> impl);
    ~Connection();
    Connection(Connection&&) noexcept;
    Connection& operator=(Connection&&) noexcept;
    Message receive(std::chrono::milliseconds timeout);
    void send(const Message& message, std::chrono::milliseconds timeout);
    void confirm(std::chrono::milliseconds timeout);
    void await_confirmation(std::chrono::milliseconds timeout);
    // Byte-stream operations for Content-Length framed LSP. A missing result
    // means timeout; zero bytes means the peer disconnected.
    std::optional<std::size_t> read_some(char* data, std::size_t size, std::chrono::milliseconds timeout);
    void write(std::string_view data, std::chrono::milliseconds timeout);
    static Connection connect(std::string_view mcp_workspace = {});
private:
    std::unique_ptr<Impl> impl;
};

class Listener {
public:
    explicit Listener(bool workspace = false, std::string_view mcp_workspace = {});
    ~Listener();
    std::optional<Connection> accept(std::chrono::milliseconds timeout);
    const std::filesystem::path& artifact_directory() const;
    std::string endpoint() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl;
};
}
