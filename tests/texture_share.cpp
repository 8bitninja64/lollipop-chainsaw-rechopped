// Identical texture bytes uploaded at another address share the decoded D3D view;
// different bytes, a different mip setting or "nosharetex" do not.
#include "../runtime/gpu/d3d11/texture_cache.cpp"
#include <wrl/client.h>
#include <cstdarg>
using Microsoft::WRL::ComPtr;
static bool noShare = false;
namespace lc {
bool traceEnabled(const char* name) {
    return std::strcmp(name, "nowatchtex") == 0 || (noShare && std::strcmp(name, "nosharetex") == 0);
}
void logf(const char* fmt, ...) { va_list args; va_start(args,fmt); vprintf(fmt,args); puts(""); va_end(args); }
GuestThread* currentThread() { return nullptr; }
std::string guestBacktrace(const PPCContext&, int) { return {}; }
namespace host { const Settings& settings() { static Settings value; return value; } }
}
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while(0)
static lc::gpu::TextureFetch fetchAt(uint32_t address, uint32_t maxLevel) {
    lc::gpu::TextureFetch fetch;
    fetch.words[0] = 2 | (2u << 22) | 0x80000000u;  // tiled, pitch 64 texels
    fetch.words[1] = address | 18;                   // DXT1
    fetch.words[2] = 63 | (63 << 13);                // 64x64
    fetch.words[3] = (1u << 23);                     // linear mip filter
    fetch.words[4] = maxLevel << 6;
    fetch.words[5] = 1 << 9;                         // 2D
    return fetch;
}
int main(int argc, char**) {
    noShare = argc > 1;
    auto mem = std::make_unique<lc::Memory>(); lc::memory = mem.get();
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context)));
    lc::gpu::TextureCache cache; cache.initialize(device.Get(),context.Get());
    const uint32_t a = 0x01000000, b = 0x01100000, c = 0x01200000, d = 0x01300000;
    for (uint32_t address : {a, b, c, d}) {
        auto* bytes = mem->host(lc::Memory::fromPhysical(address));
        for (unsigned i = 0; i < 16 * 16; ++i) {
            const uint16_t color = address == c ? 0x07E0 : 0xF800;
            std::memcpy(bytes + lc::gpu::tiledOffset(i % 16, i / 16, 16, 3) * 8, &color, 2);
        }
    }
    auto* first = cache.view(fetchAt(a, 6));
    auto* same = cache.view(fetchAt(b, 6));
    auto* other = cache.view(fetchAt(c, 6));
    auto* noMips = cache.view(fetchAt(d, 0));  // same bytes as a
    CHECK(first && same && other && noMips);
    if (noShare) {
        CHECK(first != same);
        puts("PASS: nosharetex uploads separately");
        return 0;
    }
    CHECK(first == same);    // same bytes, other address
    CHECK(other != first);   // different bytes
    CHECK(noMips != first);  // no mip chain: another decoded result
    puts("PASS: identical texture bytes share one view; other bytes or mip settings do not");
}
