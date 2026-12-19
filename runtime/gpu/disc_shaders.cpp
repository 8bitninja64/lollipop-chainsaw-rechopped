// Pixel shader microcode in the game's packages (see disc_shaders.h).
//
// Package layout (UE3 Xbox 360, file version 813): the summary is stored as is, the
// rest in compressed chunks. A chunk is a header (tag 0x9E2A83C1, block size 0x20000,
// compressed and uncompressed size), one (compressed, uncompressed) size pair per
// block, then the blocks. Each block, and each group of shader code inside the
// package's SeekFreeShaderCache (preceded by its uncompressed and compressed sizes),
// is an XMemCompress stream: frames of a big-endian u16 compressed size, optionally
// preceded by 0xFF and a u16 uncompressed size (otherwise 32 KiB), holding one LZX
// stream with a 128 KiB window.
//
// A shader container starts with 0x102A1100 (pixel) or 0x102A1101 (vertex), its
// virtual and physical part sizes; header word 6 points to a (microcode offset,
// microcode size) pair, the offset counted from the physical part. That microcode
// is exactly what the game later loads with IM_LOAD.
#include "gpu/disc_shaders.h"

#include <algorithm>
#include <cstring>


extern "C" {
#include <mspack.h>
#include <lzx.h>
}


namespace lc::gpu {
namespace {


uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t be16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }

struct MemoryFile {
    const uint8_t* read = nullptr;
    uint8_t* write = nullptr;
    size_t size = 0, offset = 0;
};
int memoryRead(mspack_file* file, void* buffer, int bytes) {
    auto* f = reinterpret_cast<MemoryFile*>(file);
    const size_t count = (std::min)(size_t(bytes), f->size - f->offset);
    std::memcpy(buffer, f->read + f->offset, count);
    f->offset += count;
    return int(count);
}
int memoryWrite(mspack_file* file, void* buffer, int bytes) {
    auto* f = reinterpret_cast<MemoryFile*>(file);
    const size_t count = (std::min)(size_t(bytes), f->size - f->offset);
    std::memcpy(f->write + f->offset, buffer, count);
    f->offset += count;
    return int(count);
}
void* memoryAlloc(mspack_system*, size_t bytes) { return std::calloc(bytes, 1); }
void memoryFree(void* pointer) { std::free(pointer); }
void memoryCopy(void* source, void* target, size_t bytes) { std::memcpy(target, source, bytes); }

// Walks the frames of an XMemCompress stream of `size` bytes. Returns the bytes the
// frames use and their total uncompressed size; 0 if the frames are malformed.
size_t walkFrames(const uint8_t* data, size_t size, size_t& uncompressed) {
    size_t at = 0;
    uncompressed = 0;
    while (at + 2 <= size) {
        size_t frameOut = 32768;
        if (data[at] == 0xFF) {
            if (at + 5 > size) return 0;
            frameOut = be16(data + at + 1);
            at += 3;
        }
        const size_t frameIn = be16(data + at);
        if (frameIn == 0) break;
        if (frameIn > 32768 + 6144 || at + 2 + frameIn > size) return 0;
        at += 2 + frameIn;
        uncompressed += frameOut;
    }
    return at;
}

// Decompresses an XMemCompress stream into exactly output.size() bytes.
bool xmemDecompress(const uint8_t* data, size_t size, std::vector<uint8_t>& output) {
    std::vector<uint8_t> lzxData;
    lzxData.reserve(size);
    for (size_t at = 0; at + 2 <= size;) {
        if (data[at] == 0xFF) {
            if (at + 5 > size) return false;
            at += 3;
        }
        const size_t frameIn = be16(data + at);
        if (frameIn == 0) break;
        if (at + 2 + frameIn > size) return false;
        lzxData.insert(lzxData.end(), data + at + 2, data + at + 2 + frameIn);
        at += 2 + frameIn;
    }
    mspack_system system{};
    system.read = memoryRead;
    system.write = memoryWrite;
    system.alloc = memoryAlloc;
    system.free = memoryFree;
    system.copy = memoryCopy;
    MemoryFile in{lzxData.data(), nullptr, lzxData.size(), 0};
    MemoryFile out{nullptr, output.data(), output.size(), 0};
    lzxd_stream* stream = lzxd_init(&system, reinterpret_cast<mspack_file*>(&in), reinterpret_cast<mspack_file*>(&out),
                                    17, 0, 256 * 1024, off_t(output.size()), 0);
    if (!stream) return false;
    const int result = lzxd_decompress(stream, off_t(output.size()));
    lzxd_free(stream);
    return result == MSPACK_ERR_OK && out.offset == output.size();
}

// The compressed chunks of a package, decompressed and concatenated.
std::vector<uint8_t> decompressPackage(const std::vector<uint8_t>& file) {
    std::vector<uint8_t> out;
    const size_t size = file.size();
    for (size_t at = 0; at + 16 <= size; ++at) {
        if (be32(&file[at]) != 0x9E2A83C1) continue;
        const uint32_t blockSize = be32(&file[at + 4]), packed = be32(&file[at + 8]), unpacked = be32(&file[at + 12]);
        if (blockSize != 0x20000 || unpacked == 0 || packed > size) continue;
        const size_t blocks = (size_t(unpacked) + blockSize - 1) / blockSize, table = at + 16, data = table + blocks * 8;
        if (data > size) continue;
        uint64_t packedSum = 0, unpackedSum = 0;
        for (size_t b = 0; b < blocks; ++b) {
            packedSum += be32(&file[table + b * 8]);
            unpackedSum += be32(&file[table + b * 8 + 4]);
        }
        if (packedSum != packed || unpackedSum != unpacked || data + packed > size) continue;
        size_t source = data;
        for (size_t b = 0; b < blocks; ++b) {
            const uint32_t blockIn = be32(&file[table + b * 8]), blockOut = be32(&file[table + b * 8 + 4]);
            std::vector<uint8_t> block(blockOut);
            if (xmemDecompress(&file[source], blockIn, block)) out.insert(out.end(), block.begin(), block.end());
            source += blockIn;
        }
        at = source - 1;
    }
    return out;
}

void scanContainers(const uint8_t* data, size_t size, std::vector<std::vector<uint32_t>>& programs, uint32_t magic) {
    for (size_t at = 0; at + 0x1C <= size; ++at) {
        if (be32(data + at) != magic) continue;
        const uint32_t virtualSize = be32(data + at + 4), physicalSize = be32(data + at + 8);
        const uint32_t info = be32(data + at + 0x18);
        if (virtualSize < 0x1C || virtualSize > 0x100000 || physicalSize > 0x100000 ||
            at + virtualSize + physicalSize > size || info + 8 > virtualSize)
            continue;
        const uint32_t codeOffset = be32(data + at + info), codeSize = be32(data + at + info + 4);
        if (codeSize == 0 || codeSize % 4 || codeOffset + codeSize > physicalSize) continue;
        const uint8_t* code = data + at + virtualSize + codeOffset;
        std::vector<uint32_t> words(codeSize / 4);
        for (size_t i = 0; i < words.size(); ++i) words[i] = be32(code + i * 4);
        programs.push_back(std::move(words));
        at += virtualSize + physicalSize - 1;
    }
}

}  // namespace

