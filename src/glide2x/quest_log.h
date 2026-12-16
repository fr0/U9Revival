#pragma once

#include <d3d11.h>

namespace u9r::quest_log {

// [QuestLog] ToggleKey: quest list and journal built from the game's story flags and diary.txt, read
// only. Called once per frame with the back buffer bound, after the picture is composed. Returns true
// when it drew.
bool frame(ID3D11Device* device, ID3D11DeviceContext* ctx, UINT screen_w, UINT screen_h);

// Short message at the top of the screen, also while the log is closed.
void notify(const char* text, DWORD ms);

// The main loop pauses the world while the log is open.
void install();
bool paused();

// While the log is open key presses and the mouse go to it: the message is turned into WM_NULL.
void filter_message(MSG* msg);

}  // namespace u9r::quest_log
