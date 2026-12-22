#include "texture_cache.h"
#include "host/settings.h"
#include "kernel/kernel.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

namespace lc::gpu {
namespace {

template <typename T> void release(T*& object) {
    if (object) object->Release();
    object = nullptr;
}

// How a guest format is stored on the host.
struct FormatInfo {
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    uint32_t blockSize = 1;     // texels per block edge (4 for BC formats)
    uint32_t bytesPerBlock = 4;
    enum class Convert { Copy, R5G6B5, R5G5B5A1, R4G4B4A4 } convert = Convert::Copy;
};

bool formatInfo(uint32_t format, FormatInfo& info) {
    using C = FormatInfo::Convert;
    switch (format) {
    case 2: info = {DXGI_FORMAT_R8_UNORM, 1, 1}; return true;                       // 8
    case 3: info = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 2, C::R5G5B5A1}; return true;     // 1_5_5_5
    case 4: info = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 2, C::R5G6B5}; return true;       // 5_6_5
    case 6: case 14: info = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4}; return true;        // 8_8_8_8
    case 7: info = {DXGI_FORMAT_R10G10B10A2_UNORM, 1, 4}; return true;              // 2_10_10_10
    case 10: info = {DXGI_FORMAT_R8G8_UNORM, 1, 2}; return true;                    // 8_8
    case 15: info = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 2, C::R4G4B4A4}; return true;    // 4_4_4_4
    case 18: info = {DXGI_FORMAT_BC1_UNORM, 4, 8}; return true;                     // DXT1
    case 19: info = {DXGI_FORMAT_BC2_UNORM, 4, 16}; return true;                    // DXT2_3
    case 20: info = {DXGI_FORMAT_BC3_UNORM, 4, 16}; return true;                    // DXT4_5
    case 24: info = {DXGI_FORMAT_R16_UNORM, 1, 2}; return true;                     // 16
    case 25: info = {DXGI_FORMAT_R16G16_UNORM, 1, 4}; return true;                  // 16_16
    case 26: info = {DXGI_FORMAT_R16G16B16A16_UNORM, 1, 8}; return true;            // 16_16_16_16
    case 30: info = {DXGI_FORMAT_R16_FLOAT, 1, 2}; return true;
    case 31: info = {DXGI_FORMAT_R16G16_FLOAT, 1, 4}; return true;
    case 32: info = {DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 8}; return true;
    case 36: info = {DXGI_FORMAT_R32_FLOAT, 1, 4}; return true;
    case 37: info = {DXGI_FORMAT_R32G32_FLOAT, 1, 8}; return true;
    case 38: info = {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16}; return true;
    case 49: info = {DXGI_FORMAT_BC5_UNORM, 4, 16}; return true;                    // DXN
    case 59: info = {DXGI_FORMAT_BC4_UNORM, 4, 8}; return true;                     // DXT5A
    default: return false;
    }
}

uint32_t log2Bytes(uint32_t bytes) {
    uint32_t log = 0;
    while ((1u << log) < bytes) ++log;
    return log;
}

// Block offset of (x, y) in a 2D tiled surface whose width (in blocks) is
// padded to 32. Tiles are 32x32 blocks with a fixed interleave inside.
uint32_t tiledOffset(uint32_t x, uint32_t y, uint32_t widthInBlocks, uint32_t logBpp) {
    const uint32_t alignedWidth = (widthInBlocks + 31) & ~31u;
    const uint32_t macro = ((x >> 5) + (y >> 5) * (alignedWidth >> 5)) << (logBpp + 7);
    const uint32_t micro = ((x & 7) + ((y & 6) << 2)) << logBpp;
    const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + logBpp)) + ((y & 1) << 4);
    return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> logBpp;
}

// Where a packed base level starts inside its tile, in texels (Xenia's GetPackedMipOffset for
// mip 0): when the shorter side is at most 16 texels, a wide level sits 16 rows down and a
// tall or square one 16 columns across. Unpacked levels start at 0, 0.
void packedBaseOffset(uint32_t width, uint32_t height, uint32_t& x, uint32_t& y) {
    const uint32_t logWidth = log2Bytes(width), logHeight = log2Bytes(height);
    x = y = 0;
    if ((std::min)(logWidth, logHeight) > 4) return;
    (logWidth > logHeight ? y : x) = 16;
}

template <typename Swap>
void swapWords(uint8_t* data, size_t size, Swap swap) {
    for (size_t i = 0; i + 3 < size; i += 4) {
        uint32_t v;
        std::memcpy(&v, data + i, 4);
        v = swap(v);
        std::memcpy(data + i, &v, 4);
    }
}

void swapEndian(uint8_t* data, size_t size, uint32_t endian) {
    // One loop per mode (the compiler vectorizes each).
    switch (endian) {
    case 1: swapWords(data, size, [](uint32_t v) { return ((v << 8) & 0xFF00FF00) | ((v >> 8) & 0x00FF00FF); }); break;
    case 2: swapWords(data, size, [](uint32_t v) { return _byteswap_ulong(v); }); break;
    case 3: swapWords(data, size, [](uint32_t v) { return (v << 16) | (v >> 16); }); break;
    default: break;
    }
}

// Linear host-order blocks of a guest surface (faces at faceStride, rows padded to
// pitchBlocks; tiled surfaces in 32x32-block tiles), starting at block (offsetX, offsetY)
// of the surface (packed mips). Blocks past guestSize stay zero.
std::vector<uint8_t> untileBlocks(const uint8_t* guest, size_t guestSize, uint32_t faces, size_t faceStride,
                                  uint32_t blocksWide, uint32_t blocksHigh, uint32_t pitchBlocks, uint32_t bpb,
                                  bool tiled, uint32_t endian, uint32_t offsetX = 0, uint32_t offsetY = 0) {
    // Blocks of whole 32-bit words keep their word alignment when untiled, so their
    // endian swap runs once over the linear result instead of over a full guest copy.
    const bool swapAfter = bpb >= 4 && bpb % 4 == 0;
    std::vector<uint8_t> raw;
    const uint8_t* source = guest;
    if (!swapAfter) {
        raw.assign(guest, guest + guestSize);
        swapEndian(raw.data(), raw.size(), endian);
        source = raw.data();
    }
    const size_t faceBytes = size_t(blocksWide) * blocksHigh * bpb;
    std::vector<uint8_t> blocks(faceBytes * faces);
    const uint32_t logBpp = log2Bytes(bpb);
    for (uint32_t face = 0; face < faces; ++face)
    for (uint32_t y = 0; y < blocksHigh; ++y) {
        uint8_t* row = &blocks[face * faceBytes + size_t(y) * blocksWide * bpb];
        const size_t faceBase = face * faceStride;
        if (!tiled) {
            const size_t start = faceBase + (size_t(y + offsetY) * pitchBlocks + offsetX) * bpb;
            const size_t available = start < guestSize ? (guestSize - start) / bpb * bpb : 0;  // whole blocks only
            const size_t bytes = (std::min)(size_t(blocksWide) * bpb, available);
            if (bytes) std::memcpy(row, source + start, bytes);
            continue;
        }
        // Blocks in the same 16 bytes of a tile row stay adjacent (8 for 1-byte blocks):
        // copy such runs whole (4x fewer address calculations for 8_8_8_8).
        const uint32_t run = logBpp == 0 ? 8 : (std::max)(1u, 16u >> logBpp);
        for (uint32_t x = 0; x < blocksWide; ++x) {
            const size_t offset = faceBase + size_t(tiledOffset(x + offsetX, y + offsetY, pitchBlocks, logBpp)) * bpb;
            if (run > 1 && (x + offsetX) % run == 0 && x + run <= blocksWide && offset + size_t(run) * bpb <= guestSize) {
                std::memcpy(row + size_t(x) * bpb, source + offset, size_t(run) * bpb);
                x += run - 1;
                continue;
            }
            if (offset + bpb > guestSize) continue;
            switch (bpb) {  // constant-size copies
            case 4: std::memcpy(row + x * 4, source + offset, 4); break;
            case 8: std::memcpy(row + x * 8, source + offset, 8); break;
            case 16: std::memcpy(row + size_t(x) * 16, source + offset, 16); break;
            default: std::memcpy(row + size_t(x) * bpb, source + offset, bpb); break;
            }
        }
    }
    if (swapAfter) swapEndian(blocks.data(), blocks.size(), endian);
    return blocks;
}

