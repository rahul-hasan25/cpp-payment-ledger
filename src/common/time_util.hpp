#pragma once

#include <chrono>
#include <cstdint>
#include <functional>

namespace ledger {

using ClockFn = std::function<int64_t()>;

inline int64_t now_epoch_ms() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

}  // namespace ledger
