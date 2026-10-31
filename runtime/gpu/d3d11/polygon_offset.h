#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace lc::gpu {
struct PolygonOffset { int32_t constant = 0; float slope = 0; };
// Xenos register semantics cross-checked against Xenia draw_util.h and xenos.h:
// https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/draw_util.h
// Guest offsets are absolute depth units; slope scales use 1/16 subpixels.
// D3D float depth bias is relative to the primitive exponent, so the constant
// conversion is an approximation preserving at least one guest 20e4 ULP.
inline PolygonOffset polygonOffset(uint32_t mode, bool polygonal, bool floatDepth,
                                   float frontScale, float frontOffset,
                                   float backScale, float backOffset, float resolutionScale) {
    float slope = 0, offset = 0;
    if (!polygonal) {
        if (mode & (1u << 13)) { slope = frontScale; offset = frontOffset; }
    } else {
        if ((mode & (1u << 11)) && !(mode & 1)) { slope = frontScale; offset = frontOffset; }
        if ((mode & (1u << 12)) && !(mode & 2) && slope == 0 && offset == 0) {
            slope = backScale; offset = backOffset;
        }
    }
    PolygonOffset result;
    if (std::isfinite(slope)) result.slope = slope * (resolutionScale / 16.0f);
    if (std::isfinite(offset) && offset != 0) {
        const double quantum = floatDepth ? 2097152.0 : 16777215.0;
        const int multiplier = floatDepth ? 8 : 1;
        const double steps = (std::min)(std::ceil(std::abs(double(offset)) * quantum), double(INT32_MAX / multiplier));
        result.constant = int32_t(steps) * multiplier;
        if (offset < 0) result.constant = -result.constant;
    }
    return result;
}
}
