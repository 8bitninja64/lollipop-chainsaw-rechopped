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
// Each slice's first texel samples frac() at exactly 0. A driver that interpolates one rounding
// step lower (Mesa's lavapipe) wraps it to 1: dark scene pixels turn bright red. Moving the table's
// geometry this far left (pixels) keeps the coordinate above 0; colors change by < 0.1/255.
inline constexpr float kColorLookupBias = 1.0f / 256;
}
