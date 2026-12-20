#include "glide2x/damage_numbers.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>

#include <imgui.h>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"

// 0x4f1cc0 thiscall(u16* value, amount) ret 4 takes every loss off a record's health (+0x34) and mana
// (+0x3a). The health calls of the four hit functions, with the defender's combatant in esi and the
// attacker's in the register below (0 = none, as for a fall):
//   0x4f80cb melee (edi), 0x4f8574 missile (edi), 0x4f885e spell (ebx), 0x4f8bd3 area and fall (ebp).
// Only the Avatar's fights are shown: what he takes, and what he deals.
namespace u9r::damage_numbers {
namespace {

// What pushad leaves, then the return address and the argument of 0x4f1cc0.
struct Registers {
  uint8_t *edi, *esi, *ebp, *esp, *ebx, *edx, *ecx, *eax;
  uint32_t ret;
  int amount;
};

struct Number {
  float pos[3];
  int amount;
  DWORD start;
  bool taken, kill;
  int lane;
};

constexpr int kMax = 32;
constexpr DWORD kLifeMs = 1200;
Number g_numbers[kMax];
int g_count = 0;
int g_lane = 0;
void (*g_orig_lose)();

template <typename T>
T at(const uint8_t* p, int offset) {
  return *reinterpret_cast<const T*>(p + offset);
}

bool is_avatar(const uint8_t* combatant) { return combatant && at<int>(combatant, 0x20) == 0; }

// Above the head, where the game puts its target arrow (0x4f92d2..0x4f930c): the position of the creature's
// scene object (+0x17c), its height (+0xc8) and 16 units.
bool head(const uint8_t* combatant, float* out) {
  __try {
    const auto* entry = reinterpret_cast<uint8_t*(__fastcall*)(const uint8_t*)>(0x4f1d90)(at<uint8_t*>(combatant, 0xc));
    const auto* object = entry ? reinterpret_cast<uint8_t*(__fastcall*)(const uint8_t*)>(0x4bf7b0)(entry) : nullptr;
    if (!object) return false;
    out[0] = at<float>(object, 0x17c);
    out[1] = at<float>(object, 0x180);
    out[2] = at<float>(object, 0x184) + at<float>(object, 0xc8) + 16.0f;
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void __cdecl note(const Registers* r) {
  const uint8_t* attacker = nullptr;
  switch (r->ret) {
    case 0x4f80d0:
    case 0x4f8579: attacker = r->edi; break;
    case 0x4f8863: attacker = r->ebx; break;
    case 0x4f8bd8: attacker = r->ebp; break;
    default: return;
  }
  const uint8_t* defender = r->esi;
  const bool taken = is_avatar(defender);
  if (r->amount <= 0 || (!taken && !is_avatar(attacker))) return;
  Number n{};
  if (!head(defender, n.pos)) return;
  n.amount = r->amount;
  n.start = GetTickCount();
  n.taken = taken;
  n.kill = r->amount >= *reinterpret_cast<const uint16_t*>(r->ecx);
  n.lane = g_lane++ % 3 - 1;
  if (g_count == kMax) std::copy(g_numbers + 1, g_numbers + kMax, g_numbers), --g_count;
  g_numbers[g_count++] = n;
}

__declspec(naked) void lose() {
  __asm {
    pushad
    push esp
    call note
    add esp, 4
    popad
    jmp dword ptr [g_orig_lose]
  }
}

const uint8_t* camera() {
  const auto* game = *reinterpret_cast<uint8_t* const*>(0x850228);
  return game ? at<uint8_t*>(game, 0xbc) : nullptr;
}

// As the engine projects a vertex (0x4e1f60 with the matrix +0x44, then 0x55ff7a), scaled from the game's
// resolution to the screen. False when the point is behind the camera or too close to it.
bool project(const uint8_t* cam, const float* p, float w, float h, float* x, float* y) {
  const auto* m = reinterpret_cast<const float*>(cam + 0x44);
  const auto row = [&](int i) { return m[i * 4] * p[0] + m[i * 4 + 1] * p[1] + m[i * 4 + 2] * p[2] + m[i * 4 + 3]; };
  const float depth = row(1);
  const float half_w = at<float>(cam, 0xa4), half_h = at<float>(cam, 0xa8);
  if (depth < 30.0f || half_w <= 0.0f || half_h <= 0.0f) return false;
  *x = (half_w + row(0) * at<float>(cam, 0x8) / depth) * w / (half_w * 2.0f);
  *y = (half_h - row(2) * at<float>(cam, 0xc) / depth) * h / (half_h * 2.0f);
  return true;
}

}  // namespace

bool active() {
  const DWORD now = GetTickCount();
  g_count = int(std::remove_if(g_numbers, g_numbers + g_count, [&](const Number& n) { return now - n.start >= kLifeMs; }) -
                g_numbers);
  if (!g_count) return false;
  // Not over a book, the map or a menu (camera +0x13c = the book view).
  const uint8_t* cam = camera();
  return cam && !cam[0x13c] && !*reinterpret_cast<void* const*>(0x1325a58);
}

void draw(ImFont* font, float w, float h) {
  const uint8_t* cam = camera();
  if (!cam) return;
  ImDrawList* list = ImGui::GetBackgroundDrawList();
  const float scale = std::max(h / 1080.0f, 0.6f);
  const DWORD now = GetTickCount();
  for (int i = 0; i < g_count; ++i) {
    const Number& n = g_numbers[i];
    const float t = float(now - n.start) / float(kLifeMs);
    const float size = (n.kill ? 42.0f : 32.0f) * scale;
    char text[16];
    std::snprintf(text, sizeof(text), n.taken ? "-%d" : "%d", n.amount);
    const ImVec2 box = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    float x, y;
    const bool seen = project(cam, n.pos, w, h, &x, &y);
    if (!seen && !n.taken) continue;
    // In first person the Avatar's head is the camera.
    if (!seen) x = w * 0.5f, y = h * 0.66f;
    if (n.taken) {
      x = std::clamp(x, w * 0.05f, w * 0.95f);
      y = std::clamp(y, h * 0.15f, h * 0.9f);
    }
    x += float(n.lane) * 26.0f * scale - box.x * 0.5f;
    y -= box.y + (1.0f - (1.0f - t) * (1.0f - t)) * 70.0f * scale;
    const float alpha = t < 0.6f ? 1.0f : (1.0f - t) / 0.4f;
    const ImU32 color = n.taken ? IM_COL32(255, 70, 55, int(255 * alpha))
                        : n.kill ? IM_COL32(255, 175, 60, int(255 * alpha))
                                 : IM_COL32(255, 240, 200, int(255 * alpha));
    const ImU32 edge = IM_COL32(0, 0, 0, int(220 * alpha));
    const float o = 2.0f * scale;
    for (const ImVec2 d : {ImVec2(-o, 0), ImVec2(o, 0), ImVec2(0, -o), ImVec2(0, o)})
      list->AddText(font, size, ImVec2(x + d.x, y + d.y), edge, text);
    list->AddText(font, size, ImVec2(x, y), color, text);
  }
}

void install() {
  if (!config().damage_numbers) return;
  static const uint8_t k_lose[] = {0x66, 0x8b, 0x01, 0x8b, 0x54, 0x24, 0x04, 0x56, 0x57};
  hook::install(0x4f1cc0, k_lose, &lose, &g_orig_lose, "health loss (0x4f1cc0, damage numbers)");
}

}  // namespace u9r::damage_numbers
