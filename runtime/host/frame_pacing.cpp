#include "host/settings.h"
#include "host/aspect.h"
#include <cstring>
#include "guest/host.h"
#include "kernel/kernel.h"

using namespace lc;

// ASH_GameEngine's GetMaxTickRate virtual (vtable +0x12C). The original returns
// Engine.MaxSmoothedFrameRate (+0x4B8), 58 in this release. appUpdateTimeAndHandleMaxTickRate
// at 0x829BB458 sleeps to that rate before measuring the real elapsed delta.
// PC modes already pace the command processor via vsync / limitFrameRate().
// Remove this second limiter, keeping the game's time measurement and all ticks intact.
LC_OVERRIDE(8253A7C0) {
    // The engine's main (game) thread asks every tick (LOLLIPOP_TRACE=hostprof samples it).
    static const bool profiled = (startHostProfiler("guest-game-thread"), markGameThread(), true);
    (void)profiled;
    __imp__sub_8253A7C0(ctx, base);
    if (host::settings().frameRateLimit != 30 && ctx.f1.f64 > 0.0) {
        static bool reported = false;
        if (!reported) {
            logf("[pacing] replacing engine %.1f FPS limiter with native display pacing", ctx.f1.f64);
            reported = true;
        }
        ctx.f1.f64 = 0.0; // GetMaxTickRate's existing 'no engine sleep' result.
    }
}

// Ultrawide (Hor+): the guest renders 1280x720 and the backend stretches the host viewport
// by host::wideFactor(). CalcSceneView (sub_8261FEE0) builds the main view's projection with
// FPerspectiveMatrix (82623FB0, return 82620454) or its locked-FOV variant (826240B8, return
// 82620378); dividing M[0][0] (offset 0; M[2][0] is 0 here) by the factor widens the
// horizontal view before FSceneView derives the culling frustum from it. Other callers
// (scene captures, 82633A00) keep theirs.
namespace {
void widenProjection(PPCContext& ctx, uint8_t* base, uint32_t matrix) {
    const float factor = host::wideFactor();
    if (factor <= 1.0f) return;
    uint32_t bits = PPC_LOAD_U32(matrix);
    float value;
    std::memcpy(&value, &bits, 4);
    value /= factor;
    std::memcpy(&bits, &value, 4);
    PPC_STORE_U32(matrix, bits);
}
}  // namespace

LC_OVERRIDE(82623FB0) {
    const uint32_t matrix = ctx.r3.u32, caller = uint32_t(ctx.lr);
    __imp__sub_82623FB0(ctx, base);
    if (caller == 0x82620454) widenProjection(ctx, base, matrix);
}

LC_OVERRIDE(826240B8) {
    const uint32_t matrix = ctx.r3.u32, caller = uint32_t(ctx.lr);
    __imp__sub_826240B8(ctx, base);
    if (caller == 0x82620378) widenProjection(ctx, base, matrix);
}
