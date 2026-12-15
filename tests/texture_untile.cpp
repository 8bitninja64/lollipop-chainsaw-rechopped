// untileBlocks against the straightforward reference (copy, swap, per-block untile)
// for every block size and endian mode, tiled and linear, with truncated guest data.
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
                                      uint32_t wide, uint32_t high, uint32_t pitch, uint32_t bpb, bool tiled, uint32_t endian) {
    std::vector<uint8_t> raw(guest.begin(), guest.begin() + guestSize);
    swapEndian(raw.data(), raw.size(), endian);
    const size_t faceBytes = size_t(wide) * high * bpb;
    std::vector<uint8_t> blocks(faceBytes * faces);
    const uint32_t logBpp = log2Bytes(bpb);
    for (uint32_t face = 0; face < faces; ++face)
        for (uint32_t y = 0; y < high; ++y)
            for (uint32_t x = 0; x < wide; ++x) {
                const size_t source = face * faceStride + (tiled ? size_t(tiledOffset(x, y, pitch, logBpp)) * bpb
                                                                 : (size_t(y) * pitch + x) * bpb);
                if (source + bpb > raw.size()) continue;
                std::memcpy(&blocks[face * faceBytes + (size_t(y) * wide + x) * bpb], &raw[source], bpb);
            }
    return blocks;
}
int main() {
    std::mt19937 random(7);
    unsigned cases = 0;
    for (uint32_t bpb : {1u, 2u, 4u, 8u, 16u})
    for (uint32_t endian = 0; endian < 4; ++endian)
    for (bool tiled : {false, true})
    for (uint32_t faces : {1u, 6u})
    for (uint32_t wide : {1u, 7u, 32u, 70u})
    for (uint32_t high : {1u, 5u, 33u}) {
        const uint32_t pitch = tiled ? (wide + 31) & ~31u : wide + (random() & 3);
        const uint32_t paddedHigh = (high + 31) & ~31u;
        const size_t extent = tiled ? size_t((pitch + 31) & ~31u) * paddedHigh * bpb : size_t(pitch) * high * bpb;
        const size_t faceStride = faces > 1 ? (extent + 4095) & ~size_t(4095) : 0;
        size_t size = faceStride * (faces - 1) + extent;
        if (random() & 1) size -= (std::min)(size - 1, size_t(random() % 97));  // truncated
        std::vector<uint8_t> guest(size);
        for (auto& b : guest) b = uint8_t(random());
        const auto expected = reference(guest, size, faces, faceStride, wide, high, pitch, bpb, tiled, endian);
        const auto actual = untileBlocks(guest.data(), size, faces, faceStride, wide, high, pitch, bpb, tiled, endian);
        if (actual != expected) {
            printf("FAIL bpb %u endian %u tiled %d faces %u %ux%u size %zu\n", bpb, endian, tiled, faces, wide, high, size);
            return 1;
        }
        ++cases;
    }
    printf("texture_untile: PASS (%u cases)\n", cases);
    return 0;
}
