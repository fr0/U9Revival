#include "glide2x/npc_placement.h"

#include <windows.h>
#include <intrin.h>

#include <cstdint>
#include <cstring>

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
int g_trace = 0;
uint32_t g_traced = 0;

int npc_of(const uint8_t* m) { return *reinterpret_cast<const int32_t*>(m + 0x100); }

// Actor records [0x98f31c], 0x13c each: +0x58 area, +0x5c/+0x60 x/y int32, +0x64 z int16, +0x48 state.
void log_record(const char* what, int npc) {
  const auto* recs = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (!recs) return;
  const uint8_t* r = recs + npc * 0x13c;
  U9R_LOG("npc trace: %s npc %d record area %d at %d %d %d state %08x", what, npc, *reinterpret_cast<const int16_t*>(r + 0x58),
          *reinterpret_cast<const int32_t*>(r + 0x5c), *reinterpret_cast<const int32_t*>(r + 0x60), *reinterpret_cast<const int16_t*>(r + 0x64),
          *reinterpret_cast<const uint32_t*>(r + 0x48));
}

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
  if (g_trace && pos && npc_of(m) == g_trace && g_traced < 3000) {
    ++g_traced;
    U9R_LOG("npc trace: step npc %d from %06x at %.1f %.1f z %.1f -> %.1f, step-up %.1f used %.1f, args %d %d, %s%s", g_trace,
            unsigned(ret), pos[0], pos[1], want, pos[2], step_up, used, a, b, ok ? "ok" : "failed", g_stock ? " (stock redo)" : "");
  }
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

// 0x404b50 thiscall(activity manager [0x837ba0], npc, activity) ret 8: switches an NPC schedule entry.
using SetActivityFn = void(__fastcall*)(void* mgr, void*, int npc, int activity);
SetActivityFn orig_set_activity;

