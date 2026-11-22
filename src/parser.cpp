#include "parser.hpp"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>

namespace logpulse {

namespace {

void skip_spaces(std::string_view s, size_t& pos) {
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
        ++pos;
    }
}

bool next_token(std::string_view s, size_t& pos, std::string_view& tok) {
    skip_spaces(s, pos);
    if (pos >= s.size()) {
        return false;
    }
    size_t start = pos;
    while (pos < s.size() && s[pos] != ' ' && s[pos] != '\t') {
        ++pos;
    }
    tok = s.substr(start, pos - start);
    return !tok.empty();
}

bool next_bracketed(std::string_view s, size_t& pos, std::string_view& inside) {
    skip_spaces(s, pos);
    if (pos >= s.size() || s[pos] != '[') {
        return false;
    }
    ++pos;
    size_t start = pos;
    size_t close = s.find(']', start);
    if (close == std::string_view::npos || close == start) {
        return false;
    }
    inside = s.substr(start, close - start);
    pos = close + 1;
    return true;
}

bool next_quoted(std::string_view s, size_t& pos, std::string_view& inside) {
    skip_spaces(s, pos);
    if (pos >= s.size() || s[pos] != '"') {
        return false;
    }
    ++pos;
    size_t start = pos;
    while (pos < s.size()) {
        if (s[pos] == '\\' && pos + 1 < s.size()) {
            pos += 2;
            continue;
        }
        if (s[pos] == '"') {
            inside = s.substr(start, pos - start);
            ++pos;
            return true;
        }
        ++pos;
    }
    return false;
}

bool parse_uint64_strict(std::string_view tok, uint64_t& val) {
    if (tok.empty()) {
        return false;
    }
    const char* begin = tok.data();
    const char* end = begin + tok.size();
    auto res = std::from_chars(begin, end, val);
    return res.ec == std::errc{} && res.ptr == end;
}

bool parse_double_strict(std::string_view tok, double& val) {
    if (tok.empty()) {
        return false;
    }
    const char* begin = tok.data();
    const char* end = begin + tok.size();
    auto res = std::from_chars(begin, end, val);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    return std::isfinite(val) && val >= 0.0;
}

bool is_valid_method(std::string_view m) {
    if (m.empty() || m.size() > 16) {
        return false;
    }
    for (char c : m) {
        if (c < 'A' || c > 'Z') {
            return false;
        }
    }
    return true;
}

}  // namespace

bool parse_log_line(std::string_view line, LogEntry& out) {
    while (!line.empty() &&
           (line.back() == '\n' || line.back() == '\r' ||
            line.back() == ' ' || line.back() == '\t')) {
        line.remove_suffix(1);
    }
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }
    if (line.empty()) {
        return false;
    }

    size_t pos = 0;
    std::string_view ip;
    std::string_view ident;
    std::string_view user;
    std::string_view ts;
    std::string_view request;

    if (!next_token(line, pos, ip)) {
        return false;
    }
    if (ip.front() == '[' || ip.front() == '"') {
        return false;
    }
    if (!next_token(line, pos, ident) || !next_token(line, pos, user)) {
        return false;
    }
    if (!next_bracketed(line, pos, ts)) {
        return false;
    }
    if (!next_quoted(line, pos, request)) {
        return false;
    }

    // Parse "METHOD URL PROTO" inside the request quote
    size_t rpos = 0;
    std::string_view method;
    std::string_view full_url;
    std::string_view proto;
    if (!next_token(request, rpos, method) ||
        !next_token(request, rpos, full_url) ||
        !next_token(request, rpos, proto)) {
        return false;
    }
    skip_spaces(request, rpos);
    if (rpos != request.size()) {
        return false;
    }
    if (!is_valid_method(method)) {
        return false;
    }
    if (proto.rfind("HTTP/", 0) != 0) {
        return false;
    }

    size_t qmark = full_url.find('?');
    std::string_view clean_url =
        (qmark == std::string_view::npos) ? full_url : full_url.substr(0, qmark);
    if (clean_url.empty()) {
        return false;
    }

    std::string_view status_tok;
    std::string_view bytes_tok;
    if (!next_token(line, pos, status_tok) || !next_token(line, pos, bytes_tok)) {
        return false;
    }

    uint64_t status_u64 = 0;
    if (!parse_uint64_strict(status_tok, status_u64) ||
        status_u64 < 100 || status_u64 > 599) {
        return false;
    }

    uint64_t bytes = 0;
    if (bytes_tok != "-") {
        if (!parse_uint64_strict(bytes_tok, bytes)) {
            return false;
        }
    }

    std::string_view referer;
    std::string_view user_agent;
    if (!next_quoted(line, pos, referer) || !next_quoted(line, pos, user_agent)) {
        return false;
    }

    double response_time = 0.0;
    bool has_response_time = false;
    skip_spaces(line, pos);
    if (pos < line.size()) {
        std::string_view rt_tok;
        if (!next_token(line, pos, rt_tok)) {
            return false;
        }
        skip_spaces(line, pos);
        if (pos != line.size()) {
            return false;
        }
        if (!parse_double_strict(rt_tok, response_time)) {
            return false;
        }
        has_response_time = true;
    }

    out.ip = ip;
    out.timestamp = ts;
    out.method = method;
    out.url = clean_url;
    out.status = static_cast<int>(status_u64);
    out.bytes = bytes;
    out.response_time = response_time;
    out.has_response_time = has_response_time;
    return true;
}

}  // namespace logpulse
