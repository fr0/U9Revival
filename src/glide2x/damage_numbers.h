#pragma once

struct ImFont;

namespace u9r::damage_numbers {

void install();  // From DllMain; [Overlay] DamageNumbers.

// Drawn inside the ImGui frame of quest_log.cpp, which starts one while active() is true.
bool active();
void draw(ImFont* font, float screen_w, float screen_h);

}  // namespace u9r::damage_numbers
