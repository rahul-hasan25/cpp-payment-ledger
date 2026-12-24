#pragma once

#include "common/error.hpp"
#include "engine/ledger_engine.hpp"
#include "net/socket.hpp"
#include "net/thread_pool.hpp"
#include "protocol/command_dispatcher.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace ledger::net {

struct ServerConfig {
    std::string host = "127.0.0.1";
    uint16_t port = 9090;
    std::size_t worker_threads = 0;   // 0 -> max(4, hardware_concurrency)
    std::size_t max_connections = 0;  // 0 -> worker_threads
    int client_idle_timeout_ms = 60000;
    int accept_poll_ms = 200;
};

class TcpServer {
public:
    TcpServer(ServerConfig config, LedgerEngine& engine);
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;
    TcpServer(TcpServer&&) = delete;
    TcpServer& operator=(TcpServer&&) = delete;

    Result<void> start();
    void stop();

    bool is_running() const noexcept {
        return running_.load();
    }

    uint16_t bound_port() const noexcept {
        return bound_port_;
    }

    std::size_t worker_threads() const noexcept {
        return config_.worker_threads;
    }

    std::size_t max_connections() const noexcept {
        return config_.max_connections;
    }

private:
    void accept_loop();
    void handle_client(uint64_t conn_id, TcpSocket client);
    void unregister_client(uint64_t conn_id) noexcept;

    ServerConfig config_;
    protocol::CommandDispatcher dispatcher_;

    TcpSocket listen_socket_;
    uint16_t bound_port_ = 0;

    std::unique_ptr<ThreadPool> pool_;
    std::thread accept_thread_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> next_conn_id_{1};

    // Leaf lock: never held during send/recv/closesocket or nested with engine/pool locks.
    // Workers unregister before TcpSocket destruction so shutdown_socket_handle is always safe.
    std::mutex active_clients_mutex_;
    std::unordered_map<uint64_t, SocketHandle> active_clients_;
};

}  // namespace ledger::net
