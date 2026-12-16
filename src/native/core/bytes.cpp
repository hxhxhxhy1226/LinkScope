#include "core/bytes.h"

namespace edt::bytes {
namespace {

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

void setError(std::string* error, std::string message) {
  if (error) *error = std::move(message);
}

constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int base64Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

}  // namespace

std::optional<std::vector<uint8_t>> parseHex(std::string_view text, std::string* error) {
  std::vector<uint8_t> out;
  out.reserve(text.size() / 2);
  size_t i = 0;
  while (i < text.size()) {
    if (isSpace(text[i])) {
      ++i;
      continue;
    }
    const size_t start = i;
    while (i < text.size() && !isSpace(text[i])) {
      if (hexValue(text[i]) < 0) {
        setError(error, "位置 " + std::to_string(i + 1) + " 不是十六进制数字");
        return std::nullopt;
      }
      ++i;
    }
    if ((i - start) % 2 != 0) {
      setError(error, "位置 " + std::to_string(start + 1) + " 起的十六进制位数为奇数，每字节须两位");
      return std::nullopt;
    }
    for (size_t k = start; k < i; k += 2) {
      out.push_back(static_cast<uint8_t>(hexValue(text[k]) << 4 | hexValue(text[k + 1])));
    }
  }
  return out;
}

std::optional<std::vector<uint8_t>> parseBase64(std::string_view text, std::string* error) {
  if (text.size() % 4 != 0) {
    setError(error, "Base64 长度须为 4 的倍数");
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  out.reserve(text.size() / 4 * 3);
  for (size_t i = 0; i < text.size(); i += 4) {
    const bool lastGroup = i + 4 == text.size();
    int v[4] = {0, 0, 0, 0};
    int pad = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = text[i + k];
      if (c == '=') {
        if (!lastGroup || k < 2) {
          setError(error, "位置 " + std::to_string(i + k + 1) + " 的填充符 '=' 不合法");
          return std::nullopt;
        }
        ++pad;
        continue;
      }
      if (pad > 0) {
        setError(error, "位置 " + std::to_string(i + k + 1) + " 在填充符之后仍有数据");
        return std::nullopt;
      }
      v[k] = base64Value(c);
      if (v[k] < 0) {
        setError(error, "位置 " + std::to_string(i + k + 1) + " 不是 Base64 字符");
        return std::nullopt;
      }
    }
    if ((pad == 1 && (v[2] & 0x03) != 0) || (pad == 2 && (v[1] & 0x0F) != 0)) {
      setError(error, "Base64 末组含非零的多余位");
      return std::nullopt;
    }
    const uint32_t n = uint32_t(v[0]) << 18 | uint32_t(v[1]) << 12 | uint32_t(v[2]) << 6 | uint32_t(v[3]);
    out.push_back(static_cast<uint8_t>(n >> 16));
    if (pad < 2) out.push_back(static_cast<uint8_t>(n >> 8));
    if (pad < 1) out.push_back(static_cast<uint8_t>(n));
  }
  return out;
}

std::string toBase64(const uint8_t* data, size_t len) {
  if (len == 0) return {};
  const size_t outLen = ((len + 2) / 3) * 4;
  std::string out(outLen, '\0');
  char* dst = out.data();
  size_t i = 0;
  for (; i + 3 <= len; i += 3) {
    const uint32_t n = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) | data[i + 2];
    dst[0] = kAlphabet[(n >> 18) & 63];
    dst[1] = kAlphabet[(n >> 12) & 63];
    dst[2] = kAlphabet[(n >> 6) & 63];
    dst[3] = kAlphabet[n & 63];
    dst += 4;
  }
  if (len - i == 1) {
    const uint32_t n = uint32_t(data[i]) << 16;
    dst[0] = kAlphabet[(n >> 18) & 63];
    dst[1] = kAlphabet[(n >> 12) & 63];
    dst[2] = '=';
    dst[3] = '=';
  } else if (len - i == 2) {
    const uint32_t n = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8);
    dst[0] = kAlphabet[(n >> 18) & 63];
    dst[1] = kAlphabet[(n >> 12) & 63];
    dst[2] = kAlphabet[(n >> 6) & 63];
    dst[3] = '=';
  }
  return out;
}

std::string toHex(const uint8_t* data, size_t len, bool spaced) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  if (len == 0) return {};
  const size_t outLen = spaced ? (len * 3 - 1) : (len * 2);
  std::string out(outLen, '\0');
  char* dst = out.data();
  for (size_t i = 0; i < len; ++i) {
    if (spaced && i) *dst++ = ' ';
    *dst++ = kDigits[data[i] >> 4];
    *dst++ = kDigits[data[i] & 0x0F];
  }
  return out;
}

}  // namespace edt::bytes
