#include "glide2x/frame_trace.h"

#include <windows.h>
#include <intrin.h>
#include <psapi.h>
#include <shlwapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>

#include "core/config.h"
#include "core/hook.h"
#include "core/iat.h"
#include "core/log.h"
#include "glide2x/activation_budget.h"
#include "glide2x/bench.h"
#include "glide2x/npc_placement.h"
#include "glide2x/game_timing.h"
#include "glide2x/pop_trace.h"

namespace u9r::frame_trace {
namespace {

// Engine phases, measured inclusive (nested zones overlap: Logic runs inside Tick).
enum Zone { kUpdate, kRender, kTick, kLogic, kSound, kSwap, kPace, kWait, kObjects, kMesh, kCamList, kZones };
const char* const kZoneNames[kZones] = {"update", "render", "tick", "logic", "sound", "swap", "pace", "wait",
                                       "objects", "mesh", "camlist"};

bool g_enabled = false;
DWORD g_main_tid = 0;
double g_ms_per_tick = 0.0;
unsigned g_active = 0;  // Bitmask of zones currently on the main thread's stack.

struct Frame {
  int64_t zone[kZones] = {};
  int tick_calls = 0;
  int last_dt = -1;  // ms the game's GameTick passed to its logic update (0x49f610).
  int wait_n = 0;
  int tris = 0, polys = 0, tex_n = 0;
  // Mesh path 0x5624e0: calls, triangles in the drawn geometry, Glide tris/polys it issued, triangles
  // our fast path drew.
  int meshes = 0, mesh_tris = 0, mesh_gtris = 0, mesh_gpolys = 0, mesh_fast = 0;
  // Vertex lighting 0x4d8d10: calls, summed return (the budget 0x4d7360 counts), total and longest
  // call, and the vertex count of the geometry in the longest call.
  int light_n = 0, light_ret = 0, light_max_verts = 0, light_deferred = 0;
  // Collision sweep and prune: 0x565800 re-sorts one object's endpoints; 0x564340 is one endpoint
  // swap (overlap test + contact add/remove). Longest 0x565800 call and its swap count.
  int sap_n = 0, swaps = 0, sap_max_swaps = 0;
  int chunk_loads = 0;  // Map chunk activations (0x570270) and their cost.
  int64_t chunk_qpc = 0;
  // Cell flush 0x5728e0, cell deactivations 0x4cb5f0 (inside it), sound manager updates 0x5351b0.
  int flush_n = 0, unload_n = 0, snd_n = 0, snd_skipped = 0;
  int64_t flush_qpc = 0, unload_qpc = 0, snd_qpc = 0;
  // Object deactivation 0x4cc800, cell terrain release 0x52c1a0, chunk destructor 0x576020.
  int objd_n = 0;
  int64_t objd_qpc = 0, terrain_qpc = 0, chunk_free_qpc = 0;
  // Synchronous resource requests 0x4e4570 (calls, calls with the worker queue empty, time).
  int res_n = 0, res_idle = 0;
  int wake_far = 0, wake_defer = 0;
  // Cell activations requested by object simulation (0x57cf11), and by time since that cell was last
  // deactivated: under 3 s, under 30 s, never in this session.
  int act_sim = 0, act_re3 = 0, act_re30 = 0, act_new = 0;
  int act_defer = 0;  // Always 0 (ActivationBudgetMs removed); the column stays for tools/frames.py.
  int region_act = 0, region_step = 0;  // Cells activated by box queries 0x573480 (inside a movement step).
  int walk_n = 0, walk_steps = 0, walk_head = 0, walk_pure = 0;
  int64_t walk_qpc = 0;
  int64_t res_qpc = 0;
  int64_t sap_qpc = 0, sap_max_qpc = 0;
  int64_t light_qpc = 0, light_max_qpc = 0;
  uint32_t tex_bytes = 0;
  int64_t tex_flush = 0, tex_create = 0;
} g_frame;

std::atomic<int> g_read_n{0}, g_open_n{0}, g_map_n{0};
std::atomic<int64_t> g_read_bytes{0}, g_read_qpc{0}, g_open_qpc{0};

HANDLE g_file = INVALID_HANDLE_VALUE;
std::string g_buf;
int64_t g_start = 0, g_last_end = 0, g_swap_start = 0;
DWORD g_last_faults = 0, g_last_gtc = 0;
unsigned g_frames = 0;
// Downloads per texture manager size class (0x5ab9e0: 14 classes, 2^4..2^17 bytes incl. mips).
uint64_t g_tex_class[18];
bool g_flushed = false;
bool g_nesting_logged = false;

int64_t now() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}

double ms(int64_t ticks) { return double(ticks) * g_ms_per_tick; }

bool on_main() { return GetCurrentThreadId() == g_main_tid; }

struct Scope {
  Zone z;
  int64_t t0;
  bool outer;
  explicit Scope(Zone zone) : z(zone), t0(now()), outer(!(g_active & (1u << zone))) { g_active |= 1u << z; }
  ~Scope() {
    if (!outer) return;  // Recursive entry: the outer scope already covers it.
    g_active &= ~(1u << z);
    g_frame.zone[z] += now() - t0;
  }
};

// Functions without stack arguments are hooked as __fastcall(ecx, edx) so ecx/edx pass through
// whether the original is __cdecl or __thiscall; the 64-bit return keeps edx:eax intact in case the
// original returns a value (the Scope destructor's QPC call would clobber it otherwise).
using PlainFn = uint64_t(__fastcall*)(void*, void*);
using LogicFn = void(__fastcall*)(void*, void*, int);
PlainFn orig_update, orig_render, orig_tick, orig_sound, orig_objects, orig_camlist;
LogicFn orig_logic;

uint64_t __fastcall hk_render(void* c, void* d) { Scope s(kRender); return orig_render(c, d); }
uint64_t __fastcall hk_tick(void* c, void* d) { Scope s(kTick); return orig_tick(c, d); }
uint64_t __fastcall hk_sound(void* c, void* d) { Scope s(kSound); return orig_sound(c, d); }
uint64_t __fastcall hk_objects(void* c, void* d) {
  uint64_t r;
  {
    Scope s(kObjects);
    r = orig_objects(c, d);
  }
  pop_trace::after_objects(c);
  return r;
}
uint64_t __fastcall hk_camlist(void* c, void* d) { Scope s(kCamList); return orig_camlist(c, d); }

// 0x4d8d10 thiscall(lighting, geometry, 8 more args), ret 0x24: relights one geometry's vertex colors;
// called from 0x4d7360 under its per-frame budget. geometry+0xa8 -> +0x10 = vertex count.
using LightFn = int(__fastcall*)(void*, void*, uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                 uint32_t, uint32_t);
LightFn orig_light;
// 0x4ca680 thiscall(map, cell x, cell y), ret 8: activates a map cell's objects (1024-unit cells;
// collision insert via 0x4cc720 -> 0x565920). Reached from chunk loads (0x570270, lazy instance
// resolution 0x4ceb30) and 0x573480. Records who asked for it and how far from the camera
// ([[0x850228]+0xbc] +0xc4 = world position).
using ChunkFn = uint64_t(__fastcall*)(void*, void*, int, int);
ChunkFn orig_chunk;
std::unordered_map<std::string, int> g_chunk_chains;
int g_chunk_dist[8];  // Chebyshev distance in cells from the camera's cell: 0..6, 7 = 7+.

// Per-object simulation calls a virtual at 0x57cf11 (call [edx+0x180], ecx = object, its position at
// +0x160 among the args) that resolves objects (0x4c4e40) and caused 68% of far cell activations.
// activation_budget.cpp's thunk records which object is asking while that call runs.
std::unordered_map<std::string, int> g_requesters;  // "vtable cam:<cells> req->cell:<cells>"
int g_requests_logged = 0;
// Endpoint bubbles (0x564540, collision_fast.cpp): calls, swaps, and bubbles of >= 1000 swaps.
uint64_t g_bubble_calls = 0, g_bubble_swaps = 0, g_long_calls = 0, g_long_swaps = 0, g_long_empty = 0;

void record_requester(int x, int y, int cx, int cy) {
  const uint8_t* o = activation_budget::requester();
  const auto* p = reinterpret_cast<const float*>(o + 0x160);
  const int ox = int(p[0]) >> 10, oy = int(p[1]) >> 10;
  const int cam_cells = std::min(std::max(std::abs(ox - cx), std::abs(oy - cy)), 99);
  const int req_cells = std::min(std::max(std::abs(x - ox), std::abs(y - oy)), 99);
  char key[64];
  std::snprintf(key, sizeof(key), "vtbl %x cam:%d req->cell:%d", *reinterpret_cast<const uint32_t*>(o), cam_cells,
                req_cells);
  ++g_requesters[key];
  if (g_requests_logged++ < 10)
    U9R_LOG("frame trace: requester %p vtbl %x pos %.0f %.0f %.0f (+0xd8 %08x +0xdc %08x) camera cell %d,%d -> cell %d,%d",
            o, *reinterpret_cast<const uint32_t*>(o), p[0], p[1], p[2], *reinterpret_cast<const uint32_t*>(o + 0xd8),
            *reinterpret_cast<const uint32_t*>(o + 0xdc), cx, cy, x, y);
}

void record_chunk(int x, int y) {
  void* frames[24];
  const USHORT n = RtlCaptureStackBackTrace(2, 24, frames, nullptr);
  std::string chain;
  int found = 0;
  for (USHORT i = 0; i < n && found < 6; ++i) {
    const auto a = uintptr_t(frames[i]);
    if (a < 0x401000 || a >= 0x740000) continue;
    char b[12];
    std::snprintf(b, sizeof(b), found ? "<%x" : "%x", unsigned(a));
    chain += b;
    ++found;
  }
  ++g_chunk_chains[chain];
  const auto* holder = *reinterpret_cast<const uint8_t* const*>(0x850228);
  const auto* cam = holder ? *reinterpret_cast<const uint8_t* const*>(holder + 0xbc) : nullptr;
  if (!cam) return;
  const int cx = int(*reinterpret_cast<const float*>(cam + 0xc4)) >> 10;
  const int cy = int(*reinterpret_cast<const float*>(cam + 0xc8)) >> 10;
  const int dx = std::abs(x - cx);
  const int dy = std::abs(y - cy);
  ++g_chunk_dist[std::min(std::max(dx, dy), 7)];
  if (activation_budget::requester()) record_requester(x, y, cx, cy);
}

std::unordered_map<uint32_t, int64_t> g_cell_unloaded;  // (x << 16 | y) -> QPC of its last deactivation.

uint32_t cell_key(int x, int y) { return uint32_t(x) << 16 | (uint32_t(y) & 0xffff); }

void record_reactivation(int x, int y) {
  if (activation_budget::requester()) ++g_frame.act_sim;
  const auto it = g_cell_unloaded.find(cell_key(x, y));
  if (it == g_cell_unloaded.end()) {
    ++g_frame.act_new;
    return;
  }
  const double age = ms(now() - it->second);
  if (age < 3000) ++g_frame.act_re3;
  else if (age < 30000) ++g_frame.act_re30;
}

// 0x573480 thiscall(map, x0, y0, x1, y1, force) ret 0x14 activates every cell under a world-space
// box (collision queries 0x566880/0x568950/0x56eab0/0x56f770, plus 0x49ed20/0x4ab330). Its callers
// are frame-pointer-less, so the chain is rebuilt from return addresses found on the stack (a value
// in .text right after a call instruction): approximate, but enough to name the caller paths.
using RegionFn = uint32_t(__fastcall*)(void*, void*, int, int, int, int, int);
RegionFn orig_region;
std::unordered_map<std::string, int> g_region_chains;  // Only calls that activated cells.

bool after_call(uint32_t a) {
  if (a < 0x401006 || a >= 0x740000) return false;
  const auto* p = reinterpret_cast<const uint8_t*>(a);
  return p[-5] == 0xe8 || (p[-2] == 0xff && (p[-1] & 0x38) == 0x10) ||
         (p[-3] == 0xff && (p[-2] & 0x38) == 0x10) || (p[-6] == 0xff && (p[-5] & 0x38) == 0x10);
}

std::string stack_chain(const uint32_t* sp, uint32_t first) {
  char b[16];
  std::snprintf(b, sizeof(b), "%x", unsigned(first));
  std::string chain = b;
  int found = 0;
  for (int i = 0; i < 160 && found < 4; ++i) {
    if (!after_call(sp[i])) continue;
    std::snprintf(b, sizeof(b), "<%x", unsigned(sp[i]));
    chain += b;
    ++found;
  }
  return chain;
}

uint32_t __fastcall hk_region(void* map, void* d, int x0, int y0, int x1, int y1, int force) {
  const int before = g_frame.chunk_loads;
  const bool in_step = activation_budget::requester() != nullptr;
  const auto* ret = static_cast<const uint32_t*>(_AddressOfReturnAddress());
  const uint32_t r = orig_region(map, d, x0, y0, x1, y1, force);
  const int n = g_frame.chunk_loads - before;
  if (n > 0) {
    g_frame.region_act += n;
    if (in_step) g_frame.region_step += n;
    g_region_chains[(in_step ? "step " : "") + stack_chain(ret + 6, *ret)] += n;
  }
  return r;
}

uint64_t __fastcall hk_chunk(void* c, void* d, int x, int y) {
  record_chunk(x, y);
  record_reactivation(x, y);
  const int64_t t0 = now();
  const uint64_t r = orig_chunk(c, d, x, y);
  ++g_frame.chunk_loads;
  g_frame.chunk_qpc += now() - t0;
  return r;
}

// 0x5728e0 fastcall(map): walks the map's dirty cells and deactivates the flagged ones (0x4cb5f0
// thiscall(map, x, y) ret 8), which runs the whole sound manager update 0x5351b0 thiscall(sound) once
// per cell when [0xad1324] != 0. Call sites are counted to tell the per-frame update from those.
using FlushFn = uint64_t(__fastcall*)(void*, void*);
FlushFn orig_flush, orig_snd;
ChunkFn orig_unload;
std::unordered_map<uint32_t, int> g_snd_callers, g_flush_callers;

// Visible cell sets (0x572d60): map +0x18 = index of the set just built, +0x1c = the previous one
// that 0x5728e0 flushes; set i = list at map+0x20+i*0xc (+4 head, node +4 next, node +0xc/+0x10 cell
// x/y); viewpoint [map+0x60] +0xe0/+0xe4.
int g_unload_dist[8];  // Deactivated cells by Chebyshev distance from the viewpoint: 0-2,3-4,5-6,7-9,10-12,13-15,16-19,20+.
int g_set_max = 0;
size_t g_private_max = 0;  // Peak process private bytes (32-bit address space budget).
uint64_t g_set_sum = 0, g_set_calls = 0;

int list_len(const uint8_t* map, int idx) {
  int n = 0;
  for (auto* node = *reinterpret_cast<uint8_t* const*>(map + 0x20 + idx * 0xc + 4); node && n < 100000;
       node = *reinterpret_cast<uint8_t* const*>(node + 4))
    ++n;
  return n;
}

void record_flush(const uint8_t* map) {
  const int cur = *reinterpret_cast<const int*>(map + 0x18), old = *reinterpret_cast<const int*>(map + 0x1c);
  const auto* vp = *reinterpret_cast<const uint8_t* const*>(map + 0x60);
  if (!vp || cur < 0 || cur > 1 || old < 0 || old > 1) return;
  const int n = list_len(map, cur);
  g_set_max = std::max(g_set_max, n);
  g_set_sum += n;
  ++g_set_calls;
  const int vx = int(*reinterpret_cast<const float*>(vp + 0xe0)) >> 10;
  const int vy = int(*reinterpret_cast<const float*>(vp + 0xe4)) >> 10;
  static const int kEdges[] = {3, 5, 7, 10, 13, 16, 20};
  for (auto* node = *reinterpret_cast<uint8_t* const*>(map + 0x20 + old * 0xc + 4); node;
       node = *reinterpret_cast<uint8_t* const*>(node + 4)) {
    const uint8_t* cell = *reinterpret_cast<uint8_t* const*>(map + 0x44) +
                          (*reinterpret_cast<const int*>(node + 0x10) * *reinterpret_cast<const int*>(map + 0x4c) +
                           *reinterpret_cast<const int*>(node + 0xc)) * 0x28;
    if (!(*reinterpret_cast<const uint32_t*>(cell + 0x1c) & 2)) continue;
    const int dist = std::max(std::abs(*reinterpret_cast<const int*>(node + 0xc) - vx),
                              std::abs(*reinterpret_cast<const int*>(node + 0x10) - vy));
    int b = 0;
    while (b < 7 && dist >= kEdges[b]) ++b;
    ++g_unload_dist[b];
  }
}

uint64_t __fastcall hk_flush(void* c, void* d) {
  ++g_flush_callers[uint32_t(uintptr_t(_ReturnAddress()))];
  record_flush(static_cast<const uint8_t*>(c));
  const int64_t t0 = now();
  const uint64_t r = orig_flush(c, d);
  ++g_frame.flush_n;
  g_frame.flush_qpc += now() - t0;
  return r;
}

uint64_t __fastcall hk_unload(void* c, void* d, int x, int y) {
  const int64_t t0 = now();
  const uint64_t r = orig_unload(c, d, x, y);
  g_cell_unloaded[cell_key(x, y)] = now();
  ++g_frame.unload_n;
  g_frame.unload_qpc += now() - t0;
  return r;
}

uint64_t __fastcall hk_snd(void* c, void* d) {
  ++g_snd_callers[uint32_t(uintptr_t(_ReturnAddress()))];
  const int64_t t0 = now();
  const uint64_t r = orig_snd(c, d);
  ++g_frame.snd_n;
  g_frame.snd_qpc += now() - t0;
  return r;
}

// 0x4cc800 thiscall(objects, record, keep), ret 8: removes one map object record from the world
// (record +0x0a = type index into [0xae7c7c], +0x14 flags). Cost per type finds the expensive ones.
using ObjDeactFn = uint64_t(__fastcall*)(void*, void*, uint8_t*, int);
ObjDeactFn orig_objd;
FlushFn orig_terrain, orig_chunk_free;
struct TypeCost {
  int n = 0;
  int64_t qpc = 0, max_qpc = 0;
  uint32_t flags = 0;
};
std::unordered_map<uint32_t, TypeCost> g_objd_types;
int g_objd_depth = 0, g_chunk_free_depth = 0;

uint64_t __fastcall hk_objd(void* c, void* d, uint8_t* rec, int keep) {
  if (g_objd_depth++) {
    const uint64_t r = orig_objd(c, d, rec, keep);
    --g_objd_depth;
    return r;
  }
  const uint32_t type = rec ? *reinterpret_cast<const uint16_t*>(rec + 0xa) : 0xffff;
  const uint32_t flags = rec ? *reinterpret_cast<const uint32_t*>(rec + 0x14) : 0;
  const int64_t t0 = now();
  const uint64_t r = orig_objd(c, d, rec, keep);
  const int64_t dt = now() - t0;
  --g_objd_depth;
  ++g_frame.objd_n;
  g_frame.objd_qpc += dt;
  TypeCost& tc = g_objd_types[type];
  ++tc.n;
  tc.qpc += dt;
  tc.flags |= flags;
  if (dt > tc.max_qpc) tc.max_qpc = dt;
  return r;
}

uint64_t __fastcall hk_terrain(void* c, void* d) {
  const int64_t t0 = now();
  const uint64_t r = orig_terrain(c, d);
  g_frame.terrain_qpc += now() - t0;
  return r;
}

uint64_t __fastcall hk_chunk_free(void* c, void* d) {
  if (g_chunk_free_depth++) {
    const uint64_t r = orig_chunk_free(c, d);
    --g_chunk_free_depth;
    return r;
  }
  const int64_t t0 = now();
  const uint64_t r = orig_chunk_free(c, d);
  --g_chunk_free_depth;
  g_frame.chunk_free_qpc += now() - t0;
  return r;
}

// 0x4e4570 thiscall(worker [0x98c754], out*, id) ret 8 queues a request on list 0x96d300 for the
// worker thread (0x4e4160) and waits INFINITE; the worker builds the result with 0x5a5cf0
// thiscall(0x131c6c8, id) ret 4. Callers go through 0x4116c0 (id 0..7999).
using ResFn = uint64_t(__fastcall*)(void*, void*, void*, int);
using ResMakeFn = uint64_t(__fastcall*)(void*, void*, int);
ResFn orig_res;
ResMakeFn orig_res_make;
std::atomic<int> g_res_make_n{0};
std::atomic<int64_t> g_res_make_qpc{0};

uint64_t __fastcall hk_res(void* c, void* d, void* out, int id) {
  if (!on_main()) return orig_res(c, d, out, id);
  ++g_frame.res_n;
  if (pop_trace::enabled()) pop_trace::note_request();
  if (!*reinterpret_cast<void* const*>(0x96d304)) ++g_frame.res_idle;
  const int64_t t0 = now();
  const uint64_t r = orig_res(c, d, out, id);
  g_frame.res_qpc += now() - t0;
  return r;
}

uint64_t __fastcall hk_res_make(void* c, void* d, int id) {
  const int64_t t0 = now();
  const uint64_t r = orig_res_make(c, d, id);
  g_res_make_qpc += now() - t0;
  ++g_res_make_n;
  return r;
}

void log_objd_types() {
  std::vector<std::pair<int64_t, uint32_t>> v;
  for (const auto& [k, tc] : g_objd_types) v.emplace_back(tc.qpc, k);
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (size_t i = 0; i < v.size() && i < 15; ++i) {
    const TypeCost& tc = g_objd_types[v[i].second];
    U9R_LOG("frame trace: object deactivation type %4u: %6d calls, %8.2f ms total, max %.3f ms, flags %08x",
            v[i].second, tc.n, ms(tc.qpc), ms(tc.max_qpc), tc.flags);
  }
}

void log_callers(const char* what, const std::unordered_map<uint32_t, int>& m) {
  std::vector<std::pair<int, uint32_t>> v;
  for (const auto& [k, n] : m) v.emplace_back(n, k);
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (size_t i = 0; i < v.size() && i < 10; ++i) U9R_LOG("frame trace: %s from %08x: %d", what, v[i].second, v[i].first);
}

void log_chunks() {
  log_callers("cell flush 0x5728e0", g_flush_callers);
  log_callers("sound update 0x5351b0", g_snd_callers);
  U9R_LOG("frame trace: peak private memory %zu MB", g_private_max >> 20);
  log_objd_types();
  U9R_LOG("frame trace: visible cell set: mean %.0f, max %d cells; flushed active cells by distance "
          "0-2 %d, 3-4 %d, 5-6 %d, 7-9 %d, 10-12 %d, 13-15 %d, 16-19 %d, 20+ %d",
          g_set_calls ? double(g_set_sum) / double(g_set_calls) : 0.0, g_set_max, g_unload_dist[0], g_unload_dist[1],
          g_unload_dist[2], g_unload_dist[3], g_unload_dist[4], g_unload_dist[5], g_unload_dist[6], g_unload_dist[7]);
  if (g_chunk_chains.empty()) return;
  U9R_LOG("frame trace: chunk activations by camera distance (cells 0..6, 7+): %d %d %d %d %d %d %d %d",
          g_chunk_dist[0], g_chunk_dist[1], g_chunk_dist[2], g_chunk_dist[3], g_chunk_dist[4], g_chunk_dist[5],
          g_chunk_dist[6], g_chunk_dist[7]);
  std::vector<std::pair<int, std::string>> v;
  for (const auto& [k, n] : g_chunk_chains) v.emplace_back(n, k);
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (size_t i = 0; i < v.size() && i < 12; ++i) U9R_LOG("  %6d  %s", v[i].first, v[i].second.c_str());
  v.clear();
  for (const auto& [k, n] : g_requesters) v.emplace_back(n, k);
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  U9R_LOG("frame trace: endpoint bubbles %llu (%llu swaps); >= 1000 swaps: %llu calls, %llu swaps, %llu with no contacts",
          g_bubble_calls, g_bubble_swaps, g_long_calls, g_long_swaps, g_long_empty);
  U9R_LOG("frame trace: 0x57cf11 requesters (cells from camera, requester to activated cell):");
  for (size_t i = 0; i < v.size() && i < 16; ++i) U9R_LOG("  %6d  %s", v[i].first, v[i].second.c_str());
  v.clear();
  for (const auto& [k, n] : g_region_chains) v.emplace_back(n, k);
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  U9R_LOG("frame trace: cells activated by box queries 0x573480 (caller < stack return addresses):");
  for (size_t i = 0; i < v.size() && i < 16; ++i) U9R_LOG("  %6d  %s", v[i].first, v[i].second.c_str());
}

using SapMoveFn = uint64_t(__fastcall*)(void*, void*);
using SapSwapFn = uint64_t(__fastcall*)(void*, void*, uint32_t);
SapMoveFn orig_sap_move;
SapSwapFn orig_sap_swap;
int g_sap_depth = 0;

uint64_t __fastcall hk_sap_swap(void* c, void* d, uint32_t a) {
  ++g_frame.swaps;
  return orig_sap_swap(c, d, a);
}

uint64_t __fastcall hk_sap_move(void* c, void* d) {
  if (g_sap_depth++) {
    const uint64_t r = orig_sap_move(c, d);
    --g_sap_depth;
    return r;
  }
  const int swaps0 = g_frame.swaps;
  const int64_t t0 = now();
  const uint64_t r = orig_sap_move(c, d);
  const int64_t dt = now() - t0;
  --g_sap_depth;
  ++g_frame.sap_n;
  g_frame.sap_qpc += dt;
  if (dt > g_frame.sap_max_qpc) {
    g_frame.sap_max_qpc = dt;
    g_frame.sap_max_swaps = g_frame.swaps - swaps0;
  }
  return r;
}

int __fastcall hk_light(void* c, void* d, uint8_t* geo, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6,
                        uint32_t a7, uint32_t a8, uint32_t a9) {
  static bool logged = false;
  if (!logged) {
    logged = true;
    const auto* m = static_cast<const uint8_t*>(c);
    U9R_LOG("frame trace: lighting %p interval(+0x40)=%u budget(+0x8c)=%d frame(+0x78)=%u", c,
            *reinterpret_cast<const uint32_t*>(m + 0x40), *reinterpret_cast<const int*>(m + 0x8c),
            *reinterpret_cast<const uint32_t*>(m + 0x78));
  }
  const int64_t t0 = now();
  const int r = orig_light(c, d, geo, a2, a3, a4, a5, a6, a7, a8, a9);
  const int64_t dt = now() - t0;
  ++g_frame.light_n;
  g_frame.light_ret += r;
  g_frame.light_qpc += dt;
  if (dt > g_frame.light_max_qpc) {
    g_frame.light_max_qpc = dt;
    const uint8_t* g = geo ? *reinterpret_cast<uint8_t* const*>(geo + 0xa8) : nullptr;
    g_frame.light_max_verts = g ? *reinterpret_cast<const int*>(g + 0x10) : -1;
  }
  return r;
}

// Sampling profiler for long logic steps (world chunk loads cost 16-28 ms inside 0x49f610): while
// logic has run for more than kSampleAfterMs, a thread suspends the main thread about every
// millisecond and records EIP plus the EBP-chain return addresses (u9.exe keeps frame pointers).
// Output: <game>\u9r_samples.csv, one row per sample, mapped to functions offline.
// Whole frames are sampled too once [Debug] TraceSampleAfterMs have passed since the frame's update
// began, inside or after it; 0 profiles every frame.
constexpr double kSampleAfterMs = 4.0;
constexpr int kStackDepth = 32;
std::atomic<int64_t> g_logic_start{0};
std::atomic<int64_t> g_frame_start{0};
// [Debug] TraceStartup = seconds: every 1 ms sample of the main thread from DllMain on, whatever it is
// doing (startup has no timed frames); frame_ms = ms since glide2x.dll loaded.
std::atomic<int64_t> g_startup_t0{0};
int64_t g_startup_end = 0;
std::atomic<bool> g_sampler_run{false};
std::mutex g_samples_mutex;
std::string g_samples;

uint64_t __fastcall hk_update(void* c, void* d) {
  Scope s(kUpdate);
  g_frame_start = s.t0;
  return orig_update(c, d);
}

void __fastcall hk_logic(void* c, void* d, int dt_ms) {
  ++g_frame.tick_calls;
  g_frame.last_dt = dt_ms;
  Scope s(kLogic);
  g_logic_start = s.t0;
  orig_logic(c, d, dt_ms);
  g_logic_start = 0;
}

// No allocation here: the target thread is suspended and may hold the heap lock.
int walk_stack(const CONTEXT& ctx, uint32_t* out, int max) {
  int n = 0;
  out[n++] = ctx.Eip;
  uint32_t ebp = ctx.Ebp;
  __try {
    while (n < max && ebp >= ctx.Esp && ebp < ctx.Esp + (1u << 20) && (ebp & 3) == 0) {
      const uint32_t* frame = reinterpret_cast<const uint32_t*>(uintptr_t(ebp));
      uint32_t ret = frame[1], next = frame[0];
      if (ret < 0x10000) break;  // Not a frame.
      out[n++] = ret;  // System DLLs keep frame pointers on x86, so the chain continues through them.
      if (next <= ebp) break;
      ebp = next;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return n;
}

DWORD WINAPI sampler(void*) {
  HANDLE thread = nullptr;
  DWORD thread_id = 0;
  uint32_t stack[kStackDepth];
  while (g_sampler_run) {
    Sleep(1);
    int64_t start = g_logic_start;
    std::atomic<int64_t>* source = &g_logic_start;
    if (g_startup_end && now() < g_startup_end) {
      start = g_startup_t0;
      source = &g_startup_t0;
    } else if (!start || ms(now() - start) < kSampleAfterMs) {
      start = g_frame_start;
      source = &g_frame_start;
      if (!start || ms(now() - start) < config().trace_sample_after_ms) continue;
    }
    if (thread_id != g_main_tid) {
      if (thread) CloseHandle(thread);
      thread_id = g_main_tid;
      thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, thread_id);
      if (!thread) continue;
    }
    if (SuspendThread(thread) == DWORD(-1)) continue;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    int n = GetThreadContext(thread, &ctx) ? walk_stack(ctx, stack, kStackDepth) : 0;
    const double elapsed = ms(now() - start);
    const unsigned zones = g_active;  // Read while suspended: the main thread is not changing it.
    ResumeThread(thread);
    if (!n || *source != start) continue;
    char line[32 + kStackDepth * 10];
    int len = std::snprintf(line, sizeof(line), "%u,%.2f,%x", g_frames, elapsed, zones);
    for (int i = 0; i < n; ++i) len += std::snprintf(line + len, sizeof(line) - len, ",%x", stack[i]);
    std::lock_guard lock(g_samples_mutex);
    g_samples += line;
    g_samples += '\n';
  }
  if (thread) CloseHandle(thread);
  return 0;
}

decltype(&ReadFile) next_read;
decltype(&CreateFileA) next_create;
decltype(&MapViewOfFile) next_map;
decltype(&MapViewOfFileEx) next_map_ex;
decltype(&WaitForSingleObject) next_wait;
decltype(&Sleep) next_sleep;

struct FileReads {
  std::string path;
  uint64_t bytes = 0, calls = 0;
};
std::mutex g_reads_mutex;
std::unordered_map<HANDLE, FileReads> g_reads;

void count_file_read(HANDLE h, DWORD n) {
  std::lock_guard lock(g_reads_mutex);
  FileReads& f = g_reads[h];
  if (f.path.empty()) {
    char path[MAX_PATH] = "?";
    GetFinalPathNameByHandleA(h, path, MAX_PATH, FILE_NAME_NORMALIZED);
    const char* slash = std::strrchr(path, '\\');
    f.path = slash ? slash + 1 : path;
  }
  f.bytes += n;
  ++f.calls;
}

// "#mod,name,base,size" rows let tools/samples.py attribute addresses outside u9.exe.
void write_module_list() {
  HMODULE mods[512];
  DWORD bytes = 0;
  if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes)) return;
  std::string out;
  char line[MAX_PATH + 48];
  for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 512; ++i) {
    char path[MAX_PATH];
    MODULEINFO mi{};
    if (!GetModuleBaseNameA(GetCurrentProcess(), mods[i], path, MAX_PATH) ||
        !GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi)))
      continue;
    std::snprintf(line, sizeof(line), "#mod,%s,%x,%lx\n", path, unsigned(uintptr_t(mi.lpBaseOfDll)), mi.SizeOfImage);
    out += line;
  }
  std::unique_lock lock(g_samples_mutex, std::try_to_lock);
  if (lock) g_samples += out;
}

