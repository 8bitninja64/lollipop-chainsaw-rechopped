// Pixel shader extraction from packages (runtime/gpu/disc_shaders.cpp) on a synthetic
// package: compressed chunk -> SeekFreeShaderCache code group -> shader containers.
// Both compression layers use LZX uncompressed blocks, which libmspack decodes like
// any other block.
// Build: clang-cl /nologo /std:c++20 /EHsc /Iruntime /I<libmspack>/mspack tests/disc_shaders.cpp
//   runtime/gpu/disc_shaders.cpp <libmspack>/mspack/lzxd.c <libmspack>/mspack/system.c
#include "../runtime/gpu/disc_shaders.h"
#include <cstdarg>
#include <cstdio>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d\n", __LINE__); return __LINE__; } } while (0)
using Bytes = std::vector<uint8_t>;

static void put32(Bytes& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(v >> shift));
}

// One LZX uncompressed block holding `data`, wrapped in a single XMemCompress frame.
static Bytes xmemStored(const Bytes& data) {
    // Bits, most significant first in little-endian 16-bit words: E8 translation 0,
    // block type 3, block length (24 bits), then padding to the next word.
    uint64_t bits = 0;
    int count = 0;
    auto push = [&](uint32_t value, int width) { bits = bits << width | value; count += width; };
    push(0, 1);
    push(3, 3);
    push(uint32_t(data.size()) >> 8, 16);
    push(uint32_t(data.size()) & 0xFF, 8);
    push(0, 32 - count);
    Bytes lzx;
    for (int word = 1; word >= 0; --word) {
        const uint16_t w = uint16_t(bits >> (word * 16));
        lzx.push_back(uint8_t(w));
        lzx.push_back(uint8_t(w >> 8));
    }
    for (int r = 0; r < 3; ++r) { lzx.push_back(1); lzx.push_back(0); lzx.push_back(0); lzx.push_back(0); }  // R0-R2
    lzx.insert(lzx.end(), data.begin(), data.end());
    if (lzx.size() & 1) lzx.push_back(0);
    Bytes frame{0xFF, uint8_t(data.size() >> 8), uint8_t(data.size()), uint8_t(lzx.size() >> 8), uint8_t(lzx.size())};
    frame.insert(frame.end(), lzx.begin(), lzx.end());
    return frame;
}

// A container whose info block (word 6) points at (code offset, code size).
static Bytes container(uint32_t magic, const std::vector<uint32_t>& code) {
    const uint32_t virtualSize = 0x24, codeOffset = 8, physicalSize = codeOffset + uint32_t(code.size() * 4) + 4;
    Bytes out;
    put32(out, magic);
    put32(out, virtualSize);
    put32(out, physicalSize);
    for (int i = 3; i < 6; ++i) put32(out, 0);
    put32(out, 0x1C);  // info at 0x1C
    put32(out, codeOffset);
    put32(out, uint32_t(code.size() * 4));
    put32(out, 0xAAAAAAAA);
    put32(out, 0xBBBBBBBB);  // physical part: 8 bytes before the code
    for (uint32_t w : code) put32(out, w);
    put32(out, 0xCCCCCCCC);
    return out;
}

int main() {
    const std::vector<uint32_t> pixel{0x10082001, 0x1F1FF688, 0xC80F8000, 0x00000000}, pixel2{0x12345678, 0x9ABCDEF0};
    const std::vector<uint32_t> vertex{0x00000001, 0x00000002};

    // The global shader cache is not compressed.
    Bytes global{'G', 'S', 'M', 'B', 0, 0, 0, 1};
    for (const Bytes& c : {container(0x102A1100, pixel), container(0x102A1101, vertex)}) global.insert(global.end(), c.begin(), c.end());
    auto found = lc::gpu::extractPixelShaders(global);
    CHECK(found.size() == 1 && found[0] == pixel);

    // Package: summary stand-in, then a chunk whose content holds a code group.
    Bytes code;
    for (const Bytes& c : {container(0x102A1100, pixel), container(0x102A1101, vertex), container(0x102A1100, pixel2)})
        code.insert(code.end(), c.begin(), c.end());
    const Bytes group = xmemStored(code);
    Bytes content{0x00, 0x00, 0x00, 0x05, 'N', 'o', 'n', 'e', 0};
    put32(content, uint32_t(code.size()));
    put32(content, uint32_t(group.size() + 4));  // padding after the frames is allowed
    content.insert(content.end(), group.begin(), group.end());
    for (int i = 0; i < 4; ++i) content.push_back(0);
    content.insert(content.end(), {1, 2, 3, 4, 5, 6, 7});
    const Bytes block = xmemStored(content);
    Bytes package;
    put32(package, 0x9E2A83C1);
    put32(package, 0x0008032D);  // a summary: its "block size" is no chunk's
    put32(package, 0x30);
    put32(package, 0x9E2A83C1);
    put32(package, 0x20000);
    put32(package, uint32_t(block.size()));
    put32(package, uint32_t(content.size()));
    put32(package, uint32_t(block.size()));
    put32(package, uint32_t(content.size()));
    package.insert(package.end(), block.begin(), block.end());
    found = lc::gpu::extractPixelShaders(package);
    CHECK(found.size() == 2);
    CHECK(found[0] == pixel && found[1] == pixel2);

    // Damaged data finds nothing and does not crash.
    Bytes broken = package;
    broken.resize(broken.size() - 40);
    CHECK(lc::gpu::extractPixelShaders(broken).empty());
    std::printf("disc_shaders: PASS\n");
    return 0;
}
