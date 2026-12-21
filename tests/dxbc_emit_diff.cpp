// Differential test of the direct DXBC emitter (gpu/xenos/dxbc_emitter.h) against FXC.
//
// Input: a directory of the renderer's shader cache files (<type>_<hash>_<fingerprint>.translation).
// They hold game microcode, so the directory is a command-line argument and nothing is checked in.
// Every program is translated to HLSL and compiled by FXC without optimization (the reference),
// then emitted by emitDxbc (the candidate). The candidate must disassemble, be accepted by D3D11,
// and produce the same outputs as the reference on WARP in every pass: alpha test functions,
// texture swizzle gamma/sign bits, param gen, color exponent, 7e3 clamp, back faces, the other
// value of every bool and loop count, and positive float constants. Pixel shaders are compared
// through all four color targets (and depth); vertex shaders through stream output of every
// output register (position, t[16], clip distances).
//
// Build and run with tools/run_dxbc_diff.ps1 (Windows, clang-cl, C++20, d3d11/d3dcompiler):
//   tools/run_dxbc_diff.ps1 <directory> [options]
// Options:
//   --pixel-only (default) | --vertex (vertex shaders only) | --all
//   --limit N             first N shaders (by file name) after filtering
//   --filter <text>       only files whose hash contains <text> (case-insensitive)
//   --hw                  also create the candidate on the NVIDIA adapter
//   --verbose             one line per shader
//   --dump <dir>          for failing shaders: HLSL, both containers and their disassembly
//   --dump-all <dir>      the same for every shader
//   --create-bench N      no rendering: time the NVIDIA driver's create of every emitted shader,
//                         with N nops added (pick an N not used before on this machine, or the
//                         driver's own disk cache answers); --create-bench-fxc adds FXC -O1 code
//   --tol <x>             relative tolerance (default 1e-3): |a-b| <= x * max(1, |a|, |b|)
//   --outliers N          a pass may have up to N differing values (default 0; reordered
//                         arithmetic can flip single pixels through frac/floor/compares)
//   --self-test           the FXC reference is the candidate (checks the harness: all pass)
//   --self-test-optimized FXC's optimized compile is the candidate (real compiler differences)
// writeDxbcChecksum is checked too: it must reproduce FXC's checksum of every reference.
// Exit code 0 only when no shader is invalid, rejected or mismatching (and the checksum, once
// implemented, matches).
#include "../runtime/gpu/xenos/dxbc_emitter.h"
#include "../runtime/gpu/xenos/translator.h"
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
using namespace lc::xenos;

namespace {

constexpr uint32_t kSize = 64;                            // render target width and height
constexpr uint32_t kCells = 8;                            // passthrough grid: kCells x kCells quads
constexpr uint32_t kGridVertices = kCells * kCells * 6;
constexpr uint32_t kPixelFloats = kSize * kSize * 4;      // one RGBA32F target
constexpr float kSentinel = -12345.0f;                    // color clear: discarded pixels keep it
constexpr float kDepthSentinel = 0.1234567f;              // depth clear
constexpr uint32_t kVertexCount = 64;                     // vertex shaders: points streamed out
constexpr uint32_t kVertexFloats = 4 + 16 * 4 + 4 + 2;    // position, t[16], clip0, clip1
constexpr uint32_t kGuestBytes = 64 * 1024;               // guestData / guestMemory contents
constexpr uint32_t kVertexTextureBase = 8;                // vertex shader textures start at t8

// cbuffer SharedConstants (b1) of translator.cpp's kPrelude; checked against FXC's reflection
// of the first reference shader (checkLayout), so a prelude change cannot go unnoticed.
struct SharedConstants {
    uint32_t bools[8];            // uint4 g_bools[2]
    uint32_t loops[64];           // uint4 g_loops[16]: count | start << 8 | step << 16
    uint32_t vertexEndian[16];    // uint4 g_vertexEndian[4]
    uint32_t vertexBase[16];      // uint4 g_vertexBase[4]
    float textureSize[16][4];     // float4 g_textureSize[16]
    uint32_t textureSwizzle[16];  // uint4 g_textureSwizzle[4]
    float positionScale[4];
    float positionOffset[4];
    float alphaTest[4];           // function, reference, 7e3 clamp, param gen register + 1
    float textureScale[16][2];    // float4 g_textureScale[8]
    uint32_t draw[4];
    float colorExponent[4];
};
static_assert(sizeof(SharedConstants) == 944);

// cbuffer ClipConstants (b2) of translated vertex shaders.
struct ClipConstants {
    float planes[6][4];
    uint32_t enabled[4];
};

struct FloatConstants {
    float c[256][4];  // cbuffer FloatConstants (b0)
};

// Fixed vertex shader for the pixel passes: a grid of quads over the viewport, every vertex
// computing nonlinear values, so each interpolator is a piecewise-linear function of the
// pixel position spanning about [-2, 2]. Components k % 7 == 3 are exactly 0 and k % 11 == 5
// exactly 1 (the translator emulates Xenos 0 * x = 0, so zeros matter). Both triangles of a
// quad are clockwise on screen: front facing with the default rasterizer state.
const char kPassthroughShader[] = R"(
struct Interpolators { float4 position : SV_Position; float4 t[16] : TEXCOORD0; };
static const uint kCells = 8;
static const uint2 kCorner[6] = { uint2(0, 0), uint2(0, 1), uint2(1, 1), uint2(0, 0), uint2(1, 1), uint2(1, 0) };
Interpolators main(uint id : SV_VertexID) {
    uint cell = id / 6;
    uint2 grid = uint2(cell % kCells, cell / kCells) + kCorner[id % 6];
    float2 p = float2(grid) / kCells * 2.0 - 1.0;
    Interpolators o;
    o.position = float4(p, 0.5 + 0.375 * sin(p.x * 2.1 + p.y * 1.7), 1.0);
    [unroll] for (uint i = 0; i < 16; ++i) {
        float4 v;
        [unroll] for (uint j = 0; j < 4; ++j) {
            uint k = i * 4 + j;
            float value = 2.0 * sin(p.x * (1.3 + 0.21 * i) + p.y * (0.7 + 0.37 * j) + 0.9 * k);
            if (k % 5 == 2) value *= cos(p.x * p.y * 3.0 + k);
            v[j] = k % 7 == 3 ? 0.0 : k % 11 == 5 ? 1.0 : value;
        }
        o.t[i] = v;
    }
    return o;
}
)";

// SplitMix64: deterministic everywhere (std distributions are implementation-defined).
struct Random {
    uint64_t state;
    uint64_t next() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    float uniform(float low, float high) { return low + (high - low) * float(double(next() >> 40) / 16777216.0); }
    uint32_t below(uint32_t n) { return uint32_t(next() % n); }
};

uint16_t toHalf(float value) {  // round to nearest; inputs are normal values in [-2, 2]
    uint32_t x;
    std::memcpy(&x, &value, 4);
    const uint32_t sign = (x >> 16) & 0x8000, mantissa = x & 0x7FFFFF;
    const int32_t exponent = int32_t((x >> 23) & 0xFF) - 127 + 15;
    if (exponent <= 0) return uint16_t(sign);
    if (exponent >= 31) return uint16_t(sign | 0x7C00);
    return uint16_t((sign | (uint32_t(exponent) << 10) | (mantissa >> 13)) + ((mantissa >> 12) & 1));
}

// ---- Command line and cache files ----------------------------------------------------------

struct Options {
    fs::path directory, dump;
    bool dumpAll = false;
    uint32_t createBench = 0;      // --create-bench N: driver create times with N nops (no rendering)
    bool createBenchFxc = false;   // --create-bench-fxc: FXC's optimized code too
    bool createBenchFxcOnly = false;  // --create-bench-fxc-only: only FXC's
    bool pixel = true, vertex = false;
    size_t limit = SIZE_MAX;
    std::string filter;
    bool hw = false, verbose = false, selfTest = false, selfTestOptimized = false;
    double tolerance = 1e-3;
    size_t outliers = 0;  // differing values a pass may have (rounding at frac/floor/compares)
};