// Also runs from DLL_PROCESS_DETACH, where a terminated reader thread may still own the mutex.
void log_file_reads() {
  std::unique_lock lock(g_reads_mutex, std::try_to_lock);
  if (!lock) return;
  std::vector<const FileReads*> v;
  for (auto& [h, f] : g_reads) v.push_back(&f);
  std::sort(v.begin(), v.end(), [](auto* a, auto* b) { return a->bytes > b->bytes; });
  std::string out;
  char line[200];
  for (size_t i = 0; i < v.size() && i < 20; ++i) {
    std::snprintf(line, sizeof(line), "\n  %8.1f MB %8llu reads  %s", v[i]->bytes / 1048576.0,
                  static_cast<unsigned long long>(v[i]->calls), v[i]->path.c_str());
    out += line;
  }
  U9R_LOG("frame trace: ReadFile totals by file (frame %u):%s", g_frames, out.c_str());
  out.clear();
  for (int c = 4; c < 18; ++c) {
    std::snprintf(line, sizeof(line), " 2^%d:%llu", c, static_cast<unsigned long long>(g_tex_class[c]));
    out += line;
  }
  U9R_LOG("frame trace: texture downloads by size class:%s", out.c_str());
}

// M7 voice investigation: who reads Speech.flx (u9.exe return addresses), first 20 reads.
std::atomic<HANDLE> g_speech_file{nullptr};
std::atomic<int> g_speech_reads{0};

