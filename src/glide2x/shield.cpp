#include "glide2x/shield.h"

#include <windows.h>

#include <cstdint>
#include <initializer_list>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"
#include "glide2x/quest_log.h"

// A hit on a humanoid asks its vtable +0x1c (weapons 0x4b8cf0) or +0x18 (bites, claws and other body attacks
// 0x4b8e30) whether it is blocked; a blocked hit does no damage (0x4f7d00, 0x4f84db). The stock answer: shield raised (state
// +0x220 == 4), a blockable attack from the front (side 0 = within 45 degrees, 0x4f8d10), and
// rand(0..100) < the average of the two values of the shield (item table 0x79f268 +8 / +0xc: buckler 25,
// Kiran 30, mage 40, shield 45, round 65, kite 85).
// For the Avatar only, so shield bearing enemies stay as they are: that number plus BlockBonus (default 0, so
// even the kite shield leaves the parry something to add) is the share of the damage the shield takes (BlockAbsorb=0: still the chance to stop
// all of it), and a hit within ParryWindowMs of pressing the key is always stopped.
namespace u9r::shield {
namespace {

using MeleeFn = int(__fastcall*)(uint8_t* self, void*, int attack, int kind, int side);
using MissileFn = int(__fastcall*)(uint8_t* self, void*, int missile, int side);
using Handler = int(__fastcall*)(void*, void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t, uintptr_t,
                                 uintptr_t);
// 0x4176b0, the Avatar's vtable +0x28: the reaction to a hit. Type 6 is the one of a blocked hit (pushed back, the
// shield stays up); the others stagger him, which lowers it.
using ReactFn = void(__fastcall*)(uint8_t* self, void*, void* attacker, int side, int damage, int a4, int type, int a6);
ReactFn g_orig_react;
constexpr int kBlockedReaction = 6;
MeleeFn g_orig_melee;
MissileFn g_orig_missile;
Handler g_orig_defend;

constexpr uint32_t kKeyDown = 0x20, kKeyRepeat = 0x10000;
// A press this soon after the one before opens no parry window, or tapping the key would parry everything.
constexpr DWORD kParryRestMs = 800;
constexpr int kShieldSlot = 5;

DWORD g_press = 0;
bool g_parry_open = false;
// Set by the test of a hit, for the damage and the reaction that follow it in the same call.
int g_absorb = 0;
bool g_absorbed = false;

bool g_right_held = false;
HWND g_window = nullptr;
bool g_repeat_queued = false;
DWORD g_repeat_time = 0;
constexpr DWORD kRepeatMs = 50;

// Combat mode is the Avatar's byte +0x24f (his vtable +0x200). Not with the free cursor (input mode
// [[[0x850228]+0xc8]+8] = 1) or a modal gump, which use the right button themselves.
bool right_button_blocks() {
  const auto* combat = *reinterpret_cast<uint8_t* const* const*>(0x98f324);
  const auto* game = *reinterpret_cast<uint8_t* const*>(0x850228);
  if (!combat || !combat[0] || !combat[0][0x24f] || !game || *reinterpret_cast<void* const*>(0x1325a58)) return false;
  const auto* input = *reinterpret_cast<uint8_t* const*>(game + 0xc8);
  return input && *reinterpret_cast<const int*>(input + 8) == 0;
}

uint8_t* avatar() {
  auto* const* combat = *reinterpret_cast<uint8_t***>(0x98f324);
  return combat ? combat[0] : nullptr;
}

bool raised(uint8_t* self) {
  return self && reinterpret_cast<uint8_t(__fastcall*)(void*)>((*reinterpret_cast<uint32_t**>(self))[0x98 / 4])(self);
}

// Both hit functions call the test with the attacker's combatant in edi (0x4f7cf7, 0x4f84d2).
uint8_t* g_attacker = nullptr;

// The side the game passes (0x4f8d10: 0 = within 45 degrees) is the direction of the defender seen from the
// attacker, against an orientation it rebuilds from the attacker's world object; with the Avatar facing a bandit
// that swung at him it gave 1 (behind) for every hit (user 2026-12-20). Measured here from the Avatar instead, the
// way the game tests whether a creature faces its target (0x43ddb0: vtable +0x7c angle to the target, actor
// vtable +0xcc facing).
constexpr float kFrontDegrees = 60.0f;

bool from_front(uint8_t* self, float* off) {
  *off = 999.0f;
  if (!g_attacker) return false;
  __try {
    using Angle = float(__fastcall*)(void*, void*, int);
    using Facing = float(__fastcall*)(void*);
    const float to = reinterpret_cast<Angle>((*reinterpret_cast<uint32_t**>(self))[0x7c / 4])(self, nullptr,
                                                                                              *reinterpret_cast<int*>(g_attacker + 0x20));
    auto* actor = *reinterpret_cast<uint8_t**>(self + 0x14);
    const float facing = reinterpret_cast<Facing>((*reinterpret_cast<uint32_t**>(actor))[0xcc / 4])(actor);
    float d = (to - facing) * 57.29578f;
    while (d > 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    *off = d;
    return d <= kFrontDegrees && d >= -kFrontDegrees;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

bool is_avatar(const uint8_t* self) { return *reinterpret_cast<const int*>(self + 0x20) == 0; }

// The stock chance of the shield worn (as 0x4b8d34..0x4b8dc5 reads it), or -1 without one.
int shield_chance(uint8_t* self) {
  struct SlotInfo {
    int unused[2];
    int slot;
    int more;
  } info;
  reinterpret_cast<int(__fastcall*)(int, SlotInfo*)>(0x5b6140)(kShieldSlot, &info);
  int handle = 0;
  reinterpret_cast<void(__fastcall*)(void*, void*, int, int*)>(0x4f04c0)(*reinterpret_cast<void**>(self + 0xc), nullptr,
                                                                       info.slot, &handle);
  if (!handle) return -1;
  int chance = -1;
  const auto* entries = *reinterpret_cast<uint8_t* const*>(0x8515d0);
  if (const auto* item = *reinterpret_cast<uint8_t* const*>(entries + handle * 12 + 8)) {
    int stats[7] = {};
    const int type = *reinterpret_cast<const uint16_t*>(item + 0xa);
    if (reinterpret_cast<uint8_t(__fastcall*)(int, int*)>(0x5b6170)(type, stats)) chance = (stats[2] + stats[3]) / 2;
  }
  reinterpret_cast<void(__fastcall*)(int*, void*, int)>(0x4c3b90)(&handle, nullptr, handle);
  return chance;
}

// The stock test also asks whether the attack can be blocked at all, and most body attacks cannot: rat, dog,
// crusty, gazer, hellhound (bytes 0x785ab8 by attack number). A shield that takes a share of the damage does so
// for every hit from the front.
bool blocks(uint8_t* self, const char* what, int attack, int side, bool stock_test) {
  float off;
  const bool front = from_front(self, &off);
  const char* why = !raised(self) ? "the shield is not raised"
                    : !front ? "not from the front"
                    : !stock_test && !config().block_absorb ? "this attack cannot be blocked"
                                                            : nullptr;
  const int stock = why ? -1 : shield_chance(self);
  if (!why && stock < 0) why = "no shield";
  if (why) {
    U9R_LOG("shield: %s %d not stopped, %s (state %d, attacker %.0f degrees off the facing, game's side %d)", what,
            attack, why, *reinterpret_cast<const int*>(self + 0x220), off, side);
    return false;
  }
  U9R_LOG("shield: %s %d from %.0f degrees (game's side %d)", what, attack, off, side);
  const DWORD held = GetTickCount() - g_press;
  if (g_parry_open && held <= DWORD(config().parry_window_ms)) {
    U9R_LOG("shield: %s parried, %lu ms after raising it", what, held);
    quest_log::notify("Parried!", 700);
    return true;
  }
  const int chance = stock + config().block_bonus;
  if (config().block_absorb && chance < 100) {
    g_absorb = chance;
    return false;
  }
  const int roll = reinterpret_cast<int(__fastcall*)(int, int)>(0x5e88a0)(0, 100);
  const bool blocked = chance >= 100 || roll < chance;
  U9R_LOG("shield: %s %s, chance %d (stock %d), %lu ms after raising it", what, blocked ? "blocked" : "got through",
          chance, stock, held);
  return blocked;
}

// The hit goes on at 0x4f7d88 (melee) and 0x4f8522 (missile) with the damage left after armor in ebx; health,
// mana and poison are taken from it further down.
int __cdecl absorb(int damage) {
  const int share = g_absorb;
  g_absorb = 0;
  if (!share || damage <= 0) return damage;
  const int left = (damage * (100 - share) + 50) / 100;
  g_absorbed = true;
  U9R_LOG("shield: took %d%%, damage %d -> %d, %lu ms after raising it", share, damage, left, GetTickCount() - g_press);
  return left;
}

void (*g_melee_next)();
void (*g_missile_next)();

__declspec(naked) void melee_damage() {
  __asm {
    push ebx
    call absorb
    add esp, 4
    mov ebx, eax
    jmp dword ptr [g_melee_next]
  }
}

__declspec(naked) void missile_damage() {
  __asm {
    push ebx
    call absorb
    add esp, 4
    mov ebx, eax
    jmp dword ptr [g_missile_next]
  }
}

void __fastcall react(uint8_t* self, void*, void* attacker, int side, int damage, int a4, int type, int a6) {
  if (g_absorbed) type = kBlockedReaction;
  g_absorbed = false;
  g_orig_react(self, nullptr, attacker, side, damage, a4, type, a6);
}

int __fastcall melee(uint8_t* self, void*, int attack, int kind, int side);
int __fastcall missile(uint8_t* self, void*, int type, int side);

__declspec(naked) void melee_entry() {
  __asm {
    mov dword ptr [g_attacker], edi
    jmp melee
  }
}

__declspec(naked) void missile_entry() {
  __asm {
    mov dword ptr [g_attacker], edi
    jmp missile
  }
}

int __fastcall melee(uint8_t* self, void*, int attack, int kind, int side) {
  g_absorb = 0;
  g_absorbed = false;
  if (!is_avatar(self)) return g_orig_melee(self, nullptr, attack, kind, side);
  using Test = uint8_t(__fastcall*)(void*, void*, int, int, int);
  return blocks(self, "weapon hit", attack, side, reinterpret_cast<Test>(0x43dd00)(self, nullptr, attack, kind, side));
}

int __fastcall missile(uint8_t* self, void*, int type, int side) {
  g_absorb = 0;
  g_absorbed = false;
  if (!is_avatar(self)) return g_orig_missile(self, nullptr, type, side);
  using Test = uint8_t(__fastcall*)(void*, void*, int, int);
  return blocks(self, "body attack", type, side, reinterpret_cast<Test>(0x43dd30)(self, nullptr, type, side));
}

int __fastcall defend(void* self, void* edx, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uint32_t keys,
                      uintptr_t g, uintptr_t h) {
  if ((keys & kKeyDown) && !(keys & kKeyRepeat)) {
    const DWORD now = GetTickCount();
    g_parry_open = config().parry_window_ms > 0 && now - g_press >= kParryRestMs;
    g_press = now;
  }
  uint8_t* who = avatar();
  const bool before = raised(who);
  const int state = who ? *reinterpret_cast<const int*>(who + 0x220) : -1;
  const int rc = g_orig_defend(self, edx, a, b, c, d, e, keys, g, h);
  const bool after = raised(who);
  if (before != after || ((keys & kKeyDown) && !(keys & kKeyRepeat)))
    U9R_LOG("shield: %s%s, %s (state was %d)", keys & kKeyDown ? "key down" : "key up", keys & kKeyRepeat ? " (held)" : "",
            after ? "raised" : "not raised", state);
  return rc;
}

// [Game] ReequipShield. The equip routine 0x4ba080 (humanoid vtable +0x170, thiscall(item handle*, out handle*,
// out handle*) ret 0xc; its callers put the items it takes off where they go) takes the shield off (0x4ba2e7) for
// a weapon of class 2, 3 or 4 (two-handed, staff, bow): a later one-handed weapon leaves the hand free but the
// shield where it went. The shield taken off is kept here (a handle holds a reference) and given to the same
// routine after the next switch to a one-handed weapon, the way equipping it by hand does (class 5 path).
using EquipFn = uint8_t(__fastcall*)(uint8_t* self, void*, int* item, int* out_a, int* out_b);
EquipFn g_orig_equip;
int g_kept_shield = 0;
constexpr int kShieldEquipSlot = 6;  // Record +0x70 + 6 x 4 (0x5b6140(5) +8).

using Release = void(__fastcall*)(int*, void*, int);
void release(int& handle) {
  if (handle) reinterpret_cast<Release>(0x4c3b90)(&handle, nullptr, handle);
  handle = 0;
}

// The item in the shield slot, with a reference of its own (0x4f04c0 thiscall(record, slot, handle*) ret 8).
int worn_shield(uint8_t* self) {
  int handle = 0;
  reinterpret_cast<void(__fastcall*)(void*, void*, int, int*)>(0x4f04c0)(*reinterpret_cast<void**>(self + 0xc), nullptr,
                                                                       kShieldEquipSlot, &handle);
  return handle;
}

bool is_shield(int handle) {
  const auto* entries = *reinterpret_cast<uint8_t* const*>(0x8515d0);
  const auto* item = handle > 0 ? *reinterpret_cast<uint8_t* const*>(entries + handle * 12 + 8) : nullptr;
  int stats[7] = {};
  return item && reinterpret_cast<uint8_t(__fastcall*)(int, int*)>(0x5b6170)(*reinterpret_cast<const uint16_t*>(item + 0xa), stats) &&
         stats[1] == 5;
}

uint8_t* object_of(int handle) {
  const auto* entries = *reinterpret_cast<uint8_t* const*>(0x8515d0);
  return handle > 0 ? *reinterpret_cast<uint8_t* const*>(entries + handle * 12 + 8) : nullptr;
}

int handle_of(uint8_t* object) {
  int handle = 0;
  if (object) handle = reinterpret_cast<int(__fastcall*)(int*, void*, uint8_t*)>(0x4c3910)(&handle, nullptr, object);
  return handle;
}

// The belt drops on the ground what the equip routine took off (user 2026-12-20: shield on the ground with room
// in the backpack; after a second switch it could not be seen at all). Into the Avatar's inventory instead, the way
// his +0x1d8 stores a weapon in combat (0x4169e7: 0x4bfb30 contained test, 0x4c0640 move), and out of the handles
// the caller acts on. Returns the shield's handle after the move.
int stow(uint8_t* self, int shield, int* out_a, int* out_b) {
  uint8_t* item = object_of(shield);
  int avatar = handle_of(reinterpret_cast<uint8_t*(__fastcall*)(void*)>(0x4f1d90)(*reinterpret_cast<void**>(self + 0xc)));
  uint8_t* body = object_of(avatar);
  int moved = 0;
  if (item && body) {
    using Contains = uint8_t(__fastcall*)(uint8_t*, void*, uint8_t*);
    using Move = uint8_t*(__fastcall*)(uint8_t*, void*, uint8_t*, int*, int);
    if (reinterpret_cast<Contains>(0x4bfb30)(body, nullptr, item)) {
      moved = handle_of(item);
    } else {
      int place = 0;
      moved = handle_of(reinterpret_cast<Move>(0x4c0640)(body, nullptr, item, &place, 1));
    }
  }
  release(avatar);
  if (moved) {
    for (int* out : {out_a, out_b})
      if (*out && object_of(*out) == item) release(*out);
  }
  U9R_LOG("shield: put in the backpack: %s", moved ? "done" : "failed, the game drops it");
  return moved;
}

uint8_t __fastcall equip(uint8_t* self, void*, int* item, int* out_a, int* out_b) {
  if (!config().reequip_shield || !is_avatar(self)) return g_orig_equip(self, nullptr, item, out_a, out_b);
  int before = worn_shield(self);
  const uint8_t rc = g_orig_equip(self, nullptr, item, out_a, out_b);
  int after = worn_shield(self);
  const int weapon_class = *reinterpret_cast<const int*>(*reinterpret_cast<uint8_t**>(self + 0xc) + 0xa8);
  if (after) {
    release(g_kept_shield);  // Worn again (by hand or by us): nothing to do later.
  } else if (before && weapon_class >= 2 && weapon_class <= 4) {
    release(g_kept_shield);
    g_kept_shield = stow(self, before, out_a, out_b);
    if (!g_kept_shield) g_kept_shield = before, before = 0;
    U9R_LOG("shield: taken off for a weapon of class %d, kept to wear again", weapon_class);
  } else if (g_kept_shield && weapon_class == 1) {
    if (is_shield(g_kept_shield)) {
      int shield = g_kept_shield, taken_a = 0, taken_b = 0;
      g_kept_shield = 0;
      const uint8_t ok = g_orig_equip(self, nullptr, &shield, &taken_a, &taken_b);
      int now = worn_shield(self);
      U9R_LOG("shield: worn again with the one-handed weapon: %s%s", ok && now ? "done" : "failed",
              taken_a || taken_b ? " (something else was taken off)" : "");
      release(now);
      release(shield);
      release(taken_a);
      release(taken_b);
    } else {
      release(g_kept_shield);
    }
  }
  release(before);
  release(after);
  return rc;
}

}  // namespace

void forget_items() { g_kept_shield = 0; }

void filter_message(MSG* msg) {
  if (!config().right_click_block) return;
  if (msg->message == WM_KEYDOWN && msg->wParam == VK_RBUTTON) {  // From frame().
    g_repeat_queued = false;
    if (!g_right_held) msg->message = WM_NULL;
    return;
  }
  const bool down = msg->message == WM_RBUTTONDOWN || msg->message == WM_RBUTTONDBLCLK;
  // The release follows the press, whatever mode the Avatar is in by then.
  if (down ? !right_button_blocks() : msg->message != WM_RBUTTONUP || !g_right_held) return;
  g_right_held = down;
  g_window = msg->hwnd;
  g_repeat_time = GetTickCount();
  msg->message = down ? WM_KEYDOWN : WM_KEYUP;
  msg->wParam = VK_RBUTTON;
  msg->lParam = down ? 1 : LPARAM(0xc0000001);
}

bool on_key(uint32_t vk, uint32_t keys) {
  if (vk != VK_RBUTTON) return false;
  reinterpret_cast<Handler>(0x5b2040)(nullptr, nullptr, 0, 0, 0, 0, 0, keys, 0, 0);
  return true;
}

void frame() {
  if (!g_right_held || g_repeat_queued || GetTickCount() - g_repeat_time < kRepeatMs || !right_button_blocks()) return;
  g_repeat_time = GetTickCount();
  g_repeat_queued = PostMessageA(g_window, WM_KEYDOWN, VK_RBUTTON, 0x40000001) != 0;
}

void focus_lost() {
  if (!g_right_held) return;
  g_right_held = false;
  on_key(VK_RBUTTON, 0);
}

void install() {
  const Config& c = config();
  if (c.reequip_shield) {
    static const uint8_t k_equip[] = {0x6a, 0xff, 0x68, 0x30, 0xc2, 0x72, 0x00, 0x64, 0xa1, 0x00, 0x00, 0x00, 0x00};
    hook::install(0x4ba080, k_equip, &equip, &g_orig_equip, "equip weapon or shield (0x4ba080)");
  }
  if (!c.parry_window_ms && !c.block_bonus && !c.block_absorb) return;
  static const uint8_t k_melee[] = {0x6a, 0xff, 0x68, 0xd8, 0xc0, 0x72, 0x00, 0x64};
  static const uint8_t k_missile[] = {0x6a, 0xff, 0x68, 0xf8, 0xc0, 0x72, 0x00, 0x64};
  static const uint8_t k_defend[] = {0x64, 0xa1, 0x00, 0x00, 0x00, 0x00, 0x6a, 0xff, 0x68, 0xc8, 0x22, 0x73, 0x00};
  hook::install(0x4b8cf0, k_melee, reinterpret_cast<MeleeFn>(&melee_entry), &g_orig_melee, "shield against weapons (0x4b8cf0)");
  hook::install(0x4b8e30, k_missile, reinterpret_cast<MissileFn>(&missile_entry), &g_orig_missile, "shield against body attacks (0x4b8e30)");
  hook::install(0x5b2040, k_defend, &defend, &g_orig_defend, "defend handler (0x5b2040)");
  if (c.block_absorb) {
    static const uint8_t k_damage[] = {0x3b, 0xfe, 0x74, 0x0d, 0x8b, 0xce, 0xe8};
    static const uint8_t k_react[] = {0x56, 0x8b, 0xf1, 0x8b, 0x46, 0x0c, 0xf6, 0x40, 0x48, 0x20};
    hook::install(0x4f7d88, k_damage, &melee_damage, &g_melee_next, "melee damage (0x4f7d88)");
    hook::install(0x4f8522, k_damage, &missile_damage, &g_missile_next, "missile damage (0x4f8522)");
    hook::install(0x4176b0, k_react, &react, &g_orig_react, "Avatar hit reaction (0x4176b0)");
  }
  U9R_LOG("shield: parry window %d ms, %s +%d", c.parry_window_ms, c.block_absorb ? "damage taken by the shield" : "block chance",
          c.block_bonus);
}

}  // namespace u9r::shield
