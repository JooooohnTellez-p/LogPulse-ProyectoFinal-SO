#ifndef LOGPULSE_PARSER_HPP
#define LOGPULSE_PARSER_HPP

#include "types.hpp"

#include <string_view>

namespace logpulse {

// Parses one Apache/Nginx combined log line with optional trailing response_time.
// Returned std::string_view fields in `out` reference the memory of `line`.
// Returns false on malformed syntax without throwing or halting execution.
bool parse_log_line(std::string_view line, LogEntry& out);

}  // namespace logpulse

#endif  // LOGPULSE_PARSER_HPP
