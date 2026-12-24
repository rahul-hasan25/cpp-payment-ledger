#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ledger::net {

enum class LineStatus {
    NeedMoreData,
    LineReady,
    LineTooLong,
    InvalidRequest,
};

struct LineResult {
    LineStatus status = LineStatus::NeedMoreData;
    std::string line;
};

// Incremental TCP stream framer handling partial/coalesced reads, CRLF, length limits, and NUL bytes.
class LineReader {
public:
    static constexpr std::size_t kMaxLineLength = 4096;

    explicit LineReader(std::size_t max_line_length = kMaxLineLength) noexcept;

    void feed(std::string_view chunk);
    void feed(const char* data, std::size_t length);

    LineResult next_line();

private:
    std::size_t max_line_length_;
    std::string buffer_;
    bool overflowed_ = false;
};

}  // namespace ledger::net
