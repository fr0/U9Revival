#include "glide2x/music.h"

#include <windows.h>

#include <intrin.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"

// Music manager [0xad1324]: node list head +0x9c, nodes linked by +4, sorted by priority +0xc (lower =
// stronger). Node: +8 requester id, +0xc priority, +0x10 stream (0 = none: dormant, or faded out and
// freed by the fade pump 0x536970), +0x14 track (music.flx index), +0x28 active/fading in, +0x29 delete
// after fade. A track only restarts from its beginning when a stream is built: 0x539d50, or inline in
// StopMusic (0x539ac5..0x539bcb) when the next node has another track and no stream. StopMusic gives
// a playing stream to the next node when it has the same track (branch ending at 0x539a5e): it continues.
// Combat music 0x4fa9f0 fastcall(cm = [0x98f324]), once per frame: level +0x1014 = max over the
// Avatar's enemies (A = cm[0], slot array A+0x118, count A+0x11c) that have +0x44 set and are within
// 750 units; track per level at 0x78b3f4 + level x 8; level 0 with enemies still listed starts a
// 7000 ms linger (+0x101c, GetTickCount deltas) before StopMusic(3000).
namespace u9r::music {
namespace {

using PlayFn = int(__fastcall*)(void* mgr, void*, int id, int prio, int track, int fade);
using StopFn = int(__fastcall*)(void* mgr, void*, int id, int fade);
using StreamFn = void*(__fastcall*)(void* mgr, void*, int id, int prio, int track, int fade);
using CombatFn = void(__fastcall*)(int* cm);

// 0x54f850 thiscall(runner, obj, trigType, eventArg) ret 0xc: trigger script interpreter.
using ScriptFn = int(__fastcall*)(void* runner, void*, uintptr_t obj, int type, int arg);

PlayFn g_orig_play;
StopFn g_orig_stop;
StreamFn g_orig_stream;
CombatFn g_orig_combat;
ScriptFn g_orig_script;

// Innermost running trigger script (scripts can nest), for the music requests it makes.
struct Script {
  uintptr_t obj, ret;
  int type, arg;
};
Script g_scripts[8];
int g_depth = 0;

// Return addresses into u9.exe .text on the stack: tells a per-frame region check from a cell
// activation (0x4ca66a path) or deactivation (0x4cb72e path).
void stack_chain(char* out, size_t size) {
  int n = 0, len = 0;
  out[0] = 0;
  const auto* sp = reinterpret_cast<const uint32_t*>(_AddressOfReturnAddress());
  __try {
    for (int i = 0; i < 400 && n < 14; ++i)
      if (sp[i] >= 0x401000 && sp[i] < 0x740000) {
        len += std::snprintf(out + len, size - len, " %06x", sp[i]);
        ++n;
      }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

void log_context() {
  char chain[200];
  stack_chain(chain, sizeof(chain));
  if (g_depth > 0) {
    const Script& s = g_scripts[g_depth - 1];
    uint16_t type = 0;
    __try {
      if (s.obj >= 0x10000) type = *reinterpret_cast<const uint16_t*>(s.obj + 10);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    U9R_LOG("music:   script obj %08x (type 0x%x) trigType %d arg %d called from %06x; stack%s", unsigned(s.obj), type,
            s.type, s.arg, unsigned(s.ret), chain);
  } else {
    U9R_LOG("music:   stack%s", chain);
  }
}

int __fastcall script(void* runner, void*, uintptr_t obj, int type, int arg) {
  const bool push = g_depth < int(std::size(g_scripts));
  if (push) g_scripts[g_depth++] = {obj, reinterpret_cast<uintptr_t>(_ReturnAddress()), type, arg};
  const int rc = g_orig_script(runner, nullptr, obj, type, arg);
  if (push) --g_depth;
  return rc;
}

const char* source(uintptr_t ret) {
  switch (ret) {
    case 0x54fe3c:
    case 0x54fe77:
      return "area trigger";
    case 0x4fac55:
    case 0x4fabd8:
    case 0x4fac03:
    case 0x4fac2c:
      return "combat";
    case 0x62094f:
    case 0x620149:
      return "conversation";
    case 0x5356cf:
      return "save load";
  }
  return "other";
}

uint8_t* entry_object(int id) {
  auto* table = *reinterpret_cast<uint8_t**>(0x8515d0);
  return table && id > 0 ? *reinterpret_cast<uint8_t**>(table + id * 0xc + 8) : nullptr;
}

// 0x4be730 thiscall(object, out) returns {int x, int y, int16 z} (same reader as quest_trace).
bool position(int id, int* p) {
  __try {
    uint8_t* obj = entry_object(id);
    if (!obj) return false;
    uint8_t out[32] = {};
    using PosFn = const uint8_t*(__fastcall*)(void*, void*, void*);
    const uint8_t* r = reinterpret_cast<PosFn>(0x4be730)(obj, nullptr, out);
    p[0] = *reinterpret_cast<const int*>(r);
    p[1] = *reinterpret_cast<const int*>(r + 4);
    p[2] = *reinterpret_cast<const int16_t*>(r + 8);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

bool avatar_position(int* p) {
  __try {
    const auto* a = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
    if (!a) return false;
    p[0] = *reinterpret_cast<const int*>(a + 0x5c);
    p[1] = *reinterpret_cast<const int*>(a + 0x60);
    p[2] = *reinterpret_cast<const int16_t*>(a + 0x64);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

struct Node {
  uintptr_t self, stream;
  int id, prio, track;
  uint8_t active, del;
};
constexpr int kMaxNodes = 16;
Node g_nodes[kMaxNodes];
int g_count = -1;

int read_nodes(Node* out) {
  int n = 0;
  __try {
    auto* mgr = *reinterpret_cast<uint8_t**>(0xad1324);
    if (!mgr) return 0;
    for (auto* p = *reinterpret_cast<uint8_t**>(mgr + 0x9c); p && n < kMaxNodes;
         p = *reinterpret_cast<uint8_t**>(p + 4)) {
      Node& d = out[n++];
      d.self = uintptr_t(p);
      d.id = *reinterpret_cast<int*>(p + 8);
      d.prio = *reinterpret_cast<int*>(p + 0xc);
      d.stream = *reinterpret_cast<uintptr_t*>(p + 0x10);
      d.track = *reinterpret_cast<int*>(p + 0x14);
      d.active = p[0x28];
      d.del = p[0x29];
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return n;
}

void log_nodes(const char* why) {
  Node now[kMaxNodes];
  const int n = read_nodes(now);
  char text[1024];
  int len = 0;
  for (int i = 0; i < n && len < int(sizeof(text)) - 80; ++i) {
    const Node& d = now[i];
    const char* state = !d.stream ? (d.active ? "zombie" : "dormant") : d.del ? "fading out(del)" : d.active ? "playing" : "fading out";
    len += std::snprintf(text + len, sizeof(text) - len, " [id %d prio %d track %d %s]", d.id, d.prio, d.track,
                         state);
  }
  U9R_LOG("music: t %lu nodes (%s):%s", GetTickCount(), why, n ? text : " none");
}

// Per frame: a node whose stream goes from 0 to non-zero started its track from the beginning
// (catches the inline rebuild in StopMusic, which does not go through 0x539d50).
void poll_nodes() {
  Node now[kMaxNodes];
  const int n = read_nodes(now);
  bool changed = n != g_count;
  for (int i = 0; i < n; ++i) {
    const Node& d = now[i];
    const Node* old = nullptr;
    for (int j = 0; j < (g_count > 0 ? g_count : 0); ++j)
      if (g_nodes[j].self == d.self) old = &g_nodes[j];
    if (!old || old->stream != d.stream || old->active != d.active || old->del != d.del || old->track != d.track ||
        old->prio != d.prio)
      changed = true;
    if (old && !old->stream && d.stream) {
      // StopMusic hands a playing stream to the next node of the same track (it continues); only a
      // stream no node held before is new.
      bool handed = false;
      for (int j = 0; j < g_count; ++j) handed |= g_nodes[j].stream == d.stream;
      if (handed)
        U9R_LOG("music: t %lu track %d (id %d) took over the playing stream: continues", GetTickCount(), d.track,
                d.id);
      else
        U9R_LOG("music: t %lu track %d (id %d) stream built: starts from the beginning", GetTickCount(), d.track,
                d.id);
    }
  }
  if (changed && g_count >= 0) log_nodes("changed");
  std::memcpy(g_nodes, now, sizeof(Node) * n);
  g_count = n;
}

// Area music hold/resume ([Game] AreaMusicHoldMs / AreaMusicResumeSeconds). The engine plays area
// music only inside trigger regions: leaving the last one fades it out and frees the stream, and
// entering again builds a new stream, so the track restarts from its beginning (RE_NOTES "Music
// restarts at the start area"). Instead, an area stop that would fade the music out keeps the node
// playing for the hold time, then fades it to volume 0 while it keeps streaming; an area play of the
// same track within the resume time fades that node back in where it is. The node fields are written
// the way StopMusic writes a fade (+0x18 start vol, +0x19 end vol, +0x1c/+0x20 fade ticks, +0x24 last
// tick); the fade pump 0x536970 interpolates linearly and leaves a node with +0x28 set alive at the
// end volume.
struct Held {
  uint8_t* node = nullptr;
  int id = 0, track = 0, fade = 0;
  DWORD release = 0, forget = 0;
  bool silent = false;
};
Held g_held;
bool g_fix = false, g_trace = false;

uint8_t* manager() { return *reinterpret_cast<uint8_t**>(0xad1324); }

bool in_list(const uint8_t* node) {
  auto* mgr = manager();
  if (!mgr) return false;
  for (auto* p = *reinterpret_cast<uint8_t**>(mgr + 0x9c); p; p = *reinterpret_cast<uint8_t**>(p + 4))
    if (p == node) return true;
  return false;
}

uint8_t* next_of(const uint8_t* n) { return *reinterpret_cast<uint8_t* const*>(n + 4); }
uint8_t* head() {
  auto* mgr = manager();
  return mgr ? *reinterpret_cast<uint8_t**>(mgr + 0x9c) : nullptr;
}
int priority(const uint8_t* n) { return *reinterpret_cast<const int*>(n + 0xc); }
int track_of(const uint8_t* n) { return *reinterpret_cast<const int*>(n + 0x14); }
uintptr_t& stream_of(uint8_t* n) { return *reinterpret_cast<uintptr_t*>(n + 0x10); }
DWORD& tick_of(uint8_t* n) { return *reinterpret_cast<DWORD*>(n + 0x24); }
bool audible(uint8_t* n) { return stream_of(n) && n[0x28] && n[0x19]; }

uint8_t* find_node(int id) {
  for (auto* p = head(); p; p = next_of(p))
    if (*reinterpret_cast<int*>(p + 8) == id) return p;
  return nullptr;
}

int current_volume(const uint8_t* n, DWORD now) {
  const int from = n[0x18], to = n[0x19];
  const DWORD t0 = *reinterpret_cast<const DWORD*>(n + 0x1c), t1 = *reinterpret_cast<const DWORD*>(n + 0x20);
  if (t1 <= t0 || now >= t1) return to;
  if (now <= t0) return from;
  return from + int((to - from) * double(now - t0) / double(t1 - t0));
}

void set_fade(uint8_t* n, int to, int ms, DWORD now) {
  n[0x18] = uint8_t(current_volume(n, now));
  n[0x19] = uint8_t(to);
  *reinterpret_cast<DWORD*>(n + 0x1c) = now;
  *reinterpret_cast<DWORD*>(n + 0x20) = now + DWORD(ms > 0 ? ms : 1);
  *reinterpret_cast<DWORD*>(n + 0x24) = now;
}

bool held_valid() {
  if (!g_held.node) return false;
  __try {
    return in_list(g_held.node) && *reinterpret_cast<int*>(g_held.node + 8) == g_held.id &&
           *reinterpret_cast<int*>(g_held.node + 0x14) == g_held.track;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// The way the fade pump frees a stream (0x536a06): its destructor, then operator delete.
void free_stream(uint8_t* n) {
  const uintptr_t s = stream_of(n);
  if (!s) return;
  reinterpret_cast<void(__fastcall*)(uintptr_t, void*)>(0x532880)(s, nullptr);
  reinterpret_cast<void(__cdecl*)(uintptr_t)>(0x7108e0)(s);
  stream_of(n) = 0;
}

// Removes a node without StopMusic, which would fade in the node below it whatever plays above. One
// still heard fades out first, at the tail: StopMusic starts nothing when the next node is being deleted.
void retire(uint8_t* n) {
  uint8_t* list = manager() + 0x98;
  const DWORD now = GetTickCount();
  const int vol = stream_of(n) ? current_volume(n, now) : 0;
  if (!vol) {
    reinterpret_cast<void(__fastcall*)(void*, void*, void*, void*)>(0x5e0ee0)(list, nullptr, n, nullptr);
    return;
  }
  if (n[0x19]) set_fade(n, 0, 500, now);
  n[0x28] = 0;
  n[0x29] = 1;
  reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(0x5e0ec0)(list, nullptr, n);
}

void release_held(const char* why) {
  if (g_held.node && held_valid()) {
    if (g_trace)
      U9R_LOG("music: t %lu area music hold: stop id %d track %d (%s)", GetTickCount(), g_held.id, g_held.track, why);
    retire(g_held.node);
  }
  g_held = {};
}

// Ids that made area requests (trigger owners), so area nodes are told from combat (negative ids)
// and conversation (100000) ones.
int g_area_ids[32];
int g_area_count = 0;

void add_area_id(int id) {
  for (int i = 0; i < g_area_count; ++i)
    if (g_area_ids[i] == id) return;
  if (g_area_count < int(std::size(g_area_ids))) g_area_ids[g_area_count++] = id;
}

bool is_area_id(int id) {
  for (int i = 0; i < g_area_count; ++i)
    if (g_area_ids[i] == id) return true;
  return false;
}

// A stronger request (combat, conversation) fades every other streamed node out with +0x28 = 0 and
// +0x29 = 0; when that fade ends the pump frees the stream, and the StopMusic that ends the stronger
// music then builds a new one = the area track from its beginning. With +0x28 set again the pump keeps
// an area node streaming at volume 0, and that StopMusic only fades it back in (it builds a stream
// only for a next node without one), so the track continues. Only the first area node, the one that
// StopMusic fades in, is kept: the others go back to the original state (no stream), or each region
// entered would leave one more stream running.
void keep_area_streams(DWORD now) {
  bool first = true;
  for (auto* p = head(); p; p = next_of(p)) {
    const int id = *reinterpret_cast<int*>(p + 8);
    if (p[0x29] || !is_area_id(id)) continue;
    const bool keep = first || p == g_held.node;
    if (p != g_held.node) first = false;
    if (!stream_of(p) || p[0x19] || bool(p[0x28]) == keep) continue;
    p[0x28] = keep;
    if (g_trace && keep)
      U9R_LOG("music: t %lu area music hold: id %d kept streaming under a stronger request", now, id);
  }
}

void poll_held() {
  const DWORD now = GetTickCount();
  __try {
    keep_area_streams(now);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  if (!g_held.node) return;
  if (!held_valid()) {
    g_held = {};
    return;
  }
  uint8_t* n = g_held.node;
  if (!*reinterpret_cast<uintptr_t*>(n + 0x10)) {
    release_held("its stream was freed");
    return;
  }
  if (!g_held.silent && LONG(now - g_held.release) >= 0) {
    set_fade(n, 0, g_held.fade, now);
    g_held.silent = true;
    if (g_trace) U9R_LOG("music: t %lu area music hold: id %d fades to silence, kept for resume", now, g_held.id);
  }
  // The Avatar is outside its regions: the StopMusic that ends a stronger music fades the node back
  // in, which the original game could not do (it had stopped the node).
  if (g_held.silent && n[0x19]) {
    set_fade(n, 0, g_held.fade, now);
    if (g_trace) U9R_LOG("music: t %lu area music hold: id %d kept silent (outside its regions)", now, g_held.id);
  }
  if (g_held.silent && LONG(now - g_held.forget) >= 0) release_held("resume time over");
}

// Area stop of the only node left (StopMusic would fade it out; with a next node it hands over or
// starts that node's track, which stays original).
bool hold_stop(uint8_t* n, int id, int fade) {
  if (!stream_of(n) || !n[0x28]) return false;
  for (auto* p = next_of(n); p; p = next_of(p))
    if (!p[0x29]) return false;
  const DWORD now = GetTickCount();
  const Config& c = config();
  g_held.node = n;
  g_held.id = id;
  g_held.track = track_of(n);
  g_held.fade = fade;
  g_held.silent = false;
  g_held.release = now + DWORD(c.area_music_hold_ms);
  g_held.forget = g_held.release + DWORD(fade) + DWORD(c.area_music_resume_s) * 1000;
  if (g_trace) U9R_LOG("music: t %lu area music hold: id %d track %d keeps playing", now, id, g_held.track);
  return true;
}

// Before StopMusic(id): it fades in the next node if that has a stream, even when the stopped node is
// not the one heard. Covered nodes have none in the original game (the pump freed it), but the nodes
// kept streaming here do, so two tracks played together (the house's music over the gypsy's reading).
// Returns true when the stop is done.
bool before_stop(int id, int fade, bool area) {
  uint8_t* n = find_node(id);
  if (!n || n[0x29]) return false;
  // The Avatar is outside the held node's regions: it must not be what plays next.
  if (area && g_held.node && g_held.node != n) release_held("another area was left");
  const uint8_t* above = nullptr;
  for (auto* p = head(); p && p != n && !above; p = next_of(p))
    if (audible(p)) above = p;
  if (above) {
    if (!(area && priority(above) < priority(n) && hold_stop(n, id, fade))) retire(n);
    return true;
  }
  if (area && hold_stop(n, id, fade)) return true;
  // StopMusic hands the stream to a next node of the same track by overwriting that node's own.
  uint8_t* next = next_of(n);
  if (next && stream_of(n) && track_of(next) == track_of(n)) free_stream(next);
  return false;
}

// Before PlayMusic under a stronger music: for a first node of the same priority with +0x28 set it
// starts the new track at once and fades out everything else, the stronger music too. With +0x28 clear,
// as the original game has it there, the request waits without a stream. The same track is left alone:
// the new node takes the silent stream over.
void before_play(int prio, int track) {
  uint8_t* p = head();
  if (!p || priority(p) >= prio) return;
  while (p && priority(p) < prio) p = next_of(p);
  if (p && stream_of(p) && !p[0x19] && track_of(p) != track) p[0x28] = 0;
}

bool resume_play(int id, int track, int fade) {
  if (!g_held.node || !held_valid() || g_held.track != track || !g_held.node[0x28]) return false;
  uint8_t* n = g_held.node;
  const DWORD now = GetTickCount();
  // A stronger node above it (combat, lower priority value) covers it: stay silent and let its
  // StopMusic fade this node in. One of the same priority (another area, a conversation) would play
  // together with it or go before it, so the original PlayMusic decides (new node on top).
  bool covered = false;
  const int prio = priority(n);
  for (auto* p = head(); p && p != n; p = next_of(p)) {
    if (p[0x29]) continue;
    if (priority(p) >= prio) {
      release_held("another track of the same priority is listed");
      return false;
    }
    covered |= audible(p);
  }
  *reinterpret_cast<int*>(n + 8) = id;
  if (!covered) set_fade(n, *reinterpret_cast<uint8_t*>(0x9900f0), fade, now);
  if (g_trace)
    U9R_LOG("music: t %lu area music hold: id %d resumes track %d (was id %d, %s%s)", now, id, track, g_held.id,
            g_held.silent ? "silent" : "still playing", covered ? ", under a stronger music" : "");
  g_held = {};
  return true;
}

int __fastcall play(void* mgr, void*, int id, int prio, int track, int fade) {
  const auto ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
  const bool area = ret == 0x54fe3c;
  if (area) add_area_id(id);
  if (g_trace) {
    const char* src = source(ret);
    if (area) {
      int av[3] = {};
      const bool pv = avatar_position(av);
      U9R_LOG("music: t %lu play id %d prio %d track %d fade %d ms from %s (ret %06x); avatar %s%d,%d,%d",
              GetTickCount(), id, prio, track, fade, src, unsigned(ret), pv ? "at " : "unknown ", av[0], av[1], av[2]);
    } else {
      U9R_LOG("music: t %lu play id %d prio %d track %d fade %d ms from %s (ret %06x)", GetTickCount(), id, prio,
              track, fade, src, unsigned(ret));
    }
    log_context();
  }
  int rc = 0;
  if (!(g_fix && area && mgr == manager() && *static_cast<char*>(mgr) && resume_play(id, track, fade))) {
    if (g_fix && mgr == manager()) before_play(prio, track);
    rc = g_orig_play(mgr, nullptr, id, prio, track, fade);
  }
  if (g_trace) log_nodes("after play");
  return rc;
}

int __fastcall stop(void* mgr, void*, int id, int fade) {
  const auto ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
  const bool area = ret == 0x54fe77;
  if (g_trace) {
    U9R_LOG("music: t %lu stop id %d fade %d ms from %s (ret %06x)", GetTickCount(), id, fade, source(ret),
            unsigned(ret));
    log_context();
  }
  int rc = 0;
  if (!(g_fix && mgr == manager() && *static_cast<char*>(mgr) && before_stop(id, fade, area)))
    rc = g_orig_stop(mgr, nullptr, id, fade);
  if (g_trace) log_nodes("after stop");
  return rc;
}

// The fade pump sets the volume of every node whose fade is not over (+0x24 <= +0x20) without checking
// its stream (0x536b68, null read at 0x5338a3).
void end_streamless_fades() {
  for (auto* p = head(); p; p = next_of(p)) {
    const DWORD end = *reinterpret_cast<const DWORD*>(p + 0x20);
    if (!stream_of(p) && tick_of(p) <= end) tick_of(p) = end + 1;
  }
}

// 0x536970 thiscall(mgr), once per frame and at the end of the music load. Saves made by an earlier build
// during a fade hold such a node, and the load itself runs the pump, so it is repaired here.
using PumpFn = int(__fastcall*)(void* mgr);
PumpFn g_orig_pump;
int __fastcall pump(void* mgr) {
  if (mgr == manager()) end_streamless_fades();
  return g_orig_pump(mgr);
}

// 0x535360 thiscall(mgr, file) ret 4 writes every node with a "has a stream" byte, and the loader
// 0x535500 starts each node that had one at full volume (new node: +0x19 = music volume, +0x28 = 1), so
// a silent or held node would be heard after the load. They are written as the original game has them:
// covered nodes without a stream, left regions and nodes being deleted not at all. A node written without a
// stream must have its fade over (+0x24 > +0x20), see end_streamless_fades.
using SaveFn = int(__fastcall*)(void* mgr, void*, void* file);
SaveFn g_orig_save;
int __fastcall save(void* mgr, void*, void* file) {
  if (!g_fix || mgr != manager()) return g_orig_save(mgr, nullptr, file);
  struct Saved {
    uint8_t* node;
    uintptr_t stream;
    DWORD tick;
    uint8_t active;
    bool listed;
  };
  constexpr int kMax = 256;
  static Saved nodes[kMax];
  auto*& first = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(mgr) + 0x9c);
  auto*& last = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(mgr) + 0xa0);
  int n = 0;
  for (auto* p = first; p; p = next_of(p)) {
    if (n == kMax) return g_orig_save(mgr, nullptr, file);
    nodes[n++] = {p, stream_of(p), tick_of(p), p[0x28], !p[0x29] && p != g_held.node};
  }
  const auto link = [&](bool all) {
    first = last = nullptr;
    for (int i = 0; i < n; ++i) {
      if (!all && !nodes[i].listed) continue;
      *reinterpret_cast<uint8_t**>(nodes[i].node + 4) = nullptr;
      (last ? *reinterpret_cast<uint8_t**>(last + 4) : first) = nodes[i].node;
      last = nodes[i].node;
    }
  };
  link(false);
  for (int i = 0; i < n; ++i)
    if (!audible(nodes[i].node)) {
      stream_of(nodes[i].node) = 0;
      nodes[i].node[0x28] = 0;
    }
  end_streamless_fades();
  const int rc = g_orig_save(mgr, nullptr, file);
  link(true);
  for (int i = 0; i < n; ++i) {
    stream_of(nodes[i].node) = nodes[i].stream;
    tick_of(nodes[i].node) = nodes[i].tick;
    nodes[i].node[0x28] = nodes[i].active;
  }
  return rc;
}

// 0x535500 thiscall(mgr, save) ret 4: rebuilds the node list from a save. Saves of earlier versions hold
// silent nodes as playing ones: only the first with a stream is the music heard when saving.
using LoadFn = int(__fastcall*)(void* mgr, void*, void* save);
LoadFn g_orig_load;
int __fastcall load(void* mgr, void*, void* save) {
  g_held = {};
  const int rc = g_orig_load(mgr, nullptr, save);
  if (g_fix && mgr == manager()) {
    bool heard = false;
    for (uint8_t *p = head(), *next; p; p = next) {
      next = next_of(p);
      if (!stream_of(p)) continue;
      if (heard) {
        free_stream(p);
        retire(p);
      }
      heard = true;
    }
  }
  return rc;
}

// 0x53a4c0 thiscall(mgr, percent, save) ret 8 (SetMusicVolume) sets every node with +0x28 set to the new
// volume and the others to 0: the silent ones kept streaming must count as the others.
using VolumeFn = int(__fastcall*)(void* mgr, void*, int percent, int save);
VolumeFn g_orig_volume;
int __fastcall volume(void* mgr, void*, int percent, int save) {
  uint8_t* silent[64];
  int n = 0;
  if (g_fix && mgr == manager())
    for (auto* p = head(); p && n < int(std::size(silent)); p = next_of(p))
      if (stream_of(p) && p[0x28] && !p[0x19]) {
        p[0x28] = 0;
        silent[n++] = p;
      }
  const int rc = g_orig_volume(mgr, nullptr, percent, save);
  while (n) silent[--n][0x28] = 1;
  return rc;
}

void* __fastcall new_stream(void* mgr, void*, int id, int prio, int track, int fade) {
  const auto ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
  U9R_LOG("music: t %lu new stream id %d track %d fade-in %d ms (ret %06x): starts from the beginning",
          GetTickCount(), id, track, fade, unsigned(ret));
  return g_orig_stream(mgr, nullptr, id, prio, track, fade);
}

struct Enemy {
  int slot, id, type;
  uint8_t engaged;
  int dist;  // 3D distance to the Avatar, -1 = unknown.
};
constexpr int kMaxEnemies = 24;
int g_level = -1, g_lingering = -1, g_enemy_count = -1;
uint32_t g_enemy_sig = 0;

int read_enemies(int* cm, Enemy* out, int* total) {
  int n = 0;
  *total = 0;
  __try {
    auto* a = reinterpret_cast<uint8_t*>(cm[0]);
    if (!a) return 0;
    const int count = *reinterpret_cast<int*>(a + 0x11c);
    const int* slots = *reinterpret_cast<int**>(a + 0x118);
    *total = count;
    int av[3] = {};
    const bool pv = avatar_position(av);
    for (int i = 0; i < count && n < kMaxEnemies && slots; ++i) {
      const int slot = slots[i];
      auto* e = slot >= 0 ? reinterpret_cast<uint8_t*>(cm[slot]) : nullptr;
      if (!e) continue;
      Enemy& d = out[n++];
      d.slot = slot;
      d.type = *reinterpret_cast<int*>(*reinterpret_cast<uint8_t**>(e + 0xc) + 0x44);
      d.engaged = e[0x44];
      d.id = *reinterpret_cast<int*>(e + 0x18);
      int p[3] = {};
      d.dist = pv && position(d.id, p)
                   ? int(std::sqrt(double(p[0] - av[0]) * (p[0] - av[0]) + double(p[1] - av[1]) * (p[1] - av[1]) +
                                   double(p[2] - av[2]) * (p[2] - av[2])))
                   : -1;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return n;
}

// Logs on any change of the combat level, of the linger state, of the enemy list or of which enemies
// count (+0x44 set and within the game's 750 units); distance buckets of 50 units avoid a line per
// step while an enemy walks.
void poll_combat(int* cm) {
  int level, linger, music_id;
  __try {
    auto* c = reinterpret_cast<uint8_t*>(cm);
    level = *reinterpret_cast<int*>(c + 0x1014);
    music_id = *reinterpret_cast<int*>(c + 0x1018);
    linger = *reinterpret_cast<int*>(c + 0x101c);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return;
  }
  Enemy e[kMaxEnemies];
  int total = 0;
  const int n = read_enemies(cm, e, &total);
  uint32_t sig = 2166136261u;
  for (int i = 0; i < n; ++i) {
    const int counted = e[i].engaged && e[i].dist >= 0 && e[i].dist <= 750;
    const int v[] = {e[i].slot, e[i].engaged, counted, e[i].dist < 0 ? -1 : e[i].dist / 50};
    for (int x : v) sig = (sig ^ uint32_t(x)) * 16777619u;
  }
  const int lingering = linger > 0;
  if (level == g_level && lingering == g_lingering && total == g_enemy_count && sig == g_enemy_sig) return;
  char text[1024];
  int len = 0;
  for (int i = 0; i < n && len < int(sizeof(text)) - 80; ++i)
    len += std::snprintf(text + len, sizeof(text) - len, " [slot %d obj %d type 0x%x engaged %d dist %d]", e[i].slot,
                         e[i].id, e[i].type, e[i].engaged, e[i].dist);
  U9R_LOG("music: t %lu combat level %d (was %d) music id %d linger %d ms, %d enemies:%s", GetTickCount(), level,
          g_level, music_id, linger, total, n ? text : " none");
  g_level = level;
  g_lingering = lingering;
  g_enemy_count = total;
  g_enemy_sig = sig;
}

void __fastcall combat_music(int* cm) {
  g_orig_combat(cm);
  if (g_fix) poll_held();
  if (!g_trace) return;
  if (cm) poll_combat(cm);
  poll_nodes();
}

}  // namespace

void install() {
  const Config& c = config();
  g_trace = c.trace_music;
  g_fix = c.area_music_hold_ms > 0 || c.area_music_resume_s > 0;
  if (!g_fix && !g_trace) return;
  const char* tag = g_fix ? "(area music hold)" : "(TraceMusic)";
  char name[96];
  static const uint8_t k_play[] = {0x83, 0xec, 0x48, 0x53, 0x55, 0x8b, 0xe9};
  static const uint8_t k_stop[] = {0x6a, 0xff, 0x68, 0x1b, 0x01, 0x73, 0x00, 0x64};
  static const uint8_t k_combat[] = {0x83, 0xec, 0x18, 0x53, 0x55, 0x56, 0x8b, 0xf1};
  std::snprintf(name, sizeof(name), "PlayMusic 0x5393f0 %s", tag);
  const bool ok_play = hook::install(0x5393f0, k_play, &play, &g_orig_play, name);
  std::snprintf(name, sizeof(name), "StopMusic 0x539990 %s", tag);
  const bool ok_stop = hook::install(0x539990, k_stop, &stop, &g_orig_stop, name);
  std::snprintf(name, sizeof(name), "combat music 0x4fa9f0 %s", tag);
  const bool ok_poll = hook::install(0x4fa9f0, k_combat, &combat_music, &g_orig_combat, name);
  if (g_fix) {
    static const uint8_t k_load[] = {0x83, 0xec, 0x18, 0x57, 0x8b, 0x7c, 0x24, 0x20};
    static const uint8_t k_volume[] = {0x53, 0x8b, 0xd9, 0x80, 0x3b, 0x00};
    const bool ok_load = hook::install(0x535500, k_load, &load, &g_orig_load, "music load 0x535500 (area music hold)");
    const bool ok_volume =
        hook::install(0x53a4c0, k_volume, &volume, &g_orig_volume, "SetMusicVolume 0x53a4c0 (area music hold)");
    static const uint8_t k_save[] = {0x83, 0xec, 0x0c, 0x53, 0x55, 0x56, 0x57, 0x8b, 0x7c, 0x24, 0x20};
    const bool ok_save = hook::install(0x535360, k_save, &save, &g_orig_save, "music save 0x535360 (area music hold)");
    static const uint8_t k_pump[] = {0x81, 0xec, 0x1c, 0x02, 0x00, 0x00, 0x53, 0x55, 0x56};
    const bool ok_pump = hook::install(0x536970, k_pump, &pump, &g_orig_pump, "music fade pump 0x536970 (area music hold)");
    // Holding needs all seven: without the poll a held node is never released, without save/load/volume a
    // silent node could turn audible, without the pump a save of an earlier build could crash.
    if (!(ok_play && ok_stop && ok_poll && ok_load && ok_volume && ok_save && ok_pump)) {
      g_fix = false;
      U9R_LOG("area music hold: off (a hook failed)");
    } else {
      U9R_LOG("area music hold: %d ms hold, %d s resume", c.area_music_hold_ms, c.area_music_resume_s);
    }
  }
  if (g_trace) {
    static const uint8_t k_stream[] = {0x64, 0xa1, 0x00, 0x00, 0x00, 0x00, 0x6a, 0xff};
    static const uint8_t k_script[] = {0x6a, 0xff, 0x68, 0xa7, 0x0c, 0x73, 0x00, 0x64};
    hook::install(0x539d50, k_stream, &new_stream, &g_orig_stream, "music stream 0x539d50 (TraceMusic)");
    hook::install(0x54f850, k_script, &script, &g_orig_script, "trigger script 0x54f850 (TraceMusic)");
  }
}

}  // namespace u9r::music
