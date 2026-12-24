#include "protocol/command_dispatcher.hpp"
#include "protocol/formatter.hpp"
#include "protocol/parser.hpp"

#include <type_traits>
#include <variant>

namespace ledger::protocol {

namespace {

Error sanitize_wire_error(const Error& error) {
    if (error.code == ErrorCode::InternalError) {
        return Error{ErrorCode::InternalError, "internal server error"};
    }
    return error;
}

DispatchResult err_response(const Error& error) {
    return DispatchResult{format_error(sanitize_wire_error(error)), false};
}

}  // namespace

CommandDispatcher::CommandDispatcher(LedgerEngine& engine) noexcept
    : engine_(engine) {}

DispatchResult CommandDispatcher::dispatch_line(std::string_view line) const {
    auto parsed = parse_command(line);
    if (!parsed) {
        return err_response(parsed.error());
    }
    return dispatch(parsed.value());
}

DispatchResult CommandDispatcher::dispatch(const Command& command) const {
    return std::visit(
        [this](const auto& cmd) -> DispatchResult {
            using T = std::decay_t<decltype(cmd)>;

            if constexpr (std::is_same_v<T, PingCommand>) {
                return DispatchResult{format_ping(), false};
            } else if constexpr (std::is_same_v<T, CreateAccountCommand>) {
                auto res = engine_.create_account(cmd.account_id, cmd.initial_balance_minor);
                if (!res) {
                    return err_response(res.error());
                }
                return DispatchResult{format_create_account(res.value()), false};
            } else if constexpr (std::is_same_v<T, BalanceCommand>) {
                auto res = engine_.get_balance(cmd.account_id);
                if (!res) {
                    return err_response(res.error());
                }
                return DispatchResult{format_balance(res.value()), false};
            } else if constexpr (std::is_same_v<T, TransferCommand>) {
                auto res = engine_.transfer(cmd.from_account, cmd.to_account, cmd.amount_minor);
                if (!res) {
                    return err_response(res.error());
                }
                return DispatchResult{format_transfer(res.value()), false};
            } else if constexpr (std::is_same_v<T, HistoryCommand>) {
                auto res = engine_.get_history(cmd.account_id, cmd.limit);
                if (!res) {
                    return err_response(res.error());
                }
                return DispatchResult{format_history(cmd.account_id, res.value()), false};
            } else if constexpr (std::is_same_v<T, VerifyLedgerCommand>) {
                auto res = engine_.verify_ledger();
                if (!res) {
                    return err_response(res.error());
                }
                return DispatchResult{format_verify_ledger(res.value()), false};
            } else if constexpr (std::is_same_v<T, FlagsCommand>) {
                auto res = engine_.get_flags(cmd.limit);
                if (!res) {
                    return err_response(res.error());
                }
                return DispatchResult{format_flags(res.value()), false};
            } else if constexpr (std::is_same_v<T, QuitCommand>) {
                return DispatchResult{format_quit(), true};
            }
        },
        command
    );
}

}  // namespace ledger::protocol
