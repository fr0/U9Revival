#include "glide2x/quick_save.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/log.h"
#include "glide2x/quest_log.h"

// The game saves only while the journal closes (0x423330: +0x18c set -> 0x51d250(slot +0x17c, 0, name
// +0x180)), and the journal's constructor prepares what the save needs (drops the target lock, takes the
// save picture). So a quicksave opens the journal with the request and its close flag +0x80 already set:
// the main loop then closes it in 0x49f610, before anything is drawn (RE_NOTES "Quicksave"). A quickload
// does the same with the load page's request (+0x190): the close passes it to 0x51dd30, and the load
// 0x51dd50 runs later in the same frame update.
namespace u9r::quick_save {
namespace {

constexpr char kName[] = "Quicksave";  // "Quicksave 1".."Quicksave 5"
constexpr int kRotation = 5;
constexpr uintptr_t kJournal = 0x83d268, kModal = 0x1325a58, kDispatcher = 0x13259c4;
constexpr uintptr_t kAvatar = 0x98f31c, kSaveManager = 0xad126c;
constexpr size_t kJournalSize = 0x1cc;
constexpr DWORD kRequestMs = 1000, kMessageMs = 2500;

using Alloc = void*(__cdecl*)(size_t);                                   // 0x7108f0
using RootGump = uint8_t*(__fastcall*)(void* dispatcher, void*);         // 0x5c3fa0
using JournalCtor = uint8_t*(__fastcall*)(void*, void*, void* root, int book, int mode);  // 0x422580

enum class Action { None, Save, Load };
Action g_requested = Action::None, g_running = Action::None;
DWORD g_request_time = 0;
std::string g_path, g_name;
FILETIME g_before = {};

template <class T>
T& at(void* base, size_t offset) {
  return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + offset);
}

uint8_t* global(uintptr_t address) { return *reinterpret_cast<uint8_t**>(address); }

std::string save_dir() {
  char path[MAX_PATH];
  const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
  const std::string s(path, n);
  return s.substr(0, s.find_last_of('\\') + 1) + "savegame\\";
}

// Save header: "U9:008", then two strings (dword length with the terminator, text); the second is the name.
std::string save_name(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return {};
  std::string name;
  char magic[6];
  uint32_t length = 0;
  if (std::fread(magic, 6, 1, f) == 1 && std::memcmp(magic, "U9:", 3) == 0 && std::fread(&length, 4, 1, f) == 1 &&
      length < 4096 && std::fseek(f, long(length), SEEK_CUR) == 0 && std::fread(&length, 4, 1, f) == 1 && length > 0 &&
      length < 4096) {
    name.resize(length);
    if (std::fread(name.data(), length, 1, f) != 1) name.clear();
    name = name.c_str();
  }
  std::fclose(f);
  return name;
}

FILETIME write_time(const std::string& path) {
  WIN32_FILE_ATTRIBUTE_DATA data = {};
  GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data);
  return data.ftLastWriteTime;
}

struct Target {
  int slot;    // u9game%d.sav
  int number;  // 1..kRotation
};

// 1..kRotation for a quicksave's name, else 0. Plain "Quicksave" (the single slot of the first version) is
// number 1 until it is overwritten.
int quicksave_number(const std::string& name) {
  if (name == kName) return 1;
  for (int i = 1; i <= kRotation; ++i)
    if (name == std::string(kName) + " " + std::to_string(i)) return i;
  return 0;
}

struct Quicksaves {
  int highest = 0;  // Of all saves.
  int slots[kRotation + 1] = {};
  FILETIME times[kRotation + 1] = {};
};

Quicksaves find_quicksaves(const std::string& dir) {
  Quicksaves q;
  WIN32_FIND_DATAA found;
  HANDLE h = FindFirstFileA((dir + "u9game*.sav").c_str(), &found);
  if (h == INVALID_HANDLE_VALUE) return q;
  do {
    int n = 0, used = 0;
    // The pattern also matches names such as u9game8.sav.bak through their short names.
    if (std::sscanf(found.cFileName, "%*6[A-Za-z0-9]%d.%*3[A-Za-z]%n", &n, &used) < 1 || n <= 0) continue;
    if (found.cFileName[used] != '\0') continue;
    q.highest = std::max(q.highest, n);
    const int number = quicksave_number(save_name(dir + found.cFileName));
    // Two files with one number (a copied save): the newer one is the quicksave, the other is left alone.
    if (!number || (q.slots[number] && CompareFileTime(&found.ftLastWriteTime, &q.times[number]) <= 0)) continue;
    q.slots[number] = n;
    q.times[number] = found.ftLastWriteTime;
  } while (FindNextFileA(h, &found));
  FindClose(h);
  return q;
}

// The first number not in use, in a new slot (numbered like the save page does); with all in use, the oldest.
Target save_target(const Quicksaves& q) {
  int oldest = 1;
  for (int i = 1; i <= kRotation; ++i) {
    if (!q.slots[i]) return {q.highest + 1, i};
    if (CompareFileTime(&q.times[i], &q.times[oldest]) < 0) oldest = i;
  }
  return {q.slots[oldest], oldest};
}

