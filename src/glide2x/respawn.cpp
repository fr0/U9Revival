#include "glide2x/respawn.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"

// MonsterGeneratorProcess (vtable 0x7546a0, step 0x5e9a30) runs once per activation of a generator object:
// property 0x81 = chance in percent against rand 1..100, 0x80 = creature (type in the table 0x785be4), 0x82 =
// how many of that type may be within 1900 units. RespawnChance scales the chance where it is read (0x5e9a61).
namespace u9r::respawn {
namespace {

using PropertyFn = int(__fastcall*)(void* handle, void*, int id);

int __fastcall chance(void* handle, void*, int id) {
  const int stock = reinterpret_cast<PropertyFn>(0x4c5640)(handle, nullptr, id);
  if (stock <= 0) return stock;
  // Rounded up, so that only 0 stops a generator that has a small chance.
  const int scaled = std::min((stock * config().respawn_chance + 99) / 100, 100);
  U9R_LOG("respawn: generator chance %d%% -> %d%%", stock, scaled);
  return scaled;
}

}  // namespace

void install() {
  if (config().respawn_chance == 100) return;
  static const uint8_t k_call[] = {0xe8, 0xda, 0xbb, 0xed, 0xff, 0x8b, 0xf8, 0x85, 0xff};
  uint8_t call[sizeof(k_call)];
  std::memcpy(call, k_call, sizeof(call));
  const int32_t rel = int32_t(reinterpret_cast<uintptr_t>(&chance) - (0x5e9a61 + 5));
  std::memcpy(call + 1, &rel, 4);
  if (hook::patch(0x5e9a61, k_call, call, "monster generator chance (0x5e9a61)"))
    U9R_LOG("respawn: %d%% of the original chance", config().respawn_chance);
}

}  // namespace u9r::respawn
