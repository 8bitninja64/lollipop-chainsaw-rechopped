#include "../runtime/gpu/d3d11/depth_clear.h"
#include <cstdio>
#include <cmath>
#include <cstring>
#include <initializer_list>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char**) {
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, argc > 1 ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP,
        nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
    lc::gpu::DepthStencilClear clear;
    for (bool floating : {false, true}) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = desc.Height = 8;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = floating ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> texture, readback;
        CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)));
        D3D11_DEPTH_STENCIL_VIEW_DESC view{};
        view.Format = floating ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
        view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11DepthStencilView> target;
        CHECK(SUCCEEDED(device->CreateDepthStencilView(texture.Get(), &view, &target)));
        context->ClearDepthStencilView(target.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.75f, 0xA5);
        // One atlas cell: preserve stencil's high nibble and all outside pixels.
        CHECK(clear.draw(device.Get(), context.Get(), target.Get(), 8, 8, {1,2,4,6},
                         D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.25f, 0x3C, 0x0F));
        // A disjoint stencil-only cell must retain depth and its low nibble.
        CHECK(clear.draw(device.Get(), context.Get(), target.Get(), 8, 8, {5,0,8,3},
                         D3D11_CLEAR_STENCIL, 0.0f, 0x50, 0xF0));
        // A depth-only cell must retain stencil.
        CHECK(clear.draw(device.Get(), context.Get(), target.Get(), 8, 8, {5,5,7,8},
                         D3D11_CLEAR_DEPTH, 0.5f, 0, 255));
        context->OMSetRenderTargets(0, nullptr, nullptr);
        desc.BindFlags = 0; desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &readback)));
        context->CopyResource(readback.Get(), texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        CHECK(SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
        for (unsigned y=0; y<8; ++y) for (unsigned x=0; x<8; ++x) {
            auto* pixel = static_cast<const unsigned char*>(mapped.pData) + y*mapped.RowPitch + x*(floating ? 8 : 4);
            unsigned bits; memcpy(&bits, pixel, 4);
            float depth; unsigned stencil;
            if (floating) { memcpy(&depth, pixel, 4); stencil=pixel[4]; }
            else { depth=float(bits & 0xFFFFFF)/16777215.0f; stencil=bits>>24; }
            bool cell1=x>=1 && x<4 && y>=2 && y<6;
            bool cell2=x>=5 && y<3;
            bool cell3=x>=5 && x<7 && y>=5;
            CHECK(std::abs(depth-(cell1 ? 0.25f : cell3 ? 0.5f : 0.75f)) < 0.000001f);
            CHECK(stencil==(cell1 ? 0xACu : cell2 ? 0x55u : 0xA5u));
        }
        context->Unmap(readback.Get(), 0);
    }
    puts("PASS: rectangle bounds, masked stencil, depth-only and stencil-only clears (D24 and D32)");
}