// The newest quicksave; slot 0 = there is none.
Target load_target(const Quicksaves& q) {
  int newest = 0;
  for (int i = 1; i <= kRotation; ++i)
    if (q.slots[i] && (!newest || CompareFileTime(&q.times[i], &q.times[newest]) > 0)) newest = i;
  return {q.slots[newest], newest};
}

// The save page's own conditions (0x426a60: Avatar alive, no save disabled; not asked for a load) and those of the Ctrl+S
// handler 0x42de80 (no journal open, UI permission 8), plus no load waiting.
const char* refusal(bool save) {
  uint8_t* avatar = global(kAvatar);
  uint8_t* manager = global(kSaveManager);
  uint8_t* dispatcher = global(kDispatcher);
  if (!avatar || !manager || !dispatcher || !global(0x850228)) return "no game running";
  if (global(kJournal) || global(kModal)) return "a book or menu is open";
  if (save && at<uint16_t>(avatar, 0x34) == 0) return "the Avatar is dead";
  if (at<uint32_t>(avatar, 0x48) & 0x10000000) return "the Avatar is in a conversation";
  if ((save && at<int>(manager, 0x14)) || at<int>(manager, 4) || at<int>(manager, 8)) return "the game does not allow it";
  uint8_t* root = reinterpret_cast<RootGump>(0x5c3fa0)(dispatcher, nullptr);
  uint8_t* ui = root ? at<uint8_t*>(root, 0xd8) : nullptr;
  if (!ui || !ui[8]) return "the game does not allow it";
  return nullptr;
}

void start(Action action) {
  const bool save = action == Action::Save;
  const char* what = save ? "quicksave" : "quickload";
  if (const char* why = refusal(save)) {
    U9R_LOG("%s: refused, %s", what, why);
    quest_log::notify(save ? "Can't save right now" : "Can't load right now", kMessageMs);
    return;
  }
  const std::string dir = save_dir();
  const Quicksaves all = find_quicksaves(dir);
  const Target target = save ? save_target(all) : load_target(all);
  if (!target.slot) {
    U9R_LOG("quickload: no quicksave found");
    quest_log::notify("No quicksave to load", kMessageMs);
    return;
  }
  g_path = dir + "u9game" + std::to_string(target.slot) + ".sav";
  g_name = std::string(kName) + " " + std::to_string(target.number);
  g_before = write_time(g_path);

  // Both blocks are freed by the game, so they come from its heap.
  const auto alloc = reinterpret_cast<Alloc>(0x7108f0);
  void* memory = alloc(kJournalSize);
  char* name = save ? static_cast<char*>(alloc(g_name.size() + 1)) : nullptr;
  if (!memory || (save && !name)) return;
  if (name) std::memcpy(name, g_name.c_str(), g_name.size() + 1);
  U9R_LOG("%s: %s in slot %d", what, g_name.c_str(), target.slot);
  void* root = reinterpret_cast<RootGump>(0x5c3fa0)(global(kDispatcher), nullptr);
  uint8_t* journal = reinterpret_cast<JournalCtor>(0x422580)(memory, nullptr, root, 0, 0);
  *reinterpret_cast<uint8_t**>(kJournal) = journal;
  at<int>(journal, 0x17c) = target.slot;
  at<char*>(journal, 0x180) = name;
  at<int>(journal, save ? 0x18c : 0x190) = 1;
  at<uint8_t>(journal, 0x80) = 1;
  g_running = action;
}

}  // namespace

bool on_key(int binding, bool press) {
  if (!binding) return false;
  const Action action = binding == config().quick_save_key   ? Action::Save
                        : binding == config().quick_load_key ? Action::Load
                                                             : Action::None;
  if (action == Action::None) return false;
  if (press && g_running == Action::None) {
    g_requested = action;
    g_request_time = GetTickCount();
  }
  return true;
}

void on_idle() {
  if (g_requested == Action::None) return;
  const Action action = g_requested;
  g_requested = Action::None;
  if (GetTickCount() - g_request_time <= kRequestMs) start(action);
}

void frame() {
  if (g_running == Action::None || global(kJournal)) return;
  if (g_running == Action::Load) {
    uint8_t* manager = global(kSaveManager);
    if (!manager || at<int>(manager, 8)) return;  // Still waiting for 0x51dd50.
    g_running = Action::None;
    const bool failed = at<int>(manager, 0x18) != 0;
    U9R_LOG("quickload: %s %s", failed ? "FAILED," : "loaded", g_path.c_str());
    quest_log::notify(failed ? "Quickload failed" : ("Loaded: " + g_name).c_str(), kMessageMs);
    return;
  }
  g_running = Action::None;
  const FILETIME now = write_time(g_path);
  const bool saved = CompareFileTime(&now, &g_before) != 0;
  U9R_LOG("quicksave: %s %s", saved ? "wrote" : "FAILED, not written:", g_path.c_str());
  quest_log::notify(saved ? ("Saved: " + g_name).c_str() : "Quicksave failed", kMessageMs);
}

}  // namespace u9r::quick_save
