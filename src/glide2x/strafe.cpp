#include "glide2x/strafe.h"
#include "glide2x/quick_save.h"
#include "glide2x/shield.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"
#include "glide2x/input_trace.h"

// Avatar movement input (RE_NOTES "Movement keys"): the keymap commands forward / backward /
// sidestep_left / sidestep_right (handlers registered by 0x4d2a10) write the movement controller
// [0x131f668]: +0x18 forward axis (+1 / -1), +0x14 lateral axis (-1 left / +1 right), +0x1d "a
// movement key is active". A press while +0x1d is set is ignored and any release clears both axes
// and stops the Avatar, so only one direction exists at a time. Every frame 0x5b0e10 queues one
// command per nonzero axis on the Avatar actor (queue +0x4a8, 9 entries, one consumed per movement
// step 0x57e620), and the step moves along a unit vector picked by the command (0x57fdbf), rotated
// by the actor's current facing (+0x1a8). The camera follows the heading [[0x850228]+0xc0]+0x44,
// and mouse look turns the body to it on every mouse event (SetFacing, actor vtable +0x90, at
// 0x499b84), so the body normally faces the camera.
// Diagonal movement: the handlers keep both axes, 0x5b0e10 queues only the forward/backward
// command when both are set (one per frame, as stock), and the body faces 45 degrees off the
// heading, so the Avatar walks forward (or backward) along the diagonal with the game's own
// animation, speed and collision while the camera keeps looking ahead.
namespace u9r::strafe {
namespace {

enum Cmd { kLeft, kRight, kForward, kBackward };
constexpr uint32_t kKeyDown = 0x20;
constexpr uint32_t kModifiers = 0x7c8;  // Ctrl 0x08/0x80/0x100, Alt 0x40/0x200/0x400 (Ctrl/Alt + forward = sidestep).

uint8_t* controller() { return *reinterpret_cast<uint8_t**>(0x131f668); }
int& lateral(uint8_t* c) { return *reinterpret_cast<int*>(c + 0x14); }
int& forward(uint8_t* c) { return *reinterpret_cast<int*>(c + 0x18); }

unsigned g_held = 0;        // Bit per Cmd: keys pressed and not yet released.
bool g_modified = false;    // A press since the last full stop carried Ctrl/Alt: stock rules apply.

using Handler = void(__fastcall*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                  uint32_t, uint32_t);
Handler g_orig[4] = {};

void set_axis(uint8_t* c, Cmd cmd) {
  switch (cmd) {
    case kLeft: lateral(c) = -1; break;
    case kRight: lateral(c) = 1; break;
    case kForward: forward(c) = 1; break;
    case kBackward: forward(c) = -1; break;
  }
}

// After releasing `cmd` with other keys still held: its axis falls back to the opposite key if that
// one is held, else to zero.
void release_axis(uint8_t* c, Cmd cmd) {
  auto held = [](Cmd k) { return (g_held >> k & 1) != 0; };
  switch (cmd) {
    case kLeft:
    case kRight: lateral(c) = held(kLeft) ? -1 : held(kRight) ? 1 : 0; break;
    case kForward:
    case kBackward: forward(c) = held(kForward) ? 1 : held(kBackward) ? -1 : 0; break;
  }
}

void update_facing(uint8_t* c);

// The handlers take 8 stack arguments (ret 0x20); the 6th is the key state: 0x20 = pressed plus the
// modifier bits. ecx/edx are passed through untouched.
template <Cmd C>
void __fastcall hk_handler(void* ecx, void* edx, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5,
                           uint32_t keys, uint32_t a7, uint32_t a8) {
  auto orig = [&] { g_orig[C](ecx, edx, a1, a2, a3, a4, a5, keys, a7, a8); };
  uint8_t* c = controller();
  if (!c) return orig();
  if (config().trace_input)
    glide::input_trace_note("move cmd %d keys %x latch %d lat %d fwd %d held %x mod %d", int(C), keys, c[0x1d], lateral(c),
                     forward(c), g_held, int(g_modified));
  if (config().trace_conversation)
    U9R_LOG("conv trace: move cmd %d keys %x latch %d lat %d fwd %d block %d/%d held %x mod %d", int(C), keys, c[0x1d],
            lateral(c), forward(c), c[0x1c], *reinterpret_cast<int*>(c + 0x50), g_held, int(g_modified));
  if (keys & kKeyDown) {
    // Blocked states (+0x1c, +0x50) are left to the game, which ignores the key.
    if (c[0x1c] || *reinterpret_cast<int*>(c + 0x50)) return orig();
    if (keys & kModifiers) g_modified = true;
    const bool first = c[0x1d] == 0;
    g_held |= 1u << C;
    if (first || g_modified) {
      orig();
      return update_facing(c);
    }
    set_axis(c, C);
    c[0x1d] = 1;
    c[0x1e] = 1;
    return update_facing(c);
  }
  g_held &= ~(1u << C);
  if (g_held == 0 || g_modified) {
    g_held = 0;
    g_modified = false;
    orig();  // Clears both axes and stops the Avatar.
    return update_facing(c);
  }
  release_axis(c, C);
  update_facing(c);
}

// At 0x5b110d in 0x5b0e10: "mov eax,[esi+0x14]; test eax,eax; je 0x5b1126" (esi = controller). With both axes set, skip queuing the
// sidestep command; free camera mode (+0x20) keeps both.
uintptr_t g_queue_lateral = 0x5b1114, g_skip_lateral = 0x5b1126;
__declspec(naked) void queue_commands() {
  __asm {
    mov eax, dword ptr [esi + 0x14]
    test eax, eax
    je skip
    cmp dword ptr [esi + 0x18], 0
    je queue
    cmp dword ptr [esi + 0x20], 0
    jne queue
  skip:
    jmp dword ptr [g_skip_lateral]
  queue:
    jmp dword ptr [g_queue_lateral]
  }
}

float g_face_offset = 0.0f;  // Body facing relative to the heading, radians.
float g_facing_arg = 0.0f;

float* heading() {
  auto* holder = *reinterpret_cast<uint8_t**>(0x850228);
  auto* follow = holder ? *reinterpret_cast<uint8_t**>(holder + 0xc0) : nullptr;
  return follow ? reinterpret_cast<float*>(follow + 0x44) : nullptr;
}

uint8_t* avatar_actor(uint8_t* c) {
  auto* avatar = *reinterpret_cast<uint8_t**>(c);
  return avatar ? *reinterpret_cast<uint8_t**>(avatar + 0xe8) : nullptr;
}

// Heading decreases when turning right (mouse look: heading -= dx * 0.00125), so forward-right
// faces heading - 45 deg; walking backward the body turns the other way (back-right: + 45 deg).
void update_facing(uint8_t* c) {
  float offset = 0.0f;
  uint8_t* actor = avatar_actor(c);
  if (actor && !*reinterpret_cast<int*>(c + 0x20) && lateral(c) && forward(c)) {
    // Movement mode +0x144: WALK 0, RUN 1, SWIM 3; slides, ladders, jumps and falls keep the body.
    const uint16_t mode = *reinterpret_cast<const uint16_t*>(actor + 0x144);
    if (mode == 0 || mode == 1 || mode == 3) offset = -float(lateral(c) * forward(c)) * 0.78539816f;
  }
  if (offset == g_face_offset) return;
  g_face_offset = offset;
  float* h = heading();
  if (!actor || !h || c[0x1c]) return;
  using SetFacing = int(__thiscall*)(uint8_t*, float, int, int);
  auto set_facing = (*reinterpret_cast<SetFacing**>(actor))[0x90 / 4];
  set_facing(actor, *h + offset, -1, 0);
}

// At 0x499b73 in mouse_event_process: "mov edx,[esp+0x10] (new heading); push 0; push -1", the
// arguments of the Avatar's SetFacing call at 0x499b84.
uintptr_t g_facing_back = 0x499b7b;
__declspec(naked) void mouse_facing() {
  __asm {
    fld dword ptr [esp + 0x10]
    fadd dword ptr [g_face_offset]
    fstp dword ptr [g_facing_arg]
    mov edx, dword ptr [g_facing_arg]
    push 0
    push -1
    jmp dword ptr [g_facing_back]
  }
}

// TraceInput: the keyboard event path. 0x49a6a0 thiscall(event) is the game's keyboard event
// processing (gates for UI states, then the keymap); 0x4d3430 thiscall(keymap [0x84f80c], event)
// matches VK | modifiers to a binding and calls its handler. Event: +0 type (0x20000 key), +0xc VK,
// +0x14 key state.
using EventFn = int(__fastcall*)(void*, void*, const uint32_t*);
EventFn g_orig_key_event = nullptr, g_orig_keymap = nullptr;

int __fastcall hk_key_event(void* self, void* edx, const uint32_t* ev) {
  const int r = g_orig_key_event(self, edx, ev);
  if (ev) glide::input_trace_note("kev type %x vk %02x keys %x -> %d", ev[0], ev[3], ev[5], r);
  return r;
}

// Keymap modifiers. 0x4d3430 looks the binding up by an exact VK | Shift 0x100 | Alt 0x200 | Ctrl
// 0x400 | extended 0x800 match, with the modifiers taken from each event (key state: Shift 0x4 /
// 0x1800, Ctrl 0x88 / 0x100, Alt 0x40 / 0x600, extended 0x8000; 0x20 down, 0x10000 repeat). An
// arrow released while Shift is held looks up "shift+up", which is not bound, so the release never
// reaches the movement handler and the Avatar walks on (TraceInput 2026-11-14: kmap vk 26 keys
// 18804, no handler call). Repeats and the release now carry the modifiers of the press, and a
// press whose Shift combination is unbound falls back to the plain key (Shift = walk is read by
// the movement code itself, 0x5b0d10).
constexpr uint32_t kKeyRepeat = 0x10000, kExtended = 0x8000;
constexpr uint32_t kShiftBits = 0x4 | 0x1800, kModBits = kShiftBits | 0x88 | 0x100 | 0x40 | 0x600;
uint32_t g_press_mods[512];
bool g_pressed[512];

int binding_key(uint32_t vk, uint32_t keys) {
  int key = int(vk & 0xff);
  if (keys & kShiftBits) key |= 0x100;
  if (keys & (0x88 | 0x100)) key |= 0x400;
  if (keys & (0x40 | 0x600)) key |= 0x200;
  if (keys & kExtended) key |= 0x800;
  return key;
}

bool bound(int key) {
  void* keymap = *reinterpret_cast<void**>(0x84f80c);
  using Find = void*(__fastcall*)(void*, void*, int);  // 0x4d3390 thiscall(keymap, short key)
  return keymap && reinterpret_cast<Find>(0x4d3390)(keymap, nullptr, key) != nullptr;
}

int __fastcall hk_keymap(void* self, void* edx, const uint32_t* ev) {
  if (!ev) return g_orig_keymap(self, edx, ev);
  if (config().trace_input)
    glide::input_trace_note("kmap vk %02x keys %x bound %d", ev[3], ev[5],
                            ev[0] == 0x20000 ? int(bound(binding_key(ev[3] & 0xff, ev[5]))) : -1);
  if (ev[0] == 0x20000 && shield::on_key(ev[3], ev[5])) return 1;
  if (ev[0] == 0x20000 && quick_save::on_key(binding_key(ev[3], ev[5]), (ev[5] & kKeyDown) && !(ev[5] & kKeyRepeat)))
    return 1;
  if (!config().diagonal_movement || ev[0] != 0x20000) return g_orig_keymap(self, edx, ev);
  const uint32_t vk = ev[3] & 0xff, keys = ev[5];
  const unsigned slot = vk | (keys & kExtended ? 256u : 0u);
  if ((keys & kKeyDown) && !(keys & kKeyRepeat)) {
    uint32_t mods = keys & kModBits;
    if ((mods & kShiftBits) && !bound(binding_key(vk, keys)) && bound(binding_key(vk, keys & ~kShiftBits)))
      mods &= ~kShiftBits;
    g_press_mods[slot] = mods;
    g_pressed[slot] = true;
  }
  if (!g_pressed[slot]) return g_orig_keymap(self, edx, ev);
  uint32_t copy[8];
  std::memcpy(copy, ev, sizeof(copy));
  copy[5] = (keys & ~kModBits) | g_press_mods[slot];
  if (!(keys & kKeyDown)) g_pressed[slot] = false;
  if (config().trace_input && copy[5] != keys) glide::input_trace_note("kmap remap keys %x -> %x", keys, copy[5]);
  return g_orig_keymap(self, edx, copy);
}

}  // namespace

// Keys released while another window has the focus never send WM_KEYUP to the game, so the
// controller kept its axis and latch and the Avatar walked on after Alt+Tab until a new key press
// and release (user 2026-11-17). Send the release the game would have handled: the stock handler's
// release path (0x5b1b91) clears latch, axes and +0x1e and stops the Avatar (actor vtable +0x1e8).
// Not while a conversation freezes the Avatar: it stops him itself (0x5b0ad0) and drops all keys.
void focus_lost() {
  g_held = 0;
  g_modified = false;
  uint8_t* c = controller();
  if (!c || (!c[0x1d] && !lateral(c) && !forward(c))) return;
  const auto* records = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (records && (*reinterpret_cast<const uint32_t*>(records + 0x48) & 0x10000000)) return;
  Handler release = g_orig[kForward] ? g_orig[kForward] : reinterpret_cast<Handler>(0x5b1ad0);
  release(nullptr, nullptr, 0, 0, 0, 0, 0, 0, 0, 0);
  update_facing(c);
}

// A conversation freezes the Avatar (0x61da60: record [0x98f31c] +0x48 |= 0x10000000) and the
// keyboard gate 0x49a6a0 then drops every key, releases included, so g_held and the 45 degree
// facing offset would outlive it and mouse look would keep the body turned (TraceConversation
// 2026-11-17: held 6, offset -0.79 after the troll's toll dialogue).
void frame() {
  if (!config().diagonal_movement) return;
  const auto* records = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (!records || !(*reinterpret_cast<const uint32_t*>(records + 0x48) & 0x10000000)) return;
  g_held = 0;
  g_modified = false;
  g_face_offset = 0.0f;
}

namespace {

// The conversation pointer at [[0xad127c]+0xb0] is set by the conversation begin 0x61da60 and not
// cleared by its end, so it can dangle: every read is guarded.
int conversation_state(char* out, size_t n) {
  __try {
    auto rd = [](uintptr_t a) { return *reinterpret_cast<uint32_t*>(a); };
    auto rd16 = [](uintptr_t a) { return *reinterpret_cast<int16_t*>(a); };
    const uintptr_t map = rd(0xad127c), conv = map ? rd(map + 0xb0) : 0;
    const uintptr_t recs = rd(0x98f31c), cam = rd(0x850228);
    const uintptr_t inp = cam ? rd(cam + 0xc8) : 0;
    uint8_t* c = controller();
    int len = std::snprintf(out, n, "input mode %d avatar flags %08x latch %d lat %d fwd %d moving %d held %x off %.2f",
                            inp ? int(rd(inp + 8)) : -1, recs ? rd(recs + 0x48) : 0, c ? c[0x1d] : -1,
                            c ? lateral(c) : 0, c ? forward(c) : 0, c ? c[0x1e] : -1, g_held, g_face_offset);
    if (uint8_t* a = c ? avatar_actor(c) : nullptr)
      len += std::snprintf(out + len, n - len, " mode %d dir %d", *reinterpret_cast<uint16_t*>(a + 0x144),
                           *reinterpret_cast<uint16_t*>(a + 0x148));
    if (conv && rd(conv) == 0x759c80) {  // UghConversationProcess (bridge troll)
      len += std::snprintf(out + len, n - len, " | ugh conv %08x state %d prev %d begun %d wait camera %d waits %d",
                           unsigned(conv), int(rd(conv + 0x218)), int(rd(conv + 0x214)), int(rd(conv + 0x298)),
                           int(rd(conv + 0x2f4)), int(rd(conv + 0x2dc)));
      const int waits = std::min<int>(int(rd(conv + 0x2dc)), 4);
      for (int i = 0; i < waits && len < int(n) - 64; ++i) {
        const uintptr_t r = rd(conv + 0x2bc + 4 * i);
        len += std::snprintf(out + len, n - len, " [rec %d act %d next %d alive %d area %d]",
                             recs ? int((r - recs) / 0x13c) : -1, rd16(r + 0x4c), int(rd(r + 0xf4)), rd16(r + 0x34),
                             int(rd(r + 0x58)));
      }
    } else if (conv) {
      len += std::snprintf(out + len, n - len, " | conv %08x vtable %08x", unsigned(conv), unsigned(rd(conv)));
    }
    return len;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return std::snprintf(out, n, "conv trace: unreadable state");
  }
}

char g_last_conv[512];

}  // namespace

void trace_conversation() {
  if (!config().trace_conversation) return;
  char line[512];
  conversation_state(line, sizeof(line));
  if (std::strcmp(line, g_last_conv) == 0) return;
  std::memcpy(g_last_conv, line, sizeof(line));
  U9R_LOG("conv trace: %s", line);
}

void trace_frame() {
  uint8_t* c = controller();
  uint8_t* actor = c ? avatar_actor(c) : nullptr;
  if (!actor) return;
  const float* f = reinterpret_cast<const float*>(actor);
  float* h = heading();
  // Logged on change only (heading and current facing excluded: mouse look moves them every frame).
  static uint64_t last = ~0ull;
  const uint64_t key = uint64_t(c[0x1d]) | uint64_t(lateral(c) & 3) << 1 | uint64_t(forward(c) & 3) << 3 |
                       uint64_t(*reinterpret_cast<uint16_t*>(actor + 0x144) & 0xff) << 5 |
                       uint64_t(*reinterpret_cast<uint16_t*>(actor + 0x148) & 0xff) << 13 |
                       uint64_t(*reinterpret_cast<int16_t*>(actor + 0x5e8) & 0xff) << 21 |
                       uint64_t(int(f[0x6d] * 20.0f) & 0xffff) << 29 | uint64_t(int(g_face_offset * 100.0f) & 0xff) << 45;
  if (key == last) return;
  last = key;
  glide::input_trace_note("avatar latch %d lat %d fwd %d head %.3f face %.3f target %.3f mode %d dir %d queue %d off %.2f",
                   c[0x1d], lateral(c), forward(c), h ? *h : 0.0f, f[0x6a], f[0x6d],
                   *reinterpret_cast<uint16_t*>(actor + 0x144), *reinterpret_cast<uint16_t*>(actor + 0x148),
                   *reinterpret_cast<int16_t*>(actor + 0x5e8), g_face_offset);
}

void install() {
  if (config().trace_input) {
    static const uint8_t k_key_event[] = {0x6a, 0xff, 0x68, 0xa0, 0xae, 0x72, 0x00};
    hook::install(0x49a6a0, k_key_event, &hk_key_event, &g_orig_key_event, "keyboard event trace (0x49a6a0)");
  }
  if (config().trace_input || config().diagonal_movement || config().quick_save_key || config().quick_load_key ||
      config().right_click_block) {
    static const uint8_t k_keymap[] = {0x83, 0xec, 0x20, 0x53, 0x55, 0x56};
    hook::install(0x4d3430, k_keymap, &hk_keymap, &g_orig_keymap, "keymap dispatch (0x4d3430)");
  }
  if (!config().diagonal_movement) return;
  static const uint8_t k_queue[] = {0x8b, 0x46, 0x14, 0x85, 0xc0, 0x74, 0x12};
  static const uint8_t k_facing[] = {0x8b, 0x54, 0x24, 0x10, 0x6a, 0x00, 0x6a, 0xff};
  static const uint8_t k_handler[] = {0x8b, 0x44, 0x24, 0x18, 0x53, 0x56, 0x57};
  static const uint8_t k_handler_fwd[] = {0x8b, 0x4c, 0x24, 0x18, 0x53, 0x56, 0x57};
  if (std::memcmp(reinterpret_cast<void*>(0x5b110d), k_queue, sizeof(k_queue)) != 0 ||
      std::memcmp(reinterpret_cast<void*>(0x499b73), k_facing, sizeof(k_facing)) != 0) {
    U9R_LOG("strafe: diagonal movement skipped (unexpected code)");
    return;
  }
  bool ok = hook::install(0x5b1610, k_handler, &hk_handler<kLeft>, &g_orig[kLeft], "sidestep_left handler") &&
            hook::install(0x5b1870, k_handler, &hk_handler<kRight>, &g_orig[kRight], "sidestep_right handler") &&
            hook::install(0x5b1ad0, k_handler_fwd, &hk_handler<kForward>, &g_orig[kForward], "forward handler") &&
            hook::install(0x5b1d30, k_handler, &hk_handler<kBackward>, &g_orig[kBackward], "backward handler");
  if (!ok) return;
  uint8_t jmp[7] = {0xe9, 0, 0, 0, 0, 0x90, 0x90};
  int32_t rel = int32_t(reinterpret_cast<uintptr_t>(&queue_commands) - (0x5b110d + 5));
  std::memcpy(jmp + 1, &rel, 4);
  hook::write(0x5b110d, jmp, sizeof(jmp));
  uint8_t jmp8[8] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
  rel = int32_t(reinterpret_cast<uintptr_t>(&mouse_facing) - (0x499b73 + 5));
  std::memcpy(jmp8 + 1, &rel, 4);
  hook::write(0x499b73, jmp8, sizeof(jmp8));
  U9R_LOG("strafe: diagonal movement on");
}

}  // namespace u9r::strafe
