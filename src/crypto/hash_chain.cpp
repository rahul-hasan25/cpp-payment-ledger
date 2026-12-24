#include "crypto/hash_chain.hpp"
#include "crypto/sha256.hpp"

#include <array>
#include <charconv>

namespace ledger::crypto {

namespace {

void append_int64(std::string& out, int64_t value) {
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    out.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
}

void append_size(std::string& out, std::size_t value) {
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    out.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
}

void append_length_prefixed(std::string& out, std::string_view field) {
    append_size(out, field.size());
    out.push_back(':');
    out.append(field);
}

std::optional<std::string_view> to_optional_view(const std::optional<std::string>& value) noexcept {
    if (!value.has_value()) {
        return std::nullopt;
    }
    return std::string_view(*value);
}

}  // namespace

std::string serialize_transaction_v1(
    int64_t id,
    std::string_view prev_hash,
    TxType type,
    std::optional<std::string_view> from_account,
    std::string_view to_account,
    int64_t amount_minor,
    TxStatus status,
    std::optional<std::string_view> flag_reason,
    int64_t created_at_ms
) {
    const std::string_view from_sv = from_account.value_or(std::string_view{});
    const std::string_view reason_sv = flag_reason.value_or(std::string_view{});

    std::string out;
    out.reserve(160 + prev_hash.size() + from_sv.size() + to_account.size() + reason_sv.size());

    out.append("v1|id=");
    append_int64(out, id);
    out.append("|prev=");
    out.append(prev_hash);
    out.append("|type=");
    out.append(to_string(type));
    out.append("|from=");
    append_length_prefixed(out, from_sv);
    out.append("|to=");
    append_length_prefixed(out, to_account);
    out.append("|amount=");
    append_int64(out, amount_minor);
    out.append("|status=");
    out.append(to_string(status));
    out.append("|reason=");
    append_length_prefixed(out, reason_sv);
    out.append("|ts=");
    append_int64(out, created_at_ms);

    return out;
}

std::string serialize_transaction_v1(const Transaction& tx) {
    return serialize_transaction_v1(
        tx.id,
        tx.prev_hash,
        tx.type,
        to_optional_view(tx.from_account),
        tx.to_account,
        tx.amount_minor,
        tx.status,
        to_optional_view(tx.flag_reason),
        tx.created_at_ms
    );
}

std::string compute_transaction_hash(const Transaction& tx) {
    return Sha256::hex(serialize_transaction_v1(tx));
}

std::string compute_transaction_hash(const NewTransaction& tx) {
    return Sha256::hex(serialize_transaction_v1(
        tx.expected_id,
        tx.prev_hash,
        tx.type,
        to_optional_view(tx.from_account),
        tx.to_account,
        tx.amount_minor,
        tx.status,
        to_optional_view(tx.flag_reason),
        tx.created_at_ms
    ));
}

bool constant_time_hex_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<unsigned char>(
            diff | static_cast<unsigned char>(static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]))
        );
    }
    return diff == 0;
}

}  // namespace ledger::crypto
