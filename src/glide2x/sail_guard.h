#pragma once

// Sailing with Raven crashed on arrival (user 2026-12-24, to Trinsic; cause: 1.19h activity.flx markers, fixed in
// third_party/u9patch-1.19h): after the map change 0x49f5f3
// calls 0x549580 (when [0xae7c5c] != 0), which resolves the ship (actor record 185 "NPC Ship1") with the
// lazy lookup 0x4c4e40 and uses the result unchecked; a null instance faults at 0x5701f4.
// [Game] SailCrashGuard logs the actors' state on each call and survives that fault.
namespace u9r::sail_guard {

void install();  // From DllMain.

}  // namespace u9r::sail_guard