struct CacheEntry {
    fs::path path;
    std::string hash;  // 16 hex digits from the file name
    ShaderType type = ShaderType::Pixel;
    std::vector<uint32_t> words;
};

// Layout (translation_cache.h): u64 FNV-1a of the rest, u32 schema 1, u32 length + translator
// fingerprint, u32 type, u32 n + n microcode words (host-endian), then the translation (ignored).
std::string readEntry(const fs::path& path, CacheEntry& entry) {
    std::ifstream file(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)), {});
    if (bytes.size() < 8) return "truncated";
    uint64_t stored, hash = 1469598103934665603ull;
    std::memcpy(&stored, bytes.data(), 8);
    for (size_t i = 8; i < bytes.size(); ++i) hash = (hash ^ uint8_t(bytes[i])) * 1099511628211ull;
    if (hash != stored) return "checksum mismatch";
    size_t at = 8;
    auto word = [&](uint32_t& v) {
        if (bytes.size() - at < 4) return false;
        std::memcpy(&v, bytes.data() + at, 4);
        at += 4;
        return true;
    };
    uint32_t schema, length, type, count;
    if (!word(schema) || schema != 1) return "unknown schema";
    if (!word(length) || length > bytes.size() - at) return "truncated";
    at += length;
    if (!word(type) || type > 1) return "bad shader type";
    if (!word(count) || count > 65536 || size_t(count) * 4 > bytes.size() - at) return "truncated";
    entry.words.resize(count);
    std::memcpy(entry.words.data(), bytes.data() + at, size_t(count) * 4);
    entry.type = type ? ShaderType::Pixel : ShaderType::Vertex;
    entry.path = path;
    const std::string name = path.stem().string();
    const size_t first = name.find('_'), second = name.find('_', first + 1);
    entry.hash = first == std::string::npos ? name : name.substr(first + 1, second - first - 1);
    return {};
}

bool parseOptions(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--pixel-only") { options.pixel = true; options.vertex = false; }
        else if (arg == "--vertex") { options.pixel = false; options.vertex = true; }
        else if (arg == "--all") { options.pixel = options.vertex = true; }
        else if (arg == "--limit" && hasValue) options.limit = std::strtoull(argv[++i], nullptr, 10);
        else if (arg == "--filter" && hasValue) options.filter = argv[++i];
        else if (arg == "--hw") options.hw = true;
        else if (arg == "--verbose") options.verbose = true;
        else if (arg == "--dump" && hasValue) options.dump = argv[++i];
        else if (arg == "--create-bench" && hasValue) options.createBench = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (arg == "--create-bench-fxc") options.createBenchFxc = true;
        else if (arg == "--create-bench-fxc-only") options.createBenchFxc = options.createBenchFxcOnly = true;
        else if (arg == "--dump-all" && hasValue) options.dump = argv[++i], options.dumpAll = true;
        else if (arg == "--tol" && hasValue) options.tolerance = std::strtod(argv[++i], nullptr);
        else if (arg == "--outliers" && hasValue) options.outliers = std::strtoull(argv[++i], nullptr, 10);
        else if (arg == "--self-test") options.selfTest = true;
        else if (arg == "--self-test-optimized") options.selfTestOptimized = true;
        else if (!arg.starts_with("--") && options.directory.empty()) options.directory = arg;
        else { std::printf("unknown or incomplete option: %s\n", arg.c_str()); return false; }
    }
    if (options.directory.empty()) {
        std::printf("usage: dxbc_emit_diff <directory of .translation files> [--pixel-only|--vertex|--all] "
                    "[--limit N] [--filter HASH] [--hw] [--verbose] [--dump DIR] [--tol X] [--outliers N] "
                    "[--self-test|--self-test-optimized]\n");
        return false;
    }
    return true;
}

// ---- Crash containment ---------------------------------------------------------------------
// A half-written emitter produces garbage; an access violation in emitDxbc, D3DDisassemble or
// the runtime's shader validation becomes that shader's failure instead of ending the run.

