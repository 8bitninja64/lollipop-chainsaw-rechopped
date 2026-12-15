#pragma once
// Compiling the disc's pixel shaders ahead of play: `LollipopChainsaw --prepare-shaders`
// (in the foreground, all cores) or F1 > Graphics (in the background, at low priority,
// while the game keeps running). One job at a time; shaders already in the cache are
// skipped, so a cancelled job resumes where it stopped.
#include <cstddef>
#include <filesystem>
#include <memory>

namespace lc {
class DiscImage;
}

namespace lc::gpu::shader_prepare {

// Where the game's packages are: a disc image, or an extracted disc folder.
void setSource(std::shared_ptr<DiscImage> disc, const std::filesystem::path& folder);

enum class State { Idle, Reading, Compiling, Done, Cancelled, Failed };
struct Progress {
    State state = State::Idle;
    size_t packages = 0, packagesRead = 0;  // reading the packages
    size_t shaders = 0, done = 0;           // compiling (done includes cached and failed)
    size_t compiled = 0, cached = 0, failed = 0;
    double seconds = 0;
};

// Starts the job on its own thread; false if one is running or there is no source.
// background: below-normal priority on all cores but two.
bool start(bool background);
void cancel();
Progress progress();
// Waits for the job to finish (the command line).
void wait();

}  // namespace lc::gpu::shader_prepare
