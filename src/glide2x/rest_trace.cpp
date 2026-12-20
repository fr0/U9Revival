#include "glide2x/rest_trace.h"

#include <windows.h>

#include <intrin.h>

#include <cstdint>
#include <cstdio>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"

// [Debug] TraceRest: why resting in a bed sometimes does not restore health (user 2026-12-20). The bed is
// scripted: script effect 0xf of 0x548900 puts the Avatar in bed (0x5253b0); whatever heals him afterwards
// is not known yet. Logged: bed entry, every heal of the Avatar through 0x4f3580 thiscall(record, amount) ret 4
// with its callers, the script effects called while he rests, other changes of health / mana, his state and
// how fast game time runs.
namespace u9r::rest_trace {
namespace {

using BedFn = void(__fastcall*)(void* controller, void*);
using HealFn = void(__fastcall*)(uint8_t* record, void*, int amount);
using EffectFn = void(__fastcall*)(int effect, void* object);
BedFn g_orig_bed;
HealFn g_orig_heal;
EffectFn g_orig_effect;

bool g_resting = false;
DWORD g_bed_time = 0;
int g_last_hp = -1, g_last_mana = -1, g_last_state = -1;
int g_last_day_seconds = -1;
DWORD g_last_clock = 0;

uint8_t* avatar_record() { return *reinterpret_cast<uint8_t**>(0x98f31c); }

int game_seconds() { return *reinterpret_cast<const int*>(0x13206d8); }

int avatar_state() {
  auto* const* combat = *reinterpret_cast<uint8_t* const* const*>(0x98f324);
  return combat && combat[0] ? *reinterpret_cast<const int*>(combat[0] + 0x220) : -1;
}

void callers(char* out, size_t size) {
  int n = 0, len = 0;
  out[0] = 0;
  const auto* sp = reinterpret_cast<const uint32_t*>(_AddressOfReturnAddress());
  __try {
    for (int i = 0; i < 300 && n < 8; ++i)
      if (sp[i] >= 0x401000 && sp[i] < 0x740000) {
        len += std::snprintf(out + len, size - len, " %06x", sp[i]);
        ++n;
      }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

void vitals(char* out, size_t size) {
  const uint8_t* r = avatar_record();
  if (!r) {
    std::snprintf(out, size, "no Avatar");
    return;
  }
  std::snprintf(out, size, "health %u/%u mana %u/%u, state %d, time of day %d s", *reinterpret_cast<const uint16_t*>(r + 0x34),
                *reinterpret_cast<const uint16_t*>(r + 0x36), *reinterpret_cast<const uint16_t*>(r + 0x3a),
                *reinterpret_cast<const uint16_t*>(r + 0x3c), avatar_state(), game_seconds());
}

void __fastcall bed(void* controller, void*) {
  char v[160];
  vitals(v, sizeof(v));
  U9R_LOG("rest: into bed (0x5253b0): %s", v);
  g_resting = true;
  g_bed_time = GetTickCount();
  g_last_day_seconds = game_seconds();
  g_last_clock = g_bed_time;
  g_orig_bed(controller, nullptr);
}

void __fastcall heal(uint8_t* record, void*, int amount) {
  const bool avatar = record == avatar_record();
  const int before = avatar ? *reinterpret_cast<const uint16_t*>(record + 0x34) : 0;
  g_orig_heal(record, nullptr, amount);
  if (!avatar) return;
  char stack[120];
  callers(stack, sizeof(stack));
  const int after = *reinterpret_cast<const uint16_t*>(record + 0x34);
  U9R_LOG("rest: heal %d asked, health %d -> %d%s; called from%s", amount, before, after,
          before == 0 ? " (refused: health 0)" : "", stack);
  g_last_hp = after;
}

void __fastcall effect(int id, void* object) {
  static int s_count[32];
  if (g_resting || id == 0xf || (id >= 0 && id < 32 && s_count[id]++ < 3)) {
    char v[160];
    vitals(v, sizeof(v));
    U9R_LOG("rest: script effect %d (0x548900) from %06x: %s", id, unsigned(reinterpret_cast<uintptr_t>(_ReturnAddress())), v);
  }
  g_orig_effect(id, object);
}

}  // namespace

void frame() {
  if (!config().trace_rest) return;
  const uint8_t* r = avatar_record();
  if (!r) return;
  const int hp = *reinterpret_cast<const uint16_t*>(r + 0x34), mana = *reinterpret_cast<const uint16_t*>(r + 0x3a);
  const int state = avatar_state();
  char v[160];
  if ((hp != g_last_hp || mana != g_last_mana) && g_last_hp >= 0 && (g_resting || hp > g_last_hp || mana > g_last_mana)) {
    vitals(v, sizeof(v));
    U9R_LOG("rest: health %d -> %d, mana %d -> %d (not through 0x4f3580 if no heal line above): %s", g_last_hp, hp, g_last_mana,
            mana, v);
  }
  g_last_hp = hp;
  g_last_mana = mana;
  // A rest is also seen by game time running fast (a save made in bed starts resting without 0x5253b0).
  const DWORD tick = GetTickCount();
  static DWORD s_probe_tick = 0;
  static int s_probe_day = -1;
  if (!g_resting) {
    if (s_probe_day < 0 || tick - s_probe_tick >= 1000) {
      const int day = game_seconds();
      int moved = s_probe_day < 0 ? 0 : day - s_probe_day;
      if (moved < 0) moved += 86400;
      if (s_probe_day >= 0 && moved > 60) {
        vitals(v, sizeof(v));
        U9R_LOG("rest: game time running fast (%d s in %lu ms), counted as a rest: %s", moved, tick - s_probe_tick, v);
        g_resting = true;
        g_bed_time = tick;
        g_last_day_seconds = day;
        g_last_clock = tick;
      }
      s_probe_day = day;
      s_probe_tick = tick;
    }
    if (!g_resting) return;
  }
  if (state != g_last_state) {
    vitals(v, sizeof(v));
    U9R_LOG("rest: state %d -> %d: %s", g_last_state, state, v);
    g_last_state = state;
  }
  const DWORD now = GetTickCount();
  if (now - g_last_clock >= 2000) {
    const int day = game_seconds();
    int moved = day - g_last_day_seconds;
    if (moved < 0) moved += 86400;
    U9R_LOG("rest: %lu s in bed, game time ran %d s in the last %lu ms (x%.0f), %s", (now - g_bed_time) / 1000, moved,
            now - g_last_clock, moved * 1000.0 / double(now - g_last_clock), (vitals(v, sizeof(v)), v));
    g_last_day_seconds = day;
    g_last_clock = now;
    // Up and walking again: the rest is over.
    if (now - g_bed_time > 4000 && moved < 120) {
      U9R_LOG("rest: game time back to normal, trace of this rest ends");
      g_resting = false;
      g_last_state = -1;
    }
  }
}

void install() {
  if (!config().trace_rest) return;
  static const uint8_t k_bed[] = {0x81, 0xec, 0xd4, 0x00, 0x00, 0x00, 0x53, 0x8b, 0xd9, 0x55, 0x57};
  static const uint8_t k_heal[] = {0x8b, 0x54, 0x24, 0x04, 0x83, 0xfa, 0x01};
  static const uint8_t k_effect[] = {0x64, 0xa1, 0x00, 0x00, 0x00, 0x00, 0x6a, 0xff, 0x68, 0x19, 0x06, 0x73, 0x00};
  hook::install(0x5253b0, k_bed, &bed, &g_orig_bed, "into bed (0x5253b0, TraceRest)");
  hook::install(0x4f3580, k_heal, &heal, &g_orig_heal, "heal (0x4f3580, TraceRest)");
  hook::install(0x548900, k_effect, &effect, &g_orig_effect, "script effects (0x548900, TraceRest)");
}

}  // namespace u9r::rest_trace
