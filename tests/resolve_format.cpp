#include "../runtime/gpu/d3d11/resolve_format.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char**) {
    CHECK(lc::gpu::resolveColorFormat(32, DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_R16G16B16A16_FLOAT);
    CHECK(lc::gpu::resolveColorFormat(7, DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_R10G10B10A2_UNORM);
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, argc > 1 ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP,
        nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    float hdr[] = {0.25f, 2.0f, 8.0f, 0.8f}; D3D11_SUBRESOURCE_DATA data{hdr, sizeof(hdr), 0};
    ComPtr<ID3D11Texture2D> source, target, staging; ComPtr<ID3D11ShaderResourceView> view;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, &data, &source)));
    CHECK(SUCCEEDED(device->CreateShaderResourceView(source.Get(), nullptr, &view)));
    desc.Format = lc::gpu::resolveColorFormat(54, desc.Format); desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)));
    ComPtr<ID3D11RenderTargetView> rtv; CHECK(SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)));
    desc.BindFlags = 0; desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    const char shader[] = R"(
Texture2D<float4> source : register(t0);
float4 vs(uint id:SV_VertexID):SV_Position {
 float2 uv=float2((id<<1)&2,id&2); return float4(uv*float2(2,-2)+float2(-1,1),0,1);
}
float4 ps(float4 pos:SV_Position):SV_Target { return source.Load(int3(int2(pos.xy),0)); }
)";
    ComPtr<ID3DBlob> vsCode, psCode; ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)));
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, nullptr)));
    CHECK(SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)));
    auto* targetView=rtv.Get(); auto* sourceView=view.Get();
    context->OMSetRenderTargets(1,&targetView,nullptr); context->PSSetShaderResources(0,1,&sourceView);
    const D3D11_VIEWPORT viewport{0,0,1,1,0,1};context->RSSetViewports(1,&viewport);
    context->VSSetShader(vs.Get(),nullptr,0);context->PSSetShader(ps.Get(),nullptr,0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);context->Draw(3,0);
    context->CopyResource(staging.Get(),target.Get());D3D11_MAPPED_SUBRESOURCE mapped{};
    CHECK(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)));
    uint32_t packed;std::memcpy(&packed,mapped.pData,4);context->Unmap(staging.Get(),0);
    CHECK((packed&1023)==256 && ((packed>>10)&1023)==1023 && ((packed>>20)&1023)==1023 && (packed>>30)==2);
    printf("PASS: HDR resolve converts to requested UNORM10; packed=%08X\n",packed);
}
