#pragma once

#include <cstdint>

// [Debug] TraceHits: projectile hits on puzzle targets (RE_NOTES "Target hit"): every script event
// of a Target (1700/1703) or statue (1051) and every collision event 4 involving one of them or a
// projectile, with collision boxes, and each trigger script run 0x54f850 for those objects with the
// state that can make it return early.
namespace u9r::hit_trace {

void install();  // From DllMain.

// Called by orb_target's script event hook (0x624370) for every event when TraceHits is on.
void log_event(int ev, uint8_t* self, uint8_t* other, int a4, int a5);

}  // namespace u9r::hit_trace
