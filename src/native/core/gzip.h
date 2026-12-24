#pragma once
// Minimal self-contained RFC 1951 (DEFLATE) / RFC 1952 (GZIP) decompressor with zero
// external dependencies. Used to unpack build-time embedded web assets (for clients
// that do not advertise Accept-Encoding: gzip) and the optional embedded zlgcan.dll.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace edt::gzip {

// Standard IEEE 802.3 CRC-32 (same polynomial as RFC 1952 GZIP).
uint32_t crc32(const uint8_t* data, size_t len);

// Decompresses a complete single-member GZIP stream and verifies both CRC-32 and ISIZE.
// Returns std::nullopt on malformed data, checksum mismatch, or if output would exceed
// `maxOutputBytes`.
std::optional<std::vector<uint8_t>> decompress(const uint8_t* data, size_t len,
                                               size_t maxOutputBytes = 16 * 1024 * 1024);

std::optional<std::string> decompressToString(const uint8_t* data, size_t len,
                                              size_t maxOutputBytes = 16 * 1024 * 1024);

}  // namespace edt::gzip