uint64_t hashBytes(const uint8_t* data, size_t size) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i + 8 <= size; i += 8) {
        uint64_t word;
        std::memcpy(&word, data + i, 8);
        hash = (hash ^ word) * 1099511628211ull;
    }
    return hash;
}

// Independent of hashBytes (another multiplier, rotated words): content sharing
// needs both to match.
uint64_t hashBytes2(const uint8_t* data, size_t size) {
    uint64_t hash = 0x9E3779B97F4A7C15ull ^ size;
    for (size_t i = 0; i + 8 <= size; i += 8) {
        uint64_t word;
        std::memcpy(&word, data + i, 8);
        hash = (hash ^ ((word << 29) | (word >> 35))) * 0xBF58476D1CE4E5B9ull;
        hash ^= hash >> 31;
    }
    for (size_t i = size & ~size_t(7); i < size; ++i) hash = (hash ^ data[i]) * 0x100000001B3ull;
    return hash;
}

uint64_t sampledHash(const uint8_t* data, size_t size) {
    uint64_t hash = 1469598103934665603ull;
    const size_t words = size / 8;
    const size_t step = (std::max<size_t>)(1, words / 256);
    for (size_t i = 0; i < words; i += step) {
        uint64_t word;
        std::memcpy(&word, data + i * 8, 8);
        hash = (hash ^ word) * 1099511628211ull;
    }
    return hash;
}

D3D11_TEXTURE_ADDRESS_MODE addressMode(uint32_t clamp) {
    switch (clamp) {
    case 0: return D3D11_TEXTURE_ADDRESS_WRAP;
    case 1: return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 2: case 4: return D3D11_TEXTURE_ADDRESS_CLAMP;
    case 3: case 5: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
    default: return D3D11_TEXTURE_ADDRESS_BORDER;
    }
}

// Copies a texture's top level into a render target (for formats without
// automatic mip generation, such as BC).
const char* kExpandShader = R"(
Texture2D<float4> source : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 position : SV_Position) : SV_Target { return source.Load(int3(position.xy, 0)); }
)";

// Host format holding the mip chain: GenerateMips needs a renderable format.
DXGI_FORMAT mipFormat(DXGI_FORMAT format) {
    const auto signedFormat = signedMipFormat(format);
    if (signedFormat != format) return signedFormat;
    switch (format) {
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    default:
        return format;
    }
}

}  // namespace

void TextureCache::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    context_ = context;
    ID3DBlob* code = nullptr;
    if (SUCCEEDED(D3DCompile(kExpandShader, strlen(kExpandShader), "expand", nullptr, nullptr, "vs", "vs_5_0", 0, 0,
                             &code, nullptr))) {
        device_->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &expandVertex_);
        release(code);
    }
    if (SUCCEEDED(D3DCompile(kExpandShader, strlen(kExpandShader), "expand", nullptr, nullptr, "ps", "ps_5_0", 0, 0,
                             &code, nullptr))) {
        device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &expandPixel_);
        release(code);
    }
}