void log_speech_read(DWORD n) {
  if (g_speech_reads++ >= 20) return;
  void* frames[32];
  const USHORT k = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
  std::string st;
  char part[16];
  for (USHORT i = 0, shown = 0; i < k && shown < 12; ++i) {
    const auto a = reinterpret_cast<uintptr_t>(frames[i]);
    if (a < 0x401000 || a >= 0x740000) continue;
    std::snprintf(part, sizeof(part), " %08x", unsigned(a));
    st += part;
    ++shown;
  }
  U9R_LOG("frame trace: Speech.flx read %lu bytes (frame %u, %s thread %lu), stack%s", static_cast<unsigned long>(n),
          g_frames, on_main() ? "main" : "other", GetCurrentThreadId(), st.c_str());
}

BOOL WINAPI hk_read(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov) {
  if (h == g_speech_file.load()) log_speech_read(n);
  int64_t t0 = now();
  BOOL r = next_read(h, buf, n, got, ov);
  const int64_t took = now() - t0;
  g_read_qpc += took;
  if (ms(took) > 5.0) {
    char path[MAX_PATH] = "?";
    GetFinalPathNameByHandleA(h, path, MAX_PATH, FILE_NAME_NORMALIZED);
    U9R_LOG("frame trace: slow ReadFile %.1f ms, %lu bytes, %s (frame %u, %s thread)", ms(took),
            static_cast<unsigned long>(n), path, g_frames, on_main() ? "main" : "other");
  }
  ++g_read_n;
  g_read_bytes += n;
  count_file_read(h, n);
  return r;
}

