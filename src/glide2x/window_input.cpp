#include "glide2x/window_input.h"

#include <intrin.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "core/config.h"
#include "core/hook.h"
#include "core/iat.h"
#include "core/log.h"
#include "glide2x/camera_patch.h"
#include "glide2x/input_trace.h"
#include "glide2x/quest_log.h"
#include "glide2x/quick_save.h"
#include "glide2x/shield.h"
#include "glide2x/strafe.h"

namespace u9r::glide {
namespace {

// The game's mouse code assumes a 640x480-style client area (it clamps the cursor to 1..637 x
// 1..477) and does mouse look by reading the cursor and warping it back toward the center every
// event (0x498780). Mapping that onto a bigger window through the real cursor loses precision and
// races with the WM_MOUSEMOVE messages the warps generate (rotation then only advances every other
// frame). Instead the game gets a virtual cursor in game coordinates, moved by raw mouse deltas;
// the real cursor stays clipped inside the window while it is active.
struct State {
  HWND hwnd = nullptr;
  int game_w = 640, game_h = 480;
  RECT view{0, 0, 640, 480};  // Picture rectangle in real client coordinates.
  double x = 320.0, y = 240.0;  // Virtual cursor, game client coordinates.
  RECT clip{0, 0, 640, 480};  // Game client coordinates, exclusive right/bottom.
  bool active = false;
} g;

WNDPROC g_original_wndproc = nullptr;
HWND g_subclassed = nullptr;

using GetCursorPosFn = BOOL(WINAPI*)(LPPOINT);
using SetCursorPosFn = BOOL(WINAPI*)(int, int);
using ClipCursorFn = BOOL(WINAPI*)(const RECT*);
using GetClientRectFn = BOOL(WINAPI*)(HWND, LPRECT);
GetCursorPosFn g_get_cursor_pos = ::GetCursorPos;
SetCursorPosFn g_set_cursor_pos = ::SetCursorPos;
ClipCursorFn g_clip_cursor = ::ClipCursor;
GetClientRectFn g_get_client_rect = ::GetClientRect;

bool g_taken = false;
POINT g_taken_pos{};  // Screen position the game sees while g_taken.
RECT g_taken_clip{};  // Clip rectangle to put back.

POINT client_origin() {
  POINT o{0, 0};
  ClientToScreen(g.hwnd, &o);
  return o;
}

void clamp_cursor() {
  g.x = std::clamp(g.x, double(g.clip.left), double(g.clip.right) - 1.0);
  g.y = std::clamp(g.y, double(g.clip.top), double(g.clip.bottom) - 1.0);
}

POINT cursor() { return {LONG(std::floor(g.x)), LONG(std::floor(g.y))}; }

// Keeps the real cursor parked inside the picture while the game is active, so clicks land on our
// window and raw deltas keep coming at the screen edges.
void confine_real_cursor(bool on) {
  if (on && g.hwnd) {
    POINT o = client_origin();
    LONG cx = o.x + (g.view.left + g.view.right) / 2, cy = o.y + (g.view.top + g.view.bottom) / 2;
    RECT r{cx, cy, cx + 1, cy + 1};
    g_clip_cursor(&r);
  } else {
    g_clip_cursor(nullptr);
  }
}

BOOL WINAPI hook_GetCursorPos(LPPOINT p) {
  if (!g.hwnd || !p) return g_get_cursor_pos(p);
  POINT o = client_origin(), c = cursor();
  *p = {o.x + c.x, o.y + c.y};
  return TRUE;
}

BOOL WINAPI hook_SetCursorPos(int x, int y) {
  if (!g.hwnd) return g_set_cursor_pos(x, y);
  POINT o = client_origin();
  // Keep the sub-pixel remainder so slow motion is not lost on every recentering warp.
  g.x = (x - o.x) + (g.x - std::floor(g.x));
  g.y = (y - o.y) + (g.y - std::floor(g.y));
  clamp_cursor();
  return TRUE;
}

BOOL WINAPI hook_ClipCursor(const RECT* rc) {
  if (!g.hwnd) return g_clip_cursor(rc);
  if (rc) {
    POINT o = client_origin();
    g.clip.left = std::clamp<LONG>(rc->left - o.x, 0, g.game_w - 1);
    g.clip.top = std::clamp<LONG>(rc->top - o.y, 0, g.game_h - 1);
    g.clip.right = std::clamp<LONG>(rc->right - o.x, g.clip.left + 1, g.game_w);
    g.clip.bottom = std::clamp<LONG>(rc->bottom - o.y, g.clip.top + 1, g.game_h);
  } else {
    g.clip = {0, 0, g.game_w, g.game_h};
  }
  clamp_cursor();
  return TRUE;
}

// Default mode replicates stock nGlide's u9.exe IAT hooks (glide2x_nglide.dll 0x10002630..0x10003080):
// the game window becomes a game_w x game_h "screen" at the origin. ClientToScreen
// is identity, Get{Client,Window}Rect report the game size, the cursor is scaled between the
// picture rectangle and game coordinates, and PeekMessageA rewrites mouse/WM_MOVE/WM_SIZE params.

using ClientToScreenFn = BOOL(WINAPI*)(HWND, LPPOINT);
using GetWindowRectFn = BOOL(WINAPI*)(HWND, LPRECT);
using PeekMessageAFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
GetWindowRectFn g_get_window_rect = ::GetWindowRect;
PeekMessageAFn g_peek_message = ::PeekMessageA;

// Game <-> real pixels in integer math. real = round(game * view / game_size) (SetCursorPos) and
// game = floor((real + 0.5) * game_size / view) are exact inverses for any view >= game size, so the
// mouse-look recenter warp reads back as zero motion. With a non-integer scale (e.g. 854 -> 2560)
// a plain floor(real / scale) returned center - 1 and the camera drifted up/left every frame.
LONG game_to_real(LONG v, LONG view, LONG game) { return LONG((2LL * v * view + game) / (2LL * game)); }
LONG real_to_game(LONG v, LONG view, LONG game) {
  long long n = (2LL * v + 1) * game, d = 2LL * view;
  return LONG(n >= 0 ? n / d : -((-n + d - 1) / d));
}

POINT real_client_to_game(LONG x, LONG y) {
  return {real_to_game(x - g.view.left, g.view.right - g.view.left, g.game_w),
          real_to_game(y - g.view.top, g.view.bottom - g.view.top, g.game_h)};
}

// --- Smooth mouse look ---------------------------------------------------------------------------
// Mouse look in mouse_event_process (0x498780, block 0x49945a) turns by whole UI units: heading
// [ctl+0x44] -= (x - prev_x) * 0.00125 (0x49949f) and pitch [ctl+0x4c] -= (prev_y - y) * 0.00125
// (0x4995eb / 0x49960c, sign by the invert flag 0x787318), and skips both when the integer x / y did
// not change (0x499479 / 0x499598). One UI unit is 3 real pixels at 854x480 on 1440p, so slow turns
// advance in steps. These patches feed the exact real cursor motion since the last mouse-look event,
// in fractional UI units, and turn whenever there is any. The game's integer cursor bookkeeping and
// recentering warps are unchanged, so speed and pointer acceleration match stock.
bool g_smooth = false;
POINT g_look_last{};              // Real cursor (screen) at the last sample or mouse-look warp.
LONG g_pend_x = 0, g_pend_y = 0;  // Real pixels moved by the user, not yet turned.
bool g_look_valid = false;        // g_look_last has followed the cursor through mouse look only.
float g_look_dx = 0.0f, g_look_pitch = 0.0f;  // Replace x - prev_x and prev_y - y.
int g_look_move_x = 0, g_look_move_y = 0;
uintptr_t g_set_cursor_caller = 0;  // From the TraceInput wrapper, which hides the game's return address.

// Return addresses of the two recentering warps of the mouse-look block (yaw block, pitch block).
// Any other warp (free cursor edges, mode switches) ends the tracking.
constexpr uintptr_t kLookWarpYaw = 0x49958d, kLookWarpPitch = 0x499744;

void __cdecl look_sample(int dx_int, int dy_int) {
  POINT c{};
  const bool usable = g.hwnd && GetForegroundWindow() == g.hwnd && g_get_cursor_pos(&c);
  const LONG view_w = g.view.right - g.view.left, view_h = g.view.bottom - g.view.top;
  bool exact = false;
  if (usable && g_look_valid && view_w > 0 && view_h > 0) {
    g_pend_x += c.x - g_look_last.x;
    g_pend_y += c.y - g_look_last.y;
    // A quarter screen in one event is not motion we followed (focus change, an unseen warp).
    exact = std::abs(g_pend_x) < view_w / 4 && std::abs(g_pend_y) < view_h / 4;
  }
  if (usable && !exact) {
    // Tracking (re)starts here: after the journal, a book or any free-cursor spell the game's prev_x /
    // prev_y are from before it, so x - prev_x is the path to wherever the closing click was and the
    // camera jumped 20-33 degrees (TraceFollow 2026-11-29). Resync without turning.
    g_look_dx = g_look_pitch = 0.0f;
  } else if (exact) {
    const double ui_per_game_x = camera::ui_centered() ? 480.0 / g.game_h : 640.0 / g.game_w;
    g_look_dx = float(g_pend_x * (double(g.game_w) / view_w) * ui_per_game_x);
    g_look_pitch = float(-g_pend_y * 480.0 / view_h);
  } else {
    g_look_dx = float(dx_int);
    g_look_pitch = float(-dy_int);
  }
  g_look_move_x = g_look_dx != 0.0f;
  g_look_move_y = g_look_pitch != 0.0f;
  g_pend_x = g_pend_y = 0;
  g_look_last = c;
  g_look_valid = usable;
  if (config().trace_input)
    input_trace_note("look int %d,%d used %.3f,%.3f %s", dx_int, dy_int, g_look_dx, -g_look_pitch,
                     exact ? "exact" : "int");
}

// At 0x499477: "cmp eax,ecx; je 0x49958d" (eax = x [esi+4], ecx = prev_x [ebp+0xdc]).
uintptr_t g_yaw_take = 0x49947f, g_yaw_skip = 0x49958d;
__declspec(naked) void look_yaw_branch() {
  __asm {
    pushad
    mov edx, dword ptr [esi + 8]
    sub edx, dword ptr [ebp + 0xe0]
    sub eax, ecx
    push edx
    push eax
    call look_sample
    add esp, 8
    popad
    cmp eax, ecx
    jne take
    cmp dword ptr [g_look_move_x], 0
    je skip
  take:
    jmp dword ptr [g_yaw_take]
  skip:
    jmp dword ptr [g_yaw_skip]
  }
}

// At 0x49949f: "fild dword ptr [esp+0x14] (x - prev_x); mov edx,[edx+0xc0]".
uintptr_t g_yaw_back = 0x4994a9;
__declspec(naked) void look_yaw_amount() {
  __asm {
    fld dword ptr [g_look_dx]
    mov edx, dword ptr [edx + 0xc0]
    jmp dword ptr [g_yaw_back]
  }
}

// At 0x499596: "cmp edx,eax; je 0x499744" (edx = y [esi+8], eax = prev_y [ebp+0xe0]).
uintptr_t g_pitch_take = 0x49959e, g_pitch_skip = 0x499744;
__declspec(naked) void look_pitch_branch() {
  __asm {
    cmp edx, eax
    jne take
    cmp dword ptr [g_look_move_y], 0
    je skip
  take:
    jmp dword ptr [g_pitch_take]
  skip:
    jmp dword ptr [g_pitch_skip]
  }
}

// At 0x4995eb / 0x49960c: "fild dword ptr [esp+0x58] (prev_y - y); mov reg,[reg+0xc0]".
uintptr_t g_pitch_back_a = 0x4995f5, g_pitch_back_b = 0x499616;
__declspec(naked) void look_pitch_amount_a() {
  __asm {
    fld dword ptr [g_look_pitch]
    mov eax, dword ptr [edx + 0xc0]
    jmp dword ptr [g_pitch_back_a]
  }
}
__declspec(naked) void look_pitch_amount_b() {
  __asm {
    fld dword ptr [g_look_pitch]
    mov edi, dword ptr [edi + 0xc0]
    jmp dword ptr [g_pitch_back_b]
  }
}

void install_smooth_look() {
  struct Site {
    uintptr_t addr;
    uint8_t bytes[10];
    size_t len;
    void (*stub)();
    const char* name;
  };
  static const Site kSites[] = {
      {0x499477, {0x3b, 0xc1, 0x0f, 0x84, 0x0e, 0x01, 0x00, 0x00}, 8, &look_yaw_branch, "mouse look yaw branch"},
      {0x49949f, {0xdb, 0x44, 0x24, 0x14, 0x8b, 0x92, 0xc0, 0x00, 0x00, 0x00}, 10, &look_yaw_amount, "mouse look yaw"},
      {0x499596, {0x3b, 0xd0, 0x0f, 0x84, 0xa6, 0x01, 0x00, 0x00}, 8, &look_pitch_branch, "mouse look pitch branch"},
      {0x4995eb, {0xdb, 0x44, 0x24, 0x58, 0x8b, 0x82, 0xc0, 0x00, 0x00, 0x00}, 10, &look_pitch_amount_a, "mouse look pitch"},
      {0x49960c, {0xdb, 0x44, 0x24, 0x58, 0x8b, 0xbf, 0xc0, 0x00, 0x00, 0x00}, 10, &look_pitch_amount_b, "mouse look pitch (inverted)"}};
  for (const Site& s : kSites) {
    if (std::memcmp(reinterpret_cast<void*>(s.addr), s.bytes, s.len) != 0) {
      U9R_LOG("input: smooth mouse look skipped (unexpected code at 0x%x)", unsigned(s.addr));
      return;
    }
  }
  for (const Site& s : kSites) {
    uint8_t code[10];
    std::memset(code, 0x90, sizeof(code));
    code[0] = 0xe9;
    const int32_t rel = int32_t(reinterpret_cast<uintptr_t>(s.stub) - (s.addr + 5));
    std::memcpy(code + 1, &rel, 4);
    hook::write(s.addr, code, s.len);
  }
  g_smooth = true;
  U9R_LOG("input: smooth mouse look on");
}

BOOL WINAPI ng_GetCursorPos(LPPOINT p) {
  BOOL ok = g_get_cursor_pos(p);
  if (ok && p && g_taken) *p = g_taken_pos;
  if (!ok || !p || !g.hwnd) return ok;
  POINT o = client_origin();
  *p = real_client_to_game(p->x - o.x, p->y - o.y);
  return TRUE;
}

BOOL WINAPI ng_SetCursorPos(int x, int y) {
  if (!g.hwnd) return g_set_cursor_pos(x, y);
  POINT o = client_origin();
  const int sx = o.x + g.view.left + game_to_real(x, g.view.right - g.view.left, g.game_w);
  const int sy = o.y + g.view.top + game_to_real(y, g.view.bottom - g.view.top, g.game_h);
  if (g_taken) {
    g_taken_pos = {sx, sy};
    return TRUE;
  }
  if (g_smooth) {
    // A warp is not user motion: keep what the user moved since the last sample, then follow the
    // cursor from the warp target.
    const uintptr_t caller =
        g_set_cursor_caller ? g_set_cursor_caller : reinterpret_cast<uintptr_t>(_ReturnAddress());
    POINT c{};
    if (g_look_valid && (caller == kLookWarpYaw || caller == kLookWarpPitch) && g_get_cursor_pos(&c)) {
      g_pend_x += c.x - g_look_last.x;
      g_pend_y += c.y - g_look_last.y;
      g_look_last = {sx, sy};
    } else {
      g_look_valid = false;
    }
  }
  return g_set_cursor_pos(sx, sy);
}

BOOL WINAPI ng_ClientToScreen(HWND hwnd, LPPOINT p) {
  if (g.hwnd && hwnd == g.hwnd) return p != nullptr;
  return ::ClientToScreen(hwnd, p);
}

BOOL WINAPI ng_GetWindowRect(HWND hwnd, LPRECT rc) {
  if (g.hwnd && hwnd == g.hwnd && rc) {
    *rc = {0, 0, g.game_w, g.game_h};
    return TRUE;
  }
  return g_get_window_rect(hwnd, rc);
}

// HUD belt slots: F1..F12 are bound to shortcut_beltF1..F12 (registered at 0x497feb) and their
// handler 0x49c7d0 takes the slot from the key itself (VK - 0x70), so no other key can be bound to
// them in the keymap. An [Input] BeltKeyN key (VK | 0x800 extended) is rewritten to VK_F1 + N - 1
// with the F key's scan code before the game sees the message (not while Ctrl or Alt is held); its
// event and binding lookup are then the stock F key's. The game's loop 0x5d6f70 takes messages from PeekMessageA, or from
// GetMessageA while [0xaea244] is set.
bool any_belt_key() {
  for (int k : config().belt_keys)
    if (k) return true;
  return false;
}

void belt_key(MSG* m) {
  if (m->message != WM_KEYDOWN && m->message != WM_KEYUP && m->message != WM_SYSKEYDOWN && m->message != WM_SYSKEYUP)
    return;
  // With Ctrl or Alt held the key stays itself, so its Ctrl+/Alt+ game bindings keep working.
  if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0) return;
  const int code = int(m->wParam & 0xff) | ((m->lParam & (1 << 24)) ? 0x800 : 0);
  for (int i = 0; i < 12; ++i) {
    if (config().belt_keys[i] != code) continue;
    const UINT vk = VK_F1 + i;
    m->wParam = vk;
    m->lParam = (m->lParam & ~LPARAM(0x01ff0000)) | LPARAM(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16);
    return;
  }
}

using GetMessageAFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
GetMessageAFn g_get_message = ::GetMessageA;
PeekMessageAFn g_belt_peek = ::PeekMessageA;

BOOL WINAPI belt_GetMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max) {
  const BOOL got = g_get_message(msg, hwnd, min, max);
  if (got > 0 && msg) {
    quest_log::filter_message(msg);
    shield::filter_message(msg);
    belt_key(msg);
  }
  return got;
}

