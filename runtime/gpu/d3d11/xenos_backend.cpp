#include "shader_compile.h"
#include "gpu/shader_prepare.h"
#include "polygon_offset.h"
#include "resolve_format.h"
#include "resolve_region.h"
#include "color_alias.h"
#include "depth_clear.h"
#include "lookup_atlas.h"
#include "translation_cache.h"
#include "shader_fingerprint.h"
#include "xenos_backend.h"
#include "gpu/registers.h"
#include "gpu/xenos/vertex_templates.h"
#include "gpu/xenos/dxbc_emitter.h"
#include "gpu/d3d11/texture_cache.h"
#include "gpu/d3d11/post_effects.h"
#include "kernel/kernel.h"
#include "kernel/control.h"
#include "host/settings.h"
#include "host/aspect.h"
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <thread>
#include <unordered_set>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <filesystem>
#include <cmath>
#include <cstring>
#include <set>
#include <string>

namespace lc::gpu {

constexpr uint32_t kVertexTemplatesMagic = 0x4C505456;  // 'VTPL'
namespace {

template <typename T> void release(T*& object) {
    if (object) object->Release();
    object = nullptr;
}

float asFloat(uint32_t bits) {
    float value;
    std::memcpy(&value, &bits, 4);
    return value;
}

uint32_t gpuSwap(uint32_t value, uint32_t endian) {
    switch (endian & 3) {
    case 1: return ((value << 8) & 0xFF00FF00) | ((value >> 8) & 0x00FF00FF);
    case 2: return _byteswap_ulong(value);
    case 3: return (value << 16) | (value >> 16);
    default: return value;
    }
}

// Layout of cbuffer SharedConstants in the translated shaders.
struct SharedConstants {
    uint32_t bools[8];
    uint32_t loops[64];
    uint32_t vertexEndian[16];
    uint32_t vertexBase[16];
    float textureSize[16][4];
    uint32_t textureSwizzle[16];
    float positionScale[4];
    float positionOffset[4];
    float alphaTest[4];
    float textureScale[16][2];
    uint32_t draw[4];
    float colorExponent[4];
};

// Layout of cbuffer ClipConstants in the translated vertex shaders (user clip planes).
struct ClipConstants {
    float planes[6][4];
    uint32_t enabled[4];  // [0]: plane mask
};

// LOLLIPOP_TRACE=flat: every pixel shader becomes flat magenta (geometry debugging).
const char* kFlatPixelShader = R"(
struct Interpolators { float4 position : SV_Position; float4 t[16] : TEXCOORD0; };
float4 main(Interpolators input) : SV_Target { return float4(1, 0, 1, 1); }
)";

// Resolve copy: reads source texels with an optional red/blue swap, scaled by the copy's
// exponent bias (RB_COPY_DEST_INFO bits 16-21: UE3 resolves its HDR scene with 2^-3).
// MULTISAMPLED averages the samples of only the copied rectangle (ResolveSubresource always
// resolved the whole EDRAM-sized target: 3840x6144 FP16 at 4K, 3 ms a frame in Killabilly).
const char* kCopyShader = R"(
#ifdef MULTISAMPLED
Texture2DMS<float4> source : register(t0);
#else
Texture2D<float4> source : register(t0);
#endif
cbuffer Copy : register(b0) { int2 sourceOrigin; int2 destOrigin; uint swap; float scale; int step; uint unused; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 position : SV_Position) : SV_Target {
    int2 coord = (int2(position.xy) - destOrigin) * step + sourceOrigin;
#ifdef MULTISAMPLED
    uint width, height, samples;
    source.GetDimensions(width, height, samples);
    float4 color = 0.0;
    for (uint s = 0; s < samples; ++s) color += source.Load(coord, s);
    color /= float(samples);
#else
    float4 color = source.Load(int3(coord, 0));
#endif
    return (swap ? color.bgra : color) * scale;
}
)";

// Depth resolve: the first sample's depth becomes an R32_FLOAT texel, as k_24_8
// textures sample on the GPU. MULTISAMPLED selects the source type. Float depth
// buffers (D24FS8) hold 20e4 floats in EDRAM; those bits are what a k_24_8 fetch
// returns as unorm, so they are re-encoded (`swap` carries that flag here).
const char* kDepthCopyShader = R"(
#ifdef MULTISAMPLED
Texture2DMS<float> source : register(t0);
#else
Texture2D<float> source : register(t0);
#endif
cbuffer Copy : register(b0) { int2 sourceOrigin; int2 destOrigin; uint swap; float scale; int step; uint unused; };
float Float20e4AsUnorm(float value) {
    uint bits = asuint(saturate(value));
    if (bits < 0x38800000u) {  // below the smallest normal 20e4 exponent
        uint shift = 113u - (bits >> 23);
        bits = shift < 24u ? (0x800000u | (bits & 0x7FFFFFu)) >> shift : 0u;
    } else {
        bits += 0xC8000000u;  // rebias the exponent from 127 to 15
    }
    uint encoded = ((bits + 3u + ((bits >> 3) & 1u)) >> 3) & 0xFFFFFFu;
    return float(encoded) / 16777215.0;
}
float4 ps(float4 position : SV_Position) : SV_Target {
    int2 coord = (int2(position.xy) - destOrigin) * step + sourceOrigin;
#ifdef MULTISAMPLED
    float depth = source.Load(coord, 0);
#else
    float depth = source.Load(int3(coord, 0));
#endif
    return (swap ? Float20e4AsUnorm(depth) : depth).xxxx;
}
)";

// Expands Xenos rectangle lists: three corners in, the fourth extrapolated opposite
// the right-angle corner.
const char* kRectangleGeometryShader = R"(
struct Interpolators {
    float4 position : SV_Position;
    float4 t[16] : TEXCOORD0;
    float4 clip0 : SV_ClipDistance0;
    float2 clip1 : SV_ClipDistance1;
};
[maxvertexcount(4)]
void main(triangle Interpolators v[3], inout TriangleStream<Interpolators> stream) {
    float2 p0 = v[0].position.xy / v[0].position.w;
    float2 p1 = v[1].position.xy / v[1].position.w;
    float2 p2 = v[2].position.xy / v[2].position.w;
    // The corner whose edges are closest to perpendicular (normalized dot products).
    float c0 = abs(dot(normalize(p1 - p0), normalize(p2 - p0)));
    float c1 = abs(dot(normalize(p2 - p1), normalize(p0 - p1)));
    float c2 = abs(dot(normalize(p0 - p2), normalize(p1 - p2)));
    // Rotate (keeping the winding) so the right-angle corner comes first; ties keep v0.
    uint corner = c0 <= c1 + 1e-4 && c0 <= c2 + 1e-4 ? 0 : (c1 <= c2 ? 1 : 2);
    Interpolators a = v[corner], b = v[(corner + 1) % 3], c = v[(corner + 2) % 3];
    Interpolators fourth;
    fourth.position = b.position + c.position - a.position;
    [unroll] for (int i = 0; i < 16; ++i) fourth.t[i] = b.t[i] + c.t[i] - a.t[i];
    fourth.clip0 = b.clip0 + c.clip0 - a.clip0;
    fourth.clip1 = b.clip1 + c.clip1 - a.clip1;
    stream.Append(a);
    stream.Append(b);
    stream.Append(c);
    stream.Append(fourth);
}
)";

DXGI_FORMAT colorFormat(uint32_t format) {
    switch (format) {
    case 0: case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;                // 8_8_8_8 (and gamma)
    case 2: case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;            // 2_10_10_10
    case 3: case 12: return DXGI_FORMAT_R16G16B16A16_FLOAT;           // 2_10_10_10_FLOAT
    case 4: case 6: return DXGI_FORMAT_R16G16_FLOAT;                  // 16_16, 16_16_FLOAT
    case 5: case 7: return DXGI_FORMAT_R16G16B16A16_FLOAT;            // 16_16_16_16(_FLOAT)
    case 14: return DXGI_FORMAT_R32_FLOAT;
    case 15: return DXGI_FORMAT_R32G32_FLOAT;
    default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

D3D11_BLEND blendFactor(uint32_t factor) {
    switch (factor) {
    case 0: return D3D11_BLEND_ZERO;
    case 1: return D3D11_BLEND_ONE;
    case 4: return D3D11_BLEND_SRC_COLOR;
    case 5: return D3D11_BLEND_INV_SRC_COLOR;
    case 6: return D3D11_BLEND_SRC_ALPHA;
    case 7: return D3D11_BLEND_INV_SRC_ALPHA;
    case 8: return D3D11_BLEND_DEST_COLOR;
    case 9: return D3D11_BLEND_INV_DEST_COLOR;
    case 10: return D3D11_BLEND_DEST_ALPHA;
    case 11: return D3D11_BLEND_INV_DEST_ALPHA;
    case 12: case 14: return D3D11_BLEND_BLEND_FACTOR;
    case 13: case 15: return D3D11_BLEND_INV_BLEND_FACTOR;
    case 16: return D3D11_BLEND_SRC_ALPHA_SAT;
    default: return D3D11_BLEND_ONE;
    }
}

D3D11_BLEND alphaBlendFactor(uint32_t factor) {
    // Color factors are not valid for the alpha channel.
    switch (factor) {
    case 4: return D3D11_BLEND_SRC_ALPHA;
    case 5: return D3D11_BLEND_INV_SRC_ALPHA;
    case 8: return D3D11_BLEND_DEST_ALPHA;
    case 9: return D3D11_BLEND_INV_DEST_ALPHA;
    default: return blendFactor(factor);
    }
}

D3D11_BLEND_OP blendOperation(uint32_t operation) {
    switch (operation) {
    case 1: return D3D11_BLEND_OP_SUBTRACT;
    case 2: return D3D11_BLEND_OP_MIN;
    case 3: return D3D11_BLEND_OP_MAX;
    case 4: return D3D11_BLEND_OP_REV_SUBTRACT;
    default: return D3D11_BLEND_OP_ADD;
    }
}

D3D11_STENCIL_OP stencilOperation(uint32_t operation) {
    static const D3D11_STENCIL_OP operations[] = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO,
                                                  D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_INCR_SAT,
                                                  D3D11_STENCIL_OP_DECR_SAT, D3D11_STENCIL_OP_INVERT,
                                                  D3D11_STENCIL_OP_INCR, D3D11_STENCIL_OP_DECR};
    return operations[operation & 7];
}

D3D11_COMPARISON_FUNC comparison(uint32_t function) {
    return D3D11_COMPARISON_FUNC(D3D11_COMPARISON_NEVER + (function & 7));
}

// The scene composite (DOF blur and bloom over the resolved scene, a full-screen rectangle
// into the 1280-pitch target): the last 3D draw of a gameplay frame; the HUD follows it
// in the same target, then the target is resolved to the front buffer.
constexpr uint64_t kSceneCompositeShader = 0x7582CB38B8D839B4ull;
// The HDR scene composite of the stages (Cathedral, Killabilly, Stadium): DOF lerp, bloom,
// tone map, grain and the grading LUT in one full-screen pass over the FP16 linear scene on
// fetch constant 0, into the RGBA8 target the HUD follows in. It reads no depth: the frame's
// full-size float depth resolve (taken for fog, soft particles and the DOF gather) stands in.
constexpr uint64_t kSceneCompositeHdrShader = 0xB8E03C77A398F0AAull;
// Their vertex shader: every pixel shader drawn with it is a variant with the same inputs
// (Highschool and O'Bannon Farm: 01E04C3A77762510, another tone map path), and it draws
// nothing else in the stages traced (2026-12-16).
constexpr uint64_t kSceneCompositeHdrVs = 0xE17F21F3F7C73B54ull;
// The bloom chain's first step: 16 taps of the 1280x720 scene (fetch constant 1) into 320x180.
constexpr uint64_t kBloomShrinkShader = 0x723D9B291D342106ull;

}  // namespace

struct XenosBackend::Impl {
    D3D11Renderer& renderer;
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    const std::atomic<uint32_t>* registers;
    ShaderSource shaderSource;

    uint32_t reg(uint32_t index) const { return registers[index].load(std::memory_order_relaxed); }

    // ---- Upload ring: vertex data and index lists, read as a raw buffer ----------
    static constexpr uint32_t kRingSize = 64 << 20;
    ID3D11Buffer* ring = nullptr;
    ID3D11ShaderResourceView* ringView = nullptr;
    uint32_t ringOffset = 0;
    // The ring is reused in place (NO_OVERWRITE) rather than discarded when it wraps: at 4K a
    // DISCARD of the 64 MB buffer made the driver find a new one, a 10-15 ms hitch every few
    // seconds. Each quarter gets an event query once no future draw can read it (two quarters
    // on: a draw's uploads span at most two), and writing into it again waits for that event.
    static constexpr uint32_t kRingQuarter = kRingSize / 4;
    ID3D11Query* ringFences[4]{};
    std::chrono::steady_clock::duration ringWaitTime{};  // per frame (trace 'hosttime'): waits for the GPU
    bool ringFenceSet[4]{};
    uint32_t ringQuarter = 0;
    bool ringStarted = false;
    bool ringLargeDraw = false;  // the last draw's uploads may span more than two quarters
    uint64_t uploadedBytes = 0;  // per frame (trace 'hosttime')
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> vertexStats;  // trace 'vbstats
    uint8_t* ringMapped = nullptr;

    // ---- Guest memory mirror: physical memory on the GPU, uploaded per 4 KiB page ----
    // Vertex data is read from here in place: a page is uploaded once and write-watched
    // (Memory::watchPages), and re-uploaded only after the guest writes it. Pages the
    // title rewrites every frame (skinning, particles) would fault constantly, so those
    // are marked hot for a while and their streams are copied into the ring per draw
    // instead. LOLLIPOP_TRACE=nomirror uses the ring for everything.
    ID3D11Buffer* mirror = nullptr;
    ID3D11ShaderResourceView* mirrorView = nullptr;
    std::vector<uint8_t> pageUploads;      // re-uploads in the current window
    std::vector<uint8_t> pageSeen;         // uploaded at least once
    std::vector<uint64_t> pageHotUntil;    // frame number
    std::vector<uint64_t> hotBits;         // pages with pageHotUntil > frames, rebuilt per window
    uint64_t mirrorWindowStart = 0;
    uint64_t mirroredBytes = 0;            // per frame (trace 'hosttime')

    void createMirror() {
        if (traceEnabled("nomirror")) return;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = Memory::kPhysicalSize;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        if (FAILED(device->CreateBuffer(&desc, nullptr, &mirror))) {
            logf("[d3d11] no guest memory mirror (512 MB buffer refused); vertex data goes through the ring");
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        view.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        view.BufferEx.NumElements = Memory::kPhysicalSize / 4;
        view.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(device->CreateShaderResourceView(mirror, &view, &mirrorView))) {
            release(mirror);
            return;
        }
        pageUploads.assign(Memory::kPhysicalPages, 0);
        pageSeen.assign(Memory::kPhysicalPages, 0);
        pageHotUntil.assign(Memory::kPhysicalPages, 0);
        hotBits.assign(Memory::kPhysicalPages / 64, 0);
        createMirrorStage();
    }

    // Mirror uploads go through a dynamic staging ring and a GPU copy: UpdateSubresource
    // into the mirror while the GPU still read it stalled the CPU for 12-15 ms (a frame in
    // ~10 uncapped at 4K). Quarters are fenced like the upload ring. LOLLIPOP_TRACE=nomirrorstage.
    static constexpr uint32_t kStageSize = 32 << 20, kStageQuarter = kStageSize / 4;
    ID3D11Buffer* mirrorStage = nullptr;
    uint32_t stageOffset = 0, stageQuarter = 0;
    ID3D11Query* stageFences[4]{};
    bool stageFenceSet[4]{};
    bool stageStarted = false;

    void createMirrorStage() {
        if (!mirror || traceEnabled("nomirrorstage")) return;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = kStageSize;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        device->CreateBuffer(&desc, nullptr, &mirrorStage);
    }

    void enterStageQuarter(uint32_t target) {
        while (stageQuarter != target) {
            stageQuarter = (stageQuarter + 1) % 4;
            const uint32_t retired = (stageQuarter + 2) % 4;
            if (!stageFences[retired]) {
                const D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
                device->CreateQuery(&desc, &stageFences[retired]);
            }
            if (stageFences[retired]) {
                context->End(stageFences[retired]);
                stageFenceSet[retired] = true;
            }
            if (stageFenceSet[stageQuarter]) {
                BOOL done = FALSE;
                const auto waitStart = std::chrono::steady_clock::now();
                while (context->GetData(stageFences[stageQuarter], &done, sizeof(done), 0) == S_FALSE) YieldProcessor();
                ringWaitTime += std::chrono::steady_clock::now() - waitStart;
                stageFenceSet[stageQuarter] = false;
            }
        }
    }

