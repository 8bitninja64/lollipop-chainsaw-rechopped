// Execute shared Xenos loop constants through translated microcode on D3D11 WARP.
// Build with clang-cl /std:c++20 /EHsc, linking d3d11.lib and d3dcompiler.lib.
#include "../runtime/gpu/xenos/translator.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return __LINE__; } } while (0)
int main(int argc, char** argv) {
    const unsigned loopId = argc > 1 ? unsigned(std::atoi(argv[1])) : 31;
    const unsigned count = argc > 2 ? unsigned(std::atoi(argv[2])) : 3;
    const int colorExponent = argc > 4 ? std::atoi(argv[4]) : 0;
    CHECK(loopId < 32 && count < 16);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, argc > 3 && std::strcmp(argv[3], "hardware") == 0 ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, &context)));
    lc::xenos::Program program;
    program.type = lc::xenos::ShaderType::Pixel;
    // Accumulate c0 count times, then export r0. Loop IDs are shared by stages.
    const uint32_t retain = uint32_t(lc::xenos::ScalarOpcode::RetainPrev) << 26;
    program.words = { (15u<<16)|retain, 0, (1u<<31),
                      (1u<<15)|(15u<<16)|retain, 0, (2u<<24)|(1u<<31)|(1u<<30) };
    program.controlFlow = {{(7ull<<44)|(uint64_t(loopId)<<16)|3},
                           {(1ull<<44)|(1ull<<12)},
                           {(8ull<<44)|(uint64_t(loopId)<<16)|1},
                           {(2ull<<44)|(1ull<<12)|1}};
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
    for(int i=0;i<4;++i) constants[0][i]=float(i+1);
    float shared[236]{}; shared[192]=7; // alpha test ALWAYS
    shared[232] = float(colorExponent);
    if (colorExponent) {
        shared[192] = 2; // EQUAL: alpha test must observe the unbiased shader output.
        shared[193] = float(count * 4);
    }
    const uint32_t loop = count | (1u<<16);
    std::memcpy(shared+8+loopId,&loop,sizeof(loop));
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
    for(int i=0;i<4;++i) CHECK(rgba[i]==std::ldexp(float(count*(i+1)), colorExponent));
    std::printf("PASS: shared loop %u executed %u times\n",loopId,count);
}
