#include "glide2x/hit_trace.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <tuple>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"

// Target (1700) handler for event 4, 0x6332b0 (fastcall ctx: +0 self handle, +4 other handle, +0x10
// contact kind): needs kind 1 or 2; with self +0x14 bit 0x4000 ignores an other of the same owner
// (0x4bee30: +0x1a, 0 when +0x14 bit 0); then for an Orb (2131) runs trigger 0x54f850(self, 1, 0) and
// deletes it, for arrow-like types 1298, 1301, 2139, 2149, 4252 runs 0x54f850(self, 0, 0). Every
// other projectile type does nothing. 0x54f850 returns early when [0x850220] != 1, runner +0x38 != 0,
// the owner is 0 for a type >= 0x200, or the object's property 0x3e (types 0/1) has no script.
namespace u9r::hit_trace {
namespace {

using ScriptFn = int(__fastcall*)(void* runner, void*, uint8_t* obj, int type, int arg);
using PropFn = uint32_t(__fastcall*)(uint8_t* rec, void*, int id);  // 0x4bf010, ret 4

ScriptFn g_orig_script;
std::map<std::tuple<int, uintptr_t, uintptr_t, int>, unsigned> g_seen;
std::set<uint8_t*> g_targets;  // Records of Targets that got any event (they are not freed while the map is loaded).

int type_of(const uint8_t* r) { return r ? *reinterpret_cast<const uint16_t*>(r + 0xa) : -1; }

bool projectile(int t) {
  return t == 2131 || t == 3742 || t == 1298 || t == 1301 || t == 2139 || t == 2149 || t == 4252;
}

bool puzzle(int t) { return t == 1700 || t == 1703 || t == 1051; }

void position(uint8_t* obj, int* p) {
  p[0] = p[1] = p[2] = 0;
  __try {
    uint8_t out[32] = {};
    using PosFn = const uint8_t*(__fastcall*)(void*, void*, void*);
    const uint8_t* r = reinterpret_cast<PosFn>(0x4be730)(obj, nullptr, out);
    p[0] = *reinterpret_cast<const int*>(r);
    p[1] = *reinterpret_cast<const int*>(r + 4);
    p[2] = *reinterpret_cast<const int16_t*>(r + 8);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

uint32_t flags_of(const uint8_t* r) { return *reinterpret_cast<const uint32_t*>(r + 0x14); }
int owner_of(const uint8_t* r) { return (flags_of(r) & 1) ? 0 : *reinterpret_cast<const uint16_t*>(r + 0x1a); }

uint32_t script_prop(uint8_t* r) {
  __try {
    return reinterpret_cast<PropFn>(0x4bf010)(r, nullptr, 0x3e);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0xffffffff;
  }
}

// Collision object of a record: slot 0x4cd220 thiscall([0x8515e8], record) ret 4 (lookup only, the
// cell activation 0x4cc720 creates it with 0x4cd1d0), slot +0 = collision object: +0 record handle,
// 4 sweep nodes from +4 (min x, min y, max x, max y; value 2v - 1 for min, 2v + 2 for max), +0x4c
// flags, +0x68 model, +0x78 contacts.
void coll_info(uint8_t* rec, char* out, size_t n) {
  out[0] = 0;
  __try {
    using SlotFn = uint8_t**(__fastcall*)(void*, void*, uint8_t*);
    void* objects = *reinterpret_cast<void**>(0x8515e8);
    uint8_t** slot = objects ? reinterpret_cast<SlotFn>(0x4cd220)(objects, nullptr, rec) : nullptr;
    uint8_t* c = slot ? slot[0] : nullptr;
    if (!c) {
      snprintf(out, n, " coll none");
      return;
    }
    auto v = [&](int off) { return *reinterpret_cast<int*>(c + off); };
    snprintf(out, n, " coll %08x box x %d..%d y %d..%d flags %08x model %08x", unsigned(uintptr_t(c)),
             (v(4) + 1) / 2, (v(0x24) - 2) / 2, (v(0x14) + 1) / 2, (v(0x34) - 2) / 2, unsigned(v(0x4c)),
             unsigned(v(0x68)));
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    snprintf(out, n, " coll fault");
  }
}

// A stored record may have been freed by a map change: every read is guarded.
void log_target(uint8_t* t, const int* ref) {
  int pt[3], type = 0;
  uint32_t fl = 0;
  __try {
    type = type_of(t);
    fl = flags_of(t);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return;
  }
  if (type != 1700 && type != 1703) return;
  position(t, pt);
  if (std::abs(pt[0] - ref[0]) > 400 || std::abs(pt[1] - ref[1]) > 400) return;
  char ct[128];
  coll_info(t, ct, sizeof(ct));
  U9R_LOG("hit trace:   target %d at %d,%d,%d flags %08x%s", type, pt[0], pt[1], pt[2], fl, ct);
}

}  // namespace

void log_event(int ev, uint8_t* self, uint8_t* other, int a4, int a5) {
  const int ts = type_of(self), to = type_of(other);
  const bool hit = ev == 4 && self && other && (puzzle(ts) || puzzle(to) || projectile(ts) || projectile(to));
  if (self && (ts == 1700 || ts == 1703)) g_targets.insert(self);
  if (hit || (self && puzzle(ts))) {
    const unsigned n = ++g_seen[{ev, uintptr_t(self), uintptr_t(other), a5}];
    if (n <= 3 || (n & (n - 1)) == 0) {
      int ps[3], po[3] = {};
      position(self, ps);
      if (other) position(other, po);
      char cs[128], co[128] = "";
      coll_info(self, cs, sizeof(cs));
      if (other) coll_info(other, co, sizeof(co));
      U9R_LOG("hit trace: event %d #%u self %d at %d,%d,%d (flags %08x owner %d script %08x%s) other %d at %d,%d,%d "
              "(flags %08x owner %d%s) a4 %d a5 %d",
              ev, n, ts, ps[0], ps[1], ps[2], flags_of(self), owner_of(self), script_prop(self), cs, to, po[0], po[1],
              po[2], other ? flags_of(other) : 0, other ? owner_of(other) : 0, co, a4, a5);
      // The orb may never touch the target: show the box of every Target seen near it.
      if (ts == 2131 || to == 2131)
        for (uint8_t* t : g_targets) log_target(t, ps);
    }
  }
}

namespace {

int __fastcall script(void* runner, void*, uint8_t* obj, int type, int arg) {
  const int t = type_of(obj);
  const bool log = obj && (puzzle(t) || t == 2032);
  int busy = 0, gate = 0;
  if (log) {
    busy = *reinterpret_cast<int*>(static_cast<uint8_t*>(runner) + 0x38);
    gate = *reinterpret_cast<int*>(0x850220);
  }
  const int rc = g_orig_script(runner, nullptr, obj, type, arg);
  if (log) {
    int p[3];
    position(obj, p);
    U9R_LOG("hit trace: trigger script for %d at %d,%d,%d type %d arg %d: gate %d runner busy %d owner %d script "
            "%08x -> %d",
            t, p[0], p[1], p[2], type, arg, gate, busy, owner_of(obj), script_prop(obj), rc);
  }
  return rc;
}

}  // namespace

void install() {
  if (!config().trace_hits) return;
  // TraceMusic hooks the same function.
  if (config().trace_music) {
    U9R_LOG("hit trace: TraceMusic is on, trigger script runs are not logged");
    return;
  }
  static const uint8_t k_script[] = {0x6a, 0xff, 0x68, 0xa7, 0x0c, 0x73, 0x00, 0x64};
  hook::install(0x54f850, k_script, &script, &g_orig_script, "trigger script 0x54f850 (TraceHits)");
}

}  // namespace u9r::hit_trace
