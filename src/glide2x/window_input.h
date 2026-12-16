#pragma once

#include <windows.h>

#include <cstdint>

namespace u9r::glide {

// The game assumes its client area is exactly the Glide resolution. Once we enlarge the window,
// mouse APIs (patched in u9.exe's IAT) and mouse messages are remapped so the game keeps seeing
// coordinates in a game_w x game_h client area mapped onto the picture rectangle `view`.
void set_input_mapping(HWND hwnd, int game_w, int game_h, const RECT& view);

// The TraceInput SetCursorPos wrapper calls ours, hiding u9.exe's return address: it passes it here
// (0 after the call).
void note_set_cursor_caller(uintptr_t caller);

// Overlay window with its own mouse pointer (quest log): while taken, the game keeps reading the cursor
// where it was, its warps only move that position, and the real cursor is free inside the window.
void take_cursor(bool on);
// Once per frame while taken: the real cursor as a fraction of the client area. False when the game is not
// in front.
bool taken_cursor(float* x, float* y);

}  // namespace u9r::glide
