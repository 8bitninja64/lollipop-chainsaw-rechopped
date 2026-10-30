// Exercise the production cube upload and mip path with six distinct BC1 faces.
#include "../runtime/gpu/d3d11/texture_cache.cpp"
#include <wrl/client.h>
#include <dxgi1_6.h>
#include <cstdarg>
using Microsoft::WRL::ComPtr;
namespace lc {
bool traceEnabled(const char* name) { return std::strcmp(name, "nowatchtex") == 0; }
void logf(const char* fmt, ...) { va_list args; va_start(args,fmt); vprintf(fmt,args); puts(""); va_end(args); }
GuestThread* currentThread() { return nullptr; }
std::string guestBacktrace(const PPCContext&, int) { return {}; }
namespace host { const Settings& settings() { static Settings value; return value; } }
}
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while(0)
int main(int argc, char** argv) {
    const bool hardware = argc > 1 && std::strcmp(argv[1], "--hardware") == 0;
    ComPtr<IDXGIFactory6> factory; ComPtr<IDXGIAdapter1> adapter;
    if (hardware) {
        CHECK(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
        CHECK(SUCCEEDED(factory->EnumAdapterByGpuPreference(0,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,IID_PPV_ARGS(&adapter))));
    }
    const bool linear = argc > 2 && std::strcmp(argv[2], "--linear") == 0;
    auto mem = std::make_unique<lc::Memory>(); lc::memory = mem.get();
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(adapter.Get(),hardware ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context)));
    lc::gpu::TextureCache cache; cache.initialize(device.Get(),context.Get());
    lc::gpu::TextureFetch fetch;
    fetch.words[0] = 2 | (2u << 22) | (linear ? 0 : 0x80000000u);
    fetch.words[1] = 0x01000000 | 18;
    fetch.words[2] = 63 | (63 << 13) | (5u << 26);
    fetch.words[3] = (1u << 23);
    fetch.words[4] = 6 << 6;
    fetch.words[5] = 3 << 9;
    const uint16_t colors[6] = {0xF800,0x07E0,0x001F,0xFFE0,0xF81F,0x07FF};
    const uint8_t expected[6][3] = {{255,0,0},{0,255,0},{0,0,255},{255,255,0},{255,0,255},{0,255,255}};
    auto* bytes=mem->host(lc::Memory::fromPhysical(0x01000000));
    for(unsigned face=0;face<6;++face) for(unsigned y=0;y<16;++y) for(unsigned x=0;x<16;++x) {
        const size_t offset=face*8192+(linear ? y*32+x : lc::gpu::tiledOffset(x,y,16,3))*8;
        memcpy(bytes+offset,&colors[face],2);
    }
    auto* cube=cache.view(fetch); CHECK(cube);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; cube->GetDesc(&vd);
    CHECK(vd.ViewDimension==D3D11_SRV_DIMENSION_TEXTURECUBE);
    ComPtr<ID3D11Resource> resource; cube->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture; CHECK(SUCCEEDED(resource.As(&texture)));
    D3D11_TEXTURE2D_DESC td{}; texture->GetDesc(&td);
    CHECK(td.ArraySize==6 && td.MipLevels==7 && td.Format==DXGI_FORMAT_R8G8B8A8_UNORM);
    td.Usage=D3D11_USAGE_STAGING;td.BindFlags=td.MiscFlags=0;td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;CHECK(SUCCEEDED(device->CreateTexture2D(&td,nullptr,&staging)));
    context->CopyResource(staging.Get(),texture.Get());
    for(unsigned face=0;face<6;++face) for(unsigned mip=0;mip<7;++mip) {
        D3D11_MAPPED_SUBRESOURCE mapped{};CHECK(SUCCEEDED(context->Map(staging.Get(),face*7+mip,D3D11_MAP_READ,0,&mapped)));
        for(unsigned y=0;y<(64u>>mip);++y) for(unsigned x=0;x<(64u>>mip);++x) {
            const auto* pixel=static_cast<const uint8_t*>(mapped.pData)+y*mapped.RowPitch+x*4;
            CHECK(memcmp(pixel,expected[face],3)==0 && pixel[3]==255);
        }
        context->Unmap(staging.Get(),face*7+mip);
    }
    fetch.words[5]=1<<9;
    auto* flat=cache.view(fetch);CHECK(flat && flat!=cube);
    flat->GetDesc(&vd);CHECK(vd.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D);
    puts("PASS: six BC1 cube faces, every mip texel, distinct 2D cache key");
}
