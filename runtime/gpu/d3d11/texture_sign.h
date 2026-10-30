#pragma once
#include <cstdint>
#include <dxgiformat.h>

namespace lc::gpu {
// Keep signed filtering in the numeric domain. On the RTX 3070, GenerateMips
// on RGBA8_SNORM maps a +1/-1 byte average to -128 rather than zero. Floating
// mip chains avoid that driver path and retain the source's signed precision.
inline DXGI_FORMAT signedMipFormat(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8_SNORM: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8G8_SNORM: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_SNORM: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16_SNORM: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16G16_SNORM: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_SNORM: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return format;
    }
}

// Signed texels must be decoded before interpolation and mip generation.
// Only uniform signedness of the stored channels has a native SNORM view.
inline DXGI_FORMAT signedTextureFormat(uint32_t format, uint32_t signs) {
    unsigned channels;
    DXGI_FORMAT result;
    switch (format) {
    case 2: channels = 1; result = DXGI_FORMAT_R8_SNORM; break;
    case 10: channels = 2; result = DXGI_FORMAT_R8G8_SNORM; break;
    case 6: channels = 4; result = DXGI_FORMAT_R8G8B8A8_SNORM; break;
    case 24: channels = 1; result = DXGI_FORMAT_R16_SNORM; break;
    case 25: channels = 2; result = DXGI_FORMAT_R16G16_SNORM; break;
    case 26: channels = 4; result = DXGI_FORMAT_R16G16B16A16_SNORM; break;
    default: return DXGI_FORMAT_UNKNOWN;
    }
    for (unsigned c = 0; c < channels; ++c)
        if (((signs >> (2 * c)) & 3) != 1) return DXGI_FORMAT_UNKNOWN;
    return result;
}
}  // namespace lc::gpu
