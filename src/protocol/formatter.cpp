#include "protocol/formatter.hpp"

#include <array>
#include <charconv>

namespace ledger::protocol {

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

std::string sanitize_single_line(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        if (ch == '\r' || ch == '\n') {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

void append_tx_line(std::string& out, const Transaction& tx) {
    out.append("TX id=");
    append_int64(out, tx.id);
    out.append(" type=");
    out.append(to_string(tx.type));
    out.append(" from=");
    out.append(tx.from_account.has_value() ? std::string_view(*tx.from_account) : std::string_view("NONE"));
    out.append(" to=");
    out.append(tx.to_account);
    out.append(" amount=");
    append_int64(out, tx.amount_minor);
    out.append(" status=");
    out.append(to_string(tx.status));
    out.append(" reason=");
    out.append(tx.flag_reason.has_value() ? std::string_view(*tx.flag_reason) : std::string_view("NONE"));
    out.append(" ts=");
    append_int64(out, tx.created_at_ms);
    out.append(" hash=");
    out.append(tx.curr_hash);
    out.push_back('\n');
}

}  // namespace

std::string format_ping() {
    return "OK PING PONG\n";
}

std::string format_quit() {
    return "OK QUIT BYE\n";
}

std::string format_create_account(const CreateAccountResult& result) {
    std::string out;
    out.reserve(96);
    out.append("OK CREATE_ACC account=");
    out.append(result.account.account_id);
    out.append(" balance=");
    append_int64(out, result.account.balance_minor);
    out.append(" opening_tx=");
    if (result.opening_tx_id.has_value()) {
        append_int64(out, *result.opening_tx_id);
    } else {
        out.append("NONE");
    }
    out.push_back('\n');
    return out;
}

std::string format_balance(const Account& account) {
    std::string out;
    out.reserve(64);
    out.append("OK BALANCE account=");
    out.append(account.account_id);
    out.append(" balance=");
    append_int64(out, account.balance_minor);
    out.push_back('\n');
    return out;
}

std::string format_transfer(const TransferResult& result) {
    std::string out;
    out.reserve(220);
    out.append("OK TRANSFER tx_id=");
    append_int64(out, result.tx.id);
    out.append(" from=");
    out.append(result.tx.from_account.has_value() ? std::string_view(*result.tx.from_account) : std::string_view("NONE"));
    out.append(" to=");
    out.append(result.tx.to_account);
    out.append(" amount=");
    append_int64(out, result.tx.amount_minor);
    out.append(" from_balance=");
    append_int64(out, result.from_balance_minor);
    out.append(" to_balance=");
    append_int64(out, result.to_balance_minor);
    out.append(" status=");
    out.append(to_string(result.tx.status));
    out.append(" reason=");
    out.append(result.tx.flag_reason.has_value() ? std::string_view(*result.tx.flag_reason) : std::string_view("NONE"));
    out.append(" hash=");
    out.append(result.tx.curr_hash);
    out.push_back('\n');
    return out;
}

std::string format_tx_line(const Transaction& tx) {
    std::string out;
    out.reserve(192);
    append_tx_line(out, tx);
    return out;
}

std::string format_history(std::string_view account_id, const std::vector<Transaction>& rows) {
    std::string out;
    out.reserve(64 + rows.size() * 192);
    out.append("OK HISTORY account=");
    out.append(account_id);
    out.append(" count=");
    append_size(out, rows.size());
    out.push_back('\n');
    for (const Transaction& tx : rows) {
        append_tx_line(out, tx);
    }
    out.append("END\n");
    return out;
}

std::string format_flags(const std::vector<Transaction>& rows) {
    std::string out;
    out.reserve(32 + rows.size() * 192);
    out.append("OK FLAGS count=");
    append_size(out, rows.size());
    out.push_back('\n');
    for (const Transaction& tx : rows) {
        append_tx_line(out, tx);
    }
    out.append("END\n");
    return out;
}

std::string format_verify_ledger(const VerifyResult& result) {
    std::string out;
    out.reserve(256);
    if (result.valid) {
        out.append("OK VERIFY_LEDGER VALID count=");
        append_int64(out, result.checked_count);
        out.append(" head=");
        out.append(result.head_hash);
        out.push_back('\n');
        return out;
    }

    out.append("OK VERIFY_LEDGER TAMPERED tx_id=");
    append_int64(out, result.failed_tx_id.value_or(0));
    out.append(" reason=");
    out.append(result.reason.has_value() ? to_string(*result.reason) : std::string_view("UNKNOWN"));
    out.append(" checked=");
    append_int64(out, result.checked_count);
    out.append(" expected=");
    out.append(result.expected_hash);
    out.append(" actual=");
    out.append(result.actual_hash);
    out.push_back('\n');
    return out;
}

std::string format_error(const Error& error) {
    std::string out;
    out.reserve(32 + error.message.size());
    out.append("ERR ");
    out.append(to_string(error.code));
    out.push_back(' ');
    out.append(sanitize_single_line(error.message));
    out.push_back('\n');
    return out;
}

}  // namespace ledger::protocol
