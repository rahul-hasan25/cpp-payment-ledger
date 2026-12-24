#include "common/types.hpp"
#include "engine/ledger_engine.hpp"
#include "net/socket.hpp"
#include "net/tcp_server.hpp"
#include "storage/sqlite_ledger_repository.hpp"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

volatile std::sig_atomic_t g_stop_signal = 0;

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_stop_signal = 1;
        return TRUE;
    }
    return FALSE;
}
#else
void posix_signal_handler(int /*signum*/) {
    g_stop_signal = 1;
}
#endif

bool parse_int64_arg(std::string_view text, int64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return false;
    }
    out = value;
    return true;
}

void print_usage(const char* prog) {
    std::cout
        << "Usage: " << prog << " [options]\n"
        << "  --host <addr>            Bind address (default: 127.0.0.1)\n"
        << "  --port <port>            TCP port (default: 9090)\n"
        << "  --db <path>              SQLite DB path (default: ledger.db)\n"
        << "  --threads <n>            ThreadPool worker count (default: max(4, cores))\n"
        << "  --max-conn <n>           Max concurrent clients (default: threads)\n"
        << "  --aml-threshold <minor>  High-amount flag threshold (default: 100000)\n"
        << "  --aml-max-tx <n>         Max transfers per window before flag (default: 5)\n"
        << "  --aml-window-sec <sec>   AML sliding window seconds (default: 60)\n"
        << "  --help                   Show this help message\n";
}

struct CliOptions {
    ledger::EngineConfig engine;
    ledger::net::ServerConfig server;
    bool show_help = false;
};

bool parse_cli(int argc, char* argv[], CliOptions& opts, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            opts.show_help = true;
            return true;
        }
        auto next_val = [&](std::string_view& out) -> bool {
            if (i + 1 >= argc) {
                error = "missing value for " + std::string(arg);
                return false;
            }
            out = std::string_view(argv[++i]);
            return true;
        };

        std::string_view val;
        if (arg == "--host") {
            if (!next_val(val)) return false;
            opts.server.host = std::string(val);
        } else if (arg == "--port") {
            if (!next_val(val)) return false;
            int64_t p = 0;
            if (!parse_int64_arg(val, p) || p < 0 || p > 65535) {
                error = "invalid --port value (expected 0..65535)";
                return false;
            }
            opts.server.port = static_cast<uint16_t>(p);
        } else if (arg == "--db") {
            if (!next_val(val)) return false;
            opts.engine.db_path = std::string(val);
        } else if (arg == "--threads") {
            if (!next_val(val)) return false;
            int64_t n = 0;
            if (!parse_int64_arg(val, n) || n < 1 || n > 1024) {
                error = "invalid --threads value (expected 1..1024)";
                return false;
            }
            opts.server.worker_threads = static_cast<std::size_t>(n);
        } else if (arg == "--max-conn") {
            if (!next_val(val)) return false;
            int64_t n = 0;
            if (!parse_int64_arg(val, n) || n < 1 || n > 4096) {
                error = "invalid --max-conn value (expected 1..4096)";
                return false;
            }
            opts.server.max_connections = static_cast<std::size_t>(n);
        } else if (arg == "--aml-threshold") {
            if (!next_val(val)) return false;
            int64_t n = 0;
            if (!parse_int64_arg(val, n)) {
                error = "invalid --aml-threshold value";
                return false;
            }
            opts.engine.high_amount_threshold_minor = n;
        } else if (arg == "--aml-max-tx") {
            if (!next_val(val)) return false;
            int64_t n = 0;
            if (!parse_int64_arg(val, n) || n < 1) {
                error = "invalid --aml-max-tx value (expected >= 1)";
                return false;
            }
            opts.engine.max_tx_per_window = n;
        } else if (arg == "--aml-window-sec") {
            if (!next_val(val)) return false;
            int64_t n = 0;
            if (!parse_int64_arg(val, n) || n < 1 || n > (std::numeric_limits<int64_t>::max() / 1000)) {
                error = "invalid --aml-window-sec value";
                return false;
            }
            opts.engine.velocity_window_ms = n * 1000;
        } else {
            error = "unknown option: " + std::string(arg);
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    CliOptions opts;
    std::string parse_err;
    if (!parse_cli(argc, argv, opts, parse_err)) {
        std::cerr << "Error: " << parse_err << "\n";
        print_usage(argv[0]);
        return 1;
    }
    if (opts.show_help) {
        print_usage(argv[0]);
        return 0;
    }

    ledger::net::SocketRuntime socket_runtime;
    if (!socket_runtime.ok()) {
        std::cerr << "Socket init failed: " << socket_runtime.error_message() << "\n";
        return 1;
    }

    auto repo_res = ledger::storage::SqliteLedgerRepository::open(
        opts.engine.db_path,
        opts.engine.read_pool_size
    );
    if (!repo_res) {
        std::cerr << "Database init failed: " << repo_res.error().message << "\n";
        return 1;
    }

    ledger::LedgerEngine engine(
        std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
        opts.engine
    );

    ledger::net::TcpServer server(opts.server, engine);

#ifdef _WIN32
    ::SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    struct sigaction sa{};
    sa.sa_handler = posix_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
#endif

    auto start_res = server.start();
    if (!start_res) {
        std::cerr << "Server start failed: " << start_res.error().message << "\n";
        return 1;
    }

    std::cout
        << "cpp-payment-ledger listening on " << opts.server.host << ":" << server.bound_port()
        << " | db=" << opts.engine.db_path
        << " | threads=" << server.worker_threads()
        << " | max_conn=" << server.max_connections()
        << " | aml_threshold=" << opts.engine.high_amount_threshold_minor
        << " | aml_max_tx=" << opts.engine.max_tx_per_window
        << " | aml_window_sec=" << (opts.engine.velocity_window_ms / 1000)
        << "\n"
        << "Press Ctrl+C to stop gracefully.\n"
        << std::flush;

    while (g_stop_signal == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\nShutdown signal received; stopping server...\n" << std::flush;
    server.stop();
    std::cout << "Server stopped cleanly.\n";
    return 0;
}
