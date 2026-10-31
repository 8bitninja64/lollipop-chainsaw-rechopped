#include "../runtime/gpu/d3d11/color_alias.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char**) {
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, argc > 1 ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP,
        nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
    std::array<uint32_t, 1024> pixels;
    for (uint32_t i = 0; i < pixels.size(); ++i)
        pixels[i] = i | ((1023-i) << 10) | (((i*17)&1023) << 20) | ((i&3) << 30);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=1024; desc.Height=desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
    D3D11_SUBRESOURCE_DATA initial{pixels.data(), sizeof(pixels), 0};
    ComPtr<ID3D11Texture2D> packed, restored, floats;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, &initial, &packed)));
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &restored)));
    desc.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &floats)));
    ComPtr<ID3D11ShaderResourceView> packedView, floatView;
    ComPtr<ID3D11RenderTargetView> floatTarget, restoredTarget;
    CHECK(SUCCEEDED(device->CreateShaderResourceView(packed.Get(),nullptr,&packedView)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(floats.Get(),nullptr,&floatView)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(floats.Get(),nullptr,&floatTarget)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(restored.Get(),nullptr,&restoredTarget)));
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    CHECK(SUCCEEDED(D3DCompile(lc::gpu::kColorAliasShader, sizeof(lc::gpu::kColorAliasShader), nullptr,
        nullptr,nullptr,"vs","vs_5_0",0,0,&vsCode,&errors)));
    CHECK(SUCCEEDED(D3DCompile(lc::gpu::kColorAliasShader, sizeof(lc::gpu::kColorAliasShader), nullptr,
        nullptr,nullptr,"ps","ps_5_0",0,0,&psCode,&errors)));
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(),vsCode->GetBufferSize(),nullptr,&vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(),psCode->GetBufferSize(),nullptr,&ps)));
    D3D11_BUFFER_DESC cb{}; cb.ByteWidth=16; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> constants; CHECK(SUCCEEDED(device->CreateBuffer(&cb,nullptr,&constants)));
    auto* buffer=constants.Get(); context->PSSetConstantBuffers(0,1,&buffer);
    const D3D11_VIEWPORT viewport{0,0,1024,1,0,1}; context->RSSetViewports(1,&viewport);
    context->VSSetShader(vs.Get(),nullptr,0); context->PSSetShader(ps.Get(),nullptr,0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto draw=[&](uint32_t direction, ID3D11RenderTargetView* target, ID3D11ShaderResourceView* source) {
        uint32_t data[4]={direction,0,0,0}; context->UpdateSubresource(buffer,0,nullptr,data,0,0);
        ID3D11ShaderResourceView* none=nullptr; context->PSSetShaderResources(0,1,&none);
        context->OMSetRenderTargets(1,&target,nullptr); context->PSSetShaderResources(0,1,&source); context->Draw(3,0);
    };
    draw(1,floatTarget.Get(),packedView.Get());
    desc.BindFlags=0; desc.Usage=D3D11_USAGE_STAGING; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stagingFloat;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,&stagingFloat)));
    context->CopyResource(stagingFloat.Get(),floats.Get()); D3D11_MAPPED_SUBRESOURCE mapped{};
    CHECK(SUCCEEDED(context->Map(stagingFloat.Get(),0,D3D11_MAP_READ,0,&mapped)));
    auto* values=static_cast<const float*>(mapped.pData);
    // Independent mathematical reference, including all subnormals and exponent transitions.
    for (uint32_t i=0;i<1024;++i) {
        const float expected=i<128 ? float(i)/512.0f : std::ldexp(1.0f+float(i&127)/128.0f,int(i>>7)-3);
        CHECK(values[i*4]==expected);
        CHECK(std::abs(values[i*4+3]-float(i&3)/3.0f)<0.000001f);
    }
    context->Unmap(stagingFloat.Get(),0);
    draw(0,restoredTarget.Get(),floatView.Get());
    desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM; ComPtr<ID3D11Texture2D> staging;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,&staging)));
    context->CopyResource(staging.Get(),restored.Get());
    CHECK(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)));
    CHECK(std::memcmp(mapped.pData,pixels.data(),sizeof(pixels))==0);
    context->Unmap(staging.Get(),0);
    puts("PASS: all 1024 7e3 values and 4 alpha codes survive GPU alias round trip");
}
