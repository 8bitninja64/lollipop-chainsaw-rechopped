// untileBlocks against the straightforward reference (copy, swap, per-block untile)
// for every block size and endian mode, tiled and linear, with truncated guest data and
// packed-mip start offsets; plus packedBaseOffset against Xenia's rule.
#include "../runtime/gpu/d3d11/texture_cache.cpp"
#include <cstdarg>
#include <random>
namespace lc {
bool traceEnabled(const char*) { return false; }
void logf(const char* fmt, ...) { va_list args; va_start(args,fmt); vprintf(fmt,args); puts(""); va_end(args); }
GuestThread* currentThread() { return nullptr; }
std::string guestBacktrace(const PPCContext&, int) { return {}; }
namespace host { const Settings& settings() { static Settings value; return value; } }
}
using namespace lc::gpu;
static std::vector<uint8_t> reference(const std::vector<uint8_t>& guest, size_t guestSize, uint32_t faces, size_t faceStride,
                                      uint32_t wide, uint32_t high, uint32_t pitch, uint32_t bpb, bool tiled, uint32_t endian,
                                      uint32_t ox, uint32_t oy) {
    std::vector<uint8_t> raw(guest.begin(), guest.begin() + guestSize);
    swapEndian(raw.data(), raw.size(), endian);
    const size_t faceBytes = size_t(wide) * high * bpb;
    std::vector<uint8_t> blocks(faceBytes * faces);
    const uint32_t logBpp = log2Bytes(bpb);
    for (uint32_t face = 0; face < faces; ++face)
        for (uint32_t y = 0; y < high; ++y)
            for (uint32_t x = 0; x < wide; ++x) {
                const size_t source = face * faceStride + (tiled ? size_t(tiledOffset(x + ox, y + oy, pitch, logBpp)) * bpb
                                                                 : (size_t(y + oy) * pitch + x + ox) * bpb);
                if (source + bpb > raw.size()) continue;
                std::memcpy(&blocks[face * faceBytes + (size_t(y) * wide + x) * bpb], &raw[source], bpb);
            }
    return blocks;
}
int main() {
    struct { uint32_t width, height, x, y; } packed[] = {
        {256, 16, 0, 16}, {16, 256, 16, 0}, {16, 16, 16, 0}, {8, 4, 0, 16}, {32, 32, 0, 0}, {1024, 17, 0, 0}, {4, 64, 16, 0}};
    for (const auto& c : packed) {
        uint32_t x = 99, y = 99;
        packedBaseOffset(c.width, c.height, x, y);
        if (x != c.x || y != c.y) {
            printf("FAIL packedBaseOffset %ux%u -> %u,%u (expected %u,%u)\n", c.width, c.height, x, y, c.x, c.y);
            return 1;
        }
    }
    std::mt19937 random(7);
    unsigned cases = 0;
    for (uint32_t bpb : {1u, 2u, 4u, 8u, 16u})
    for (uint32_t endian = 0; endian < 4; ++endian)
    for (bool tiled : {false, true})
    for (uint32_t faces : {1u, 6u})
    for (uint32_t wide : {1u, 7u, 32u, 70u})
    for (uint32_t high : {1u, 5u, 33u})
    for (uint32_t shift : {0u, 1u, 2u}) {
        const uint32_t ox = shift == 1 ? 16 : 0, oy = shift == 2 ? 16 : 0;
        const uint32_t pitch = tiled ? (wide + ox + 31) & ~31u : wide + ox + (random() & 3);
        const uint32_t paddedHigh = (high + 31) & ~31u;
        const uint32_t paddedTall = (high + oy + 31) & ~31u;
        const size_t extent = tiled ? size_t((pitch + 31) & ~31u) * (std::max)(paddedHigh, paddedTall) * bpb
                                    : (size_t(pitch) * (high + oy) + ox) * bpb;
        const size_t faceStride = faces > 1 ? (extent + 4095) & ~size_t(4095) : 0;
        size_t size = faceStride * (faces - 1) + extent;
        if (random() & 1) size -= (std::min)(size - 1, size_t(random() % 97));  // truncated
        std::vector<uint8_t> guest(size);
        for (auto& b : guest) b = uint8_t(random());
        const auto expected = reference(guest, size, faces, faceStride, wide, high, pitch, bpb, tiled, endian, ox, oy);
        const auto actual = untileBlocks(guest.data(), size, faces, faceStride, wide, high, pitch, bpb, tiled, endian, ox, oy);
        if (actual != expected) {
            printf("FAIL bpb %u endian %u tiled %d faces %u %ux%u offset %u,%u size %zu\n", bpb, endian, tiled, faces, wide,
                   high, ox, oy, size);
            return 1;
        }
        ++cases;
    }
    printf("texture_untile: PASS (%u cases)\n", cases);
    return 0;
}
