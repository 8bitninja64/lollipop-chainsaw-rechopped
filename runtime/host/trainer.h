#pragma once
#include <atomic>
#include <cstdint>

namespace lc::trainer {
// UI/control threads publish requests; only the guest's PlayerTick consumes them.
enum Request : uint32_t { Heal = 1, Special = 2, Funds = 4, Upgrades = 8, Techniques = 16, Shop = 32, StageSelect = 64, Tickets = 128, Cosmetics = 256 };
inline std::atomic<bool> health{false}, special{false}, money{false}, tickets{false}, oneHit{false}, stages{false};
struct Status { int health = 0, healthMax = 0, special = 0, specialMax = 0; bool ready = false; int gold = 0, platinum = 0, nick = 0; bool economy = false; };
Status status();
void request(uint32_t actions);
void tick(uint32_t pawn);
void disable();
// Script interception: ProcessEvent params and ProcessInternal evaluated locals.
void afterScript(uint32_t object, uint32_t function, uint32_t result);
void beforeScript(uint32_t object, uint32_t function, uint32_t parameters = 0);
}
