#pragma once
// LollipopChainsaw --prepare-shaders (prepare_shaders.cpp).

namespace lc {

// Compiles the pixel shaders of the game's packages into the shader cache, showing progress on
// the console; 0 on success. The source must be set (gpu/shader_prepare.h setSource).
int prepareShaders();

}  // namespace lc
