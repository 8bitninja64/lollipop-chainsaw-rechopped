#pragma once

namespace lc::gpu {
// The two 32-bit 2:10:10:10 EDRAM views contain identical bits, not identical
// numeric colors. Xenos' unsigned 7e3 RGB has exponent bias 3 (max 31.875).
// Keep the shader shared with the GPU round-trip regression test.
inline constexpr char kColorAliasShader[] = R"(
Texture2D<float4> source : register(t0);
cbuffer Alias : register(b0) { uint toFloat; uint3 unused; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint3 encode7e3(float3 value) {
    value = clamp(value, 0.0, 31.875);
    uint3 bits = asuint(value);
    uint3 normal = (bits - 0x3E000000u + 0x7FFFu + ((bits >> 16) & 1u)) >> 16;
    return value < 0.25 ? uint3(round(value * 512.0)) : normal;
}
float3 decode7e3(uint3 value) {
    return value < 128u ? float3(value) / 512.0 : asfloat((value << 16) + 0x3E000000u);
}
float4 ps(float4 position : SV_Position) : SV_Target {
    float4 color = source.Load(int3(int2(position.xy), 0));
    return float4(toFloat ? decode7e3(uint3(round(saturate(color.rgb) * 1023.0)))
                          : float3(encode7e3(color.rgb)) / 1023.0,
                  round(saturate(color.a) * 3.0) / 3.0);
}
)";
}
