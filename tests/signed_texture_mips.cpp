// Regression for signed mip filtering across zero. --hardware selects the same
// high-performance adapter as the game; default is deterministic D3D11 WARP.
#include "../runtime/gpu/d3d11/texture_sign.h"
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char** argv) {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    const bool hardware = argc > 1 && std::strcmp(argv[1], "--hardware") == 0;
    if (hardware) {
        CHECK(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
        CHECK(SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                           IID_PPV_ARGS(&adapter))));
        DXGI_ADAPTER_DESC1 description{};
        adapter->GetDesc1(&description);
        std::printf("Adapter: %ls\n", description.Description);
    }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter.Get(), hardware ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP,
                                     nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
    using lc::gpu::signedMipFormat;
    CHECK(signedMipFormat(DXGI_FORMAT_R8G8_SNORM) == DXGI_FORMAT_R16G16_FLOAT);
    CHECK(signedMipFormat(DXGI_FORMAT_R16G16_SNORM) == DXGI_FORMAT_R32G32_FLOAT);
    CHECK(signedMipFormat(DXGI_FORMAT_R8G8_UNORM) == DXGI_FORMAT_R8G8_UNORM);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 4;
    desc.MipLevels = 3; desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = signedMipFormat(DXGI_FORMAT_R8G8_SNORM);
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    UINT support = 0;
    CHECK(SUCCEEDED(device->CheckFormatSupport(desc.Format, &support)));
    CHECK(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN);
    ComPtr<ID3D11Texture2D> texture;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)));
    // Half-float values of +/-1/127 after decoding signed byte texels.
    // Keep Y negative throughout to catch accidental clamping to unsigned.
    uint16_t top[32];
    for (unsigned i = 0; i < 16; ++i) {
        top[2*i] = i % 2 ? 0xA008 : 0x2008;
        top[2*i+1] = 0xA008;
    }
    context->UpdateSubresource(texture.Get(), 0, nullptr, top, 16, 0);
    ComPtr<ID3D11ShaderResourceView> view;
    CHECK(SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &view)));
    context->GenerateMips(view.Get());
    desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    context->CopyResource(staging.Get(), texture.Get());
    for (UINT mip = 0; mip < 3; ++mip) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        CHECK(SUCCEEDED(context->Map(staging.Get(), mip, D3D11_MAP_READ, 0, &mapped)));
        bool valid = true;
        for (UINT y = 0; y < (4u >> mip); ++y) {
            auto* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
            for (UINT x = 0; x < (4u >> mip); ++x) {
                const uint16_t expected = mip ? 0 : x % 2 ? 0xA008 : 0x2008;
                valid &= row[2*x] == expected && row[2*x+1] == 0xA008;
            }
        }
        context->Unmap(staging.Get(), mip);
        CHECK(valid);
    }
    std::puts("PASS: signed mip averages remain zero; negative channel preserved at every level");
}
