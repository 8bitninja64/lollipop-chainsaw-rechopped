// LollipopChainsaw --prepare-shaders: the shader preparation job (gpu/shader_prepare.h)
// in the foreground, with progress on the console.
#include "prepare_shaders.h"

#include "gpu/shader_prepare.h"

#include <chrono>
#include <cstdio>
#include <thread>

namespace lc {

int prepareShaders() {
    namespace prep = gpu::shader_prepare;
    if (!prep::start(false)) {
        std::printf("No game packages to read.\n");
        return 1;
    }
    std::printf("Preparing shaders: reading the game's packages...\n");
    int last = -1;
    for (;;) {
        const auto p = prep::progress();
        if (p.state != prep::State::Reading && p.state != prep::State::Compiling) break;
        const int percent = p.state == prep::State::Reading
                                ? int(p.packagesRead * 100 / (p.packages ? p.packages : 1))
                                : 100 + int(p.done * 100 / (p.shaders ? p.shaders : 1));
        if (percent != last) {
            last = percent;
            if (p.state == prep::State::Reading)
                std::printf("\r  packages %zu/%zu, %zu pixel shaders found", p.packagesRead, p.packages, p.shaders);
            else
                std::printf("\r  compiling %3d%%  %zu/%zu          ", percent - 100, p.done, p.shaders);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    prep::wait();
    const auto p = prep::progress();
    std::printf("\nDone in %.0f s: %zu compiled, %zu were already cached, %zu failed.\n", p.seconds, p.compiled,
                p.cached, p.failed);
    return p.state == prep::State::Done ? 0 : 1;
}

}  // namespace lc
