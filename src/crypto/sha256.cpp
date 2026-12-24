#include "crypto/sha256.hpp"

#include <algorithm>
#include <cstring>

namespace ledger::crypto {

namespace {

constexpr std::array<uint32_t, 64> kRoundConstants = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr std::array<uint32_t, 8> kInitialState = {
    0x6a09e667u,
    0xbb67ae85u,
    0x3c6ef372u,
    0xa54ff53au,
    0x510e527fu,
    0x9b05688cu,
    0x1f83d9abu,
    0x5be0cd19u,
};

inline constexpr uint32_t rotr(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

inline constexpr uint32_t ch(uint32_t x, uint32_t y, uint32_t z) noexcept {
    return (x & y) ^ (~x & z);
}

inline constexpr uint32_t maj(uint32_t x, uint32_t y, uint32_t z) noexcept {
    return (x & y) ^ (x & z) ^ (y & z);
}

inline constexpr uint32_t big_sigma0(uint32_t x) noexcept {
    return rotr(x, 2u) ^ rotr(x, 13u) ^ rotr(x, 22u);
}

inline constexpr uint32_t big_sigma1(uint32_t x) noexcept {
    return rotr(x, 6u) ^ rotr(x, 11u) ^ rotr(x, 25u);
}

inline constexpr uint32_t small_sigma0(uint32_t x) noexcept {
    return rotr(x, 7u) ^ rotr(x, 18u) ^ (x >> 3u);
}

inline constexpr uint32_t small_sigma1(uint32_t x) noexcept {
    return rotr(x, 17u) ^ rotr(x, 19u) ^ (x >> 10u);
}

inline uint32_t load_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

inline void store_be32(uint8_t* p, uint32_t value) noexcept {
    p[0] = static_cast<uint8_t>((value >> 24u) & 0xffu);
    p[1] = static_cast<uint8_t>((value >> 16u) & 0xffu);
    p[2] = static_cast<uint8_t>((value >> 8u) & 0xffu);
    p[3] = static_cast<uint8_t>(value & 0xffu);
}

inline void store_be64(uint8_t* p, uint64_t value) noexcept {
    store_be32(p, static_cast<uint32_t>((value >> 32u) & 0xffffffffu));
    store_be32(p + 4, static_cast<uint32_t>(value & 0xffffffffu));
}

}  // namespace

Sha256::Sha256() noexcept {
    reset();
}

void Sha256::reset() noexcept {
    state_ = kInitialState;
    buffer_.fill(0);
    buffer_len_ = 0;
    total_bytes_ = 0;
}

void Sha256::transform(const uint8_t block[kBlockSize]) noexcept {
    std::array<uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = load_be32(block + (i * 4));
    }
    for (std::size_t i = 16; i < 64; ++i) {
        w[i] = small_sigma1(w[i - 2]) + w[i - 7] + small_sigma0(w[i - 15]) + w[i - 16];
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];
    uint32_t e = state_[4];
    uint32_t f = state_[5];
    uint32_t g = state_[6];
    uint32_t h = state_[7];

    for (std::size_t i = 0; i < 64; ++i) {
        const uint32_t t1 = h + big_sigma1(e) + ch(e, f, g) + kRoundConstants[i] + w[i];
        const uint32_t t2 = big_sigma0(a) + maj(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::update(const uint8_t* data, std::size_t length) noexcept {
    if (data == nullptr || length == 0) {
        return;
    }

    total_bytes_ += static_cast<uint64_t>(length);
    std::size_t offset = 0;

    if (buffer_len_ > 0) {
        const std::size_t copy_len = std::min(length, kBlockSize - buffer_len_);
        std::memcpy(buffer_.data() + buffer_len_, data, copy_len);
        buffer_len_ += copy_len;
        offset += copy_len;
        if (buffer_len_ == kBlockSize) {
            transform(buffer_.data());
            buffer_len_ = 0;
        }
    }

    while (offset + kBlockSize <= length) {
        transform(data + offset);
        offset += kBlockSize;
    }

    const std::size_t remaining = length - offset;
    if (remaining > 0) {
        std::memcpy(buffer_.data(), data + offset, remaining);
        buffer_len_ = remaining;
    }
}

void Sha256::update(std::string_view data) noexcept {
    if (data.empty()) {
        return;
    }
    update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

Sha256::Digest Sha256::final() noexcept {
    const uint64_t total_bits = total_bytes_ * 8u;

    buffer_[buffer_len_++] = 0x80u;
    if (buffer_len_ > 56) {
        while (buffer_len_ < kBlockSize) {
            buffer_[buffer_len_++] = 0x00u;
        }
        transform(buffer_.data());
        buffer_len_ = 0;
    }

    while (buffer_len_ < 56) {
        buffer_[buffer_len_++] = 0x00u;
    }

    store_be64(buffer_.data() + 56, total_bits);
    transform(buffer_.data());

    Digest out{};
    for (std::size_t i = 0; i < state_.size(); ++i) {
        store_be32(out.data() + (i * 4), state_[i]);
    }

    reset();
    return out;
}

std::string Sha256::final_hex() {
    return to_hex(final());
}

Sha256::Digest Sha256::digest(const uint8_t* data, std::size_t length) noexcept {
    Sha256 hasher;
    hasher.update(data, length);
    return hasher.final();
}

Sha256::Digest Sha256::digest(std::string_view data) noexcept {
    Sha256 hasher;
    hasher.update(data);
    return hasher.final();
}

std::string Sha256::hex(std::string_view data) {
    return to_hex(digest(data));
}

std::string Sha256::to_hex(const Digest& digest) {
    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string out;
    out.resize(kHexDigestSize);
    for (std::size_t i = 0; i < digest.size(); ++i) {
        const uint8_t byte = digest[i];
        out[i * 2] = kHexDigits[(byte >> 4u) & 0x0fu];
        out[i * 2 + 1] = kHexDigits[byte & 0x0fu];
    }
    return out;
}

}  // namespace ledger::crypto