HANDLE WINAPI hk_create(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                        HANDLE tmpl) {
  int64_t t0 = now();
  HANDLE r = next_create(name, access, share, sa, disp, flags, tmpl);
  if (name && r != INVALID_HANDLE_VALUE && StrStrIA(name, "speech.flx")) {
    g_speech_file = r;
    U9R_LOG("frame trace: Speech.flx opened (handle %p, frame %u)", r, g_frames);
  }
  g_open_qpc += now() - t0;
  ++g_open_n;
  return r;
}

LPVOID WINAPI hk_map(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T n) {
  ++g_map_n;
  return next_map(h, access, hi, lo, n);
}

LPVOID WINAPI hk_map_ex(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T n, LPVOID base) {
  ++g_map_n;
  return next_map_ex(h, access, hi, lo, n, base);
}

// The main thread waits with INFINITE on the game's worker threads (0x4e3870, 0x4e4020).
DWORD WINAPI hk_wait(HANDLE h, DWORD timeout) {
  if (!on_main()) return next_wait(h, timeout);
  ++g_frame.wait_n;
  Scope s(kWait);
  return next_wait(h, timeout);
}

void WINAPI hk_sleep(DWORD t) {
  if (!on_main()) return next_sleep(t);
  ++g_frame.wait_n;
  Scope s(kWait);
  next_sleep(t);
}

