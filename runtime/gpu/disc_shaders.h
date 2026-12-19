#pragma once
// Pixel shaders from the game's own packages, for compiling them ahead of play
// (LollipopChainsaw --prepare-shaders).
//
// Every cooked package (.xxx) carries the shaders of its materials in a
// SeekFreeShaderCache: groups of Xbox 360 shader containers, XMemCompress (LZX)
// compressed. Vertex shaders are skipped: the game's D3D patches their vertex fetch
// instructions when they are bound, so their final microcode is not on the disc.
#include <cstdint>
#include <vector>

namespace lc::gpu {

// The pixel shader microcode (host-order words) of every shader container in a
// package or in GlobalShaderCache-Xbox360.bin.
std::vector<std::vector<uint32_t>> extractPixelShaders(const std::vector<uint8_t>& file);
// The same for vertex shaders, as stored (before the game patches their vertex fetches).
std::vector<std::vector<uint32_t>> extractShaders(const std::vector<uint8_t>& file, bool vertex);
// A cooked package as one uncompressed image: the summary as stored, each compressed chunk
// decompressed at its uncompressed offset (blocks that fail to decompress stay zero). An
// uncompressed package is returned as is; empty if the file is not a package.
std::vector<uint8_t> unpackPackage(const std::vector<uint8_t>& file);

}  // namespace lc::gpu
