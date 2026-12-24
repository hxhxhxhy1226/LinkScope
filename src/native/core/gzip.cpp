#include "core/gzip.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace edt::gzip {
namespace {

constexpr int kMaxBits = 15;
constexpr int kMaxLitLenCodes = 288;
constexpr int kMaxDistCodes = 32;

struct BitReader {
  const uint8_t* data = nullptr;
  size_t len = 0;
  size_t pos = 0;
  uint32_t bitBuf = 0;
  int bitCount = 0;

  bool ensure(int n) {
    while (bitCount < n) {
      if (pos >= len) return false;
      bitBuf |= static_cast<uint32_t>(data[pos++]) << bitCount;
      bitCount += 8;
    }
    return true;
  }

  bool readBits(int n, uint32_t& out) {
    if (n == 0) {
      out = 0;
      return true;
    }
    if (!ensure(n)) return false;
    out = bitBuf & ((1u << n) - 1u);
    bitBuf >>= n;
    bitCount -= n;
    return true;
  }

  void alignByte() {
    const int drop = bitCount & 7;
    bitBuf >>= drop;
    bitCount -= drop;
  }

  bool readAlignedBytes(uint8_t* dst, size_t count) {
    alignByte();
    // Drain any complete bytes already sitting in bitBuf (always little-endian byte order).
    while (count > 0 && bitCount >= 8) {
      *dst++ = static_cast<uint8_t>(bitBuf & 0xFFu);
      bitBuf >>= 8;
      bitCount -= 8;
      --count;
    }
    if (count > len - pos) return false;
    if (count > 0) {
      std::memcpy(dst, data + pos, count);
      pos += count;
    }
    return true;
  }
};

struct HuffmanTable {
  std::array<uint16_t, kMaxBits + 1> count{};
  std::array<uint16_t, kMaxLitLenCodes> symbols{};

  bool build(const uint8_t* lengths, int numSymbols) {
    count.fill(0);
    for (int i = 0; i < numSymbols; ++i) {
      if (lengths[i] > kMaxBits) return false;
      ++count[lengths[i]];
    }
    if (count[0] == numSymbols) return true;  // empty table allowed for unused dist tree

    int left = 1;
    for (int bits = 1; bits <= kMaxBits; ++bits) {
      left <<= 1;
      left -= count[bits];
      if (left < 0) return false;  // over-subscribed Huffman tree
    }

    std::array<uint16_t, kMaxBits + 1> offs{};
    for (int bits = 1; bits < kMaxBits; ++bits) {
      offs[bits + 1] = static_cast<uint16_t>(offs[bits] + count[bits]);
    }
    for (int sym = 0; sym < numSymbols; ++sym) {
      if (lengths[sym] != 0) {
        symbols[offs[lengths[sym]]++] = static_cast<uint16_t>(sym);
      }
    }
    return true;
  }

  bool decode(BitReader& br, int& outSym) const {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int bits = 1; bits <= kMaxBits; ++bits) {
      uint32_t bit = 0;
      if (!br.readBits(1, bit)) return false;
      code |= static_cast<int>(bit);
      const int c = count[bits];
      if (code - c < first) {
        outSym = symbols[static_cast<size_t>(index + (code - first))];
        return true;
      }
      index += c;
      first = (first + c) << 1;
      code <<= 1;
    }
    return false;
  }
};

bool buildFixedTables(HuffmanTable& litLen, HuffmanTable& dist) {
  std::array<uint8_t, kMaxLitLenCodes> ll{};
  for (int i = 0; i <= 143; ++i) ll[i] = 8;
  for (int i = 144; i <= 255; ++i) ll[i] = 9;
  for (int i = 256; i <= 279; ++i) ll[i] = 7;
  for (int i = 280; i <= 287; ++i) ll[i] = 8;
  std::array<uint8_t, kMaxDistCodes> dl{};
  dl.fill(5);
  return litLen.build(ll.data(), 288) && dist.build(dl.data(), 32);
}

