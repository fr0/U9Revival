#include "glide2x/actor_height.h"

#include <windows.h>
#include <intrin.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "core/config.h"
#include "core/hook.h"
#include "core/hotkey.h"
#include "core/iat.h"
#include "core/log.h"

namespace u9r::actor_height {
namespace {

// Object entries: [0x8515d0] + id x 0xc: +4 entry type (every NPC seen in the first run was 9), +8 object.
// 0x4be730 thiscall(object, int32 out[3]) = map position (read-only; x, y >> 10 = cell); the height is
// the low 16 bits of out[2], signed, as 0x4bff80 reads it (the high word is something else: 2551 came
// back as 0x1a09f7).
using PosFn = void(__fastcall*)(const void* object, void*, int32_t* out);
const auto kObjectPos = reinterpret_cast<PosFn>(0x4be730);

// 0x4c3c50 thiscall(handle*, pos, orient, check): moves the object; check != 0 tests collision
// through 0x4bff80 and keeps the old place on failure. 0x4c3c10 thiscall(handle*, pos, check) calls
// it (at 0x4c3c3b) with the object's current orientation; the stuck-actor fallback uses it (0x57d722).
using PlaceFn = int(__fastcall*)(int32_t* handle, void*, void* pos, void* orient, int check);
using PlaceKeepFn = int(__fastcall*)(int32_t* handle, void*, void* pos, int check);
PlaceFn orig_place;
PlaceKeepFn orig_place_keep;

// 0x581680 thiscall(movement, pos) ret 4: per tick, copies an actor's movement state to its world object
// (0x4c3c10 at 0x581a55; at 0x581bb5 its blob shadow, movement +0x104, darkened by the height
// difference). Movement +0x144 mode, +0x148 direction (int16, labels below), +0xdc flags.
using CommitFn = void(__fastcall*)(uint8_t* movement, void*, void* pos);
CommitFn orig_commit;
uint8_t* g_move = nullptr;
const char* const kModes[] = {"WALK", "RUN", "TREADWATER", "SWIM", "FLY", "JUMP", "SLIDE", "FALL", "LADDER"};
const char* const kDirs[] = {"IDLE", "FORWARD", "BACKWARD", "LEFT", "RIGHT", "TURNLEFT", "TURNRIGHT",
                            "DIVE", "MOVETO", "STEEP", "CLIMB", "JUMP", "FIXUP"};

// The movement step (0x57cd10 and the rest of 0x57cd10..0x57d3cb, 0x57e124, 0x580ff9, 0x5812f4,
// 0x5846ea) appends every result for one actor to c:\collis.log (fopen "at") when movement +0x100
// equals [0x7944e8] (static -1; a debug setting). CollisionDebugKey picks the NPC nearest the Avatar.
int32_t* const kDebugActor = reinterpret_cast<int32_t*>(0x7944e8);
std::map<int32_t, std::pair<uint8_t*, DWORD>> g_moves;  // Entry id -> movement object, last commit tick.
int g_debug_key = 0;
int g_debug_rise = 0;  // [Debug] CollisionDebugRise: first NPC rising this much becomes the debug actor.
bool g_key_was_down = false;
decltype(&CreateFileA) next_create;
char g_collis_path[MAX_PATH];

// Stuck-actor fallback (inside 0x57c9b0, entry 0x57d467 after the normal step at 0x57d43a failed;
// esi = movement): tries rings of positions (spacing movement +0x198 x ring) with the step-up limit
// base x ring (fld [esp+0x14]; fmul [esp+0x64] before each vtable +0xe4 call at 0x57d505/554/600/64f),
// base = movement +0x1f8 x +0x638. Rises committed right after it are tagged.
using VoidFn = void (*)();
VoidFn orig_fallback;
std::map<const uint8_t*, DWORD> g_fallback_at;  // Movement -> tick of its last fallback entry.
uint32_t g_fallbacks = 0, g_fallbacks_logged = 0;

// Placements by 0x57cd10 (hooked in npc_placement.cpp) that end well above the requested height.
struct Landing {
  uint32_t count = 0, logged = 0;
  float max = 0;
};
Landing g_landings;

int g_min_rise = 0;
uintptr_t g_outer = 0;  // Caller of 0x4c3c10 while it runs (game thread only).

struct Caller {
  uint32_t rises = 0, logged = 0;
  int max_rise = 0;
};
std::map<uint64_t, Caller> g_callers;  // (ret << 32 | 0x4c3c10 caller) -> counts
constexpr uint32_t kLinesPerCaller = 12;

std::map<int32_t, int> g_last_z;  // Entry id -> height after its last placement through the hook.
uint32_t g_untracked = 0, g_untracked_logged = 0;
DWORD g_next_summary = 0;
bool g_trace_avatar = false;  // [Debug] TraceAvatarMove.
uint8_t* g_avatar_move = nullptr;
DWORD g_avatar_next = 0;
uint32_t g_avatar_commits = 0;
std::string g_avatar_last;
int32_t g_avatar_prev[3] = {};
DWORD g_avatar_pressed_since = 0;
bool g_dumped_moving = false, g_dumped_stuck = false;
const void* g_dumped_for = nullptr;

bool entry(int32_t id, int32_t& type, const void*& object) {
  const auto* table = *reinterpret_cast<const uint8_t* const*>(0x8515d0);
  if (!table || id <= 0) return false;
  type = *reinterpret_cast<const int32_t*>(table + id * 0xc + 4);
  object = *reinterpret_cast<const void* const*>(table + id * 0xc + 8);
  return object != nullptr;
}

bool read_pos(const void* object, int32_t out[3]) {
  __try {
    kObjectPos(object, nullptr, out);
    out[2] = int16_t(out[2]);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void note(int32_t id, int32_t type, const int32_t a[3], const int32_t b[3], uintptr_t ret, uintptr_t outer,
          int check, int result) {
  const int rise = b[2] - a[2];
  Caller& c = g_callers[(uint64_t(ret) << 32) | outer];
  ++c.rises;
  if (rise > c.max_rise) c.max_rise = rise;
  if (c.logged >= kLinesPerCaller) return;
  ++c.logged;
  const double dxy = std::hypot(double(b[0] - a[0]), double(b[1] - a[1]));
  // Camera [0x850228] +0xc4 = world position in the same units: tells which rises happened in view.
  const auto* cam = *reinterpret_cast<const uint8_t* const*>(0x850228);
  const float* cp = cam ? reinterpret_cast<const float*>(cam + 0xc4) : nullptr;
  const double dcam = cp ? std::hypot(double(b[0]) - cp[0], double(b[1]) - cp[1]) : -1.0;
  char via[160] = "";
  int len = 0;
  if (outer) len = std::snprintf(via, sizeof(via), " via 0x4c3c10 from %06x", unsigned(outer));
  if (g_move) {
    auto it = g_fallback_at.find(g_move);
    if (it != g_fallback_at.end() && GetTickCount() - it->second < 100)
      len += std::snprintf(via + len, sizeof(via) - len, " after stuck fallback");
    const int mode = *reinterpret_cast<const int16_t*>(g_move + 0x144);
    const int dir = *reinterpret_cast<const int16_t*>(g_move + 0x148);
    const int32_t npc = *reinterpret_cast<const int32_t*>(g_move + 0x100);
    std::snprintf(via + len, sizeof(via) - len, " [npc %d mode %s dir %s flags %08x]", npc, mode >= 0 && mode < 9 ? kModes[mode] : "?",
                  dir >= 0 && dir < 13 ? kDirs[dir] : "?", *reinterpret_cast<const uint32_t*>(g_move + 0xdc));
    if (g_debug_rise > 0 && rise >= g_debug_rise && *kDebugActor == -1) {
      *kDebugActor = npc;
      U9R_LOG("collision debug: npc %d (rose %d) is now the debug actor; load the save again to log its placement in %s",
              npc, rise, g_collis_path);
    }
  }
  U9R_LOG("actor height: type %d id %d rose %d by %06x%s check %d ok %d: %d,%d,%d -> %d,%d,%d (moved %.0f, camera %.0f)",
          type, id, rise, unsigned(ret), via, check, result, a[0], a[1], a[2], b[0], b[1], b[2], dxy, dcam);
}

int __fastcall place(int32_t* handle, void* edx, void* pos, void* orient, int check) {
  const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
  int32_t id = handle ? *handle : 0, type = -1;
  const void* object = nullptr;
  int32_t before[3];
  const bool track = entry(id, type, object) && type > 0 && type < 0x200 && read_pos(object, before);
  const uintptr_t outer = ret == 0x4c3c40 ? g_outer : 0;
  const int result = orig_place(handle, edx, pos, orient, check);
  int32_t after[3];
  if (track && entry(id, type, object) && read_pos(object, after)) {
    if (after[2] - before[2] >= g_min_rise) note(id, type, before, after, ret, outer, check, result);
    g_last_z[id] = after[2];  // The poll below must not report this move again.
  }
  return result;
}

void __fastcall commit(uint8_t* movement, void* edx, void* pos) {
  if (g_trace_avatar && movement == g_avatar_move) ++g_avatar_commits;
  g_moves[*reinterpret_cast<const int32_t*>(movement + 0xfc)] = {movement, GetTickCount()};
  uint8_t* const saved = g_move;
  g_move = movement;
  orig_commit(movement, edx, pos);
  g_move = saved;
}

void __cdecl note_fallback(const uint8_t* m) {
  g_fallback_at[m] = GetTickCount();
  ++g_fallbacks;
  if (g_fallbacks_logged >= 40) return;
  ++g_fallbacks_logged;
  const float* p = reinterpret_cast<const float*>(m + 0x16c);
  const float base = *reinterpret_cast<const float*>(m + 0x1f8) * *reinterpret_cast<const float*>(m + 0x638);
  U9R_LOG("stuck fallback: entry %d (+0x100 = %d) at %.1f %.1f %.1f, normal step-up %.1f, ring spacing %.1f",
          *reinterpret_cast<const int32_t*>(m + 0xfc), *reinterpret_cast<const int32_t*>(m + 0x100), p[0], p[1], p[2], base,
          *reinterpret_cast<const float*>(m + 0x198));
}

__declspec(naked) void fallback_stub() {
  __asm {
    pushad
    pushfd
    push esi
    call note_fallback
    add esp, 4
    popfd
    popad
    jmp dword ptr [orig_fallback]
  }
}

}  // namespace

void note_landing(const uint8_t* m, const float* pos, float want, float step_up, int ok, uintptr_t ret) {
  if (g_min_rise <= 0 || !ok || !pos) return;
  const float* got = reinterpret_cast<const float*>(m + 0x16c);
  const float above = got[2] - want;
  if (above < float(g_min_rise < 40 ? 40 : g_min_rise)) return;
  ++g_landings.count;
  if (above > g_landings.max) g_landings.max = above;
  if (g_landings.logged >= 40) return;
  ++g_landings.logged;
  U9R_LOG("npc landing: npc %d entry %d asked %.1f %.1f %.1f, placed %.1f %.1f %.1f (%.0f above), step-up %.1f from %06x",
          *reinterpret_cast<const int32_t*>(m + 0x100), *reinterpret_cast<const int32_t*>(m + 0xfc), pos[0], pos[1], want,
          got[0], got[1], got[2], above, step_up, unsigned(ret));
}

namespace {

int __fastcall place_keep(int32_t* handle, void* edx, void* pos, int check) {
  const uintptr_t saved = g_outer;
  g_outer = reinterpret_cast<uintptr_t>(_ReturnAddress());
  const int result = orig_place_keep(handle, edx, pos, check);
  g_outer = saved;
  return result;
}

// Normal users cannot create files in C:\; the engine's log goes next to the game instead.
HANDLE WINAPI hk_create(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                        DWORD flags, HANDLE tmpl) {
  if (name && _stricmp(name, "c:\\collis.log") == 0) name = g_collis_path;
  return next_create(name, access, share, sa, disposition, flags, tmpl);
}

void pick_debug_actor() {
  if (*kDebugActor != -1) {
    U9R_LOG("collision debug: off (was %d)", *kDebugActor);
    *kDebugActor = -1;
    return;
  }
  // Avatar = actor record 0's world object ([0x98f320] + 4).
  const auto* objects = *reinterpret_cast<const uint32_t* const*>(0x98f320);
  int32_t av[3];
  if (!objects || !objects[1] || !read_pos(reinterpret_cast<const void*>(uintptr_t(objects[1])), av)) return;
  const DWORD now = GetTickCount();
  uint8_t* best = nullptr;
  double best_d = 1e30;
  int32_t best_pos[3] = {}, best_id = 0;
  for (const auto& [id, m] : g_moves) {
    int32_t type, p[3];
    const void* object;
    if (now - m.second > 2000 || !entry(id, type, object) || uintptr_t(object) == objects[1] || !read_pos(object, p))
      continue;
    const double d = std::hypot(double(p[0] - av[0]), double(p[1] - av[1]));
    if (d < best_d) best_d = d, best = m.first, best_id = id, best_pos[0] = p[0], best_pos[1] = p[1], best_pos[2] = p[2];
  }
  if (!best) {
    U9R_LOG("collision debug: no NPC moved in the last 2 s");
    return;
  }
  *kDebugActor = *reinterpret_cast<const int32_t*>(best + 0x100);
  const float* mp = reinterpret_cast<const float*>(best + 0x16c);
  const int mode = *reinterpret_cast<const int16_t*>(best + 0x144), dir = *reinterpret_cast<const int16_t*>(best + 0x148);
  U9R_LOG("collision debug: id %d (+0x100 = %d) at %d,%d,%d, %.0f from the Avatar (%d,%d,%d); movement pos %.1f %.1f %.1f mode %s dir %s flags %08x; log %s",
          best_id, *kDebugActor, best_pos[0], best_pos[1], best_pos[2], best_d, av[0], av[1], av[2], mp[0], mp[1], mp[2],
          mode >= 0 && mode < 9 ? kModes[mode] : "?", dir >= 0 && dir < 13 ? kDirs[dir] : "?",
          *reinterpret_cast<const uint32_t*>(best + 0xdc), g_collis_path);
}

// [Debug] TraceAvatarMove (user 2026-12-21: after a fight the Avatar turns but cannot walk, also after a reload):
// makes the Avatar the engine's collision debug actor (every step result in u9r_collis.log tells a collision refusal
// from no step at all) and logs his combat state (combatant +0x220, combat mode +0x24f, strike +0x38), record flags
// +0x48, movement mode / direction / flags and whether moves are committed, each time any of them changes.
// Raw bytes of the Avatar's movement object (0x700), combatant (0x300) and record (0x13c), appended to
// u9r_avatar_dump.txt once while he walks and once while forward is held without moving, per movement object
// (a load makes a new one), to diff offline.
void dump_avatar(const char* why) {
  char path[MAX_PATH];
  GetModuleFileNameA(nullptr, path, MAX_PATH);
  if (char* slash = std::strrchr(path, '\\')) std::strcpy(slash + 1, "u9r_avatar_dump.txt");
  FILE* f = std::fopen(path, "a");
  if (!f) return;
  const auto block = [f](const char* name, const void* p, size_t size) {
    std::fprintf(f, "%s %p\n", name, p);
    if (!p) return;
    __try {
      for (size_t i = 0; i < size; i += 4) {
        if (i % 32 == 0) std::fprintf(f, "%s%04zx:", i ? "\n" : "", i);
        std::fprintf(f, " %08x", *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(p) + i));
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      std::fprintf(f, " (unreadable)");
    }
    std::fprintf(f, "\n");
  };
  const auto* combat = *reinterpret_cast<uint8_t* const* const*>(0x98f324);
  std::fprintf(f, "=== %s at tick %lu\n", why, GetTickCount());
  block("movement", g_avatar_move, 0x700);
  block("combatant", combat ? combat[0] : nullptr, 0x300);
  block("record", *reinterpret_cast<const uint8_t* const*>(0x98f31c), 0x13c);
  std::fclose(f);
  U9R_LOG("avatar move: dumped (%s) to %s", why, path);
}

void trace_avatar() {
  const DWORD now = GetTickCount();
  if (now < g_avatar_next) return;
  g_avatar_next = now + 250;
  const auto* objects = *reinterpret_cast<const uint32_t* const*>(0x98f320);
  if (!objects || !objects[1]) return;
  g_avatar_move = nullptr;
  for (const auto& [id, m] : g_moves) {
    int32_t type;
    const void* object;
    if (entry(id, type, object) && uintptr_t(object) == objects[1]) g_avatar_move = m.first;
  }
  if (g_avatar_move && *kDebugActor != *reinterpret_cast<const int32_t*>(g_avatar_move + 0x100)) {
    *kDebugActor = *reinterpret_cast<const int32_t*>(g_avatar_move + 0x100);
    U9R_LOG("avatar move: collision debug actor = %d (movement +0x100), log %s", *kDebugActor, g_collis_path);
  }
  char s[320];
  int n = 0;
  const auto* combat = *reinterpret_cast<uint8_t* const* const*>(0x98f324);
  const auto* record = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (combat && combat[0])
    n += snprintf(s + n, sizeof s - n, "combat state %d mode %d strike %d; ", *reinterpret_cast<const int*>(combat[0] + 0x220),
                  combat[0][0x24f], *reinterpret_cast<const int*>(combat[0] + 0x38));
  else
    n += snprintf(s + n, sizeof s - n, "no combatant; ");
  if (record) n += snprintf(s + n, sizeof s - n, "record flags %08x; ", *reinterpret_cast<const uint32_t*>(record + 0x48));
  if (g_avatar_move) {
    const int mode = *reinterpret_cast<const int16_t*>(g_avatar_move + 0x144), dir = *reinterpret_cast<const int16_t*>(g_avatar_move + 0x148);
    n += snprintf(s + n, sizeof s - n, "movement mode %s dir %s flags %08x; ", mode >= 0 && mode < 9 ? kModes[mode] : "?",
                  dir >= 0 && dir < 13 ? kDirs[dir] : "?", *reinterpret_cast<const uint32_t*>(g_avatar_move + 0xdc));
  } else {
    n += snprintf(s + n, sizeof s - n, "no movement object seen; ");
  }
  snprintf(s + n, sizeof s - n, "%s", g_avatar_commits ? "moves committed" : "no moves committed");
  int32_t here[3] = {};
  read_pos(reinterpret_cast<const void*>(uintptr_t(objects[1])), here);
  if (g_avatar_move != g_dumped_for) g_dumped_for = g_avatar_move, g_dumped_moving = g_dumped_stuck = false;
  const bool pressed = g_avatar_move && *reinterpret_cast<const int16_t*>(g_avatar_move + 0x148) == 1;
  const bool moved = (g_avatar_prev[0] || g_avatar_prev[1]) && (here[0] != g_avatar_prev[0] || here[1] != g_avatar_prev[1]);
  if (!pressed) g_avatar_pressed_since = 0;
  else if (!g_avatar_pressed_since) g_avatar_pressed_since = now;
  if (pressed && moved && !g_dumped_moving) g_dumped_moving = true, dump_avatar("walking");
  if (pressed && !moved && now - g_avatar_pressed_since >= 1500 && !g_dumped_stuck) g_dumped_stuck = true, dump_avatar("forward held, not moving");
  std::memcpy(g_avatar_prev, here, sizeof here);
  g_avatar_commits = 0;
  if (g_avatar_last == s) return;
  g_avatar_last = s;
  int32_t p[3] = {};
  read_pos(reinterpret_cast<const void*>(uintptr_t(objects[1])), p);
  U9R_LOG("avatar move: %s (at %d,%d,%d)", s, p[0], p[1], p[2]);
}

// NPCs already placed through the hook whose height rose since without it. Objects are looked up in
// the entry table each time: the actor records' object pointers can be stale (polling them read freed
// memory in 0x4be730).
void poll() {
  for (auto& [id, z] : g_last_z) {
    int32_t type, p[3];
    const void* object;
    if (!entry(id, type, object) || !read_pos(object, p)) continue;
    if (p[2] - z >= g_min_rise) {
      ++g_untracked;
      if (g_untracked_logged < 24) {
        ++g_untracked_logged;
        U9R_LOG("actor height: id %d rose %d outside 0x4c3c50: z %d -> %d,%d,%d", id, p[2] - z, z, p[0], p[1], p[2]);
      }
    }
    z = p[2];
  }
}

}  // namespace

void install() {
  g_min_rise = config().trace_actor_height;
  g_debug_key = config().collision_debug_key;
  g_debug_rise = config().collision_debug_rise;
  g_trace_avatar = config().trace_avatar_move;
  if (g_min_rise <= 0 && !g_debug_key && !g_debug_rise && !g_trace_avatar) return;
  if (g_min_rise <= 0) g_min_rise = 1 << 30;  // Hooks for the debug key only; no rise is that large.
  static const uint8_t k_place[] = {0x83, 0xec, 0x1c, 0x8b, 0x15, 0xd0, 0x15, 0x85, 0x00};
  static const uint8_t k_place_keep[] = {0x8b, 0x44, 0x24, 0x08, 0x83, 0xec, 0x10};
  static const uint8_t k_commit[] = {0x55, 0x8b, 0xec, 0x81, 0xec, 0xb4, 0x00, 0x00, 0x00};
  static const uint8_t k_fallback[] = {0x8b, 0x96, 0x98, 0x01, 0x00, 0x00};  // mov edx, [esi+0x198]
  if (!hook::install(0x4c3c50, k_place, &place, &orig_place, "object placement (0x4c3c50)") ||
      !hook::install(0x4c3c10, k_place_keep, &place_keep, &orig_place_keep, "object placement keep (0x4c3c10)") ||
      !hook::install(0x581680, k_commit, &commit, &orig_commit, "actor movement commit (0x581680)") ||
      !hook::install(0x57d467, k_fallback, &fallback_stub, &orig_fallback, "stuck-actor fallback (0x57d467)")) {
    g_min_rise = 0;
    return;
  }
  if (g_debug_key || g_debug_rise || g_trace_avatar) {
    GetModuleFileNameA(nullptr, g_collis_path, MAX_PATH);
    if (char* slash = std::strrchr(g_collis_path, '\\')) std::strcpy(slash + 1, "u9r_collis.log");
    next_create = reinterpret_cast<decltype(&CreateFileA)>(
        patch_iat(GetModuleHandleW(nullptr), "kernel32.dll", "CreateFileA", reinterpret_cast<void*>(&hk_create)));
    if (!next_create) g_debug_key = g_debug_rise = 0, g_trace_avatar = false;
  }
  U9R_LOG("actor height: tracing NPC rises >= %d units, collision debug key %#x", g_min_rise, g_debug_key);
}

void frame() {
  if (g_min_rise <= 0) return;
  if (g_debug_key) {
    const bool down = hotkey_held(g_debug_key);
    if (down && !g_key_was_down) pick_debug_actor();
    g_key_was_down = down;
  }
  poll();
  if (g_trace_avatar) trace_avatar();
  const DWORD now = GetTickCount();
  if (now < g_next_summary) return;
  g_next_summary = now + 30000;
  for (const auto& [key, c] : g_callers)
    U9R_LOG("actor height summary: by %06x (0x4c3c10 caller %06x): %u rises, max %d", unsigned(key >> 32),
            unsigned(uint32_t(key)), c.rises, c.max_rise);
  if (g_untracked) U9R_LOG("actor height summary: %u rises outside 0x4c3c50", g_untracked);
  if (g_fallbacks) U9R_LOG("actor height summary: %u stuck fallbacks", g_fallbacks);
  if (g_landings.count) U9R_LOG("actor height summary: %u placements landed >= 40 above the request, max %.0f", g_landings.count, g_landings.max);
}

}  // namespace u9r::actor_height
