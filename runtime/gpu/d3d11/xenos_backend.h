#pragma once
// Executes Xenos draws, resolves and swaps with Direct3D 11.
// Runs on the command processor thread.
#include "gpu/d3d11/renderer.h"
#include "gpu/xenos/translator.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace lc::gpu {

// Set by the command processor when a vertex (0) or pixel (1) shader constant
// register is written; draws rebuild their constant buffers only then.
extern std::atomic<bool> constantsWritten[2];

struct DrawRequest {
    uint32_t initiator = 0;          // VGT_DRAW_INITIATOR
    uint32_t indexBase = 0;          // DMA index buffer (physical)
    uint32_t indexEndian = 0;
    std::vector<uint32_t> inlineIndices;  // DRAW_INDX_2 immediate data, guest dwords
};

// Microcode lookup by the hash the command processor assigned.
using ShaderSource = std::function<const std::vector<uint32_t>*(uint64_t hash)>;

class XenosBackend {
public:
    XenosBackend(D3D11Renderer& renderer, const std::atomic<uint32_t>* registers, ShaderSource shaders);
    ~XenosBackend();
    void draw(const DrawRequest& request, uint64_t vertexShader, uint64_t pixelShader);
    void swap(uint32_t frontBuffer);
    // Presents the last frame again (paused game under the F1 menu).
    void presentAgain();
    // First-use shader compilation: the handler runs on the command processor thread
    // when a draw requests a shader never seen before; prefetchShader queues a
    // compile without waiting (the hash must be known to the ShaderSource).
    void setShaderMissHandler(std::function<void()> handler);
    void prefetchShader(uint64_t hash, bool pixel);
    bool hasShader(uint64_t hash) const;
    // Texture lookahead: the handler runs on the command processor thread when a draw is
    // about to upload a texture nobody prepared; prepareTexture queues a fetch constant
    // (6 dwords) seen in the commands ahead for upload on worker threads.
    void setTextureMissHandler(std::function<void()> handler);
    void prepareTexture(const uint32_t* fetchWords);

    // Compiles pixel shader microcode (from the disc's packages) into the shader cache
    // ahead of play, on `threads` threads; already-cached shaders are skipped. No device
    // is needed: a draw that first uses one only translates it and loads the bytecode.
    struct PrepareResult {
        size_t total = 0, compiled = 0, cached = 0, failed = 0;
        std::vector<std::string> warmed;  // cache file names handed to the driver
    };
    // Compiles the disc's shaders into the shader cache: pixel shaders as they are, vertex
    // shaders as templates (xenos/vertex_templates.h). lowPriority: the workers run at the
    // lowest thread priority (the game keeps playing).
    static PrepareResult prepareShaders(const std::vector<std::vector<uint32_t>>& programs, xenos::ShaderType type,
                                        unsigned threads, bool lowPriority, const std::atomic<bool>& cancel,
                                        const std::function<void(size_t done, size_t total)>& progress);
    // Hands every other compiled shader in the cache (the game's own compiles) to the display
    // driver once, so its first create in play hits the driver's disk cache (after a driver
    // update, for example). Returns how many.
    static size_t warmCachedShaders(const std::vector<std::string>& alreadyWarmed, unsigned threads, bool lowPriority,
                                    const std::atomic<bool>& cancel);
    // The vertex shader templates a first-use vertex shader is matched against.
    static void saveVertexTemplates(const std::vector<std::vector<uint32_t>>& programs);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lc::gpu
