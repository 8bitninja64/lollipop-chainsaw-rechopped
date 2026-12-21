#pragma once
// Emits Shader Model 5.0 bytecode (a DXBC container) straight from Xenos microcode, without
// FXC: the same program and bindings as translate()'s HLSL, in well under a millisecond
// instead of FXC's 10-600 ms. The renderer uses it for a shader's first use and replaces it
// with FXC's optimized compile of the HLSL later (xenos_backend.cpp, BuildMode::Quick).
#include "translator.h"
#include <cstdint>
#include <string>
#include <vector>

namespace lc::xenos {

struct DxbcShader {
    std::vector<uint32_t> code;  // the container; empty when the program is not supported
    std::string error;           // why not (the caller falls back to FXC)
    const char* shape = "";      // control flow: "linear", "forward" or "state machine"
};

// translated: translate(program, options) of the same program. Its info (texture and
// vertex bindings, color targets, depth) defines the layout the emitted code follows.
DxbcShader emitDxbc(const Program& program, const TranslatedShader& translated, const TranslateOptions& options = {});

// The DXBC checksum (a modified MD5 over bytes 20.. of the container), written at bytes 4-19.
void writeDxbcChecksum(std::vector<uint32_t>& container);

// A copy of a DXBC container with `nops` nop instructions before its final ret (same
// behaviour, new bytes): measurements of the display driver's cold compile (LOLLIPOP_DRIVER_NONCE).
std::vector<uint32_t> withNops(const void* container, size_t bytes, uint32_t nops);

}  // namespace lc::xenos