template <class F>
void iat(HMODULE exe, const char* func, F hook, F* next) {
  *next = reinterpret_cast<F>(patch_iat(exe, "KERNEL32.DLL", func, reinterpret_cast<void*>(hook)));
  if (!*next) U9R_LOG("frame trace: u9.exe does not import %s", func);
}

HANDLE g_sample_file = INVALID_HANDLE_VALUE;

void flush() {
  DWORD written;
  if (g_sample_file != INVALID_HANDLE_VALUE) {
    std::string samples;
    {
      std::lock_guard lock(g_samples_mutex);
      samples.swap(g_samples);
    }
    if (!samples.empty()) WriteFile(g_sample_file, samples.data(), DWORD(samples.size()), &written, nullptr);
  }
  if (g_file == INVALID_HANDLE_VALUE || g_buf.empty()) return;
  WriteFile(g_file, g_buf.data(), DWORD(g_buf.size()), &written, nullptr);
  g_buf.clear();
  g_flushed = true;
}

HANDLE create_in_game_dir(const wchar_t* name) {
  wchar_t path[MAX_PATH];
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (wchar_t* slash = wcsrchr(path, L'\\')) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), name);
  return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
}

void open_file() {
  g_sample_file = create_in_game_dir(L"u9r_samples.csv");
  if (g_sample_file != INVALID_HANDLE_VALUE) {
    static const char kHeader[] = "frame,frame_ms,zones,eip,callers...\n";
    DWORD written;
    WriteFile(g_sample_file, kHeader, DWORD(sizeof(kHeader) - 1), &written, nullptr);
  }
  wchar_t path[MAX_PATH];
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (wchar_t* slash = wcsrchr(path, L'\\')) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"u9r_frames.csv");
  g_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (g_file == INVALID_HANDLE_VALUE) {
    U9R_LOG("frame trace: cannot create %ls (%lu)", path, GetLastError());
    return;
  }
  U9R_LOG("frame trace: writing %ls", path);
  g_buf =
      "frame,t_ms,interval_ms,update_ms,render_ms,tick_ms,logic_ms,sound_ms,swap_ms,pace_ms,wait_ms,wait_n,"
      "ticks,game_dt,gtc_delta,faults,read_n,read_kb,read_ms,open_n,open_ms,map_n,tris,polys,tex_n,tex_kb,"
      "tex_flush_ms,tex_create_ms,marker,flushed,objects_ms,mesh_ms,camlist_ms,meshes,mesh_tris,mesh_gtris,"
      "mesh_gpolys,mesh_fast,light_n,light_ret,light_ms,light_max_ms,light_max_verts,light_deferred,sap_n,sap_ms,sap_max_ms,sap_max_swaps,swaps,chunk_loads,chunk_ms,"
      "flush_n,flush_ms,unload_n,unload_ms,snd_n,snd_ms,snd_skipped,objd_n,objd_ms,terrain_ms,chunk_free_ms,"
      "res_n,res_idle,res_ms,res_make_n,res_make_ms,wake_far,wake_defer,act_sim,act_re3,act_re30,act_new,act_defer,region_act,region_step,walk_n,walk_ms,walk_steps,walk_head,walk_pure\n";
}

