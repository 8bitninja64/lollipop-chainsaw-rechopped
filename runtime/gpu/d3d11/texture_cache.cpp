#include "texture_cache.h"
#include "host/settings.h"
#include "kernel/kernel.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <chrono>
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
        for (uint32_t x = 0; x < blocksWide; ++x) {
            const size_t offset = faceBase + size_t(tiledOffset(x + offsetX, y + offsetY, pitchBlocks, logBpp)) * bpb;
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

// Builds a full mip chain from the top level. The guest's own mip levels are
// not read (their packed layout is not implemented); box-filtered host mips
// are a close stand-in and remove the shimmer of unfiltered minification.
ID3D11ShaderResourceView* TextureCache::withMips(ID3D11Texture2D* base, ID3D11ShaderResourceView* baseView,
                                                 uint32_t levels) {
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
                context_->CopySubresourceRegion(faceTexture, 0, 0, 0, 0, base, face * baseDesc.MipLevels, nullptr);
                if (SUCCEEDED(device_->CreateShaderResourceView(faceTexture, nullptr, &faceView)))
                    mipped = withMips(faceTexture, faceView, levels);
            }
            complete = mipped != nullptr;
            if (mipped) {
                ID3D11Resource* resource = nullptr;
                mipped->GetResource(&resource);
                for (UINT mip = 0; mip < levels; ++mip)
                    context_->CopySubresourceRegion(cubeTexture, face * levels + mip, 0, 0, 0, resource, mip, nullptr);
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
        context_->CopySubresourceRegion(texture, 0, 0, 0, 0, base, 0, nullptr);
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
        ++pipelineChanges_;
        context_->OMSetRenderTargets(1, &target, nullptr);
        context_->RSSetViewports(1, &viewport);
        context_->RSSetState(nullptr);
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(expandVertex_, nullptr, 0);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->PSSetShader(expandPixel_, nullptr, 0);
        context_->PSSetShaderResources(0, 1, &baseView);
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context_->PSSetShaderResources(0, 1, &none);
        ID3D11RenderTargetView* noTarget = nullptr;
        context_->OMSetRenderTargets(1, &noTarget, nullptr);
        release(target);
    }
    ID3D11ShaderResourceView* view = nullptr;
    device_->CreateShaderResourceView(texture, nullptr, &view);
    if (view) context_->GenerateMips(view);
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
    double watch = 0, sample = 0, rehash = 0, upload = 0, untile = 0, create = 0, mips = 0;
    unsigned watchCount = 0, rehashCount = 0, rehashHit = 0, uploads = 0, calls = 0, shared = 0;
    double rehashMB = 0;
} texStats;
double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
}

