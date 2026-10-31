#include "../runtime/gpu/d3d11/display_gamma.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <string>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char**) {
    lc::gpu::DisplayGamma table;
    CHECK(table.write(17, (900u << 20) | (500u << 10) | 100u, 5));
    CHECK(table.entries[17][0] == 900.0f/1023 && table.entries[17][2] == 100.0f/1023);
    CHECK(table.entries[17][1] == 17.0f/255); // Mask preserves green.
    CHECK(!table.write(17, 0, 0));
    table = {};
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, argc > 1 ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP,
        nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> target, staging; ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)));
    desc.BindFlags = 0; desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    std::string shader = std::string(lc::gpu::kDisplayGammaHlsl) + R"(
cbuffer Input : register(b0) { float4 value; };
float4 vs(uint id:SV_VertexID):SV_Position {
 float2 uv=float2((id<<1)&2,id&2); return float4(uv*float2(2,-2)+float2(-1,1),0,1);
}
float4 ps():SV_Target { return float4(ApplyDisplayGamma(value.rgb), value.a); }
)";
    ComPtr<ID3DBlob> vsCode, psCode; ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(D3DCompile(shader.data(), shader.size(), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)));
    CHECK(SUCCEEDED(D3DCompile(shader.data(), shader.size(), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, nullptr)));
    CHECK(SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)));
    D3D11_BUFFER_DESC bd{}; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.ByteWidth = sizeof(table.entries);
    ComPtr<ID3D11Buffer> ramp, input;
    CHECK(SUCCEEDED(device->CreateBuffer(&bd, nullptr, &ramp)));
    bd.ByteWidth = 16; CHECK(SUCCEEDED(device->CreateBuffer(&bd, nullptr, &input)));
    auto* output=rtv.Get(); context->OMSetRenderTargets(1,&output,nullptr);
    ID3D11Buffer* buffers[] = {input.Get(), ramp.Get()}; context->PSSetConstantBuffers(0,2,buffers);
    const D3D11_VIEWPORT viewport{0,0,1,1,0,1}; context->RSSetViewports(1,&viewport);
    context->VSSetShader(vs.Get(),nullptr,0); context->PSSetShader(ps.Get(),nullptr,0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (unsigned test = 0; test < 3; ++test) {
        float value[] = {16.0f/255, 128.0f/255, 1, .37f};
        float expected[] = {value[0], value[1], 1, .37f};
        if (test == 1) {
            // Nonlinear shadow/midtone entries observed in the guest display table.
            table.write(16, 0x0781E078, 7); table.write(128, 0x21D8761D, 7);
            expected[0] = 120.0f/1023; expected[1] = 541.0f/1023;
        } else if (test == 2) {
            table = {}; value[0] = -.1f; value[1] = 1.1f; value[2] = .12345f;
            expected[0] = 0; expected[1] = 1; expected[2] = value[2];
        }
        context->UpdateSubresource(input.Get(),0,nullptr,value,0,0);
        context->UpdateSubresource(ramp.Get(),0,nullptr,table.entries.data(),0,0);
        context->Draw(3,0); context->CopyResource(staging.Get(),target.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        CHECK(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)));
        const auto* result = static_cast<const float*>(mapped.pData);
        for(unsigned c=0;c<4;++c) CHECK(std::abs(result[c]-expected[c]) < .00001f);
        context->Unmap(staging.Get(),0);
    }
    puts("PASS: display gamma identity, nonlinear table, RGB masks, interpolation, clamping and alpha preservation");
}