DWORD page_faults() {
  PROCESS_MEMORY_COUNTERS pmc{sizeof(pmc)};
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;
  g_private_max = std::max<size_t>(g_private_max, pmc.PagefileUsage);
  return pmc.PageFaultCount;
}

}  // namespace

bool enabled() { return g_enabled; }

void install() {
  if (!config().trace_frames) return;
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  g_ms_per_tick = 1000.0 / double(f.QuadPart);
  g_main_tid = GetCurrentThreadId();
  if (config().trace_startup_s > 0) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_startup_t0 = now();
    g_startup_end = g_startup_t0 + int64_t(config().trace_startup_s) * f.QuadPart;
    U9R_LOG("frame trace: sampling the main thread for the first %d s", config().trace_startup_s);
  }

  // Prologue bytes guard against other u9.exe builds; see docs/RE_NOTES.md (M4 frame loop).
  static const uint8_t k_update[] = {0x6a, 0xff, 0x68, 0x91, 0xad, 0x72, 0x00};
  static const uint8_t k_render[] = {0x55, 0x8b, 0xec, 0x51, 0x89, 0x4d, 0xfc};
  static const uint8_t k_tick[] = {0x55, 0x8b, 0xec, 0x83, 0xec, 0x08};
  static const uint8_t k_logic[] = {0x55, 0x8b, 0xec, 0x83, 0xec, 0x3c};
  static const uint8_t k_sound[] = {0x8b, 0x0d, 0x48, 0xa2, 0xae, 0x00};
  hook::install(0x497780, k_update, &hk_update, &orig_update, "frame update (0x497780)");
  hook::install(0x4a09f0, k_render, &hk_render, &orig_render, "frame render (0x4a09f0)");
  if (!game_timing::active()) hook::install(0x49cef0, k_tick, &hk_tick, &orig_tick, "GameTick (0x49cef0)");
  hook::install(0x49f610, k_logic, &hk_logic, &orig_logic, "game logic (0x49f610)");
  hook::install(0x585540, k_sound, &hk_sound, &orig_sound, "0x585540");
  // Render breakdown, see docs/RE_NOTES.md (Mesh pipeline).
  static const uint8_t k_objects[] = {0x55, 0x8b, 0xec, 0x83, 0xec, 0x58, 0x53};
  static const uint8_t k_camlist[] = {0x53, 0x8b, 0xd9, 0x56, 0x8b, 0xb3, 0x34, 0x01};
  hook::install(0x55fb40, k_objects, &hk_objects, &orig_objects, "Camera::DrawObjects (0x55fb40)");
  hook::install(0x55fae0, k_camlist, &hk_camlist, &orig_camlist, "camera list draw (0x55fae0)");
  static const uint8_t k_light[] = {0x53, 0x8b, 0x5c, 0x24, 0x08, 0x56, 0x57};
  hook::install(0x4d8d10, k_light, &hk_light, &orig_light, "vertex lighting (0x4d8d10)");
  static const uint8_t k_sap_move[] = {0x51, 0x8b, 0x51, 0x4c, 0x53};
  static const uint8_t k_sap_swap[] = {0x6a, 0xff, 0x68, 0x6b, 0x14, 0x73, 0x00};
  static const uint8_t k_chunk[] = {0x55, 0x8b, 0xec, 0x83, 0xec, 0x3c};
  hook::install(0x4ca680, k_chunk, &hk_chunk, &orig_chunk, "cell activation (0x4ca680)");
  static const uint8_t k_region[] = {0x8b, 0x44, 0x24, 0x0c, 0x53};
  hook::install(0x573480, k_region, &hk_region, &orig_region, "cell box activation (0x573480)");
  static const uint8_t k_flush[] = {0x53, 0x55, 0x56, 0x57, 0x8b, 0xe9};
  static const uint8_t k_unload[] = {0x55, 0x8b, 0xec, 0x83, 0xec, 0x24};
  static const uint8_t k_snd[] = {0x53, 0x56, 0x57, 0x8b, 0xf9, 0x80, 0x3f, 0x00};
  hook::install(0x5728e0, k_flush, &hk_flush, &orig_flush, "cell flush (0x5728e0)");
  hook::install(0x4cb5f0, k_unload, &hk_unload, &orig_unload, "cell deactivation (0x4cb5f0)");
  hook::install(0x5351b0, k_snd, &hk_snd, &orig_snd, "sound update (0x5351b0)");
  static const uint8_t k_objd[] = {0x55, 0x8b, 0xec, 0x6a, 0xff, 0x68, 0x69, 0xc8, 0x72, 0x00};
  static const uint8_t k_terrain[] = {0x83, 0xec, 0x0c, 0x53, 0x55, 0x8b, 0xd9};
  static const uint8_t k_chunk_free[] = {0x6a, 0xff, 0x68, 0x7b, 0x18, 0x73, 0x00};
  hook::install(0x4cc800, k_objd, &hk_objd, &orig_objd, "object deactivation (0x4cc800)");
  hook::install(0x52c1a0, k_terrain, &hk_terrain, &orig_terrain, "cell terrain release (0x52c1a0)");
  hook::install(0x576020, k_chunk_free, &hk_chunk_free, &orig_chunk_free, "chunk destructor (0x576020)");
  static const uint8_t k_res[] = {0x51, 0x53, 0x55, 0x8b, 0x6c, 0x24, 0x10};
  static const uint8_t k_res_make[] = {0x6a, 0xff, 0x68, 0x3b, 0x1f, 0x73, 0x00};
  hook::install(0x4e4570, k_res, &hk_res, &orig_res, "resource request (0x4e4570)");
  hook::install(0x5a5cf0, k_res_make, &hk_res_make, &orig_res_make, "resource build (0x5a5cf0)");
  hook::install(0x565800, k_sap_move, &hk_sap_move, &orig_sap_move, "collision endpoint sort (0x565800)");
  hook::install(0x564340, k_sap_swap, &hk_sap_swap, &orig_sap_swap, "collision endpoint swap (0x564340)");

  HMODULE exe = GetModuleHandleW(nullptr);
  iat(exe, "ReadFile", &hk_read, &next_read);
  iat(exe, "CreateFileA", &hk_create, &next_create);
  iat(exe, "MapViewOfFile", &hk_map, &next_map);
  iat(exe, "MapViewOfFileEx", &hk_map_ex, &next_map_ex);
  iat(exe, "WaitForSingleObject", &hk_wait, &next_wait);
  iat(exe, "Sleep", &hk_sleep, &next_sleep);
  g_enabled = true;
  g_sampler_run = true;
  if (HANDLE t = CreateThread(nullptr, 0, sampler, nullptr, 0, nullptr)) {
    SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL);
    CloseHandle(t);
  }
}

