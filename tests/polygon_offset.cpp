// Verify coplanar decal separation with actual D3D11 depth tests (synthetic geometry).
// Build with clang-cl /std:c++20 /EHsc, linking d3d11.lib and d3dcompiler.lib.
#include "../runtime/gpu/d3d11/polygon_offset.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return __LINE__; } } while (0)
int main(int argc, char** argv) {
    const bool hardware = argc > 1 && std::strcmp(argv[1], "--hardware") == 0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, &context)));
    using lc::gpu::polygonOffset;
    CHECK(polygonOffset(0,true,true,16,0.001f,0,0,1).constant==0);
    CHECK(polygonOffset(0x1802,true,true,16,0,0,0,2).slope==2);
    CHECK(polygonOffset(0x1801,true,true,16,0,32,0,1).slope==2);
    CHECK(polygonOffset(0x1802,false,true,16,0.001f,0,0,1).constant==0);
    CHECK(polygonOffset(0x2000,false,true,16,0.001f,0,0,1).constant>0);
    const char shader[] = R"(
float4 vs(uint id: SV_VertexID):SV_Position {
    return float4(float2((id<<1)&2,id&2)*float2(2,-2)+float2(-1,1),0.5,1);
}
float4 ps():SV_Target { return float4(1,0,0,1); }
)";
    ComPtr<ID3DBlob> vsCode, psCode;
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)));
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, nullptr)));
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    ComPtr<ID3D11Texture2D> target, staging;
    desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)));
    ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)));
    desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    auto* output = rtv.Get();
    context->OMSetRenderTargets(1, &output, nullptr);
    const D3D11_VIEWPORT vp{0,0,1,1,0,1}; context->RSSetViewports(1, &vp);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs.Get(), nullptr, 0); context->PSSetShader(ps.Get(), nullptr, 0);
    for (bool floating : {false,true}) {
        D3D11_TEXTURE2D_DESC dd{};
        dd.Width=dd.Height=dd.MipLevels=dd.ArraySize=dd.SampleDesc.Count=1;
        dd.Format=floating ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.BindFlags=D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> depth; ComPtr<ID3D11DepthStencilView> dsv;
        CHECK(SUCCEEDED(device->CreateTexture2D(&dd,nullptr,&depth)));
        CHECK(SUCCEEDED(device->CreateDepthStencilView(depth.Get(),nullptr,&dsv)));
        context->OMSetRenderTargets(1,&output,dsv.Get());
        for (int sign : {-1,1}) for (bool enabled : {false,true}) {
            D3D11_DEPTH_STENCIL_DESC ds{}; ds.DepthEnable=TRUE;
            ds.DepthFunc=sign>0 ? D3D11_COMPARISON_GREATER : D3D11_COMPARISON_LESS;
            ComPtr<ID3D11DepthStencilState> dss;
            CHECK(SUCCEEDED(device->CreateDepthStencilState(&ds,&dss)));
            context->OMSetDepthStencilState(dss.Get(),0);
            D3D11_RASTERIZER_DESC rd{}; rd.FillMode=D3D11_FILL_SOLID; rd.CullMode=D3D11_CULL_NONE; rd.DepthClipEnable=TRUE;
            auto bias=polygonOffset(enabled?0x1802:0,true,floating,0,sign*0.00001f,0,0,1);
            rd.DepthBias=bias.constant; rd.SlopeScaledDepthBias=bias.slope;
            ComPtr<ID3D11RasterizerState> rs;
            CHECK(SUCCEEDED(device->CreateRasterizerState(&rd,&rs)));
            context->RSSetState(rs.Get());
            // D24 stores 0.5 rounded upward. A GREATER test rejects the identical
            // unbiased primitive; floating depth supports both comparison directions.
            if (!floating && sign<0) continue;
            const float clear[4]={0,0,0,0}; context->ClearRenderTargetView(output,clear);
            context->ClearDepthStencilView(dsv.Get(),D3D11_CLEAR_DEPTH,0.5f,0);
            context->Draw(3,0); context->CopyResource(staging.Get(),target.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            CHECK(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)));
            float red=static_cast<const float*>(mapped.pData)[0];context->Unmap(staging.Get(),0);
            CHECK(red==(enabled?1.0f:0.0f));
        }
    }
    puts("PASS: coplanar depth rejection without offset; separation with guest offset (D24 and D32, forward/reverse depth)");
}
