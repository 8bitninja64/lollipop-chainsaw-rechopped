#pragma once
// Vertex shader templates.
//
// The disc's vertex shaders are templates: their vertex fetches have no stride, offset or
// format. The game's D3D fills those in from the mesh's vertex declaration when it binds
// a shader, sorts the fetches of each clause by offset, renumbers the interpolator exports
// to the paired pixel shader's inputs and blanks the exports that pixel shader does not
// read. Every combination is a new program, compiled at first use.
//
// A template translated with TranslateOptions::vertexTemplate reads those fields from a
// constant buffer, so its compiled code (prepared ahead of play from the disc, like the
// pixel shaders) serves every patched copy until the copy's own code is compiled.
#include "ucode.h"
#include <cstdint>
#include <vector>

namespace lc::xenos {

// The contents of cbuffer b3 for a template (TranslateOptions::vertexTemplate).
struct TemplateConstants {
    uint32_t fetch[32][4]{};    // binding, stride (dwords), offset (dwords), control (see translator.cpp)
    uint32_t layout[32][4]{};   // per component: dword, shift, width, kind (see translator.cpp)
    uint32_t outputMap[16]{};   // interpolator -> template export register (16: zero)
};

// Equal for a template and every copy the game derives from it (a hash of what the
// patching leaves alone).
uint64_t templateKey(const std::vector<uint32_t>& words);

// Fills constants for running `templ`'s template code in place of `patched`; false when
// `patched` is not derived from `templ` the known ways. fetchConstants: the vertex fetch
// constants of `patched`'s own translation in binding order (ShaderInfo::vertexFetchConstants).
bool deriveTemplateConstants(const std::vector<uint32_t>& templ, const std::vector<uint32_t>& patched,
                             const std::vector<uint32_t>& fetchConstants, TemplateConstants& constants);

}  // namespace lc::xenos
