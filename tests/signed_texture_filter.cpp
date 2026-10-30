// Actual D3D11 filtering across the two's-complement zero boundary.
// Build with clang-cl /std:c++20 /EHsc, linking d3d11.lib and d3dcompiler.lib.
#include "../runtime/gpu/d3d11/texture_sign.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return __LINE__; } } while (0)
int main() {
    using lc::gpu::signedTextureFormat;
    CHECK(signedTextureFormat(10, 0x55) == DXGI_FORMAT_R8G8_SNORM);
    CHECK(signedTextureFormat(10, 0x05) == DXGI_FORMAT_R8G8_SNORM); // absent channels don't matter
    CHECK(signedTextureFormat(10, 0) == DXGI_FORMAT_UNKNOWN);
    CHECK(signedTextureFormat(10, 1) == DXGI_FORMAT_UNKNOWN); // mixed channels
    CHECK(signedTextureFormat(25, 0x55) == DXGI_FORMAT_R16G16_SNORM);
    CHECK(signedTextureFormat(18, 0x55) == DXGI_FORMAT_UNKNOWN);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, &context)));
    const char shader[] = R"(
Texture2D<float4> tex : register(t0); SamplerState samp : register(s0);
float4 vs(uint id: SV_VertexID): SV_Position {
    return float4(float2((id << 1) & 2, id & 2) * float2(2,-2) + float2(-1,1), 0, 1);
}
float4 ps(): SV_Target { return tex.SampleLevel(samp, float2(0.5,0.5), 0); }
)";
    ComPtr<ID3DBlob> vsCode, psCode;
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)));
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, nullptr)));
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 2; desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = signedTextureFormat(10, 0x55);
    desc.Usage = D3D11_USAGE_IMMUTABLE; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const uint8_t bytes[] = {1, 127, 255, 129}; // (+1,+127),(-1,-127)
    const D3D11_SUBRESOURCE_DATA data{bytes, sizeof(bytes), 0};
    ComPtr<ID3D11Texture2D> texture, target, staging;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)));
    ComPtr<ID3D11ShaderResourceView> view;
    CHECK(SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &view)));
    desc.Width = 1; desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)));
    ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)));
    desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    CHECK(SUCCEEDED(device->CreateSamplerState(&sd, &sampler)));
    auto* output = rtv.Get(); auto* input = view.Get(); auto* sample = sampler.Get();
    context->OMSetRenderTargets(1, &output, nullptr);
    const D3D11_VIEWPORT vp{0,0,1,1,0,1}; context->RSSetViewports(1, &vp);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs.Get(), nullptr, 0); context->PSSetShader(ps.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &input); context->PSSetSamplers(0, 1, &sample);
    context->Draw(3, 0); context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    CHECK(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
    const auto* result = static_cast<const float*>(mapped.pData);
    const float x = result[0], y = result[1]; context->Unmap(staging.Get(), 0);
    CHECK(std::abs(x) < 0.0001f && std::abs(y) < 0.0001f);
    // Exercise the former unsigned upload with the same device, texels and sampler.
    desc.Width = 2; desc.Format = DXGI_FORMAT_R8G8_UNORM;
    desc.Usage = D3D11_USAGE_IMMUTABLE; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    ComPtr<ID3D11Texture2D> unsignedTexture;
    ComPtr<ID3D11ShaderResourceView> unsignedView;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, &data, &unsignedTexture)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(unsignedTexture.Get(), nullptr, &unsignedView)));
    input = unsignedView.Get(); context->PSSetShaderResources(0, 1, &input);
    context->Draw(3, 0); context->CopyResource(staging.Get(), target.Get());
    CHECK(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
    const float filtered = static_cast<const float*>(mapped.pData)[0];
    context->Unmap(staging.Get(), 0);
    const float byte = std::round(filtered * 255.0f);
    const float old = std::fmax((byte >= 128 ? byte - 256 : byte) / 127.0f, -1.0f);
    CHECK(std::abs(old - x) > 0.99f);
    std::printf("PASS: SNORM midpoint (%g, %g); old UNORM/post-convert midpoint %g\n", x, y, old);
}
