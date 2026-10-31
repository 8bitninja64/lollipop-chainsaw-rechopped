#pragma once

#include <cstdint>

namespace lc::gpu {

// Read/write callbacks use CPU (big-endian) word access, with byte offsets into
// the 32-byte Xenos sample-count record. D3D's completion sentinel uses CPU byte
// order; the GPU's actual count fields use little-endian byte order.
template<class ReadWord, class WriteWord>
bool completeSampleCountEvent(ReadWord read, WriteWord write) {
    constexpr uint32_t sentinel = 0xFFFFFEED;
    const bool end = (read(16) == sentinel && read(20) == sentinel) ||
                     (read(8) == sentinel && read(12) == sentinel);
    for (uint32_t offset = 0; offset < 32; offset += 4) write(offset, 0);
    if (end) {
        // Preserve the runtime's existing conservative query approximation.
        // Real rasterizer sample counting is a separate renderer task.
        constexpr uint32_t passedLE = 0xE8030000; // 1000 in little-endian memory
        write(0, passedLE);
        write(16, passedLE);
    }
    return end;
}

} // namespace lc::gpu
