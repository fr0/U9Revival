#include "glide2x/object_fade.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <intrin.h>
#include <utility>
#include <unordered_map>

#include "core/config.h"
#include "glide2x/npc_placement.h"
#include "core/hook.h"
#include "core/log.h"
#include "glide2x/quest_log.h"
#include "glide2x/renderer.h"

namespace u9r::object_fade {
namespace {

// Camera::DrawObjects 0x55fb40 calls the object's vertex lighting 0x4d7360 thiscall([0x78a978],
// object) at 0x55feae right before drawing it (esi = camera); everything the object draws after that
// (its meshes, sub-meshes 0x560df0, shadows) belongs to it. The call is redirected to light_stub,
// which sets the renderer's object fade, and the camera vtable's DrawObjects (0x74ef30 +0xc) is
// wrapped to reset it, so later passes and the UI are never faded.
// ~81% of the objects that appear mid-screen come from the cell completed that frame or a neighbour
// (docs/RE_NOTES.md "Geometry pop-in"); this hides those pops without loading anything earlier.
constexpr uint32_t kLightCall = 0x55feae;
constexpr uint32_t kDrawObjectsSlot = 0x74ef3c;
constexpr uint32_t kDrawObjects = 0x55fb40;
const uint32_t g_light_fn = 0x4d7360;

struct Entry {
  uint32_t last_frame = 0;
  double start_ms = -1.0;  // Fade in progress since this time; < 0 = fully shown.
  int16_t lod = -1;        // Object +0x168 when last drawn (set by 0x5a8200).
  int16_t xfade_lod = -1;  // LOD being crossfaded out.
  double xfade_ms = -1.0;  // LOD crossfade in progress since this time.
};
// What the projection needs from a camera: world->camera 3x4 matrix (+0x44), focal x/y (floats 2, 3),
// screen center x/y (floats 0x29, 0x2a), near plane (+0x168).
struct View {
  float m[12];
  float fx, fy, cx, cy, near_;
};
View g_view, g_prev_view;
std::unordered_map<const void*, Entry> g_objects;
float g_duration_ms = 0;
uint32_t g_frame = 0;
bool g_cut = true;
const void* g_cam = nullptr;
float g_cam_pos[3] = {};
float g_cam_fwd[3] = {};
double g_now_ms = 0;
uint64_t g_paused_new = 0, g_started = 0, g_cuts = 0, g_from_edge = 0, g_lod_visible = 0, g_xfades = 0, g_xfade_skipped = 0;

template <class T>
T at(const void* base, uint32_t off) {
  return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off);
}

// Camera cuts (dialogs, teleports, journal, map changes) show a whole new view at once; fading it
// all in would replace an instant cut with a dissolve. The world->camera 3x4 matrix is at cam +0x44
// (row 1 = depth axis), the camera position at cam +0xe0.
void begin_frame(const uint8_t* cam, uint32_t frame) {
  const bool consecutive = frame == g_frame + 1 && cam == g_cam;
  const auto* m = reinterpret_cast<const float*>(cam + 0x44);
  const auto* p = reinterpret_cast<const float*>(cam + 0xe0);
  const float dx = p[0] - g_cam_pos[0], dy = p[1] - g_cam_pos[1], dz = p[2] - g_cam_pos[2];
  const float dot = m[4] * g_cam_fwd[0] + m[5] * g_cam_fwd[1] + m[6] * g_cam_fwd[2];
  g_cut = !consecutive || dx * dx + dy * dy + dz * dz > 256.0f * 256.0f || dot < 0.966f;  // 15 degrees.
  g_cuts += g_cut;
  for (int i = 0; i < 3; ++i) g_cam_pos[i] = p[i], g_cam_fwd[i] = m[4 + i];
  g_cam = cam;
  g_frame = frame;
  g_prev_view = g_view;
  const auto* cf = reinterpret_cast<const float*>(cam);
  std::memcpy(g_view.m, m, sizeof g_view.m);
  g_view.fx = cf[2];
  g_view.fy = cf[3];
  g_view.cx = cf[0x29];
  g_view.cy = cf[0x2a];
  g_view.near_ = at<float>(cam, 0x168);
  g_now_ms = glide::Renderer::effects_clock() * 1000.0;
  if ((frame & 1023) == 0) {
    for (auto it = g_objects.begin(); it != g_objects.end();)
      it = frame - it->second.last_frame > 1024 ? g_objects.erase(it) : std::next(it);
    U9R_LOG("object fade: %llu fades started, %llu entered from the screen edge, %llu LOD switches on screen (%llu crossfaded, "
            "%llu frames skipped: old LOD not resident), %llu cut frames, %zu objects tracked, %llu appeared while paused (no fade)",
            g_started, g_from_edge, g_lod_visible, g_xfades, g_xfade_skipped, g_cuts, g_objects.size(), g_paused_new);
  }
}

// Bounding circle against a view, with the projection of the vertex loop in 0x55fb40:
// sx = cam[2]*x/y + cam[0x29], sy = cam[0x2a] - cam[3]*z/y (y = depth), centers cam[0x29]/cam[0x2a].
// Partly = any part on screen (in front of the near plane).
bool on_screen(const View& v, const uint8_t* obj, bool partly) {
  const float* m = v.m;
  const auto* p = reinterpret_cast<const float*>(obj + 0x1bc);
  const float r = at<float>(obj, 0xdc);
  const float x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
  const float depth = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
  const float z = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];
  if (depth + r <= v.near_) return false;
  if (depth - r <= v.near_) return partly;  // Straddles the near plane: around the camera.
  const float sx = std::fabs(v.fx * x / depth), sy = std::fabs(v.fy * z / depth);
  const float rx = v.fx * r / depth, ry = v.fy * r / depth;
  return partly ? sx - rx <= v.cx && sy - ry <= v.cy : sx + rx <= v.cx && sy + ry <= v.cy;
}

