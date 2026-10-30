#pragma once
#include <atomic>
#include <cstdint>

namespace lc::trainer {
// UI/control threads publish requests; only the guest's PlayerTick consumes them.
enum Request : uint32_t { Heal = 1, Special = 2 };
inline std::atomic<bool> health{false}, special{false};
struct Status { int health = 0, healthMax = 0, special = 0, specialMax = 0; bool ready = false; };
Status status();
void request(uint32_t actions);
void tick(uint32_t pawn);
void disable();
}