ID3D11ShaderResourceView* TextureCache::view(const TextureFetch& fetch) {
    static const bool statsOn = traceEnabled("texslow");
    if (statsOn && texStats.frame != frame_) {
        auto& t = texStats;
        if (t.watch + t.sample + t.rehash + t.upload > 3.0)
            logf("[texstats] calls %u watch %u/%.2f ms, rehash %u (%u same, %.1f MB)/%.2f ms, sampled %.2f ms, uploads %u/%.2f ms "
                 "(untile %.2f create %.2f mips %.2f) shared %u",
                 t.calls, t.watchCount, t.watch, t.rehashCount, t.rehashHit, t.rehashMB, t.rehash, t.sample, t.uploads, t.upload,
                 t.untile, t.create, t.mips, t.shared);
        t = {};
        t.frame = frame_;
    }
    ++texStats.calls;
    if (fetch.type() != 2 || (fetch.dimension() != 1 && fetch.dimension() != 3)) return nullptr;
    const bool cube = fetch.dimension() == 3;
    const uint32_t faces = cube ? 6 : 1;
    if (cube && fetch.width() != fetch.height()) return nullptr;
    FormatInfo info;
    if (!formatInfo(fetch.format(), info)) {
        LC_TRACE("texture", "[texture] unsupported format %u", fetch.format());
        return nullptr;
    }
    if (const auto signedFormat = fetch.signedFormat(); signedFormat != DXGI_FORMAT_UNKNOWN)
        info.dxgi = signedFormat;
    const uint32_t width = fetch.width(), height = fetch.height();
    const uint32_t blocksWide = (width + info.blockSize - 1) / info.blockSize;
    const uint32_t blocksHigh = (height + info.blockSize - 1) / info.blockSize;
    // Rows are padded to the pitch (texels) and tiles to 32 blocks.
    uint32_t pitchBlocks = (std::max)(fetch.pitchTexels() / info.blockSize, blocksWide);
    if (cube) pitchBlocks = (pitchBlocks + 31) & ~31u;
    const uint32_t paddedWide = (pitchBlocks + 31) & ~31u, paddedHigh = (blocksHigh + 31) & ~31u;
    // A packed base level starts inside its tile (stage color-grading LUTs: 256x16 at row 16).
    uint32_t offsetX = 0, offsetY = 0;
    if (fetch.packedMips()) {
        packedBaseOffset(width, height, offsetX, offsetY);
        offsetX /= info.blockSize;
        offsetY /= info.blockSize;
    }
    const size_t faceExtent = fetch.tiled() ? size_t(paddedWide) * paddedHigh * info.bytesPerBlock
                                           : (size_t(pitchBlocks) * (blocksHigh + offsetY) + offsetX) * info.bytesPerBlock;
    // Cube faces are separate 2D surfaces with tile-padded, 4 KB-aligned strides.
    const size_t faceStride = cube ? (size_t(paddedWide) * paddedHigh * info.bytesPerBlock + 4095) & ~size_t(4095) : 0;
    const size_t guestSize = faceStride * (faces - 1) + faceExtent;
    const uint32_t address = fetch.baseAddress() & 0x1FFFFFFF;
    if (!address || guestSize > (64u << 20) || guestSize > Memory::kPhysicalSize - address) return nullptr;

    // The same bytes may be fetched signed or unsigned, or with another endian mode.
    const uint32_t layout = (fetch.words[0] & 0xFFC003FCu) | (fetch.endian() << 10) | (cube ? 1u << 12 : 0) |
                            (fetch.packedMips() ? 1u << 13 : 0);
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
    // Mip chain choice (as below) is part of the decoded result.
    const uint32_t maxLevel = (fetch.words[4] >> 6) & 15;
    const bool diagnosticNoMips = traceEnabled("nomips") ||
        (traceEnabled("nomipssigned") && fetch.signedFormat() != DXGI_FORMAT_UNKNOWN);
    const bool wantMips = maxLevel && fetch.mipFilter() != 2 && !diagnosticNoMips;
    static const bool shareContent = !traceEnabled("nosharetex");
    const bool shareable = shareContent && !entry.volatileData;
    ContentKey contentKey{};
    if (shareable) {
        contentKey = {hash, hashBytes2(guest, guestSize), fetch.format(), width, height, layout,
                      wantMips ? maxLevel : 0u};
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

    const size_t faceBytes = size_t(blocksWide) * blocksHigh * info.bytesPerBlock;
    const std::vector<uint8_t> blocks = untileBlocks(guest, guestSize, faces, faceStride, blocksWide, blocksHigh,
                                                     pitchBlocks, info.bytesPerBlock, fetch.tiled(), fetch.endian(),
                                                     offsetX, offsetY);
    const auto t1 = std::chrono::steady_clock::now();
    // LOLLIPOP_TRACE=texdump: each upload's linear blocks, for offline decoding
    // (build/textures/<address>_<format>_<width>x<height>[_tiled].bin).
    if (traceEnabled("texdump")) {
        CreateDirectoryA("build/textures", nullptr);
        char path[96];
        snprintf(path, sizeof(path), "build/textures/%08X_%u_%ux%u%s.bin", address, fetch.format(), width, height,
                 fetch.tiled() ? "_tiled" : "");
        if (FILE* out = fopen(path, "wb")) {
            fwrite(blocks.data(), 1, blocks.size(), out);
            fclose(out);
        }
    }
    // Expand packed 16-bit formats so channel x is red.
    std::vector<uint8_t> converted;
    const uint8_t* upload = blocks.data();
    uint32_t rowPitch = blocksWide * info.bytesPerBlock;
    if (info.convert != FormatInfo::Convert::Copy) {
        converted.resize(size_t(width) * height * faces * 4);
        for (size_t i = 0; i < size_t(width) * height * faces; ++i) {
            uint16_t v;
            std::memcpy(&v, &blocks[i * 2], 2);
            uint8_t* out = &converted[i * 4];
            switch (info.convert) {
            case FormatInfo::Convert::R5G6B5:
                out[0] = uint8_t((v & 31) * 255 / 31);
                out[1] = uint8_t(((v >> 5) & 63) * 255 / 63);
                out[2] = uint8_t((v >> 11) * 255 / 31);
                out[3] = 255;
                break;
            case FormatInfo::Convert::R5G5B5A1:
                out[0] = uint8_t((v & 31) * 255 / 31);
                out[1] = uint8_t(((v >> 5) & 31) * 255 / 31);
                out[2] = uint8_t(((v >> 10) & 31) * 255 / 31);
                out[3] = (v >> 15) ? 255 : 0;
                break;
            default:  // 4_4_4_4
                out[0] = uint8_t((v & 15) * 17);
                out[1] = uint8_t(((v >> 4) & 15) * 17);
                out[2] = uint8_t(((v >> 8) & 15) * 17);
                out[3] = uint8_t((v >> 12) * 17);
                break;
            }
        }
        upload = converted.data();
        rowPitch = width * 4;
    }

    release(entry.view);
    release(entry.texture);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = info.blockSize > 1 ? blocksWide * info.blockSize : width;
    desc.Height = info.blockSize > 1 ? blocksHigh * info.blockSize : height;
    desc.MipLevels = 1;
    desc.ArraySize = faces;
    desc.MiscFlags = cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
    desc.Format = info.dxgi;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data[6]{};
    const size_t uploadFaceBytes = info.convert == FormatInfo::Convert::Copy ? faceBytes : size_t(width) * height * 4;
    for (uint32_t face = 0; face < faces; ++face) data[face] = {upload + face * uploadFaceBytes, rowPitch, 0};
    const HRESULT created = device_->CreateTexture2D(&desc, data, &entry.texture);
    if (FAILED(created)) {
        static uint64_t failures = 0;
        ++failures;
        if (failures <= 8 || (failures & (failures - 1)) == 0)
            logf("[texture] cannot create %ux%u texture (format %u) HRESULT %08X device reason %08X failures %llu",
                 width, height, fetch.format(), unsigned(created), unsigned(device_->GetDeviceRemovedReason()),
                 (unsigned long long)failures);
        return nullptr;
    }
    device_->CreateShaderResourceView(entry.texture, nullptr, &entry.view);
    const auto t2 = std::chrono::steady_clock::now();
    // Mipmapped textures (max level in fetch word 4, bits 6-9) get a host mip chain.
    bool mipped = false;
    if (wantMips) {
        uint32_t levels = 1;
        while (levels <= maxLevel && ((std::max)(desc.Width, desc.Height) >> levels)) ++levels;
        if (levels > 1)
            if (auto* mippedView = withMips(entry.texture, entry.view, levels)) {
                release(entry.view);
                entry.view = mippedView;
                mipped = true;
            }
    }
    entry.hash = hash;
    if (shareable && entry.view) {
        Content& shared = content_[contentKey];
        shared.view = entry.view;
        shared.view->AddRef();
        shared.texture = entry.texture;
        if (shared.texture) shared.texture->AddRef();
        shared.bytes = guestSize + (mipped ? uint64_t(desc.Width) * desc.Height * faces * 16 / 3 : 0);
        shared.lastUse = frame_;
        contentBytes_ += shared.bytes;
        if (contentBytes_ > kContentBudget) trimContent();
    }
    {
        const auto t3 = std::chrono::steady_clock::now();
        auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        if (statsOn) {
            texStats.upload += ms(t0, t3);
            ++texStats.uploads;
            texStats.untile += ms(t0, t1);
            texStats.create += ms(t1, t2);
            texStats.mips += ms(t2, t3);
        }
        if (ms(t0, t3) > 1.0)
            LC_TRACE("texslow", "[texslow] %08X %ux%u fmt %u %s mips %u: untile %.2f create %.2f mips %.2f ms",
                     address, width, height, fetch.format(), fetch.tiled() ? "tiled" : "linear", maxLevel, ms(t0, t1),
                     ms(t1, t2), ms(t2, t3));
    }
    LC_TRACE("texture", "[texture] %08X %ux%u format %u %s endian %u mips %u-%u filter %u/%u/%u mipaddr %08X", address,
             width, height, fetch.format(), fetch.tiled() ? "tiled" : "linear", fetch.endian(),
             (fetch.words[4] >> 2) & 15, (fetch.words[4] >> 6) & 15, fetch.magFilter(), fetch.minFilter(),
             fetch.mipFilter(), fetch.words[5] & 0xFFFFF000);
    return entry.view;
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
