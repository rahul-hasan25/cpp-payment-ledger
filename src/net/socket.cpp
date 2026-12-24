#include "net/socket.hpp"

#include <algorithm>
#include <csignal>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace ledger::net {

namespace {

void close_handle(SocketHandle handle) noexcept {
    if (handle == kInvalidSocket) {
        return;
    }
#ifdef _WIN32
    ::closesocket(handle);
#else
    ::close(handle);
#endif
}

std::string last_socket_error_text(const char* context) {
#ifdef _WIN32
    const int err = ::WSAGetLastError();
    return std::string(context) + " (WSA error " + std::to_string(err) + ")";
#else
    const int err = errno;
    return std::string(context) + " (errno " + std::to_string(err) + ": " + std::strerror(err) + ")";
#endif
}

struct AddrInfoDeleter {
    void operator()(addrinfo* ptr) const noexcept {
        if (ptr != nullptr) {
            ::freeaddrinfo(ptr);
        }
    }
};

using AddrInfoPtr = std::unique_ptr<addrinfo, AddrInfoDeleter>;

Result<AddrInfoPtr> resolve_tcp_addr(const std::string& host, uint16_t port, bool passive) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (passive) {
        hints.ai_flags = AI_PASSIVE;
    }

    const std::string port_str = std::to_string(port);
    const char* node = host.empty() ? nullptr : host.c_str();
    addrinfo* raw = nullptr;
    const int rc = ::getaddrinfo(node, port_str.c_str(), &hints, &raw);
    if (rc != 0) {
        return Result<AddrInfoPtr>::failure(
            ErrorCode::InternalError,
            "getaddrinfo failed for " + host + ":" + port_str
        );
    }
    return Result<AddrInfoPtr>::success(AddrInfoPtr(raw));
}

}  // namespace

void shutdown_socket_handle(SocketHandle handle) noexcept {
    if (handle == kInvalidSocket) {
        return;
    }
#ifdef _WIN32
    ::shutdown(handle, SD_BOTH);
#else
    ::shutdown(handle, SHUT_RDWR);
#endif
}

SocketRuntime::SocketRuntime() {
#ifdef _WIN32
    WSADATA wsa_data{};
    const int rc = ::WSAStartup(MAKEWORD(2, 2), &wsa_data);
    if (rc != 0) {
        error_message_ = "WSAStartup failed with error " + std::to_string(rc);
        initialized_ = false;
        return;
    }
    initialized_ = true;
#else
    std::signal(SIGPIPE, SIG_IGN);
    initialized_ = true;
#endif
}

SocketRuntime::~SocketRuntime() {
#ifdef _WIN32
    if (initialized_) {
        ::WSACleanup();
    }
#endif
}

TcpSocket::TcpSocket(SocketHandle handle) noexcept
    : handle_(handle) {}

TcpSocket::~TcpSocket() {
    close();
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept
    : handle_(std::exchange(other.handle_, kInvalidSocket)) {}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = std::exchange(other.handle_, kInvalidSocket);
    }
    return *this;
}

SocketHandle TcpSocket::release() noexcept {
    return std::exchange(handle_, kInvalidSocket);
}

void TcpSocket::reset(SocketHandle handle) noexcept {
    if (handle_ != handle) {
        close();
        handle_ = handle;
    }
}

void TcpSocket::close() noexcept {
    if (handle_ != kInvalidSocket) {
        close_handle(handle_);
        handle_ = kInvalidSocket;
    }
}

void TcpSocket::shutdown_both() noexcept {
    shutdown_socket_handle(handle_);
}

