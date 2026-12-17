#include "glide2x/game_text.h"

#include <windows.h>

#include <cstdint>

namespace u9r {

// The game holds text.flx open with share mode 0, so it cannot be opened a second time: the entries are
// read through its own archive object [0xae7c48], with the functions its dialogue lines use (0x616060).
std::wstring game_text_entry(int index) {
  using SizeFn = bool(__fastcall*)(int index, int* chars);     // 0x5458d0
  using ReadFn = bool(__fastcall*)(int index, wchar_t* text);  // 0x545930
  if (index < 0 || !*reinterpret_cast<void* const*>(uintptr_t(0xae7c48))) return {};
  int chars = 0;
  if (!reinterpret_cast<SizeFn>(0x5458d0)(index, &chars) || chars <= 0 || chars > 0x10000) return {};
  std::wstring text(size_t(chars), L'\0');
  if (!reinterpret_cast<ReadFn>(0x545930)(index, text.data())) return {};
  return text.c_str();  // The stored text ends with a terminator.
}

}  // namespace u9r