bool buildDynamicTables(BitReader& br, HuffmanTable& litLen, HuffmanTable& dist) {
  uint32_t hlit = 0, hdist = 0, hclen = 0;
  if (!br.readBits(5, hlit) || !br.readBits(5, hdist) || !br.readBits(4, hclen)) return false;
  const int numLitLen = static_cast<int>(hlit) + 257;
  const int numDist = static_cast<int>(hdist) + 1;
  const int numCodeLen = static_cast<int>(hclen) + 4;
  if (numLitLen > 286 || numDist > 30) return false;

  static constexpr int kOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                     11, 4,  12, 3, 13, 2, 14, 1, 15};
  std::array<uint8_t, 19> clLens{};
  for (int i = 0; i < numCodeLen; ++i) {
    uint32_t v = 0;
    if (!br.readBits(3, v)) return false;
    clLens[kOrder[i]] = static_cast<uint8_t>(v);
  }
  HuffmanTable clTable;
  if (!clTable.build(clLens.data(), 19)) return false;

  std::array<uint8_t, kMaxLitLenCodes + kMaxDistCodes> lengths{};
  const int total = numLitLen + numDist;
  int idx = 0;
  while (idx < total) {
    int sym = 0;
    if (!clTable.decode(br, sym)) return false;
    if (sym < 16) {
      lengths[idx++] = static_cast<uint8_t>(sym);
    } else if (sym == 16) {
      if (idx == 0) return false;
      uint32_t extra = 0;
      if (!br.readBits(2, extra)) return false;
      const int repeat = static_cast<int>(extra) + 3;
      if (idx + repeat > total) return false;
      const uint8_t prev = lengths[idx - 1];
      for (int k = 0; k < repeat; ++k) lengths[idx++] = prev;
    } else if (sym == 17) {
      uint32_t extra = 0;
      if (!br.readBits(3, extra)) return false;
      const int repeat = static_cast<int>(extra) + 3;
      if (idx + repeat > total) return false;
      for (int k = 0; k < repeat; ++k) lengths[idx++] = 0;
    } else if (sym == 18) {
      uint32_t extra = 0;
      if (!br.readBits(7, extra)) return false;
      const int repeat = static_cast<int>(extra) + 11;
      if (idx + repeat > total) return false;
      for (int k = 0; k < repeat; ++k) lengths[idx++] = 0;
    } else {
      return false;
    }
  }
  if (lengths[256] == 0) return false;  // end-of-block symbol must be present
  return litLen.build(lengths.data(), numLitLen) &&
         dist.build(lengths.data() + numLitLen, numDist);
}

bool decodeHuffmanBlock(BitReader& br, const HuffmanTable& litLen, const HuffmanTable& dist,
                        std::vector<uint8_t>& out, size_t maxOutputBytes) {
  static constexpr uint16_t kLenBase[29] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                            15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                            67, 83, 99, 115, 131, 163, 195, 227, 258};
  static constexpr uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                            2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
  static constexpr uint16_t kDistBase[30] = {
      1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
      33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
      1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
  static constexpr uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2,  2,  3,  3,  4,  4,  5,  5,  6,
                                             6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

  for (;;) {
    int sym = 0;
    if (!litLen.decode(br, sym)) return false;
    if (sym < 256) {
      if (out.size() >= maxOutputBytes) return false;
      out.push_back(static_cast<uint8_t>(sym));
    } else if (sym == 256) {
      return true;
    } else {
      const int lenIdx = sym - 257;
      if (lenIdx < 0 || lenIdx >= 29) return false;
      uint32_t extra = 0;
      if (!br.readBits(kLenExtra[lenIdx], extra)) return false;
      const size_t length = static_cast<size_t>(kLenBase[lenIdx]) + extra;

      int distSym = 0;
      if (!dist.decode(br, distSym) || distSym < 0 || distSym >= 30) return false;
      uint32_t dExtra = 0;
      if (!br.readBits(kDistExtra[distSym], dExtra)) return false;
      const size_t distance = static_cast<size_t>(kDistBase[distSym]) + dExtra;
      if (distance == 0 || distance > out.size()) return false;
      if (length > maxOutputBytes - out.size()) return false;

      const size_t start = out.size();
      out.resize(start + length);
      for (size_t i = 0; i < length; ++i) {
        out[start + i] = out[start + i - distance];
      }
    }
  }
}

uint32_t readLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

uint32_t crc32(const uint8_t* data, size_t len) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      t[i] = c;
    }
    return t;
  }();
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

