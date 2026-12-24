#pragma once

#include "engine/ledger_engine.hpp"
#include "protocol/command.hpp"

#include <string_view>

namespace ledger::protocol {

class CommandDispatcher {
public:
    explicit CommandDispatcher(LedgerEngine& engine) noexcept;

    DispatchResult dispatch_line(std::string_view line) const;
    DispatchResult dispatch(const Command& command) const;

private:
    LedgerEngine& engine_;
};

}  // namespace ledger::protocol