// Return address of the PeekMessageA call in the game's message loop 0x5d6f70.
constexpr uintptr_t kPumpReturn = 0x5d6fc0;

BOOL WINAPI belt_PeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
  const BOOL got = g_belt_peek(msg, hwnd, min, max, remove);
  if (!got && reinterpret_cast<uintptr_t>(_ReturnAddress()) == kPumpReturn) quick_save::on_idle();
  if (got && msg) {
    if (remove & PM_REMOVE) {
      quest_log::filter_message(msg);
      shield::filter_message(msg);
    }
    belt_key(msg);
  }
  return got;
}

BOOL WINAPI ng_PeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
  BOOL got = g_peek_message(msg, hwnd, min, max, remove);
  if (!got && reinterpret_cast<uintptr_t>(_ReturnAddress()) == kPumpReturn) quick_save::on_idle();
  if (g.hwnd) {
    static bool foreground = true;
    const bool now = GetForegroundWindow() == g.hwnd;
    if (!now) g_look_valid = false;
    if (foreground && !now) {
      strafe::focus_lost();
      shield::focus_lost();
    }
    foreground = now;
  }
  if (got && msg) {
    if (remove & PM_REMOVE) {
      quest_log::filter_message(msg);
      shield::filter_message(msg);
    }
    belt_key(msg);
  }
  if (!got || !msg || !g.hwnd || msg->hwnd != g.hwnd) return got;
  switch (msg->message) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK: {
      POINT c = real_client_to_game(GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam));
      msg->lParam = MAKELPARAM(c.x, c.y);
      break;
    }
    case WM_MOUSEWHEEL: {
      POINT o = client_origin();
      POINT c = real_client_to_game(GET_X_LPARAM(msg->lParam) - o.x, GET_Y_LPARAM(msg->lParam) - o.y);
      msg->lParam = MAKELPARAM(c.x, c.y);
      break;
    }
    case WM_MOVE: msg->lParam = 0; break;
    case WM_SIZE: msg->lParam = MAKELPARAM(g.game_w, g.game_h); break;
  }
  return got;
}

