// Execute translated paired Xenos vector/scalar microcode on D3D11 WARP.
// Build with clang-cl /std:c++20 /EHsc, linking d3d11.lib and d3dcompiler.lib.
#include "../runtime/gpu/xenos/translator.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return __LINE__; } } while (0)
int main() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, &context)));
    lc::xenos::Program program;
    program.type = lc::xenos::ShaderType::Pixel;
    // One paired MAD + ADD: c0*c1+c2 -> RGB, c2.w+c2.x -> alpha.
    // Identity swizzle has distinct X/Z, exposing the former wrong Z source.
    program.words = {(1u<<15)|(7u<<16)|(8u<<20), 0,
                     (11u<<24)|(0u<<16)|(1u<<8)|2u};
    program.controlFlow.push_back({(2ull<<44)|(1ull<<12)});
    auto translated = lc::xenos::translate(program);
    CHECK(translated.error.empty());
    const char shader[] = R"(
struct Out { float4 pos:SV_Position; float4 t[16]:TEXCOORD0; };
Out vs(uint id: SV_VertexID) {
    Out o; o.pos=float4(float2((id<<1)&2,id&2)*float2(2,-2)+float2(-1,1),0,1);
    [unroll] for(int i=0;i<16;++i)o.t[i]=0;
    return o;
}
)";
    ComPtr<ID3DBlob> vsCode, psCode;
    CHECK(SUCCEEDED(D3DCompile(shader, sizeof(shader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)));
    CHECK(SUCCEEDED(D3DCompile(translated.hlsl.data(), translated.hlsl.size(), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psCode, nullptr)));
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
    float constants[256][4]{};
    constants[1][0]=constants[1][1]=constants[1][2]=constants[1][3]=1;
    constants[2][0]=1;constants[2][1]=2;constants[2][2]=3;constants[2][3]=10;
    float shared[232]{}; shared[192]=7; // alpha test ALWAYS, no color clamp
    D3D11_BUFFER_DESC bd{};bd.Usage=D3D11_USAGE_IMMUTABLE;bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> cb, sb;
    D3D11_SUBRESOURCE_DATA initial{constants,0,0};bd.ByteWidth=sizeof(constants);
    CHECK(SUCCEEDED(device->CreateBuffer(&bd,&initial,&cb)));
    initial.pSysMem=shared;bd.ByteWidth=sizeof(shared);
    CHECK(SUCCEEDED(device->CreateBuffer(&bd,&initial,&sb)));
    ID3D11Buffer* buffers[]={cb.Get(),sb.Get()};context->PSSetConstantBuffers(0,2,buffers);
    context->Draw(3, 0);context->CopyResource(staging.Get(),target.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    CHECK(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)));
    const float* result=static_cast<const float*>(mapped.pData);
    float rgba[4];for(int i=0;i<4;++i)rgba[i]=result[i];context->Unmap(staging.Get(),0);
    std::printf("Actual output: %g %g %g %g\n",rgba[0],rgba[1],rgba[2],rgba[3]);
    CHECK(rgba[0]==1 && rgba[1]==2 && rgba[2]==3 && rgba[3]==11);
    std::printf("PASS: paired MAD/ADD output (%g,%g,%g,%g); wrong Z operand gives alpha 13\n",rgba[0],rgba[1],rgba[2],rgba[3]);
}