// Builds a full mip chain from the top level, for textures whose own mip levels are
// not read (cubes, converted formats, sizes that are not powers of two; see
// describeGuestMips). Box-filtered host mips are a close stand-in. Costly: a second
// texture, a draw and GenerateMips per upload.
ID3D11ShaderResourceView* TextureCache::withMips(ID3D11DeviceContext* context, ID3D11Texture2D* base,
                                                 ID3D11ShaderResourceView* baseView, uint32_t levels) {
    D3D11_TEXTURE2D_DESC baseDesc{};
    base->GetDesc(&baseDesc);
    if (baseDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) {
        D3D11_TEXTURE2D_DESC cubeDesc = baseDesc;
        cubeDesc.MipLevels = levels;
        cubeDesc.Format = mipFormat(baseDesc.Format);
        cubeDesc.Usage = D3D11_USAGE_DEFAULT;
        ID3D11Texture2D* cubeTexture = nullptr;
        if (FAILED(device_->CreateTexture2D(&cubeDesc, nullptr, &cubeTexture))) return nullptr;
        D3D11_TEXTURE2D_DESC faceDesc = baseDesc;
        faceDesc.ArraySize = 1;
        faceDesc.MiscFlags = 0;
        faceDesc.Usage = D3D11_USAGE_DEFAULT;
        bool complete = true;
        for (UINT face = 0; face < 6 && complete; ++face) {
            ID3D11Texture2D* faceTexture = nullptr;
            ID3D11ShaderResourceView* faceView = nullptr;
            ID3D11ShaderResourceView* mipped = nullptr;
            if (SUCCEEDED(device_->CreateTexture2D(&faceDesc, nullptr, &faceTexture))) {
                context->CopySubresourceRegion(faceTexture, 0, 0, 0, 0, base, face * baseDesc.MipLevels, nullptr);
                if (SUCCEEDED(device_->CreateShaderResourceView(faceTexture, nullptr, &faceView)))
                    mipped = withMips(context, faceTexture, faceView, levels);
            }
            complete = mipped != nullptr;
            if (mipped) {
                ID3D11Resource* resource = nullptr;
                mipped->GetResource(&resource);
                for (UINT mip = 0; mip < levels; ++mip)
                    context->CopySubresourceRegion(cubeTexture, face * levels + mip, 0, 0, 0, resource, mip, nullptr);
                release(resource);
            }
            release(mipped);
            release(faceView);
            release(faceTexture);
        }
        ID3D11ShaderResourceView* cubeView = nullptr;
        if (complete) device_->CreateShaderResourceView(cubeTexture, nullptr, &cubeView);
        release(cubeTexture);
        return cubeView;
    }
    const DXGI_FORMAT format = mipFormat(baseDesc.Format);
    UINT support = 0;
    if (FAILED(device_->CheckFormatSupport(format, &support)) || !(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN))
        return nullptr;
    D3D11_TEXTURE2D_DESC desc = baseDesc;
    desc.Format = format;
    desc.MipLevels = levels;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D* texture = nullptr;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &texture))) return nullptr;
    if (baseDesc.Format == format) {
        context->CopySubresourceRegion(texture, 0, 0, 0, 0, base, 0, nullptr);
    } else {
        ID3D11RenderTargetView* target = nullptr;
        D3D11_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = format;
        rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        device_->CreateRenderTargetView(texture, &rtv, &target);
        if (!target || !expandVertex_ || !expandPixel_) {
            release(target);
            release(texture);
            return nullptr;
        }
        // Draw state is rebuilt for every guest draw, so it can be overwritten here.
        const D3D11_VIEWPORT viewport{0, 0, float(desc.Width), float(desc.Height), 0, 1};
        if (context == context_) ++pipelineChanges_;
        context->OMSetRenderTargets(1, &target, nullptr);
        context->RSSetViewports(1, &viewport);
        context->RSSetState(nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(expandVertex_, nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(expandPixel_, nullptr, 0);
        context->PSSetShaderResources(0, 1, &baseView);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(0, 1, &none);
        ID3D11RenderTargetView* noTarget = nullptr;
        context->OMSetRenderTargets(1, &noTarget, nullptr);
        release(target);
    }
    ID3D11ShaderResourceView* view = nullptr;
    device_->CreateShaderResourceView(texture, nullptr, &view);
    if (view) context->GenerateMips(view);
    release(texture);  // the view keeps it alive
    return view;
}

void TextureCache::trimContent() {
    // Oldest first down to 3/4 of the budget (amortizes the scan).
    std::vector<std::pair<uint64_t, ContentKey>> order;
    order.reserve(content_.size());
    for (const auto& [key, value] : content_) order.push_back({value.lastUse, key});
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [lastUse, key] : order) {
        if (contentBytes_ <= kContentBudget / 4 * 3) break;
        auto it = content_.find(key);
        contentBytes_ -= it->second.bytes;
        release(it->second.view);
        release(it->second.texture);
        content_.erase(it);
    }
}

void TextureCache::invalidate(uint32_t physicalAddress) {
    // Forget only this address's slots: resolves run many times a frame, and clearing every
    // slot made each lookup after one fall back to the map.
    for (auto& recent : recent_)
        if (recent.entry && std::get<0>(recent.key) == physicalAddress) recent.entry = nullptr;
    // Keys start with the address: its entries are adjacent.
    auto it = entries_.lower_bound(std::make_tuple(physicalAddress, 0u, 0u, 0u, 0u));
    while (it != entries_.end() && std::get<0>(it->first) == physicalAddress) {
        release(it->second.view);
        release(it->second.texture);
        it = entries_.erase(it);
    }
}

namespace {
struct TexStats {
    uint64_t frame = 0;
    double watch = 0, sample = 0, rehash = 0, upload = 0, untile = 0, create = 0, mips = 0, wait = 0, execute = 0, workUntile = 0, workCreate = 0, workMips = 0;
    unsigned watchCount = 0, rehashCount = 0, rehashHit = 0, uploads = 0, calls = 0, shared = 0, prepared = 0;
    double rehashMB = 0;
} texStats;
double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
}

struct TextureCache::Layout {
    FormatInfo info;
    bool cube = false;
    uint32_t faces = 1, width = 0, height = 0, blocksWide = 0, blocksHigh = 0, pitchBlocks = 0;
    uint32_t offsetX = 0, offsetY = 0, address = 0, layout = 0;
    size_t faceStride = 0, guestSize = 0;
    // The title's own mip levels (2D power-of-two textures stored as is): guestSize then
    // also covers them, so hashing and write watching include their bytes.
    struct Level {
        size_t offset = 0;  // from address
        uint32_t blocksWide = 0, blocksHigh = 0, pitchBlocks = 0, offsetX = 0, offsetY = 0;
    };
    uint32_t guestLevels = 0;  // 0: host mips (if any); else levels including the base
    size_t baseExtent = 0;
    Level levels[14];
};

