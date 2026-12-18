#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace kantoku::plugins {

inline std::string base64_encode(std::string_view bytes) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  std::size_t index = 0;
  while (index + 3 <= bytes.size()) {
    const uint32_t value =
        (static_cast<uint8_t>(bytes[index]) << 16) |
        (static_cast<uint8_t>(bytes[index + 1]) << 8) |
        static_cast<uint8_t>(bytes[index + 2]);
    out.push_back(kAlphabet[(value >> 18) & 0x3f]);
    out.push_back(kAlphabet[(value >> 12) & 0x3f]);
    out.push_back(kAlphabet[(value >> 6) & 0x3f]);
    out.push_back(kAlphabet[value & 0x3f]);
    index += 3;
  }
  const std::size_t remaining = bytes.size() - index;
  if (remaining == 1) {
    const uint32_t value = static_cast<uint8_t>(bytes[index]) << 16;
    out.push_back(kAlphabet[(value >> 18) & 0x3f]);
    out.push_back(kAlphabet[(value >> 12) & 0x3f]);
    out.push_back('=');
    out.push_back('=');
  } else if (remaining == 2) {
    const uint32_t value =
        (static_cast<uint8_t>(bytes[index]) << 16) |
        (static_cast<uint8_t>(bytes[index + 1]) << 8);
    out.push_back(kAlphabet[(value >> 18) & 0x3f]);
    out.push_back(kAlphabet[(value >> 12) & 0x3f]);
    out.push_back(kAlphabet[(value >> 6) & 0x3f]);
    out.push_back('=');
  }
  return out;
}

inline std::string base64_decode(std::string_view text) {
  auto decode_char = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };
  std::string out;
  out.reserve((text.size() / 4) * 3);
  int accumulated = 0;
  int bits = 0;
  for (const unsigned char c : text) {
    if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') {
      continue;
    }
    const int value = decode_char(c);
    if (value < 0) {
      continue;
    }
    accumulated = (accumulated << 6) | value;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((accumulated >> bits) & 0xff));
    }
  }
  return out;
}

}  // namespace kantoku::plugins
