#pragma once

#include <cstddef>

namespace kantoku::gui {

// One frontend file embedded into the executable at build time.
struct EmbeddedAsset {
  const char* path;        // Virtual-host path, for example "index.html".
  const char* mime_type;   // Value for the Content-Type response header.
  const unsigned char* data;
  std::size_t size;
};

extern const EmbeddedAsset kEmbeddedAssets[];
extern const std::size_t kEmbeddedAssetCount;

}  // namespace kantoku::gui