DWORD guardedCall(void (*function)(void*), void* argument) {
    __try {
        function(argument);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

template <class F>
DWORD guarded(F&& f) {
    return guardedCall([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &f);
}

std::string hex(uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08X", unsigned(v));
    return text;
}

// ---- Test passes ---------------------------------------------------------------------------

struct Pass {
    std::string name;
    SharedConstants shared;
    bool backFace = false;  // pixel: counter-clockwise front faces, so the grid is back facing
    const FloatConstants* floats = nullptr;  // other float constants than the shader's (makeConstants)
    uint32_t clipPlanes = 0x3F;              // vertex: enabled user clip planes (g_clip.x)
};

// Inputs of one shader, seeded by its hash: float constants in [-2, 2] (about 10% exactly 0,
// a few exactly 1), random bools, loop counts 1-4 (start 0, step 1).
void makeConstants(uint64_t seed, const ShaderInfo& info, FloatConstants& floats, SharedConstants& shared,
                   ClipConstants& clip) {
    Random random{seed};
    for (auto& constant : floats.c)
        for (float& v : constant) {
            const uint32_t roll = random.below(100);
            v = roll < 10 ? 0.0f : roll < 13 ? 1.0f : random.uniform(-2.0f, 2.0f);
        }
    shared = {};
    for (uint32_t& b : shared.bools) b = uint32_t(random.next());
    for (uint32_t& l : shared.loops) l = (1 + random.below(4)) | (0u << 8) | (1u << 16);
    for (uint32_t n = 0; n < 16; ++n) {
        shared.vertexEndian[n] = 2;      // 8in32: guestData holds big-endian words
        shared.vertexBase[n] = n * 4096;
        shared.textureSwizzle[n] = 0 | 1 << 3 | 2 << 6 | 3 << 9;  // identity
        shared.textureScale[n][0] = shared.textureScale[n][1] = 1.0f;
        float* size = shared.textureSize[n];
        size[0] = size[1] = 64.0f; size[2] = 1.0f; size[3] = 1.0f;  // 2^exp_adjust
    }
    // The real extent of each bound texture (makeTexture).
    for (size_t n = 0; n < info.textures.size() && n < 16; ++n) {
        float* size = shared.textureSize[n];
        switch (info.textures[n].dimension) {
            case 1: size[0] = 64.0f; size[1] = 1.0f; break;
            case 3: size[0] = size[1] = size[2] = 16.0f; break;
            case 4: size[0] = size[1] = 32.0f; break;
            default: break;
        }
    }
    shared.positionScale[0] = shared.positionScale[1] = shared.positionScale[2] = shared.positionScale[3] = 1.0f;
    shared.alphaTest[0] = 7.0f;  // always
    shared.alphaTest[1] = 0.5f;
    shared.draw[0] = 0xFFFFFFFFu;  // auto index: vertex index = SV_VertexID
    for (auto& plane : clip.planes)
        for (float& v : plane) v = random.uniform(-1.0f, 1.0f);
    clip.enabled[0] = clip.enabled[1] = clip.enabled[2] = clip.enabled[3] = 0;  // per pass
}

// The other value of every bool and loop count (both sides of branches and loop exits).
SharedConstants alternateConstants(const SharedConstants& base) {
    SharedConstants alt = base;
    for (uint32_t& b : alt.bools) b = ~b;
    for (uint32_t& l : alt.loops) l = (l & ~0xFFu) | ((l & 0xFF) % 4 + 1);
    return alt;
}

std::vector<Pass> pixelPasses(const SharedConstants& base) {
    std::vector<Pass> passes;
    passes.push_back({"main", base});
    static const char* kAlphaNames[] = {"", "alpha_less", "alpha_equal", "alpha_lequal",
                                        "alpha_greater", "alpha_notequal", "alpha_gequal"};
    for (uint32_t function = 1; function <= 6; ++function) {
        Pass pass{kAlphaNames[function], base};
        pass.shared.alphaTest[0] = float(function);
        passes.push_back(pass);
    }
    Pass swizzle{"swizzle", base};
    // Binding 0: identity with gamma on red (bit 16) and signed green (bit 20); the others
    // select (w, z, 1, 0) to exercise the constant selects.
    swizzle.shared.textureSwizzle[0] |= 1u << 16 | 1u << 20;
    for (uint32_t n = 1; n < 16; ++n) swizzle.shared.textureSwizzle[n] = 3 | 2 << 3 | 5 << 6 | 4 << 9;
    passes.push_back(swizzle);
    Pass paramGen{"param_gen", base};
    paramGen.shared.alphaTest[3] = 3.0f;  // pixel position into r2
    passes.push_back(paramGen);
    Pass exponent{"color_exponent", base};
    exponent.shared.colorExponent[0] = 1.0f;
    exponent.shared.colorExponent[2] = -1.0f;
    passes.push_back(exponent);
    Pass clamp{"clamp_7e3", base};
    clamp.shared.alphaTest[2] = 2.0f;
    passes.push_back(clamp);
    Pass back{"back_face", base, true};
    passes.push_back(back);
    Pass backParamGen{"back_face_param_gen", paramGen.shared, true};
    passes.push_back(backParamGen);
    passes.push_back({"alt_bools_loops", alternateConstants(base)});
    return passes;
}

std::vector<Pass> vertexPasses(const SharedConstants& base) {
    Pass alt{"alt_bools_loops", alternateConstants(base)};
    alt.clipPlanes = 0x15;  // disabled planes output 1.0
    return {{"main", base}, alt};
}

// ---- Comparison ----------------------------------------------------------------------------

bool same(float a, float b, double tolerance) {
    if (a == b) return true;
    if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
    if (std::isinf(a) || std::isinf(b)) return false;
    if (a == kSentinel || b == kSentinel) return false;  // discarded on one side only
    const double difference = std::fabs(double(a) - double(b));
    return difference <= tolerance * std::max({1.0, std::fabs(double(a)), std::fabs(double(b))});
}

std::string describePixelIndex(size_t index) {
    static const char kComponents[] = "xyzw";
    char text[96];
    const size_t colorFloats = size_t(kPixelFloats) * 4;
    if (index >= colorFloats) {
        const size_t pixel = index - colorFloats;
        std::snprintf(text, sizeof(text), "depth (%zu,%zu)", pixel % kSize, pixel / kSize);
    } else {
        const size_t target = index / kPixelFloats, pixel = (index % kPixelFloats) / 4;
        std::snprintf(text, sizeof(text), "oC%zu (%zu,%zu).%c", target, pixel % kSize, pixel / kSize,
                      kComponents[index % 4]);
    }
    return text;
}

std::string describeVertexIndex(size_t index) {
    static const char kComponents[] = "xyzw";
    const size_t vertex = index / kVertexFloats, f = index % kVertexFloats;
    std::string element;
    if (f < 4) element = std::string("position.") + kComponents[f];
    else if (f < 68) element = "t[" + std::to_string((f - 4) / 4) + "]." + kComponents[(f - 4) % 4];
    else if (f < 72) element = std::string("clip0.") + kComponents[f - 68];
    else element = std::string("clip1.") + kComponents[f - 72];
    return "vertex " + std::to_string(vertex) + " " + element;
}

// First difference and how many values differ; empty when at most `outliers` values differ.
std::string compare(const std::vector<float>& reference, const std::vector<float>& candidate, double tolerance,
                    size_t outliers, bool vertex) {
    size_t first = SIZE_MAX, count = 0;
    for (size_t i = 0; i < reference.size(); ++i)
        if (!same(reference[i], candidate[i], tolerance)) {
            if (first == SIZE_MAX) first = i;
            ++count;
        }
    if (count <= outliers) return {};
    char text[256];
    std::snprintf(text, sizeof(text), "%s: reference %.9g, candidate %.9g (%zu values differ)",
                  (vertex ? describeVertexIndex(first) : describePixelIndex(first)).c_str(),
                  double(reference[first]), double(candidate[first]), count);
    return text;
}

// ---- D3D11 -----------------------------------------------------------------------------------

struct Harness {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Device> hwDevice;  // --hw: NVIDIA adapter
    std::string hwName;
    ComPtr<ID3D11VertexShader> passthrough;
    ComPtr<ID3D11RasterizerState> frontRaster, backRaster;
    ComPtr<ID3D11DepthStencilState> depthAlways;
    ComPtr<ID3D11Texture2D> targets[4], targetStaging, depth, depthStaging;
    ComPtr<ID3D11RenderTargetView> targetViews[4];
    ComPtr<ID3D11DepthStencilView> depthView;
    ComPtr<ID3D11Buffer> floatBuffer, sharedBuffer, clipBuffer;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11ShaderResourceView> textures[5][16];  // [dimension][binding], made on first use
    ComPtr<ID3D11Buffer> guest, streamOut, streamStaging;
    ComPtr<ID3D11ShaderResourceView> guestView;

    std::string init(bool hw) {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                     &device, nullptr, &context)))
            return "WARP device creation failed";
        if (hw) {
            ComPtr<IDXGIFactory1> factory;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                ComPtr<IDXGIAdapter1> adapter;
                for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
                    DXGI_ADAPTER_DESC1 desc{};
                    adapter->GetDesc1(&desc);
                    if (std::wstring(desc.Description).find(L"NVIDIA") == std::wstring::npos) continue;
                    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
                    if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1,
                                                    D3D11_SDK_VERSION, &hwDevice, nullptr, nullptr))) {
                        char name[128];
                        std::snprintf(name, sizeof(name), "%ls", desc.Description);
                        hwName = name;
                        break;
                    }
                }
            }
            if (!hwDevice) return "--hw: no NVIDIA adapter found";
        }
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(D3DCompile(kPassthroughShader, sizeof(kPassthroughShader) - 1, "passthrough", nullptr, nullptr,
                              "main", "vs_5_0", 0, 0, &code, &errors)))
            return std::string("passthrough shader: ") + (errors ? (const char*)errors->GetBufferPointer() : "");
        if (FAILED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &passthrough)))
            return "passthrough shader rejected";

        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        if (FAILED(device->CreateRasterizerState(&raster, &frontRaster))) return "rasterizer state";
        raster.FrontCounterClockwise = TRUE;
        if (FAILED(device->CreateRasterizerState(&raster, &backRaster))) return "rasterizer state";
        D3D11_DEPTH_STENCIL_DESC depthDesc{};
        depthDesc.DepthEnable = TRUE;
        depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(device->CreateDepthStencilState(&depthDesc, &depthAlways))) return "depth state";

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = desc.Height = kSize;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        for (uint32_t n = 0; n < 4; ++n)
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &targets[n])) ||
                FAILED(device->CreateRenderTargetView(targets[n].Get(), nullptr, &targetViews[n])))
                return "render target";
        desc.BindFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &targetStaging))) return "staging texture";
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &depthStaging))) return "depth staging";
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &depth)) ||
            FAILED(device->CreateDepthStencilView(depth.Get(), &dsv, &depthView)))
            return "depth buffer";

        D3D11_BUFFER_DESC buffer{};
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        buffer.ByteWidth = sizeof(FloatConstants);
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &floatBuffer))) return "constant buffer";
        buffer.ByteWidth = sizeof(SharedConstants);
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &sharedBuffer))) return "constant buffer";
        buffer.ByteWidth = sizeof(ClipConstants);
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &clipBuffer))) return "constant buffer";

        D3D11_SAMPLER_DESC samplerDesc{};
        samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&samplerDesc, &sampler))) return "sampler";

        // Vertex data: floats in [-2, 2], stored big-endian (vertexEndian 2 swaps them back).
        std::vector<uint32_t> words(kGuestBytes / 4);
        Random random{0x6775657374ull};
        for (uint32_t& w : words) {
            const float f = random.uniform(-2.0f, 2.0f);
            std::memcpy(&w, &f, 4);
            w = _byteswap_ulong(w);
        }
        buffer.ByteWidth = kGuestBytes;
        buffer.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        const D3D11_SUBRESOURCE_DATA guestData{words.data(), 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        raw.BufferEx.NumElements = kGuestBytes / 4;
        raw.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(device->CreateBuffer(&buffer, &guestData, &guest)) ||
            FAILED(device->CreateShaderResourceView(guest.Get(), &raw, &guestView)))
            return "guest data buffer";
        buffer = {};
        buffer.ByteWidth = kVertexCount * kVertexFloats * 4;
        buffer.BindFlags = D3D11_BIND_STREAM_OUTPUT;
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &streamOut))) return "stream output buffer";
        buffer.BindFlags = 0;
        buffer.Usage = D3D11_USAGE_STAGING;
        buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateBuffer(&buffer, nullptr, &streamStaging))) return "stream output staging";
        return {};
    }

    // Seeded random R16G16B16A16_FLOAT texture with full mips (values in [-0.25, 1.25]):
    // 1: 1D 64, 2: 2D 64x64, 3: 3D 16^3, 4: cube 32.
    ID3D11ShaderResourceView* texture(uint32_t dimension, uint32_t binding) {
        auto& view = textures[dimension][binding];
        if (view) return view.Get();
        Random random{0x7465780000ull + dimension * 64 + binding};
        const uint32_t width = dimension == 3 ? 16 : dimension == 4 ? 32 : 64;
        const uint32_t height = dimension == 1 ? 1 : width, depthCount = dimension == 3 ? width : 1;
        const uint32_t faces = dimension == 4 ? 6 : 1;
        uint32_t mips = 1;
        while ((width >> (mips - 1)) > 1) ++mips;
        std::vector<std::vector<uint16_t>> levels;
        std::vector<D3D11_SUBRESOURCE_DATA> initial;
        levels.reserve(size_t(faces) * mips);
        for (uint32_t face = 0; face < faces; ++face)
            for (uint32_t mip = 0; mip < mips; ++mip) {
                const uint32_t w = std::max(width >> mip, 1u), h = std::max(height >> mip, 1u);
                const uint32_t d = std::max(depthCount >> mip, 1u);
                auto& level = levels.emplace_back(size_t(w) * h * d * 4);
                for (uint16_t& v : level) v = toHalf(random.uniform(-0.25f, 1.25f));
                initial.push_back({level.data(), w * 8, w * h * 8});
            }
        ComPtr<ID3D11Resource> resource;
        HRESULT hr = E_FAIL;
        if (dimension == 1) {
            D3D11_TEXTURE1D_DESC desc{width, mips, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_IMMUTABLE,
                                      D3D11_BIND_SHADER_RESOURCE, 0, 0};
            ComPtr<ID3D11Texture1D> t;
            hr = device->CreateTexture1D(&desc, initial.data(), &t);
            resource = t;
        } else if (dimension == 3) {
            D3D11_TEXTURE3D_DESC desc{width, height, depthCount, mips, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            ComPtr<ID3D11Texture3D> t;
            hr = device->CreateTexture3D(&desc, initial.data(), &t);
            resource = t;
        } else {
            D3D11_TEXTURE2D_DESC desc{width, height, mips, faces, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                                      D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0,
                                      dimension == 4 ? UINT(D3D11_RESOURCE_MISC_TEXTURECUBE) : 0u};
            ComPtr<ID3D11Texture2D> t;
            hr = device->CreateTexture2D(&desc, initial.data(), &t);
            resource = t;
        }
        if (SUCCEEDED(hr)) device->CreateShaderResourceView(resource.Get(), nullptr, &view);
        return view.Get();
    }

    void bindConstants(const FloatConstants& floats, const SharedConstants& shared, const ClipConstants* clip) {
        context->UpdateSubresource(floatBuffer.Get(), 0, nullptr, &floats, 0, 0);
        context->UpdateSubresource(sharedBuffer.Get(), 0, nullptr, &shared, 0, 0);
        if (clip) context->UpdateSubresource(clipBuffer.Get(), 0, nullptr, clip, 0, 0);
    }

    // Draws the grid with `shader` and reads back the four color targets (then depth).
    bool renderPixel(ID3D11PixelShader* shader, const ShaderInfo& info, const FloatConstants& floats, const Pass& pass,
                     std::vector<float>& out) {
        context->ClearState();
        bindConstants(floats, pass.shared, nullptr);
        ID3D11Buffer* buffers[] = {floatBuffer.Get(), sharedBuffer.Get()};
        context->PSSetConstantBuffers(0, 2, buffers);
        std::vector<ID3D11ShaderResourceView*> views;
        std::vector<ID3D11SamplerState*> samplers;
        for (size_t n = 0; n < info.textures.size() && n < 16; ++n) {
            views.push_back(texture(info.textures[n].dimension, uint32_t(n)));
            samplers.push_back(sampler.Get());
        }
        if (!views.empty()) {
            context->PSSetShaderResources(0, UINT(views.size()), views.data());
            context->PSSetSamplers(0, UINT(samplers.size()), samplers.data());
        }
        const float clear[4] = {kSentinel, kSentinel, kSentinel, kSentinel};
        ID3D11RenderTargetView* rtvs[4];
        for (uint32_t n = 0; n < 4; ++n) {
            rtvs[n] = targetViews[n].Get();
            context->ClearRenderTargetView(rtvs[n], clear);
        }
        context->ClearDepthStencilView(depthView.Get(), D3D11_CLEAR_DEPTH, kDepthSentinel, 0);
        context->OMSetRenderTargets(4, rtvs, info.writesDepth ? depthView.Get() : nullptr);
        context->OMSetDepthStencilState(depthAlways.Get(), 0);
        const D3D11_VIEWPORT viewport{0, 0, float(kSize), float(kSize), 0, 1};
        context->RSSetViewports(1, &viewport);
        context->RSSetState(pass.backFace ? backRaster.Get() : frontRaster.Get());
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(passthrough.Get(), nullptr, 0);
        context->PSSetShader(shader, nullptr, 0);
        context->Draw(kGridVertices, 0);
        context->OMSetRenderTargets(0, nullptr, nullptr);

        out.assign(size_t(kPixelFloats) * 4 + (info.writesDepth ? kSize * kSize : 0), 0.0f);
        for (uint32_t n = 0; n < 4; ++n) {
            context->CopyResource(targetStaging.Get(), targets[n].Get());
            if (!readTexture(targetStaging.Get(), 16, out.data() + size_t(n) * kPixelFloats)) return false;
        }
        if (info.writesDepth) {
            context->CopyResource(depthStaging.Get(), depth.Get());
            if (!readTexture(depthStaging.Get(), 4, out.data() + size_t(kPixelFloats) * 4)) return false;
        }
        return true;
    }

    bool readTexture(ID3D11Texture2D* staging, uint32_t pixelBytes, float* out) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) return false;
        for (uint32_t y = 0; y < kSize; ++y)
            std::memcpy(reinterpret_cast<char*>(out) + size_t(y) * kSize * pixelBytes,
                        static_cast<const char*>(mapped.pData) + size_t(y) * mapped.RowPitch, kSize * pixelBytes);
        context->Unmap(staging, 0);
        return true;
    }

    // Runs `shader` on kVertexCount points (vertex index = SV_VertexID) and streams out every
    // output: `streamShader` is a geometry shader made from the same bytecode (stream output
    // without a geometry shader).
    bool renderVertex(ID3D11VertexShader* shader, ID3D11GeometryShader* streamShader, const ShaderInfo& info,
                      const FloatConstants& floats, const ClipConstants& clip, const Pass& pass,
                      std::vector<float>& out) {
        context->ClearState();
        ClipConstants passClip = clip;
        passClip.enabled[0] = pass.clipPlanes;
        bindConstants(floats, pass.shared, &passClip);
        ID3D11Buffer* buffers[] = {floatBuffer.Get(), sharedBuffer.Get(), clipBuffer.Get()};
        context->VSSetConstantBuffers(0, 3, buffers);
        ID3D11ShaderResourceView* guestViews[] = {guestView.Get(), guestView.Get()};  // guestData, guestMemory
        context->VSSetShaderResources(0, 2, guestViews);
        for (size_t n = 0; n < info.textures.size() && n < 8; ++n) {
            ID3D11ShaderResourceView* view = texture(info.textures[n].dimension, uint32_t(n));
            ID3D11SamplerState* s = sampler.Get();
            context->VSSetShaderResources(kVertexTextureBase + UINT(n), 1, &view);
            context->VSSetSamplers(UINT(n), 1, &s);
        }
        std::vector<float> fill(size_t(kVertexCount) * kVertexFloats, kSentinel);
        context->UpdateSubresource(streamOut.Get(), 0, nullptr, fill.data(), 0, 0);
        const UINT offset = 0;
        ID3D11Buffer* target = streamOut.Get();
        context->SOSetTargets(1, &target, &offset);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        context->VSSetShader(shader, nullptr, 0);
        context->GSSetShader(streamShader, nullptr, 0);
        context->Draw(kVertexCount, 0);
        context->SOSetTargets(0, nullptr, nullptr);
        context->CopyResource(streamStaging.Get(), streamOut.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(streamStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        out.resize(size_t(kVertexCount) * kVertexFloats);
        std::memcpy(out.data(), mapped.pData, out.size() * 4);
        context->Unmap(streamStaging.Get(), 0);
        return true;
    }

    // Stream output declaration of a translated vertex shader's VertexOutput.
    HRESULT createStreamShader(const void* code, size_t size, ComPtr<ID3D11GeometryShader>& out) {
        std::vector<D3D11_SO_DECLARATION_ENTRY> entries;
        entries.push_back({0, "SV_Position", 0, 0, 4, 0});
        for (UINT i = 0; i < 16; ++i) entries.push_back({0, "TEXCOORD", i, 0, 4, 0});
        entries.push_back({0, "SV_ClipDistance", 0, 0, 4, 0});
        entries.push_back({0, "SV_ClipDistance", 1, 0, 2, 0});
        const UINT stride = kVertexFloats * 4;
        return device->CreateGeometryShaderWithStreamOutput(code, size, entries.data(), UINT(entries.size()), &stride,
                                                            1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &out);
    }
};

// FXC's reflection of a reference shader must match the structs above.
std::string checkLayout(ID3DBlob* code, bool vertex) {
    ComPtr<ID3D11ShaderReflection> reflection;
    if (FAILED(D3DReflect(code->GetBufferPointer(), code->GetBufferSize(), IID_ID3D11ShaderReflection,
                          reinterpret_cast<void**>(reflection.GetAddressOf()))))
        return "D3DReflect failed";
    struct Field { const char* name; size_t offset, size; };
    const Field shared[] = {
        {"g_bools", offsetof(SharedConstants, bools), sizeof(SharedConstants::bools)},
        {"g_loops", offsetof(SharedConstants, loops), sizeof(SharedConstants::loops)},
        {"g_vertexEndian", offsetof(SharedConstants, vertexEndian), sizeof(SharedConstants::vertexEndian)},
        {"g_vertexBase", offsetof(SharedConstants, vertexBase), sizeof(SharedConstants::vertexBase)},
        {"g_textureSize", offsetof(SharedConstants, textureSize), sizeof(SharedConstants::textureSize)},
        {"g_textureSwizzle", offsetof(SharedConstants, textureSwizzle), sizeof(SharedConstants::textureSwizzle)},
        {"g_positionScale", offsetof(SharedConstants, positionScale), 16},
        {"g_positionOffset", offsetof(SharedConstants, positionOffset), 16},
        {"g_alphaTest", offsetof(SharedConstants, alphaTest), 16},
        {"g_textureScale", offsetof(SharedConstants, textureScale), sizeof(SharedConstants::textureScale)},
        {"g_draw", offsetof(SharedConstants, draw), 16},
        {"g_colorExponent", offsetof(SharedConstants, colorExponent), 16},
    };
    auto check = [&](const char* bufferName, size_t bufferSize, const Field* fields, size_t count) -> std::string {
        ID3D11ShaderReflectionConstantBuffer* buffer = reflection->GetConstantBufferByName(bufferName);
        D3D11_SHADER_BUFFER_DESC desc{};
        if (FAILED(buffer->GetDesc(&desc))) return std::string(bufferName) + " not found";
        if (desc.Size != bufferSize)
            return std::string(bufferName) + " is " + std::to_string(desc.Size) + " bytes, expected " +
                   std::to_string(bufferSize);
        for (size_t i = 0; i < count; ++i) {
            D3D11_SHADER_VARIABLE_DESC variable{};
            if (FAILED(buffer->GetVariableByName(fields[i].name)->GetDesc(&variable)))
                return std::string(fields[i].name) + " not found";
            if (variable.StartOffset != fields[i].offset || variable.Size != fields[i].size)
                return std::string(fields[i].name) + " at " + std::to_string(variable.StartOffset) + "+" +
                       std::to_string(variable.Size) + ", expected " + std::to_string(fields[i].offset) + "+" +
                       std::to_string(fields[i].size);
        }
        return {};
    };
    const Field floats[] = {{"c", 0, sizeof(FloatConstants)}};
    std::string error = check("SharedConstants", sizeof(SharedConstants), shared, std::size(shared));
    if (error.empty()) error = check("FloatConstants", sizeof(FloatConstants), floats, 1);
    if (error.empty() && vertex) {
        const Field clip[] = {{"g_clipPlanes", 0, 96}, {"g_clip", 96, 16}};
        error = check("ClipConstants", sizeof(ClipConstants), clip, 2);
    }
    return error;
}

std::string disassembly(const void* code, size_t size, UINT flags, HRESULT& hr) {
    ComPtr<ID3DBlob> text;
    const DWORD crash = guarded([&] { hr = D3DDisassemble(code, size, flags, nullptr, &text); });
    if (crash) hr = E_ABORT;
    return SUCCEEDED(hr) && text ? std::string(static_cast<const char*>(text->GetBufferPointer())) : std::string();
}

void writeFile(const fs::path& path, const void* data, size_t size) {
    std::ofstream file(path, std::ios::binary);
    file.write(static_cast<const char*>(data), std::streamsize(size));
}

enum Outcome { kPass, kUnsupported, kInvalid, kRejected, kMismatch, kSkipped, kOutcomeCount };
const char* kOutcomeNames[] = {"pass", "unsupported", "invalid", "rejected", "mismatch", "skipped"};

struct Result {
    Outcome outcome = kPass;
    std::string detail;
};

// Reference main pass outputs: varying across pixels (vertices), constant, all discarded.
struct Coverage {
    uint32_t varying = 0, constant = 0, discarded = 0;
};

// What writeDxbcChecksum does to FXC's own containers (checksum cleared, then recomputed).
struct ChecksumStats {
    uint32_t reproduced = 0, wrong = 0, untouched = 0;
};

class Runner {
public:
    Runner(const Options& options, Harness& harness) : options_(options), gpu_(harness) {}

    Result run(const CacheEntry& entry) {
        lastCoverage_.clear();
        shaderWritten_ = shaderVarying_ = false;
        const bool pixel = entry.type == ShaderType::Pixel;
        const Program program = decode(entry.type, entry.words);
        const TranslatedShader translated = translate(program);
        if (!translated.error.empty()) return {kSkipped, "translator: " + translated.error};

        // Reference: FXC without optimization.
        const char* profile = pixel ? "ps_5_0" : "vs_5_0";
        ComPtr<ID3DBlob> reference, errors;
        const auto compileStart = std::chrono::high_resolution_clock::now();
        const HRESULT compiled = D3DCompile(translated.hlsl.data(), translated.hlsl.size(), entry.hash.c_str(), nullptr,
                                            nullptr, "main", profile, D3DCOMPILE_SKIP_OPTIMIZATION, 0, &reference, &errors);
        fxcMilliseconds_ += std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() -
                                                                      compileStart).count();
        if (FAILED(compiled)) {
            std::string message = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
            if (message.size() > 300) message.resize(300);
            return {kSkipped, "reference FXC compile failed: " + message};
        }
        ++referenceCompiles_;
        if (!layoutChecked_[pixel]) {
            layoutChecked_[pixel] = true;
            const std::string error = checkLayout(reference.Get(), !pixel);
            if (!error.empty()) {
                std::printf("FATAL: constant buffer layout differs from translator.cpp: %s\n", error.c_str());
                std::exit(2);
            }
            std::printf("%s constant buffer layout matches FXC's reflection (SharedConstants %zu bytes)\n",
                        pixel ? "Pixel" : "Vertex", sizeof(SharedConstants));
        }
        checkChecksum(reference.Get());

        // Candidate: emitDxbc, or FXC itself in the self tests.
        std::vector<uint32_t> candidate;
        if (options_.selfTest) {
            candidate.resize(reference->GetBufferSize() / 4);
            std::memcpy(candidate.data(), reference->GetBufferPointer(), candidate.size() * 4);
        } else if (options_.selfTestOptimized) {
            ComPtr<ID3DBlob> optimized;
            if (FAILED(D3DCompile(translated.hlsl.data(), translated.hlsl.size(), entry.hash.c_str(), nullptr, nullptr,
                                  "main", profile, 0, 0, &optimized, nullptr)))
                return {kSkipped, "optimized FXC compile failed"};
            candidate.resize(optimized->GetBufferSize() / 4);
            std::memcpy(candidate.data(), optimized->GetBufferPointer(), candidate.size() * 4);
        } else {
            DxbcShader emitted;
            double microseconds = 0;
            const DWORD crash = guarded([&] {
                try {
                    const auto start = std::chrono::high_resolution_clock::now();
                    DxbcShader result = emitDxbc(program, translated);
                    microseconds = std::chrono::duration<double, std::micro>(
                                       std::chrono::high_resolution_clock::now() - start).count();
                    emitted = std::move(result);
                } catch (const std::exception& e) {
                    emitted = {{}, std::string("exception: ") + e.what()};
                }
            });
            if (crash) return fail(entry, translated, reference.Get(), {}, {kInvalid, "emitDxbc crashed (" + hex(crash) + ")"});
            emitMicroseconds_.push_back(microseconds);
            if (emitted.code.empty()) {
                ++errorHistogram_[emitted.error.empty() ? std::string("(no error string)") : emitted.error];
                return {kUnsupported, emitted.error};
            }
            candidate = std::move(emitted.code);
        }
        const void* code = candidate.data();
        const size_t size = candidate.size() * 4;

        HRESULT hr = S_OK;
        disassembly(code, size, 0, hr);
        if (FAILED(hr))
            return fail(entry, translated, reference.Get(), candidate,
                        {kInvalid, hr == E_ABORT ? "D3DDisassemble crashed" : "D3DDisassemble failed (" + hex(hr) + ")"});

        // Creation on WARP (and the NVIDIA driver with --hw).
        ComPtr<ID3D11PixelShader> pixelShader;
        ComPtr<ID3D11VertexShader> vertexShader;
        ComPtr<ID3D11GeometryShader> streamShader;
        auto create = [&](ID3D11Device* device) -> HRESULT {
            HRESULT created = E_ABORT;
            ComPtr<ID3D11PixelShader> ps;
            ComPtr<ID3D11VertexShader> vs;
            const DWORD crash = guarded([&] {
                created = pixel ? device->CreatePixelShader(code, size, nullptr, &ps)
                                : device->CreateVertexShader(code, size, nullptr, &vs);
            });
            if (crash) return E_ABORT;
            if (device == gpu_.device.Get()) { pixelShader = ps; vertexShader = vs; }
            return created;
        };
        if (FAILED(hr = create(gpu_.device.Get())))
            return fail(entry, translated, reference.Get(), candidate,
                        {kRejected, "WARP Create" + std::string(pixel ? "Pixel" : "Vertex") + "Shader " + hex(hr)});
        if (gpu_.hwDevice && FAILED(hr = create(gpu_.hwDevice.Get())))
            return fail(entry, translated, reference.Get(), candidate,
                        {kRejected, gpu_.hwName + " Create" + std::string(pixel ? "Pixel" : "Vertex") + "Shader " + hex(hr)});
        if (!pixel && FAILED(hr = gpu_.createStreamShader(code, size, streamShader)))
            return fail(entry, translated, reference.Get(), candidate,
                        {kRejected, "stream output from the candidate's output signature " + hex(hr)});

        // Reference shaders on the same device.
        ComPtr<ID3D11PixelShader> referencePixel;
        ComPtr<ID3D11VertexShader> referenceVertex;
        ComPtr<ID3D11GeometryShader> referenceStream;
        const bool referenceCreated =
            pixel ? SUCCEEDED(gpu_.device->CreatePixelShader(reference->GetBufferPointer(), reference->GetBufferSize(),
                                                             nullptr, &referencePixel))
                  : SUCCEEDED(gpu_.device->CreateVertexShader(reference->GetBufferPointer(), reference->GetBufferSize(),
                                                              nullptr, &referenceVertex)) &&
                        SUCCEEDED(gpu_.createStreamShader(reference->GetBufferPointer(), reference->GetBufferSize(),
                                                          referenceStream));
        if (!referenceCreated) return {kSkipped, "reference shader rejected by WARP"};

        uint64_t seed = std::strtoull(entry.hash.c_str(), nullptr, 16);
        FloatConstants shaderFloats;
        SharedConstants shared;
        ClipConstants clip;
        makeConstants(seed, translated.info, shaderFloats, shared, clip);
        std::vector<Pass> passes = pixel ? pixelPasses(shared) : vertexPasses(shared);
        // Positive constants without zeros: fewer kills, zero factors and saturated results.
        FloatConstants positive;
        Random random{seed ^ 0x706F736974697665ull};
        for (auto& constant : positive.c)
            for (float& v : constant) v = random.uniform(0.05f, 1.0f);
        passes.push_back({"positive_constants", shared, false, &positive});
        std::string firstMismatch;
        uint32_t mismatchedPasses = 0;
        std::vector<float> expected, actual;
        for (const Pass& pass : passes) {
            const FloatConstants& floats = pass.floats ? *pass.floats : shaderFloats;
            bool rendered;
            if (pixel) {
                rendered = gpu_.renderPixel(referencePixel.Get(), translated.info, floats, pass, expected);
            } else {
                rendered = gpu_.renderVertex(referenceVertex.Get(), referenceStream.Get(), translated.info, floats, clip,
                                             pass, expected);
            }
            if (rendered) recordCoverage(expected, pixel);
            DWORD crash = 0;
            bool candidateRendered = false;
            if (rendered) crash = guarded([&] {
                candidateRendered = pixel ? gpu_.renderPixel(pixelShader.Get(), translated.info, floats, pass, actual)
                                          : gpu_.renderVertex(vertexShader.Get(), streamShader.Get(), translated.info,
                                                              floats, clip, pass, actual);
            });
            if (!rendered || crash || !candidateRendered)
                return fail(entry, translated, reference.Get(), candidate,
                            {kMismatch, "pass " + pass.name + ": " +
                                            (crash ? "WARP crashed (" + hex(crash) + ")" : std::string("readback failed"))});
            const std::string difference = compare(expected, actual, options_.tolerance, options_.outliers, !pixel);
            if (difference.empty()) continue;
            if (!mismatchedPasses++) firstMismatch = "pass " + pass.name + ", " + difference;
        }
        finishCoverage();
        if (mismatchedPasses)
            return fail(entry, translated, reference.Get(), candidate,
                        {kMismatch, firstMismatch + " [" + std::to_string(mismatchedPasses) + "/" +
                                        std::to_string(passes.size()) + " passes differ]"});
        if (options_.dumpAll) fail(entry, translated, reference.Get(), candidate, {kPass, "pass"});
        return {kPass, {}};
    }

    const std::vector<double>& emitMicroseconds() const { return emitMicroseconds_; }
    const std::map<std::string, uint32_t>& errorHistogram() const { return errorHistogram_; }
    const ChecksumStats& checksums() const { return checksums_; }
    double fxcMilliseconds() const { return fxcMilliseconds_; }
    uint32_t referenceCompiles() const { return referenceCompiles_; }
    const Coverage& coverage() const { return coverage_; }
    const std::string& lastCoverage() const { return lastCoverage_; }  // of the last shader run

private:
    // How much the reference outputs exercise the comparison: varying (some target differs
    // between pixels, or is discarded in some pixels only, or some output differs between
    // vertices, in some pass), constant everywhere, or every pixel discarded in every pass.
    // Constant shaders compare little.
    void recordCoverage(const std::vector<float>& output, bool pixel) {
        const size_t records = pixel ? 4 * size_t(kSize) * kSize : kVertexCount;
        const size_t floats = pixel ? 4 : kVertexFloats, perTarget = pixel ? size_t(kSize) * kSize : records;
        for (size_t target = 0; target < records / perTarget; ++target) {
            const float* first = nullptr;
            size_t written = 0;
            for (size_t i = 0; i < perTarget; ++i) {
                const float* v = output.data() + (target * perTarget + i) * floats;
                if (v[0] == kSentinel) continue;
                ++written;
                if (!first) first = v;
                else if (std::memcmp(first, v, floats * 4)) shaderVarying_ = true;
            }
            if (written) shaderWritten_ = true;
            if (written && written < perTarget) shaderVarying_ = true;
        }
    }
    void finishCoverage() {
        ++(shaderVarying_ ? coverage_.varying : shaderWritten_ ? coverage_.constant : coverage_.discarded);
        lastCoverage_ = shaderVarying_ ? "varying" : shaderWritten_ ? "constant" : "all discarded";
    }

    // writeDxbcChecksum must reproduce FXC's own checksum of each reference container.
    void checkChecksum(ID3DBlob* reference) {
        std::vector<uint32_t> container(reference->GetBufferSize() / 4);
        std::memcpy(container.data(), reference->GetBufferPointer(), container.size() * 4);
        if (container.size() < 8) return;
        const std::vector<uint32_t> original(container.begin() + 1, container.begin() + 5);
        std::fill(container.begin() + 1, container.begin() + 5, 0u);
        const DWORD crash = guarded([&] { writeDxbcChecksum(container); });
        const std::vector<uint32_t> computed(container.begin() + 1, container.begin() + 5);
        if (crash) ++checksums_.wrong;
        else if (computed == original) ++checksums_.reproduced;
        else if (computed == std::vector<uint32_t>(4, 0u)) ++checksums_.untouched;
        else ++checksums_.wrong;
    }

    // --dump: the HLSL, both containers and their disassembly, and what failed.
    Result fail(const CacheEntry& entry, const TranslatedShader& translated, ID3DBlob* reference,
                const std::vector<uint32_t>& candidate, Result result) {
        if (options_.dump.empty()) return result;
        std::error_code ignored;
        fs::create_directories(options_.dump, ignored);
        const fs::path base = options_.dump / ((entry.type == ShaderType::Pixel ? "ps_" : "vs_") + entry.hash);
        writeFile(fs::path(base).concat(".hlsl"), translated.hlsl.data(), translated.hlsl.size());
        writeFile(fs::path(base).concat(".txt"), result.detail.data(), result.detail.size());
        const UINT flags = D3D_DISASM_ENABLE_INSTRUCTION_NUMBERING;
        HRESULT hr;
        writeFile(fs::path(base).concat(".reference.dxbc"), reference->GetBufferPointer(), reference->GetBufferSize());
        const std::string referenceText = disassembly(reference->GetBufferPointer(), reference->GetBufferSize(), flags, hr);
        writeFile(fs::path(base).concat(".reference.asm"), referenceText.data(), referenceText.size());
        if (!candidate.empty()) {
            writeFile(fs::path(base).concat(".emitted.dxbc"), candidate.data(), candidate.size() * 4);
            const std::string text = disassembly(candidate.data(), candidate.size() * 4, flags, hr);
            if (SUCCEEDED(hr)) writeFile(fs::path(base).concat(".emitted.asm"), text.data(), text.size());
        }
        return result;
    }

    const Options& options_;
    Harness& gpu_;
    bool layoutChecked_[2] = {false, false};
    std::vector<double> emitMicroseconds_;
    std::map<std::string, uint32_t> errorHistogram_;
    ChecksumStats checksums_;
    double fxcMilliseconds_ = 0;
    uint32_t referenceCompiles_ = 0;
    Coverage coverage_;
    std::string lastCoverage_;
    bool shaderWritten_ = false, shaderVarying_ = false;
};

