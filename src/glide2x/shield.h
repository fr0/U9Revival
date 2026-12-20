#pragma once

#include <windows.h>

#include <cstdint>

namespace u9r::shield {

void install();  // From DllMain; [Game] BlockAbsorb, BlockBonus and ParryWindowMs.

// [Input] RightClickBlock: in combat mode the right button raises the shield instead of walking. A message
// taken from the queue becomes a key message with VK_RBUTTON, so it passes the game's keyboard gate 0x49a6a0
// like any key; on_key then gets it at the keymap dispatch (strafe.cpp) and returns true when it was this one.
void filter_message(MSG* msg);
bool on_key(uint32_t vk, uint32_t keys);
// Once per frame. The game does not raise the shield in the middle of a swing or a stagger; a held key repeats
// until it does, a mouse button has to be repeated here.
void frame();
void focus_lost();  // The release may never arrive.

// A save was loaded: item handles from before it are no longer valid.
void forget_items();

}  // namespace u9r::shield
