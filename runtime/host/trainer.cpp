#include "host/trainer.h"
#include "host/overlay.h"
#include "kernel/kernel.h"
#include <mutex>
#include <algorithm>
#include <cstring>
#include <string>

namespace lc::trainer {
namespace {
std::mutex mutex;
Status last;
ULONGLONG updated = 0;
uint32_t lastPawn = 0, lastNumber = 0, pending = 0, targetPawn = 0, targetNumber = 0;
bool readable(uint32_t address, uint32_t bytes) {
    uint32_t region = 0, size = 0;
    return address && memory->query(address, region, size) && uint64_t(address) + bytes <= uint64_t(region) + size;
}
std::string entryName(uint32_t entry) {
    uint32_t region = 0, size = 0;
    if (!entry || !memory->query(entry, region, size)) return {};
    const uint64_t end = uint64_t(region) + size;
    if (uint64_t(entry) + 8 >= end) return {};
    // FName entries are variable-length arena allocations. A short name near
    // an arena boundary need not have 64 readable bytes after its header.
    const size_t available = size_t((std::min)(uint64_t(64), end - entry - 8));
    const char* text = reinterpret_cast<const char*>(memory->host(entry + 8));
    const size_t length = strnlen(text, available);
    return length < available ? std::string(text, length) : std::string();
}
std::string name(uint32_t object) {
    if (!readable(object, 0x38)) return {};
    const uint32_t index = load32(object + 0x2C), count = load32(0x8336720C);
    if (index >= count || index >= 1000000) return {};
    const uint32_t names = load32(0x83367208);
    if (!readable(names, (index + 1) * 4)) return {};
    return entryName(load32(names + index * 4));
}
bool isA(uint32_t object, const char* type) {
    if (!readable(object, 0x38)) return false;
    for (uint32_t cls = load32(object + 0x34), depth = 0; readable(cls, 0x48) && depth < 32;
         cls = load32(cls + 0x40), ++depth)
        if (name(cls) == type) return true;
    return false;
}
uint32_t function(uint32_t object, const char* method) {
    if (!readable(object, 0x38)) return 0;
    for (uint32_t cls = load32(object + 0x34), depth = 0; readable(cls, 0x48) && depth < 32;
         cls = load32(cls + 0x40), ++depth) {
        uint32_t field = load32(cls + 0x44);
        for (unsigned i = 0; readable(field, 0x40) && i < 4096; ++i, field = load32(field + 0x3C))
            if (name(field) == method && isA(field, "Function")) return field;
    }
    return 0;
}
bool invoke(uint32_t object, const char* method, int value = 0, bool argument = false) {
    const uint32_t fn = function(object, method);
    if (!readable(fn, 0x98) || (load32(fn + 0x88) & 0xFFFF) != (argument ? 4u : 0u)) {
        logf("[trainer] unavailable method %s object=%08X", method, object);
        return false;
    }
    thread_local uint32_t params = 0;
    if (!params) params = memory->allocateKernel(256, 16);
    if (!params) return false;
    std::memset(memory->host(params), 0, 256);
    store32(params, uint32_t(value));
    callGuest(0x8227DC30, {object, fn, params, 0});
    logf("[trainer] invoked %s object=%08X value=%d", method, object, value);
    return true;
}
uint32_t nameIndex(const char* text) {
    const uint32_t count = load32(0x8336720C), names = load32(0x83367208);
    for (uint32_t i = 0; i < count && i < 1000000; ++i) {
        const uint32_t entry = load32(names + i * 4);
        if (entryName(entry) == text) return i;
    }
    return UINT32_MAX;
}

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
    money = tickets = oneHit = stages = false;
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
void beforeScript(uint32_t object, uint32_t fn, uint32_t parameters) {
    if (!oneHit.load(std::memory_order_relaxed) || !parameters || !readable(fn, 0x38)) return;
    static std::atomic<uint32_t> damageName = UINT32_MAX;
    if (damageName == UINT32_MAX) damageName = nameIndex("TakeDamage");
    if (load32(fn + 0x2C) != damageName || !isA(object, "ASH_EnemyPawn") || !readable(parameters, 8)) return;
    const uint32_t controller = load32(parameters + 4);
    // Only amplify damage credited to the local player, never friendly/environmental hits.
    if (!isA(controller, "ASH_PlayerController") || !readable(controller, 0x384) || !load32(controller + 0x380)) return;
    const int damage = int(load32(parameters));
    if (damage <= 0 || damage >= 1000000) return;
    store32(parameters, uint32_t((std::max)(damage, 1000000)));
    logf("[trainer] one-hit enemy=%08X damage=%d->%d", object, damage, (std::max)(damage, 1000000));
}
void afterScript(uint32_t object, uint32_t fn, uint32_t result) {
    if (!stages.load(std::memory_order_relaxed) || !result || !readable(fn, 0x38)) return;
    static std::atomic<uint32_t> stageName = UINT32_MAX;
    if (stageName == UINT32_MAX) stageName = nameIndex("ASHUS_GetStageAllOpen");
    if (load32(fn + 0x2C) == stageName && isA(object, "ASH_GFxStageSelect") && readable(result, 4)) {
        store32(result, 1);
        logf("[trainer] stage selection: all stages available");
    }
}
void tick(uint32_t pawn) {
    // Offsets independently read from this title's reflected UProperties.
    // Caller validates the local controller, reciprocal possession and pawn class.
    uint32_t region = 0, size = 0;
    if (!memory->query(pawn, region, size) || uint64_t(pawn) + 0x2000 > uint64_t(region) + size) return;
    int hp = int(load32(pawn + 0x2EC));
    int maxHp = int(load32(pawn + 0x2F0)); // Pawn.HealthMax includes purchased vitality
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
    const uint32_t world = load32(pawn + 0xEC);
    const uint32_t game = readable(world, 0x480) ? load32(world + 0x47C) : 0;
    const uint32_t hud = isA(game, "ASH_GameInfo") && readable(game, 0x404) ? load32(game + 0x400) : 0;
    const bool economy = isA(hud, "ASH_IngameHUD") && readable(hud, 0x188);
    int gold = 0, platinum = 0;
    if (ready && economy) {
        // Shop getters read these balances, not the lifetime/ranking medal counters.
        if (money.load() || (actions & Funds)) {
            store32(hud + 0x180, 9999999);
            store32(hud + 0x184, 999); // SetPlaMedalDirect clamps platinum to 999
        }
        const uint32_t upgrades = load32(hud + 0x15C);
        if (isA(upgrades, "ASH_PlayerPowerUpLV") && readable(upgrades, 0x50)) {
            if (actions & Upgrades) {
                const uint32_t data = load32(upgrades + 0x3C), count = load32(upgrades + 0x40);
                // GetPerfectAllPowerUp verifies 10 vitality, 3 strength/homing/return.
                if (count >= 4 && count <= 32 && readable(data, count * 4)) {
                    store32(data, 10);
                    for (uint32_t i = 1; i < 4; ++i) store32(data + i * 4, 3);
                    invoke(pawn, "UpdateBaseParameter");
                    maxHp = int(load32(pawn + 0x2F0)); hp = int(load32(pawn + 0x2EC));
                }
            }
            if (actions & Techniques) invoke(upgrades, "FullUnlockTechnique");
        }
        const uint32_t shop = load32(hud + 0x154);
        if ((actions & Shop) && isA(shop, "ASH_ShopItemDataList")) invoke(shop, "AllItemShopOpen");
        if ((actions & Cosmetics) && isA(shop, "ASH_ShopItemDataList") && readable(shop, 0x78)) {
            // Owned + available flags for costumes, music and artwork; keep other flags.
            // Arrays of ASH_SHOPITEMDATABOX: 12-byte elements, flags at +8.
            // The save object keeps its own copy (ASH_SaveData.mAshGameSaveData.mShopItemData:
            // AshShopItemDataBox {mReleaseFlg, mNewFlg, mUsedFlg, mReserve} ints, same order as the
            // lists), and the game refills the lists from it (ShopItemDataFromLoadData), e.g. on the
            // way to Juliet's House: unlocking only the lists left most outfits locked there.
            uint32_t saveTable = 0;
            for (uint32_t global : {0x83307BA8u, 0x83316128u, 0x8335340Cu}) {
                const uint32_t engine = load32(global);
                if (!isA(engine, "ASH_GameEngine") || !readable(engine, 0x744)) continue;
                const uint32_t save = load32(engine + 0x740);  // ASH_GameEngine.mSaveData
                if (isA(save, "ASH_SaveData") && readable(save, 0x3C + 0x43C0 + 0x1D00)) saveTable = save + 0x3C + 0x43C0;
                break;
            }
            struct Table { uint32_t list, save, capacity; };
            for (const Table table : {Table{0x54, 0x400, 32}, Table{0x60, 0x600, 48}, Table{0x6C, 0x900, 32}}) {
                const uint32_t data = load32(shop + table.list), count = load32(shop + table.list + 4);
                if (count > 128 || !readable(data, count * 12)) continue;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t flags = data + i * 12 + 8;
                    store32(flags, load32(flags) | 0xA0000000u);
                    if (saveTable && i < table.capacity) {
                        store32(saveTable + table.save + i * 16, 1);      // mReleaseFlg
                        store32(saveTable + table.save + i * 16 + 8, 1);  // mUsedFlg
                    }
                }
            }
            if (!saveTable) logf("[trainer] save data not found: unlocks last until the shop reloads");
        }
        gold = int(load32(hud + 0x180)); platinum = int(load32(hud + 0x184));
    }
    int nick = int(load32(pawn + 0x1FF8));
    const int nickMax = int(load32(pawn + 0x1FFC));
    if (ready && (tickets.load() || (actions & Tickets)) && nickMax > 0 && nickMax < 1000) {
        nick = nickMax; store32(pawn + 0x1FF8, uint32_t(nick));
    }
    if (actions & (Funds | Upgrades | Techniques | Shop | Tickets | Cosmetics))
        logf("[trainer] resources gold=%d platinum=%d tickets=%d health=%d/%d actions=%u", gold, platinum, nick, hp, maxHp, actions);
    if ((actions & StageSelect) && ready && economy) {
        uint32_t pause = load32(hud + 0xAC);
        if (!pause) {
            // The pause movie is constructed on demand; respect the controller's
            // normal menu locks rather than creating it through a forced travel.
            const uint32_t controller = load32(pawn + 0x1F8);
            invoke(controller, "PauseMenu");
            pause = load32(hud + 0xAC);
        }
        if (isA(pause, "ASH_GFxPauseMenu")) invoke(pause, "ASHUS_StageSelectJump");
        else logf("[trainer] level select unavailable: game currently blocks opening its pause menu");
        // Travel may have invalidated the pawn and HUD; don't dereference them again.
        std::lock_guard lock(mutex); last.ready = false; return;
    }
    std::lock_guard lock(mutex);
    last = {hp, maxHp, meter, maxMeter, ready, gold, platinum, nick, economy};
    lastPawn = pawn;
    lastNumber = number;
    updated = GetTickCount64();
}
}