namespace {
// Xenia's GetPackedMipOffset (texture_util.cc, BSD) for 2D: where packed level `mip` sits
// in its tile, in texels; false when the level is not in the packed tail.
bool packedMipOffset(uint32_t width, uint32_t height, uint32_t mip, uint32_t& x, uint32_t& y) {
    const uint32_t logWidth = log2Bytes(width), logHeight = log2Bytes(height);
    const uint32_t logSize = (std::min)(logWidth, logHeight);
    x = y = 0;
    if (logSize > 4 + mip) return false;
    const uint32_t packedBase = logSize > 4 ? logSize - 4 : 0;
    const uint32_t packed = mip - packedBase;
    if (packed < 3) {
        (logWidth > logHeight ? y : x) = 16 >> packed;
    } else if (logWidth > logHeight) {
        x = (1u << (logWidth - packedBase)) >> (packed - 2);
    } else {
        y = (1u << (logHeight - packedBase)) >> (packed - 2);
    }
    return true;
}

uint32_t mipLevelsWanted(const TextureFetch& fetch);

// LOLLIPOP_TRACE=mipcheck: how far each guest mip level is from the level above it
// box-filtered (mean absolute difference per channel, 0-255), for DXT1-5 and 8_8_8_8.
// A right layout stays small; reading the wrong bytes looks like noise.
void blockAverage(const uint8_t* block, uint32_t format, float rgb[3]) {
    const uint8_t* color = format == 18 ? block : block + 8;
    const uint16_t c0 = uint16_t(color[0] | color[1] << 8), c1 = uint16_t(color[2] | color[3] << 8);
    float p[4][3];
    auto unpack = [](uint16_t c, float* o) {
        o[0] = float((c >> 11) * 255 / 31);
        o[1] = float(((c >> 5) & 63) * 255 / 63);
        o[2] = float((c & 31) * 255 / 31);
    };
    unpack(c0, p[0]);
    unpack(c1, p[1]);
    for (int i = 0; i < 3; ++i) {
        if (c0 > c1 || format != 18) {
            p[2][i] = (2 * p[0][i] + p[1][i]) / 3;
            p[3][i] = (p[0][i] + 2 * p[1][i]) / 3;
        } else {
            p[2][i] = (p[0][i] + p[1][i]) / 2;
            p[3][i] = 0;
        }
    }
    rgb[0] = rgb[1] = rgb[2] = 0;
    const uint32_t indices = uint32_t(color[4] | color[5] << 8 | color[6] << 16 | uint32_t(color[7]) << 24);
    for (int t = 0; t < 16; ++t)
        for (int i = 0; i < 3; ++i) rgb[i] += p[(indices >> (t * 2)) & 3][i] / 16;
}

void checkGuestMips(uint32_t address, uint32_t format, uint32_t width, uint32_t height,
                    const std::vector<const uint8_t*>& levels, const std::vector<uint32_t>& blocksWide,
                    const std::vector<uint32_t>& blocksHigh) {
    const bool bc = format >= 18 && format <= 20;
    if (!bc && format != 6) return;
    const uint32_t bpb = bc ? (format == 18 ? 8 : 16) : 4;
    char text[400];
    int used = snprintf(text, sizeof(text), "[mipcheck] %08X fmt %u %ux%u:", address, format, width, height);
    for (size_t level = 1; level < levels.size(); ++level) {
        const uint32_t w = blocksWide[level], h = blocksHigh[level];
        if (blocksWide[level - 1] < w * 2 || blocksHigh[level - 1] < h * 2) break;  // 4x4 floor reached
        double sum = 0;
        uint32_t count = 0;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                float mine[3], above[3] = {0, 0, 0};
                if (bc) {
                    blockAverage(levels[level] + (size_t(y) * w + x) * bpb, format, mine);
                    for (uint32_t dy = 0; dy < 2; ++dy)
                        for (uint32_t dx = 0; dx < 2; ++dx) {
                            float c[3];
                            blockAverage(levels[level - 1] +
                                             (size_t(y * 2 + dy) * blocksWide[level - 1] + x * 2 + dx) * bpb,
                                         format, c);
                            for (int i = 0; i < 3; ++i) above[i] += c[i] / 4;
                        }
                } else {
                    const uint8_t* m = levels[level] + (size_t(y) * w + x) * 4;
                    for (int i = 0; i < 3; ++i) mine[i] = m[i];
                    for (uint32_t dy = 0; dy < 2; ++dy)
                        for (uint32_t dx = 0; dx < 2; ++dx) {
                            const uint8_t* a = levels[level - 1] + (size_t(y * 2 + dy) * blocksWide[level - 1] + x * 2 + dx) * 4;
                            for (int i = 0; i < 3; ++i) above[i] += a[i] / 4.0f;
                        }
                }
                for (int i = 0; i < 3; ++i) sum += std::fabs(mine[i] - above[i]);
                count += 3;
            }
        if (count && used < int(sizeof(text)) - 16) used += snprintf(text + used, sizeof(text) - used, " %.1f", sum / count);
    }
    logf("%s", text);
}

// Lays out mip levels 1+ from the fetch's mip address (Xenia's GetGuestTextureLayout):
// level n is next_pow2(base) >> n, rows padded to 32 blocks (linear rows also to 256
// bytes), each level 4 KB aligned; from the first packed level (shorter side 16 texels or
// less) the rest share that level's surface at packed offsets.
bool describeGuestMips(const TextureFetch& fetch, uint32_t maxLevel, TextureCache::Layout& l) {
    static const bool enabled = [] {
        char value[8]{};
        return !(GetEnvironmentVariableA("LOLLIPOP_GUEST_MIPS", value, sizeof(value)) && value[0] == '0');
    }();
    const FormatInfo& info = l.info;
    const uint32_t width = l.width, height = l.height, bw = info.blockSize;
    const uint32_t mipAddress = fetch.words[5] & 0x1FFFF000;
    static const bool why = traceEnabled("mipwhy");
    auto refuse = [&](const char* reason) {
        if (why) logf("[mipwhy] %08X fmt %u %ux%u levels %u: %s", l.address, fetch.format(), width, height, maxLevel, reason);
        return false;
    };
    if (!enabled || !maxLevel) return false;
    if (l.cube) return refuse("cube");
    if (!mipAddress) return refuse("no mip address");
    if (info.convert != FormatInfo::Convert::Copy) return refuse("converted format");
    if ((width & (width - 1)) || (height & (height - 1)) || width < bw || height < bw) return refuse("size");
    uint32_t levels = 1;
    while (levels <= maxLevel && ((std::max)(width, height) >> levels)) ++levels;
    if (levels < 2 || levels > 14) return refuse("level count");
    const uint32_t logSize = log2Bytes((std::min)(width, height));
    const uint32_t packedLevel = fetch.packedMips() ? (logSize > 4 ? logSize - 4 : 0) : ~0u;
    size_t offset = 0, end = 0;
    TextureCache::Layout::Level surface{};
    size_t surfaceOffset = 0;
    for (uint32_t level = 1; level < levels; ++level) {
        TextureCache::Layout::Level& out = l.levels[level];
        const uint32_t w = (std::max)(width >> level, 1u), h = (std::max)(height >> level, 1u);
        out.blocksWide = (w + bw - 1) / bw;
        out.blocksHigh = (h + bw - 1) / bw;
        const bool inTail = level >= packedLevel;
        if (!inTail || level == (std::max)(packedLevel, 1u)) {
            // A surface of its own (the tail's is the first packed level's; a packed
            // level 0 gives the mips a tail sized like the base).
            const uint32_t surfaceLevel = inTail ? packedLevel : level;
            const uint32_t pitchTexels = (std::max)(width >> surfaceLevel, 1u);  // powers of two already
            const uint32_t rowsTexels = (std::max)(height >> surfaceLevel, 1u);
            uint32_t pitchBlocks = (((pitchTexels + bw - 1) / bw) + 31) & ~31u;
            if (!fetch.tiled())
                pitchBlocks = uint32_t(((size_t(pitchBlocks) * info.bytesPerBlock + 255) & ~size_t(255)) /
                                       info.bytesPerBlock);
            const uint32_t rowBlocks = (((rowsTexels + bw - 1) / bw) + 31) & ~31u;
            const size_t stride = (size_t(pitchBlocks) * rowBlocks * info.bytesPerBlock + 4095) & ~size_t(4095);
            surface.pitchBlocks = pitchBlocks;
            surfaceOffset = offset;
            end = offset + stride;
            offset += stride;
        }
        out.pitchBlocks = surface.pitchBlocks;
        out.offset = surfaceOffset;
        if (inTail) {
            uint32_t x = 0, y = 0;
            packedMipOffset(width, height, level, x, y);
            out.offsetX = x / bw;
            out.offsetY = y / bw;
        }
    }
    // The mip bytes must follow the base closely: one range is hashed and watched.
    const uint64_t mipStart = mipAddress, baseEnd = uint64_t(l.address) + l.baseExtent;
    if (mipStart < baseEnd || mipStart - baseEnd > (64u << 10)) {
        if (why) logf("[mipwhy] %08X fmt %u %ux%u: mips at %08X, base ends at %08X", l.address, fetch.format(), width,
                      height, mipAddress, unsigned(baseEnd));
        return false;
    }
    const uint64_t total = mipStart + end - l.address;
    if (total > (64u << 20) || mipStart + end > Memory::kPhysicalSize) return refuse("range");
    for (uint32_t level = 1; level < levels; ++level) l.levels[level].offset += mipStart - l.address;
    l.guestLevels = levels;
    l.guestSize = size_t(total);
    return true;
}

