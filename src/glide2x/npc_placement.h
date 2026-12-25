#pragma once

#include <cstdint>

// NPCs placed on top of furniture (original-game bug; Ultima Codex: they "suddenly appear standing on
// top of desks, chairs or chests"). The move-to-destination routine 0x57c9b0 places an actor through
// 0x57cd10 with a step-up limit of its walking step + 50 (and walking step x ring in its stuck
// fallback), so ground up to ~90 units above the destination is accepted: a counter next to the
// destination wins over the floor. [Game] NpcPlacementFix limits those calls to the walking step.
namespace u9r::npc_placement {

void install();  // From DllMain.
void on_frame();
// Object fade hook: each object about to be drawn (0x55feae), with its fade; matches the traced NPC by position.
void note_drawn(const uint8_t* obj, float fade);  // Main thread, end of every frame: [Debug] TraceNpc record changes.

}  // namespace u9r::npc_placement
