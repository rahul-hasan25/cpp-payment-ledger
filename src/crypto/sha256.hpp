#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ledger::crypto {

class Sha256 {
public:
    static constexpr std::size_t kDigestSize = 32;
    static constexpr std::size_t kHexDigestSize = 64;
    static constexpr std::size_t kBlockSize = 64;

    using Digest = std::array<uint8_t, kDigestSize>;

    Sha256() noexcept;

    void reset() noexcept;

    void update(const uint8_t* data, std::size_t length) noexcept;
    void update(std::string_view data) noexcept;

    // Finalizes and returns the 32-byte digest, then resets internal state for reuse.
    Digest final() noexcept;
    std::string final_hex();

    static Digest digest(const uint8_t* data, std::size_t length) noexcept;
    static Digest digest(std::string_view data) noexcept;
    static std::string hex(std::string_view data);
    static std::string to_hex(const Digest& digest);

private:
    void transform(const uint8_t block[kBlockSize]) noexcept;

    std::array<uint32_t, 8> state_{};
    std::array<uint8_t, kBlockSize> buffer_{};
    std::size_t buffer_len_ = 0;
    uint64_t total_bytes_ = 0;
};

}  // namespace ledger::crypto