Result<TcpSocket> TcpSocket::create_listener(const std::string& host, uint16_t port, int backlog) {
    auto addr_res = resolve_tcp_addr(host, port, true);
    if (!addr_res) {
        return Result<TcpSocket>::failure(addr_res.error());
    }

    std::string last_err = "no suitable IPv4 address found";
    for (addrinfo* rp = addr_res.value().get(); rp != nullptr; rp = rp->ai_next) {
        const SocketHandle fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == kInvalidSocket) {
            last_err = last_socket_error_text("socket");
            continue;
        }
        TcpSocket sock(fd);

#ifdef _WIN32
        // Prevent local port hijacking on Windows (SO_REUSEADDR allows dual binds on Win32).
        const int exclusive = 1;
        if (::setsockopt(
                sock.get(),
                SOL_SOCKET,
                SO_EXCLUSIVEADDRUSE,
                reinterpret_cast<const char*>(&exclusive),
                static_cast<int>(sizeof(exclusive))
            ) != 0) {
            last_err = last_socket_error_text("setsockopt(SO_EXCLUSIVEADDRUSE)");
            continue;
        }
#else
        const int reuse = 1;
        if (::setsockopt(sock.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
            last_err = last_socket_error_text("setsockopt(SO_REUSEADDR)");
            continue;
        }
#endif

#ifdef _WIN32
        const int addrlen = static_cast<int>(rp->ai_addrlen);
#else
        const socklen_t addrlen = rp->ai_addrlen;
#endif
        if (::bind(sock.get(), rp->ai_addr, addrlen) != 0) {
            last_err = last_socket_error_text("bind");
            continue;
        }
        if (::listen(sock.get(), backlog) != 0) {
            last_err = last_socket_error_text("listen");
            continue;
        }
        return Result<TcpSocket>::success(std::move(sock));
    }

    return Result<TcpSocket>::failure(ErrorCode::InternalError, last_err);
}

Result<TcpSocket> TcpSocket::connect_tcp(const std::string& host, uint16_t port) {
    auto addr_res = resolve_tcp_addr(host, port, false);
    if (!addr_res) {
        return Result<TcpSocket>::failure(addr_res.error());
    }

    std::string last_err = "connection failed";
    for (addrinfo* rp = addr_res.value().get(); rp != nullptr; rp = rp->ai_next) {
        const SocketHandle fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == kInvalidSocket) {
            last_err = last_socket_error_text("socket");
            continue;
        }
        TcpSocket sock(fd);

#ifdef _WIN32
        const int addrlen = static_cast<int>(rp->ai_addrlen);
#else
        const socklen_t addrlen = rp->ai_addrlen;
#endif
        if (::connect(sock.get(), rp->ai_addr, addrlen) != 0) {
            last_err = last_socket_error_text("connect");
            continue;
        }
        return Result<TcpSocket>::success(std::move(sock));
    }

    return Result<TcpSocket>::failure(ErrorCode::InternalError, last_err);
}

