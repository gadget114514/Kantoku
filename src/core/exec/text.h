#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kantoku::exec {

std::string strip_utf8_bom(std::string_view input);
std::string normalize_newlines(std::string_view input);
// Returns `input` unchanged when it is valid UTF-8; otherwise converts the
// Windows ANSI codepage to UTF-8 and finally replaces undecodable bytes.
std::string ensure_valid_utf8(std::string_view input);
std::string normalize_utf8_output(std::string_view input);
// Truncates to at most `max_bytes` without splitting a UTF-8 codepoint.
// `truncate_utf8_head` keeps the beginning; `truncate_utf8_tail` keeps the end.
std::string truncate_utf8_head(std::string_view input, std::size_t max_bytes);
std::string truncate_utf8_tail(std::string_view input, std::size_t max_bytes);
std::vector<std::string> split_lines(std::string_view input);

}  // namespace kantoku::exec