    // Copies guest bytes into the mirror at `offset` (ordered with earlier draws).
    void uploadMirror(uint32_t offset, const void* data, uint32_t size) {
        if (!mirrorStage || size > kStageQuarter) {
            const D3D11_BOX box{offset, 0, 0, offset + size, 1, 1};
            context->UpdateSubresource(mirror, 0, &box, data, 0, 0);
            return;
        }
        if (stageOffset + size > kStageSize) stageOffset = 0;
        const uint32_t last = (stageOffset + size - 1) / kStageQuarter;
        if (stageStarted && (stageOffset / kStageQuarter != stageQuarter || last != stageQuarter)) {
            enterStageQuarter(last);
            stageOffset = last * kStageQuarter;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(mirrorStage, 0, stageStarted ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0,
                                &mapped))) {
            const D3D11_BOX box{offset, 0, 0, offset + size, 1, 1};
            context->UpdateSubresource(mirror, 0, &box, data, 0, 0);
            return;
        }
        stageStarted = true;
        std::memcpy(static_cast<uint8_t*>(mapped.pData) + stageOffset, data, size);
        context->Unmap(mirrorStage, 0);
        const D3D11_BOX box{stageOffset, 0, 0, stageOffset + size, 1, 1};
        context->CopySubresourceRegion(mirror, 0, offset, 0, 0, mirrorStage, 0, &box);
        stageOffset = (stageOffset + size + 255) & ~255u;
    }

    bool rangeHot(uint32_t first, uint32_t last) const {
        for (uint32_t word = first >> 6; word <= last >> 6; ++word) {
            uint64_t bits = hotBits[word];
            if (word == first >> 6) bits &= ~0ull << (first & 63);
            if (word == last >> 6) bits &= ~0ull >> (63 - (last & 63));
            if (bits) return true;
        }
        return false;
    }

    // Makes [physical, physical + size) current in the mirror. False: the range has
    // hot pages (or there is no mirror) and should be copied into the ring.
    bool mirrorRange(uint32_t physical, uint32_t size) {
        if (!mirror || !size || uint64_t(physical) + size > Memory::kPhysicalSize) return false;
        const uint32_t first = physical >> 12, last = (physical + size - 1) >> 12;
        if (rangeHot(first, last)) return false;
        if (memory->rangeWatched(Memory::kWatchMirror, first, last)) return true;  // nothing written since the upload
        uint32_t run = 0;
        for (uint32_t page = first; page <= last + 1; ++page) {
            if (page <= last && !memory->pageWatched(Memory::kWatchMirror, page)) {
                ++run;
                continue;
            }
            if (!run) continue;
            const uint32_t runFirst = page - run;
            memory->watchPages(Memory::kWatchMirror, runFirst, run);  // before copying: later writes fault
            uploadMirror(runFirst * 0x1000u, memory->host(Memory::fromPhysical(runFirst * 0x1000u)), run * 0x1000u);
            mirroredBytes += uint64_t(run) * 0x1000;
            for (uint32_t p = runFirst; p < page; ++p) {
                if (pageSeen[p] && pageUploads[p] < 255) ++pageUploads[p];
                pageSeen[p] = 1;
            }
            run = 0;
        }
        return true;
    }

    // Once per frame: pages re-uploaded in most frames of the last window turn hot.
    void updateHotPages() {
        if (!mirror || frames - mirrorWindowStart < 30) return;
        std::fill(hotBits.begin(), hotBits.end(), 0ull);
        for (uint32_t page = 0; page < Memory::kPhysicalPages; ++page) {
            if (pageUploads[page] >= 15) pageHotUntil[page] = frames + 1800;
            pageUploads[page] = 0;
            if (pageHotUntil[page] > frames) hotBits[page >> 6] |= 1ull << (page & 63);
        }
        mirrorWindowStart = frames;
    }

    void beginUploads() {
        if (ringMapped) return;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        context->Map(ring, 0, ringStarted ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        ringStarted = true;
        ringMapped = static_cast<uint8_t*>(mapped.pData);
    }
    // The write position moves on to the quarter holding byte `last`: fence the quarter two
    // back and wait until the GPU is done with the one being entered (from the last lap).
    void enterRingQuarters(uint32_t last) {
        const uint32_t target = last / kRingQuarter;
        while (ringQuarter != target) {
            ringQuarter = (ringQuarter + 1) % 4;
            const uint32_t retired = (ringQuarter + 2) % 4;
            if (!ringFences[retired]) {
                const D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
                device->CreateQuery(&desc, &ringFences[retired]);
            }
            if (ringFences[retired]) {
                context->End(ringFences[retired]);
                ringFenceSet[retired] = true;
            }
            if (ringFenceSet[ringQuarter]) {
                BOOL done = FALSE;
                const auto waitStart = stamp();
                while (context->GetData(ringFences[ringQuarter], &done, sizeof(done), 0) == S_FALSE) YieldProcessor();
                ringWaitTime += stamp() - waitStart;
                ringFenceSet[ringQuarter] = false;
            }
        }
    }
    void endUploads() {
        if (!ringMapped) return;
        context->Unmap(ring, 0);
        ringMapped = nullptr;
    }
    // Starts a new ring generation now unless `total` bytes still fit, so that a
    // draw's uploads never straddle a wrap. Wrapping maps the ring with DISCARD,
    // which renames it: data copied before the wrap is not in the buffer the draw
    // then reads (one-frame garbage geometry in one tile).
    void reserveUploads(uint64_t total) {
        if (ringLargeDraw) {  // fence every quarter after a draw that spanned more than two
            for (uint32_t q = 0; q < 4; ++q) {
                if (!ringFences[q]) {
                    const D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
                    device->CreateQuery(&desc, &ringFences[q]);
                }
                if (ringFences[q]) context->End(ringFences[q]);
                ringFenceSet[q] = ringFences[q] != nullptr;
            }
            ringLargeDraw = false;
        }
        if (total > kRingQuarter) {
            // Rare: more than a quarter in one draw. DISCARD for a fresh buffer the GPU is not reading.
            endUploads();
            ringOffset = 0;
            ringStarted = false;
            std::fill(std::begin(ringFenceSet), std::end(ringFenceSet), false);
            ringQuarter = uint32_t((std::min)(total, uint64_t(kRingSize)) - 1) / kRingQuarter;
            ringLargeDraw = true;
            return;
        }
        if (ringOffset + total > kRingSize) ringOffset = 0;  // keep a draw's uploads contiguous
        if (total) enterRingQuarters(uint32_t(ringOffset + total - 1));
    }

    // Returns the byte offset of the copy, or ~0u if it does not fit.
    uint32_t upload(const void* data, uint32_t size) {
        size = (size + 15) & ~15u;
        if (size > kRingSize) return ~0u;
        if (ringOffset + size > kRingSize) {
            // Only reachable when a draw's uploads exceed the whole ring.
            logf("[d3d11] upload ring wrapped inside a draw");
            endUploads();
            ringOffset = 0;
            ringStarted = false;  // DISCARD: the GPU may still read any part of the ring
            std::fill(std::begin(ringFenceSet), std::end(ringFenceSet), false);
            ringQuarter = (size - 1) / kRingQuarter;
            ringLargeDraw = true;
        }
        beginUploads();
        const uint32_t offset = ringOffset;
        uploadedBytes += size;
        std::memcpy(ringMapped + offset, data, size);
        ringOffset += size;
        return offset;
    }

    // Diagnostic hashes (trace 'flickerlog').
    static uint64_t hashFloats(const float (&values)[256 * 4]) {
        uint64_t hash = 1469598103934665603ull;
        for (float value : values) {
            uint32_t bits;
            std::memcpy(&bits, &value, 4);
            hash = (hash ^ bits) * 1099511628211ull;
        }
        return hash;
    }

    static uint64_t sampleChecksum(const uint8_t* data, uint32_t size) {
        uint64_t hash = 1469598103934665603ull;
        const uint32_t words = size / 4;
        const uint32_t step = (std::max)(1u, words / 64);
        for (uint32_t i = 0; i < words; i += step) {
            uint32_t word;
            std::memcpy(&word, data + size_t(i) * 4, 4);
            hash = (hash ^ word) * 1099511628211ull;
        }
        return hash;
    }

    // ---- Constant buffers ------------------------------------------------------------
    ID3D11Buffer* vertexConstants = nullptr;
    // Last contents written to the constant buffers; filled with a NaN pattern at
    // start-up so the first draw always uploads.
    float lastVertexConstants[256 * 4], lastPixelConstants[256 * 4];
    // How many leading constants of the bound vertex/pixel block match the registers (as of
    // the last constantsWritten check). Draws upload only the prefix their shader reads.
    uint32_t constantsValid[2]{};
    std::vector<uint32_t> indexScratch, drawIndices;
    ID3D11Buffer* pixelConstants = nullptr;
    ID3D11Buffer* sharedConstants = nullptr;
    ID3D11Buffer* clipConstants = nullptr;

    ID3D11Buffer* createConstantBuffer(UINT size) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = size;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Buffer* buffer = nullptr;
        device->CreateBuffer(&desc, nullptr, &buffer);
        return buffer;
    }
    uint32_t bufferWrites[3] = {};  // per frame (trace 'hosttime'): shared, vertex, pixel constants

    // Constant ring (D3D11.1 offsets): ~1,500 constant writes a frame each renamed a small
    // DISCARD buffer, and with several frames in flight the driver ran out of renames and
    // stalled (a 20-25 ms frame every few frames uncapped at 4K). The three blocks are
    // appended to one buffer with NO_OVERWRITE and bound by offset; quarters are fenced like
    // the upload ring, and entering a quarter re-uploads all three blocks, so no binding can
    // point into a quarter being overwritten. LOLLIPOP_TRACE=nocbring: the old buffers.
    static constexpr uint32_t kConstantRingSize = 128 << 20, kConstantQuarter = kConstantRingSize / 4;
    ID3D11Buffer* constantRing = nullptr;
    ID3D11DeviceContext1* context1 = nullptr;
    uint32_t constantOffset = 0, constantQuarter = 0;
    ID3D11Query* constantFences[4]{};
    bool constantFenceSet[4]{};
    bool constantRingStarted = false;
    UINT constantFirst[3]{}, constantCount[3]{};  // per block, in 16-byte constants
    const void* constantData[3]{};                 // the last contents of each block
    UINT constantSize[3]{};

    void createConstantRing() {
        if (traceEnabled("nocbring")) return;
        D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
        if (FAILED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) ||
            !options.ConstantBufferOffsetting || !options.MapNoOverwriteOnDynamicConstantBuffer)
            return;
        if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&context1)))) return;
        constantRing = createConstantBuffer(kConstantRingSize);
        if (!constantRing) release(context1);
    }

    void bindConstantBlock(int slot) {
        if (!constantData[slot]) return;
        if (slot == 0) context1->VSSetConstantBuffers1(0, 1, &constantRing, &constantFirst[0], &constantCount[0]);
        else if (slot == 1) context1->PSSetConstantBuffers1(0, 1, &constantRing, &constantFirst[1], &constantCount[1]);
        else {
            context1->VSSetConstantBuffers1(1, 1, &constantRing, &constantFirst[2], &constantCount[2]);
            context1->PSSetConstantBuffers1(1, 1, &constantRing, &constantFirst[2], &constantCount[2]);
        }
    }

    // Appends a block to the ring and binds it. Blocks are 256-byte aligned and sized.
    void appendConstants(int slot, const void* data, UINT size) {
        const UINT aligned = (size + 255) & ~255u;
        if (constantOffset + (std::max)(aligned, 4096u) > kConstantRingSize) constantOffset = 0;
        const uint32_t quarter = constantOffset / kConstantQuarter;
        const uint32_t lastQuarter = (constantOffset + aligned - 1) / kConstantQuarter;
        if (constantRingStarted && (quarter != constantQuarter || lastQuarter != constantQuarter)) {
            enterConstantQuarter(lastQuarter);
            constantOffset = lastQuarter * kConstantQuarter;
            // Re-upload every other block into the new quarter (the one being written follows).
            for (int other = 0; other < 3; ++other)
                if (other != slot && constantData[other]) writeConstantBlock(other, constantData[other], constantSize[other]);
        }
        writeConstantBlock(slot, data, size);
    }

    void writeConstantBlock(int slot, const void* data, UINT size) {
        const UINT aligned = (size + 255) & ~255u;
        // Float constant blocks bind all 256 constants even when fewer are written.
        const UINT bound = slot == 2 ? aligned : 256 * 16;
        if (!constantMapped) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context->Map(constantRing, 0,
                                    constantRingStarted ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
                return;
            constantMapped = static_cast<uint8_t*>(mapped.pData);
        }
        constantRingStarted = true;
        std::memcpy(constantMapped + constantOffset, data, size);
        constantFirst[slot] = constantOffset / 16;
        constantCount[slot] = bound / 16;
        constantData[slot] = data;
        constantSize[slot] = size;
        constantOffset += aligned;
        if (constantBatch) {
            pendingConstantBinds |= 1u << slot;
        } else {
            context->Unmap(constantRing, 0);
            constantMapped = nullptr;
            bindConstantBlock(slot);
        }
    }

    // A draw's constant writes share one Map of the ring; the blocks bind after the Unmap.
    uint8_t* constantMapped = nullptr;
    bool constantBatch = false;
    uint32_t pendingConstantBinds = 0;
    void beginConstantBatch() { constantBatch = true; }
    void endConstantBatch() {
        constantBatch = false;
        if (constantMapped) {
            context->Unmap(constantRing, 0);
            constantMapped = nullptr;
        }
        for (int slot = 0; slot < 3; ++slot)
            if ((pendingConstantBinds >> slot) & 1) bindConstantBlock(slot);
        pendingConstantBinds = 0;
    }

    // Fences the quarter two back and waits until the GPU is done with the one entered.
    void enterConstantQuarter(uint32_t target) {
        while (constantQuarter != target) {
            constantQuarter = (constantQuarter + 1) % 4;
            const uint32_t retired = (constantQuarter + 2) % 4;
            if (!constantFences[retired]) {
                const D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
                device->CreateQuery(&desc, &constantFences[retired]);
            }
            if (constantFences[retired]) {
                context->End(constantFences[retired]);
                constantFenceSet[retired] = true;
            }
            if (constantFenceSet[constantQuarter]) {
                BOOL done = FALSE;
                const auto waitStart = stamp();
                while (context->GetData(constantFences[constantQuarter], &done, sizeof(done), 0) == S_FALSE) YieldProcessor();
                ringWaitTime += stamp() - waitStart;
                constantFenceSet[constantQuarter] = false;
            }
        }
    }

    // Writes one of the three constant blocks (0 vertex, 1 pixel, 2 shared). `data` must stay
    // valid until the next write of the block (the ring re-uploads it from there).
    void writeConstants(int slot, const void* data, UINT size) {
        bufferWrites[slot == 2 ? 0 : slot == 0 ? 1 : 2]++;
        if (constantRing) appendConstants(slot, data, size);
        else writeBuffer(slot == 0 ? vertexConstants : slot == 1 ? pixelConstants : sharedConstants, data, size);
    }

    void writeBuffer(ID3D11Buffer* buffer, const void* data, size_t size) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        std::memcpy(mapped.pData, data, size);
        context->Unmap(buffer, 0);
    }

    // ---- Shaders -------------------------------------------------------------------
    struct CompiledShader {
        ID3D11VertexShader* vertex = nullptr;
        ID3D11PixelShader* pixel = nullptr;
        ID3D11GeometryShader* streamOut = nullptr;  // LOLLIPOP_PROBE_VS: captures SV_Position + t0
        xenos::ShaderInfo info;
        bool failed = false;
        std::atomic<bool> done{false};  // set by the compiling thread after everything above
        // Two-tier first use: a shader missing from the disk cache is first compiled
        // without optimization (about half the FXC time), then recompiled optimized at
        // low priority; the command processor swaps that one in at the shader's next use.
        // Only optimized code is written to the disk cache.
        bool quick = false;
        std::atomic<bool> upgradeReady{false};
        ID3D11VertexShader* upgradeVertex = nullptr;
        ID3D11PixelShader* upgradePixel = nullptr;
        // Vertex shader running a prepared disc template (xenos/vertex_templates.h) until
        // its own code is compiled: the template's constants go to b3.
        ID3D11Buffer* templateConstants = nullptr;
        bool useTemplate = false;
    };
    enum class BuildMode { Normal, Quick, Upgrade };
    // Entries never move (workers fill them in); the map itself belongs to the
    // command processor thread.
    std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> shaderCache;

    // Queue both stages before waiting so first-use vertex/pixel compilation can
    // overlap. Required draws wait for completion; no geometry or fullscreen pass
    // is dropped. LOLLIPOP_SYNC_SHADERS=1 compiles inline for diagnostics.
    struct ShaderJob {
        uint64_t hash = 0;
        xenos::ShaderType type{};
        std::vector<uint32_t> words;
        CompiledShader* entry = nullptr;
        bool upgrade = false;  // optimized replacement of a quick shader
        bool preload = false;  // from the disk cache at start; words are read from the cache file
        int maskVariant = 0;   // shaped effect mask variant of a pixel shader (see maskVariant)
    };
    std::mutex shaderJobMutex;
    std::condition_variable shaderJobReady;
    std::deque<ShaderJob> shaderJobs;
    // Optimized recompiles of quick shaders: taken only when no first-use job waits,
    // newest first, by at most upgradeLimit workers at lowest thread priority, so
    // first-use compiles (which draws wait for) always find free workers and CPU.
    std::deque<ShaderJob> upgradeJobs;
    unsigned upgradesRunning = 0, upgradeLimit = 1;
    // Shader cache preload: every shader translated in an earlier session is loaded at
    // start (most recently translated first) by preloadLimit workers below normal
    // priority, so a warm cache costs no load at first use (CreateShader alone takes
    // 10-50 ms). Entries wait in preloaded until a draw asks for their hash; a draw
    // that comes first takes the job over (shader(), stealShaderJob).
    // LOLLIPOP_PRELOAD_SHADERS=0 disables it.
    struct Preloaded {
        std::unique_ptr<CompiledShader> entry;
        xenos::ShaderType type{};
    };
    std::unordered_map<uint64_t, Preloaded> preloaded;  // shaderJobMutex
    std::deque<ShaderJob> preloadJobs;
    unsigned preloadsRunning = 0, preloadLimit = 1;
    uint64_t preloadHits = 0;
    std::chrono::steady_clock::time_point preloadStart;
    std::vector<std::thread> shaderWorkers;

    void shaderWorker() {
        for (;;) {
            ShaderJob job;
            bool background = false;  // taken from preloadJobs (counted in preloadsRunning)
            {
                std::unique_lock lock(shaderJobMutex);
                shaderJobReady.wait(lock, [&] {
                    return !shaderJobs.empty() || (!upgradeJobs.empty() && upgradesRunning < upgradeLimit) ||
                           (!preloadJobs.empty() && preloadsRunning < preloadLimit);
                });
                if (!shaderJobs.empty()) {
                    job = std::move(shaderJobs.front());
                    shaderJobs.pop_front();
                } else if (!upgradeJobs.empty() && upgradesRunning < upgradeLimit) {
                    job = std::move(upgradeJobs.back());
                    upgradeJobs.pop_back();
                    ++upgradesRunning;
                } else {
                    job = std::move(preloadJobs.front());
                    preloadJobs.pop_front();
                    ++preloadsRunning;
                    background = true;
                }
            }
            if (job.preload && !background) {
                runPreload(job);  // a draw asked for it first: normal priority
                continue;
            }
            if (job.preload) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                runPreload(job);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                {
                    std::lock_guard lock(shaderJobMutex);
                    if (--preloadsRunning == 0 && preloadJobs.empty())
                        logf("[d3d11] shader preload finished after %.1f s (%llu taken by draws so far)",
                             std::chrono::duration<double>(std::chrono::steady_clock::now() - preloadStart).count(),
                             (unsigned long long)preloadHits);
                }
                shaderJobReady.notify_one();
                continue;
            }
            if (job.upgrade) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
                build(job.hash, job.type, job.words, *job.entry, BuildMode::Upgrade);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                {
                    std::lock_guard lock(shaderJobMutex);
                    --upgradesRunning;
                }
                shaderJobReady.notify_one();
            } else {
                build(job.hash, job.type, job.words, *job.entry,
                      job.maskVariant ? BuildMode::Normal : quickShaders() ? BuildMode::Quick : BuildMode::Normal,
                      job.maskVariant);
                job.entry->done.store(true, std::memory_order_release);
                job.entry->done.notify_all();
                if (!job.maskVariant) queueUpgrade(job);
            }
        }
    }
    ID3D11GeometryShader* rectangleShader = nullptr;
    ID3D11PixelShader* flatShader = nullptr;
    ID3D11VertexShader* copyVertexShader = nullptr;
    ID3D11PixelShader* copyPixelShader = nullptr;
    ID3D11PixelShader* copyMsPixelShader = nullptr;  // kCopyShader with MULTISAMPLED
    ID3D11PixelShader* colorAliasShader = nullptr;
    ID3D11PixelShader* depthCopyShaders[2] = {};  // single-sample, multisampled source
    ID3D11Buffer* copyConstants = nullptr;

    // LOLLIPOP_SHADER_OPT: optimization level 0-3 (default 1), or -1 to skip optimization.
    static UINT compileFlags() {
        static const int optimization = [] {
            char value[8]{};
            return GetEnvironmentVariableA("LOLLIPOP_SHADER_OPT", value, sizeof(value)) ? atoi(value) : 1;
        }();
        return optimization < 0 ? D3DCOMPILE_SKIP_OPTIMIZATION
             : optimization == 0 ? D3DCOMPILE_OPTIMIZATION_LEVEL0
             : optimization == 1 ? D3DCOMPILE_OPTIMIZATION_LEVEL1
             : optimization == 2 ? D3DCOMPILE_OPTIMIZATION_LEVEL2
                                 : D3DCOMPILE_OPTIMIZATION_LEVEL3;
    }
    // Compiled bytecode is cached on disk, keyed by the translated source, profile and
    // flags, so a translator change never reuses stale code.
    static std::filesystem::path compiledCachePath(const std::string& hlsl, const char* profile, UINT flags) {
        uint64_t sourceHash = 1469598103934665603ull;
        for (const char c : hlsl) sourceHash = (sourceHash ^ uint8_t(c)) * 1099511628211ull;
        sourceHash = (sourceHash ^ flags) * 1099511628211ull;
        char cacheName[64];
        snprintf(cacheName, sizeof(cacheName), "%s_%016llX.dxbc", profile, (unsigned long long)sourceHash);
        return shaderCacheDirectory() / cacheName;
    }

    static std::filesystem::path shaderCacheDirectory() {
        static const std::filesystem::path directory = [] {
            auto path = userDirectory() / "shadercache";
            std::error_code error;
            std::filesystem::create_directories(path, error);
            return path;
        }();
        return directory;
    }

    // Called on the command processor thread when a draw needs a shader that has
    // never been requested: the command processor queues the shaders of the
    // commands still ahead of it, so first-use compiles run in parallel instead
    // of one draw at a time.
    std::function<void()> shaderMissHandler;
    uint64_t prefetchedShaders = 0;

    static unsigned shaderWorkerCount() {
        // LOLLIPOP_SHADER_THREADS overrides the pool size (diagnostics/benchmarks).
        char value[8]{};
        if (GetEnvironmentVariableA("LOLLIPOP_SHADER_THREADS", value, sizeof(value)) && atoi(value) > 0)
            return unsigned(std::clamp(atoi(value), 1, 32));
        const unsigned cores = (std::max)(std::thread::hardware_concurrency(), 2u);
        return std::clamp(cores * 3 / 4, 2u, 12u);
    }

    void startShaderWorkers() {
        if (!shaderWorkers.empty()) return;
        const unsigned count = shaderWorkerCount();
        // LOLLIPOP_UPGRADE_THREADS: workers that may run optimized recompiles at once.
        char limit[8]{};
        upgradeLimit = GetEnvironmentVariableA("LOLLIPOP_UPGRADE_THREADS", limit, sizeof(limit))
                           ? unsigned(std::clamp(atoi(limit), 1, 32))
                           : (std::min)(2u, count > 2 ? count - 2 : 1u);
        preloadLimit = (std::max)(1u, count / 2);
        logf("[d3d11] %u shader compiler threads", count);
        for (unsigned i = 0; i < count; ++i) shaderWorkers.emplace_back([this] { shaderWorker(); });
        for (auto& worker : shaderWorkers) worker.detach();
    }

    // Queues every cached translation of this translator version (see preloaded).
    void startPreload() {
        static const bool enabled = [] {
            char value[8]{};
            return !(GetEnvironmentVariableA("LOLLIPOP_PRELOAD_SHADERS", value, sizeof(value)) && value[0] == '0');
        }();
        if (!enabled || std::getenv("LOLLIPOP_SYNC_SHADERS")) return;
        struct File {
            std::filesystem::file_time_type time;
            uint64_t hash;
            xenos::ShaderType type;
        };
        std::vector<File> files;
        const std::string suffix = std::string("_") + kShaderTranslatorFingerprint + ".translation";
        std::error_code error;
        for (std::filesystem::directory_iterator it(shaderCacheDirectory(), error), end; !error && it != end;
             it.increment(error)) {
            const std::string name = it->path().filename().string();
            // <type>_<hash>_<fingerprint>.translation
            if (name.size() != 2 + 16 + suffix.size() || name[1] != '_' ||
                name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0 || (name[0] != '0' && name[0] != '1'))
                continue;
            char* parsedEnd = nullptr;
            const uint64_t hash = strtoull(name.c_str() + 2, &parsedEnd, 16);
            if (parsedEnd != name.c_str() + 18) continue;
            std::error_code timeError;
            files.push_back({it->last_write_time(timeError), hash, xenos::ShaderType(name[0] - '0')});
        }
        if (files.empty()) return;
        std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.time > b.time; });
        startShaderWorkers();
        preloadStart = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(shaderJobMutex);
            for (const File& file : files) {
                auto& item = preloaded[file.hash];
                if (item.entry) continue;
                item.entry = std::make_unique<CompiledShader>();
                item.type = file.type;
                ShaderJob job{file.hash, file.type, {}, item.entry.get()};
                job.preload = true;
                preloadJobs.push_back(std::move(job));
            }
        }
        shaderJobReady.notify_all();
        logf("[d3d11] preloading %zu cached shaders", files.size());
    }

    void runPreload(ShaderJob& job) {
        char name[112];
        snprintf(name, sizeof(name), "%u_%016llX_%.64s.translation", unsigned(job.type), (unsigned long long)job.hash,
                 kShaderTranslatorFingerprint);
        uint64_t check = 1469598103934665603ull;
        if (readTranslationWords(shaderCacheDirectory() / name, kShaderTranslatorFingerprint, job.type, job.words))
            for (const uint32_t word : job.words) check = (check ^ word) * 1099511628211ull;
        if (job.words.empty() || check != job.hash) {
            // Unreadable cache file: the guest's own copy if it has been loaded by now.
            const auto* words = shaderSource(job.hash);
            job.words = words ? *words : std::vector<uint32_t>();
        }
        if (!job.words.empty())
            build(job.hash, job.type, job.words, *job.entry);
        else
            job.entry->failed = true;  // dropped if a draw asks for it later (takePreloaded)
        job.entry->done.store(true, std::memory_order_release);
        job.entry->done.notify_all();
    }

    // A draw or the lookahead asks for hash: the preloaded entry, if any (its job
    // moves to the normal queue when no worker has started it).
    std::unique_ptr<CompiledShader> takePreloaded(uint64_t hash, xenos::ShaderType type) {
        std::lock_guard lock(shaderJobMutex);
        auto found = preloaded.find(hash);
        if (found == preloaded.end()) return nullptr;
        if (found->second.type != type) return nullptr;
        auto entry = std::move(found->second.entry);
        preloaded.erase(found);
        const bool done = entry->done.load(std::memory_order_acquire);
        if (done && entry->failed) return nullptr;  // e.g. an unreadable cache file
        for (auto it = preloadJobs.begin(); !done && it != preloadJobs.end(); ++it) {
            if (it->entry != entry.get()) continue;
            ShaderJob job = std::move(*it);
            preloadJobs.erase(it);
            shaderJobs.push_back(std::move(job));  // still a preload job: reads its words itself
            shaderJobReady.notify_one();
            break;
        }
        ++preloadHits;
        return entry;
    }

    CompiledShader* shader(uint64_t hash, xenos::ShaderType type, bool prefetch = false) {
        auto& slot = shaderCache[hash];
        if (!slot && !preloaded.empty()) {
            if ((slot = takePreloaded(hash, type))) {
                if (!slot->done.load(std::memory_order_acquire) && !prefetch && shaderMissHandler) shaderMissHandler();
                return slot.get();
            }
        }
        if (!slot) {
            slot = std::make_unique<CompiledShader>();
            const auto* words = shaderSource(hash);
            if (!words) {
                slot->failed = true;
                slot->done = true;
                return nullptr;
            }
            static const bool synchronous = [] {
                char value[8]{};
                return GetEnvironmentVariableA("LOLLIPOP_SYNC_SHADERS", value, sizeof(value)) && value[0] == '1';
            }();
            if (synchronous) {
                build(hash, type, *words, *slot);
                slot->done = true;
            } else {
                startShaderWorkers();
                {
                    std::lock_guard lock(shaderJobMutex);
                    shaderJobs.push_back({hash, type, *words, slot.get()});
                }
                shaderJobReady.notify_one();
                if (prefetch) {
                    ++prefetchedShaders;
                    LC_TRACE("compile", "[d3d11] prefetching %s shader %016llX",
                             type == xenos::ShaderType::Pixel ? "pixel" : "vertex", (unsigned long long)hash);
                } else if (shaderMissHandler) {
                    shaderMissHandler();
                }
            }
        }
        return slot.get();
    }

    // Takes entry's job off the queue if no worker has started it, so a draw that
    // needs a shader never waits behind prefetched ones.
    bool stealShaderJob(CompiledShader& entry, ShaderJob& job) {
        std::lock_guard lock(shaderJobMutex);
        for (auto it = shaderJobs.begin(); it != shaderJobs.end(); ++it) {
            if (it->entry != &entry) continue;
            job = std::move(*it);
            shaderJobs.erase(it);
            return true;
        }
        return false;
    }

    // After a quick build: the optimized compile waits in the upgrade queue.
    void queueUpgrade(ShaderJob& job) {
        if (!job.entry->quick) return;
        job.upgrade = true;
        {
            std::lock_guard lock(shaderJobMutex);
            upgradeJobs.push_back(std::move(job));
        }
        shaderJobReady.notify_one();
    }

    // The shaped effect mask variant of a pixel shader (built on a worker; until it is ready
    // the draw keeps the original).
    std::map<std::pair<uint64_t, int>, std::unique_ptr<CompiledShader>> maskVariants;
    std::set<std::pair<uint64_t, int>> maskVariantsReported;  // logged once each
    CompiledShader* maskVariant(uint64_t hash, int kind) {
        auto& slot = maskVariants[{hash, kind}];
        if (!slot) {
            slot = std::make_unique<CompiledShader>();
            const auto* words = shaderSource(hash);
            if (!words) {
                slot->failed = true;
                slot->done = true;
                return nullptr;
            }
            startShaderWorkers();
            {
                std::lock_guard lock(shaderJobMutex);
                ShaderJob job{hash, xenos::ShaderType::Pixel, *words, slot.get()};
                job.maskVariant = kind;
                shaderJobs.push_back(std::move(job));
            }
            shaderJobReady.notify_one();
            return nullptr;
        }
        if (!slot->done.load(std::memory_order_acquire)) return nullptr;
        if (maskVariantsReported.insert({hash, kind}).second)
            logf("[d3d11] ps %016llX variant %d %s", (unsigned long long)hash, kind,
                 slot->failed || !slot->pixel ? "FAILED (the original is used)" : "ready");
        if (slot->failed || !slot->pixel) return nullptr;
        return slot.get();
    }

    // A draw that may be skipped for a few frames (draw()): blending on RT0, color written,
    // no depth write, no stencil.
    std::atomic<uint64_t> effectsDrawnLate{0};
    bool lateDrawAllowed() const {
        const uint32_t depthControl = reg(reg::RB_DEPTHCONTROL);
        if (depthControl & 5) return false;  // stencil enabled or depth written
        if (!(reg(reg::RB_COLOR_MASK) & 0xF)) return false;
        const uint32_t blend = reg(reg::RB_BLENDCONTROL0);
        const uint32_t source = blend & 0x1F, operation = (blend >> 5) & 7, destination = (blend >> 8) & 0x1F;
        return !(source == 1 && destination == 0 && operation == 0);  // ONE, ZERO, ADD: opaque
    }

    CompiledShader* readyShader(CompiledShader* pending, uint64_t hash) {
        if (!pending) return nullptr;
        CompiledShader& entry = *pending;
        // A draw is not optional while its shader compiles: skipping fullscreen
        // passes can present a black frame, and skipping geometry corrupts depth.
        // Wait only on first use; ready cache entries retain the cheap fast path.
        if (!entry.done.load(std::memory_order_acquire)) {
            const auto waitStart = std::chrono::steady_clock::now();
            LC_TRACE("compile", "[d3d11] waiting for required shader %016llX", (unsigned long long)hash);
            if (ShaderJob job; stealShaderJob(entry, job)) {
                if (job.preload) {
                    runPreload(job);
                } else {
                    build(job.hash, job.type, job.words, entry, quickShaders() ? BuildMode::Quick : BuildMode::Normal);
                    entry.done.store(true, std::memory_order_release);
                    entry.done.notify_all();
                    queueUpgrade(job);
                }
            }
            entry.done.wait(false, std::memory_order_acquire);
            addTime(hostTime[6], waitStart);
            LC_TRACE("compile", "[d3d11] shader wait %016llX %.2f ms", (unsigned long long)hash,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count());
        }
        if (entry.upgradeReady.load(std::memory_order_acquire)) {
            entry.upgradeReady.store(false, std::memory_order_relaxed);
            if (entry.upgradePixel) {
                release(entry.pixel);
                entry.pixel = std::exchange(entry.upgradePixel, nullptr);
            }
            if (entry.upgradeVertex) {
                release(entry.vertex);
                entry.vertex = std::exchange(entry.upgradeVertex, nullptr);
                entry.useTemplate = false;  // its constants stay alive: they may still be bound
            }
            entry.quick = false;
            LC_TRACE("compile", "[d3d11] optimized shader %016llX swapped in", (unsigned long long)hash);
        }
        if (entry.failed) return nullptr;
        return &entry;
    }

    // ---- Vertex shader templates (xenos/vertex_templates.h) -------------------------
    // The disc's vertex shaders, written by shader preparation (XenosBackend::
    // saveVertexTemplates), indexed by templateKey. Loaded at the first vertex shader miss.
    static std::filesystem::path vertexTemplatesPath() { return shaderCacheDirectory() / "vertex_templates.bin"; }
    std::once_flag vertexTemplatesLoaded;
    std::unordered_multimap<uint64_t, std::vector<uint32_t>> vertexTemplates;
    std::atomic<uint64_t> templateHits{0}, templateMisses{0};

    void loadVertexTemplates() {
        std::FILE* file = _wfopen(vertexTemplatesPath().c_str(), L"rb");
        if (!file) return;
        uint32_t header[2] = {};
        if (std::fread(header, 4, 2, file) == 2 && header[0] == kVertexTemplatesMagic) {
            for (uint32_t i = 0; i < header[1]; ++i) {
                uint32_t count = 0;
                if (std::fread(&count, 4, 1, file) != 1 || count > 0x10000) break;
                std::vector<uint32_t> words(count);
                if (std::fread(words.data(), 4, count, file) != count) break;
                const uint64_t key = xenos::templateKey(words);
                vertexTemplates.emplace(key, std::move(words));
            }
        }
        std::fclose(file);
        logf("[d3d11] %zu vertex shader templates", vertexTemplates.size());
    }

    // A first-use vertex shader the game derived from a prepared template: the template's
    // compiled code with this shader's constants, while the shader's own code compiles
    // (entry.quick: the upgrade queue). False when there is no prepared match.
    bool buildFromTemplate(uint64_t hash, const std::vector<uint32_t>& words, const xenos::ShaderInfo& info,
                           CompiledShader& entry) {
        static const bool enabled = [] {
            char value[8]{};
            return !(GetEnvironmentVariableA("LOLLIPOP_VS_TEMPLATES", value, sizeof(value)) && value[0] == '0');
        }();
        if (!enabled) return false;
        std::call_once(vertexTemplatesLoaded, [this] { loadVertexTemplates(); });
        if (vertexTemplates.empty()) return false;
        const auto start = std::chrono::steady_clock::now();
        const auto [first, last] = vertexTemplates.equal_range(xenos::templateKey(words));
        for (auto it = first; it != last; ++it) {
            xenos::TemplateConstants constants;
            if (!xenos::deriveTemplateConstants(it->second, words, info.vertexFetchConstants, constants)) continue;
            xenos::TranslateOptions options;
            options.vertexTemplate = true;
            const auto translated = xenos::translate(xenos::decode(xenos::ShaderType::Vertex, it->second), options);
            if (!translated.error.empty()) continue;
            const auto translatedAt = std::chrono::steady_clock::now();
            const auto path = compiledCachePath(translated.hlsl, "vs_5_0", compileFlags());
            std::vector<char> code;
            if (std::FILE* file = _wfopen(path.c_str(), L"rb")) {
                std::fseek(file, 0, SEEK_END);
                const long size = std::ftell(file);
                std::fseek(file, 0, SEEK_SET);
                if (size > 0) {
                    code.resize(size_t(size));
                    if (std::fread(code.data(), 1, code.size(), file) != code.size()) code.clear();
                }
                std::fclose(file);
            }
            if (code.empty()) continue;  // this template was not prepared
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = sizeof(constants);
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            const D3D11_SUBRESOURCE_DATA data{&constants, 0, 0};
            if (FAILED(device->CreateBuffer(&desc, &data, &entry.templateConstants))) return false;
            const auto readAt = std::chrono::steady_clock::now();
            const auto bytes = xenos::withNops(code.data(), code.size(), driverNonce());
            if (FAILED(device->CreateVertexShader(bytes.data(), bytes.size() * 4, nullptr, &entry.vertex))) {
                release(entry.templateConstants);
                return false;
            }
            auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            LC_TRACE("compile", "[d3d11] template steps: match+translate %.1f ms, read %.1f ms, create %.1f ms, %zu bytes",
                     ms(start, translatedAt), ms(translatedAt, readAt), ms(readAt, std::chrono::steady_clock::now()),
                     code.size());
            entry.useTemplate = true;
            // The shader's own code follows through the upgrade queue. LOLLIPOP_VS_TEMPLATES=only
            // keeps the template (testing it against the shader's own code).
            static const bool only = [] {
                char value[8]{};
                return GetEnvironmentVariableA("LOLLIPOP_VS_TEMPLATES", value, sizeof(value)) && value[0] == 'o';
            }();
            entry.quick = !only;
            ++templateHits;
            LC_TRACE("compile", "[d3d11] vertex shader %016llX from a template in %.2f ms", (unsigned long long)hash,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            return true;
        }
        ++templateMisses;
        LC_TRACE("compile", "[d3d11] vertex shader %016llX: no prepared template", (unsigned long long)hash);
        return false;
    }

    // LOLLIPOP_QUICK_SHADERS=0 turns the unoptimized first-use tier off.
    // LOLLIPOP_DXBC_EMIT=0: first-use shaders compile with FXC instead of being emitted
    // as bytecode directly (xenos/dxbc_emitter.h); =only keeps the emitted code for the whole
    // session (no optimized upgrade), to compare screenshots against =0.
    static int emitShaders() {
        static const int value = [] {
            char setting[8]{};
            // vkd3d ignores optimization flags, so an "optimized" upgrade is the same code compiled
            // again (and new pipelines in DXVK): Linux keeps the emitted code.
#ifdef _WIN32
            if (!GetEnvironmentVariableA("LOLLIPOP_DXBC_EMIT", setting, sizeof(setting))) return 1;
#else
            if (!GetEnvironmentVariableA("LOLLIPOP_DXBC_EMIT", setting, sizeof(setting))) return 2;
#endif
            return setting[0] == '0' ? 0 : std::strcmp(setting, "only") == 0 ? 2 : 1;
        }();
        return value;
    }

    static bool quickShaders() {
        static const bool value = [] {
            char setting[8]{};
#ifdef _WIN32
            return !(GetEnvironmentVariableA("LOLLIPOP_QUICK_SHADERS", setting, sizeof(setting)) && setting[0] == '0');
#else
            return GetEnvironmentVariableA("LOLLIPOP_QUICK_SHADERS", setting, sizeof(setting)) && setting[0] == '1';
#endif
        }();
        return value;
    }

    // Translates and compiles one shader into entry (any thread: the D3D11 device
    // is thread-safe for resource creation).
    // Shader object creation, timed: LOLLIPOP_TRACE=compile logs creates over 10 ms with how
    // many others were in flight (the driver compiles to GPU code here).
    static uint32_t driverNonce() {
        static const uint32_t nonce = [] {
            const char* value = std::getenv("LOLLIPOP_DRIVER_NONCE");
            return value ? uint32_t(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        return nonce;
    }
    std::atomic<int> createsInFlight{0};
    template <class Create>
    HRESULT timedCreate(const char* what, uint64_t hash, size_t bytes, Create&& create) {
        const int others = createsInFlight.fetch_add(1, std::memory_order_relaxed);
        const auto start = std::chrono::steady_clock::now();
        const HRESULT result = create();
        createsInFlight.fetch_sub(1, std::memory_order_relaxed);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        static const bool every = traceEnabled("creates");  // every create, for comparisons
        if (ms > 10.0 || every)
            LC_TRACE(every ? "creates" : "compile", "[d3d11] slow create %s %016llX %.1f ms, %zu bytes, %d other creates in flight", what,
                     (unsigned long long)hash, ms, bytes, others);
        return result;
    }

    void build(uint64_t hash, xenos::ShaderType type, const std::vector<uint32_t>& words, CompiledShader& entry,
               BuildMode mode = BuildMode::Normal, int maskVariant = 0) {
        const auto translateStart = std::chrono::steady_clock::now();
        char translatedName[112];
        snprintf(translatedName, sizeof(translatedName), "%u_%016llX_%.64s.translation",
                 unsigned(type), (unsigned long long)hash, kShaderTranslatorFingerprint);
        const auto translatedPath = shaderCacheDirectory() / translatedName;
        // Translation-time diagnostics must participate in validation as well.
        // Shader output overrides below are applied after this cache is loaded.
        static const std::string translationFingerprint = [] {
            std::string value = kShaderTranslatorFingerprint;
            char noForward[8]{};
            if (GetEnvironmentVariableA("LOLLIPOP_NO_FORWARD_CF", noForward, sizeof(noForward)) && noForward[0] == '1')
                value += "-no-forward-cf";
            return value;
        }();
        xenos::TranslatedShader translated;
        const bool translationHit = loadTranslation(translatedPath, translationFingerprint, type, words, translated);
        if (!translationHit) {
            translated = xenos::translate(xenos::decode(type, words));
            saveTranslation(translatedPath, translationFingerprint, type, words, translated);
        }
        LC_TRACE("compile", "[d3d11] translation %s %016llX %.2f ms", translationHit ? "hit" : "miss",
                 (unsigned long long)hash,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - translateStart).count());
        if (mode != BuildMode::Upgrade) entry.info = translated.info;  // the upgrade shares the entry in use
        // LOLLIPOP_PS_OVERRIDE=<hash>=<hlsl> replaces that pixel shader's color output, e.g. r[6].
        static const std::string override = [] {
            char value[256]{};
            return GetEnvironmentVariableA("LOLLIPOP_PS_OVERRIDE", value, sizeof(value)) ? std::string(value) : std::string();
        }();
        if (type == xenos::ShaderType::Pixel && !override.empty()) {
            char prefix[20];
            snprintf(prefix, sizeof(prefix), "%016llX=", (unsigned long long)hash);
            const size_t at = translated.hlsl.find("    // Fixed-function alpha test");
            if (override.rfind(prefix, 0) == 0 && at != std::string::npos)
                // A leading '!' assigns all four components (alpha included).
                translated.hlsl.insert(at, override[17] == '!'
                                               ? "    oC[0] = " + override.substr(18) + ";\n"
                                               : "    oC[0] = float4((" + override.substr(17) + ").xyz, 1.0);\n");
        }
        if (type == xenos::ShaderType::Pixel && maskVariant >= 1000) {
            // Scene haze (variant 1000 + percent): the stages' HDR composites lerp from the
            // half-size blurred scene (fetch 2, its alpha the sharp weight) to the full scene;
            // move that weight toward 1.
            const size_t sample = translated.hlsl.find("t2.Sample(");
            const size_t at = sample == std::string::npos ? sample : translated.hlsl.find(".w = texel.w;", sample);
            if (at != std::string::npos && at >= 2) {
                const size_t regStart = translated.hlsl.rfind(' ', at) + 1;
                const std::string reg = translated.hlsl.substr(regStart, at - regStart);
                char line[96];
                snprintf(line, sizeof(line), " %s.w = 1.0 - (1.0 - saturate(%s.w)) * %.2f;", reg.c_str(), reg.c_str(),
                         (maskVariant - 1000) / 100.0);
                translated.hlsl.insert(at + 13, line);
            }
        } else if (type == xenos::ShaderType::Pixel && maskVariant) {
            // Shaped effect mask: the second target's value (the sharp mask, blended with MAX)
            // only where the sprite shows. 1: additive sprite (its brightness), 2: alpha blended.
            const size_t at = translated.hlsl.find("    [unroll] for (uint target = 0; target < 4; ++target) oC[target] *= exp2");
            if (at != std::string::npos)
                translated.hlsl.insert(at, maskVariant == 2
                    ? "    oC[1] *= saturate(oC[0].w * 2.0);\n"
                    : "    oC[1] *= saturate(max(max(oC[0].x, oC[0].y), oC[0].z) * 4.0);\n");
        }
        if (translated.info.memexport)
            logf("[d3d11] shader %016llX (%s) uses memexport", (unsigned long long)hash,
                 type == xenos::ShaderType::Pixel ? "ps" : "vs");
        if (!translated.error.empty())
            logf("[d3d11] shader %016llX: %s (translated anyway)", (unsigned long long)hash, translated.error.c_str());
        // LOLLIPOP_DUMP_SHADERS=<dir>: writes each translated shader as <dir>/<hash>.vs/.ps.hlsl.
        static const std::wstring dumpDirectory = [] {
            wchar_t value[MAX_PATH]{};
            return GetEnvironmentVariableW(L"LOLLIPOP_DUMP_SHADERS", value, MAX_PATH) ? std::wstring(value) : std::wstring();
        }();
        if (!dumpDirectory.empty()) {
            wchar_t name[40];
            swprintf(name, 40, L"/%016llX.%ls.hlsl", (unsigned long long)hash, type == xenos::ShaderType::Pixel ? L"ps" : L"vs");
            if (std::FILE* file = _wfopen((dumpDirectory + name).c_str(), L"wb")) {
                std::fwrite(translated.hlsl.data(), 1, translated.hlsl.size(), file);
                std::fclose(file);
            }
        }
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        const bool pixel = type == xenos::ShaderType::Pixel;
        const char* profile = pixel ? "ps_5_0" : "vs_5_0";
        const UINT flags = compileFlags();
        const auto cachePath = compiledCachePath(translated.hlsl, profile, flags);
        if (std::FILE* file = _wfopen(cachePath.c_str(), L"rb")) {
            std::fseek(file, 0, SEEK_END);
            const long size = std::ftell(file);
            std::fseek(file, 0, SEEK_SET);
            if (size > 0 && SUCCEEDED(D3DCreateBlob(size_t(size), &code)) &&
                std::fread(code->GetBufferPointer(), 1, size_t(size), file) != size_t(size))
                release(code);
            std::fclose(file);
        }
        LC_TRACE("compile", "[d3d11] %s %s shader %016llX (%zu cached)", code ? "loading" : "compiling",
                 pixel ? "pixel" : "vertex", (unsigned long long)hash, size_t(0));
        struct CompileTimer {
            std::chrono::steady_clock::time_point start;
            uint64_t hash;
            ~CompileTimer() {
                LC_TRACE("compile", "[d3d11] shader %016llX ready in %.0f ms", (unsigned long long)hash,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            }
        } compileTimer{translateStart, hash}; // Include translation and disk reads, not only FXC/device creation.
        bool recovered = false;
        // A vertex shader with a prepared template runs the template code first.
        if (!code && mode == BuildMode::Quick && !pixel && !translated.info.memexport &&
            buildFromTemplate(hash, words, translated.info, entry))
            return;
        // First use of an uncached shader: bytecode emitted straight from the microcode
        // (well under a millisecond), until FXC's optimized compile replaces it.
        if (!code && mode == BuildMode::Quick && emitShaders() && override.empty() && !translated.info.memexport) {
            const auto emitStart = std::chrono::steady_clock::now();
            const xenos::DxbcShader emitted = xenos::emitDxbc(xenos::decode(type, words), translated);
            const char* kind = pixel ? "pixel" : "vertex";
            if (!emitted.code.empty()) {
                const size_t size = emitted.code.size() * 4;
                const HRESULT result = timedCreate(pixel ? "emitted ps" : "emitted vs", hash, size, [&] {
                    return pixel ? device->CreatePixelShader(emitted.code.data(), size, nullptr, &entry.pixel)
                                 : device->CreateVertexShader(emitted.code.data(), size, nullptr, &entry.vertex);
                });
                if (SUCCEEDED(result)) {
                    entry.quick = emitShaders() == 1;
                    LC_TRACE("compile", "[d3d11] %s shader %016llX (%s) emitted in %.2f ms", kind, (unsigned long long)hash, emitted.shape,
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - emitStart).count());
                    return;
                }
                logf("[d3d11] emitted %s shader %016llX rejected by device: %08X", kind, (unsigned long long)hash,
                     unsigned(result));
            } else {
                LC_TRACE("compile", "[d3d11] %s shader %016llX not emitted: %s", kind, (unsigned long long)hash,
                         emitted.error.c_str());
            }
        }
        if (!code && mode == BuildMode::Quick) {
            // Not cached: an unoptimized compile now (about half the time), the optimized
            // one later on a worker. Quick code is never written to the disk cache.
            if (SUCCEEDED(compileShader(translated.hlsl.data(), translated.hlsl.size(), profile,
                                        D3DCOMPILE_SKIP_OPTIMIZATION, &code, &errors, recovered)))
                entry.quick = true;
            else
                release(errors);  // the optimized compile below reports the error
        }
        if (!code &&
            SUCCEEDED(compileShader(translated.hlsl.data(), translated.hlsl.size(), profile, flags, &code, &errors, recovered))) {
            if (recovered) logf("[d3d11] shader %016llX recovered from FXC internal error without optimization", (unsigned long long)hash);
            if (std::FILE* file = _wfopen(cachePath.c_str(), L"wb")) {
                std::fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), file);
                std::fclose(file);
            }
        }
        if (mode == BuildMode::Upgrade) {
            // Replacement objects only: the entry in use belongs to the command processor.
            if (code) {
                const auto bytecode = xenos::withNops(code->GetBufferPointer(), code->GetBufferSize(), driverNonce());
                const size_t size = bytecode.size() * 4;
                timedCreate(pixel ? "upgrade ps" : "upgrade vs", hash, size, [&] {
                    return pixel ? device->CreatePixelShader(bytecode.data(), size, nullptr, &entry.upgradePixel)
                                 : device->CreateVertexShader(bytecode.data(), size, nullptr, &entry.upgradeVertex);
                });
            }
            if (entry.upgradePixel || entry.upgradeVertex) entry.upgradeReady.store(true, std::memory_order_release);
            release(code);
            release(errors);
            return;
        }
        if (!code) {
            logf("[d3d11] shader %016llX failed to compile: %s", (unsigned long long)hash,
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            entry.failed = true;
        } else if (pixel) {
            const auto bytecode = xenos::withNops(code->GetBufferPointer(), code->GetBufferSize(), driverNonce());
            const HRESULT result = timedCreate(entry.quick ? "fxc-quick ps" : "fxc ps", hash, bytecode.size() * 4, [&] {
                return device->CreatePixelShader(bytecode.data(), bytecode.size() * 4, nullptr, &entry.pixel);
            });
            entry.failed = FAILED(result);
            if (entry.failed) logf("[d3d11] pixel shader %016llX rejected by device: %08X", (unsigned long long)hash, unsigned(result));
        } else {
            const auto bytecode = xenos::withNops(code->GetBufferPointer(), code->GetBufferSize(), driverNonce());
            const HRESULT result = timedCreate(entry.quick ? "fxc-quick vs" : "fxc vs", hash, bytecode.size() * 4, [&] {
                return device->CreateVertexShader(bytecode.data(), bytecode.size() * 4, nullptr, &entry.vertex);
            });
            entry.failed = FAILED(result);
            if (entry.failed) logf("[d3d11] vertex shader %016llX rejected by device: %08X", (unsigned long long)hash, unsigned(result));
            char probe[32]{};
            if (GetEnvironmentVariableA("LOLLIPOP_PROBE_VS", probe, sizeof(probe)) && strtoull(probe, nullptr, 16) == hash) {
                // LOLLIPOP_PROBE_TEXCOORD=<n>: capture interpolator n instead of t0.
                static const UINT probeTexcoord = [] {
                    char value[8]{};
                    return GetEnvironmentVariableA("LOLLIPOP_PROBE_TEXCOORD", value, sizeof(value)) ? UINT(atoi(value)) : 0u;
                }();
                const D3D11_SO_DECLARATION_ENTRY declaration[] = {{0, "SV_Position", 0, 0, 4, 0},
                                                                  {0, "TEXCOORD", probeTexcoord, 0, 4, 0}};
                const UINT stride = 32;
                device->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(), declaration, 2,
                                                             &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
                                                             &entry.streamOut);
            }
        }
        release(code);
        release(errors);
    }

    // ---- Resolution scaling ----------------------------------------------------------
    // Host render targets and resolved textures are renderScale times the guest
    // size; guest coordinates are scaled only where they meet host resources.
    // Fractional at 1.5 (1080p): guest coordinates round to host pixels the same way
    // everywhere, so neighboring rectangles (tiles, resolves) still meet exactly.
    // Ultrawide (host/aspect.h): horizontally everything is wideFactor times wider still, so the
    // game's wider camera aspect lands on square host pixels (2D: squeezeX below).
    const float renderScale = std::clamp(host::settings().resolutionScale, 1.0f, 4.0f);
    const float wideFactor = host::wideFactor();
    const float renderScaleX = renderScale * wideFactor;
    LONG scaledX(LONG value) const { return LONG(std::lround(double(value) * renderScaleX)); }
    UINT scaledX(UINT value) const { return UINT(std::lround(double(value) * renderScaleX)); }
    LONG scaledY(LONG value) const { return LONG(std::lround(double(value) * renderScale)); }
    UINT scaledY(UINT value) const { return UINT(std::lround(double(value) * renderScale)); }
    D3D11_RECT scaled(const D3D11_RECT& rect) const {
        return {scaledX(rect.left), scaledY(rect.top), scaledX(rect.right), scaledY(rect.bottom)};
    }

    // ---- MSAA override -----------------------------------------------------------------
    // [graphics] msaa (applied at start): the host sample count of the title's 2x targets.
    // Target keys and guest sizes keep the title's count (the 640x1024 tile layout depends
    // on it). Every format a target can have must support the count, else it halves.
    const uint32_t msaaSamples = validatedMsaa();
    uint32_t validatedMsaa() const {
        uint32_t samples = uint32_t(host::settings().msaa);
        // The 640-pitch tiles are 640x1024 times the scale squared: at scale 3, 8x D32S8X24
        // depth alone takes about 380 MB.
        if (renderScale >= 3) samples = (std::min)(samples, 4u);
        static const DXGI_FORMAT formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM,
                                              DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT,
                                              DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
                                              DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
        auto supported = [&](uint32_t count) {
            for (const DXGI_FORMAT format : formats) {
                UINT levels = 0;
                if (FAILED(device->CheckMultisampleQualityLevels(format, count, &levels)) || !levels) return false;
            }
            return true;
        };
        for (; samples > 2; samples /= 2) {
            if (supported(samples)) break;
            logf("[d3d11] %ux MSAA is not supported for every target format", samples);
        }
        // 2x is optional in Vulkan (DXVK on lavapipe has 1x and 4x only): 4x, else none.
        if (samples == 2 && !supported(2)) {
            samples = supported(4) ? 4 : 1;
            logf("[d3d11] 2x MSAA is not supported for every target format");
        }
        if (samples != 2) logf("[d3d11] %ux MSAA for the title's 2x targets", samples);
        return samples;
    }

    // ---- Render targets (EDRAM) --------------------------------------------------
    // Each distinct EDRAM base/pitch/format/samples is a host render target.
    struct RenderTarget {
        ID3D11Texture2D* texture = nullptr;
        ID3D11RenderTargetView* color = nullptr;
        ID3D11DepthStencilView* depth = nullptr;
        // Single-sample copy used by resolves of multisampled targets.
        ID3D11Texture2D* resolveScratch = nullptr;
        ID3D11ShaderResourceView* resolveScratchView = nullptr;
        ID3D11ShaderResourceView* multisampleView = nullptr;  // color targets with host MSAA
        ID3D11ShaderResourceView* view = nullptr;  // single-sample targets only
        ID3D11ShaderResourceView* depthView = nullptr;  // depth targets (multisampled or not)
        UINT width = 0, height = 0, samples = 1;
        bool nativeLookup = false;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, bool>, RenderTarget> renderTargets;
    std::map<std::pair<uint32_t, uint32_t>, RenderTarget*> packedColorOwners;
    bool applyColorAlias = true;
    bool nativeShadowMaps = false;  // diagnostic experiment; not established as the fire artifact's cause
    DepthStencilClear rectangleDepthClear;

    void synchronizePackedColor(RenderTarget& target, uint32_t base, uint32_t pitch, uint32_t format) {
        if (!applyColorAlias || target.samples != 1 || (format != 2 && format != 3) || !colorAliasShader) return;
        auto& owner = packedColorOwners[{base, pitch}];
        if (owner && owner != &target && owner->view) {
            // UE3 resolves the HDR scene through its UNORM10 bit view, then
            // writes distortion through that view before returning to 7e3.
            // A numeric copy would clamp HDR; independent textures lose writes.
            const uint32_t constants[4] = {format == 3 ? 1u : 0u, 0, 0, 0};
            writeBuffer(copyConstants, constants, sizeof(constants));
            context->OMSetRenderTargets(1, &target.color, nullptr);
            const D3D11_VIEWPORT viewport{0, 0, float(scaledX(target.width)), float(scaledY(target.height)), 0, 1};
            context->RSSetViewports(1, &viewport);
            context->RSSetState(nullptr);
            context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context->OMSetDepthStencilState(nullptr, 0);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(copyVertexShader, nullptr, 0);
            context->GSSetShader(nullptr, nullptr, 0);
            context->PSSetShader(colorAliasShader, nullptr, 0);
            context->PSSetShaderResources(0, 1, &owner->view);
            context->PSSetConstantBuffers(0, 1, &copyConstants);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            context->PSSetShaderResources(0, 1, &none);
            forgetBoundState();
            if (traceFrame()) logf("[draw] packed color alias base %u pitch %u -> format %u", base, pitch, format);
        }
        owner = &target;
    }

    RenderTarget* renderTarget(uint32_t base, uint32_t pitch, uint32_t format, uint32_t samples, bool isDepth) {
        if (!pitch) return nullptr;
        // Formats that share their EDRAM layout share the host target: 2_10_10_10_FLOAT_AS_16_16_16_16
        // (12) is 2_10_10_10_FLOAT (3), 2_10_10_10_AS_10_10_10_10 (10) is 2_10_10_10 (2). UE3 draws
        // one scene through both.
        if (!isDepth && format == 12) format = 3;
        if (!isDepth && format == 10) format = 2;
        auto& target = renderTargets[{base, pitch, format, samples, isDepth}];
        if (target.texture) {
            if (!isDepth) synchronizePackedColor(target, base, pitch, format);
            return &target;
        }
        // EDRAM is 2048 tiles of 80x16 samples. Size every target of a given pitch
        // and sample count alike: D3D11 needs color and depth bindings to match.
        const uint32_t tilesPerRow = (pitch + 79) / 80;
        const uint32_t height = (std::min)(2048u, 2048 / tilesPerRow * 16);
        D3D11_TEXTURE2D_DESC desc{};
        const uint32_t guestHeight = (std::max)(16u, height / (samples >= 2 ? 2 : 1));
        const uint32_t hostSamples = samples == 2 ? msaaSamples : samples;
        desc.Width = scaledX(UINT(pitch));
        desc.Height = scaledY(UINT(guestHeight));
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = hostSamples;
        desc.Usage = D3D11_USAGE_DEFAULT;
        if (isDepth) {
            // Typeless so depth resolves can read it.
            desc.Format = format ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
            desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        } else {
            desc.Format = colorFormat(format);
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        }
        ++textureCreates;  // LOLLIPOP_TRACE=slowresolve
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &target.texture))) {
            logf("[d3d11] cannot create %ux%u render target", desc.Width, desc.Height);
            return nullptr;
        }
        if (isDepth) {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = format ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
            dsv.ViewDimension = hostSamples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
            if (FAILED(device->CreateDepthStencilView(target.texture, &dsv, &target.depth)))
                logf("[d3d11] cannot create depth view (format %u, %u samples)", format, samples);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = format ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            srv.ViewDimension = hostSamples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateShaderResourceView(target.texture, &srv, &target.depthView)))
                logf("[d3d11] cannot create depth shader view (format %u, %u samples)", format, samples);
        } else {
            device->CreateRenderTargetView(target.texture, nullptr, &target.color);
            if (hostSamples > 1) {
                // Resolves read the samples in the copy shader; the scratch for ResolveSubresource
                // only exists if that view cannot be made.
                if (FAILED(device->CreateShaderResourceView(target.texture, nullptr, &target.multisampleView)) ||
                    !copyMsPixelShader) {
                    desc.SampleDesc.Count = 1;
                    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    ++textureCreates;  // LOLLIPOP_TRACE=slowresolve
                    device->CreateTexture2D(&desc, nullptr, &target.resolveScratch);
                    if (target.resolveScratch)
                        device->CreateShaderResourceView(target.resolveScratch, nullptr, &target.resolveScratchView);
                }
            } else {
                device->CreateShaderResourceView(target.texture, nullptr, &target.view);
            }
        }
        target.width = pitch;
        target.height = guestHeight;
        target.samples = hostSamples;
        target.format = desc.Format;
        if (!isDepth) synchronizePackedColor(target, base, pitch, format);
        LC_TRACE("rt", "[d3d11] %s target base %u pitch %u format %u samples %u (host %u) -> %ux%u",
                 isDepth ? "depth" : "color", base, pitch, format, samples, hostSamples, desc.Width, desc.Height);
        return &target;
    }

    // ---- Resolved textures (guest memory written by EDRAM copies) ------------------
    // A resolve destination is a whole tiled texture (RB_COPY_DEST_PITCH gives its
    // pitch and height); tiled resolves land at offsets inside it.
    struct ResolvedTexture {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;
        UINT width = 0, height = 0;
        bool nativeSize = false;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t guestSize = 0;  // bytes covered in guest memory (tiled, 4 bytes per pixel)
        ID3D11RenderTargetView* target = nullptr;
        // Earlier layouts of this address, kept for reuse: the title resolves several
        // textures to one address in a frame (0BB20000: the 352x182 bloom, a 128x128 float
        // and a 1280x720 color copy), and recreating them each time cost up to 30 ms a frame
        // at resolution_scale 3.
        struct Variant {
            ID3D11Texture2D* texture;
            ID3D11ShaderResourceView* view;
            ID3D11RenderTargetView* target;
            UINT width, height;
            DXGI_FORMAT format;
            bool nativeSize;
        };
        std::vector<Variant> variants;
        bool swapped = false;    // red and blue exchanged (RB_COPY_DEST_INFO bit 24)
        // Volume textures (Lollipop Chainsaw's color grading LUT): the title resolves each
        // slice to the same address within a frame. Copies of them build a Texture3D when a
        // shader samples the address as one.
        // Float depth (D24FS8) resolves: the texel is the 20e4 bit pattern as unorm (what a
        // k_24_8 fetch returns); k_24_8_FLOAT fetches (format 23) read this decoded copy.
        ID3D11Texture2D* rawDepth = nullptr;
        ID3D11RenderTargetView* rawDepthTarget = nullptr;
        ID3D11ShaderResourceView* rawDepthView = nullptr;
        bool rawDepthValid = false;
        std::vector<ID3D11Texture2D*> slices;
        uint32_t sliceCount = 0;
        uint64_t sliceFrame = ~0ull;
        ID3D11Texture3D* volume = nullptr;
        ID3D11ShaderResourceView* volumeView = nullptr;
        uint64_t volumeFrame = ~0ull;
        uint32_t volumeSlices = 0;
    };
    std::map<uint32_t, ResolvedTexture> resolved;  // by physical base address

    // The resolved texture covering an address, and the pixel offset of that address.
    ResolvedTexture* containingResolved(uint32_t address, uint32_t& baseAddress, UINT& x, UINT& y) {
        auto it = resolved.upper_bound(address);
        if (it == resolved.begin()) return nullptr;
        --it;
        if (!it->second.texture || address >= it->first + it->second.guestSize) return nullptr;
        // 32x32 macro tiles of 4 KiB, row-major across the 32-aligned width.
        const uint32_t macroTile = (address - it->first) / 4096;
        const uint32_t macroPerRow = (it->second.width + 31) / 32;
        x = (macroTile % macroPerRow) * 32;
        y = (macroTile / macroPerRow) * 32;
        baseAddress = it->first;
        return &it->second;
    }

    ResolvedTexture* resolvedTexture(uint32_t address, UINT width, UINT height, DXGI_FORMAT format, bool nativeSize = false) {
        auto& entry = resolved[address];
        entry.guestSize = ((width + 31) & ~31u) * ((height + 31) & ~31u) * 4;
        if (entry.texture && (entry.width != width || entry.height != height || entry.format != format || entry.nativeSize != nativeSize)) {
            // Park the current layout and take a matching earlier one if there is one.
            entry.variants.push_back({entry.texture, entry.view, entry.target, entry.width, entry.height, entry.format,
                                      entry.nativeSize});
            entry.texture = nullptr;
            entry.view = nullptr;
            entry.target = nullptr;
            for (size_t i = 0; i + 1 < entry.variants.size(); ++i) {
                const auto& v = entry.variants[i];
                if (v.width == width && v.height == height && v.format == format && v.nativeSize == nativeSize) {
                    entry.texture = v.texture;
                    entry.view = v.view;
                    entry.target = v.target;
                    entry.variants.erase(entry.variants.begin() + ptrdiff_t(i));
                    break;
                }
            }
            if (entry.variants.size() > 4) {  // drop the least recently used layout
                auto& v = entry.variants.front();
                release(v.target);
                release(v.view);
                release(v.texture);
                entry.variants.erase(entry.variants.begin());
            }
            if (entry.texture) {
                entry.width = width;
                entry.height = height;
                entry.format = format;
                entry.nativeSize = nativeSize;
            } else {
                static const bool slowLog = traceEnabled("slowresolve");
                if (slowLog)
                    logf("[slowresolve] %08X new layout %ux%u fmt %d native %d", address, width, height, int(format),
                         int(nativeSize));
            }
        }
        if (!entry.texture) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = nativeSize ? width : scaledX(UINT(width));
            desc.Height = nativeSize ? height : scaledY(UINT(height));
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = format;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ++textureCreates;  // LOLLIPOP_TRACE=slowresolve
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &entry.texture))) return nullptr;
            device->CreateShaderResourceView(entry.texture, nullptr, &entry.view);
            device->CreateRenderTargetView(entry.texture, nullptr, &entry.target);
            entry.width = width;
            entry.height = height;
            entry.format = format;
            entry.nativeSize = nativeSize;
        }
        return &entry;
    }

    void recordSlice(ResolvedTexture& entry) {
        if (entry.sliceFrame != frames) {
            entry.sliceFrame = frames;
            entry.sliceCount = 0;
        }
        if (entry.sliceCount >= 64) return;
        D3D11_TEXTURE2D_DESC desc{};
        entry.texture->GetDesc(&desc);
        if (entry.sliceCount < entry.slices.size()) {
            D3D11_TEXTURE2D_DESC existing{};
            entry.slices[entry.sliceCount]->GetDesc(&existing);
            if (existing.Width != desc.Width || existing.Height != desc.Height || existing.Format != desc.Format)
                release(entry.slices[entry.sliceCount]);
        } else {
            entry.slices.push_back(nullptr);
        }
        if (!entry.slices[entry.sliceCount]) {
            desc.BindFlags = 0;
            ++textureCreates;  // LOLLIPOP_TRACE=slowresolve
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &entry.slices[entry.sliceCount]))) return;
        }
        context->CopyResource(entry.slices[entry.sliceCount], entry.texture);
        ++entry.sliceCount;
    }

    // LOLLIPOP_TRACE=identitylut: an identity 16x16x16 LUT instead of resolved volumes (debugging).
    ID3D11ShaderResourceView* identityLut() {
        static ID3D11ShaderResourceView* view = [this] {
            std::vector<uint32_t> texels(16 * 16 * 16);
            for (uint32_t b = 0; b < 16; ++b)
                for (uint32_t g = 0; g < 16; ++g)
                    for (uint32_t r = 0; r < 16; ++r)
                        texels[(b * 16 + g) * 16 + r] = (r * 17) | (g * 17) << 8 | (b * 17) << 16 | 0xFF000000u;
            D3D11_TEXTURE3D_DESC desc{16, 16, 16, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_IMMUTABLE,
                                      D3D11_BIND_SHADER_RESOURCE, 0, 0};
            const D3D11_SUBRESOURCE_DATA data{texels.data(), 16 * 4, 16 * 16 * 4};
            ID3D11Texture3D* texture = nullptr;
            ID3D11ShaderResourceView* result = nullptr;
            if (SUCCEEDED(device->CreateTexture3D(&desc, &data, &texture))) device->CreateShaderResourceView(texture, nullptr, &result);
            return result;
        }();
        return view;
    }

    // The resolved slices of an address as a width x height x slices Texture3D.
    ID3D11ShaderResourceView* resolvedVolume(ResolvedTexture& entry, UINT width, UINT height) {
        static const bool identity = traceEnabled("identitylut");
        if (identity) return identityLut();
        if (entry.sliceCount < 2) return nullptr;
        const UINT depth = entry.sliceCount;
        if (entry.volume && entry.volumeFrame == entry.sliceFrame && entry.volumeSlices == depth) return entry.volumeView;
        D3D11_TEXTURE2D_DESC slice{};
        entry.slices[0]->GetDesc(&slice);
        const UINT w = (std::min)(entry.nativeSize ? width : scaledX(width), slice.Width);
        const UINT h = (std::min)(entry.nativeSize ? height : scaledY(height), slice.Height);
        D3D11_TEXTURE3D_DESC existing{};
        if (entry.volume) entry.volume->GetDesc(&existing);
        if (!entry.volume || existing.Width != w || existing.Height != h || existing.Depth != depth ||
            existing.Format != slice.Format) {
            release(entry.volumeView);
            release(entry.volume);
            D3D11_TEXTURE3D_DESC desc{};
            desc.Width = w;
            desc.Height = h;
            desc.Depth = depth;
            desc.MipLevels = 1;
            desc.Format = slice.Format;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ++textureCreates;  // LOLLIPOP_TRACE=slowresolve
            if (FAILED(device->CreateTexture3D(&desc, nullptr, &entry.volume))) return nullptr;
            device->CreateShaderResourceView(entry.volume, nullptr, &entry.volumeView);
        }
        for (UINT z = 0; z < depth; ++z) {
            const D3D11_BOX box{0, 0, 0, w, h, 1};
            context->CopySubresourceRegion(entry.volume, 0, 0, 0, z, entry.slices[z], 0, &box);
        }
        entry.volumeFrame = entry.sliceFrame;
        entry.volumeSlices = depth;
        return entry.volumeView;
    }

    // ---- State objects ---------------------------------------------------------------
    std::map<std::array<uint32_t, 5>, ID3D11BlendState*> blendStates;
    std::map<std::pair<uint32_t, uint32_t>, ID3D11DepthStencilState*> depthStates;
    static constexpr uint64_t kXdkClearVs = 0x3AB766E338A19A76ull;  // D3D's clear rectangle
    static constexpr uint64_t kMemCopyVs = 0x45DE25B687582BDCull;   // UE3 GPU memcpy (memexport)
    std::map<std::array<uint32_t, 3>, ID3D11RasterizerState*> rasterStates;
    std::map<uint32_t, ID3D11SamplerState*> samplers;
    TextureCache textures;
    PostEffects postEffects;
    ID3D11Texture2D* whiteTexture = nullptr;
    ID3D11ShaderResourceView* whiteView = nullptr;
    // Fallbacks of the type a shader declares (translator: Texture1D/3D/Cube) for textures we do
    // not make (1D, volumes other than resolved LUTs). A 2D view in another slot type is undefined
    // in D3D11: NVIDIA and DXVK read zero, AMD's driver the white texel (TenchuZ 99400e9).
    ID3D11ShaderResourceView* blackView1D = nullptr;
    ID3D11ShaderResourceView* blackView3D = nullptr;
    ID3D11ShaderResourceView* blackViewCube = nullptr;
    ID3D11ShaderResourceView* fallbackView(uint32_t dimension) const {
        ID3D11ShaderResourceView* view = dimension == 1 ? blackView1D : dimension == 3 ? blackView3D
                                       : dimension == 4 ? blackViewCube : whiteView;
        return view ? view : whiteView;
    }

    ID3D11BlendState* blendState(const uint32_t control[4], uint32_t colorMask) {
        const std::array<uint32_t, 5> key{control[0], control[1], control[2], control[3], colorMask};
        auto& state = blendStates[key];
        if (state) return state;
        D3D11_BLEND_DESC desc{};
        desc.IndependentBlendEnable = TRUE;
        for (int i = 0; i < 4; ++i) {
            const uint32_t c = control[i];
            auto& target = desc.RenderTarget[i];
            target.SrcBlend = blendFactor(c & 0x1F);
            target.BlendOp = blendOperation((c >> 5) & 7);
            target.DestBlend = blendFactor((c >> 8) & 0x1F);
            target.SrcBlendAlpha = alphaBlendFactor((c >> 16) & 0x1F);
            target.BlendOpAlpha = blendOperation((c >> 21) & 7);
            target.DestBlendAlpha = alphaBlendFactor((c >> 24) & 0x1F);
            const bool opaque = (c & 0x1FFF) == 0x0001 && ((c >> 16) & 0x1FFF) == 0x0001;
            target.BlendEnable = !opaque;
            target.RenderTargetWriteMask = UINT8((colorMask >> (i * 4)) & 0xF);
        }
        device->CreateBlendState(&desc, &state);
        return state;
    }

    ID3D11DepthStencilState* depthState(uint32_t control, uint32_t refMask) {
        auto& state = depthStates[{control, refMask & 0xFFFF00}];
        if (state) return state;
        D3D11_DEPTH_STENCIL_DESC desc{};
        desc.DepthEnable = (control >> 1) & 1;
        desc.DepthWriteMask = (control >> 2) & 1 ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        desc.DepthFunc = comparison(control >> 4);
        desc.StencilEnable = control & 1;
        desc.StencilReadMask = UINT8(refMask >> 8);
        desc.StencilWriteMask = UINT8(refMask >> 16);
        desc.FrontFace.StencilFunc = comparison(control >> 8);
        desc.FrontFace.StencilFailOp = stencilOperation(control >> 11);
        desc.FrontFace.StencilPassOp = stencilOperation(control >> 14);
        desc.FrontFace.StencilDepthFailOp = stencilOperation(control >> 17);
        if ((control >> 7) & 1) {
            desc.BackFace.StencilFunc = comparison(control >> 20);
            desc.BackFace.StencilFailOp = stencilOperation(control >> 23);
            desc.BackFace.StencilPassOp = stencilOperation(control >> 26);
            desc.BackFace.StencilDepthFailOp = stencilOperation(control >> 29);
        } else {
            desc.BackFace = desc.FrontFace;
        }
        device->CreateDepthStencilState(&desc, &state);
        return state;
    }

    ID3D11RasterizerState* rasterState(uint32_t modeControl, bool clipDisabled, bool polygonal, float pixelScale) {
        const auto bias = polygonOffset(modeControl, polygonal, (reg(reg::RB_DEPTH_INFO) >> 16) & 1,
            asFloat(reg(0x2380)), asFloat(reg(0x2381)), asFloat(reg(0x2382)), asFloat(reg(0x2383)), pixelScale);
        const uint32_t key = (modeControl & 7) | (clipDisabled ? 8 : 0);
        uint32_t slopeBits;
        std::memcpy(&slopeBits, &bias.slope, sizeof(slopeBits));
        auto& state = rasterStates[{key, uint32_t(bias.constant), slopeBits}];
        if (state) return state;
        D3D11_RASTERIZER_DESC desc{};
        desc.FillMode = D3D11_FILL_SOLID;
        desc.DepthBias = bias.constant;
        desc.SlopeScaledDepthBias = bias.slope;
        static const bool noCull = traceEnabled("nocull");
        const bool cullFront = !noCull && (key & 1), cullBack = !noCull && (key & 2);
        desc.CullMode = cullFront && !cullBack ? D3D11_CULL_FRONT : cullBack && !cullFront ? D3D11_CULL_BACK
                                                                                           : D3D11_CULL_NONE;
        // Face bit 2: 0 = counter-clockwise front faces. The host y flip keeps winding.
        desc.FrontCounterClockwise = (key & 4) == 0;
        static const bool noClip = traceEnabled("nozclip"), noScissor = traceEnabled("noscissor");
        desc.DepthClipEnable = !clipDisabled && !noClip;
        desc.ScissorEnable = !noScissor;
        device->CreateRasterizerState(&desc, &state);
        return state;
    }

    ID3D11SamplerState* defaultSampler() {
        auto& state = samplers[0];
        if (state) return state;
        D3D11_SAMPLER_DESC desc{};
        desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        desc.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&desc, &state);
        return state;
    }

    // ---- Setup ---------------------------------------------------------------------
    Impl(D3D11Renderer& r, const std::atomic<uint32_t>* regs, ShaderSource source)
        : renderer(r), device(r.device()), context(r.context()), registers(regs), shaderSource(std::move(source)) {
        logf("[d3d11] render scale %.2f (720p scene %ux%u), guest 2x MSAA -> host %ux, frame cap %d, vsync %d",
             renderScale, scaledX(UINT(1280)), scaledY(UINT(720)), msaaSamples,
             host::settings().frameRateLimit, host::settings().vsync);
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = kRingSize;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        device->CreateBuffer(&desc, nullptr, &ring);
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        view.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        view.BufferEx.NumElements = kRingSize / 4;
        view.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        device->CreateShaderResourceView(ring, &view, &ringView);
        createMirror();
        createConstantRing();
        vertexConstants = createConstantBuffer(256 * 16);
        pixelConstants = createConstantBuffer(256 * 16);
        sharedConstants = createConstantBuffer((sizeof(SharedConstants) + 15) & ~15u);
        clipConstants = createConstantBuffer(sizeof(ClipConstants));

        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        if (SUCCEEDED(D3DCompile(kRectangleGeometryShader, strlen(kRectangleGeometryShader), "rect", nullptr, nullptr,
                                 "main", "gs_5_0", 0, 0, &code, &errors)))
            device->CreateGeometryShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &rectangleShader);
        release(code);
        release(errors);
        if (SUCCEEDED(D3DCompile(kFlatPixelShader, strlen(kFlatPixelShader), "flat", nullptr, nullptr, "main", "ps_5_0",
                                 0, 0, &code, &errors)))
            device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &flatShader);
        release(code);
        release(errors);
        if (SUCCEEDED(D3DCompile(kCopyShader, strlen(kCopyShader), "copy", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &code,
                                 &errors)))
            device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &copyVertexShader);
        release(code);
        release(errors);
        if (SUCCEEDED(D3DCompile(kCopyShader, strlen(kCopyShader), "copy", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &code,
                                 &errors)))
            device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &copyPixelShader);
        release(code);
        release(errors);
        {
            const D3D_SHADER_MACRO multisampled[] = {{"MULTISAMPLED", "1"}, {nullptr, nullptr}};
            if (SUCCEEDED(D3DCompile(kCopyShader, strlen(kCopyShader), "copyms", multisampled, nullptr, "ps", "ps_5_0", 0, 0,
                                     &code, &errors)))
                device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &copyMsPixelShader);
            else logf("[d3d11] multisampled copy shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            release(code);
            release(errors);
        }
        if (SUCCEEDED(D3DCompile(kColorAliasShader, sizeof(kColorAliasShader), "coloralias", nullptr, nullptr,
                                 "ps", "ps_5_0", 0, 0, &code, &errors)))
            device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &colorAliasShader);
        else logf("[d3d11] color alias shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        release(code);
        release(errors);
        for (int multisampled = 0; multisampled < 2; ++multisampled) {
            const D3D_SHADER_MACRO defines[] = {{"MULTISAMPLED", "1"}, {nullptr, nullptr}};
            if (SUCCEEDED(D3DCompile(kDepthCopyShader, strlen(kDepthCopyShader), "depthcopy",
                                     multisampled ? defines : nullptr, nullptr, "ps", "ps_5_0", 0, 0, &code, &errors)))
                device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
                                          &depthCopyShaders[multisampled]);
            else
                logf("[d3d11] depth copy shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            release(code);
            release(errors);
        }
        copyConstants = createConstantBuffer(32);
        std::memset(lastVertexConstants, 0xFF, sizeof(lastVertexConstants));
        std::memset(lastPixelConstants, 0xFF, sizeof(lastPixelConstants));
        constantsValid[0] = constantsValid[1] = 0;

        const uint32_t white = 0xFFFFFFFF;
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width = texture.Height = 1;
        texture.MipLevels = texture.ArraySize = 1;
        texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texture.SampleDesc.Count = 1;
        texture.Usage = D3D11_USAGE_IMMUTABLE;
        texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{&white, 4, 4};
        device->CreateTexture2D(&texture, &data, &whiteTexture);
        device->CreateShaderResourceView(whiteTexture, nullptr, &whiteView);
        {
            const uint32_t black[6] = {};
            D3D11_SUBRESOURCE_DATA faces[6];
            for (auto& face : faces) face = {black, 4, 4};
            D3D11_TEXTURE1D_DESC line{1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_IMMUTABLE,
                                      D3D11_BIND_SHADER_RESOURCE, 0, 0};
            ID3D11Texture1D* lineTexture = nullptr;
            if (SUCCEEDED(device->CreateTexture1D(&line, faces, &lineTexture))) {
                device->CreateShaderResourceView(lineTexture, nullptr, &blackView1D);
                lineTexture->Release();
            }
            D3D11_TEXTURE3D_DESC volume{1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_IMMUTABLE,
                                        D3D11_BIND_SHADER_RESOURCE, 0, 0};
            ID3D11Texture3D* volumeTexture = nullptr;
            if (SUCCEEDED(device->CreateTexture3D(&volume, faces, &volumeTexture))) {
                device->CreateShaderResourceView(volumeTexture, nullptr, &blackView3D);
                volumeTexture->Release();
            }
            D3D11_TEXTURE2D_DESC cube = texture;
            cube.ArraySize = 6;
            cube.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
            ID3D11Texture2D* cubeTexture = nullptr;
            if (SUCCEEDED(device->CreateTexture2D(&cube, faces, &cubeTexture))) {
                device->CreateShaderResourceView(cubeTexture, nullptr, &blackViewCube);
                cubeTexture->Release();
            }
        }
        textures.initialize(device, context);
        postEffects.initialize(device, context);
        startPreload();
    }

    // ---- Indices -------------------------------------------------------------------
    // Builds a host list of guest vertex indices for a D3D11 topology.
    bool buildIndices(const DrawRequest& request, uint32_t primitive, uint32_t count, std::vector<uint32_t>& out,
                      D3D11_PRIMITIVE_TOPOLOGY& topology, bool& rectangles) {
        const uint32_t source = (request.initiator >> 6) & 3;
        const bool wide = (request.initiator >> 11) & 1;
        std::vector<uint32_t>& indices = indexScratch;  // reused across draws
        indices.resize(count);
        if (source == 2) {
            for (uint32_t i = 0; i < count; ++i) indices[i] = i;
        } else {
            const uint8_t* data = nullptr;
            std::vector<uint32_t> immediate;
            uint32_t endian = request.indexEndian;
            if (source == 0) {
                data = memory->host(Memory::fromPhysical(request.indexBase));
            } else {
                data = reinterpret_cast<const uint8_t*>(request.inlineIndices.data());
                endian = 2;  // immediate data is in big-endian packet dwords
            }
            // Width and endianness are per draw: decide them once, not per index.
            uint32_t* dst = indices.data();
            auto decode = [&](auto swap) {
                if (wide) {
                    for (uint32_t i = 0; i < count; ++i) {
                        uint32_t raw;
                        std::memcpy(&raw, data + i * 4, 4);
                        dst[i] = swap(raw);
                    }
                } else {  // two 16-bit indices per swapped dword: even index low, odd high
                    for (uint32_t i = 0; i < count; i += 2) {
                        uint32_t raw;
                        std::memcpy(&raw, data + i * 2, 4);
                        const uint32_t swapped = swap(raw);
                        dst[i] = swapped & 0xFFFF;
                        if (i + 1 < count) dst[i + 1] = swapped >> 16;
                    }
                }
            };
            switch (endian & 3) {
            case 1: decode([](uint32_t v) { return ((v << 8) & 0xFF00FF00) | ((v >> 8) & 0x00FF00FF); }); break;
            case 2: decode([](uint32_t v) { return uint32_t(_byteswap_ulong(v)); }); break;
            case 3: decode([](uint32_t v) { return (v << 16) | (v >> 16); }); break;
            default: decode([](uint32_t v) { return v; }); break;
            }
        }
        const uint32_t reset = reg(reg::VGT_MULTI_PRIM_IB_RESET_INDX) & (wide ? 0xFFFFFFFFu : 0xFFFFu);
        rectangles = false;
        out.clear();
        switch (primitive) {
        // Both vectors are persistent scratch storage. Lists need no topology
        // conversion: transfer the decoded indices instead of copying them again.
        case 1: topology = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; out.swap(indices); break;
        case 2: topology = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; out.swap(indices); break;
        case 3: topology = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; out.swap(indices); break;
        case 4: topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; out.swap(indices); break;
        case 5:  // triangle fan
            topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            if (count >= 3) {
                out.resize(size_t(count - 2) * 3);
                uint32_t* o = out.data();
                for (uint32_t i = 1; i + 1 < count; ++i, o += 3) {
                    o[0] = indices[0];
                    o[1] = indices[i];
                    o[2] = indices[i + 1];
                }
            }
            break;
        case 6: {  // triangle strip, with primitive reset
            topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            // At most count - 2 triangles; written through a pointer, trimmed at the end.
            if (count < 3) break;
            out.resize(size_t(count - 2) * 3);
            uint32_t* o = out.data();
            const uint32_t* in = indices.data();
            uint32_t start = 0;
            for (uint32_t i = 0; i <= count; ++i) {
                if (i < count && in[i] != reset) continue;
                for (uint32_t k = start; k + 2 < i; ++k, o += 3) {
                    const bool odd = (k - start) & 1;
                    o[0] = in[k + odd];
                    o[1] = in[k + !odd];
                    o[2] = in[k + 2];
                }
                start = i + 1;
            }
            out.resize(size_t(o - out.data()));
            break;
        }
        case 8:  // rectangle list: expanded by the geometry shader
            topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            out.swap(indices);
            rectangles = true;
            break;
        case 13:  // quad list
            topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            out.resize(size_t(count / 4) * 6);
            for (uint32_t i = 0, o = 0; i + 3 < count; i += 4, o += 6) {
                out[o] = indices[i];
                out[o + 1] = indices[i + 1];
                out[o + 2] = indices[i + 2];
                out[o + 3] = indices[i];
                out[o + 4] = indices[i + 2];
                out[o + 5] = indices[i + 3];
            }
            break;
        default:
            return false;
        }
        return true;
    }

    // Views, samplers, sizes and swizzles for a shader's texture bindings.
    // Returns the number of bindings written to views/states (at most 16).
    UINT bindTextures(const xenos::ShaderInfo& info, SharedConstants& shared, ID3D11ShaderResourceView** views,
                      ID3D11SamplerState** states) {
        const UINT count = UINT((std::min)(info.textures.size(), size_t(16)));
        for (UINT slot = 0; slot < count; ++slot) {
            views[slot] = fallbackView(info.textures[slot].dimension);
            states[slot] = defaultSampler();
        }
        for (size_t slot = 0; slot < count; ++slot) {
            TextureFetch fetch;
            for (int i = 0; i < 6; ++i)
                fetch.words[i] = reg(reg::SHADER_CONSTANT_FETCH_00_0 + info.textures[slot].fetchConstant * 6 + i);
            shared.textureSwizzle[slot] = fetch.swizzle();
            // Components whose sign field is 3 (gamma) are fetched as linear (ApplySwizzle).
            for (uint32_t c = 0; c < 4; ++c)
                if (((fetch.words[0] >> (2 + c * 2)) & 3) == 3) shared.textureSwizzle[slot] |= 1u << (16 + c);
            // Signed components (sign 1) of formats uploaded as unorm: 8 bits (8, 8_8_8_8, 8_8) or
            // 16 bits (16, 16_16, 16_16_16_16) per channel; ApplySwizzle reinterprets them.
            const uint32_t format = fetch.format();
            const bool eightBit = format == 2 || format == 6 || format == 10;
            const bool sixteenBit = format == 24 || format == 25 || format == 26;
            if (eightBit || sixteenBit)
                for (uint32_t c = 0; c < 4; ++c)
                    if (((fetch.words[0] >> (2 + c * 2)) & 3) == 1)
                        shared.textureSwizzle[slot] |= 1u << (20 + c) | (sixteenBit ? 1u << 24 : 0u);
            // LOLLIPOP_TRACE=dxtswap: red/blue exchanged on DXT fetches (channel order experiment).
            static const bool dxtSwap = traceEnabled("dxtswap");
            if (dxtSwap && fetch.format() >= 18 && fetch.format() <= 20) {
                const uint32_t sw = fetch.swizzle();
                auto remap = [](uint32_t select) { return select == 0 ? 2u : select == 2 ? 0u : select; };
                shared.textureSwizzle[slot] = (shared.textureSwizzle[slot] & ~0xFFFu) | remap(sw & 7) |
                                              remap((sw >> 3) & 7) << 3 | remap((sw >> 6) & 7) << 6 |
                                              remap((sw >> 9) & 7) << 9;
            }
            shared.textureSize[slot][0] = float(fetch.width());
            shared.textureSize[slot][1] = float(fetch.height());
            shared.textureSize[slot][3] = std::ldexp(1.0f, fetch.expAdjust());
            states[slot] = textures.sampler(fetch, info.textures[slot].filters);
            auto it = resolved.find(fetch.baseAddress() & 0x1FFFFFFF);
            if (it != resolved.end() && it->second.view && info.textures[slot].dimension == 3) {
                if (auto* volume = resolvedVolume(it->second, fetch.width(), fetch.height())) {
                    if (traceFrame())
                        logf("[draw]   texture %u uses resolved volume %08X (%u slices)", uint32_t(slot), it->first,
                             it->second.sliceCount);
                    views[slot] = volume;
                    shared.textureScale[slot][0] = shared.textureScale[slot][1] = 1.0f;
                    continue;
                }
            }
            // Resolves are 2D and the texture cache makes 2D and cube views: other pairings keep the
            // fallback of the declared type.
            const uint32_t shaderDimension = info.textures[slot].dimension;
            const bool cacheMatches = (shaderDimension == 2 && fetch.dimension() == 1) ||
                                      (shaderDimension == 4 && fetch.dimension() == 3);
            if (shaderDimension != 2 && !cacheMatches) {
                if (traceFrame())
                    logf("[draw]   texture %u UNSUPPORTED: shader dimension %u (fetch dimension %u format %u %ux%u)",
                         uint32_t(slot), shaderDimension, fetch.dimension(), fetch.format(), fetch.width(), fetch.height());
                continue;
            }
            static const bool noRawDepth = traceEnabled("norawdepth");  // LOLLIPOP_TRACE=norawdepth: comparison
            if (shaderDimension == 2 && it != resolved.end() && it->second.view && fetch.format() == 23 &&
                it->second.rawDepthValid && !noRawDepth) {
                views[slot] = it->second.rawDepthView;
                shared.textureScale[slot][0] = float(fetch.width()) / float((std::max)(1u, it->second.width));
                shared.textureScale[slot][1] = float(fetch.height()) / float((std::max)(1u, it->second.height));
                if (traceFrame()) logf("[draw]   texture %u uses resolved float depth %08X", uint32_t(slot), it->first);
                continue;
            }
            if (shaderDimension == 2 && it != resolved.end() && it->second.view) {
                if (traceFrame())
                    logf("[draw]   texture %u uses resolved %08X (%ux%u; fetch %ux%u, format %u, exp %d)", uint32_t(slot),
                         it->first, it->second.width, it->second.height, fetch.width(), fetch.height(), fetch.format(),
                         fetch.expAdjust());
                views[slot] = it->second.view;
                shared.textureScale[slot][0] = float(fetch.width()) / float((std::max)(1u, it->second.width));
                shared.textureScale[slot][1] = float(fetch.height()) / float((std::max)(1u, it->second.height));
                continue;
            }
            if (traceFrame())
                logf("[draw]   texture %u at %08X format %u %ux%u swizzle %03o endian %u sign %X", uint32_t(slot),
                     fetch.baseAddress(), fetch.format(), fetch.width(), fetch.height(), fetch.swizzle(), fetch.endian(),
                     (fetch.words[0] >> 2) & 0xFF);
            const auto textureStart = stamp();
            // A cube texture read by a 2D fetch: the hardware addresses the first face, which is an
            // ordinary 2D surface at the base address (a Stadium material, ps EEA30CD4D67CC2B7).
            TextureFetch faceFetch = fetch;
            const bool cubeFace = shaderDimension == 2 && fetch.dimension() == 3;
            if (cubeFace) faceFetch.words[5] = (faceFetch.words[5] & ~(3u << 9)) | (1u << 9);
            if (auto* view = cacheMatches ? textures.view(fetch) : cubeFace ? textures.view(faceFetch) : nullptr) {
                views[slot] = view;
                // Native SNORM views have already decoded signed texels before filtering.
                if (fetch.signedFormat() != DXGI_FORMAT_UNKNOWN)
                    shared.textureSwizzle[slot] &= ~0x01F00000u;
            }
            else if (traceFrame())
                logf("[draw]   texture %u UNSUPPORTED: type %u dimension %u format %u (shader dim %u)", uint32_t(slot),
                     fetch.type(), fetch.dimension(), fetch.format(), info.textures[slot].dimension);
            addTime(hostTime[0], textureStart);
        }
        return count;
    }

    // The resolved texture a shader's texture binding reads (as bindTextures found it), if any.
    ResolvedTexture* resolvedBinding(const xenos::ShaderInfo& info, UINT slot) {
        TextureFetch fetch;
        for (int i = 0; i < 6; ++i)
            fetch.words[i] = reg(reg::SHADER_CONSTANT_FETCH_00_0 + info.textures[slot].fetchConstant * 6 + i);
        auto it = resolved.find(fetch.baseAddress() & 0x1FFFFFFF);
        return it != resolved.end() && it->second.view ? &it->second : nullptr;
    }

    // Enhanced lighting: the scene composite reads its scene (fetch constant 2) with
    // ambient occlusion and sharpening applied (post_effects.h), computed from the depth
    // resolve it reads through fetch constant 3. The substitute has the resolve's size and
    // format, so the binding's texture scale stays right.
    void substituteCompositeScene(const xenos::ShaderInfo& info, ID3D11ShaderResourceView** views, UINT count) {
        int sceneSlot = -1, depthSlot = -1;
        for (UINT slot = 0; slot < count; ++slot) {
            if (info.textures[slot].fetchConstant == 2) sceneSlot = int(slot);
            else if (info.textures[slot].fetchConstant == 3) depthSlot = int(slot);
        }
        ResolvedTexture* scene = sceneSlot >= 0 ? resolvedBinding(info, UINT(sceneSlot)) : nullptr;
        ResolvedTexture* depth = depthSlot >= 0 ? resolvedBinding(info, UINT(depthSlot)) : nullptr;
        if (!scene || !depth || views[sceneSlot] != scene->view) {
            postEffects.skipped("the composite does not read a resolved scene and depth");
            return;
        }
        gpuPass(kPassPostFx);
        auto* view = postEffects.processScene(scene->texture, scene->view, depth->texture, depth->view, resolveGeneration);
        if (!view) return;
        views[sceneSlot] = view;
        forgetBoundState();  // the passes bound their own pipeline (like resolve())
        if (dumpFrame()) {
            CreateDirectoryA("build/resolved", nullptr);
            saveTexture(postEffects.output(), "build/resolved/postfx_scene.bmp");
        }
    }

    bool sceneComposited = false;  // a scene composite was drawn this frame
    bool lastFrameComposited = false;
    uint32_t squeezedDraws = 0;
    static constexpr float kGuestFrameCenter = 640.0f;  // the 1280-wide front buffer's middle
    // Draws into a frame-wide target that are 2D: after this frame's composite, or in frames
    // that have none (judged by the previous frame: the composite comes late in a frame).
    bool squeezeX(const RenderTarget& target) const {
        if (wideFactor <= 1.0f || target.width < 1280) return false;
        return sceneComposited || !lastFrameComposited;
    }

    // A draw with the HDR composites' vertex shader is one only with their input shape: a
    // grading LUT volume on fetch constant 3 (whatever else might share the vertex shader).
    static bool isHdrComposite(uint64_t vsHash, uint64_t psHash, const xenos::ShaderInfo& info) {
        if (psHash == kSceneCompositeHdrShader) return true;
        if (vsHash != kSceneCompositeHdrVs) return false;
        for (const auto& texture : info.textures)
            if (texture.fetchConstant == 3 && texture.dimension == 3) return true;
        return false;
    }

    // The HDR composites tone map inside the composite, so the effects run on its output
    // instead (an RGBA8 image like the original composite's scene input, where the tuned
    // gamma-space path applies: highlight protection, CAS range), right after the draw and
    // before the HUD is drawn into the same target. A copy of the target is processed with
    // this frame's full-size float depth resolve and copied back. Applying them to the FP16
    // linear scene instead put occlusion on translucent glows in dark stages (O'Bannon Farm):
    // what counts as bright there depends on the exposure the composite applies.
    ID3D11Texture2D* compositeCopy = nullptr;
    ID3D11ShaderResourceView* compositeCopyView = nullptr;
    uint64_t hdrCompositeCalls = 0;  // a fresh cache key per call: the copy's view never changes
    void processAfterHdrComposite(const RenderTarget& target, const D3D11_RECT& scissor) {
        UINT width = (std::min)(UINT(scissor.right), scaledX(UINT(target.width)));
        UINT height = (std::min)(UINT(scissor.bottom), scaledY(UINT(target.height)));
        if (scissor.left || scissor.top || target.samples != 1 || !width || !height || !target.texture) {
            postEffects.skipped("the HDR composite does not cover a single-sample target");
            return;
        }
        if (target.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
            postEffects.skipped("the HDR composite's target is not RGBA8");
            return;
        }
        ResolvedTexture* depth = nullptr;
        if (sceneDepthFrame == frames) {
            auto it = resolved.find(sceneDepthAddress);
            if (it != resolved.end() && it->second.view && it->second.format == DXGI_FORMAT_R32_FLOAT) depth = &it->second;
        }
        // The processed region takes the depth resolve's size (AO needs them equal), within the
        // target; rows past the composite's scissor are copied back as they were plus CAS.
        if (depth) {
            D3D11_TEXTURE2D_DESC depthDesc{};
            depth->texture->GetDesc(&depthDesc);
            const UINT targetWidth = scaledX(UINT(target.width)), targetHeight = scaledY(UINT(target.height));
            if (depthDesc.Width <= targetWidth && depthDesc.Height <= targetHeight) {
                width = depthDesc.Width;
                height = depthDesc.Height;
            }
        }
        D3D11_TEXTURE2D_DESC desc{};
        if (compositeCopy) compositeCopy->GetDesc(&desc);
        if (compositeCopy && (desc.Width != width || desc.Height != height)) {
            release(compositeCopyView);
            release(compositeCopy);
        }
        if (!compositeCopy) {
            desc = {};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &compositeCopy)) ||
                FAILED(device->CreateShaderResourceView(compositeCopy, nullptr, &compositeCopyView))) {
                release(compositeCopy);
                return;
            }
        }
        const D3D11_BOX box{0, 0, 0, width, height, 1};
        context->CopySubresourceRegion(compositeCopy, 0, 0, 0, 0, target.texture, 0, &box);
        gpuPass(kPassPostFx);
        // Without a depth resolve the copy stands in: processScene then sharpens only.
        auto* view = postEffects.processScene(compositeCopy, compositeCopyView, depth ? depth->texture : compositeCopy,
                                              depth ? depth->view : compositeCopyView, (1ull << 63) | ++hdrCompositeCalls);
        forgetBoundState();  // the passes bound their own pipeline (like resolve())
        if (!view || !postEffects.output()) return;
        context->CopySubresourceRegion(target.texture, 0, 0, 0, 0, postEffects.output(), 0, &box);
        if (dumpFrame()) {
            CreateDirectoryA("build/resolved", nullptr);
            saveTexture(compositeCopy, "build/resolved/composite_before.bmp");
            saveTexture(postEffects.output(), "build/resolved/postfx_scene.bmp");
        }
    }

    // Stable bloom ([graphics] stable_bloom): at resolution scales above 1 the bloom shrink
    // reads the scene box-filtered back to its guest size, the footprint its taps were made
    // for (post_effects.h). Normalized UVs, so the binding's texture scale stays right.
    void substituteBloomSource(const xenos::ShaderInfo& info, ID3D11ShaderResourceView** views, UINT count) {
        ResolvedTexture* scene = count ? resolvedBinding(info, 0) : nullptr;
        if (!scene || views[0] != scene->view) return;
        auto* view = postEffects.bloomSource(scene->view, scene->width, scene->height, uint32_t(renderScale), resolveGeneration);
        if (view) {
            views[0] = view;
            forgetBoundState();  // the pass bound its own pipeline
        }
    }

    // LOLLIPOP_TRACE=postfx: names other shaders that look like a scene composite: a
    // rectangle or quad (the HDR composites are two triangles) into a full-size single-sample target reading a resolved full-size color
    // image (RGBA8, FP16 or 10:10:10:2), e.g. other stages', cutscene or underwater variants
    // not hooked yet. Logged once per shader with every resolved input (fetch constant,
    // size, DXGI format) and the draw's index in its frame: the composite is the last one
    // before the HUD; earlier ones are distortion or blur passes over the scene.
    std::set<uint64_t> compositeCandidates;
    void noteCompositeCandidate(uint64_t psHash, const xenos::ShaderInfo& info, UINT count, const RenderTarget& target) {
        if (compositeCandidates.count(psHash)) return;
        const UINT fullWidth = 1254, fullHeight = 705;  // 98% of 1280x720: sizes here are guest sizes
        if (target.width < fullWidth) return;
        bool scene = false;
        std::string inputs;
        for (UINT slot = 0; slot < count; ++slot)
            if (ResolvedTexture* texture = resolvedBinding(info, slot)) {
                const DXGI_FORMAT f = texture->format;
                if ((f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                     f == DXGI_FORMAT_R10G10B10A2_UNORM) && texture->width >= fullWidth && texture->height >= fullHeight)
                    scene = true;
                char text[64];
                snprintf(text, sizeof(text), " fetch %u %ux%u fmt %d", info.textures[slot].fetchConstant, texture->width,
                         texture->height, int(f));
                inputs += text;
            }
        if (!scene) return;
        compositeCandidates.insert(psHash);
        logf("[postfx] pixel shader %016llX looks like a scene composite (draw %llu), not hooked:%s",
             (unsigned long long)psHash, (unsigned long long)draws, inputs.c_str());
    }

    // ---- Draw ----------------------------------------------------------------------
    // Host time per frame (trace 'hosttime'): texture uploads, draws, resolves, present.
    std::chrono::steady_clock::duration hostTime[7]{};  // + constants, D3D11 draw call, shader waits
    // Clock reads cost on every draw: only taken with the trace on.
    static bool hostTiming() {
        static const bool on = traceEnabled("hosttime");
        return on;
    }
    static std::chrono::steady_clock::time_point stamp() {
        return hostTiming() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    }
    static void addTime(std::chrono::steady_clock::duration& total, std::chrono::steady_clock::time_point start) {
        if (hostTiming()) total += std::chrono::steady_clock::now() - start;
    }
    // Pipeline state last set on the context: draws only call D3D for changes.
    // Everything else that binds state (resolves, present, mip generation) makes
    // the next draw set all of it again (forgetBoundState).
    struct BoundState {
        bool valid = false;
        ID3D11RenderTargetView* colors[4]{};
        ID3D11DepthStencilView* depth = nullptr;
        D3D11_VIEWPORT viewport{};
        D3D11_RECT scissor{};
        ID3D11RasterizerState* raster = nullptr;
        ID3D11BlendState* blend = nullptr;
        float blendColor[4]{};
        ID3D11DepthStencilState* depthStencil = nullptr;
        UINT stencilRef = 0;
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        ID3D11VertexShader* vertex = nullptr;
        ID3D11Buffer* vertexTemplate = nullptr;  // b3 (CompiledShader::templateConstants)
        ID3D11GeometryShader* geometry = nullptr;
        ID3D11PixelShader* pixel = nullptr;
        bool texturesValid = false;  // D3D unbinds views that alias new render targets
        ID3D11ShaderResourceView* vertexViews[16]{};
        ID3D11SamplerState* vertexSamplers[16]{};
        ID3D11ShaderResourceView* pixelViews[16]{};
        ID3D11SamplerState* pixelSamplers[16]{};
        SharedConstants shared{};
        bool sharedValid = false;
        ClipConstants clip{};
        bool clipValid = false;
    } bound;
    uint64_t texturePipelineChanges = 0;
    void forgetTextureBindings() {
        bound.texturesValid = false;
        std::memset(bound.vertexViews, 0, sizeof(bound.vertexViews));
        std::memset(bound.vertexSamplers, 0, sizeof(bound.vertexSamplers));
        std::memset(bound.pixelViews, 0, sizeof(bound.pixelViews));
        std::memset(bound.pixelSamplers, 0, sizeof(bound.pixelSamplers));
    }
    void forgetBoundState() {
        bound.valid = false;
        forgetTextureBindings();
    }
    struct ScopedTime {
        std::chrono::steady_clock::duration& total;
        std::chrono::steady_clock::time_point start = stamp();
        ~ScopedTime() { addTime(total, start); }
    };
    // UE3 moves textures (pool defragmentation) with a GPU memcpy: point lists through
    // kMemCopyVs, which reads 64 bytes per vertex (vertex fetch constant 95, 16_16_16_16) and
    // memexports them as eight 16_16_16_16 elements to the stream constant in c6 (element
    // (index - c7.x) * c255.w). Memexport is not translated, so the copy runs here; without
    // it moved textures kept the previous occupant's bytes (garbage foliage and props).
    void memCopy(const DrawRequest& request, uint32_t primitive, uint32_t count) {
        auto constant = [&](uint32_t c, uint32_t k) { return reg(reg::SHADER_CONSTANT_000_X + c * 4 + k); };
        const uint32_t fetch0 = reg(reg::SHADER_CONSTANT_FETCH_00_0 + 95 * 2), fetch1 = reg(reg::SHADER_CONSTANT_FETCH_00_0 + 95 * 2 + 1);
        const uint32_t source = fetch0 & 0x1FFFFFFC, sourceSize = ((fetch1 >> 2) & 0xFFFFFF) * 4;
        const uint32_t destination = (constant(6, 0) & 0x3FFFFFFF) * 4, streamFormat = constant(6, 2);
        const uint32_t elements = constant(6, 3) & 0x7FFFFF;
        const float first = asFloat(constant(7, 0)), step = asFloat(constant(255, 3));
        const uint32_t indexOffset = reg(reg::VGT_INDX_OFFSET);
        // Supported shape: auto-indexed points, 16_16_16_16 fetch (8in32) and stream (8in16),
        // which together copy bytes unchanged.
        const bool supported = primitive == 1 && ((request.initiator >> 6) & 3) == 2 && (fetch1 & 3) == 2 &&
                               (streamFormat & 7) == 1 && ((streamFormat >> 8) & 0x3F) == 26;
        LC_TRACE("memexport", "[memexport] %u x 64 bytes %08X -> %08X (%u elements) step %g first %g offset %u%s", count,
                 source, destination, elements, step, first, indexOffset, supported ? "" : " UNSUPPORTED");
        if (!supported) {
            static bool warned = false;
            if (!warned) logf("[memexport] unsupported copy: prim %u initiator %08X fetch %08X stream %08X", primitive,
                              request.initiator, fetch1, streamFormat);
            warned = true;
            return;
        }
        for (uint32_t v = 0; v < count; ++v) {
            const uint32_t index = v + indexOffset;
            const float element = (float(index) - first) * step;
            if (element < 0.0f || uint64_t(element) + 8 > elements || uint64_t(index) * 64 + 64 > sourceSize) continue;
            const uint32_t to = destination + uint32_t(element) * 8;
            memory->prepareHostWrite(Memory::fromPhysical(to), 64);
            std::memcpy(memory->host(Memory::fromPhysical(to)), memory->host(Memory::fromPhysical(source + index * 64)), 64);
        }
    }

    void draw(const DrawRequest& request, uint64_t vsHash, uint64_t psHash) {
        ScopedTime timed{hostTime[1]};
        // LOLLIPOP_TRACE=slowdraw: where a draw that takes over 2 ms on the host spends it.
        static const bool slowDraws = traceEnabled("slowdraw");
        struct DrawSteps {
            bool on;
            uint64_t vs, ps;
            std::chrono::steady_clock::time_point start = stamp();
            std::chrono::steady_clock::time_point marks[6]{};
            ~DrawSteps() {
                if (!on) return;
                const auto end = stamp();
                const double total = std::chrono::duration<double, std::milli>(end - start).count();
                if (total < 2.0) return;
                double step[6]{};
                auto last = start;
                for (int i = 0; i < 6; ++i) {
                    if (marks[i] == std::chrono::steady_clock::time_point{}) continue;
                    step[i] = std::chrono::duration<double, std::milli>(marks[i] - last).count();
                    last = marks[i];
                }
                logf("[slowdraw] %.2f ms vs %016llX ps %016llX: shaders %.2f targets %.2f uploads %.2f setup %.2f "
                     "textures %.2f rest %.2f", total, (unsigned long long)vs, (unsigned long long)ps, step[0], step[1],
                     step[2], step[3], step[4], std::chrono::duration<double, std::milli>(end - last).count());
            }
        } steps{slowDraws, vsHash, psHash};
        auto mark = [&](int i) { if (slowDraws) steps.marks[i] = stamp(); };
        const uint32_t edramMode = reg(reg::RB_MODECONTROL) & 7;
        if (edramMode == 6) {
            resolve();
            return;
        }
        if (edramMode != 4 && edramMode != 5 && vsHash != kMemCopyVs) { ++dropped[0]; return; }  // mode
        const uint32_t primitive = request.initiator & 0x3F;
        const uint32_t count = request.initiator >> 16;
        if (!count) { ++dropped[1]; return; }  // count
        // Short-lived visual isolation only, never a saved setting or workaround.
        if (edramMode == 4 && omittedShader && psHash == omittedShader && frames < omitUntilFrame) return;

        // LOLLIPOP_SKIP_VS=<hash>: drop that vertex shader's draws (finding which draw is which).
        static const uint64_t skipVertexShader = [] {
            char value[32]{};
            return GetEnvironmentVariableA("LOLLIPOP_SKIP_VS", value, sizeof(value)) ? strtoull(value, nullptr, 16) : 0ull;
        }();
        if (skipVertexShader && vsHash == skipVertexShader) return;
        if (vsHash == kMemCopyVs) {
            memCopy(request, primitive, count);
            return;
        }
        // LOLLIPOP_FIND_WRITER=<vs hash>: log which guest code writes that shader's vertex data.
        static const uint64_t findWriter = [] {
            char value[32]{};
            return GetEnvironmentVariableA("LOLLIPOP_FIND_WRITER", value, sizeof(value)) ? strtoull(value, nullptr, 16) : 0ull;
        }();
        auto* vs = shader(vsHash, xenos::ShaderType::Vertex);
        auto* ps = edramMode == 4 ? shader(psHash, xenos::ShaderType::Pixel) : nullptr;
        static const bool traceWaitKinds = traceEnabled("compile");
        const bool notReady = (vs && !vs->done.load(std::memory_order_acquire)) ||
                              (ps && !ps->done.load(std::memory_order_acquire));
        // Effects and lights are drawn late instead of waiting: a blended draw that writes no
        // depth or stencil changes nothing later draws test against, so while its shader is
        // still being created (the driver's first compile of a new shader: tens of ms) it is
        // skipped and appears a few frames later. Opaque and depth- or stencil-writing draws
        // still wait. Mostly additive light pre-pass draws and translucent sprites.
        // LOLLIPOP_WAIT_EFFECTS=1 always waits (comparisons).
        static const bool waitForEffects = [] {
            const char* value = std::getenv("LOLLIPOP_WAIT_EFFECTS");
            return value && *value == '1';
        }();
        if (notReady && !waitForEffects && edramMode == 4 && lateDrawAllowed()) {
            ++effectsDrawnLate;
            LC_TRACE("compile", "[d3d11] effect draw skipped while vs %016llX ps %016llX compile: depthctl %X blend0 %08X",
                     (unsigned long long)vsHash, (unsigned long long)psHash, reg(reg::RB_DEPTHCONTROL) & 0xFF,
                     reg(reg::RB_BLENDCONTROL0));
            return;
        }
        const bool pendingShader = traceWaitKinds && notReady;
        const auto readyStart = pendingShader ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        vs = readyShader(vs, vsHash);
        ps = readyShader(ps, psHash);
        if (pendingShader)  // what kind of draw waits (could it be drawn a frame late instead?)
            logf("[d3d11] draw waited %.1f ms: depthctl %X blend0 %08X modecontrol %u prim %u count %u rt0 %08X",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readyStart).count(),
                 reg(reg::RB_DEPTHCONTROL) & 0xFF, reg(reg::RB_BLENDCONTROL0), edramMode, primitive, count,
                 reg(reg::RB_COLOR_INFO));
        if (!vs || (edramMode == 4 && !ps)) { ++dropped[2]; return; }  // shader
        // Shaped effect mask (always on; LOLLIPOP_TRACE=origmask restores the original): effect
        // sprites write a constant into a second target with MAX blending (the bloom pass keeps
        // those pixels sharp), so each sprite's whole quad lost the haze: a flickering box
        // around fires.
        static const bool originalEffectMask = traceEnabled("origmask");
        if (ps && (ps->info.colorTargetMask & 2) && ((reg(reg::RB_COLOR_MASK) >> 4) & 0xF) &&
            ((reg(reg::RB_BLENDCONTROL1) >> 5) & 7) == 3 && !originalEffectMask) {
            const int kind = (reg(reg::RB_BLENDCONTROL0) & 0x1F) == 6 ? 2 : 1;  // SRC_ALPHA source
            if (CompiledShader* variant = maskVariant(psHash, kind)) ps = variant;
        }
        // Scene haze ([graphics] scene_haze): the HDR composites' depth-of-field weight.
        if (ps && (psHash == 0x01E04C3A77762510ull || psHash == 0xB8E03C77A398F0AAull)) {
            const int haze = (std::clamp)((host::settings().sceneHaze + 5) / 10 * 10, 0, 100);  // one shader per 10%
            if (haze < 100)
                if (CompiledShader* variant = maskVariant(psHash, 1000 + haze)) ps = variant;
        }

        // Direct draws: list primitives whose vertex buffers and indices are all current
        // in the mirror read their indices in the vertex shader, so the index list is
        // neither converted nor uploaded. Strips, fans, quads, inline indices and hot
        // (rewritten every frame) data take the host path below.
        mark(0);
        const uint32_t indexSource = (request.initiator >> 6) & 3;
        const bool wideIndices = (request.initiator >> 11) & 1;
        const auto& bindings = vs->info.vertexFetchConstants;
        const size_t streamCount = (std::min)(bindings.size(), size_t(16));
        static const bool noDirect = traceEnabled("nodirect");
        bool direct = mirror && !noDirect && (primitive <= 4 || primitive == 8) && primitive >= 1 &&
                      (indexSource == 2 || (indexSource == 0 && !(request.indexBase & 3)));
        for (size_t slot = 0; direct && slot < streamCount; ++slot) {
            const uint32_t base = reg::SHADER_CONSTANT_FETCH_00_0 + bindings[slot] * 2;
            const uint32_t size = (std::max)(((reg(base + 1) >> 2) & 0xFFFFFF) * 4, 16u);
            direct = mirrorRange(reg(base) & 0x1FFFFFFC, size);
        }
        if (direct && indexSource == 0) direct = mirrorRange(request.indexBase & 0x1FFFFFFF, count * (wideIndices ? 4 : 2));
        if (findWriter && vsHash == findWriter && !bindings.empty()) {
            const uint32_t base = reg::SHADER_CONSTANT_FETCH_00_0 + bindings[0] * 2;
            const uint32_t address = reg(base) & 0x1FFFFFFC, size = ((reg(base + 1) >> 2) & 0xFFFFFF) * 4;
            static int logged = 0;
            if (logged++ < 20) logf("[writer] draw reads %08X size %X", address, size);
            memory->probeWrites(address >> 12, ((address + (std::max)(size, 4u) - 1) >> 12) - (address >> 12) + 1);
        }

        std::vector<uint32_t>& indices = drawIndices;  // reused across draws
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        bool rectangles = primitive == 8;
        uint32_t vertexCount = count;
        if (direct) {
            topology = primitive == 1 ? D3D11_PRIMITIVE_TOPOLOGY_POINTLIST
                     : primitive == 2 ? D3D11_PRIMITIVE_TOPOLOGY_LINELIST
                     : primitive == 3 ? D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP
                                      : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        } else {
            if (!buildIndices(request, primitive, count, indices, topology, rectangles)) {
                LC_TRACE("draw", "[d3d11] unsupported primitive type %u", primitive);
                ++dropped[6];
                return;
            }
            if (indices.empty()) { ++dropped[3]; return; }  // indices
            vertexCount = uint32_t(indices.size());
        }

        // Render targets.
        const uint32_t surfaceInfo = reg(reg::RB_SURFACE_INFO);
        uint32_t pitch = surfaceInfo & 0x3FFF;
        uint32_t samples = 1u << ((surfaceInfo >> 16) & 3);
        // D3D clears EDRAM through a half-size 4x MSAA surface that aliases the real 1x one
        // (2x2 samples = 2x2 pixels of it). Draw such passes into the 1x surface at twice the
        // coordinates, so the clear reaches the target the title resolves afterwards.
        const bool aliased4x = samples == 4;
        if (aliased4x) {
            pitch *= 2;
            samples = 1;
        }
        const uint32_t colorMask = reg(reg::RB_COLOR_MASK);
        ID3D11RenderTargetView* colorViews[4] = {};
        RenderTarget* firstTarget = nullptr;
        if (edramMode == 4) {
            const uint32_t infoRegisters[4] = {reg::RB_COLOR_INFO, reg::RB_COLOR1_INFO, reg::RB_COLOR2_INFO,
                                               reg::RB_COLOR3_INFO};
            for (int i = 0; i < 4; ++i) {
                if (!((ps->info.colorTargetMask >> i) & 1) || !((colorMask >> (i * 4)) & 0xF)) continue;
                const uint32_t info = reg(infoRegisters[i]);
                if (auto* target = renderTarget(info & 0xFFF, pitch, (info >> 16) & 0xF, samples, false)) {
                    colorViews[i] = target->color;
                    if (!firstTarget) firstTarget = target;
                }
            }
        }
        const uint32_t depthControl = reg(reg::RB_DEPTHCONTROL);
        ID3D11DepthStencilView* depthView = nullptr;
        if (depthControl & 7) {
            const uint32_t info = reg(reg::RB_DEPTH_INFO);
            if (auto* target = renderTarget(info & 0xFFF, pitch, (info >> 16) & 1, samples, true)) {
                depthView = target->depth;
                if (!firstTarget) firstTarget = target;
            }
        }
        if (!firstTarget) {
            if (traceFrame())
                logf("[draw] DROPPED (no target) prim %u count %u vs %016llX ps %016llX colormask %X psmask %X depthctl %08X "
                     "rt %08X depth %08X modecontrol %X",
                     primitive, count, (unsigned long long)vsHash, (unsigned long long)psHash, colorMask,
                     ps ? ps->info.colorTargetMask : 0, depthControl, reg(reg::RB_COLOR_INFO), reg(reg::RB_DEPTH_INFO),
                     reg(reg::RB_MODECONTROL));
            ++dropped[4];
            return;
        }  // target

        // The XDK's clear (a rectangle through the aliased 4x surface, see aliased4x): the host
        // draw of it rasterized nothing, so clear the 1x targets directly. Color comes from
        // the vertex data (stride-0 float4), depth from the rectangle's z, stencil from the reference value.
        if (aliased4x && primitive == 8 && vsHash == kXdkClearVs) {
            const uint32_t fetch0 = reg(reg::SHADER_CONSTANT_FETCH_00_0) & ~3u;
            const uint32_t endian = reg(reg::SHADER_CONSTANT_FETCH_00_0 + 1) & 3;
            auto vertex = [&](int index, int component) {  // 28-byte vertices: x, y, z, ...
                uint32_t raw;
                std::memcpy(&raw, memory->host(Memory::fromPhysical(fetch0 + index * 28 + component * 4)), 4);
                return asFloat(gpuSwap(raw, endian));
            };
            float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
            for (int v = 0; v < 3; ++v) {
                minX = (std::min)(minX, vertex(v, 0)); maxX = (std::max)(maxX, vertex(v, 0));
                minY = (std::min)(minY, vertex(v, 1)); maxY = (std::max)(maxY, vertex(v, 1));
            }
            auto edge = [](float value) { return LONG(std::floor(value + 0.5f)) * 2; };
            const D3D11_RECT rect{edge(minX), edge(minY), edge(maxX), edge(maxY)};
            ID3D11DeviceContext1* context1 = nullptr;
            context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&context1));
            if (context1 && rect.right > rect.left && rect.bottom > rect.top) {
                const D3D11_RECT hostRect = scaled(rect);
                // The clear vertex shader fetches the color with stride 0: float4 at dword 3.
                float color[4];
                for (int i = 0; i < 4; ++i) color[i] = vertex(0, 3 + i);
                for (int i = 0; i < 4; ++i)
                    if (colorViews[i] && ((colorMask >> (i * 4)) & 0xF)) context1->ClearView(colorViews[i], color, &hostRect, 1);
            }
            if (depthView) {
                const UINT flags = ((depthControl >> 2) & 1 ? D3D11_CLEAR_DEPTH : 0) |
                                   (depthControl & 1 ? D3D11_CLEAR_STENCIL : 0);
                const uint32_t stencil = reg(reg::RB_STENCILREFMASK);
                const float depth = std::clamp(vertex(0, 2), 0.0f, 1.0f);
                if (traceFrame())
                    logf("[draw]   XDK clear payload depth %.9g flags %u stencil %08X depthinfo %08X colorinfo %08X pitch %u",
                         depth, flags, stencil, reg(reg::RB_DEPTH_INFO), reg(reg::RB_COLOR_INFO), pitch);
                if (flags) {
                    const D3D11_RECT hostRect = scaled(rect);
                    if (!rectangleDepthClear.draw(device, context, depthView,
                            scaledX(firstTarget->width), scaledY(firstTarget->height), hostRect,
                            flags, depth, UINT8(stencil), UINT8(stencil >> 16)))
                        logf("[d3d11] failed to create rectangle depth/stencil clear pipeline");
                }
                // EDRAM is one memory: the depth written here also lands in a 32-bit color
                // target at the same base (the XDK clears color buffers this way; Lollipop
                // Chainsaw's bottom strip otherwise kept the previous frame).
                const uint32_t depthBase = reg(reg::RB_DEPTH_INFO) & 0xFFF;
                if (context1 && flags == (D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL))
                    for (const auto& [key, target] : renderTargets) {
                        const auto& [base, keyPitch, format, samples, isDepth] = key;
                        if (base != depthBase || keyPitch != pitch || samples != 1 || isDepth || !target.color ||
                            (format != 0 && format != 1))
                            continue;
                        const uint32_t packed = uint32_t(depth * 16777215.0f) << 8 | (stencil & 0xFF);
                        const float color[4] = {((packed >> 16) & 0xFF) / 255.0f, ((packed >> 8) & 0xFF) / 255.0f,
                                                (packed & 0xFF) / 255.0f, (packed >> 24) / 255.0f};
                        const D3D11_RECT hostRect = scaled(rect);
                        context1->ClearView(target.color, color, &hostRect, 1);
                    }
            }
            release(context1);
            if (traceFrame())
                logf("[draw]   XDK clear %ld,%ld-%ld,%ld color %d depth %d", rect.left, rect.top, rect.right, rect.bottom,
                     colorViews[0] != nullptr, depthView != nullptr);
            forgetBoundState();
            return;
        }

        // Uploads: vertex data per binding, then the index list.
        SharedConstants shared{};
        for (int i = 0; i < 8; ++i) shared.bools[i] = reg(reg::SHADER_CONSTANT_BOOL_000_031 + i);
        for (int i = 0; i < 64; ++i) shared.loops[i] = reg(reg::SHADER_CONSTANT_LOOP_00 + i);
        if (direct) {
            for (size_t slot = 0; slot < streamCount; ++slot) {
                const uint32_t base = reg::SHADER_CONSTANT_FETCH_00_0 + bindings[slot] * 2;
                shared.vertexEndian[slot] = (reg(base + 1) & 3) | 4;
                shared.vertexBase[slot] = reg(base) & 0x1FFFFFFC;
            }
            shared.draw[0] = indexSource == 2 ? ~0u : request.indexBase & 0x1FFFFFFF;
            shared.draw[1] = reg(reg::VGT_INDX_OFFSET);
            shared.draw[2] = indexSource == 2 ? 0 : 1 | (wideIndices ? 2 : 0) | (request.indexEndian & 3) << 2;
        } else {
        // Vertex data not current in the mirror is copied for every draw: dynamic buffers
        // change between draws of a frame. Streams indexed by the raw vertex index copy
        // only the bytes this draw's index range can reach.
        uint32_t minIndex = ~0u, maxIndex = 0;
        for (const uint32_t index : indices) {
            minIndex = (std::min)(minIndex, index);
            maxIndex = (std::max)(maxIndex, index);
        }
        const uint32_t indexOffset = reg(reg::VGT_INDX_OFFSET);
        const uint32_t firstVertex = minIndex + indexOffset, lastVertex = maxIndex + indexOffset;
        const bool rangeKnown = !indices.empty() && firstVertex <= lastVertex;  // no wraparound
        // Plan every upload of this draw first: they must land in the same ring
        // generation, since a wrap renames the buffer the draw will read.
        struct StreamUpload { uint32_t address, start, length; bool mirrored; };
        StreamUpload streams[16];
        uint64_t total = (uint64_t(indices.size()) * 4 + 15) & ~15ull;
        for (size_t slot = 0; slot < streamCount; ++slot) {
            const uint32_t base = reg::SHADER_CONSTANT_FETCH_00_0 + bindings[slot] * 2;
            const uint32_t word0 = reg(base), word1 = reg(base + 1);
            const uint32_t address = word0 & ~3u, size = (std::max)(((word1 >> 2) & 0xFFFFFF) * 4, 16u);
            shared.vertexEndian[slot] = word1 & 3;
            static const bool vbStats = traceEnabled("vbstats"), wholeBuffers = traceEnabled("wholevb");
            if (vbStats) vertexStats[{address, size}]++;
            uint64_t start = 0, end = size;
            if (rangeKnown && slot < vs->info.vertexStreams.size() && vs->info.vertexStreams[slot].direct &&
                !wholeBuffers) {
                const auto& stream = vs->info.vertexStreams[slot];
                start = (uint64_t(firstVertex) * stream.minStride + stream.minOffset) * 4;
                end = (std::min)((uint64_t(lastVertex) * stream.maxStride + stream.maxEnd) * 4, uint64_t(size));
                if (start >= end) start = end = 0;  // out of range: the draw reads nothing valid
            }
            streams[slot] = {address, uint32_t(start), (std::max)(uint32_t(end - start), 16u), false};
            streams[slot].mirrored = mirrorRange((address & 0x1FFFFFFF) + uint32_t(start), streams[slot].length);
            if (streams[slot].mirrored) shared.vertexEndian[slot] |= 4;  // read from the mirror
            else total += (uint64_t(streams[slot].length) + 15) & ~15ull;
        }
        mark(1);
        reserveUploads(total);
        for (size_t slot = 0; slot < streamCount; ++slot) {
            const auto& stream = streams[slot];
            if (stream.mirrored) {
                shared.vertexBase[slot] = stream.address & 0x1FFFFFFF;
                continue;
            }
            const uint32_t offset = upload(memory->host(Memory::fromPhysical(stream.address + stream.start)), stream.length);
            // The shader adds (index * stride + offset) * 4 to the base; wraparound is intended.
            shared.vertexBase[slot] = offset == ~0u ? ~0u : offset - stream.start;
        }
        shared.draw[0] = upload(indices.data(), uint32_t(indices.size() * 4));
        shared.draw[1] = reg(reg::VGT_INDX_OFFSET);
        endUploads();
        if (shared.draw[0] == ~0u) { ++dropped[5]; return; }  // upload
        }

        // Guest screen space -> host clip space.
        mark(2);
        const uint32_t vte = reg(reg::PA_CL_VTE_CNTL);
        const float width = float(firstTarget->width), height = float(firstTarget->height);
        float scale[3] = {1, 1, 1}, offset[3] = {0, 0, 0};
        for (int axis = 0; axis < 3; ++axis) {
            if ((vte >> (axis * 2)) & 1) scale[axis] = asFloat(reg(reg::PA_CL_VPORT_XSCALE + axis * 2));
            if ((vte >> (axis * 2 + 1)) & 1) offset[axis] = asFloat(reg(reg::PA_CL_VPORT_XSCALE + axis * 2 + 1));
        }
        // UE3 generates its 16^3 color table in sixteen 16x16 rectangles of a
        // 512x16 atlas. These texels are data, not screen pixels. Upscaling this
        // pass moves its first sample below zero; the shader's frac then wraps
        // into the previous LUT column, turning dark scene pixels bright red.
        // D24S8 depth-only targets are shadow lookup data. UE3's manual PCF
        // uses GET_WEIGHTS and half-texel offsets on the guest texel grid.
        // Enlarging the depth map without changing those weights mixes grids.
        const bool nativeShadow = nativeShadowMaps && firstTarget->depth && firstTarget->samples == 1 &&
                                  firstTarget->format == DXGI_FORMAT_R24G8_TYPELESS;
        const bool colorLookup = isColorLookupAtlas(firstTarget->format, firstTarget->samples, depthControl,
                                                    scale[0], scale[1], offset[0], offset[1]);
        const bool nativeLookup = nativeShadow || colorLookup;
        firstTarget->nativeLookup = nativeLookup;
        // Ultrawide: 2D (the HUD after the scene composite; whole frames without one: menus,
        // movies, loading screens) is squeezed back to 16:9 around the picture's middle.
        const bool squeeze = !nativeLookup && squeezeX(*firstTarget);
        if (squeeze) {
            ++squeezedDraws;
            scale[0] /= wideFactor;
            offset[0] = kGuestFrameCenter + (offset[0] - kGuestFrameCenter) / wideFactor;
        }
        if ((reg(reg::PA_SU_SC_MODE_CNTL) >> 16) & 1) {
            const uint32_t windowOffset = reg(reg::PA_SC_WINDOW_OFFSET);
            offset[0] += float(int32_t(windowOffset << 17) >> 17);
            offset[1] += float(int32_t(windowOffset << 1) >> 17);
        }
        // D3D9-style pixel centers sit at integer coordinates.
        if (!(reg(reg::PA_SU_VTX_CNTL) & 1)) {
            offset[0] += 0.5f;
            offset[1] += 0.5f;
        }
        if (colorLookup) offset[0] -= kColorLookupBias;
        if (aliased4x)
            for (int axis = 0; axis < 2; ++axis) {
                scale[axis] *= 2;
                offset[axis] *= 2;
            }
        shared.positionScale[0] = scale[0] * 2.0f / width;
        shared.positionScale[1] = -scale[1] * 2.0f / height;
        shared.positionScale[2] = scale[2];
        shared.positionOffset[0] = offset[0] * 2.0f / width - 1.0f;
        shared.positionOffset[1] = 1.0f - offset[1] * 2.0f / height;
        shared.positionOffset[2] = offset[2];
        // Enhanced lighting: depth-writing draws vote for the camera projection that ambient
        // occlusion rebuilds view positions with (post_effects.h).
        if (depthView && (depthControl & 4) && postEffects.wantsProjection())
            postEffects.noteProjection(reinterpret_cast<const float*>(registers) + reg::SHADER_CONSTANT_000_X, scale[2],
                                       offset[2]);
        const uint32_t colorControl = reg(reg::RB_COLORCONTROL);
        shared.alphaTest[0] = (colorControl >> 3) & 1 ? float(colorControl & 7) : 7.0f;
        shared.alphaTest[1] = asFloat(reg(reg::RB_ALPHA_REF));
        // Alpha to coverage (bit 4; foliage) without multisampling: cut out below one half.
        if (((colorControl >> 4) & 1) && !((colorControl >> 3) & 1)) {
            shared.alphaTest[0] = 6.0f;  // >=
            shared.alphaTest[1] = 0.5f;
        }
        const uint32_t colorFormat0 = (reg(reg::RB_COLOR_INFO) >> 16) & 0xF;
        const uint32_t colorInfoRegisters[] = {reg::RB_COLOR_INFO, reg::RB_COLOR1_INFO,
                                               reg::RB_COLOR2_INFO, reg::RB_COLOR3_INFO};
        for (unsigned i = 0; i < 4; ++i)
            shared.colorExponent[i] = float(int32_t(reg(colorInfoRegisters[i]) << 6) >> 26);
        shared.alphaTest[2] = colorFormat0 == 3 || colorFormat0 == 12 ? 31.875f : 0.0f;
        // Param gen: SQ_PROGRAM_CNTL bit 18, register in SQ_CONTEXT_MISC bits 8-15.
        shared.alphaTest[3] = (reg(reg::SQ_PROGRAM_CNTL) >> 18) & 1
                                  ? float(((reg(reg::SQ_CONTEXT_MISC) >> 8) & 0xFF) + 1)
                                  : 0.0f;
        shared.positionScale[3] = nativeLookup ? 1.0f : 1.0f / renderScale;
        for (int i = 0; i < 16; ++i) {
            shared.textureSize[i][0] = shared.textureSize[i][1] = shared.textureSize[i][2] = 1.0f;
            shared.textureSize[i][3] = 1.0f;  // 2^exp_adjust of the fetch constant
            shared.textureScale[i][0] = shared.textureScale[i][1] = 1.0f;
            shared.textureSwizzle[i] = 0 | 1 << 3 | 2 << 6 | 3 << 9;
        }
        ID3D11ShaderResourceView* pixelViews[16]{};
        ID3D11ShaderResourceView* vertexViews[16]{};
        ID3D11SamplerState* pixelSamplers[16]{};
        ID3D11SamplerState* vertexSamplers[16]{};
        // Vertex and pixel shaders share SharedConstants; pixel bindings win on overlap.
        mark(3);
        const UINT vertexViewCount = bindTextures(vs->info, shared, vertexViews, vertexSamplers);
        const UINT pixelViewCount = ps ? bindTextures(ps->info, shared, pixelViews, pixelSamplers) : 0;
        // Uploading or mipmapping a texture draws with its own pipeline state.
        mark(4);
        if (textures.pipelineChanges() != texturePipelineChanges) {
            texturePipelineChanges = textures.pipelineChanges();
            forgetBoundState();
        }
        if (ps && psHash == kSceneCompositeShader) {
            if (postEffects.enabled()) substituteCompositeScene(ps->info, pixelViews, pixelViewCount);
        } else if (ps && isHdrComposite(vsHash, psHash, ps->info)) {
            // processed after the draw (processAfterHdrComposite)
        } else if (ps && psHash == kBloomShrinkShader) {
            if (renderScale >= 2 && host::settings().stableBloom)
                substituteBloomSource(ps->info, pixelViews, pixelViewCount);
        } else if (ps && (rectangles || count <= 6) && tracePostFx && firstTarget->samples == 1 && pixelViewCount >= 2) {
            noteCompositeCandidate(psHash, ps->info, pixelViewCount, *firstTarget);
        }
        beginConstantBatch();
        if (!bound.sharedValid || std::memcmp(&shared, &bound.shared, sizeof(shared)) != 0) {
            bound.shared = shared;
            bound.sharedValid = true;
            writeConstants(2, &bound.shared, sizeof(shared));
        }
        // User clip planes: PA_CL_CLIP_CNTL enables them unless clipping is disabled.
        // UCP_CULL_ONLY (bit 17, whole primitives culled) is approximated by clipping.
        static const bool noUserClip = traceEnabled("noucp");
        ClipConstants clip{};
        const uint32_t clipControl = reg(reg::PA_CL_CLIP_CNTL);
        clip.enabled[0] = (clipControl >> 16) & 1 || noUserClip ? 0 : clipControl & 63;
        for (int plane = 0; plane < 6; ++plane)
            if ((clip.enabled[0] >> plane) & 1)
                for (int lane = 0; lane < 4; ++lane) clip.planes[plane][lane] = asFloat(reg(reg::PA_CL_UCP_0_X + plane * 4 + lane));
        if (!bound.clipValid || std::memcmp(&clip, &bound.clip, sizeof(clip)) != 0) {
            bound.clip = clip;
            bound.clipValid = true;
            writeBuffer(clipConstants, &clip, sizeof(clip));
        }

        const auto constantsStart = stamp();
        // Constant buffers are rewritten only when the registers changed.
        // The command processor flags constant register writes (constantsWritten);
        // the registers hold the floats in buffer layout, so they are copied as is.
        static const bool alwaysConstants = traceEnabled("noconstskip");
        // std::atomic<uint32_t> has uint32_t's layout; only this thread writes them.
        const auto* constantRegisters = reinterpret_cast<const uint32_t*>(registers) + reg::SHADER_CONSTANT_000_X;
        // Titles rewrite constants with the same values between draws: a 4 KB compare
        // with the last upload is much cheaper than mapping the buffer again.
        // Only the prefix the shader reads (in 16-constant steps) is compared and uploaded; the
        // binding still spans 256 constants. constantsValid says how much of the bound block is
        // known to match: a later shader that reads more uploads again.
        auto updateConstants = [&](int slot, const CompiledShader* shader, float* last, const uint32_t* source) {
            const uint32_t used = alwaysConstants ? 256u : (std::min)((shader->info.constantsRead + 15) & ~15u, 256u);
            const bool written = constantsWritten[slot].exchange(false, std::memory_order_relaxed);
            if (!alwaysConstants && !written && constantsValid[slot] >= used) return;
            if (used == 0) {  // reads no constants: nothing to upload, nothing known
                if (written) constantsValid[slot] = 0;
                return;
            }
            const size_t bytes = size_t(used) * 16;
            if (alwaysConstants || constantsValid[slot] < used || std::memcmp(last, source, bytes) != 0) {
                std::memcpy(last, source, bytes);
                writeConstants(slot, last, UINT(bytes));
            }
            constantsValid[slot] = used;
        };
        updateConstants(0, vs, lastVertexConstants, constantRegisters);
        if (ps) updateConstants(1, ps, lastPixelConstants, constantRegisters + 1024);
        endConstantBatch();
        addTime(hostTime[4], constantsStart);
        // LOLLIPOP_TRACE=judder: the first static-mesh draw's view-projection rows (c0-c3) per
        // frame, to follow where the player lands on screen (pair with trace 'playerpos').
        static const bool traceJudder = traceEnabled("judder");
        if (traceJudder && vsHash == 0x823563D4BC2C4D10ull && judderFrame != frames) {
            judderFrame = frames;
            const auto* c = reinterpret_cast<const float*>(constantRegisters);
            logf("[judder] %llu %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g",
                 (unsigned long long)(frames + 1), c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10],
                 c[11], c[12], c[13], c[14], c[15]);
        }

        // Pipeline (only what changed since the last draw).
        if (!bound.valid) {
            context->IASetInputLayout(nullptr);
            ID3D11Buffer* vsBuffers[3] = {vertexConstants, sharedConstants, clipConstants};
            context->VSSetConstantBuffers(0, 3, vsBuffers);
            ID3D11Buffer* psBuffers[2] = {pixelConstants, sharedConstants};
            context->PSSetConstantBuffers(0, 2, psBuffers);
            if (constantRing)
                for (int slot = 0; slot < 3; ++slot) bindConstantBlock(slot);
        }
        if (!bound.valid || std::memcmp(colorViews, bound.colors, sizeof(colorViews)) != 0 || depthView != bound.depth) {
            context->OMSetRenderTargets(4, colorViews, depthView);
            std::memcpy(bound.colors, colorViews, sizeof(colorViews));
            bound.depth = depthView;
            forgetTextureBindings();
        }
        const D3D11_VIEWPORT viewport{0, 0, nativeLookup ? width : float(scaledX(UINT(width))),
                                     nativeLookup ? height : float(scaledY(UINT(height))), 0, 1};
        if (!bound.valid || std::memcmp(&viewport, &bound.viewport, sizeof(viewport)) != 0) {
            context->RSSetViewports(1, &viewport);
            bound.viewport = viewport;
        }
        const uint32_t scissorTl = reg(reg::PA_SC_WINDOW_SCISSOR_TL), scissorBr = reg(reg::PA_SC_WINDOW_SCISSOR_BR);
        D3D11_RECT scissor{LONG(scissorTl & 0x7FFF), LONG((scissorTl >> 16) & 0x7FFF),
                           LONG(scissorBr & 0x7FFF), LONG((scissorBr >> 16) & 0x7FFF)};
        // The window offset moves the scissor too unless bit 31 disables it.
        if (!(scissorTl >> 31)) {
            const uint32_t windowOffset = reg(reg::PA_SC_WINDOW_OFFSET);
            const LONG dx = int32_t(windowOffset << 17) >> 17, dy = int32_t(windowOffset << 1) >> 17;
            scissor.left = (std::max)(LONG(0), scissor.left + dx);
            scissor.right = (std::max)(LONG(0), scissor.right + dx);
            scissor.top = (std::max)(LONG(0), scissor.top + dy);
            scissor.bottom = (std::max)(LONG(0), scissor.bottom + dy);
        }
        if (squeeze) {  // HUD clip rectangles follow their squeezed elements
            auto squeezed = [&](LONG x) {
                return LONG(std::lround(kGuestFrameCenter + (float(x) - kGuestFrameCenter) / wideFactor));
            };
            scissor.left = (std::max)(LONG(0), squeezed(scissor.left));
            scissor.right = (std::max)(scissor.left, squeezed(scissor.right));
        }
        if (aliased4x) {
            scissor.left *= 2;
            scissor.top *= 2;
            scissor.right = (std::min)(LONG(8192), scissor.right * 2);
            scissor.bottom = (std::min)(LONG(8192), scissor.bottom * 2);
        }
        const D3D11_RECT hostScissor = nativeLookup ? scissor : scaled(scissor);
        if (!bound.valid || std::memcmp(&hostScissor, &bound.scissor, sizeof(hostScissor)) != 0) {
            context->RSSetScissorRects(1, &hostScissor);
            bound.scissor = hostScissor;
        }
        auto* raster = rasterState(reg(reg::PA_SU_SC_MODE_CNTL), (reg(reg::PA_CL_CLIP_CNTL) >> 16) & 1,
            primitive >= 4 && !rectangles, (nativeLookup ? 1.0f : renderScale) * (aliased4x ? 2.0f : 1.0f));
        if (!bound.valid || raster != bound.raster) {
            context->RSSetState(raster);
            bound.raster = raster;
        }
        const uint32_t blendControl[4] = {reg(reg::RB_BLENDCONTROL0), reg(reg::RB_BLENDCONTROL1),
                                          reg(reg::RB_BLENDCONTROL2), reg(reg::RB_BLENDCONTROL3)};
        const float blendColor[4] = {asFloat(reg(reg::RB_BLEND_RED)), asFloat(reg(reg::RB_BLEND_RED + 1)),
                                     asFloat(reg(reg::RB_BLEND_RED + 2)), asFloat(reg(reg::RB_BLEND_RED + 3))};
        auto* blend = blendState(blendControl, colorMask);
        if (!bound.valid || blend != bound.blend || std::memcmp(blendColor, bound.blendColor, sizeof(blendColor)) != 0) {
            context->OMSetBlendState(blend, blendColor, 0xFFFFFFFF);
            bound.blend = blend;
            std::memcpy(bound.blendColor, blendColor, sizeof(blendColor));
        }
        const uint32_t stencil = reg(reg::RB_STENCILREFMASK);
        static const bool noDepth = traceEnabled("nodepth");
        // LOLLIPOP_NODEPTH_PS=<hash>: depth test off for one pixel shader (debugging).
        static const uint64_t noDepthShader = [] {
            char value[32]{};
            return GetEnvironmentVariableA("LOLLIPOP_NODEPTH_PS", value, sizeof(value)) ? strtoull(value, nullptr, 16) : 0ull;
        }();
        const bool skipDepth = noDepth || (noDepthShader && psHash == noDepthShader);
        auto* depthStencil = depthState(skipDepth ? 0 : depthControl, stencil);
        if (!bound.valid || depthStencil != bound.depthStencil || (stencil & 0xFF) != bound.stencilRef) {
            context->OMSetDepthStencilState(depthStencil, stencil & 0xFF);
            bound.depthStencil = depthStencil;
            bound.stencilRef = stencil & 0xFF;
        }
        if (!bound.valid || topology != bound.topology) {
            context->IASetPrimitiveTopology(topology);
            bound.topology = topology;
        }
        if (!bound.valid || vs->vertex != bound.vertex) {
            context->VSSetShader(vs->vertex, nullptr, 0);
            bound.vertex = vs->vertex;
        }
        if (ID3D11Buffer* templateConstants = vs->useTemplate ? vs->templateConstants : nullptr;
            !bound.valid || templateConstants != bound.vertexTemplate) {
            context->VSSetConstantBuffers(3, 1, &templateConstants);
            bound.vertexTemplate = templateConstants;
        }
        if (!bound.texturesValid) {
            ID3D11ShaderResourceView* vertexData[2] = {ringView, mirrorView};
            context->VSSetShaderResources(0, mirrorView ? 2 : 1, vertexData);
        }
        if (vertexViewCount &&
            (std::memcmp(vertexViews, bound.vertexViews, vertexViewCount * sizeof(vertexViews[0])) != 0 ||
             std::memcmp(vertexSamplers, bound.vertexSamplers, vertexViewCount * sizeof(vertexSamplers[0])) != 0)) {
            context->VSSetShaderResources(8, vertexViewCount, vertexViews);
            context->VSSetSamplers(0, vertexViewCount, vertexSamplers);
            std::memcpy(bound.vertexViews, vertexViews, sizeof(vertexViews));
            std::memcpy(bound.vertexSamplers, vertexSamplers, sizeof(vertexSamplers));
        }
        ID3D11GeometryShader* geometry = rectangles ? rectangleShader : nullptr;
        if (!bound.valid || geometry != bound.geometry) {
            context->GSSetShader(geometry, nullptr, 0);
            bound.geometry = geometry;
        }
        if (ps) {
            // LOLLIPOP_FLAT_PRIM=<type> limits the magenta override to one primitive type.
            static const int flatPrimitive = [] {
                char value[16]{};
                return GetEnvironmentVariableA("LOLLIPOP_FLAT_PRIM", value, sizeof(value)) ? atoi(value) : -1;
            }();
            static const bool flatAll = traceEnabled("flat");
            const bool flat = flatAll || int(primitive) == flatPrimitive;
            ID3D11PixelShader* pixel = flat ? flatShader : ps->pixel;
            if (!bound.valid || pixel != bound.pixel) {
                context->PSSetShader(pixel, nullptr, 0);
                bound.pixel = pixel;
            }
            if (pixelViewCount &&
                (std::memcmp(pixelViews, bound.pixelViews, pixelViewCount * sizeof(pixelViews[0])) != 0 ||
                 std::memcmp(pixelSamplers, bound.pixelSamplers, pixelViewCount * sizeof(pixelSamplers[0])) != 0)) {
                context->PSSetShaderResources(0, pixelViewCount, pixelViews);
                context->PSSetSamplers(0, pixelViewCount, pixelSamplers);
                std::memcpy(bound.pixelViews, pixelViews, sizeof(pixelViews));
                std::memcpy(bound.pixelSamplers, pixelSamplers, sizeof(pixelSamplers));
            }
        } else if (!bound.valid || bound.pixel) {
            context->PSSetShader(nullptr, nullptr, 0);
            bound.pixel = nullptr;
        }
        bound.texturesValid = true;  // the vertex data views (t0, t1) are bound
        bound.valid = true;
        if (traceFrame()) {
            logf("[draw] prim %u count %u -> %u vs %016llX ps %016llX rt %08X/%08X depth %08X ctl %08X mask %X "
                 "mode %X clip %X vte %X scale %.3f %.3f %.3f off %.3f %.3f %.3f scissor %ld,%ld-%ld,%ld target %ux%u",
                 primitive, count, vertexCount, (unsigned long long)vsHash, (unsigned long long)psHash,
                 reg(reg::RB_SURFACE_INFO), reg(reg::RB_COLOR_INFO), reg(reg::RB_DEPTH_INFO), depthControl, colorMask,
                 reg(reg::PA_SU_SC_MODE_CNTL), reg(reg::PA_CL_CLIP_CNTL), vte, scale[0], scale[1], scale[2], offset[0], offset[1], offset[2], scissor.left, scissor.top,
                 scissor.right, scissor.bottom, firstTarget->width, firstTarget->height);
            logf("[draw]   polygon offset front=%08X/%08X back=%08X/%08X", reg(0x2380), reg(0x2381), reg(0x2382), reg(0x2383));
            const auto* diagnosticConstants = reinterpret_cast<const float*>(lastPixelConstants);
            logf("[draw]   ps c0 %.9g %.9g %.9g %.9g", diagnosticConstants[0], diagnosticConstants[1],
                 diagnosticConstants[2], diagnosticConstants[3]);
            logf("[draw]   window offset %08X scissor tl %08X br %08X blend %08X colorcontrol %08X alpharef %08X",
                 reg(reg::PA_SC_WINDOW_OFFSET), scissorTl, scissorBr, reg(reg::RB_BLENDCONTROL0),
                 reg(reg::RB_COLORCONTROL), reg(reg::RB_ALPHA_REF));
            if (colorMask & 0xFFF0)
                logf("[draw]   mrt color1-3 %08X %08X %08X blend1-3 %08X %08X %08X", reg(reg::RB_COLOR1_INFO),
                     reg(reg::RB_COLOR1_INFO + 1), reg(reg::RB_COLOR1_INFO + 2), reg(reg::RB_BLENDCONTROL1),
                     reg(reg::RB_BLENDCONTROL2), reg(reg::RB_BLENDCONTROL3));
        }
        // LOLLIPOP_PROBE_VS=<hash>: on traced frames, print that shader's constants and first vertices.
        static const uint64_t probeShader = [] {
            char value[32]{};
            return GetEnvironmentVariableA("LOLLIPOP_PROBE_VS", value, sizeof(value)) ? strtoull(value, nullptr, 16) : 0ull;
        }();
        if (traceFrame() && probeShader && vsHash == probeShader) {
            for (int c = 0; c < 256; ++c) {
                const float x = asFloat(reg(reg::SHADER_CONSTANT_000_X + c * 4)), y = asFloat(reg(reg::SHADER_CONSTANT_000_X + c * 4 + 1)),
                            z = asFloat(reg(reg::SHADER_CONSTANT_000_X + c * 4 + 2)), w = asFloat(reg(reg::SHADER_CONSTANT_000_X + c * 4 + 3));
                if (x || y || z || w) logf("[probe]   c%d = %g %g %g %g", c, x, y, z, w);
            }
            for (int b = 0; b < 8; ++b) logf("[probe]   bool %d = %08X", b, reg(reg::SHADER_CONSTANT_BOOL_000_031 + b));
            if (!bindings.empty()) {
                const uint32_t base = reg::SHADER_CONSTANT_FETCH_00_0 + bindings[0] * 2;
                const uint32_t address = reg(base) & ~3u, endian = reg(base + 1) & 3;
                // LOLLIPOP_PROBE_VERTICES=<n>: first n vertices of binding 0, in its own stride.
                static const uint32_t probeCount = [] {
                    char value[16]{};
                    return GetEnvironmentVariableA("LOLLIPOP_PROBE_VERTICES", value, sizeof(value)) ? uint32_t(atoi(value)) : 2u;
                }();
                const uint32_t stride = vs->info.vertexStreams.empty() ? 10 : (std::max)(1u, vs->info.vertexStreams[0].maxStride);
                for (uint32_t v = 0; v < probeCount; ++v) {
                    std::string words;
                    char cell[16];
                    for (uint32_t k = 0; k < stride && k < 16; ++k) {
                        uint32_t raw;
                        std::memcpy(&raw, memory->host(Memory::fromPhysical(address + (v * stride + k) * 4)), 4);
                        snprintf(cell, sizeof(cell), " %08X", gpuSwap(raw, endian));
                        words += cell;
                    }
                    logf("[probe]   vertex %u:%s", v, words.c_str());
                }
            }
        }
        ID3D11Query* statistics = nullptr;
        if (traceFrame()) {
            const D3D11_QUERY_DESC query{D3D11_QUERY_PIPELINE_STATISTICS, 0};
            device->CreateQuery(&query, &statistics);
            context->Begin(statistics);
        }
        const auto drawStart = stamp();
        if (reg(reg::PA_SC_WINDOW_OFFSET)) ++tileDraws[1]; else ++tileDraws[0];
        if (flickerLog) {
            char line[512];
            const uint32_t fetchBase = reg::SHADER_CONSTANT_FETCH_00_0 + (vs->info.vertexFetchConstants.empty() ? 0 : vs->info.vertexFetchConstants[0] * 2);
            snprintf(line, sizeof(line),
                     "prim %u n %u vs %016llX ps %016llX rt %08X wo %08X sc %ld,%ld-%ld,%ld scale %.1f %.1f off %.1f %.1f vb %08X/%u ib %08X mode %X "
                     "vc %016llX pc %016llX vd %016llX",
                     primitive, count, (unsigned long long)vsHash, (unsigned long long)psHash, reg(reg::RB_COLOR_INFO),
                     reg(reg::PA_SC_WINDOW_OFFSET), scissor.left, scissor.top, scissor.right, scissor.bottom, scale[0],
                     scale[1], offset[0], offset[1], reg(fetchBase) & ~3u, ((reg(fetchBase + 1) >> 2) & 0xFFFFFF) * 4,
                     request.indexBase, reg(reg::PA_SU_SC_MODE_CNTL), (unsigned long long)hashFloats(lastVertexConstants),
                     (unsigned long long)hashFloats(lastPixelConstants),
                     (unsigned long long)sampleChecksum(memory->host(Memory::fromPhysical(reg(fetchBase) & ~3u)),
                                                        (std::min)(4096u, (std::max)(16u, ((reg(fetchBase + 1) >> 2) & 0xFFFFFF) * 4))));
            frameLog.emplace_back(line);
        }
        if (vs->streamOut && traceFrame()) {
            // Capture the first vertices' outputs (debug), then draw normally.
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = 32 * 64;
            desc.BindFlags = D3D11_BIND_STREAM_OUTPUT;
            ID3D11Buffer* target = nullptr;
            device->CreateBuffer(&desc, nullptr, &target);
            desc.BindFlags = 0;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Buffer* staging = nullptr;
            device->CreateBuffer(&desc, nullptr, &staging);
            const UINT zero = 0;
            ID3D11GeometryShader* previous = nullptr;
            context->GSGetShader(&previous, nullptr, nullptr);
            context->GSSetShader(vs->streamOut, nullptr, 0);
            context->SOSetTargets(1, &target, &zero);
            const D3D11_PRIMITIVE_TOPOLOGY topologyBefore = topology;
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
            context->Draw((std::min)(UINT(vertexCount), 64u), 0);
            ID3D11Buffer* none = nullptr;
            context->SOSetTargets(1, &none, &zero);
            context->GSSetShader(previous, nullptr, 0);
            release(previous);
            context->IASetPrimitiveTopology(topologyBefore);
            forgetBoundState();
            context->CopyResource(staging, target);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
                const float* v = static_cast<const float*>(mapped.pData);
                for (int i = 0; i < 6; ++i)
                    logf("[probe]   out %d: pos %g %g %g %g  t %g %g %g %g", i, v[i * 8], v[i * 8 + 1], v[i * 8 + 2],
                         v[i * 8 + 3], v[i * 8 + 4], v[i * 8 + 5], v[i * 8 + 6], v[i * 8 + 7]);
                context->Unmap(staging, 0);
            }
            release(staging);
            release(target);
        }
        static uint32_t captureIndex = 0;
        const bool selectedCapture = frames == liveCaptureFxFrame && captureShader == psHash &&
                                     firstTarget->color && selectedCaptureCount < 8;
        if (selectedCapture) {
            CreateDirectoryA("build/draw-captures", nullptr);
            char path[160];
            snprintf(path, sizeof(path), "build/draw-captures/%u_%u_%016llX_before.bmp",
                     uint32_t(frames), captureIndex, (unsigned long long)psHash);
            saveTexture(firstTarget->texture, path, 0, 0.125f);
        }
        gpuPass(psHash);
        context->Draw(UINT(vertexCount), 0);
        // Opt-in pass isolation: capture after matching draws on a traced frame.
        // No render state is changed; game-derived images stay under ignored build/.
        static const uint32_t captureCount = [] {
            char value[32]{};
            return GetEnvironmentVariableA("LOLLIPOP_CAPTURE_DRAW_COUNT", value, sizeof(value))
                       ? uint32_t(strtoul(value, nullptr, 10)) : 0u;
        }();
        const bool captureFx = frames == liveCaptureFxFrame && (captureShader
            ? selectedCapture : (blendControl[0] & 0x1FFF) != 1);
        if (((captureCount && (count == captureCount || (captureCount == 6 && count == 4)) && traceFrame()) || captureFx) && firstTarget->color) {
            CreateDirectoryA("build/draw-captures", nullptr);
            char path[160];
            snprintf(path, sizeof(path), "build/draw-captures/%u_%u_%016llX.bmp",
                     uint32_t(frames), captureIndex++, (unsigned long long)psHash);
            saveTexture(firstTarget->texture, path, 0, selectedCapture ? 0.125f : 1.0f);
            if (selectedCapture) ++selectedCaptureCount;
            auto saveConstants = [&](const char* suffix, const void* data, size_t size) {
                snprintf(path, sizeof(path), "build/draw-captures/%u_%u_%s.bin", uint32_t(frames), captureIndex - 1, suffix);
                if (FILE* file = fopen(path, "wb")) {
                    fwrite(data, 1, size, file);
                    fclose(file);
                }
            };
            saveConstants("psconst", lastPixelConstants, sizeof(lastPixelConstants));
            saveConstants("vsconst", lastVertexConstants, sizeof(lastVertexConstants));
            saveConstants("shared", &shared, sizeof(shared));
            for (UINT slot = 0; slot < pixelViewCount; ++slot) {
                if (!pixelViews[slot]) continue;
                D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
                pixelViews[slot]->GetDesc(&viewDesc);
                logf("[capture] texture %u DXGI %u swizzle %08X", slot, uint32_t(viewDesc.Format), shared.textureSwizzle[slot]);
                ID3D11Resource* resource = nullptr;
                ID3D11Texture2D* texture = nullptr;
                pixelViews[slot]->GetResource(&resource);
                if (resource && SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture)))) {
                    snprintf(path, sizeof(path), "build/draw-captures/%u_%u_t%u.bmp", uint32_t(frames), captureIndex - 1, slot);
                    saveTexture(texture, path);
                    D3D11_TEXTURE2D_DESC captured{};
                    texture->GetDesc(&captured);
                    if (viewDesc.Format == DXGI_FORMAT_R8G8B8A8_SNORM)
                        for (UINT level = 1; level < captured.MipLevels; ++level) {
                            snprintf(path, sizeof(path), "build/draw-captures/%u_%u_t%u_m%u.bmp",
                                     uint32_t(frames), captureIndex - 1, slot, level);
                            saveTexture(texture, path, level);
                        }
                }
                release(texture);
                release(resource);
            }
        }
        const bool hdrComposite = ps && isHdrComposite(vsHash, psHash, ps->info);
        if (hdrComposite || psHash == kSceneCompositeShader) sceneComposited = true;
        if (hdrComposite && postEffects.enabled()) processAfterHdrComposite(*firstTarget, hostScissor);
        if ((psHash == kSceneCompositeShader || hdrComposite) && renderer.hdrOutput()) copySceneOnly(*firstTarget, hostScissor);
        addTime(hostTime[5], drawStart);
        if (statistics) {
            context->End(statistics);
            D3D11_QUERY_DATA_PIPELINE_STATISTICS data{};
            while (context->GetData(statistics, &data, sizeof(data), 0) == S_FALSE) {}
            logf("[draw]   stats: vs %llu, clipper in %llu out %llu, ps %llu", data.VSInvocations, data.CInvocations,
                 data.CPrimitives, data.PSInvocations);
            // LOLLIPOP_TRACE=d3ddebug: the debug layer's messages about this draw.
            ID3D11InfoQueue* queue = nullptr;
            if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&queue)))) {
                for (UINT64 i = 0, n = queue->GetNumStoredMessages(); i < n && i < 8; ++i) {
                    SIZE_T length = 0;
                    queue->GetMessage(i, nullptr, &length);
                    std::vector<char> buffer(length);
                    auto* message = reinterpret_cast<D3D11_MESSAGE*>(buffer.data());
                    if (SUCCEEDED(queue->GetMessage(i, message, &length)))
                        logf("[draw]   d3d11: %.*s", int(message->DescriptionByteLength), message->pDescription);
                }
                queue->ClearStoredMessages();
                queue->Release();
            }
            // LOLLIPOP_TRACE_PS=<hash>: that pixel shader's nonzero float constants.
            static const uint64_t tracePs = [] {
                char value[32]{};
                return GetEnvironmentVariableA("LOLLIPOP_TRACE_PS", value, sizeof(value)) ? strtoull(value, nullptr, 16) : 0ull;
            }();
            if (tracePs && psHash == tracePs)
                for (int i = 0; i < 256; ++i) {
                    float v[4];
                    for (int k = 0; k < 4; ++k) v[k] = asFloat(reg(reg::SHADER_CONSTANT_000_X + (256 + i) * 4 + k));
                    if (v[0] || v[1] || v[2] || v[3]) logf("[draw]   c%d = %g %g %g %g", i, v[0], v[1], v[2], v[3]);
                }
            if (primitive == 8) {  // rectangle lists (clears, copies): the vertices of fetch constant 0
                const uint32_t fetch0 = reg(reg::SHADER_CONSTANT_FETCH_00_0) & ~3u;
                const uint32_t endian = reg(reg::SHADER_CONSTANT_FETCH_00_0 + 1) & 3;
                std::string verts;
                char cell[32];
                for (int i = 0; i < 16; ++i) {
                    uint32_t raw;
                    std::memcpy(&raw, memory->host(Memory::fromPhysical(fetch0 + i * 4)), 4);
                    snprintf(cell, sizeof(cell), " %.2f", asFloat(gpuSwap(raw, endian)));
                    verts += cell;
                }
                logf("[draw]   fetch0 %08X:%s", fetch0, verts.c_str());
            }
            release(statistics);
        }
        ++draws;
    }
    uint64_t draws = 0;
    uint64_t frames = 0;
    uint64_t liveCaptureFxFrame = ~uint64_t(0);
    uint32_t selectedCaptureCount = 0;
    uint64_t omittedShader = 0, omitUntilFrame = 0;
    uint64_t captureShader = [] {
        char value[32]{};
        return GetEnvironmentVariableA("LOLLIPOP_CAPTURE_PS", value, sizeof(value))
            ? strtoull(value, nullptr, 16) : uint64_t(0);
    }();
    bool applyFloatResolveBias = true;
    uint32_t tileDraws[2] = {}, resolves = 0;  // per frame (swap trace)
    const bool flickerLog = traceEnabled("flickerlog") || traceEnabled("blackwatch");
    const bool tracePostFx = traceEnabled("postfx");
    uint64_t resolveGeneration = 0;  // counts every resolve (post effects reuse results within one)
    // The last full float depth resolve (20e4 as unorm) of this frame: frames counts swaps.
    uint32_t sceneDepthAddress = 0;
    uint64_t sceneDepthFrame = ~0ull;
    std::vector<std::string> frameLog, previousFrameLog;  // flickerlog: this and the last good frame
    // Draws skipped since the last swap: mode, count, shader, indices, target, upload, primitive.
    uint64_t dropped[7] = {};
    // LOLLIPOP_TRACE_FRAME=<n> logs every draw of frame n.
    bool traceFrame() const {
        static const uint64_t frame = [] {
            char value[32]{};
            return GetEnvironmentVariableA("LOLLIPOP_TRACE_FRAME", value, sizeof(value)) ? strtoull(value, nullptr, 10) : 0ull;
        }();
        return (frame && frames == frame) || frames == liveTraceFrame;
    }
    uint64_t liveTraceFrame = ~0ull;  // set by the control file's traceframe command
    // Resolved textures are saved to build/resolved on traced frames with the dumpresolved
    // category, or on the frame after a dumpframe control command (without tracing).
    bool dumpFrame() const { return (traceFrame() && traceEnabled("dumpresolved")) || frames == liveDumpFrame; }
    uint64_t liveDumpFrame = ~0ull;

    // ---- Resolve -------------------------------------------------------------------
    uint32_t textureCreates = 0;  // render target / resolve textures created (LOLLIPOP_TRACE=slowresolve)
    void resolve() {
        gpuPass(0x5E50000000000000ull | uint64_t(reg(reg::RB_COPY_DEST_BASE)) << 16 | (reg(reg::RB_COPY_CONTROL) & 0xFFFF));
        forgetBoundState();  // resolves draw with their own pipeline state
        ScopedTime timed{hostTime[2]};
        // LOLLIPOP_TRACE=slowresolve: logs every resolve over 2 ms with what it created.
        struct SlowResolve {
            Impl& impl;
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            uint32_t creates, control, dest, destInfo, surface;
            ~SlowResolve() {
                static const bool on = traceEnabled("slowresolve");
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                if (on && ms > 2.0)
                    logf("[slowresolve] frame %llu %.2f ms control %08X dest %08X info %08X surface %08X creates %u",
                         (unsigned long long)impl.frames, ms, control, dest, destInfo, surface,
                         impl.textureCreates - creates);
            }
        } slowResolve{*this, std::chrono::steady_clock::now(), textureCreates, reg(reg::RB_COPY_CONTROL),
                      reg(reg::RB_COPY_DEST_BASE), reg(reg::RB_COPY_DEST_INFO), reg(reg::RB_SURFACE_INFO)};
        ++resolves;
        ++resolveGeneration;
        if (flickerLog) {
            char line[160];
            snprintf(line, sizeof(line), "resolve control %08X dest %08X pitch %08X wo %08X", reg(reg::RB_COPY_CONTROL),
                     reg(reg::RB_COPY_DEST_BASE), reg(reg::RB_COPY_DEST_PITCH), reg(reg::PA_SC_WINDOW_OFFSET));
            frameLog.emplace_back(line);
        }
        const uint32_t copyControl = reg(reg::RB_COPY_CONTROL);
        const uint32_t sourceSelect = copyControl & 7;
        const bool clearColor = (copyControl >> 8) & 1, clearDepth = (copyControl >> 9) & 1;
        const uint32_t command = (copyControl >> 20) & 3;
        const uint32_t surfaceInfo = reg(reg::RB_SURFACE_INFO);
        uint32_t pitch = surfaceInfo & 0x3FFF;
        uint32_t samples = 1u << ((surfaceInfo >> 16) & 3);
        // 4x MSAA surfaces are drawn into the aliased 1x surface (see draw()): read that, every
        // second pixel (the samples of one pixel hold the same value there).
        const bool aliased4x = samples == 4;
        if (aliased4x) {
            pitch *= 2;
            samples = 1;
        }
        const LONG step = aliased4x ? 2 : 1;

        // The copied rectangle is given by three 32_32_FLOAT vertices in fetch constant 0.
        const uint32_t fetch0 = reg(reg::SHADER_CONSTANT_FETCH_00_0) & ~3u;
        const uint32_t fetchEndian = reg(reg::SHADER_CONSTANT_FETCH_00_0 + 1) & 3;
        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
        for (int v = 0; v < 3; ++v) {
            uint32_t rawX, rawY;
            std::memcpy(&rawX, memory->host(Memory::fromPhysical(fetch0 + v * 8)), 4);
            std::memcpy(&rawY, memory->host(Memory::fromPhysical(fetch0 + v * 8 + 4)), 4);
            const float x = asFloat(gpuSwap(rawX, fetchEndian)), y = asFloat(gpuSwap(rawY, fetchEndian));
            minX = (std::min)(minX, x); maxX = (std::max)(maxX, x);
            minY = (std::min)(minY, y); maxY = (std::max)(maxY, y);
        }
        const uint32_t windowOffset = reg(reg::PA_SC_WINDOW_OFFSET);
        const int offsetX = int32_t(windowOffset << 17) >> 17, offsetY = int32_t(windowOffset << 1) >> 17;
        // Pixels whose centers lie inside the rectangle (vertices sit on pixel edges, -0.5..639.5).
        auto edge = [](float value) { return LONG(std::floor(value + 0.5f)); };
        D3D11_RECT rect{edge(minX) + offsetX, edge(minY) + offsetY, edge(maxX) + offsetX, edge(maxY) + offsetY};
        rect.left = (std::max)(LONG(0), rect.left);
        rect.top = (std::max)(LONG(0), rect.top);

        RenderTarget* source = nullptr;
        if (sourceSelect < 4) {
            const uint32_t infoRegisters[4] = {reg::RB_COLOR_INFO, reg::RB_COLOR1_INFO, reg::RB_COLOR2_INFO,
                                               reg::RB_COLOR3_INFO};
            const uint32_t info = reg(infoRegisters[sourceSelect]);
            source = renderTarget(info & 0xFFF, pitch, (info >> 16) & 0xF, samples, false);
        } else if (sourceSelect == 4) {
            const uint32_t info = reg(reg::RB_DEPTH_INFO);
            source = renderTarget(info & 0xFFF, pitch, (info >> 16) & 1, samples, true);
        }
        const bool depthSource = sourceSelect == 4;
        const DXGI_FORMAT destFormat = !source ? DXGI_FORMAT_UNKNOWN : depthSource ? DXGI_FORMAT_R32_FLOAT
            : resolveColorFormat((reg(reg::RB_COPY_DEST_INFO) >> 7) & 0x3F, source->format);
        LC_TRACE("resolve", "[d3d11] resolve src %u verts %.1f,%.1f-%.1f,%.1f wo %08X mode %08X surf %08X dinfo %08X",
                 sourceSelect, minX, minY, maxX, maxY, windowOffset, reg(reg::PA_SU_SC_MODE_CNTL), surfaceInfo,
                 reg(reg::RB_DEPTH_INFO));
        LC_TRACE("resolve", "[d3d11] resolve src %u rect %ld,%ld-%ld,%ld -> %08X pitch %08X info %08X cmd %u clear %d%d",
                 sourceSelect, rect.left, rect.top, rect.right, rect.bottom, reg(reg::RB_COPY_DEST_BASE),
                 reg(reg::RB_COPY_DEST_PITCH), reg(reg::RB_COPY_DEST_INFO), command, clearColor, clearDepth);
        if (traceFrame())
            logf("[draw] resolve src %u rect %ld,%ld-%ld,%ld -> %08X cmd %u clear %d%d info %08X", sourceSelect, rect.left, rect.top,
                 rect.right, rect.bottom, reg(reg::RB_COPY_DEST_BASE), command, clearColor, clearDepth, reg(reg::RB_COPY_DEST_INFO));
        if (traceFrame())
            logf("[draw]   resolve surface %08X colors %08X %08X %08X %08X host format %u -> %u", surfaceInfo,
                 reg(reg::RB_COLOR_INFO), reg(reg::RB_COLOR1_INFO), reg(reg::RB_COLOR2_INFO), reg(reg::RB_COLOR3_INFO),
                 source ? uint32_t(source->format) : 0u, uint32_t(destFormat));

        const D3D11_RECT clearRect = rect;
        if (source && command != 3 && rect.right > rect.left && rect.bottom > rect.top) {
            const bool nativeLookup = source->nativeLookup;
            auto resolveX = [&](LONG value) { return nativeLookup ? value : scaledX(value); };
            auto resolveY = [&](LONG value) { return nativeLookup ? value : scaledY(value); };
            rect.right = (std::min)(LONG(source->width) / step, rect.right);
            rect.bottom = (std::min)(LONG(source->height) / step, rect.bottom);
            const uint32_t destination = reg(reg::RB_COPY_DEST_BASE) & 0x1FFFFFFF;
            const uint32_t destPitch = reg(reg::RB_COPY_DEST_PITCH);
            const UINT destWidth = (std::max)(1u, destPitch & 0x3FFF), destHeight = (std::max)(1u, (destPitch >> 16) & 0x3FFF);
            uint32_t base = destination;
            UINT destX = 0, destY = 0;
            ResolvedTexture* target = containingResolved(destination, base, destX, destY);
            if (target && base != destination) {
                // A resolve into part of a larger texture (a later tile, or the lower half of
                // a reflection map resolved with its own smaller destination height): keep
                // writing into the containing texture when the layout matches and it fits.
                const bool fits = target->width == destWidth && target->format == destFormat &&
                                  target->nativeSize == nativeLookup && destY + destHeight <= target->height;
                if (!fits) {
                    target = nullptr;
                    destX = destY = 0;
                    base = destination;
                }
            } else if (target && (target->width != destWidth || target->height != destHeight || target->format != destFormat ||
                                  target->nativeSize != nativeLookup)) {
                // A different texture now lives here.
                destX = destY = 0;
            }
            if (!target || base == destination) {
                target = resolvedTexture(destination, destWidth, destHeight, destFormat, nativeLookup);
                destX = destY = 0;
            }
            textures.invalidate(base);
            LC_TRACE("resolve", "[d3d11]   into %08X at %u,%u (%ux%u)", base, destX, destY, target ? target->width : 0,
                     target ? target->height : 0);
            if (target) {
                // Keep partial resolves in screen/atlas coordinates. Rebasing a
                // scissored scene to (0,0) makes distortion sample unrelated pixels.
                // recordSlice represents the native color-grading atlas as
                // compact 16x16 slices, not as a destination 2D atlas.
                const bool compactVolumeSlice = nativeLookup && source->color;
                const auto region = placeResolveRegion(rect.left, rect.top, rect.right, rect.bottom,
                                                       destX, destY, target->width, target->height, compactVolumeSlice);
                destX = region.destinationX;
                destY = region.destinationY;
                rect.right = region.right;
                rect.bottom = region.bottom;
                if (rect.right > rect.left && rect.bottom > rect.top) {
                    if (traceFrame()) logf("[draw] resolve destination origin %u,%u", destX, destY);
                    // Multisampled targets are averaged first; the copy shader then
                    // places the rectangle and applies the red/blue swap.
                    ID3D11Texture2D* single = nullptr;
                    ID3D11ShaderResourceView* sourceView = depthSource ? source->depthView : source->view;
                    ID3D11PixelShader* copyShader = depthSource ? depthCopyShaders[source->samples > 1] : copyPixelShader;
                    if (source->samples > 1 && !depthSource && source->multisampleView) {
                        sourceView = source->multisampleView;
                        copyShader = copyMsPixelShader;
                    } else if (source->samples > 1 && !depthSource) {
                        if (!source->resolveScratch) return;
                        context->ResolveSubresource(source->resolveScratch, 0, source->texture, 0, source->format);
                        single = source->resolveScratch;
                        sourceView = source->resolveScratchView;
                    }
                    if (!sourceView || !copyShader) return;
                    const bool swap = !depthSource && ((reg(reg::RB_COPY_DEST_INFO) >> 24) & 1);
                    const bool float24 = depthSource && ((reg(reg::RB_DEPTH_INFO) >> 16) & 1);
                    // Exponent bias: a signed 6-bit power of two applied to the copied color.
                    // The adjustment also applies to floating-point color destinations.
                    // The diagnostic resolvebias command toggles the old behavior for A/B tests.
                    const int32_t bias = int32_t(reg(reg::RB_COPY_DEST_INFO) << 10) >> 26;
                    const uint32_t destFormatCode = (reg(reg::RB_COPY_DEST_INFO) >> 7) & 0x3F;
                    const bool floatDest = destFormatCode == 30 || destFormatCode == 31 || destFormatCode == 32 ||
                                           destFormatCode == 36 || destFormatCode == 37 || destFormatCode == 38;
                    const float scale = depthSource || (floatDest && !applyFloatResolveBias) ? 1.0f : std::ldexp(1.0f, bias);
                    int32_t scaleBits;
                    std::memcpy(&scaleBits, &scale, 4);
                    const int32_t constants[8] = {int32_t(resolveX(rect.left * step)), int32_t(resolveY(rect.top * step)),
                                                  int32_t(resolveX(LONG(destX))), int32_t(resolveY(LONG(destY))),
                                                  swap || float24 ? 1 : 0, scaleBits, int32_t(step), 0};
                    writeBuffer(copyConstants, constants, sizeof(constants));
                    context->OMSetRenderTargets(1, &target->target, nullptr);
                    const D3D11_VIEWPORT viewport{float(resolveX(LONG(destX))), float(resolveY(LONG(destY))),
                                                  float(resolveX(rect.right) - resolveX(rect.left)),
                                                  float(resolveY(rect.bottom) - resolveY(rect.top)), 0, 1};
                    context->RSSetViewports(1, &viewport);
                    context->RSSetState(nullptr);
                    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
                    context->OMSetDepthStencilState(nullptr, 0);
                    context->IASetInputLayout(nullptr);
                    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    context->VSSetShader(copyVertexShader, nullptr, 0);
                    context->GSSetShader(nullptr, nullptr, 0);
                    context->PSSetShader(copyShader, nullptr, 0);
                    context->PSSetShaderResources(0, 1, &sourceView);
                    context->PSSetConstantBuffers(0, 1, &copyConstants);
                    context->Draw(3, 0);
                    target->rawDepthValid = false;
                    // Full-size only (98% of 1280x720, guest pixels): not a later partial or half-size depth.
                    if (depthSource && float24 && destX == 0 && destY == 0 && rect.right - rect.left >= 1254 &&
                        rect.bottom - rect.top >= 705) {
                        sceneDepthAddress = base;  // the HDR composite's stand-in depth
                        sceneDepthFrame = frames;
                    }
                    if (depthSource && float24) {
                        D3D11_TEXTURE2D_DESC desc{};
                        target->texture->GetDesc(&desc);
                        D3D11_TEXTURE2D_DESC existing{};
                        if (target->rawDepth) target->rawDepth->GetDesc(&existing);
                        if (!target->rawDepth || existing.Width != desc.Width || existing.Height != desc.Height ||
                            existing.Format != desc.Format) {
                            release(target->rawDepthTarget);
                            release(target->rawDepthView);
                            release(target->rawDepth);
                            ++textureCreates;  // LOLLIPOP_TRACE=slowresolve
                            if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target->rawDepth))) {
                                device->CreateRenderTargetView(target->rawDepth, nullptr, &target->rawDepthTarget);
                                device->CreateShaderResourceView(target->rawDepth, nullptr, &target->rawDepthView);
                            }
                        }
                        if (target->rawDepthTarget) {
                            int32_t raw[8];
                            std::memcpy(raw, constants, sizeof(raw));
                            raw[4] = 0;  // no 20e4 re-encoding
                            writeBuffer(copyConstants, raw, sizeof(raw));
                            context->OMSetRenderTargets(1, &target->rawDepthTarget, nullptr);
                            context->Draw(3, 0);
                            target->rawDepthValid = true;
                        }
                    }
                    ID3D11ShaderResourceView* none = nullptr;
                    context->PSSetShaderResources(0, 1, &none);
                    target->swapped = swap;
                    recordSlice(*target);
                    if (dumpFrame() && single) {
                        CreateDirectoryA("build/resolved", nullptr);
                        char path[96];
                        snprintf(path, sizeof(path), "build/resolved/source_%08X.bmp", destination);
                        saveTexture(single, path);
                    }
                }
            }
        }
        rect = clearRect;  // destination clipping must not shrink the EDRAM clear
        RenderTarget* colorTarget = source;
        if (depthSource) {
            const uint32_t info = reg(reg::RB_COLOR_INFO);
            colorTarget = renderTarget(info & 0xFFF, pitch, (info >> 16) & 0xF, samples, false);
        }
        if (clearColor && colorTarget) {
            // RB_COLOR_CLEAR holds a packed ARGB color for 32-bit targets.
            const uint32_t value = reg(reg::RB_COLOR_CLEAR);
            const float color[4] = {((value >> 16) & 0xFF) / 255.0f, ((value >> 8) & 0xFF) / 255.0f,
                                    (value & 0xFF) / 255.0f, (value >> 24) / 255.0f};
            ID3D11DeviceContext1* context1 = nullptr;
            if (SUCCEEDED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&context1)))) {
                const D3D11_RECT sourceRect{rect.left * step, rect.top * step, rect.right * step, rect.bottom * step};
                const D3D11_RECT hostRect = scaled(sourceRect);
                context1->ClearView(colorTarget->color, color, &hostRect, 1);
                release(context1);
            } else {
                context->ClearRenderTargetView(colorTarget->color, color);
            }
        }
        if (clearDepth) {
            const uint32_t info = reg(reg::RB_DEPTH_INFO);
            if (auto* depth = renderTarget(info & 0xFFF, pitch, (info >> 16) & 1, samples, true)) {
                const uint32_t value = reg(reg::RB_DEPTH_CLEAR);
                context->ClearDepthStencilView(depth->depth, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                               float(value >> 8) / 16777215.0f, UINT8(value & 0xFF));
            }
        }
    }

    // Saves an RGBA8 texture as a 32-bit BMP (debugging).
    void saveTexture(ID3D11Texture2D* texture, const char* path, UINT mip = 0, float displayScale = 1.0f) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        const bool half = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        const bool single = desc.Format == DXGI_FORMAT_R32_FLOAT;  // depth resolves: grey, range logged
        const bool packed10 = desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
        const UINT signedChannels = desc.Format == DXGI_FORMAT_R8G8_SNORM ? 2u : desc.Format == DXGI_FORMAT_R8G8B8A8_SNORM ? 4u : 0u;
        if ((desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && !half && !single && !packed10 && !signedChannels) || desc.SampleDesc.Count != 1) return;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return;
        context->CopyResource(staging, texture);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(staging, mip, D3D11_MAP_READ, 0, &mapped))) {
            desc.Width = (std::max)(1u, desc.Width >> mip);
            desc.Height = (std::max)(1u, desc.Height >> mip);
            BITMAPFILEHEADER file{};
            BITMAPINFOHEADER info{};
            info.biSize = sizeof(info);
            info.biWidth = LONG(desc.Width);
            info.biHeight = LONG(desc.Height);
            info.biPlanes = 1;
            info.biBitCount = 32;
            file.bfType = 0x4D42;
            file.bfOffBits = sizeof(file) + sizeof(info);
            file.bfSize = file.bfOffBits + desc.Width * desc.Height * 4;
            if (FILE* out = fopen(path, "wb")) {
                fwrite(&file, sizeof(file), 1, out);
                fwrite(&info, sizeof(info), 1, out);
                std::vector<uint8_t> row(desc.Width * 4);
                // FP16 targets: clamped to 0..1, with their range and NaN/Inf count logged.
                auto toFloat = [](uint16_t h) {
                    const uint32_t sign = uint32_t(h >> 15) << 31, exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
                    uint32_t bits;
                    if (exponent == 0) {
                        float f = std::ldexp(float(mantissa), -24);
                        std::memcpy(&bits, &f, 4);
                        bits |= sign;
                    } else if (exponent == 31) {
                        bits = sign | 0x7F800000 | (mantissa << 13);
                    } else {
                        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
                    }
                    float f;
                    std::memcpy(&f, &bits, 4);
                    return f;
                };
                float lowest = 1e30f, highest = -1e30f;
                float channelLow[4] = {1e30f, 1e30f, 1e30f, 1e30f}, channelHigh[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
                size_t special = 0;
                for (UINT y = desc.Height; y-- > 0;) {
                    const uint8_t* source = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
                    for (UINT x = 0; x < desc.Width; ++x) {
                        if (packed10) {
                            uint32_t packed;
                            std::memcpy(&packed, source + x * 4, sizeof(packed));
                            for (UINT c = 0; c < 3; ++c)
                                row[x * 4 + 2 - c] = uint8_t((((packed >> (10 * c)) & 1023) * 255 + 511) / 1023);
                            row[x * 4 + 3] = uint8_t((packed >> 30) * 85);
                            continue;
                        }
                        if (signedChannels) {
                            const auto* texel = reinterpret_cast<const int8_t*>(source) + x * signedChannels;
                            row[x * 4] = 128;
                            for (UINT c = 0; c < (std::min)(3u, signedChannels); ++c)
                                row[x * 4 + 2 - c] = uint8_t(std::clamp(float(texel[c]) / 127.0f * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f);
                            row[x * 4 + 3] = 255;
                            continue;
                        }
                        if (single) {
                            float v;
                            std::memcpy(&v, source + x * 4, 4);
                            if (!std::isfinite(v)) { ++special; continue; }
                            lowest = (std::min)(lowest, v);
                            highest = (std::max)(highest, v);
                            const uint8_t grey = uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
                            row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = grey;
                            row[x * 4 + 3] = 255;
                            continue;
                        }
                        if (half) {
                            const auto* h = reinterpret_cast<const uint16_t*>(source) + x * 4;
                            for (int c = 0; c < 4; ++c) {
                                const float v = toFloat(h[c]);
                                if (!std::isfinite(v)) { ++special; continue; }
                                lowest = (std::min)(lowest, v);
                                highest = (std::max)(highest, v);
                                channelLow[c] = (std::min)(channelLow[c], v);
                                channelHigh[c] = (std::max)(channelHigh[c], v);
                                row[x * 4 + (c == 3 ? 3 : 2 - c)] = uint8_t(std::clamp(v * (c == 3 ? 1.0f : displayScale), 0.0f, 1.0f) * 255.0f + 0.5f);
                            }
                            continue;
                        }
                        row[x * 4 + 0] = source[x * 4 + 2];
                        row[x * 4 + 1] = source[x * 4 + 1];
                        row[x * 4 + 2] = source[x * 4 + 0];
                        row[x * 4 + 3] = source[x * 4 + 3];
                    }
                    fwrite(row.data(), 1, row.size(), out);
                }
                if (single) logf("[dump] %s: R32 range %g..%g, %zu NaN/Inf", path, lowest, highest, special);
                if (half)
                    logf("[dump] %s: FP16 range %g..%g (r %g..%g g %g..%g b %g..%g a %g..%g), %zu NaN/Inf", path, lowest,
                         highest, channelLow[0], channelHigh[0], channelLow[1], channelHigh[1], channelLow[2],
                         channelHigh[2], channelLow[3], channelHigh[3], special);
                fclose(out);
            }
            context->Unmap(staging, mip);
        }
        release(staging);
    }

    // ---- HDR: the scene before the HUD -------------------------------------------------
    // A copy of the composite's target taken before the HUD is drawn over it: the present
    // expands the highlights only where the front buffer still matches it, so the HUD,
    // menus and movies (no composite) stay at paper white.
    ID3D11Texture2D* sceneOnly = nullptr;
    ID3D11ShaderResourceView* sceneOnlyView = nullptr;
    uint64_t sceneOnlyFrame = ~0ull;
    uint64_t judderFrame = ~0ull;  // trace 'judder'

    void copySceneOnly(const RenderTarget& target, const D3D11_RECT& scissor) {
        // The front buffer is resolved from the target's top left corner.
        const UINT width = (std::min)(UINT(scissor.right), scaledX(UINT(target.width)));
        const UINT height = (std::min)(UINT(scissor.bottom), scaledY(UINT(target.height)));
        if (scissor.left || scissor.top || target.samples != 1 || !width || !height) return;
        D3D11_TEXTURE2D_DESC desc{};
        if (sceneOnly) sceneOnly->GetDesc(&desc);
        if (sceneOnly && (desc.Width != width || desc.Height != height || desc.Format != target.format)) {
            release(sceneOnlyView);
            release(sceneOnly);
        }
        if (!sceneOnly) {
            desc = {};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = desc.ArraySize = 1;
            desc.Format = target.format;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &sceneOnly))) return;
            device->CreateShaderResourceView(sceneOnly, nullptr, &sceneOnlyView);
        }
        const D3D11_BOX box{0, 0, 0, width, height, 1};
        context->CopySubresourceRegion(sceneOnly, 0, 0, 0, 0, target.texture, 0, &box);
        sceneOnlyFrame = frames;
    }

    // ---- Swap ---------------------------------------------------------------------
    // LOLLIPOP_TRACE=gpuframe: GPU time between swaps from timestamp queries, read a few frames
    // later without waiting (tells GPU-bound frames from host stalls).
    struct GpuFrameTimer {
        struct Slot { ID3D11Query* disjoint = nullptr; ID3D11Query* begin = nullptr; ID3D11Query* end = nullptr;
                      uint64_t frame = 0; bool pending = false; };
        Slot slots[8];
        uint32_t current = 0;
        bool open = false;
    } gpuTimer;
    // LOLLIPOP_TRACE=gpupasses: every 120th frame, a GPU timestamp before each draw, resolve,
    // post-effect pass and the present, summed per label (pixel shader hash) and logged.
    struct GpuPassProfile {
        ID3D11Query* disjoint = nullptr;
        std::vector<ID3D11Query*> pool;
        std::vector<std::pair<uint64_t, ID3D11Query*>> marks;
        bool active = false;
    } gpuPasses;
    static constexpr uint64_t kPassResolve = 1, kPassPostFx = 2, kPassPresent = 3, kPassEnd = 4;
    void gpuPass(uint64_t label) {
        auto& p = gpuPasses;
        if (!p.active) return;
        if (p.marks.size() == p.pool.size()) {
            const D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP, 0};
            ID3D11Query* query = nullptr;
            if (FAILED(device->CreateQuery(&desc, &query))) return;
            p.pool.push_back(query);
        }
        ID3D11Query* query = p.pool[p.marks.size()];
        context->End(query);
        p.marks.push_back({label, query});
    }
    void profileGpuPasses() {  // at swap: finish the sampled frame, maybe start the next
        static const bool on = traceEnabled("gpupasses");
        if (!on) return;
        auto& p = gpuPasses;
        if (p.active) {
            gpuPass(kPassEnd);
            context->End(p.disjoint);
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
            while (context->GetData(p.disjoint, &disjoint, sizeof(disjoint), 0) == S_FALSE) YieldProcessor();
            std::vector<UINT64> times(p.marks.size());
            for (size_t i = 0; i < p.marks.size(); ++i)
                while (context->GetData(p.marks[i].second, &times[i], sizeof(UINT64), 0) == S_FALSE) YieldProcessor();
            if (!disjoint.Disjoint && disjoint.Frequency && times.size() > 1) {
                std::unordered_map<uint64_t, std::pair<double, uint32_t>> sums;
                for (size_t i = 0; i + 1 < times.size(); ++i) {
                    auto& entry = sums[p.marks[i].first];
                    entry.first += double(times[i + 1] - times[i]) * 1000.0 / double(disjoint.Frequency);
                    ++entry.second;
                }
                std::vector<std::pair<uint64_t, std::pair<double, uint32_t>>> top(sums.begin(), sums.end());
                std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
                const double total = double(times.back() - times.front()) * 1000.0 / double(disjoint.Frequency);
                logf("[gpupasses] frame %llu: %.2f ms GPU, %zu marks", (unsigned long long)frames, total, times.size());
                for (size_t i = 0; i < top.size() && i < 24; ++i) {
                    const uint64_t label = top[i].first;
                    const char* name = label == kPassResolve ? "resolve" : label == kPassPostFx ? "postfx"
                                     : label == kPassPresent ? "present" : nullptr;
                    if ((label >> 48) == 0x5E50)
                        logf("[gpupasses]   resolve %08X ctl %04X %6.2f ms x%u", uint32_t(label >> 16), uint32_t(label & 0xFFFF),
                             top[i].second.first, top[i].second.second);
                    else if (name) logf("[gpupasses]   %-16s %6.2f ms x%u", name, top[i].second.first, top[i].second.second);
                    else logf("[gpupasses]   %016llX %6.2f ms x%u", (unsigned long long)label, top[i].second.first, top[i].second.second);
                }
            }
            p.marks.clear();
            p.active = false;
        }
        if (frames % 120 == 0) {
            if (!p.disjoint) {
                const D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
                device->CreateQuery(&desc, &p.disjoint);
            }
            if (!p.disjoint) return;
            context->Begin(p.disjoint);
            p.active = true;
        }
    }

    void timeGpuFrames() {
        static const bool on = traceEnabled("gpuframe");
        if (!on) return;
        auto& timer = gpuTimer;
        if (timer.open) {
            auto& slot = timer.slots[timer.current];
            context->End(slot.end);
            context->End(slot.disjoint);
            slot.pending = true;
            timer.open = false;
            timer.current = (timer.current + 1) % 8;
        }
        for (auto& slot : timer.slots) {
            if (!slot.pending) continue;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
            UINT64 begin = 0, end = 0;
            if (context->GetData(slot.disjoint, &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                context->GetData(slot.begin, &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                context->GetData(slot.end, &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                continue;
            slot.pending = false;
            if (!disjoint.Disjoint && disjoint.Frequency)
                logf("[gpuframe] frame %llu: %.2f ms", (unsigned long long)slot.frame,
                     double(end - begin) * 1000.0 / double(disjoint.Frequency));
        }
        auto& slot = timer.slots[timer.current];
        if (slot.pending) return;  // results not back yet: skip timing this frame
        if (!slot.disjoint) {
            D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            device->CreateQuery(&desc, &slot.disjoint);
            desc.Query = D3D11_QUERY_TIMESTAMP;
            device->CreateQuery(&desc, &slot.begin);
            device->CreateQuery(&desc, &slot.end);
            if (!slot.disjoint || !slot.begin || !slot.end) return;
        }
        context->Begin(slot.disjoint);
        context->End(slot.begin);
        slot.frame = frames;
        timer.open = true;
    }

    void swap(uint32_t frontBuffer) {
        forgetBoundState();  // present and dumps use the context too
        timeGpuFrames();
        // LOLLIPOP_PROBE_RANGE=<first page hex>,<last page hex>: log the writers of those pages, every frame.
        static const std::pair<uint32_t, uint32_t> probeRange = [] {
            char value[64]{};
            if (!GetEnvironmentVariableA("LOLLIPOP_PROBE_RANGE", value, sizeof(value))) return std::pair<uint32_t, uint32_t>{0, 0};
            uint32_t first = 0, last = 0;
            sscanf_s(value, "%x,%x", &first, &last);
            return std::pair<uint32_t, uint32_t>{first, last};
        }();
        if (probeRange.second > probeRange.first)
            memory->probeWrites(probeRange.first, probeRange.second - probeRange.first + 1);
        auto it = resolved.find(frontBuffer & 0x1FFFFFFF);
        if (it == resolved.end()) it = resolved.find(Memory::physicalAddress(frontBuffer));
        if (dumpFrame()) {
            CreateDirectoryA("build/resolved", nullptr);
            for (const auto& [address, entry] : resolved) {
                char path[96];
                snprintf(path, sizeof(path), "build/resolved/%08X_%ux%u.bmp", address, entry.width, entry.height);
                if (entry.texture) saveTexture(entry.texture, path);
                if (entry.rawDepth && entry.rawDepthValid) {
                    snprintf(path, sizeof(path), "build/resolved/%08X_%ux%u_float.bmp", address, entry.width, entry.height);
                    saveTexture(entry.rawDepth, path);
                }
            }
        }
        // The scene before the HUD, when this frame had a composite of the front buffer's size.
        ID3D11ShaderResourceView* scene = nullptr;
        if (it != resolved.end() && sceneOnly && sceneOnlyFrame == frames) {
            D3D11_TEXTURE2D_DESC desc{};
            sceneOnly->GetDesc(&desc);
            if (desc.Width == scaledX(UINT(it->second.width)) && desc.Height == scaledY(UINT(it->second.height)))
                scene = sceneOnlyView;
        }
        gpuPass(kPassPresent);
        const auto presentStart = stamp();
        renderer.present(it != resolved.end() ? it->second.view : nullptr,
                         it != resolved.end() && it->second.swapped, scene);
        LC_TRACE("swap", "[d3d11] swap %llu %08X (%s), tiles %u/%u, resolves %u, %llu draws, dropped %llu/%llu/%llu/%llu/%llu/%llu/%llu",
                 (unsigned long long)frames, frontBuffer, it != resolved.end() ? "resolved" : "missing", tileDraws[0],
                 tileDraws[1], resolves, (unsigned long long)draws,
                 (unsigned long long)dropped[0], (unsigned long long)dropped[1], (unsigned long long)dropped[2],
                 (unsigned long long)dropped[3], (unsigned long long)dropped[4], (unsigned long long)dropped[5],
                 (unsigned long long)dropped[6]);
        addTime(hostTime[3], presentStart);
        profileGpuPasses();
        if (traceEnabled("hosttime")) {
            auto ms = [](std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
            logf("[hosttime] draws %.1f ms (textures %.1f, constants %.1f, Draw %.1f), resolves %.1f, present %.1f, "
                 "uploads %.1f MB, mirrored %.1f MB, buffer writes %u/%u/%u, draws %llu, shader waits %.1f ms, gpu waits %.1f ms", ms(hostTime[1]), ms(hostTime[0]),
                 ms(hostTime[4]), ms(hostTime[5]), ms(hostTime[2]), ms(hostTime[3]), uploadedBytes / 1048576.0,
                 mirroredBytes / 1048576.0, bufferWrites[0], bufferWrites[1], bufferWrites[2], (unsigned long long)draws, ms(hostTime[6]), ms(ringWaitTime));
            std::fill(std::begin(bufferWrites), std::end(bufferWrites), 0u);
            ringWaitTime = {};
        }
        if (traceEnabled("vbstats") && !vertexStats.empty()) {
            uint64_t unique = 0;
            for (const auto& [key, count] : vertexStats) unique += key.second;
            logf("[vbstats] %zu distinct vertex ranges, %.1f MB distinct", vertexStats.size(), unique / 1048576.0);
            std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> top;
            for (const auto& [key, count] : vertexStats) top.push_back({count, key});
            std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return uint64_t(a.first) * a.second.second > uint64_t(b.first) * b.second.second; });
            for (size_t i = 0; i < top.size() && i < 6; ++i)
                logf("[vbstats]   %08X size %u x%u", top[i].second.first, top[i].second.second, top[i].first);
            vertexStats.clear();
        }
        for (auto& time : hostTime) time = {};
        uploadedBytes = 0;
        mirroredBytes = 0;
        if (flickerLog) {
            if (renderer.takeSuspicious()) {
                static int dumps = 0;
                if (dumps++ < 4) {
                    liveTraceFrame = frames + 1;
                    liveDumpFrame = frames + 1;
                    logf("[flicker] suspicious frame %llu: previous frame then this one", (unsigned long long)frames);
                    for (const auto& line : previousFrameLog) logf("[flicker] prev %s", line.c_str());
                    for (const auto& line : frameLog) logf("[flicker] this %s", line.c_str());
                }
            }
            previousFrameLog.swap(frameLog);
            frameLog.clear();
        }
        draws = 0;
        tileDraws[0] = tileDraws[1] = resolves = 0;
        std::fill(std::begin(dropped), std::end(dropped), 0);
        lastFrameComposited = sceneComposited;
        sceneComposited = false;
        squeezedDraws = 0;
        ++frames;
        selectedCaptureCount = 0;
        updateHotPages();
        postEffects.endFrame();
        if (control::takeFlag("traceframe")) liveTraceFrame = frames;
        // prepareshaders: F1 > Graphics > Shader preparation's button (background job).
        if (control::takeFlag("prepareshaders")) shader_prepare::start(true);
        uint64_t requestedOmission = 0;
        if (control::takeOmittedShader(requestedOmission)) {
            omittedShader = requestedOmission;
            omitUntilFrame = frames + 180;
            logf("[d3d11] diagnostic omit PS %016llX for 180 frames", (unsigned long long)omittedShader);
        }
        if (omittedShader && frames >= omitUntilFrame) {
            omittedShader = 0;
            logf("[d3d11] diagnostic shader omission expired; normal rendering restored");
        }
        if (control::takeFlag("shadowgrid")) {
            nativeShadowMaps = !nativeShadowMaps;
            logf("[d3d11] native shadow lookup grid %s", nativeShadowMaps ? "enabled" : "disabled (diagnostic)");
        }
        if (control::takeFlag("coloralias")) {
            applyColorAlias = !applyColorAlias;
            packedColorOwners.clear();
            logf("[d3d11] packed color alias synchronization %s", applyColorAlias ? "enabled" : "disabled (diagnostic)");
        }
        if (control::takeFlag("resolvebias")) {
            applyFloatResolveBias = !applyFloatResolveBias;
            logf("[resolve] float destination exponent bias %s", applyFloatResolveBias ? "enabled" : "disabled (legacy diagnostic)");
        }
        if (control::takeFlag("capturefx")) liveCaptureFxFrame = liveTraceFrame = frames;
        if (const uint64_t requested = control::takeCaptureShader()) {
            captureShader = requested;
            liveCaptureFxFrame = liveTraceFrame = frames;
        }
        if (control::takeFlag("dumpframe")) liveDumpFrame = frames;
        textures.beginFrame();
    }
};

XenosBackend::XenosBackend(D3D11Renderer& renderer, const std::atomic<uint32_t>* registers, ShaderSource shaders)
    : impl_(std::make_unique<Impl>(renderer, registers, std::move(shaders))) {}
XenosBackend::~XenosBackend() = default;
void XenosBackend::setShaderMissHandler(std::function<void()> handler) { impl_->shaderMissHandler = std::move(handler); }
void XenosBackend::prefetchShader(uint64_t hash, bool pixel) {
    impl_->shader(hash, pixel ? xenos::ShaderType::Pixel : xenos::ShaderType::Vertex, true);
}
bool XenosBackend::hasShader(uint64_t hash) const { return impl_->shaderCache.count(hash) != 0; }
void XenosBackend::setTextureMissHandler(std::function<void()> handler) {
    impl_->textures.setMissHandler(std::move(handler));
}
void XenosBackend::prepareTexture(const uint32_t* fetchWords) {
    TextureFetch fetch;
    std::copy(fetchWords, fetchWords + 6, fetch.words);
    // Resolve targets are drawn from their host copies (bindTextures).
    if (impl_->resolved.count(fetch.baseAddress() & 0x1FFFFFFF)) return;
    impl_->textures.prepare(fetch);
}
void XenosBackend::draw(const DrawRequest& request, uint64_t vs, uint64_t ps) { impl_->draw(request, vs, ps); }
void XenosBackend::swap(uint32_t frontBuffer) { impl_->swap(frontBuffer); }
void XenosBackend::presentAgain() {
    impl_->forgetBoundState();  // presenting binds its own pipeline state
    impl_->renderer.presentAgain();
}


void XenosBackend::saveVertexTemplates(const std::vector<std::vector<uint32_t>>& programs) {
    const auto path = Impl::vertexTemplatesPath();
    auto temporary = path;
    temporary += ".tmp";
    std::FILE* file = _wfopen(temporary.c_str(), L"wb");
    if (!file) return;
    const uint32_t header[2] = {kVertexTemplatesMagic, uint32_t(programs.size())};
    bool written = std::fwrite(header, 4, 2, file) == 2;
    for (const auto& words : programs) {
        const uint32_t count = uint32_t(words.size());
        written = written && std::fwrite(&count, 4, 1, file) == 1 && std::fwrite(words.data(), 4, count, file) == count;
    }
    written = std::fclose(file) == 0 && written;
    std::error_code error;
    if (written) std::filesystem::rename(temporary, path, error);
    if (!written || error) std::filesystem::remove(temporary, error);
}

namespace {
// A device on the GPU the game uses (the renderer's choice), for warming the driver's
// shader cache: creating a template's vertex shader the first time costs the driver
// 100-300 ms; after that it comes from the driver's disk cache in a few ms.
ID3D11Device* createWarmingDevice() {
#ifndef _WIN32
    return nullptr;  // DXVK compiles pipelines at draw time: a second device warms nothing
#endif
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    IDXGIAdapter1* preferred = nullptr;
    IDXGIFactory6* factory6 = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory6)))) {
        factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1),
                                             reinterpret_cast<void**>(&preferred));
        factory6->Release();
    }
    ID3D11Device* device = nullptr;
    HRESULT created = D3D11CreateDevice(preferred, preferred ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        0, levels, 2, D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(created) && preferred)
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &device, nullptr,
                          nullptr);
    if (preferred) preferred->Release();
    return device;
}

