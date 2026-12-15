#include "host/settings.h"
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
    static const bool profiled = (startHostProfiler("guest-game-thread"), true);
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