int64_t g_mesh_t0 = 0;

void mesh_begin(int geometry_tris) {
  ++g_frame.meshes;
  g_frame.mesh_tris += geometry_tris;
  g_active |= 1u << kMesh;
  g_mesh_t0 = now();
}

void mesh_end() {
  g_frame.zone[kMesh] += now() - g_mesh_t0;
  g_active &= ~(1u << kMesh);
}

void count_fast_tri() { ++g_frame.mesh_fast; }
int swap_count() { return g_frame.swaps; }
void add_bubble(int swaps, bool no_contacts) {
  ++g_bubble_calls;
  g_bubble_swaps += swaps;
  if (swaps >= 1000) {
    ++g_long_calls;
    g_long_swaps += swaps;
    if (no_contacts) ++g_long_empty;
  }
}
void add_walk(int steps, int head_steps, int pure_steps, int64_t qpc) {
  ++g_frame.walk_n;
  g_frame.walk_steps += steps;
  g_frame.walk_head += head_steps;
  g_frame.walk_pure += pure_steps;
  g_frame.walk_qpc += qpc;
}
void count_light_deferred() { ++g_frame.light_deferred; }
void count_sound_pump_skipped() { ++g_frame.snd_skipped; }

void count_wake(bool deferred) { ++(deferred ? g_frame.wake_defer : g_frame.wake_far); }

