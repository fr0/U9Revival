#include "glide2x/npc_placement.h"

#include <windows.h>
#include <intrin.h>

#include <cstdint>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"
#include "glide2x/actor_height.h"

namespace u9r::npc_placement {
namespace {

// 0x57cd10 thiscall(movement, pos*, ?, step-up, ?) ret 0x10 (vtable +0xe4): places the actor at pos,
// resolving the ground there; fails ("too high") when the ground is more than step-up above pos.z.
using StepFn = int(__fastcall*)(uint8_t* movement, void*, float* pos, int a, float step_up, int b);
StepFn orig_step;
bool g_fix = false;
uint32_t g_capped = 0, g_rejected = 0, g_logged = 0;
DWORD g_next_summary = 0;

// 0x57d330 thiscall(movement, pos*, ?, ?) ret 0xc (actor vtables): moves the actor to pos through the
// 0x57cd10 calls below; returns 0 when neither pos nor any ring spot took it. Bane, chained in Destard
// (npc 249 at 9789,7693), needs step-up 80-120 for every spot: capped he was never placed and stayed
// invisible, so a placement our cap made impossible is redone with the stock limits.
using MoveToFn = int(__fastcall*)(uint8_t* movement, void*, void* pos, int a, int b);
MoveToFn orig_move_to;
bool g_stock = false, g_refused = false;
uint32_t g_redone = 0;
// Return addresses of 0x57c9b0's calls: the destination itself (0x57d43a, step-up = walking step -
// [0x74f554] = walking step + 50) and the four ring probes of its stuck fallback (walking step x ring).
bool from_move_to(uintptr_t ret) {
  return ret == 0x57d440 || ret == 0x57d50b || ret == 0x57d55a || ret == 0x57d606 || ret == 0x57d655;
}

int __fastcall step(uint8_t* m, void* edx, float* pos, int a, float step_up, int b) {
  const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
  const float want = pos ? pos[2] : 0.0f;
  float used = step_up;
  // movement +0x100 = NPC number (0 = Avatar, left as the engine does it); walking step-up =
  // +0x1f8 x +0x638 (25 for small creatures, ~41 for people in the 2026-12-01 logs).
  if (g_fix && !g_stock && pos && from_move_to(ret) && *reinterpret_cast<const int32_t*>(m + 0x100) != 0) {
    const float walk = *reinterpret_cast<const float*>(m + 0x1f8) * *reinterpret_cast<const float*>(m + 0x638);
    if (walk > 0.0f && step_up > walk) {
      used = walk;
      ++g_capped;
    }
  }
  const int ok = orig_step(m, edx, pos, a, used, b);
  if (used != step_up && !ok) {
    // Would the stock limit have accepted this spot? Only reported, the engine's ring search goes on.
    ++g_rejected;
    g_refused = true;
    if (g_logged < 30) {
      ++g_logged;
      U9R_LOG("npc placement: npc %d at %.1f %.1f %.1f refused above step-up %.1f (stock %.1f) from %06x",
              *reinterpret_cast<const int32_t*>(m + 0x100), pos[0], pos[1], want, used, step_up, unsigned(ret));
    }
  }
  actor_height::note_landing(m, pos, want, used, ok, ret);
  const DWORD now = GetTickCount();
  if (g_fix && now >= g_next_summary) {
    g_next_summary = now + 60000;
    if (g_capped) U9R_LOG("npc placement: %u placements limited to the walking step, %u refused there", g_capped, g_rejected);
  }
  return ok;
}

int __fastcall move_to(uint8_t* m, void* edx, void* pos, int a, int b) {
  if (!g_fix || g_stock) return orig_move_to(m, edx, pos, a, b);
  g_refused = false;
  int ok = orig_move_to(m, edx, pos, a, b);
  if (!ok && g_refused) {
    g_stock = true;
    ok = orig_move_to(m, edx, pos, a, b);
    g_stock = false;
    if (++g_redone <= 30)
      U9R_LOG("npc placement: npc %d had no spot within the walking step, redone with the stock limits: %s",
              *reinterpret_cast<const int32_t*>(m + 0x100), ok ? "placed" : "failed");
  }
  return ok;
}

}  // namespace

void install() {
  g_fix = config().npc_placement_fix;
  // Also installed for the TraceActorHeight landing log when the fix is off.
  if (!g_fix && config().trace_actor_height <= 0) return;
  static const uint8_t k_step[] = {0x83, 0xec, 0x40, 0x53, 0x8b, 0x5c, 0x24, 0x48};
  if (!hook::install(0x57cd10, k_step, &step, &orig_step, "actor placement step (0x57cd10)")) g_fix = false;
  static const uint8_t k_move[] = {0x83, 0xec, 0x48, 0x53, 0x55, 0x56, 0x8b, 0xf1};
  if (g_fix && !hook::install(0x57d330, k_move, &move_to, &orig_move_to, "actor move-to (0x57d330)")) g_fix = false;
  U9R_LOG("npc placement: fix %s", g_fix ? "on" : "off");
}

}  // namespace u9r::npc_placement
