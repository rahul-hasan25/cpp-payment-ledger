#include "net/line_reader.hpp"

namespace ledger::net {

LineReader::LineReader(std::size_t max_line_length) noexcept
    : max_line_length_(max_line_length) {}

void LineReader::feed(std::string_view chunk) {
    feed(chunk.data(), chunk.size());
}

void LineReader::feed(const char* data, std::size_t length) {
    if (data == nullptr || length == 0 || overflowed_) {
        return;
    }
    // Bound buffered memory strictly (allow +1 for trailing '\r' before '\n' and +1 for '\n').
    const std::size_t cap = max_line_length_ + 2;
    if (buffer_.size() > cap) {
        overflowed_ = true;
        return;
    }
    const std::size_t room = cap - buffer_.size();
    if (length > room) {
        // Append only up to cap so we still detect a valid '\n' inside the chunk if present.
        const std::size_t nl = std::string_view(data, length).find('\n');
        if (nl == std::string_view::npos || nl >= room) {
            buffer_.append(data, room);
            overflowed_ = true;
            return;
        }
    }
    buffer_.append(data, length);
}

LineResult LineReader::next_line() {
    if (overflowed_) {
        // Check whether a newline sits within max_line_length_ + 1 bytes before declaring overflow.
        const std::size_t nl = buffer_.find('\n');
        if (nl == std::string::npos) {
            buffer_.clear();
            overflowed_ = false;
            return LineResult{LineStatus::LineTooLong, {}};
        }
    }

    const std::size_t nl = buffer_.find('\n');
    if (nl == std::string::npos) {
        // Reject embedded NUL immediately so callers cannot buffer garbage before newline.
        if (buffer_.find('\0') != std::string::npos) {
            buffer_.clear();
            overflowed_ = false;
            return LineResult{LineStatus::InvalidRequest, {}};
        }
        // Check payload length ignoring at most one trailing '\r' that may precede an upcoming '\n'.
        std::size_t effective_len = buffer_.size();
        if (effective_len > 0 && buffer_.back() == '\r') {
            --effective_len;
        }
        if (effective_len > max_line_length_) {
            buffer_.clear();
            overflowed_ = false;
            return LineResult{LineStatus::LineTooLong, {}};
        }
        return LineResult{LineStatus::NeedMoreData, {}};
    }

    std::string line = buffer_.substr(0, nl);
    buffer_.erase(0, nl + 1);
    overflowed_ = false;

    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    if (line.find('\0') != std::string::npos) {
        return LineResult{LineStatus::InvalidRequest, {}};
    }
    if (line.size() > max_line_length_) {
        return LineResult{LineStatus::LineTooLong, {}};
    }

    return LineResult{LineStatus::LineReady, std::move(line)};
}

}  // namespace ledger::net
