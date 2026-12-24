#pragma once
// Build-time gzip-compressed static web assets and optional zlgcan.dll embedded directly
// into edt_lib (generated into build/generated/embedded_assets.cpp by scripts/embed_assets.ps1).

#include <cstddef>
#include <cstdint>

namespace edt::assets {

struct EmbeddedAsset {
  const char* name;
  const uint8_t* gzData;
  size_t gzSize;
  size_t rawSize;
  uint32_t crc32;
};

// Finds an embedded top-level web asset by exact filename, or nullptr.
const EmbeddedAsset* findWebAsset(const char* name);

// Returns the embedded optional x64 zlgcan.dll descriptor, or nullptr if not bundled.
const EmbeddedAsset* embeddedZlgCanDll();

}  // namespace edt::assets
