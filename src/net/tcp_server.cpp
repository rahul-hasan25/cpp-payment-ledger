#include "net/tcp_server.hpp"
#include "net/line_reader.hpp"
#include "protocol/formatter.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <utility>

namespace ledger::net {

namespace {

std::size_t resolve_default_threads() noexcept {
    const unsigned int hw = std::thread::hardware_concurrency();
    return std::max<std::size_t>(4, static_cast<std::size_t>(hw));
}

}  // namespace

TcpServer::TcpServer(ServerConfig config, LedgerEngine& engine)
    : config_(std::move(config)), dispatcher_(engine) {
    if (config_.worker_threads == 0) {
        config_.worker_threads = resolve_default_threads();
    }
    if (config_.max_connections == 0) {
        config_.max_connections = config_.worker_threads;
    }
    if (config_.accept_poll_ms <= 0) {
        config_.accept_poll_ms = 200;
    }
}

TcpServer::~TcpServer() {
    stop();
}

Result<void> TcpServer::start() {
    if (running_.load()) {
        return Result<void>::failure(ErrorCode::InternalError, "server already running");
    }

    auto listener_res = TcpSocket::create_listener(config_.host, config_.port);
    if (!listener_res) {
        return Result<void>::failure(listener_res.error());
    }
    listen_socket_ = std::move(listener_res.value());

    auto port_res = listen_socket_.local_port();
    if (!port_res) {
        listen_socket_.close();
        return Result<void>::failure(port_res.error());
    }
    bound_port_ = port_res.value();

    stop_requested_.store(false);
    pool_ = std::make_unique<ThreadPool>(config_.worker_threads);
    running_.store(true);
    accept_thread_ = std::thread([this]() { accept_loop(); });
    return Result<void>::success();
}

void TcpServer::stop() {
    if (!running_.exchange(false) && !accept_thread_.joinable() && !pool_) {
        return;
    }

    // 1. Signal loops to exit.
    stop_requested_.store(true);

    // 2. Join accept thread (wakes within accept_poll_ms) and close listener.
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    listen_socket_.close();

    // 3. Issue non-blocking kernel shutdown on active client sockets under leaf lock.
    //    Workers retain sole ownership of TcpSocket and unregister before closing.
    {
        std::lock_guard<std::mutex> lock(active_clients_mutex_);
        for (const auto& [conn_id, handle] : active_clients_) {
            (void)conn_id;
            shutdown_socket_handle(handle);
        }
    }

    // 4. Join all worker threads cleanly.
    if (pool_) {
        pool_->shutdown();
        pool_.reset();
    }
}

void TcpServer::accept_loop() {
    while (!stop_requested_.load()) {
        const WaitStatus status = listen_socket_.wait_readable(config_.accept_poll_ms);
        if (status == WaitStatus::Timeout) {
            continue;
        }
        if (status == WaitStatus::Error) {
            if (stop_requested_.load()) {
                break;
            }
            continue;
        }

        auto client_res = listen_socket_.accept_client();
        if (!client_res) {
            if (stop_requested_.load()) {
                break;
            }
            continue;
        }

        TcpSocket client = std::move(client_res.value());
        const uint64_t conn_id = next_conn_id_.fetch_add(1);
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(active_clients_mutex_);
            if (!stop_requested_.load() && active_clients_.size() < config_.max_connections) {
                active_clients_.emplace(conn_id, client.get());
                accepted = true;
            }
        }

        if (!accepted) {
            if (!stop_requested_.load()) {
                (void)client.send_all(
                    protocol::format_error(Error{ErrorCode::ServerBusy, "maximum connections reached"})
                );
            }
            client.close();
            continue;
        }

        auto shared_client = std::make_shared<TcpSocket>(std::move(client));
        const bool enqueued = pool_->enqueue([this, conn_id, shared_client]() {
            handle_client(conn_id, std::move(*shared_client));
        });
        if (!enqueued) {
            unregister_client(conn_id);
            shared_client->close();
        }
    }
}

void TcpServer::unregister_client(uint64_t conn_id) noexcept {
    std::lock_guard<std::mutex> lock(active_clients_mutex_);
    active_clients_.erase(conn_id);
}

void TcpServer::handle_client(uint64_t conn_id, TcpSocket client) {
    struct UnregisterGuard {
        TcpServer& server;
        uint64_t id;
        ~UnregisterGuard() {
            server.unregister_client(id);
        }
    };

    // Declaration order guarantees guard unregisters conn_id BEFORE `client` closes on exit!
    // Since `client` is a parameter, put unregister before explicit close() at function exit.
    UnregisterGuard guard{*this, conn_id};

    (void)client.set_recv_timeout(config_.client_idle_timeout_ms);

    LineReader reader;
    std::array<char, 4096> recv_buf{};
    bool keep_open = true;
    const int poll_slice_ms = std::max(10, std::min(config_.accept_poll_ms, 200));
    auto last_activity = std::chrono::steady_clock::now();

    while (keep_open && !stop_requested_.load()) {
        // Drain any already-buffered coalesced lines before calling recv().
        bool need_more = false;
        while (keep_open && !stop_requested_.load()) {
            const LineResult next = reader.next_line();
            if (next.status == LineStatus::NeedMoreData) {
                need_more = true;
                break;
            }
            if (next.status == LineStatus::LineTooLong) {
                (void)client.send_all(
                    protocol::format_error(Error{ErrorCode::LineTooLong, "line exceeds maximum length of 4096 bytes"})
                );
                keep_open = false;
                break;
            }
            if (next.status == LineStatus::InvalidRequest) {
                (void)client.send_all(
                    protocol::format_error(Error{ErrorCode::InvalidRequest, "request contains embedded NUL byte"})
                );
                keep_open = false;
                break;
            }

            const protocol::DispatchResult result = dispatcher_.dispatch_line(next.line);
            if (!client.send_all(result.wire_response)) {
                keep_open = false;
                break;
            }
            if (result.close_connection) {
                keep_open = false;
                break;
            }
        }

        if (!keep_open || !need_more || stop_requested_.load()) {
            break;
        }

        // Poll in short slices so stop() wakes workers within poll_slice_ms on Winsock2 & POSIX
        // without relying on shutdown() aborting a blocking recv() on the calling socket.
        bool readable = false;
        while (!stop_requested_.load()) {
            const WaitStatus wait_status = client.wait_readable(poll_slice_ms);
            if (wait_status == WaitStatus::Ready) {
                readable = true;
                break;
            }
            if (wait_status == WaitStatus::Error) {
                break;
            }
            if (config_.client_idle_timeout_ms > 0) {
                const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - last_activity
                ).count();
                if (elapsed_ms >= config_.client_idle_timeout_ms) {
                    break;
                }
            }
        }

        if (!readable || stop_requested_.load()) {
            break;
        }

        std::size_t bytes_read = 0;
        const RecvStatus recv_status = client.recv_some(recv_buf.data(), recv_buf.size(), bytes_read);
        if (recv_status == RecvStatus::Data) {
            last_activity = std::chrono::steady_clock::now();
            reader.feed(recv_buf.data(), bytes_read);
            continue;
        }
        // Eof, Timeout, or Error exits this client session cleanly.
        break;
    }

    // Unregister BEFORE closing socket handle to eliminate fd-recycling race with stop().
    unregister_client(conn_id);
    client.close();
}

}  // namespace ledger::net