void count_tri() {
  ++g_frame.tris;
  if (g_active & (1u << kMesh)) ++g_frame.mesh_gtris;
}
void count_poly() {
  ++g_frame.polys;
  if (g_active & (1u << kMesh)) ++g_frame.mesh_gpolys;
}

void count_tex_download(uint32_t bytes) {
  ++g_frame.tex_n;
  g_frame.tex_bytes += bytes;
  int c = 4;
  while (c < 17 && (1u << c) < bytes) ++c;
  ++g_tex_class[c];
}

void add_tex_time(int64_t flush_qpc, int64_t create_qpc) {
  g_frame.tex_flush += flush_qpc;
  g_frame.tex_create += create_qpc;
}

void add_pace(int64_t ticks) { g_frame.zone[kPace] += ticks; }

void swap_begin() {
  if (!g_enabled) return;
  g_main_tid = GetCurrentThreadId();
  if (!g_nesting_logged) {
    g_nesting_logged = true;
    std::string zones;
    for (int z = 0; z < kZones; ++z) {
      if (g_active & (1u << z)) zones += std::string(" ") + kZoneNames[z];
    }
    U9R_LOG("frame trace: grBufferSwap runs inside:%s", zones.empty() ? " (none)" : zones.c_str());
  }
  g_swap_start = now();
}

void swap_end() {
  npc_placement::on_frame();
  if (!g_enabled) return;
  const int64_t t = now();
  g_frame.zone[kSwap] += t - g_swap_start;
  if (!g_last_end) {
    open_file();
    g_start = g_last_end = t;
    g_last_faults = page_faults();
    g_last_gtc = GetTickCount();
    g_frame = Frame{};
    return;
  }
  const DWORD faults = page_faults(), gtc = GetTickCount();
  const Frame& f = g_frame;
  char line[1024];
  std::snprintf(line, sizeof(line),
                "%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%lu,%lu,%d,%lld,%.3f,%d,%.3f,%d,%d,%d,"
                "%d,%u,%.3f,%.3f,%d,%d,%.3f,%.3f,%.3f,%d,%d,%d,%d,%d,%d,%d,%.3f,%.3f,%d,%d,%d,%.3f,%.3f,%d,%d,%d,%.3f,"
                "%d,%.3f,%d,%.3f,%d,%.3f,%d,%d,%.3f,%.3f,%.3f,%d,%d,%.3f,%d,%.3f,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%.3f,%d,%d,%d\n",
                g_frames, ms(t - g_start), ms(t - g_last_end), ms(f.zone[kUpdate]), ms(f.zone[kRender]),
                ms(f.zone[kTick]), ms(f.zone[kLogic]), ms(f.zone[kSound]), ms(f.zone[kSwap]),
                ms(f.zone[kPace]), ms(f.zone[kWait]), f.wait_n, f.tick_calls, f.last_dt,
                static_cast<unsigned long>(gtc - g_last_gtc), static_cast<unsigned long>(faults - g_last_faults),
                g_read_n.exchange(0), static_cast<long long>(g_read_bytes.exchange(0) / 1024),
                ms(g_read_qpc.exchange(0)), g_open_n.exchange(0), ms(g_open_qpc.exchange(0)), g_map_n.exchange(0),
                f.tris, f.polys, f.tex_n, f.tex_bytes / 1024, ms(f.tex_flush), ms(f.tex_create), bench::active() ? bench::phase() : (GetAsyncKeyState(VK_F8) & 0x8000) ? 1 : 0,
                g_flushed ? 1 : 0, ms(f.zone[kObjects]), ms(f.zone[kMesh]), ms(f.zone[kCamList]), f.meshes,
                f.mesh_tris, f.mesh_gtris, f.mesh_gpolys, f.mesh_fast, f.light_n, f.light_ret, ms(f.light_qpc),
                ms(f.light_max_qpc), f.light_max_verts, f.light_deferred, f.sap_n, ms(f.sap_qpc),
                ms(f.sap_max_qpc), f.sap_max_swaps, f.swaps, f.chunk_loads, ms(f.chunk_qpc),
                f.flush_n, ms(f.flush_qpc), f.unload_n, ms(f.unload_qpc), f.snd_n, ms(f.snd_qpc), f.snd_skipped, f.objd_n,
                ms(f.objd_qpc), ms(f.terrain_qpc), ms(f.chunk_free_qpc), f.res_n, f.res_idle,
                ms(f.res_qpc), g_res_make_n.exchange(0), ms(g_res_make_qpc.exchange(0)), f.wake_far,
                f.wake_defer, f.act_sim, f.act_re3, f.act_re30, f.act_new, f.act_defer, f.region_act, f.region_step, f.walk_n, ms(f.walk_qpc), f.walk_steps, f.walk_head, f.walk_pure);
  g_buf += line;
  g_flushed = false;
  ++g_frames;
  g_last_end = t;
  g_last_faults = faults;
  g_last_gtc = gtc;
  const int meshes = f.meshes;
  g_frame = Frame{};
  if (g_frames % 512 == 0) flush();
  if (g_frames % 1800 == 0) log_file_reads(), write_module_list(), log_chunks();
  bench::on_frame(meshes);
}

void shutdown() {
  log_chunks();
  g_sampler_run = false;
  log_file_reads();
  flush();
}

}  // namespace u9r::frame_trace