// The guest bytes a 2D or cube fetch reads and how they are laid out; false when unsupported.
bool describe(const TextureFetch& fetch, TextureCache::Layout& l) {
    if (fetch.type() != 2 || (fetch.dimension() != 1 && fetch.dimension() != 3)) return false;
    l.cube = fetch.dimension() == 3;
    l.faces = l.cube ? 6 : 1;
    if (l.cube && fetch.width() != fetch.height()) return false;
    FormatInfo& info = l.info;
    if (!formatInfo(fetch.format(), info)) {
        LC_TRACE("texture", "[texture] unsupported format %u", fetch.format());
        return false;
    }
    if (const auto signedFormat = fetch.signedFormat(); signedFormat != DXGI_FORMAT_UNKNOWN)
        info.dxgi = signedFormat;
    l.width = fetch.width();
    l.height = fetch.height();
    l.blocksWide = (l.width + info.blockSize - 1) / info.blockSize;
    l.blocksHigh = (l.height + info.blockSize - 1) / info.blockSize;
    // Rows are padded to the pitch (texels) and tiles to 32 blocks.
    l.pitchBlocks = (std::max)(fetch.pitchTexels() / info.blockSize, l.blocksWide);
    if (l.cube) l.pitchBlocks = (l.pitchBlocks + 31) & ~31u;
    const uint32_t paddedWide = (l.pitchBlocks + 31) & ~31u, paddedHigh = (l.blocksHigh + 31) & ~31u;
    // A packed base level starts inside its tile (stage color-grading LUTs: 256x16 at row 16).
    l.offsetX = l.offsetY = 0;
    if (fetch.packedMips()) {
        packedBaseOffset(l.width, l.height, l.offsetX, l.offsetY);
        l.offsetX /= info.blockSize;
        l.offsetY /= info.blockSize;
    }
    const size_t faceExtent = fetch.tiled()
                                  ? size_t(paddedWide) * paddedHigh * info.bytesPerBlock
                                  : (size_t(l.pitchBlocks) * (l.blocksHigh + l.offsetY) + l.offsetX) * info.bytesPerBlock;
    // Cube faces are separate 2D surfaces with tile-padded, 4 KB-aligned strides.
    l.faceStride = l.cube ? (size_t(paddedWide) * paddedHigh * info.bytesPerBlock + 4095) & ~size_t(4095) : 0;
    l.guestSize = l.faceStride * (l.faces - 1) + faceExtent;
    l.address = fetch.baseAddress() & 0x1FFFFFFF;
    if (!l.address || l.guestSize > (64u << 20) || l.guestSize > Memory::kPhysicalSize - l.address) return false;
    // The same bytes may be fetched signed or unsigned, or with another endian mode.
    l.layout = (fetch.words[0] & 0xFFC003FCu) | (fetch.endian() << 10) | (l.cube ? 1u << 12 : 0) |
               (fetch.packedMips() ? 1u << 13 : 0);
    l.baseExtent = l.guestSize;
    l.guestLevels = 0;
    describeGuestMips(fetch, mipLevelsWanted(fetch), l);
    return true;
}

// Host mip levels asked for (0: none). Part of the decoded result.
uint32_t mipLevelsWanted(const TextureFetch& fetch) {
    const uint32_t maxLevel = (fetch.words[4] >> 6) & 15;
    static const bool noMips = traceEnabled("nomips");
    static const bool noMipsSigned = traceEnabled("nomipssigned");
    const bool diagnosticNoMips = noMips || (noMipsSigned && fetch.signedFormat() != DXGI_FORMAT_UNKNOWN);
    // No mip address: the hardware has no levels to sample (Xenia loads none either). Only
    // 2D textures follow this (their mips come from the title; cubes keep host mips).
    static const bool guestMips = [] {
        char value[8]{};
        return !(GetEnvironmentVariableA("LOLLIPOP_GUEST_MIPS", value, sizeof(value)) && value[0] == '0');
    }();
    if (guestMips && fetch.dimension() == 1 && !(fetch.words[5] & 0x1FFFF000)) return 0;
    return maxLevel && fetch.mipFilter() != 2 && !diagnosticNoMips ? maxLevel : 0;
}
}  // namespace

