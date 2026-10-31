#pragma once
#include <array>
#include <cstdint>

namespace lc::gpu {
// Xenos 256-entry display table: packed B10/G10/R10, mask bits B/G/R.
// This is scanout conversion, applied to the completed game image before host UI.
struct DisplayGamma {
    std::array<std::array<float, 4>, 256> entries{};
    DisplayGamma() {
        for (unsigned i = 0; i < 256; ++i)
            entries[i] = {float(i) / 255, float(i) / 255, float(i) / 255, 1};
    }
    bool write(uint32_t index, uint32_t packed, uint32_t mask) {
        bool changed = false;
        for (unsigned rgb = 0; rgb < 3; ++rgb) {
            const unsigned component = 2 - rgb;
            if (!(mask & (1u << component))) continue;
            const float value = float((packed >> (component * 10)) & 1023) / 1023;
            auto& entry = entries[index & 255][rgb];
            changed |= entry != value;
            entry = value;
        }
        return changed;
    }
};

inline constexpr char kDisplayGammaHlsl[] = R"(
cbuffer DisplayGamma : register(b1) { float4 displayGamma[256]; };
float3 ApplyDisplayGamma(float3 color) {
    float3 position = saturate(color) * 255.0;
    uint3 lo = uint3(position), hi = min(lo + 1, 255);
    float3 a = float3(displayGamma[lo.x].r, displayGamma[lo.y].g, displayGamma[lo.z].b);
    float3 b = float3(displayGamma[hi.x].r, displayGamma[hi.y].g, displayGamma[hi.z].b);
    return lerp(a, b, frac(position));
}
)";
}
