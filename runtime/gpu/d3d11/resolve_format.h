#pragma once
#include <dxgiformat.h>
#include <cstdint>

namespace lc::gpu {
// Both guest formats store normalized 10-bit RGB and 2-bit alpha. A resolve
// converts to the destination representation even when its source is HDR.
inline DXGI_FORMAT resolveColorFormat(uint32_t destination, DXGI_FORMAT source) {
    return destination == 7 || destination == 54 ? DXGI_FORMAT_R10G10B10A2_UNORM : source;
}
}
