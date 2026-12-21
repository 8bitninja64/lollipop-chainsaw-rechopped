#pragma once
// Guest textures as D3D11 shader resources.
#include <d3d11.h>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <unordered_map>
#include <tuple>
#include "../page_stamp.h"
#include "texture_sign.h"

namespace lc::gpu {

// Decoded texture fetch constant (6 dwords).
struct TextureFetch {
    uint32_t words[6] = {};
    uint32_t type() const { return words[0] & 3; }
    uint32_t clampX() const { return (words[0] >> 10) & 7; }
    uint32_t clampY() const { return (words[0] >> 13) & 7; }
    uint32_t clampZ() const { return (words[0] >> 16) & 7; }
    uint32_t pitchTexels() const { return ((words[0] >> 22) & 0x1FF) * 32; }
    bool tiled() const { return words[0] >> 31; }
    uint32_t format() const { return words[1] & 0x3F; }
    DXGI_FORMAT signedFormat() const { return signedTextureFormat(format(), (words[0] >> 2) & 255); }
    uint32_t endian() const { return (words[1] >> 6) & 3; }
    uint32_t baseAddress() const { return words[1] & 0xFFFFF000; }
    uint32_t width() const { return (words[2] & 0x1FFF) + 1; }    // 2D
    uint32_t height() const { return ((words[2] >> 13) & 0x1FFF) + 1; }
    uint32_t swizzle() const { return (words[3] >> 1) & 0xFFF; }
    // Signed power of two applied to fetched texels (UE3 undoes its resolve's 2^-3 here).
    int32_t expAdjust() const { return int32_t(words[3] << 13) >> 26; }
    uint32_t magFilter() const { return (words[3] >> 19) & 3; }
    uint32_t minFilter() const { return (words[3] >> 21) & 3; }
    uint32_t mipFilter() const { return (words[3] >> 23) & 3; }
    uint32_t dimension() const { return (words[5] >> 9) & 3; }    // 0 1D, 1 2D, 2 3D, 3 cube
    // Small mips share one tile; a base level 16 texels or less on its short side sits inside it.
    bool packedMips() const { return (words[5] >> 11) & 1; }
};

class TextureCache {
public:
    ~TextureCache();
    struct Layout;  // a fetch's guest footprint (texture_cache.cpp)
    void initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    // Queues a fetch constant seen ahead of the command processor (texture lookahead):
    // worker threads untile, create and mip-map it, and view() takes the result when its
    // bytes still match. Command processor thread only. Unknown or cached fetches are ignored.
    void prepare(const TextureFetch& fetch);
    // Runs on the command processor thread when view() is about to upload a texture it
    // has no result for (null_gpu scans the commands ahead and calls prepare).
    void setMissHandler(std::function<void()> handler) { missHandler_ = std::move(handler); }
    // Returns a view for the fetch constant, or nullptr when unsupported.
    ID3D11ShaderResourceView* view(const TextureFetch& fetch);
    // instructionFilters: mag/min/mip from the fetch instruction (2 bits each, 3 = use the constant's).
    ID3D11SamplerState* sampler(const TextureFetch& fetch, uint32_t instructionFilters = 0x3F);
    // Drops cached uploads when a resolve overwrites guest memory.
    void invalidate(uint32_t physicalAddress);
    // Uploads are revalidated against guest memory at most once per frame.
    void beginFrame();
    // Counts uploads that drew with their own pipeline state (mip generation).
    uint64_t pipelineChanges() const { return pipelineChanges_; }

private:
    // Decoded upload: the texture, its view (with host mips when asked) and, when built on
    // a deferred context, the command list that fills its mips.
    struct Built {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;
        ID3D11CommandList* commands = nullptr;
        bool mipped = false;
        uint32_t hostWidth = 0, hostHeight = 0, faces = 1;
        double untile = 0, create = 0, mips = 0;
    };
    bool build(ID3D11DeviceContext* context, const TextureFetch& fetch, const Layout& layout, const uint8_t* guest,
               bool wantMips, uint32_t maxLevel, Built& out);
    ID3D11ShaderResourceView* withMips(ID3D11DeviceContext* context, ID3D11Texture2D* base,
                                       ID3D11ShaderResourceView* baseView, uint32_t levels);
    ID3D11VertexShader* expandVertex_ = nullptr;
    ID3D11PixelShader* expandPixel_ = nullptr;
    struct Entry {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;
        uint64_t hash = 0;
        uint64_t lastCheckFrame = 0;
        uint64_t sample = 0;  // sampled checksum at the last check
        int64_t lastFullCheckMs = 0;  // steady clock, for the volatile path's full hash
        // Validation by write watching; data rewritten in most frames (movies) goes
        // back to per-frame checksums.
        uint64_t lastWriteFrame = 0;
        uint32_t writes = 0;
        bool volatileData = false;
        PageStamp pages;
    };
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;
    std::map<Key, Entry> entries_;
    // Most binds repeat within a frame: a small direct-mapped cache in front of the
    // map (entries never move; invalidate clears it).
    struct Recent {
        Key key{};
        Entry* entry = nullptr;
    };
    static constexpr uint32_t kRecentSlots = 4096;  // power of two
    Recent recent_[kRecentSlots];
    // Uploads by content: the title re-creates the same texture data at other or the
    // same addresses (streaming and texture pool moves; ~90% of uploads in Stage 00).
    // A match shares the earlier D3D objects instead of untiling, creating and
    // mip-mapping again. The key is two independent 64-bit hashes of the guest bytes
    // plus every fetch field the decoded result depends on. Least recently used
    // results are dropped past kContentBudget (estimated host bytes); entries that
    // use them keep their own references.
    struct ContentKey {
        uint64_t hash, hash2;
        uint32_t format, width, height, layout, mips;
        bool operator==(const ContentKey&) const = default;
    };
    struct ContentKeyHash {
        size_t operator()(const ContentKey& k) const { return size_t(k.hash ^ (k.hash2 * 31) ^ k.layout); }
    };
    struct Content {
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;
        uint64_t bytes = 0;
        uint64_t lastUse = 0;
    };
    static constexpr uint64_t kContentBudget = 512ull << 20;
    std::unordered_map<ContentKey, Content, ContentKeyHash> content_;
    uint64_t contentBytes_ = 0;
    void trimContent();
    std::map<uint32_t, ID3D11SamplerState*> samplers_;
    // Texture lookahead jobs, by entry key and mip levels. Workers touch only the job map,
    // the device and their own deferred contexts.
    using JobKey = std::pair<Key, uint32_t>;
    struct Job {
        enum State { Queued, Running, Done } state = Queued;
        TextureFetch fetch;
        ContentKey content{};
        Built built;
        bool ok = false;
        uint64_t frame = 0;
    };
    std::mutex jobMutex_;
    std::condition_variable jobReady_, jobDone_;
    std::map<JobKey, Job> jobs_;
    std::deque<JobKey> queue_;
    std::vector<std::thread> workers_;
    bool stopping_ = false;
    std::function<void()> missHandler_;
    uint64_t lastMissFrame_ = 0;
    void worker(ID3D11DeviceContext* deferred);
    bool takePrepared(const JobKey& key, const ContentKey& content, Built& out);
    void dropOldJobs();
    uint64_t frame_ = 1;
    uint64_t pipelineChanges_ = 0;
};

}  // namespace lc::gpu
