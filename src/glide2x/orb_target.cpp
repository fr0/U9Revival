#include "glide2x/orb_target.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <set>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"
#include "glide2x/hit_trace.h"

// Deceit's second lava hall: the statue (1051) fires an Orb (2131, ~260 units/s) along -x at the face
// block, a Target (1700) whose handler 0x6332b0 runs the block's trigger 0x54f850(target, 1, 0) (the
// lift) when an Orb touches it. Right behind the block in place sits a static piece of type 5191 whose
// collision box reaches 4 units further toward the statue (x 13668..13734 against the block's
// 13714..13730, TraceHits 2026-12-23). The orb stops at the first box it touches, so it only reaches
// the block when one movement step crosses both edges: at 60 fps (~4.3 units per step) about 1 shot in
// 14, at the 15-30 fps of the time most shots. Here an Orb's first contact with a 5191 that has a
// Target within kGap units ahead of the orb runs the block's trigger, as the Target handler would.
namespace u9r::orb_target {
namespace {

// 0x624370 thiscall(class entry, event, self record, other record, a4, a5) ret 0x14.
using DispatchFn = void(__fastcall*)(void* cls, void*, int ev, uint8_t* self, uint8_t* other, int a4, int a5);
// 0x54f850 thiscall(runner [0xae7c6c], object, trigger type, arg) ret 0xc.
using ScriptFn = int(__fastcall*)(void* runner, void*, uint8_t* obj, int type, int arg);

constexpr int kOrb = 2131, kBlocker = 5191, kTarget = 1700;
constexpr int kGap = 8;    // Units between the orb's box and the block's box along the flight.
constexpr int kZRange = 32;  // Orb centre height within this of the block's.

DispatchFn g_orig_dispatch;
bool g_fix = false, g_trace = false;
std::set<uint8_t*> g_targets;  // Target records seen in any event.
uint8_t* g_last_orb = nullptr;
DWORD g_last_tick = 0;

int type_of(const uint8_t* r) { return *reinterpret_cast<const uint16_t*>(r + 0xa); }

struct Box {
  int x0, x1, y0, y1, z, type;
};

// Collision object: slot 0x4cd220 thiscall([0x8515e8], record) ret 4 (lookup only) +0; sweep nodes
// from +4 (min x, min y, max x, max y; 2v - 1 for min, 2v + 2 for max). z from 0x4be730.
bool box_of(uint8_t* rec, Box& b) {
  __try {
    const int type = type_of(rec);
    using SlotFn = uint8_t**(__fastcall*)(void*, void*, uint8_t*);
    void* objects = *reinterpret_cast<void**>(0x8515e8);
    uint8_t** slot = objects ? reinterpret_cast<SlotFn>(0x4cd220)(objects, nullptr, rec) : nullptr;
    uint8_t* c = slot ? slot[0] : nullptr;
    if (!c) return false;
    auto v = [&](int off) { return *reinterpret_cast<int*>(c + off); };
    b = {(v(4) + 1) / 2, (v(0x24) - 2) / 2, (v(0x14) + 1) / 2, (v(0x34) - 2) / 2, 0, type};
    uint8_t out[32] = {};
    using PosFn = const uint8_t*(__fastcall*)(void*, void*, void*);
    const uint8_t* r = reinterpret_cast<PosFn>(0x4be730)(rec, nullptr, out);
    b.z = *reinterpret_cast<const int16_t*>(r + 8);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// A Target record of this map whose box lies just ahead of the orb's box and covers its flight line.
uint8_t* target_ahead(uint8_t* orb) {
  Box o;
  if (!box_of(orb, o)) return nullptr;
  for (uint8_t* t : g_targets) {
    Box b;
    if (!box_of(t, b) || b.type != kTarget) continue;  // The record may be stale after a map change.
    const int gap = (std::max)(b.x0 - o.x1, o.x0 - b.x1);
    const int cy = (o.y0 + o.y1) / 2;
    if (gap <= kGap && cy >= b.y0 && cy <= b.y1 && std::abs(o.z - b.z) <= kZRange) return t;
  }
  return nullptr;
}

void on_hit(uint8_t* orb, int a5) {
  const DWORD now = GetTickCount();
  if (a5 != 1 || (orb == g_last_orb && now - g_last_tick < 5000)) return;
  uint8_t* t = target_ahead(orb);
  if (!t) return;
  g_last_orb = orb;
  g_last_tick = now;
  void* runner = *reinterpret_cast<void**>(0xae7c6c);
  if (!runner) return;
  const int rc = reinterpret_cast<ScriptFn>(0x54f850)(runner, nullptr, t, 1, 0);
  U9R_LOG("orb target: orb stopped by type %d in front of the Target, ran its trigger (-> %d)", kBlocker, rc);
}

void __fastcall dispatch(void* cls, void*, int ev, uint8_t* self, uint8_t* other, int a4, int a5) {
  if (g_trace) hit_trace::log_event(ev, self, other, a4, a5);
  if (g_fix && self) {
    const int ts = type_of(self);
    if (ts == kTarget) g_targets.insert(self);
    if (ev == 4 && other) {
      const int to = type_of(other);
      if (ts == kOrb && to == kBlocker) on_hit(self, a5);
      else if (ts == kBlocker && to == kOrb) on_hit(other, a5);
    }
  }
  g_orig_dispatch(cls, nullptr, ev, self, other, a4, a5);
}

}  // namespace

void install() {
  g_fix = config().orb_target_fix;
  g_trace = config().trace_hits;
  if (!g_fix && !g_trace) return;
  static const uint8_t k_dispatch[] = {0x64, 0xa1, 0x00, 0x00, 0x00, 0x00, 0x6a, 0xff};
  hook::install(0x624370, k_dispatch, &dispatch, &g_orig_dispatch, "script events 0x624370 (OrbTargetFix)");
}

}  // namespace u9r::orb_target