// The game sets its window class cursor on every WM_MOUSEMOVE (0x5d87c0) but draws its own
// cursor; under the original fullscreen DirectDraw/Glide setup the system one was never visible.
HCURSOR WINAPI hook_SetCursor(HCURSOR) { return ::SetCursor(nullptr); }

BOOL WINAPI hook_GetClientRect(HWND hwnd, LPRECT rc) {
  if (hwnd && hwnd == g.hwnd && rc) {
    *rc = {0, 0, g.game_w, g.game_h};
    return TRUE;
  }
  return g_get_client_rect(hwnd, rc);
}

LPARAM cursor_lparam() {
  POINT c = cursor();
  return MAKELPARAM(c.x, c.y);
}

void on_raw_input(HRAWINPUT handle) {
  if (g_taken) return;
  RAWINPUT ri;
  UINT size = sizeof(ri);
  if (GetRawInputData(handle, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return;
  if (ri.header.dwType != RIM_TYPEMOUSE || (ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
  LONG dx = ri.data.mouse.lLastX, dy = ri.data.mouse.lLastY;
  if (!dx && !dy) return;
  double scale = config().mouse_scale;
  g.x += dx * scale;
  g.y += dy * scale;
  clamp_cursor();
  WPARAM keys = (GetKeyState(VK_LBUTTON) < 0 ? MK_LBUTTON : 0) | (GetKeyState(VK_RBUTTON) < 0 ? MK_RBUTTON : 0) |
                (GetKeyState(VK_MBUTTON) < 0 ? MK_MBUTTON : 0) | (GetKeyState(VK_SHIFT) < 0 ? MK_SHIFT : 0) |
                (GetKeyState(VK_CONTROL) < 0 ? MK_CONTROL : 0);
  PostMessageA(g.hwnd, WM_MOUSEMOVE, keys, cursor_lparam());
}

void set_active(bool active) {
  g.active = active;
  confine_real_cursor(active);
}

// Window lifecycle log: the game quit right after an Alt+Tab (user 2026-11-14) through an orderly
// grSstWinClose; 0x49e7d0 only calls PostQuitMessage on WM_DESTROY. These record who closes it.
using PostQuitMessageFn = void(WINAPI*)(int);
using DestroyWindowFn = BOOL(WINAPI*)(HWND);
using PostMessageAFn = BOOL(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
PostQuitMessageFn g_post_quit = nullptr;
DestroyWindowFn g_destroy_window = nullptr;
PostMessageAFn g_post_message = nullptr;

void WINAPI hook_PostQuitMessage(int code) {
  U9R_LOG("window: PostQuitMessage(%d) from %p", code, _ReturnAddress());
  g_post_quit(code);
}
BOOL WINAPI hook_DestroyWindow(HWND hwnd) {
  U9R_LOG("window: DestroyWindow(%p) from %p (game window %p)", hwnd, _ReturnAddress(), g_subclassed);
  return g_destroy_window(hwnd);
}
BOOL WINAPI hook_PostMessageA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_CLOSE || msg == WM_QUIT || msg == WM_DESTROY || msg == WM_SYSCOMMAND)
    U9R_LOG("window: PostMessageA(%p, %04x, %08lx) from %p", hwnd, msg, static_cast<unsigned long>(wp), _ReturnAddress());
  return g_post_message(hwnd, msg, wp, lp);
}

LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ACTIVATEAPP:
    case WM_ACTIVATE:
    case WM_SIZE:
    case WM_CLOSE:
    case WM_DESTROY:
    case WM_DISPLAYCHANGE:
      U9R_LOG("window: message %04x wp %08lx lp %08lx", msg, static_cast<unsigned long>(wp), static_cast<unsigned long>(lp));
      break;
    case WM_SYSCOMMAND:
      U9R_LOG("window: WM_SYSCOMMAND %04lx", static_cast<unsigned long>(wp & 0xfff0));
      break;
    default:
      break;
  }
  switch (msg) {
    case WM_INPUT:
      if (g.active) on_raw_input(reinterpret_cast<HRAWINPUT>(lp));
      break;
    case WM_ACTIVATE: set_active(LOWORD(wp) != WA_INACTIVE); break;
    case WM_DESTROY: set_active(false); break;
    case WM_SETCURSOR:
      // The game draws its own cursor.
      if (LOWORD(lp) == HTCLIENT) {
        SetCursor(nullptr);
        return TRUE;
      }
      break;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK: lp = cursor_lparam(); break;
    case WM_MOUSEWHEEL: {
      POINT o = client_origin(), c = cursor();
      lp = MAKELPARAM(o.x + c.x, o.y + c.y);
      break;
    }
  }
  return CallWindowProcA(g_original_wndproc, hwnd, msg, wp, lp);
}

void patch_imports() {
  static bool done = false;
  if (done) return;
  done = true;
  HMODULE exe = GetModuleHandleW(nullptr);
  g_post_quit = reinterpret_cast<PostQuitMessageFn>(patch_iat(exe, "USER32.dll", "PostQuitMessage", reinterpret_cast<void*>(&hook_PostQuitMessage)));
  g_destroy_window = reinterpret_cast<DestroyWindowFn>(patch_iat(exe, "USER32.dll", "DestroyWindow", reinterpret_cast<void*>(&hook_DestroyWindow)));
  g_post_message = reinterpret_cast<PostMessageAFn>(patch_iat(exe, "USER32.dll", "PostMessageA", reinterpret_cast<void*>(&hook_PostMessageA)));
  U9R_LOG("window: lifecycle log (PostQuitMessage %d, DestroyWindow %d, PostMessageA %d)", g_post_quit != nullptr,
          g_destroy_window != nullptr, g_post_message != nullptr);
  if (!patch_iat(exe, "USER32.dll", "SetCursor", reinterpret_cast<void*>(&hook_SetCursor))) {
    U9R_LOG("input: u9.exe does not import SetCursor");
  }
  auto patch = [&](const char* name, void* hook, auto& original) {
    if (void* o = patch_iat(exe, "USER32.dll", name, hook)) {
      original = reinterpret_cast<std::remove_reference_t<decltype(original)>>(o);
    } else {
      U9R_LOG("input: u9.exe does not import %s", name);
    }
  };
  if (any_belt_key() || config().quest_log_key || config().right_click_block)
    patch("GetMessageA", reinterpret_cast<void*>(&belt_GetMessageA), g_get_message);
  if (any_belt_key()) {
    U9R_LOG("input: belt slot keys %x %x %x %x %x %x %x %x %x %x %x %x", config().belt_keys[0], config().belt_keys[1],
            config().belt_keys[2], config().belt_keys[3], config().belt_keys[4], config().belt_keys[5],
            config().belt_keys[6], config().belt_keys[7], config().belt_keys[8], config().belt_keys[9],
            config().belt_keys[10], config().belt_keys[11]);
  }
  if (!config().virtual_cursor) {
    ClientToScreenFn unused = nullptr;  // u9.exe does not import ScreenToClient
    patch("GetCursorPos", reinterpret_cast<void*>(&ng_GetCursorPos), g_get_cursor_pos);
    patch("SetCursorPos", reinterpret_cast<void*>(&ng_SetCursorPos), g_set_cursor_pos);
    patch("ClientToScreen", reinterpret_cast<void*>(&ng_ClientToScreen), unused);
    patch("GetClientRect", reinterpret_cast<void*>(&hook_GetClientRect), g_get_client_rect);
    patch("GetWindowRect", reinterpret_cast<void*>(&ng_GetWindowRect), g_get_window_rect);
    patch("PeekMessageA", reinterpret_cast<void*>(&ng_PeekMessageA), g_peek_message);
    if (config().smooth_mouse_look) install_smooth_look();
    return;
  }
  patch("GetCursorPos", reinterpret_cast<void*>(&hook_GetCursorPos), g_get_cursor_pos);
  patch("SetCursorPos", reinterpret_cast<void*>(&hook_SetCursorPos), g_set_cursor_pos);
  patch("ClipCursor", reinterpret_cast<void*>(&hook_ClipCursor), g_clip_cursor);
  patch("GetClientRect", reinterpret_cast<void*>(&hook_GetClientRect), g_get_client_rect);
  if (any_belt_key() || config().quest_log_key || config().quick_save_key || config().quick_load_key ||
      config().right_click_block)
    patch("PeekMessageA", reinterpret_cast<void*>(&belt_PeekMessageA), g_belt_peek);
}

}  // namespace

