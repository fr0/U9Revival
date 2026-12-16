#pragma once

#include <string>

namespace u9r {

// Entry of static\text.flx as the game has it loaded; empty when missing. Main thread only.
std::wstring game_text_entry(int index);

}  // namespace u9r
