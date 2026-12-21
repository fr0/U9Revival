#include "glide2x/combat_load.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <initializer_list>

#include "core/hook.h"
#include "core/log.h"
#include "glide2x/shield.h"

// A spawned combatant is always reset (vtable +0xe4, 0x4f2d84), but the combat load 0x4f5af0 resets only
// classes whose vtable +0xe8 returns true; goblins, bandits, skeletons, mages and most other humanoids return
// false. The fields that only the reset sets and that are not saved then hold what the heap block held before:
//  - all of them: +0x174 (frames until the next test for a visible target), +0x178 (its reload value) and
//    +0x171 (test enabled), set by the base reset 0x43cb00. A large value there and the creature does not
//    notice or attack the Avatar for that many frames.
//  - Goblin Grunt (reset 0x4abb10, step 0x4abbd0): three "free to act" bytes, all needed for it to act, and
//    the counters of its saved state +0x244. It restarts in the spawn state, the one those counters match.
namespace u9r::combat_load {
namespace {

using LoadFn = int(__fastcall*)(void* combat, void*, void* file);
LoadFn g_orig_load;

constexpr int kReload = 5;
constexpr uint32_t kGoblinGrunt = 0x74a940, kSkeleton = 0x74c610;  // Vtables.

template <typename T>
T& at(uint8_t* p, int offset) {
  return *reinterpret_cast<T*>(p + offset);
}

struct Counts {
  int total = 0, blind = 0, worst = 0, grunts = 0, stuck = 0;
};

void reset_target_test(uint8_t* c, Counts& n) {
  const int wait = at<int>(c, 0x174) > at<int>(c, 0x178) ? at<int>(c, 0x174) : at<int>(c, 0x178);
  if (wait > kReload) ++n.blind;
  if (wait > n.worst) n.worst = wait;
  c[0x170] = 1;
  // A skeleton that still lies dormant (state 0xb) spawns with the test off (0x52612c).
  c[0x171] = !(at<uint32_t>(c, 0) == kSkeleton && at<int>(c, 0x224) == 0xb);
  at<int>(c, 0x174) = 0;
  at<int>(c, 0x178) = kReload;
}

void reset_grunt(uint8_t* c, Counts& n) {
  ++n.grunts;
  if (!c[0x23c] || !c[0x23d] || !c[0x23e] || at<int>(c, 0x258)) ++n.stuck;
  c[0x23c] = c[0x23d] = c[0x23e] = 1;
  c[0x24c] = 0;
  for (int offset : {0x240, 0x244, 0x248, 0x254, 0x258, 0x25c, 0x264, 0x268, 0x26c, 0x270}) at<int>(c, offset) = 0;
  at<int>(c, 0x250) = 1;
  at<uint32_t>(c, 0x278) = at<uint32_t>(c, 0x14);
}

// Movement speed (0x583450, movement vtable +0x1b4): speed +0x1d4 = step length +0x1bc / step time +0x1c0, then
// step time = length / speed. Once the speed is 0 the time becomes +inf and stays there (length / inf = 0 again),
// the actor turns but never takes a step, and the save keeps it (user 2026-12-21: Avatar stuck after a fight,
// u9game19: +0x1c0 = inf, +0x1d4 = 0; walking: 0.146 / 219). The mode setter 0x582da1 restarts from the mode's
// step +0x1dc / +0x1e0 and calls +0x1b4; the same is done here. The combatant's +0x14 is its movement object.
// Only at load: during play the game passes through this state on its own all the time (13318 Avatar repairs in
// one session) and fixing it every frame stopped jumps and the Ambrosia flying boots (user 2026-12-21).
bool repair_speed(uint8_t* m, const char* who) {
  if (!m) return false;
  __try {
    const auto* vtable = at<void**>(m, 0);
    if (!vtable || reinterpret_cast<uintptr_t>(vtable[0x1b4 / 4]) != 0x583450) return false;
    const float time = at<float>(m, 0x1c0), speed = at<float>(m, 0x1d4);
    if (std::isfinite(time) && time > 0.0f && std::isfinite(speed)) return false;
    if (!(std::isfinite(at<float>(m, 0x1e0)) && at<float>(m, 0x1e0) > 0.0f && at<float>(m, 0x1dc) > 0.0f)) return false;
    at<float>(m, 0x1bc) = at<float>(m, 0x1dc);
    at<float>(m, 0x1c0) = at<float>(m, 0x1e0);
    reinterpret_cast<void(__fastcall*)(uint8_t*)>(0x583450)(m);
    U9R_LOG("movement speed: %s had step time %g and speed %g; restarted at step %g / %g s, speed now %g", who, time,
            speed, at<float>(m, 0x1bc), at<float>(m, 0x1c0), at<float>(m, 0x1d4));
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

int __fastcall load(void* combat, void*, void* file) {
  shield::forget_items();
  const int rc = g_orig_load(combat, nullptr, file);
  if (!rc) return rc;
  Counts n;
  for (auto* c = at<uint8_t*>(static_cast<uint8_t*>(combat), 0x800); c; c = at<uint8_t*>(c, 4)) {
    ++n.total;
    reset_target_test(c, n);
    if (at<uint32_t>(c, 0) == kGoblinGrunt) reset_grunt(c, n);
    repair_speed(at<uint8_t*>(c, 0x14), at<int>(c, 0x20) == 0 ? "the Avatar" : "a creature");
  }
  U9R_LOG("combat load: %d creatures; %d would have ignored targets, the longest for %d frames; %d of %d goblin "
          "grunts would have been stuck (all reset)",
          n.total, n.blind, n.worst, n.stuck, n.grunts);
  return rc;
}

}  // namespace

void install() {
  static const uint8_t k_load[] = {0x83, 0xec, 0x0c, 0x8d, 0x44, 0x24, 0x00, 0x53, 0x55, 0x8b, 0x6c, 0x24, 0x18};
  hook::install(0x4f5af0, k_load, &load, &g_orig_load, "combat load (0x4f5af0)");
}

}  // namespace u9r::combat_load
