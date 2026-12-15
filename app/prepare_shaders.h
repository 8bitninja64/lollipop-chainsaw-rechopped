#pragma once
// LollipopChainsaw --prepare-shaders (prepare_shaders.cpp).

namespace lc {

struct GameSource;

// Compiles the pixel shaders of the game's packages into the shader cache; 0 on success.
int prepareShaders(const GameSource& game);

}  // namespace lc
