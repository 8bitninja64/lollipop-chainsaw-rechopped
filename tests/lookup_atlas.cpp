#include "../runtime/gpu/d3d11/lookup_atlas.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char**) {
    using lc::gpu::isColorLookupAtlas;
    CHECK(isColorLookupAtlas(DXGI_FORMAT_R8G8B8A8_UNORM,1,0,256,-8,256,8));
    CHECK(!isColorLookupAtlas(DXGI_FORMAT_R8G8B8A8_UNORM,1,0,640,-360,640,360));
    CHECK(!isColorLookupAtlas(DXGI_FORMAT_R8G8B8A8_UNORM,2,0,256,-8,256,8));
    CHECK(!isColorLookupAtlas(DXGI_FORMAT_R8G8B8A8_UNORM,1,2,256,-8,256,8));
    CHECK(!isColorLookupAtlas(DXGI_FORMAT_R16G16B16A16_FLOAT,1,0,256,-8,256,8));
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr,argc>1?D3D_DRIVER_TYPE_HARDWARE:D3D_DRIVER_TYPE_WARP,
        nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context)));
    // Independent fixture for a data atlas with a half-texel offset and wrapped
    // column coordinate. Scaling rasterization moves its first sample across zero.
    const char* shader=R"(
struct V { float4 p:SV_Position; float2 uv:TEXCOORD0; };
V vs(uint id:SV_VertexID) {
 V o; float2 uv=float2((id<<1)&2,id&2);
 o.p=float4(uv*float2(2,-2)+float2(-1,1),0,1);
 o.uv=uv+float2(.5/512,0); return o;
}
float4 ps(V i):SV_Target { return float4(frac(i.uv.x*16-.03125),0,0,1); }
)";
    ComPtr<ID3DBlob> vc,pc; ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"vs","vs_5_0",0,0,&vc,nullptr)));
    CHECK(SUCCEEDED(D3DCompile(shader,strlen(shader),nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,&pc,nullptr)));
    CHECK(SUCCEEDED(device->CreateVertexShader(vc->GetBufferPointer(),vc->GetBufferSize(),nullptr,&vs)));
    CHECK(SUCCEEDED(device->CreatePixelShader(pc->GetBufferPointer(),pc->GetBufferSize(),nullptr,&ps)));
    D3D11_TEXTURE2D_DESC d{}; d.Width=1536; d.Height=48; d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
    d.Format=DXGI_FORMAT_R32G32B32A32_FLOAT; d.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> target,readback; ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d,nullptr,&target)));
    CHECK(SUCCEEDED(device->CreateRenderTargetView(target.Get(),nullptr,&rtv)));
    d.Usage=D3D11_USAGE_STAGING; d.BindFlags=0; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(SUCCEEDED(device->CreateTexture2D(&d,nullptr,&readback)));
    auto* view=rtv.Get(); context->OMSetRenderTargets(1,&view,nullptr);
    context->VSSetShader(vs.Get(),nullptr,0); context->PSSetShader(ps.Get(),nullptr,0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for(float scale : {1.0f,1.5f,2.0f,3.0f}) for(bool corrected : {false,true}) {
        float rasterScale=corrected && isColorLookupAtlas(DXGI_FORMAT_R8G8B8A8_UNORM,1,0,256,-8,256,8)?1:scale;
        D3D11_VIEWPORT viewport{0,0,512*rasterScale,16*rasterScale,0,1};
        context->RSSetViewports(1,&viewport); context->Draw(3,0);
        context->CopyResource(readback.Get(),target.Get()); D3D11_MAPPED_SUBRESOURCE mapped{};
        CHECK(SUCCEEDED(context->Map(readback.Get(),0,D3D11_MAP_READ,0,&mapped)));
        float first=static_cast<float*>(mapped.pData)[0]; context->Unmap(readback.Get(),0);
        if(corrected || scale==1) CHECK(std::abs(first)<.00001f); else CHECK(first>.98f);
        printf("scale %.1f native %d first column %.7f\n",scale,corrected,first);
    }
    // A driver whose interpolation rounds a step low (Mesa's lavapipe), modelled in the shader:
    // the first column of a slice wraps to 1; with the bias every column keeps its value.
    const char* lowShader="float4 ps(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target"
                          "{ return float4(frac(uv.x*16-.03125-2e-6),0,0,1); }";
    ComPtr<ID3DBlob> lowCode; ComPtr<ID3D11PixelShader> low;
    CHECK(SUCCEEDED(D3DCompile(lowShader,strlen(lowShader),nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,&lowCode,nullptr)));
    CHECK(SUCCEEDED(device->CreatePixelShader(lowCode->GetBufferPointer(),lowCode->GetBufferSize(),nullptr,&low)));
    context->PSSetShader(low.Get(),nullptr,0);
    for(bool biased : {false,true}) {
        D3D11_VIEWPORT viewport{biased?-lc::gpu::kColorLookupBias:0.0f,0,512,16,0,1};
        context->RSSetViewports(1,&viewport); context->Draw(3,0);
        context->CopyResource(readback.Get(),target.Get()); D3D11_MAPPED_SUBRESOURCE mapped{};
        CHECK(SUCCEEDED(context->Map(readback.Get(),0,D3D11_MAP_READ,0,&mapped)));
        int wrong=0;
        for(int x=0;x<512;++x)
            if(std::abs(static_cast<float*>(mapped.pData)[x*4]-(x%32)/32.0f)>.0005f) ++wrong;
        context->Unmap(readback.Get(),0);
        printf("low rounding, bias %d: %d wrong columns\n",biased,wrong);
        CHECK(biased ? wrong==0 : wrong>=1);
    }
    puts("PASS: native LUT texel centers at 720p, 1080p, 1440p and 4K; scaled negative control reproduces wrap");
}