ID3D11ShaderResourceView* TextureCache::view(const TextureFetch& fetch) {
    static const bool statsOn = traceEnabled("texslow");
    if (statsOn && texStats.frame != frame_) {
        auto& t = texStats;
        if (t.watch + t.sample + t.rehash + t.upload > 3.0)
            logf("[texstats] calls %u watch %u/%.2f ms, rehash %u (%u same, %.1f MB)/%.2f ms, sampled %.2f ms, uploads %u/%.2f ms "
                 "(untile %.2f create %.2f mips %.2f) shared %u prepared %u (waited %.2f, executed %.2f ms; workers untile %.2f create %.2f mips %.2f)",
                 t.calls, t.watchCount, t.watch, t.rehashCount, t.rehashHit, t.rehashMB, t.rehash, t.sample, t.uploads, t.upload,
                 t.untile, t.create, t.mips, t.shared, t.prepared, t.wait, t.execute, t.workUntile, t.workCreate, t.workMips);
        t = {};
        t.frame = frame_;
    }
    ++texStats.calls;
    Layout l;
    if (!describe(fetch, l)) return nullptr;
    const uint32_t address = l.address, layout = l.layout, width = l.width, height = l.height;
    const size_t guestSize = l.guestSize;
    const auto key = std::make_tuple(address, fetch.format(), width, height, layout);
    const uint32_t slotHash = (address >> 8) * 0x9E3779B1u ^ (fetch.format() | width << 6 | height << 19) * 0x85EBCA77u ^
                              (fetch.words[0] >> 22) * 0xC2B2AE3Du;
    auto& recent = recent_[(slotHash ^ slotHash >> 15) & (kRecentSlots - 1)];
    if (!recent.entry || recent.key != key) recent = {key, &entries_[key]};
    auto& entry = *recent.entry;
    const uint32_t firstPage = address >> 12, lastPage = uint32_t((address + guestSize - 1) >> 12);
    static const bool watch = !traceEnabled("nowatchtex");
    const auto version = [](uint32_t page) { return memory->pageWriteVersion(page); };
    bool rearmedPage = false;
    if (entry.view && watch && !entry.volatileData) {
        // Page validity alone may refer to another entry's newer upload.
        rearmedPage = memory->rangeWatched(Memory::kWatchTextures, firstPage, lastPage);
        if (rearmedPage &&
            entry.pages.matches(firstPage, lastPage, version)) return entry.view;
        entry.writes = frame_ - entry.lastWriteFrame <= 2 ? entry.writes + 1 : 0;
        entry.lastWriteFrame = frame_;
        if (entry.writes >= 8) entry.volatileData = true;
    }
    if (entry.view && (!watch || entry.volatileData) && entry.lastCheckFrame == frame_) return entry.view;
    entry.lastCheckFrame = frame_;
    // Protect before reading, so a write during the upload is caught next time.
    if (watch && !entry.volatileData) {
        const auto watchStart = std::chrono::steady_clock::now();
        memory->watchPages(Memory::kWatchTextures, firstPage, lastPage - firstPage + 1);
        if (statsOn) { texStats.watch += msSince(watchStart); ++texStats.watchCount; }
        // Stamp before reading: a concurrent later write must invalidate this copy.
        entry.pages.capture(firstPage, lastPage, version);
    }
    const uint8_t* guest = memory->host(Memory::fromPhysical(address));
    if (!watch || entry.volatileData) {
        // A sampled checksum every frame catches whole-texture updates (movie frames). Small
        // edits need a full hash: every frame for textures up to 2 MB (Scaleform's 1 MB glyph
        // cache gains a few glyphs at a time; a sample misses them), else every 64th frame
        // (staggered) or 250 ms, whichever comes first. A frame count alone left new glyphs
        // stale for 10+ s at a few fps (Linux on lavapipe drew them from the empty cache rows).
        const auto sampleStart = std::chrono::steady_clock::now();
        const uint64_t sample = sampledHash(guest, guestSize);
        if (statsOn) texStats.sample += msSince(sampleStart);
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  sampleStart.time_since_epoch()).count();
        const bool fullCheck = guestSize <= (2u << 20) || ((frame_ + address / 4096) & 63) == 0 ||
                               nowMs - entry.lastFullCheckMs >= 250;
        if (fullCheck) entry.lastFullCheckMs = nowMs;
        if (entry.view && entry.sample == sample && !fullCheck) return entry.view;
        entry.sample = sample;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t hash = hashBytes(guest, guestSize);
    if (statsOn) {
        texStats.rehash += msSince(t0);
        ++texStats.rehashCount;
        texStats.rehashMB += guestSize / 1048576.0;
    }
    if (entry.view && entry.hash == hash) {
        if (statsOn) ++texStats.rehashHit;
        return entry.view;
    }
    // Mip chain choice is part of the decoded result.
    const uint32_t maxLevel = mipLevelsWanted(fetch);
    const bool wantMips = maxLevel != 0;
    static const bool shareContent = !traceEnabled("nosharetex");
    const bool shareable = shareContent && !entry.volatileData;
    ContentKey contentKey{};
    if (shareable) {
        contentKey = {hash, hashBytes2(guest, guestSize), fetch.format(), width, height, layout, maxLevel};
        if (auto found = content_.find(contentKey); found != content_.end()) {
            release(entry.view);
            release(entry.texture);
            entry.view = found->second.view;
            entry.view->AddRef();
            entry.texture = found->second.texture;
            if (entry.texture) entry.texture->AddRef();
            entry.hash = hash;
            found->second.lastUse = frame_;
            if (statsOn) ++texStats.shared;
            return entry.view;
        }
    }
    if (rearmedPage) {
        static uint64_t stale = 0;
        ++stale;
        if (stale <= 8 || (stale & (stale - 1)) == 0)
            logf("[texture] stale shared-page texture at %08X %ux%u format %u occurrences %llu",
                 address, width, height, fetch.format(), (unsigned long long)stale);
    }

    Built built;
    const JobKey jobKey{key, maxLevel};
    const auto takeStart = std::chrono::steady_clock::now();
    const bool prepared = shareable && takePrepared(jobKey, contentKey, built);
    if (statsOn) texStats.wait += msSince(takeStart);
    if (!prepared) {
        // Queue the new textures still ahead in this frame before uploading this one.
        if (missHandler_) missHandler_();
        if (!build(context_, fetch, l, guest, wantMips, maxLevel, built)) {
            release(entry.view);
            release(entry.texture);
            return nullptr;
        }
    }
    if (built.commands) {
        // Mips recorded by a worker; the immediate context's state is kept.
        const auto executeStart = std::chrono::steady_clock::now();
        context_->ExecuteCommandList(built.commands, TRUE);
        release(built.commands);
        if (statsOn) texStats.execute += msSince(executeStart);
    }
    release(entry.view);
    release(entry.texture);
    entry.texture = built.texture;
    entry.view = built.view;
    entry.hash = hash;
    if (shareable && entry.view) {
        Content& shared = content_[contentKey];
        shared.view = entry.view;
        shared.view->AddRef();
        shared.texture = entry.texture;
        if (shared.texture) shared.texture->AddRef();
        shared.bytes = guestSize +
                       (built.mipped ? uint64_t(built.hostWidth) * built.hostHeight * built.faces * 16 / 3 : 0);
        shared.lastUse = frame_;
        contentBytes_ += shared.bytes;
        if (contentBytes_ > kContentBudget) trimContent();
    }
    {
        const double total = msSince(t0);
        if (statsOn) {
            texStats.upload += total;
            ++texStats.uploads;
            if (prepared) {
                ++texStats.prepared;
                texStats.workUntile += built.untile;
                texStats.workCreate += built.create;
                texStats.workMips += built.mips;
            } else {
                texStats.untile += built.untile;
                texStats.create += built.create;
                texStats.mips += built.mips;
            }
        }
        if (total > 1.0)
            LC_TRACE("texslow", "[texslow] %08X %ux%u fmt %u %s mips %u: %s untile %.2f create %.2f mips %.2f ms",
                     address, width, height, fetch.format(), fetch.tiled() ? "tiled" : "linear", maxLevel,
                     prepared ? "prepared" : "inline", built.untile, built.create, built.mips);
    }
    LC_TRACE("texture", "[texture] %08X %ux%u format %u %s endian %u mips %u-%u filter %u/%u/%u mipaddr %08X", address,
             width, height, fetch.format(), fetch.tiled() ? "tiled" : "linear", fetch.endian(),
             (fetch.words[4] >> 2) & 15, (fetch.words[4] >> 6) & 15, fetch.magFilter(), fetch.minFilter(),
             fetch.mipFilter(), fetch.words[5] & 0xFFFFF000);
    return entry.view;
}