std::string lower(std::string text) {
    for (char& c : text) c = char(std::tolower(uint8_t(c)));
    return text;
}

}  // namespace

// --create-bench: how long the display driver takes to create each shader (its compile to GPU
// code). Single-threaded, on the high-performance adapter, bytes made new with nops.
int createBench(const Options& options, const std::vector<CacheEntry>& entries) {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)))) {
        std::printf("FATAL: no adapter\n");
        return 2;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    ComPtr<ID3D11Device> device;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
                                 &device, nullptr, nullptr))) {
        std::printf("FATAL: no device\n");
        return 2;
    }
    std::printf("create bench on %ls, %u nops\n", desc.Description, options.createBench);
    struct Stats { std::vector<double> ms; double bytes = 0; };
    std::map<std::string, Stats> stats;
    auto timed = [&](const std::string& key, bool pixel, const std::vector<uint32_t>& code) {
        const auto start = std::chrono::steady_clock::now();
        HRESULT hr;
        if (pixel) {
            ComPtr<ID3D11PixelShader> shader;
            hr = device->CreatePixelShader(code.data(), code.size() * 4, nullptr, &shader);
        } else {
            ComPtr<ID3D11VertexShader> shader;
            hr = device->CreateVertexShader(code.data(), code.size() * 4, nullptr, &shader);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (FAILED(hr)) { std::printf("%s create failed %08X\n", key.c_str(), unsigned(hr)); return; }
        stats[key].ms.push_back(ms);
        stats[key].bytes += double(code.size() * 4);
    };
    auto cpuSeconds = [] {
        FILETIME created, exited, kernel, user;
        GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
        auto value = [](FILETIME f) { return double((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e7; };
        return value(kernel) + value(user);
    };
    // All code first (emitting and FXC are not measured), then the creates in one burst.
    struct Item { std::string key; bool pixel; std::vector<uint32_t> code; };
    std::vector<Item> items;
    for (const auto& entry : entries) {
        const bool pixel = entry.type == ShaderType::Pixel;
        const Program program = decode(entry.type, entry.words);
        const TranslatedShader translated = translate(program);
        if (!translated.error.empty()) continue;
        const DxbcShader emitted = emitDxbc(program, translated);
        if (emitted.code.empty()) continue;
        if (!options.createBenchFxcOnly)
            items.push_back({std::string(pixel ? "ps " : "vs ") + "emitted " + emitted.shape, pixel,
                             withNops(emitted.code.data(), emitted.code.size() * 4, options.createBench)});
        if (options.createBenchFxc) {
            ComPtr<ID3DBlob> code, errors;
            if (SUCCEEDED(D3DCompile(translated.hlsl.data(), translated.hlsl.size(), entry.hash.c_str(), nullptr, nullptr,
                                     "main", pixel ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &errors)))
                items.push_back({std::string(pixel ? "ps " : "vs ") + "fxc -O1 (same shaders)", pixel,
                                 withNops(code->GetBufferPointer(), code->GetBufferSize(), options.createBench)});
        }
    }
    Sleep(2000);
    const double cpuBefore = cpuSeconds();
    const auto wallBefore = std::chrono::steady_clock::now();
    for (const auto& item : items) timed(item.key, item.pixel, item.code);
    const double loopCpu = cpuSeconds() - cpuBefore;
    const double loopWall = std::chrono::duration<double>(std::chrono::steady_clock::now() - wallBefore).count();
    // The driver compiles on its own threads after the create returns: wait until it is idle.
    const auto idleStart = std::chrono::steady_clock::now();
    double last = cpuSeconds();
    for (int quiet = 0; quiet < 3;) {
        Sleep(1000);
        const double now = cpuSeconds();
        quiet = now - last < 0.05 ? quiet + 1 : 0;
        last = now;
    }
    const double idleWall = std::chrono::duration<double>(std::chrono::steady_clock::now() - idleStart).count() - 3;
    std::printf("process CPU: %.1f s in the loop (%.1f s wall), driver compiles after it: %.1f s CPU over %.1f s\n",
                loopCpu, loopWall, last - cpuBefore - loopCpu, idleWall);
    double all = 0;
    for (auto& [key, s] : stats) {
        std::sort(s.ms.begin(), s.ms.end());
        double sum = 0;
        for (double v : s.ms) sum += v;
        all += key.find("fxc") == std::string::npos ? sum : 0;
        std::printf("%-34s %5zu  total %8.0f ms  median %6.1f  p90 %6.1f  max %6.1f  avg size %6.0f\n", key.c_str(),
                    s.ms.size(), sum, s.ms[s.ms.size() / 2], s.ms[s.ms.size() * 9 / 10], s.ms.back(),
                    s.bytes / s.ms.size());
    }
    std::printf("emitted total %.0f ms\n", all);
    return 0;
}

int main(int argc, char** argv) {
    Options options;
    if (!parseOptions(argc, argv, options)) return 2;
    if (!fs::is_directory(options.directory)) {
        std::printf("not a directory: %s\n", options.directory.string().c_str());
        return 2;
    }
    const auto runStart = std::chrono::steady_clock::now();

    // Shaders in file name order (type, then hash), filtered.
    std::vector<fs::path> paths;
    for (const auto& item : fs::directory_iterator(options.directory))
        if (item.is_regular_file() && item.path().extension() == ".translation") paths.push_back(item.path());
    std::sort(paths.begin(), paths.end());
    std::vector<CacheEntry> entries;
    uint32_t unreadable = 0;
    for (const auto& path : paths) {
        if (entries.size() >= options.limit) break;
        CacheEntry entry;
        const std::string error = readEntry(path, entry);
        if (!error.empty()) {
            std::printf("unreadable %s: %s\n", path.filename().string().c_str(), error.c_str());
            ++unreadable;
            continue;
        }
        if (entry.type == ShaderType::Pixel ? !options.pixel : !options.vertex) continue;
        if (!options.filter.empty() && lower(entry.hash).find(lower(options.filter)) == std::string::npos) continue;
        entries.push_back(std::move(entry));
    }
    std::printf("%zu shaders from %s%s\n", entries.size(), options.directory.string().c_str(),
                options.selfTest ? " (self test: FXC reference as candidate)"
                : options.selfTestOptimized ? " (self test: FXC optimized compile as candidate)" : "");

    Harness harness;
    if (const std::string error = harness.init(options.hw); !error.empty()) {
        std::printf("FATAL: %s\n", error.c_str());
        return 2;
    }
    if (options.hw) std::printf("Also creating candidates on %s\n", harness.hwName.c_str());

    if (options.createBench) return createBench(options, entries);

    Runner runner(options, harness);
    uint32_t counts[kOutcomeCount] = {};
    std::map<std::string, uint32_t> skipReasons;
    for (const auto& entry : entries) {
        const Result result = runner.run(entry);
        const std::string coverage = runner.lastCoverage();
        ++counts[result.outcome];
        const char* stage = entry.type == ShaderType::Pixel ? "PS" : "VS";
        const bool failure = result.outcome == kInvalid || result.outcome == kRejected || result.outcome == kMismatch;
        if (result.outcome == kSkipped) ++skipReasons[result.detail.substr(0, result.detail.find('\n'))];
        if (failure || options.verbose || result.outcome == kSkipped)
            std::printf("%s %s %s%s%s%s%s\n", stage, entry.hash.c_str(), kOutcomeNames[result.outcome],
                        result.detail.empty() ? "" : ": ", result.detail.c_str(),
                        options.verbose && !coverage.empty() ? "  [reference output: " : "",
                        options.verbose && !coverage.empty() ? (coverage + "]").c_str() : "");
    }

    // Summary.
    std::printf("\n==== Summary (%zu shaders, %.1f s) ====\n", entries.size(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - runStart).count());
    for (int outcome = 0; outcome < kOutcomeCount; ++outcome)
        std::printf("  %-12s %u\n", kOutcomeNames[outcome], counts[outcome]);
    if (unreadable) std::printf("  unreadable files: %u\n", unreadable);
    if (runner.referenceCompiles())
        std::printf("FXC reference (skip optimization): %u compiled, average %.1f ms\n", runner.referenceCompiles(),
                    runner.fxcMilliseconds() / runner.referenceCompiles());
    std::vector<double> times = runner.emitMicroseconds();
    if (!times.empty()) {
        std::sort(times.begin(), times.end());
        double sum = 0;
        for (double t : times) sum += t;
        const size_t p99 = std::min(times.size() - 1, size_t(std::ceil(times.size() * 0.99)) - 1);
        std::printf("emitDxbc time (us, %zu calls): average %.1f, p99 %.1f, max %.1f\n", times.size(),
                    sum / times.size(), times[p99], times.back());
    }
    if (!runner.errorHistogram().empty()) {
        std::vector<std::pair<uint32_t, std::string>> errors;
        for (const auto& [error, count] : runner.errorHistogram()) errors.push_back({count, error});
        std::sort(errors.begin(), errors.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::printf("Unsupported (emitDxbc error strings):\n");
        for (const auto& [count, error] : errors) std::printf("  %5u  %s\n", count, error.c_str());
    }
    if (!skipReasons.empty()) {
        std::printf("Skipped:\n");
        for (const auto& [reason, count] : skipReasons) std::printf("  %5u  %s\n", count, reason.c_str());
    }
    const Coverage& coverage = runner.coverage();
    if (coverage.varying + coverage.constant + coverage.discarded)
        std::printf("Reference outputs over all passes: varying %u, constant %u, all discarded %u\n",
                    coverage.varying, coverage.constant, coverage.discarded);
    const ChecksumStats& checksums = runner.checksums();
    const uint32_t checked = checksums.reproduced + checksums.wrong + checksums.untouched;
    bool checksumFailed = false;
    if (checked) {
        if (checksums.untouched == checked) {
            std::printf("writeDxbcChecksum: not implemented (leaves the checksum zero)\n");
        } else {
            std::printf("writeDxbcChecksum: reproduces %u of %u FXC containers\n", checksums.reproduced, checked);
            checksumFailed = checksums.reproduced != checked;
        }
    }
    const bool ok = !counts[kInvalid] && !counts[kRejected] && !counts[kMismatch] && !checksumFailed;
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