void __fastcall set_activity(void* mgr, void* edx, int npc, int activity) {
  if (npc == g_trace && g_traced < 3000) {
    ++g_traced;
    U9R_LOG("npc trace: set activity npc %d -> %d from %06x", npc, activity, unsigned(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    log_record("before set activity", npc);
  }
  orig_set_activity(mgr, edx, npc, activity);
  if (npc == g_trace && g_traced < 3000) log_record("after set activity", npc);
}

// Original-game bug: Bane, the prisoner in Destard (npc 249, map 47), stands inside a rock slab that has
// no actor collision, at 9789,7693 (NPC.FLX) and at 9789,7773 where his rat-kill conversation places
// him; he is drawn there but hidden (also with the stock renderer). Placements around that spot go to
// the open floor in front of his chain post (position taken from the user standing there).
constexpr int kPrisoner = 249;
constexpr float kPrisonerFrom[2] = {9789.0f, 7733.0f}, kPrisonerTo[3] = {9658.0f, 7670.0f, 2146.0f};
bool g_prisoner = false;

void* relocate(const uint8_t* m, void* pos, float* buf) {
  if (!g_prisoner || !pos || npc_of(m) != kPrisoner) return pos;
  const auto* recs = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (!recs || *reinterpret_cast<const int16_t*>(recs + kPrisoner * 0x13c + 0x58) != 47) return pos;
  const float* p = static_cast<const float*>(pos);
  const float dx = p[0] - kPrisonerFrom[0], dy = p[1] - kPrisonerFrom[1];
  if (dx * dx + dy * dy > 160.0f * 160.0f) return pos;
  buf[0] = kPrisonerTo[0];
  buf[1] = kPrisonerTo[1];
  buf[2] = kPrisonerTo[2];
  U9R_LOG("npc placement: prisoner npc %d moved from %.0f %.0f %.0f to the open floor", kPrisoner, p[0], p[1], p[2]);
  return buf;
}

int __fastcall move_to(uint8_t* m, void* edx, void* pos_in, int a, int b) {
  float buf[3];
  void* pos = relocate(m, pos_in, buf);
  const bool traced = g_trace && npc_of(m) == g_trace && g_traced < 3000;
  if (traced) {
    const float* p = static_cast<const float*>(pos);
    U9R_LOG("npc trace: move-to npc %d to %.1f %.1f %.1f args %d %d from %06x", g_trace, p ? p[0] : 0.f, p ? p[1] : 0.f,
            p ? p[2] : 0.f, a, b, unsigned(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    log_record("before move-to", g_trace);
  }
  if (!g_fix || g_stock) {
    const int r = orig_move_to(m, edx, pos, a, b);
    if (traced) U9R_LOG("npc trace: move-to npc %d %s", g_trace, r ? "placed" : "failed");
    return r;
  }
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
  if (traced) {
    U9R_LOG("npc trace: move-to npc %d %s", g_trace, ok ? "placed" : "failed");
    log_record("after move-to", g_trace);
  }
  return ok;
}

uint32_t g_frames = 0, g_drawn_frames = 0, g_last_drawn_frame = 0;
float g_min_fade = 1.0f;
const uint8_t* g_drawn_obj = nullptr;
DWORD g_next_draw_report = 0;

}  // namespace

void note_drawn(const uint8_t* obj, float fade) {
  if (!g_trace || !obj) return;
  const auto* recs = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (!recs) return;
  const uint8_t* r = recs + g_trace * 0x13c;
  // World object position: floats at +0x1bc (object_fade.cpp).
  const auto* p = reinterpret_cast<const float*>(obj + 0x1bc);
  const float dx = p[0] - float(*reinterpret_cast<const int32_t*>(r + 0x5c));
  const float dy = p[1] - float(*reinterpret_cast<const int32_t*>(r + 0x60));
  const float dz = p[2] - float(*reinterpret_cast<const int16_t*>(r + 0x64));
  if (dx * dx + dy * dy + dz * dz > 24.0f * 24.0f) return;
  if (g_last_drawn_frame != g_frames) ++g_drawn_frames;
  g_last_drawn_frame = g_frames;
  g_drawn_obj = obj;
  if (fade < g_min_fade) g_min_fade = fade;
}

void on_frame() {
  if (!g_trace) return;
  ++g_frames;
  const DWORD now = GetTickCount();
  if (now >= g_next_draw_report && g_traced < 3000) {
    if (g_next_draw_report) {
      ++g_traced;
      const auto* objects = *reinterpret_cast<const uint32_t* const*>(0x98f320);
      U9R_LOG("npc trace: npc %d object drawn in %u of the last frames, lowest fade %.2f, object %p (slot %08x)", g_trace,
              g_drawn_frames, g_min_fade, static_cast<const void*>(g_drawn_obj), objects ? objects[g_trace + 1] : 0);
    }
    g_next_draw_report = now + 2000;
    g_drawn_frames = 0;
    g_min_fade = 1.0f;
    g_drawn_obj = nullptr;
  }
  if (g_traced >= 3000) return;
  const auto* recs = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (!recs) return;
  // Fields watched: +0x48 state, +0x58 area, +0x5c..+0x66 position, +0x68 activity word, +0xf4.
  static uint8_t last[0x13c];
  static bool have = false;
  const uint8_t* r = recs + g_trace * 0x13c;
  static const int k_watch[][2] = {{0x48, 4}, {0x58, 2}, {0x5c, 4}, {0x60, 4}, {0x64, 2}, {0x68, 2}, {0xf4, 4}};
  bool changed = !have;
  for (const auto& w : k_watch) changed |= memcmp(last + w[0], r + w[0], w[1]) != 0;
  if (!changed) return;
  memcpy(last, r, sizeof(last));
  have = true;
  ++g_traced;
  const auto* objects = *reinterpret_cast<const uint32_t* const*>(0x98f320);
  U9R_LOG("npc trace: record npc %d area %d at %d %d %d state %08x activity word %04x +f4 %08x object slots %08x %08x", g_trace,
          *reinterpret_cast<const int16_t*>(r + 0x58), *reinterpret_cast<const int32_t*>(r + 0x5c), *reinterpret_cast<const int32_t*>(r + 0x60),
          *reinterpret_cast<const int16_t*>(r + 0x64), *reinterpret_cast<const uint32_t*>(r + 0x48), *reinterpret_cast<const uint16_t*>(r + 0x68),
          *reinterpret_cast<const uint32_t*>(r + 0xf4), objects ? objects[g_trace] : 0, objects ? objects[g_trace + 1] : 0);
}

void install() {
  g_fix = config().npc_placement_fix;
  // Also installed for the TraceActorHeight landing log when the fix is off.
  g_trace = config().trace_npc;
  if (!g_fix && !g_trace && !config().prisoner_fix && config().trace_actor_height <= 0) return;
  static const uint8_t k_step[] = {0x83, 0xec, 0x40, 0x53, 0x8b, 0x5c, 0x24, 0x48};
  if (!hook::install(0x57cd10, k_step, &step, &orig_step, "actor placement step (0x57cd10)")) g_fix = false;
  static const uint8_t k_move[] = {0x83, 0xec, 0x48, 0x53, 0x55, 0x56, 0x8b, 0xf1};
  g_prisoner = config().prisoner_fix;
  if ((g_fix || g_trace || g_prisoner) && !hook::install(0x57d330, k_move, &move_to, &orig_move_to, "actor move-to (0x57d330)")) g_fix = false;
  static const uint8_t k_set_activity[] = {0x8b, 0x54, 0x24, 0x04, 0x53, 0x55, 0x8b, 0xe9};
  if (g_trace) hook::install(0x404b50, k_set_activity, &set_activity, &orig_set_activity, "set activity (0x404b50)");
  U9R_LOG("npc placement: fix %s", g_fix ? "on" : "off");
}

}  // namespace u9r::npc_placement
