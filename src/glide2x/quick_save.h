#pragma once

#include <cstdint>

namespace u9r::quick_save {

// [Game] QuickSaveKey and QuickLoadKey. Called with each key event that passed the game's keyboard gate 0x49a6a0 (so never
// during a conversation or cutscene); returns true when the event was one of them and is used up.
bool on_key(int binding, bool press);

// The main loop's message pump is empty: nothing is being dispatched or drawn. Starts a requested save or load.
void on_idle();

// Once per frame: reports the result when the save or load is done.
void frame();

}  // namespace u9r::quick_save