// Draws the object again with an older LOD, as 0x55fb40 draws it (0x560df0 thiscall(camera, first
// mesh) transforms with cam +0x44, projects and draws the mesh tree: children +0xb4, siblings +0xb8).
// Instead of 0x5a8200 (which marks every mesh for relighting), each mesh's geometry +0xa8 is pointed
// at its LOD for a moment: LOD n = mesh +0xac followed n times through geometry +0x48, the walk of
// 0x5a8200 over the flat mesh list [obj +0x1d0] +0x174, next +0xc8. Its vertex colors are from its
// last lighting (it was the current LOD until the switch). Skipped when a geometry's resource slot
// (+0x30 → table 0x926df0) holds no data, the residency test 0x5a8200 makes before using one.
bool draw_lod(uint8_t* cam, uint8_t* obj, int lod) {
  struct Saved { uint8_t* mesh; uint8_t* geom; };
  Saved saved[64];
  int n = 0;
  uint8_t* root = at<uint8_t*>(obj, 0x1d0);
  if (!root || lod >= at<int>(obj, 0x16c)) return false;
  for (uint8_t* m = at<uint8_t*>(root, 0x174); m; m = at<uint8_t*>(m, 0xc8)) {
    if (n == 64) return false;
    uint8_t* g = at<uint8_t*>(m, 0xac);
    for (int i = 0; i < lod && g; ++i) g = at<uint8_t*>(g, 0x48);
    if (g && *at<void**>(g, 0x30) == nullptr) return false;
    saved[n++] = {m, g};
  }
  for (int i = 0; i < n; ++i) std::swap(*reinterpret_cast<uint8_t**>(saved[i].mesh + 0xa8), saved[i].geom);
  reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(0x560df0)(cam, nullptr, at<void*>(obj, 0x174));
  for (int i = 0; i < n; ++i) std::swap(*reinterpret_cast<uint8_t**>(saved[i].mesh + 0xa8), saved[i].geom);
  return true;
}

const void* g_current = nullptr;