std::vector<uint8_t> unpackPackage(const std::vector<uint8_t>& file) {
    if (file.size() < 16 || be32(file.data()) != 0x9E2A83C1) return {};
    // Summary: tag, version, header size, folder string, flags, 3 x (count, offset), depends,
    // import/export guids (3), thumbnails, guid, generations, engine/cooker versions,
    // compression flags, chunks {uncompressed offset, size, compressed offset, size}.
    size_t at = 12;
    const int32_t folder = int32_t(be32(&file[at]));
    at += 4 + (folder >= 0 ? size_t(folder) : size_t(-folder) * 2);
    at += 4 + 24 + 4 + 12 + 4 + 16;
    if (at + 4 > file.size()) return {};
    at += 4 + 12 * size_t(be32(&file[at]));
    at += 8;
    if (at + 8 > file.size()) return {};
    const uint32_t compression = be32(&file[at]), chunks = be32(&file[at + 4]);
    at += 8;
    if (!compression || !chunks) return file;
    if (at + 16 * size_t(chunks) > file.size()) return {};
    size_t total = 0, first = SIZE_MAX;
    for (uint32_t c = 0; c < chunks; ++c) {
        const uint8_t* e = &file[at + 16 * c];
        total = (std::max)(total, size_t(be32(e)) + be32(e + 4));
        first = (std::min)(first, size_t(be32(e)));
    }
    if (first > file.size()) return {};
    std::vector<uint8_t> image(total);
    std::memcpy(image.data(), file.data(), first);
    for (uint32_t c = 0; c < chunks; ++c) {
        const uint8_t* e = &file[at + 16 * c];
        const size_t uoff = be32(e), usize = be32(e + 4), coff = be32(e + 8);
        if (coff + 16 > file.size() || be32(&file[coff]) != 0x9E2A83C1) return {};
        const uint32_t blockSize = be32(&file[coff + 4]), unpacked = be32(&file[coff + 12]);
        if (!blockSize || unpacked != usize) return {};
        const size_t blocks = (size_t(unpacked) + blockSize - 1) / blockSize, table = coff + 16;
        size_t source = table + blocks * 8, dest = uoff;
        if (source > file.size()) return {};
        for (size_t b = 0; b < blocks; ++b) {
            const uint32_t blockIn = be32(&file[table + b * 8]), blockOut = be32(&file[table + b * 8 + 4]);
            if (source + blockIn > file.size() || dest + blockOut > image.size()) return {};
            std::vector<uint8_t> block(blockOut);
            if (xmemDecompress(&file[source], blockIn, block)) std::memcpy(&image[dest], block.data(), blockOut);
            source += blockIn;
            dest += blockOut;
        }
    }
    return image;
}