// Untiles, converts and creates one upload; with wantMips also its host mip chain. On a
// deferred context the mip commands come back in out.commands.
bool TextureCache::build(ID3D11DeviceContext* context, const TextureFetch& fetch, const Layout& l,
                         const uint8_t* guest, bool wantMips, uint32_t maxLevel, Built& out) {
    const auto t0 = std::chrono::steady_clock::now();
    const FormatInfo& info = l.info;
    const uint32_t width = l.width, height = l.height, faces = l.faces;
    const size_t faceBytes = size_t(l.blocksWide) * l.blocksHigh * info.bytesPerBlock;
    const std::vector<uint8_t> blocks = untileBlocks(guest, l.baseExtent, faces, l.faceStride, l.blocksWide, l.blocksHigh,
                                                     l.pitchBlocks, info.bytesPerBlock, fetch.tiled(), fetch.endian(),
                                                     l.offsetX, l.offsetY);
    const auto t1 = std::chrono::steady_clock::now();
    // LOLLIPOP_TRACE=texdump: each upload's linear blocks, for offline decoding
    // (build/textures/<address>_<format>_<width>x<height>[_tiled].bin).
    static const bool texDump = traceEnabled("texdump");
    if (texDump) {
        CreateDirectoryA("build/textures", nullptr);
        char path[96];
        snprintf(path, sizeof(path), "build/textures/%08X_%u_%ux%u%s.bin", l.address, fetch.format(), width, height,
                 fetch.tiled() ? "_tiled" : "");
        if (FILE* file = fopen(path, "wb")) {
            fwrite(blocks.data(), 1, blocks.size(), file);
            fclose(file);
        }
    }
    // Expand packed 16-bit formats so channel x is red.
    std::vector<uint8_t> converted;
    const uint8_t* upload = blocks.data();
    uint32_t rowPitch = l.blocksWide * info.bytesPerBlock;
    if (info.convert != FormatInfo::Convert::Copy) {
        converted.resize(size_t(width) * height * faces * 4);
        for (size_t i = 0; i < size_t(width) * height * faces; ++i) {
            uint16_t v;
            std::memcpy(&v, &blocks[i * 2], 2);
            uint8_t* px = &converted[i * 4];
            switch (info.convert) {
            case FormatInfo::Convert::R5G6B5:
                px[0] = uint8_t((v & 31) * 255 / 31);
                px[1] = uint8_t(((v >> 5) & 63) * 255 / 63);
                px[2] = uint8_t((v >> 11) * 255 / 31);
                px[3] = 255;
                break;
            case FormatInfo::Convert::R5G5B5A1:
                px[0] = uint8_t((v & 31) * 255 / 31);
                px[1] = uint8_t(((v >> 5) & 31) * 255 / 31);
                px[2] = uint8_t(((v >> 10) & 31) * 255 / 31);
                px[3] = (v >> 15) ? 255 : 0;
                break;
            default:  // 4_4_4_4
                px[0] = uint8_t((v & 15) * 17);
                px[1] = uint8_t(((v >> 4) & 15) * 17);
                px[2] = uint8_t(((v >> 8) & 15) * 17);
                px[3] = uint8_t((v >> 12) * 17);
                break;
            }
        }
        upload = converted.data();
        rowPitch = width * 4;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = info.blockSize > 1 ? l.blocksWide * info.blockSize : width;
    desc.Height = info.blockSize > 1 ? l.blocksHigh * info.blockSize : height;
    desc.MipLevels = 1;
    desc.ArraySize = faces;
    desc.MiscFlags = l.cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
    desc.Format = info.dxgi;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data[14]{};
    const size_t uploadFaceBytes = info.convert == FormatInfo::Convert::Copy ? faceBytes : size_t(width) * height * 4;
    for (uint32_t face = 0; face < faces; ++face) data[face] = {upload + face * uploadFaceBytes, rowPitch, 0};
    // The title's own mip levels: one texture, no host mip pass.
    std::vector<std::vector<uint8_t>> levelBlocks;
    if (wantMips && l.guestLevels) {
        levelBlocks.resize(l.guestLevels);
        for (uint32_t level = 1; level < l.guestLevels; ++level) {
            const auto& lv = l.levels[level];
            levelBlocks[level] = untileBlocks(guest + lv.offset, l.guestSize - lv.offset, 1, 0, lv.blocksWide,
                                              lv.blocksHigh, lv.pitchBlocks, info.bytesPerBlock, fetch.tiled(),
                                              fetch.endian(), lv.offsetX, lv.offsetY);
            data[level] = {levelBlocks[level].data(), lv.blocksWide * info.bytesPerBlock, 0};
        }
        desc.MipLevels = l.guestLevels;
        static const bool mipCheck = traceEnabled("mipcheck");
        if (mipCheck) {
            std::vector<const uint8_t*> levels{upload};
            std::vector<uint32_t> wide{l.blocksWide}, high{l.blocksHigh};
            for (uint32_t level = 1; level < l.guestLevels; ++level) {
                levels.push_back(levelBlocks[level].data());
                wide.push_back(l.levels[level].blocksWide);
                high.push_back(l.levels[level].blocksHigh);
            }
            checkGuestMips(l.address, fetch.format(), width, height, levels, wide, high);
        }
    }
    const HRESULT created = device_->CreateTexture2D(&desc, data, &out.texture);
    if (FAILED(created)) {
        static std::atomic<uint64_t> failures{0};
        const uint64_t failure = ++failures;
        if (failure <= 8 || (failure & (failure - 1)) == 0)
            logf("[texture] cannot create %ux%u texture (format %u) HRESULT %08X device reason %08X failures %llu",
                 width, height, fetch.format(), unsigned(created), unsigned(device_->GetDeviceRemovedReason()),
                 (unsigned long long)failure);
        out.texture = nullptr;
        return false;
    }
    device_->CreateShaderResourceView(out.texture, nullptr, &out.view);
    const auto t2 = std::chrono::steady_clock::now();
    out.hostWidth = desc.Width;
    out.hostHeight = desc.Height;
    out.faces = faces;
    // Other mipmapped textures (max level in fetch word 4, bits 6-9) get a host mip chain.
    if (wantMips && !l.guestLevels && out.view) {
        uint32_t levels = 1;
        while (levels <= maxLevel && ((std::max)(desc.Width, desc.Height) >> levels)) ++levels;
        if (levels > 1)
            if (auto* mippedView = withMips(context, out.texture, out.view, levels)) {
                release(out.view);
                out.view = mippedView;
                out.mipped = true;
            }
    }
    if (context != context_ && wantMips && !l.guestLevels) {  // host mips were recorded
        ID3D11CommandList* commands = nullptr;
        context->FinishCommandList(FALSE, &commands);
        if (out.mipped) out.commands = commands;
        else release(commands);
    }
    const auto t3 = std::chrono::steady_clock::now();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    out.untile = ms(t0, t1);
    out.create = ms(t1, t2);
    out.mips = ms(t2, t3);
    return out.view != nullptr;
}

TextureCache::~TextureCache() {
    {
        std::lock_guard lock(jobMutex_);
        stopping_ = true;
    }
    jobReady_.notify_all();
    for (auto& thread : workers_) thread.join();
    for (auto& [key, job] : jobs_) {
        release(job.built.commands);
        release(job.built.view);
        release(job.built.texture);
    }
}

void TextureCache::beginFrame() {
    ++frame_;
    if ((frame_ & 63) == 0) dropOldJobs();
}

// Results nobody asked for within ~10 s (fetch slots left over from earlier draws).
void TextureCache::dropOldJobs() {
    std::lock_guard lock(jobMutex_);
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        Job& job = it->second;
        if (job.state != Job::Running && job.frame + 600 < frame_) {
            release(job.built.commands);
            release(job.built.view);
            release(job.built.texture);
            it = jobs_.erase(it);
        } else {
            ++it;
        }
    }
}

