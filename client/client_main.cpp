#include "net/line_reader.hpp"
#include "net/socket.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

namespace {

bool parse_port(std::string_view text, uint16_t& port) noexcept {
    if (text.empty()) {
        return false;
    }
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value < 1 || value > 65535) {
        return false;
    }
    port = static_cast<uint16_t>(value);
    return true;
}

bool is_multiline_header(std::string_view line) noexcept {
    return line.rfind("OK HISTORY ", 0) == 0 || line.rfind("OK FLAGS ", 0) == 0;
}

bool read_next_server_line(
    const ledger::net::TcpSocket& sock,
    ledger::net::LineReader& reader,
    std::string& out_line
) {
    std::array<char, 4096> buf{};
    while (true) {
        const ledger::net::LineResult next = reader.next_line();
        if (next.status == ledger::net::LineStatus::LineReady) {
            out_line = next.line;
            return true;
        }
        if (next.status != ledger::net::LineStatus::NeedMoreData) {
            std::cerr << "Protocol framing error from server.\n";
            return false;
        }
        std::size_t bytes_read = 0;
        const auto status = sock.recv_some(buf.data(), buf.size(), bytes_read);
        if (status != ledger::net::RecvStatus::Data) {
            return false;
        }
        reader.feed(buf.data(), bytes_read);
    }
}

void print_usage(const char* prog) {
    std::cout
        << "Usage: " << prog << " [--host <addr>] [--port <port>]\n"
        << "  --host <addr>  Server host (default: 127.0.0.1)\n"
        << "  --port <port>  Server port (default: 9090)\n"
        << "  --help         Show this help message\n";
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    uint16_t port = 9090;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            if (!parse_port(argv[++i], port)) {
                std::cerr << "Invalid --port value (expected 1..65535).\n";
                return 1;
            }
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    ledger::net::SocketRuntime runtime;
    if (!runtime.ok()) {
        std::cerr << "Socket init failed: " << runtime.error_message() << "\n";
        return 1;
    }

    auto sock_res = ledger::net::TcpSocket::connect_tcp(host, port);
    if (!sock_res) {
        std::cerr << "Connect failed: " << sock_res.error().message << "\n";
        return 1;
    }
    ledger::net::TcpSocket sock = std::move(sock_res.value());
    ledger::net::LineReader reader;

    std::cout << "Connected to " << host << ":" << port << ". Type commands (QUIT to exit).\n";

    std::string input;
    while (true) {
        std::cout << "ledger> " << std::flush;
        if (!std::getline(std::cin, input)) {
            break;
        }
        if (!input.empty() && input.back() == '\r') {
            input.pop_back();
        }
        const std::string wire = input + "\n";
        if (auto send_res = sock.send_all(wire); !send_res) {
            std::cerr << "Send failed: " << send_res.error().message << "\n";
            return 1;
        }

        std::string first_line;
        if (!read_next_server_line(sock, reader, first_line)) {
            std::cout << "Connection closed by server.\n";
            break;
        }
        std::cout << first_line << "\n";

        if (is_multiline_header(first_line)) {
            std::string body_line;
            while (read_next_server_line(sock, reader, body_line)) {
                std::cout << body_line << "\n";
                if (body_line == "END") {
                    break;
                }
            }
        }

        if (first_line == "OK QUIT BYE") {
            break;
        }
    }

    return 0;
}
