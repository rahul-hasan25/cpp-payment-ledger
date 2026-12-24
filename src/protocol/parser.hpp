#pragma once

#include "common/error.hpp"
#include "protocol/command.hpp"

#include <string_view>

namespace ledger::protocol {

// Parses a single protocol line (trailing CR/LF already stripped by LineReader).
Result<Command> parse_command(std::string_view line);

}  // namespace ledger::protocol
