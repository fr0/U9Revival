#pragma once

// [Game] OrbTargetFix: Deceit's face block puzzle at high frame rates (RE_NOTES "Deceit face block").
// Also owns the script event hook (0x624370) that TraceHits logs from.
namespace u9r::orb_target {

void install();  // From DllMain.

}  // namespace u9r::orb_target
