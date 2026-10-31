#pragma once
#include <algorithm>
#include <cstdint>

namespace lc::gpu {
struct ResolveRegion {
    int32_t left, top, right, bottom;
    uint32_t destinationX, destinationY;
};
// A resolve addresses destination texels using the rasterized coordinates, not
// coordinates rebased to the rectangle's top-left. A containing texture adds a
// further offset for an interior guest base address (for example an atlas tile).
inline ResolveRegion placeResolveRegion(int32_t left, int32_t top, int32_t right, int32_t bottom,
                                       uint32_t baseX, uint32_t baseY, uint32_t width, uint32_t height,
                                       bool compactVolumeSlice = false) {
    const uint32_t x = baseX + (compactVolumeSlice ? 0u : uint32_t(left));
    const uint32_t y = baseY + (compactVolumeSlice ? 0u : uint32_t(top));
    right = (std::min)(right, left + int32_t(width - (std::min)(x, width)));
    bottom = (std::min)(bottom, top + int32_t(height - (std::min)(y, height)));
    return {left, top, right, bottom, x, y};
}
}
