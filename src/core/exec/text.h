#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kantoku::exec {

std::string strip_utf8_bom(std::string_view input);
std::string normalize_newlines(std::string_view input);
std::string normalize_utf8_output(std::string_view input);
std::vector<std::string> split_lines(std::string_view input);

}  // namespace kantoku::exec
