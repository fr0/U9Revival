#include "glide2x/sail_guard.h"

#include <windows.h>

#include <cstdint>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"

namespace u9r::sail_guard {
namespace {

using AttachFn = void(__cdecl*)();
AttachFn orig_attach;

constexpr uintptr_t kRecords = 0x98f31c;  // actor records, 0x13c bytes each
constexpr uintptr_t kAboard = 0xae7c5c;
constexpr uintptr_t kMap = 0xad127c;      // map/grid object, +0x18 current set
constexpr int kRecordSize = 0x13c;

void log_actor(const uint8_t* recs, int id, const char* what) {
  __try {
    const uint8_t* r = recs + id * kRecordSize;
    U9R_LOG("sail guard: %s (record %d) area %d at %d %d %d, state %08x, activity %d, +4c %d, +f4 %d", what, id,
            *reinterpret_cast<const int16_t*>(r + 0x58), *reinterpret_cast<const int32_t*>(r + 0x5c),
            *reinterpret_cast<const int32_t*>(r + 0x60), *reinterpret_cast<const int16_t*>(r + 0x64),
            *reinterpret_cast<const uint32_t*>(r + 0x48), *reinterpret_cast<const uint16_t*>(r + 0x68),
            *reinterpret_cast<const int16_t*>(r + 0x4c), *reinterpret_cast<const int32_t*>(r + 0xf4));
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    U9R_LOG("sail guard: %s (record %d) unreadable", what, id);
  }
}

uintptr_t g_fault_at = 0, g_fault_addr = 0;

int filter(EXCEPTION_POINTERS* ep) {
  if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
  g_fault_at = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
  g_fault_addr = ep->ExceptionRecord->ExceptionInformation[1];
  return EXCEPTION_EXECUTE_HANDLER;
}

bool guarded() {
  __try {
    orig_attach();
    return true;
  } __except (filter(GetExceptionInformation())) {
    return false;
  }
}

void __cdecl attach() {
  const auto* recs = *reinterpret_cast<const uint8_t* const*>(kRecords);
  const auto* map = *reinterpret_cast<const uint8_t* const*>(kMap);
  U9R_LOG("sail guard: re-attach after map change, aboard %d, map set %d", *reinterpret_cast<const int*>(kAboard),
          map ? *reinterpret_cast<const int*>(map + 0x18) : -1);
  if (recs) {
    log_actor(recs, 0, "Avatar");
    log_actor(recs, 9, "Raven");
    log_actor(recs, 185, "ship");
  }
  if (guarded()) {
    U9R_LOG("sail guard: re-attach done");
    return;
  }
  // The C++ unwind of 0x549580's handle locals is skipped: a few object references leak, once.
  U9R_LOG("sail guard: re-attach faulted at %08x (address %08x): ship or Raven not instanced, skipped",
          unsigned(g_fault_at), unsigned(g_fault_addr));
}

}  // namespace

void install() {
  if (!config().sail_crash_guard) return;
  static const uint8_t k_attach[] = {0x6a, 0xff, 0x68, 0x68, 0x06, 0x73, 0x00, 0x64};
  hook::install(0x549580, k_attach, &attach, &orig_attach, "ship re-attach (0x549580, sail guard)");
}

}  // namespace u9r::sail_guard