void __stdcall on_object(const uint8_t* cam, const uint8_t* obj) {
  g_current = obj;
  if (g_duration_ms <= 0) {
    npc_placement::note_drawn(obj, 1.0f);
    return;
  }  // Hook kept only to name the current object (actor shadows).
  const uint32_t frame = glide::renderer().frame_index();
  if (frame != g_frame) begin_frame(cam, frame);
  Entry& e = g_objects[obj];
  // Same frame counts as drawn: an object can be drawn by more than one pass.
  const bool was_drawn = e.last_frame + 1 >= frame && e.last_frame != 0;
  // A pop is an object that starts being drawn where the camera already looked: it was at least partly
  // inside the previous frame's view. Objects wholly outside it came in from the screen edge.
  // While the game is paused (modal gump: journal, books) the effects clock stands still, so a fade
  // started then never ends: the journal's book drawn after its first frame stayed invisible (user
  // 2026-11-29, Ctrl+L). Nothing pops in a paused world; objects appearing then show at once.
  const bool paused = *reinterpret_cast<void* const*>(0x1325a58) != nullptr || quest_log::paused();
  if (!was_drawn && !g_cut && paused) ++g_paused_new;
  if (!was_drawn && !g_cut && !paused) {
    if (on_screen(g_prev_view, obj, true)) {
      e.start_ms = g_now_ms;
      ++g_started;
    } else {
      ++g_from_edge;
    }
  }
  const int16_t lod = at<int16_t>(obj, 0x168);
  if (was_drawn && lod != e.lod && e.lod >= 0 && on_screen(g_view, obj, true)) {
    ++g_lod_visible;
    if (!g_cut && !paused && e.start_ms < 0) {
      e.xfade_lod = e.lod;
      e.xfade_ms = g_now_ms;
      ++g_xfades;
    }
  }
  e.lod = lod;
  e.last_frame = frame;
  float fade = 1.0f;
  if (e.start_ms >= 0) {
    fade = float((g_now_ms - e.start_ms) / g_duration_ms);
    if (fade >= 1.0f) {
      fade = 1.0f;
      e.start_ms = -1.0;
    }
  }
  // LOD crossfade: the new LOD covers the dither cells below f, the old one the complement (encoded
  // as 1 + f, see ps_main), so every pixel comes from exactly one of them.
  if (e.xfade_ms >= 0) {
    const float f = float((g_now_ms - e.xfade_ms) / g_duration_ms);
    if (f >= 1.0f) {
      e.xfade_ms = -1.0;
    } else {
      glide::renderer().set_object_fade(1.0f + f);
      if (draw_lod(const_cast<uint8_t*>(cam), const_cast<uint8_t*>(obj), e.xfade_lod)) {
        fade = std::min(fade, f);
      } else {
        ++g_xfade_skipped;
        e.xfade_ms = -1.0;
      }
    }
  }
  glide::renderer().set_object_fade(fade);
  npc_placement::note_drawn(obj, fade);
}

__declspec(naked) void light_stub() {
  __asm {
    push ecx
    push dword ptr [esp + 8]  // object ([esp] = saved ecx, [esp + 4] = return address)
    push esi                  // camera
    call on_object
    pop ecx
    jmp dword ptr [g_light_fn]
  }
}

using DrawObjectsFn = uint64_t(__fastcall*)(void*, void*);
uint64_t __fastcall draw_objects(void* cam, void* edx) {
  // The journal's capture render (0x561f40, DrawObjects returns to 0x561fc2) draws the world only for
  // the screenshot behind the book; with the live world instead it is skipped (journal_live.cpp).
  if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == 0x561fc2 && glide::renderer().journal_live_possible()) return 0;
  // Through the entry address, so hooks installed on 0x55fb40 (frame/pop trace) still run.
  const uint64_t r = reinterpret_cast<DrawObjectsFn>(uintptr_t(kDrawObjects))(cam, edx);
  glide::renderer().set_object_fade(1.0f);
  g_current = nullptr;
  return r;
}

}  // namespace

const void* current_object() { return g_current; }

void install() {
  if (*reinterpret_cast<const uint32_t*>(uintptr_t(kDrawObjectsSlot)) != kDrawObjects) {
    U9R_LOG("object fade: unexpected camera vtable, off");
    return;
  }
  static const uint8_t k_call[] = {0xe8, 0xad, 0x74, 0xf7, 0xff};
  uint8_t call[5] = {0xe8};
  const int32_t rel = int32_t(reinterpret_cast<uintptr_t>(&light_stub) - (kLightCall + 5));
  std::memcpy(call + 1, &rel, 4);
  if (!hook::patch(kLightCall, k_call, call, "object lighting call (0x55feae, object fade)")) return;
  const uint32_t wrapper = uint32_t(reinterpret_cast<uintptr_t>(&draw_objects));
  hook::write(kDrawObjectsSlot, &wrapper, 4);
  g_duration_ms = float(config().fade_in_ms);
  g_objects.reserve(16384);
  U9R_LOG("object fade: %d ms (object tracking on)", config().fade_in_ms);
}

}  // namespace u9r::object_fade
