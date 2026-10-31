#pragma once
#include <dxgiformat.h>
#include <cstdint>

namespace lc::gpu {
// UE3's 16-cubed color table: sixteen 16x16 slices at 32-pixel strides.
// Its atlas is data and must be rasterized/resolved at native texel centers.
inline bool isColorLookupAtlas(DXGI_FORMAT format, uint32_t samples, uint32_t depthControl,
                               float xScale, float yScale, float xOffset, float yOffset) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM && samples == 1 && !(depthControl & 2) &&
           xScale == 256 && yScale == -8 && xOffset == 256 && yOffset == 8;
}
}
