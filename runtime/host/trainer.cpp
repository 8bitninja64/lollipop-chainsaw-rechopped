#include "host/trainer.h"
#include "host/overlay.h"
#include "kernel/kernel.h"
#include <mutex>

namespace lc::trainer {
namespace {
std::mutex mutex;
Status last;
ULONGLONG updated = 0;
uint32_t lastPawn = 0, lastNumber = 0, pending = 0, targetPawn = 0, targetNumber = 0;
}
Status status() {
    std::lock_guard lock(mutex);
    auto result = last;
    result.ready = result.ready && (host::overlay::isOpen() || GetTickCount64() - updated < 2000);
    return result;
}
void disable() {
    health = false;
    special = false;
    std::lock_guard lock(mutex);
    pending = 0;
}
void request(uint32_t actions) {
    std::lock_guard lock(mutex);
    if (!last.ready || (!host::overlay::isOpen() && GetTickCount64() - updated >= 2000)) return;
    pending |= actions;
    targetPawn = lastPawn;
    targetNumber = lastNumber;
}
void tick(uint32_t pawn) {
    // Offsets independently read from this title's reflected UProperties.
    // Caller validates the local controller, reciprocal possession and pawn class.
    uint32_t region = 0, size = 0;
    if (!memory->query(pawn, region, size) || uint64_t(pawn) + 0x1FF8 > uint64_t(region) + size) return;
    int hp = int(load32(pawn + 0x2EC));
    const int maxHp = int(load32(pawn + 0x1184)); // Juliet's upgraded maximum
    int meter = int(load32(pawn + 0x1FF0));
    const int maxMeter = int(load32(pawn + 0x1FF4));
    // Never resurrect a dead pawn or write an uninitialized pawn's resource values.
    const bool ready = hp > 0 && maxHp > 0 && maxHp <= 100000 && maxMeter > 0 && maxMeter <= 100000;
    uint32_t actions = 0;
    const uint32_t number = load32(pawn + 0x30);
    {
        std::lock_guard lock(mutex);
        // A refill requested for the previous life must not spill into a respawn.
        if (targetPawn == pawn && targetNumber == number) actions = pending;
        pending = 0;
    }
    if (ready) {
        if (health.load() || (actions & Heal)) {
            hp = maxHp;
            store32(pawn + 0x2EC, uint32_t(hp));
        }
        if (special.load() || (actions & Special)) {
            meter = maxMeter;
            store32(pawn + 0x1FF0, uint32_t(meter));
        }
        if (actions) logf("[trainer] applied=%u pawn=%08X health=%d/%d special=%d/%d", actions, pawn, hp, maxHp, meter, maxMeter);
    }
    std::lock_guard lock(mutex);
    last = {hp, maxHp, meter, maxMeter, ready};
    lastPawn = pawn;
    lastNumber = number;
    updated = GetTickCount64();
}
}
