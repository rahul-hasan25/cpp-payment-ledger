#pragma once

#include "common/error.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

namespace ledger::net {

#ifdef _WIN32
using SocketHandle = SOCKET;
inline constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalidSocket = -1;
#endif

enum class RecvStatus {
    Data,
    Eof,
    Timeout,
    Error,
};

enum class WaitStatus {
    Ready,
    Timeout,
    Error,
};

// Non-owning kernel shutdown used strictly by TcpServer while owner keeps socket open.
void shutdown_socket_handle(SocketHandle handle) noexcept;

class SocketRuntime {
public:
    SocketRuntime();
    ~SocketRuntime();

    SocketRuntime(const SocketRuntime&) = delete;
    SocketRuntime& operator=(const SocketRuntime&) = delete;
    SocketRuntime(SocketRuntime&&) = delete;
    SocketRuntime& operator=(SocketRuntime&&) = delete;

    bool ok() const noexcept {
        return initialized_;
    }

    const std::string& error_message() const noexcept {
        return error_message_;
    }

private:
    bool initialized_ = false;
    std::string error_message_;
};

class TcpSocket {
public:
    TcpSocket() noexcept = default;
    explicit TcpSocket(SocketHandle handle) noexcept;
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;

    static Result<TcpSocket> create_listener(const std::string& host, uint16_t port, int backlog = 64);
    static Result<TcpSocket> connect_tcp(const std::string& host, uint16_t port);

    SocketHandle get() const noexcept {
        return handle_;
    }

    bool is_valid() const noexcept {
        return handle_ != kInvalidSocket;
    }

    explicit operator bool() const noexcept {
        return is_valid();
    }

    SocketHandle release() noexcept;
    void reset(SocketHandle handle = kInvalidSocket) noexcept;
    void close() noexcept;
    void shutdown_both() noexcept;

    Result<void> set_recv_timeout(int timeout_ms) const;
    Result<uint16_t> local_port() const;
    WaitStatus wait_readable(int timeout_ms) const noexcept;
    Result<TcpSocket> accept_client() const;

    Result<void> send_all(std::string_view data) const;
    RecvStatus recv_some(char* buffer, std::size_t capacity, std::size_t& bytes_read) const noexcept;

private:
    SocketHandle handle_ = kInvalidSocket;
};

}  // namespace ledger::net