std::optional<std::vector<uint8_t>> decompress(const uint8_t* data, size_t len,
                                               size_t maxOutputBytes) {
  if (!data || len < 18) return std::nullopt;  // 10-byte header + 8-byte trailer minimum
  if (data[0] != 0x1Fu || data[1] != 0x8Bu || data[2] != 0x08u) return std::nullopt;
  const uint8_t flg = data[3];
  if (flg & 0xE0u) return std::nullopt;  // reserved flag bits must be 0

  size_t off = 10;
  if (flg & 0x04u) {  // FEXTRA
    if (off + 2 > len - 8) return std::nullopt;
    const size_t xlen = static_cast<size_t>(data[off]) | (static_cast<size_t>(data[off + 1]) << 8);
    off += 2;
    if (xlen > len - 8 - off) return std::nullopt;
    off += xlen;
  }
  if (flg & 0x08u) {  // FNAME
    while (off < len - 8 && data[off] != 0) ++off;
    if (off >= len - 8) return std::nullopt;
    ++off;
  }
  if (flg & 0x10u) {  // FCOMMENT
    while (off < len - 8 && data[off] != 0) ++off;
    if (off >= len - 8) return std::nullopt;
    ++off;
  }
  if (flg & 0x02u) {  // FHCRC
    if (off + 2 > len - 8) return std::nullopt;
    const uint16_t expectedHcrc =
        static_cast<uint16_t>(data[off]) | static_cast<uint16_t>(data[off + 1] << 8);
    const uint16_t actualHcrc = static_cast<uint16_t>(crc32(data, off) & 0xFFFFu);
    if (expectedHcrc != actualHcrc) return std::nullopt;
    off += 2;
  }

  const uint32_t expectedCrc = readLe32(data + len - 8);
  const uint32_t expectedSize = readLe32(data + len - 4);
  if (expectedSize > maxOutputBytes) return std::nullopt;

  BitReader br{data + off, len - 8 - off, 0, 0, 0};
  std::vector<uint8_t> out;
  out.reserve(expectedSize);

  uint32_t bfinal = 0;
  do {
    uint32_t btype = 0;
    if (!br.readBits(1, bfinal) || !br.readBits(2, btype)) return std::nullopt;
    if (btype == 0) {
      uint8_t hdr[4]{};
      if (!br.readAlignedBytes(hdr, 4)) return std::nullopt;
      const uint16_t blockLen = static_cast<uint16_t>(hdr[0]) | static_cast<uint16_t>(hdr[1] << 8);
      const uint16_t nlen = static_cast<uint16_t>(hdr[2]) | static_cast<uint16_t>(hdr[3] << 8);
      if (static_cast<uint16_t>(~blockLen) != nlen) return std::nullopt;
      if (blockLen > maxOutputBytes - out.size()) return std::nullopt;
      const size_t base = out.size();
      out.resize(base + blockLen);
      if (!br.readAlignedBytes(out.data() + base, blockLen)) return std::nullopt;
    } else if (btype == 1) {
      HuffmanTable litLen, dist;
      if (!buildFixedTables(litLen, dist) ||
          !decodeHuffmanBlock(br, litLen, dist, out, maxOutputBytes))
        return std::nullopt;
    } else if (btype == 2) {
      HuffmanTable litLen, dist;
      if (!buildDynamicTables(br, litLen, dist) ||
          !decodeHuffmanBlock(br, litLen, dist, out, maxOutputBytes))
        return std::nullopt;
    } else {
      return std::nullopt;
    }
  } while (!bfinal);

  // Trailer must start right after the aligned end of the final DEFLATE block.
  br.alignByte();
  const size_t remainingBytes = (br.len - br.pos) + static_cast<size_t>(br.bitCount / 8);
  if (remainingBytes != 0) return std::nullopt;

  if (static_cast<uint32_t>(out.size()) != expectedSize) return std::nullopt;
  if (crc32(out.data(), out.size()) != expectedCrc) return std::nullopt;
  return out;
}

std::optional<std::string> decompressToString(const uint8_t* data, size_t len,
                                              size_t maxOutputBytes) {
  auto vec = decompress(data, len, maxOutputBytes);
  if (!vec) return std::nullopt;
  return std::string(reinterpret_cast<const char*>(vec->data()), vec->size());
}

}  // namespace edt::gzip