void take_cursor(bool on) {
  if (on == g_taken || !g.hwnd) return;
  if (on) {
    g_get_cursor_pos(&g_taken_pos);
    ::GetClipCursor(&g_taken_clip);
  } else if (GetForegroundWindow() == g.hwnd) {
    ::ClipCursor(&g_taken_clip);
    g_set_cursor_pos(g_taken_pos.x, g_taken_pos.y);
  }
  g_taken = on;
  g_look_valid = false;  // The way back is not mouse look.
}

bool taken_cursor(float* x, float* y) {
  RECT rc{};
  POINT c{};
  if (!g_taken || GetForegroundWindow() != g.hwnd || !::GetClientRect(g.hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0)
    return false;
  const POINT o = client_origin();
  // Again every frame: Windows drops the clip on a focus change.
  const RECT window{o.x, o.y, o.x + rc.right, o.y + rc.bottom};
  ::ClipCursor(&window);
  if (!::GetCursorPos(&c)) return false;
  *x = float(c.x - o.x) / float(rc.right);
  *y = float(c.y - o.y) / float(rc.bottom);
  return true;
}

void note_set_cursor_caller(uintptr_t caller) { g_set_cursor_caller = caller; }

void set_input_mapping(HWND hwnd, int game_w, int game_h, const RECT& view) {
  patch_imports();
  ::SetCursor(nullptr);
  // Like stock nGlide; DefWindowProc's WM_SETCURSOR would otherwise restore the class arrow.
  while (ShowCursor(FALSE) >= 0) {
  }
  g.hwnd = hwnd;
  g.game_w = game_w;
  g.game_h = game_h;
  g.view = view;
  if (!config().virtual_cursor) {
    U9R_LOG("input: nGlide-style mapping %dx%d -> (%ld,%ld)-(%ld,%ld)", game_w, game_h, view.left, view.top, view.right,
            view.bottom);
    return;
  }
  g.clip = {0, 0, game_w, game_h};
  clamp_cursor();
  if (hwnd != g_subclassed) {
    // ANSI on purpose: the game's window is created with CreateWindowExA.
    g_original_wndproc =
        reinterpret_cast<WNDPROC>(SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&wndproc)));
    g_subclassed = hwnd;
    RAWINPUTDEVICE rid{0x01, 0x02, 0, hwnd};  // Generic desktop / mouse
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
      U9R_LOG("input: RegisterRawInputDevices failed (%lu)", GetLastError());
    }
  }
  set_active(GetForegroundWindow() == hwnd);
  U9R_LOG("input: virtual cursor %dx%d, picture at (%ld,%ld)-(%ld,%ld), mouse scale %.2f", game_w, game_h, view.left,
          view.top, view.right, view.bottom, config().mouse_scale);
}

}  // namespace u9r::glide