std::vector<std::vector<uint32_t>> extractShaders(const std::vector<uint8_t>& file, bool vertex) {
    const uint32_t magic = vertex ? 0x102A1101 : 0x102A1100;
    std::vector<std::vector<uint32_t>> programs;
    if (file.size() >= 4 && be32(file.data()) == 0x9E2A83C1) {
        const std::vector<uint8_t> package = decompressPackage(file);
        // Shader code groups: u32 uncompressed size, u32 compressed size, then
        // XMemCompress frames that add up to the uncompressed size.
        const size_t size = package.size();
        for (size_t at = 0; at + 13 < size; ++at) {
            const uint32_t unpacked = be32(&package[at]), packed = be32(&package[at + 4]);
            if (unpacked < 16 || unpacked > (16u << 20) || packed < 8 || packed > unpacked + 1024 ||
                at + 8 + packed > size)
                continue;
            size_t frameOut = 0;
            const size_t used = walkFrames(&package[at + 8], packed, frameOut);
            if (used == 0 || frameOut != unpacked || used + 16 < packed) continue;
            std::vector<uint8_t> code(unpacked);
            if (!xmemDecompress(&package[at + 8], used, code)) continue;
            scanContainers(code.data(), code.size(), programs, magic);
            at += 7 + packed;
        }
    } else {
        scanContainers(file.data(), file.size(), programs, magic);  // GlobalShaderCache-Xbox360.bin
    }
    return programs;
}

std::vector<std::vector<uint32_t>> extractPixelShaders(const std::vector<uint8_t>& file) {
    return extractShaders(file, false);
}

}  // namespace lc::gpu
