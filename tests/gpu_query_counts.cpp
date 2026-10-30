// Standalone regression: clang-cl /std:c++20 /EHsc tests/gpu_query_counts.cpp
#include "../runtime/gpu/query_counts.h"
#include <array>
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (false)
#include <cstdint>

int main() {
    std::array<uint8_t, 32> bytes{};
    auto readBE = [&](uint32_t o) {
        return uint32_t(bytes[o]) << 24 | uint32_t(bytes[o+1]) << 16 |
               uint32_t(bytes[o+2]) << 8 | bytes[o+3];
    };
    auto writeBE = [&](uint32_t o, uint32_t v) {
        for (unsigned i = 0; i != 4; ++i) bytes[o+i] = uint8_t(v >> (24-i*8));
    };
    auto readLE = [&](uint32_t o) {
        return uint32_t(bytes[o]) | uint32_t(bytes[o+1]) << 8 |
               uint32_t(bytes[o+2]) << 16 | uint32_t(bytes[o+3]) << 24;
    };
    // Begin query must produce a zero baseline, including stale records.
    bytes.fill(0xCD);
    CHECK(!lc::gpu::completeSampleCountEvent(readBE, writeBE));
    for (auto b : bytes) CHECK(b == 0);
    // Literal bytes written by PPC stw -275, also used by CP MEM_WRITE 8in32.
    for (unsigned o : {16u, 20u}) {
        bytes[o] = 0xFF; bytes[o+1] = 0xFF; bytes[o+2] = 0xFE; bytes[o+3] = 0xED;
    }
    CHECK(lc::gpu::completeSampleCountEvent(readBE, writeBE));
    // Guest GetData sums LE ZPass A/B and subtracts the begin record.
    CHECK(readLE(16) + readLE(20) == 1000);
    CHECK(readLE(0) == 1000);
    CHECK(readLE(8) == 0 && readLE(12) == 0 && readLE(24) == 0 && readLE(28) == 0);
    CHECK(!lc::gpu::completeSampleCountEvent(readBE, writeBE));
    // One sentinel is not a completed pair.
    writeBE(16, 0xFFFFFEED);
    CHECK(!lc::gpu::completeSampleCountEvent(readBE, writeBE));
    // Retain compatibility with the older ZFail sentinel locations.
    writeBE(8, 0xFFFFFEED); writeBE(12, 0xFFFFFEED);
    CHECK(lc::gpu::completeSampleCountEvent(readBE, writeBE));
    CHECK(readLE(16) + readLE(20) == 1000);
}