void TextureCache::prepare(const TextureFetch& fetch) {
    static const bool enabled = [] {
        char value[8]{};
        return !(GetEnvironmentVariableA("LOLLIPOP_TEXTURE_LOOKAHEAD", value, sizeof(value)) && value[0] == '0') &&
               !traceEnabled("nosharetex");
    }();
    if (!enabled || !device_) return;
    Layout l;
    if (!describe(fetch, l)) return;
    const auto key = std::make_tuple(l.address, fetch.format(), l.width, l.height, l.layout);
    if (auto it = entries_.find(key); it != entries_.end() && it->second.view) {
        // Cached and unchanged, or rewritten every frame (movies): nothing to prepare.
        const Entry& entry = it->second;
        if (entry.volatileData) return;
        const uint32_t firstPage = l.address >> 12, lastPage = uint32_t((l.address + l.guestSize - 1) >> 12);
        const auto version = [](uint32_t page) { return memory->pageWriteVersion(page); };
        if (memory->rangeWatched(Memory::kWatchTextures, firstPage, lastPage) &&
            entry.pages.matches(firstPage, lastPage, version))
            return;
    }
    const JobKey jobKey{key, mipLevelsWanted(fetch)};
    std::lock_guard lock(jobMutex_);
    if (workers_.empty() && !stopping_) {
        // A few workers, each with its own deferred context for the mip commands.
        static const int threads = [] {
            char value[8]{};
            const int n = GetEnvironmentVariableA("LOLLIPOP_TEXTURE_THREADS", value, sizeof(value)) ? atoi(value) : 2;
            return (std::max)(1, (std::min)(n, 8));
        }();
        for (int i = 0; i < threads; ++i) {
            ID3D11DeviceContext* deferred = nullptr;
            if (FAILED(device_->CreateDeferredContext(0, &deferred)) || !deferred) break;
            workers_.emplace_back([this, deferred] { worker(deferred); });
        }
        if (workers_.empty()) stopping_ = true;
        logf("[texture] lookahead: %zu upload threads", workers_.size());
    }
    if (stopping_ || queue_.size() >= 4096) return;
    auto [it, inserted] = jobs_.try_emplace(jobKey);
    if (!inserted) return;
    it->second.fetch = fetch;
    it->second.frame = frame_;
    queue_.push_back(jobKey);
    jobReady_.notify_one();
}

void TextureCache::worker(ID3D11DeviceContext* deferred) {
    std::vector<uint8_t> copy;
    std::unique_lock lock(jobMutex_);
    for (;;) {
        jobReady_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
        if (stopping_) break;
        const JobKey key = queue_.front();
        queue_.pop_front();
        auto it = jobs_.find(key);
        if (it == jobs_.end() || it->second.state != Job::Queued) continue;
        Job& job = it->second;  // map nodes stay put; only Done or Queued jobs are erased
        job.state = Job::Running;
        const TextureFetch fetch = job.fetch;
        lock.unlock();
        Layout l;
        ContentKey content{};
        Built built;
        bool ok = describe(fetch, l);
        if (ok) {
            // A private copy: the result must match the bytes its hashes describe.
            const uint8_t* guest = memory->host(Memory::fromPhysical(l.address));
            copy.assign(guest, guest + l.guestSize);
            content = {hashBytes(copy.data(), copy.size()), hashBytes2(copy.data(), copy.size()), fetch.format(),
                       l.width, l.height, l.layout, key.second};
            ok = build(deferred, fetch, l, copy.data(), key.second != 0, key.second, built);
        }
        lock.lock();
        job.content = content;
        job.built = built;
        job.ok = ok;
        job.state = Job::Done;
        jobDone_.notify_all();
    }
    lock.unlock();
    deferred->Release();
}

// The worker's result for this upload, if its bytes match (waits for one in progress).
// A job not started yet is dropped: the caller uploads it now.
bool TextureCache::takePrepared(const JobKey& key, const ContentKey& content, Built& out) {
    std::unique_lock lock(jobMutex_);
    auto it = jobs_.find(key);
    if (it == jobs_.end()) return false;
    if (it->second.state == Job::Queued) {
        jobs_.erase(it);
        return false;
    }
    jobDone_.wait(lock, [&] { return it->second.state == Job::Done; });
    Job job = std::move(it->second);
    jobs_.erase(it);
    lock.unlock();
    if (job.ok && job.content == content) {
        out = job.built;
        return true;
    }
    release(job.built.commands);
    release(job.built.view);
    release(job.built.texture);
    return false;
}

ID3D11SamplerState* TextureCache::sampler(const TextureFetch& fetch, uint32_t instructionFilters) {
    // Filter values: 0 point, 1 linear, 2 basemap (mip only: no mipmapping), 3 = take
    // the other source's. The instruction's fields override the constant's.
    auto pick = [](uint32_t instruction, uint32_t constant) { return instruction != 3 ? instruction : constant; };
    const uint32_t mag = pick(instructionFilters & 3, fetch.magFilter());
    const uint32_t min = pick((instructionFilters >> 2) & 3, fetch.minFilter());
    const uint32_t mip = pick((instructionFilters >> 4) & 3, fetch.mipFilter());
    const uint32_t key = fetch.clampX() | fetch.clampY() << 3 | fetch.clampZ() << 6 | mag << 9 | min << 11 | mip << 13;
    auto& state = samplers_[key];
    if (state) return state;
    D3D11_SAMPLER_DESC desc{};
    const bool linearMag = mag != 0, linearMin = min != 0;
    const bool linearMip = mip == 1;
    desc.Filter = D3D11_ENCODE_BASIC_FILTER(linearMin ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT,
                                            linearMag ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT,
                                            linearMip ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT,
                                            D3D11_FILTER_REDUCTION_TYPE_STANDARD);
    // Anisotropic filtering (LollipopChainsaw.ini) for trilinear-filtered textures.
    const int anisotropy = host::settings().anisotropy;
    if (anisotropy > 1 && linearMag && linearMin && linearMip) {
        desc.Filter = D3D11_FILTER_ANISOTROPIC;
        desc.MaxAnisotropy = UINT(std::clamp(anisotropy, 2, 16));
    }
    desc.AddressU = addressMode(fetch.clampX());
    desc.AddressV = addressMode(fetch.clampY());
    desc.AddressW = addressMode(fetch.clampZ());
    desc.MaxLOD = mip == 2 ? 0.0f : D3D11_FLOAT32_MAX;  // basemap: level 0 only
    device_->CreateSamplerState(&desc, &state);
    return state;
}

}  // namespace lc::gpu