Result<void> TcpSocket::set_recv_timeout(int timeout_ms) const {
    if (!is_valid()) {
        return Result<void>::failure(ErrorCode::InternalError, "set_recv_timeout on invalid socket");
    }
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
#ifdef _WIN32
    const DWORD tv = static_cast<DWORD>(timeout_ms);
    if (::setsockopt(
            handle_,
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char*>(&tv),
            static_cast<int>(sizeof(tv))
        ) != 0) {
        return Result<void>::failure(ErrorCode::InternalError, last_socket_error_text("setsockopt(SO_RCVTIMEO)"));
    }
#else
    struct timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (::setsockopt(handle_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return Result<void>::failure(ErrorCode::InternalError, last_socket_error_text("setsockopt(SO_RCVTIMEO)"));
    }
#endif
    return Result<void>::success();
}

Result<uint16_t> TcpSocket::local_port() const {
    if (!is_valid()) {
        return Result<uint16_t>::failure(ErrorCode::InternalError, "local_port on invalid socket");
    }
    sockaddr_in addr{};
    socklen_t len = static_cast<socklen_t>(sizeof(addr));
    if (::getsockname(handle_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return Result<uint16_t>::failure(ErrorCode::InternalError, last_socket_error_text("getsockname"));
    }
    return Result<uint16_t>::success(static_cast<uint16_t>(ntohs(addr.sin_port)));
}

WaitStatus TcpSocket::wait_readable(int timeout_ms) const noexcept {
    if (!is_valid()) {
        return WaitStatus::Error;
    }
#ifdef _WIN32
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(handle_, &read_fds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int rc = ::select(0, &read_fds, nullptr, nullptr, &tv);
    if (rc > 0) {
        return WaitStatus::Ready;
    }
    if (rc == 0) {
        return WaitStatus::Timeout;
    }
    return WaitStatus::Error;
#else
    struct pollfd pfd{};
    pfd.fd = handle_;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc > 0) {
        return WaitStatus::Ready;
    }
    if (rc == 0) {
        return WaitStatus::Timeout;
    }
    if (errno == EINTR) {
        return WaitStatus::Timeout;
    }
    return WaitStatus::Error;
#endif
}

Result<TcpSocket> TcpSocket::accept_client() const {
    if (!is_valid()) {
        return Result<TcpSocket>::failure(ErrorCode::InternalError, "accept on invalid socket");
    }
    sockaddr_storage client_addr{};
    socklen_t addr_len = static_cast<socklen_t>(sizeof(client_addr));
    const SocketHandle fd = ::accept(handle_, reinterpret_cast<sockaddr*>(&client_addr), &addr_len);
    if (fd == kInvalidSocket) {
        return Result<TcpSocket>::failure(ErrorCode::InternalError, last_socket_error_text("accept"));
    }
    return Result<TcpSocket>::success(TcpSocket(fd));
}

Result<void> TcpSocket::send_all(std::string_view data) const {
    if (!is_valid()) {
        return Result<void>::failure(ErrorCode::InternalError, "send_all on invalid socket");
    }
    std::size_t total_sent = 0;
    constexpr std::size_t kMaxChunk = 65536;
    while (total_sent < data.size()) {
        const std::size_t remaining = data.size() - total_sent;
        const std::size_t to_send = std::min(remaining, kMaxChunk);
#ifdef _WIN32
        const int sent = ::send(
            handle_,
            data.data() + total_sent,
            static_cast<int>(to_send),
            0
        );
        if (sent == SOCKET_ERROR) {
            if (::WSAGetLastError() == WSAEINTR) {
                continue;
            }
            return Result<void>::failure(ErrorCode::InternalError, last_socket_error_text("send"));
        }
#else
#ifdef MSG_NOSIGNAL
        constexpr int kFlags = MSG_NOSIGNAL;
#else
        constexpr int kFlags = 0;
#endif
        const ssize_t sent = ::send(handle_, data.data() + total_sent, to_send, kFlags);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return Result<void>::failure(ErrorCode::InternalError, last_socket_error_text("send"));
        }
#endif
        if (sent == 0) {
            return Result<void>::failure(ErrorCode::InternalError, "send returned 0 bytes");
        }
        total_sent += static_cast<std::size_t>(sent);
    }
    return Result<void>::success();
}

RecvStatus TcpSocket::recv_some(char* buffer, std::size_t capacity, std::size_t& bytes_read) const noexcept {
    bytes_read = 0;
    if (!is_valid() || buffer == nullptr || capacity == 0) {
        return RecvStatus::Error;
    }
    const std::size_t max_len = std::min(capacity, static_cast<std::size_t>(std::numeric_limits<int>::max()));
#ifdef _WIN32
    const int rc = ::recv(handle_, buffer, static_cast<int>(max_len), 0);
    if (rc > 0) {
        bytes_read = static_cast<std::size_t>(rc);
        return RecvStatus::Data;
    }
    if (rc == 0) {
        return RecvStatus::Eof;
    }
    const int err = ::WSAGetLastError();
    if (err == WSAETIMEDOUT) {
        return RecvStatus::Timeout;
    }
    return RecvStatus::Error;
#else
    while (true) {
        const ssize_t rc = ::recv(handle_, buffer, max_len, 0);
        if (rc > 0) {
            bytes_read = static_cast<std::size_t>(rc);
            return RecvStatus::Data;
        }
        if (rc == 0) {
            return RecvStatus::Eof;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return RecvStatus::Timeout;
        }
        return RecvStatus::Error;
    }
#endif
}

}  // namespace ledger::net