bool readWhole(const std::filesystem::path& path, std::vector<char>& data) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) return false;
    std::FILE* file = _wfopen(path.c_str(), L"rb");
    if (!file) return false;
    data.resize(size_t(size));
    const bool read = std::fread(data.data(), 1, data.size(), file) == data.size();
    std::fclose(file);
    return read;
}

// Hands compiled shaders to the display driver once (createWarmingDevice): the driver compiles
// a new shader for its GPU on its own threads (~36 ms of CPU on NVIDIA) and keeps the result in
// its disk cache, so the game's first create of it later is cheap. A pixel shader's create
// returns at once (a cold vertex template's blocks for 300-400 ms); releasing the shader does
// not cancel that compile. In the background (during play) creates run one at a time, 24 ms
// apart, so the game's own new shaders do not queue behind thousands of ours; in the foreground (--prepare-shaders) the driver gets everything
// at once and finish() waits until it is idle (the process exits next, which would drop the
// rest). LOLLIPOP_PREPARE_WARM=0 skips it. The bytes are the ones the game creates
// (LOLLIPOP_DRIVER_NONCE included, for tests).
uint32_t driverNonceForWarming() {  // XenosBackend::Impl::driverNonce
    static const uint32_t nonce = [] {
        const char* value = std::getenv("LOLLIPOP_DRIVER_NONCE");
        return value ? uint32_t(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    return nonce;
}

class DriverWarmer {
public:
    DriverWarmer(bool lowPriority, const std::atomic<bool>& cancel)
        : cancel_(cancel), interval_(lowPriority ? 24 : 0), lowPriority_(lowPriority) {
        static const bool enabled = [] {
            const char* value = std::getenv("LOLLIPOP_PREPARE_WARM");
            return !value || *value != '0';
        }();
        if (enabled) device_ = createWarmingDevice();
        next_ = std::chrono::steady_clock::now();
    }
    ~DriverWarmer() {
        if (device_) device_->Release();
    }
    bool active() const { return device_ != nullptr; }

    void warm(bool pixel, const void* code, size_t size) {
        if (!device_) return;
        const auto bytes = xenos::withNops(code, size, driverNonceForWarming());
        // Background: one create at a time, the next one interval_ after the last returned. A
        // cold vertex template's create blocks for 300-400 ms in the driver; a dozen of ours in
        // flight made the game's own creates wait behind them (a 143 ms frame).
        std::unique_lock lock(paceMutex_, std::defer_lock);
        if (interval_.count()) {
            lock.lock();
            std::this_thread::sleep_until(next_);
            if (cancel_) return;
        }
        if (pixel) {
            ID3D11PixelShader* shader = nullptr;
            if (SUCCEEDED(device_->CreatePixelShader(bytes.data(), bytes.size() * 4, nullptr, &shader))) shader->Release();
        } else {
            ID3D11VertexShader* shader = nullptr;
            if (SUCCEEDED(device_->CreateVertexShader(bytes.data(), bytes.size() * 4, nullptr, &shader))) shader->Release();
        }
        if (interval_.count()) next_ = std::chrono::steady_clock::now() + interval_;
    }

    // Waits for the driver's compiles of what it was given.
    void finish(const char* what) {
#ifdef _WIN32
        if (!device_) return;
        auto cpuSeconds = [] {
            FILETIME created, exited, kernel, user;
            GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
            auto value = [](FILETIME f) { return double((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e7; };
            return value(kernel) + value(user);
        };
        const auto start = std::chrono::steady_clock::now();
        if (lowPriority_) {
            for (int i = 0; i < 20 && !cancel_; ++i) Sleep(100);  // the pacing keeps the driver caught up
        } else {
            double last = cpuSeconds();
            for (int quiet = 0; quiet < 2 && std::chrono::steady_clock::now() - start < std::chrono::minutes(10);) {
                Sleep(1000);
                const double now = cpuSeconds();
                quiet = now - last < 0.1 ? quiet + 1 : 0;
                last = now;
            }
        }
        logf("[prepare] %s: waited %.1f s for the driver's compiles", what,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
#else
        (void)what;
#endif
    }

private:
    ID3D11Device* device_ = nullptr;
    const std::atomic<bool>& cancel_;
    std::chrono::milliseconds interval_;
    bool lowPriority_;
    std::mutex paceMutex_;
    std::chrono::steady_clock::time_point next_;
};
}  // namespace

XenosBackend::PrepareResult XenosBackend::prepareShaders(
    const std::vector<std::vector<uint32_t>>& programs, xenos::ShaderType type, unsigned threads, bool lowPriority,
    const std::atomic<bool>& cancel, const std::function<void(size_t done, size_t total)>& progress) {
    PrepareResult result;
    result.total = programs.size();
    const bool pixel = type == xenos::ShaderType::Pixel;
    const char* profile = pixel ? "ps_5_0" : "vs_5_0";
    xenos::TranslateOptions options;
    options.vertexTemplate = !pixel;  // vertex shaders: the disc's templates
    std::atomic<size_t> next{0}, done{0}, compiled{0}, cached{0}, failed{0};
    std::mutex progressMutex;
    DriverWarmer warmer(lowPriority, cancel);
    std::mutex warmedMutex;
    auto warm = [&](const void* code, size_t size, const std::filesystem::path& path) {
        warmer.warm(pixel, code, size);
        if (warmer.active()) {
            std::lock_guard lock(warmedMutex);
            result.warmed.push_back(path.filename().string());
        }
    };
    auto work = [&] {
        if (lowPriority) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        for (size_t i; !cancel && (i = next.fetch_add(1)) < programs.size();) {
            const auto translated = xenos::translate(xenos::decode(type, programs[i]), options);
            const UINT flags = Impl::compileFlags();
            const auto path = Impl::compiledCachePath(translated.hlsl, profile, flags);
            std::error_code error;
            if (!translated.error.empty() || translated.info.memexport) {
                ++failed;  // never used as a template either (buildFromTemplate)
            } else if (std::filesystem::exists(path, error)) {
                ++cached;
                if (warmer.active()) {
                    std::vector<char> code;
                    if (readWhole(path, code)) warm(code.data(), code.size(), path);
                }
            } else {
                ID3DBlob* code = nullptr;
                ID3DBlob* errors = nullptr;
                bool recovered = false;
                const auto compileStart = std::chrono::steady_clock::now();
                const HRESULT compiledResult = compileShader(translated.hlsl.data(), translated.hlsl.size(), profile, flags,
                                                             &code, &errors, recovered);
                LC_TRACE("compile", "[prepare] %s %zu: %zu words, %zu bytes HLSL, %.0f ms%s", profile, i,
                         programs[i].size(), translated.hlsl.size(),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compileStart).count(),
                         SUCCEEDED(compiledResult) ? "" : " (failed)");
                if (SUCCEEDED(compiledResult)) {
                    // Written whole under a temporary name, so a running game never reads half a file.
                    auto temporary = path;
                    temporary += ".tmp" + std::to_string(GetCurrentThreadId());
                    bool written = false;
                    if (std::FILE* file = _wfopen(temporary.c_str(), L"wb")) {
                        written = std::fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), file) == code->GetBufferSize();
                        written = std::fclose(file) == 0 && written;
                    }
                    if (written) std::filesystem::rename(temporary, path, error);
                    if (!written || error) std::filesystem::remove(temporary, error);
                    warm(code->GetBufferPointer(), code->GetBufferSize(), path);
                    ++compiled;
                } else {
                    ++failed;
                }
                if (code) code->Release();
                if (errors) errors->Release();
            }
            const size_t count = ++done;
            if (progress) {
                std::lock_guard lock(progressMutex);
                progress(count, programs.size());
            }
        }
    };
    std::vector<std::thread> workers;
    for (unsigned i = 1; i < (std::max)(threads, 1u); ++i) workers.emplace_back(work);
    work();
    for (auto& worker : workers) worker.join();
    warmer.finish(pixel ? "pixel" : "vertex");
    result.compiled = compiled;
    result.cached = cached;
    result.failed = failed;
    return result;
}

size_t XenosBackend::warmCachedShaders(const std::vector<std::string>& alreadyWarmed, unsigned threads, bool lowPriority,
                                       const std::atomic<bool>& cancel) {
    const std::unordered_set<std::string> skip(alreadyWarmed.begin(), alreadyWarmed.end());
    std::vector<std::pair<std::filesystem::path, bool>> files;  // path, pixel
    std::error_code error;
    for (std::filesystem::directory_iterator it(Impl::shaderCacheDirectory(), error), end; !error && it != end;
         it.increment(error)) {
        const std::string name = it->path().filename().string();
        if (it->path().extension() != ".dxbc" || skip.count(name)) continue;
        if (name.rfind("ps_", 0) == 0) files.emplace_back(it->path(), true);
        else if (name.rfind("vs_", 0) == 0) files.emplace_back(it->path(), false);
    }
    DriverWarmer warmer(lowPriority, cancel);
    if (!warmer.active() || files.empty()) return 0;
    std::atomic<size_t> next{0}, warmed{0};
    auto work = [&] {
        if (lowPriority) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        std::vector<char> code;
        for (size_t i; !cancel && (i = next.fetch_add(1)) < files.size();) {
            if (!readWhole(files[i].first, code)) continue;
            warmer.warm(files[i].second, code.data(), code.size());
            ++warmed;
        }
    };
    std::vector<std::thread> workers;
    for (unsigned i = 1; i < (std::max)(threads, 1u); ++i) workers.emplace_back(work);
    work();
    for (auto& worker : workers) worker.join();
    warmer.finish("game's own shaders");
    return warmed;
}

}  // namespace lc::gpu
