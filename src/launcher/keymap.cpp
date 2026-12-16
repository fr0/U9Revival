#include "launcher/keymap.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>
#include <utility>

namespace u9r::launcher::keys {
namespace {

// The game's key name table (u9.exe 0x788e00, 112 entries of name[20] + u16; a high byte marks
// an extended key). Names are matched case-insensitively.
struct KeyName {
  const char* name;
  int code;
};
constexpr int E = kExtended;
const KeyName kNames[] = {
    {"Backspace", 0x08}, {"Tab", 0x09}, {"Clear", 0x0c}, {"Enter", 0x0d}, {"KeypadEnter", 0x0d | E},
    {"Shift", 0x10}, {"Ctrl", 0x11}, {"Ctrl", 0x11 | E}, {"Alt", 0x12}, {"Alt", 0x12 | E}, {"Pause", 0x13},
    {"CapsLock", 0x14}, {"ESC", 0x1b}, {"ESCAPE", 0x1b}, {"Space", 0x20}, {"PageUp", 0x21 | E},
    {"KeyPadPageUp", 0x21}, {"PageDown", 0x22 | E}, {"KeyPadPageDown", 0x22}, {"End", 0x23 | E},
    {"KeyPadEnd", 0x23}, {"Home", 0x24 | E}, {"KeyPadHome", 0x24}, {"Left", 0x25 | E}, {"KeyPadLeft", 0x25},
    {"Up", 0x26 | E}, {"KeyPadUp", 0x26}, {"Right", 0x27 | E}, {"KeyPadRight", 0x27}, {"Down", 0x28 | E},
    {"KeyPadDown", 0x28}, {"PrintScrn", 0x2c}, {"Insert", 0x2d | E}, {"KeyPadInsert", 0x2d},
    {"Delete", 0x2e | E}, {"KeyPadDelete", 0x2e}, {"0", 0x30}, {"1", 0x31}, {"2", 0x32}, {"3", 0x33},
    {"4", 0x34}, {"5", 0x35}, {"6", 0x36}, {"7", 0x37}, {"8", 0x38}, {"9", 0x39}, {"a", 0x41}, {"b", 0x42},
    {"c", 0x43}, {"d", 0x44}, {"e", 0x45}, {"f", 0x46}, {"g", 0x47}, {"h", 0x48}, {"i", 0x49}, {"j", 0x4a},
    {"k", 0x4b}, {"l", 0x4c}, {"m", 0x4d}, {"n", 0x4e}, {"o", 0x4f}, {"p", 0x50}, {"q", 0x51}, {"r", 0x52},
    {"s", 0x53}, {"t", 0x54}, {"u", 0x55}, {"v", 0x56}, {"w", 0x57}, {"x", 0x58}, {"y", 0x59}, {"z", 0x5a},
    {"Keypad0", 0x60}, {"Keypad1", 0x61}, {"Keypad2", 0x62}, {"Keypad3", 0x63}, {"Keypad4", 0x64},
    {"Keypad5", 0x65}, {"Keypad6", 0x66}, {"Keypad7", 0x67}, {"Keypad8", 0x68}, {"Keypad9", 0x69},
    {"Keypad*", 0x6a}, {"Keypad+", 0x6b}, {"Keypad-", 0x6d}, {"Keypad.", 0x6e}, {"Keypad/", 0x6f},
    {"F1", 0x70}, {"F2", 0x71}, {"F3", 0x72}, {"F4", 0x73}, {"F5", 0x74}, {"F6", 0x75}, {"F7", 0x76},
    {"F8", 0x77}, {"F9", 0x78}, {"F10", 0x79}, {"F11", 0x7a}, {"F12", 0x7b}, {"NumLock", 0x90 | E},
    {"ScrollLock", 0x91}, {";", 0xba}, {"=", 0xbb}, {",", 0xbc}, {"-", 0xbd}, {".", 0xbe}, {"/", 0xbf},
    {"`", 0xc0}, {"LeftBracket", 0xdb}, {"\\", 0xdc}, {"RightBracket", 0xdd}, {"'", 0xde},
};

// A single shifted character stands for Shift + its base key (u9.exe 0x788d50, 21 pairs).
const char kShifted[][2] = {{'!', '1'}, {'@', '2'}, {'#', '3'}, {'$', '4'}, {'%', '5'}, {'^', '6'}, {'&', '7'},
                            {'*', '8'}, {'(', '9'}, {')', '0'}, {':', ';'}, {'+', '='}, {'<', ','}, {'_', '-'},
                            {'>', '.'}, {'?', '/'}, {'~', '`'}, {'{', '['}, {'|', '\\'}, {'}', ']'}, {'"', '\''}};

// The 11 sections the loader 0x4d25e0 reads (GetPrivateProfileSectionA); other lines are ignored.
const char* const kSections[] = {"Movement Commands",        "Interaction Commands",   "Combat Commands",
                                 "Magic Commands",           "General Options Commands", "Camera Control commands",
                                 "H3D Control Commands",     "Engine Tuning Commands", "Cheat Commands",
                                 "Development Control Commands", "Code test Commands"};

constexpr const char* kMove = "MOVEMENT COMMANDS";
constexpr const char* kInteract = "INTERACTION COMMANDS";
constexpr const char* kCombat = "COMBAT COMMANDS";
constexpr const char* kGeneral = "GENERAL OPTIONS COMMANDS";
constexpr const char* kCameraSec = "CAMERA CONTROL COMMANDS";

std::vector<Command> g_commands = {
    {"forward", kMove, kMovement, "Walk forward", "Hold to walk. Shift held runs.", true, false},
    {"backward", kMove, kMovement, "Walk backward", "Hold to step back.", true, false},
    {"sidestep_left", kMove, kMovement, "Step left", "Hold to strafe left.", true, false},
    {"sidestep_right", kMove, kMovement, "Step right", "Hold to strafe right.", true, false},
    {"jump", kMove, kMovement, "Jump", "Jump; held while moving for a longer leap.", false, false},
    {"climb", kMove, kMovement, "Climb", "Climb onto a ledge in front of the Avatar.", false, false},
    {"toggle_movement_speed", kMove, kMovement, "Walk / run", "Switch between walking and running.", false, true},
    {"activate_hand", kInteract, kActions, "Hand mode", "Free cursor to pick up, move and use items.", false, false},
    {"activate_inventory", kInteract, kActions, "Backpack", "Open or close the backpack.", false, false},
    {"examine", kInteract, kActions, "Examine", "Hold to show the names of what is under the cursor.", true, false},
    {"enter_combat", kCombat, kActions, "Combat mode", "Draw or sheathe the weapon.", false, false},
    {"defend", kCombat, kActions, "Block", "Hold to block with the shield.", true, false},
    {"target_lock", kCombat, kActions, "Target lock", "Lock on the target or release it.", false, false},
    {"get_target_lock", kCombat, kActions, "Next target", "Lock on the next target.", false, false},
    {"abort_targeting", kCombat, kActions, "Cancel targeting", "Stop targeting.", false, false},
    {"open_journal", kInteract, kBooks, "Journal", "Open the journal on the diary.", false, false},
    {"open_spellbook", kInteract, kBooks, "Spellbook", "Open the spellbook.", false, false},
    {"open_world_map", kInteract, kBooks, "World map", "Open the map of Britannia.", false, false},
    {"journal_save", kInteract, kBooks, "Save game", "Open the journal on the save page.", false, false},
    {"journal_load", kInteract, kBooks, "Load game", "Open the journal on the load page.", false, false},
    {"journal_options", kInteract, kBooks, "Game options", "Open the journal on the options page.", false, false},
    {"book_next_page", kInteract, kBooks, "Next page", "Turn the page of an open book forward.", false, false},
    {"book_previous_page", kInteract, kBooks, "Previous page", "Turn the page of an open book back.", false, false},
    {"toggle_mainUI", kInteract, kCamera, "HUD size", "Cycle the interface: full, small, none.", false, false},
    {"camera_mode", kCameraSec, kCamera, "First / third person", "Switch the camera view.", false, false},
    {"momentary_first_person", kGeneral, kCamera, "Look in first person", "Hold to look through the Avatar's eyes.",
     true, false},
#define BELT(n)                                                                                                       \
  {"belt" #n, nullptr, kBelt, "Slot " #n " (F" #n ")", "Extra key for this belt slot; F" #n " keeps working.", false, \
   false, kBeltSlot, L"Input", L"BeltKey" #n}
    BELT(1), BELT(2), BELT(3), BELT(4), BELT(5), BELT(6), BELT(7), BELT(8), BELT(9), BELT(10), BELT(11), BELT(12),
#undef BELT
    {"u9r_overlay", nullptr, kRevival, "Overlay", "Frame statistics overlay on / off.", false, false, kHotkey, L"Overlay",
     L"ToggleKey", 0x2d | E | kShift},
    {"u9r_questlog", nullptr, kRevival, "Quest log", "Quest list and journal on / off.", false, false, kHotkey, L"QuestLog",
     L"ToggleKey", 0x24 | E | kShift},
    {"u9r_quicksave", nullptr, kRevival, "Quicksave", "Save to the oldest of 5 quicksave slots.", false, false, kHotkey, L"Game",
     L"QuickSaveKey", 0x74 | kShift},
    {"u9r_quickload", nullptr, kRevival, "Quickload", "Load the newest quicksave.", false, false, kHotkey, L"Game",
     L"QuickLoadKey", 0x78 | kShift},
    {"u9r_screenshot", nullptr, kRevival, "Screenshot", "Picture of the screen in the u9r_shots folder.", false, false,
     kHotkey, L"Debug", L"ScreenshotKey", 0x91 | kShift},
    {"u9r_snapshot", nullptr, kRevival, "Memory snapshot", "Full memory snapshot for bug reports (large file).", false,
     false, kHotkey, L"Debug", L"DumpKey", 0x13 | kShift},
};

std::wstring g_dir, g_options, g_ini, g_base;  // g_base: keymap file the edits apply to
std::vector<std::pair<int, std::string>> g_other;  // keys of the commands not shown, from the base

std::string upper(std::string s) {
  for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

bool iequal(const std::string& a, const std::string& b) { return upper(a) == upper(b); }

// Port of the game's key parser 0x4d3c30. -1: not a key name (the game shows an error box).
int parse_key(std::string s) {
  s = upper(s);
  if (s.empty() || s == "UNDEFINED") return -1;
  int flags = 0;
  const std::pair<const char*, int> mods[] = {{"SHIFT+", kShift}, {"ALT+", kAlt}, {"CTRL+", kCtrl}};
  for (const auto& m : mods) {
    const size_t p = s.find(m.first);
    if (p != std::string::npos) {
      flags |= m.second;
      s.erase(p, std::strlen(m.first));
    }
  }
  if (s.size() == 1)
    for (const auto& pair : kShifted)
      if (s[0] == pair[0]) {
        flags |= kShift;
        s[0] = pair[1];
      }
  for (const KeyName& k : kNames)
    if (iequal(s, k.name)) return k.code | flags;
  return -1;
}

// One keymap line as the loader 0x4d25e0 reads it: spaces and tabs dropped, ';' starts a comment
// unless it is the key itself (";=" but not ";=="); the key ends at the first '=' ("==" binds '=').
bool parse_line(const std::string& line, std::string& key, std::string& cmd) {
  std::string s;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    if (c == ';') {
      const char n = i + 1 < line.size() ? line[i + 1] : 0, n2 = i + 2 < line.size() ? line[i + 2] : 0;
      if (n != '=' || n2 == '=') break;
    }
    s += c;
  }
  if (s.empty() || s[0] == '[') return false;
  size_t eq = s.find('=', s[0] == '=' ? 1 : 0);
  if (eq == std::string::npos) return false;
  size_t start = eq + 1;
  if (start < s.size() && s[start] == '=') ++start, ++eq;
  key = s.substr(0, eq);
  cmd = s.substr(start);
  return !key.empty() && !cmd.empty();
}

bool section_header(const std::string& line, std::string& name) {
  const size_t a = line.find_first_not_of(" \t");
  if (a == std::string::npos || line[a] != '[') return false;
  const size_t b = line.find(']', a);
  if (b == std::string::npos) return false;
  name = line.substr(a + 1, b - a - 1);
  return true;
}

bool known_section(const std::string& name) {
  for (const char* s : kSections)
    if (iequal(name, s)) return true;
  return false;
}

std::vector<std::string> read_lines(const std::wstring& path) {
  std::vector<std::string> lines;
  std::ifstream f(path, std::ios::binary);
  std::string line;
  while (std::getline(f, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(line);
  }
  return lines;
}

Command* find(const std::string& id) {
  for (Command& c : g_commands)
    if (c.kind == kGame && iequal(c.id, id)) return &c;
  return nullptr;
}

// Bindings of the shown commands in a keymap file; the other commands' keys go to `other`.
void read_bindings(const std::wstring& path, std::array<int, 2> Command::*field,
                   std::vector<std::pair<int, std::string>>* other) {
  for (Command& c : g_commands)
    if (c.kind == kGame) c.*field = {};
  std::vector<std::vector<int>> found(g_commands.size());
  bool in_section = false;
  for (const std::string& line : read_lines(path)) {
    std::string name, key, cmd;
    if (section_header(line, name)) {
      in_section = known_section(name);
      continue;
    }
    if (!in_section || !parse_line(line, key, cmd)) continue;
    const int code = parse_key(key);
    if (code <= 0) continue;
    if (Command* c = find(cmd)) {
      std::vector<int>& v = found[size_t(c - g_commands.data())];
      if (std::find(v.begin(), v.end(), code) == v.end()) v.push_back(code);
    } else if (other) {
      other->emplace_back(code, cmd);
    }
  }
  for (size_t i = 0; i < g_commands.size(); ++i) {
    if (g_commands[i].kind != kGame) continue;
    std::vector<int>& v = found[i];
    if (g_commands[i].variants)  // shown once: CapsLock stands for Alt+CapsLock and Ctrl+CapsLock too
      v.erase(std::remove_if(v.begin(), v.end(),
                             [&](int k) {
                               const int plain = k & ~(kAlt | kCtrl);
                               return k != plain && std::find(v.begin(), v.end(), plain) != v.end();
                             }),
              v.end());
    for (size_t s = 0; s < 2 && s < v.size(); ++s) (g_commands[i].*field)[s] = v[s];
  }
}

std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
// Keymap file names are ASCII (the game opens them with the A API).
std::string narrow(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) s += c < 0x80 ? char(c) : '_';
  return s;
}

std::string file_name(int code) {
  std::string s;
  if (code & kCtrl) s += "ctrl+";
  if (code & kAlt) s += "alt+";
  if (code & kShift) s += "shift+";
  for (const KeyName& k : kNames)
    if (k.code == (code & (0xff | kExtended))) return s + k.name;
  return s + "undefined";
}

// Whether binding a of kind ka and binding b of kind kb fire on the same key press (see Kind).
bool clash(Kind ka, int a, Kind kb, int b) {
  if (!a || !b) return false;
  constexpr int kKey = 0xff | kExtended, kNoExt = 0x7ff;
  if (ka > kb) std::swap(ka, kb), std::swap(a, b);
  if (ka == kGame && kb == kGame) return a == b;
  // The DLL turns a belt key into its F key unless Ctrl or Alt is held (window_input.cpp).
  if (ka == kGame && kb == kBeltSlot) return (a & kKey) == (b & kKey) && !(a & (kAlt | kCtrl));
  if (ka == kGame && kb == kHotkey) return (a & kNoExt) == (b & kNoExt);
  if (ka == kBeltSlot && kb == kBeltSlot) return a == b;
  if (ka == kBeltSlot && kb == kHotkey) return (a & 0xff) == (b & 0xff) && !(b & (kShift | kAlt | kCtrl));
  return (a & kNoExt) == (b & kNoExt);
}

// Every key a command binds (Walk/run also writes its Alt+ and Ctrl+ variants).
std::vector<int> bound_keys(const Command& c) {
  std::vector<int> v;
  for (int k : c.keys) {
    if (!k) continue;
    v.push_back(k);
    if (c.variants && !(k & (kAlt | kCtrl))) v.push_back(k | kAlt), v.push_back(k | kCtrl);
  }
  return v;
}

bool taken(int code) {
  for (const Command& c : g_commands)
    for (int k : c.keys)
      if (clash(kGame, code, c.kind, k)) return true;
  for (const auto& o : g_other)
    if (o.first == code) return true;
  return false;
}

// Hotkey codes in the INI have no extended bit: take the arrow/Insert/Home... variant when the
// game names both (the numpad one only exists without NumLock).
int with_ext(int code) {
  for (const KeyName& k : kNames)
    if (k.code == ((code & 0xff) | kExtended)) return code | kExtended;
  return code;
}

void load_ini(Command& c) {
  wchar_t buf[32];
  GetPrivateProfileStringW(c.ini_section, c.ini_key, L"", buf, 32, g_ini.c_str());
  const int release = c.kind == kHotkey ? c.release : 0;
  int v = buf[0] ? int(wcstol(buf, nullptr, 0)) : (release & 0x7ff);
  if (v < 0 || v > 0xfff) v = release & 0x7ff;
  c.keys = {c.kind == kHotkey && v ? with_ext(v) : v, 0};
  c.defaults = {release, 0};
}

constexpr const char* kOwnFile = "u9revival.kmp";
constexpr const char* kBaseTag = "; base keymap: ";

}  // namespace

std::vector<Command>& commands() { return g_commands; }

void load(const std::wstring& dir, const std::wstring& options_ini, const std::wstring& revival_ini) {
  g_dir = dir;
  g_options = options_ini;
  g_ini = revival_ini;
  wchar_t cur[MAX_PATH];
  GetPrivateProfileStringW(L"Interface", L"Current_Keymap", L"default.kmp", cur, MAX_PATH, options_ini.c_str());
  std::wstring current = cur;
  g_base = current;
  if (_wcsicmp(cur, widen(kOwnFile).c_str()) == 0) {
    g_base = L"default.kmp";
    for (const std::string& line : read_lines(dir + current))
      if (line.rfind(kBaseTag, 0) == 0) g_base = widen(line.substr(std::strlen(kBaseTag)));
  }
  if (GetFileAttributesW((dir + g_base).c_str()) == INVALID_FILE_ATTRIBUTES) g_base = L"default.kmp";
  if (GetFileAttributesW((dir + current).c_str()) == INVALID_FILE_ATTRIBUTES) current = g_base;
  g_other.clear();
  read_bindings(dir + g_base, &Command::defaults, &g_other);
  read_bindings(dir + current, &Command::keys, nullptr);
  for (Command& c : g_commands) {
    if (c.kind != kGame) load_ini(c);
    c.loaded = c.keys;
  }
}

bool save() {
  bool ini_ok = true;
  for (Command& c : g_commands) {
    if (c.kind == kGame || c.keys == c.loaded) continue;
    wchar_t buf[16];
    const int v = c.kind == kHotkey ? c.keys[0] & 0x7ff : c.keys[0];
    swprintf_s(buf, v ? L"0x%X" : L"%d", v);
    if (WritePrivateProfileStringW(c.ini_section, c.ini_key, buf, g_ini.c_str()))
      c.loaded = c.keys;
    else
      ini_ok = false;
  }
  bool custom = false;
  for (const Command& c : g_commands) {
    if (c.kind != kGame) continue;
    std::array<int, 2> a = c.keys, b = c.defaults;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    custom |= a != b;
  }
  std::wstring select = g_base;
  if (custom) {
    // Base keymap with the shown commands' lines removed and their keys written at the end of
    // their section; comments and every other binding stay as they were.
    std::vector<std::string> out = {
        "; Written by U9 Revival (U9Revival.exe, Controls tab) from the keymap below; the game's own",
        "; keymap files are not changed. Options.ini [Interface] Current_Keymap selects this file.",
        std::string(kBaseTag) + narrow(g_base), ""};
    std::vector<std::string> written;
    auto pending = [&](const std::string& section) {
      std::vector<std::string> lines;
      for (const Command& c : g_commands) {
        if (c.kind != kGame || !iequal(c.section, section)) continue;
        for (int k : c.keys) {
          if (!k) continue;
          lines.push_back(file_name(k) + " = " + c.id);
          if (c.variants && !(k & (kAlt | kCtrl)))
            for (int v : {k | kAlt, k | kCtrl})
              if (!taken(v)) lines.push_back(file_name(v) + " = " + c.id);
        }
      }
      written.push_back(upper(section));
      return lines;
    };
    std::string section;
    bool has_section = false;
    for (const std::string& line : read_lines(g_dir + g_base)) {
      std::string name, key, cmd;
      if (section_header(line, name)) {
        if (has_section)
          for (const std::string& l : pending(section)) out.push_back(l);
        section = name;
        has_section = true;
        out.push_back(line);
        continue;
      }
      if (parse_line(line, key, cmd) && find(cmd)) continue;
      out.push_back(line);
    }
    if (has_section)
      for (const std::string& l : pending(section)) out.push_back(l);
    for (const Command& c : g_commands)
      if (c.kind == kGame && std::find(written.begin(), written.end(), upper(c.section)) == written.end()) {
        out.push_back(std::string("[") + c.section + "]");
        for (const std::string& l : pending(c.section)) out.push_back(l);
      }
    std::ofstream f(g_dir + widen(kOwnFile), std::ios::binary | std::ios::trunc);
    for (const std::string& l : out) f << l << "\r\n";
    if (!f.good()) return false;
    select = widen(kOwnFile);
  }
  if (!WritePrivateProfileStringW(L"Interface", L"Current_Keymap", select.c_str(), g_options.c_str())) return false;
  for (Command& c : g_commands)
    if (c.kind == kGame) c.loaded = c.keys;
  return ini_ok;
}

void reset() {
  for (Command& c : g_commands) c.keys = c.defaults;
}

bool dirty() {
  for (const Command& c : g_commands)
    if (c.keys != c.loaded) return true;
  return false;
}

std::string display(int code) {
  if (!code) return "";
  std::string s;
  if (code & kCtrl) s += "Ctrl+";
  if (code & kAlt) s += "Alt+";
  if (code & kShift) s += "Shift+";
  const int key = code & (0xff | kExtended);
  const char* name = "?";
  for (const KeyName& k : kNames)
    if (k.code == key) {
      name = k.name;
      break;
    }
  static const std::pair<const char*, const char*> kPretty[] = {
      {"Left", "Left arrow"},    {"Right", "Right arrow"},    {"Up", "Up arrow"},      {"Down", "Down arrow"},
      {"KeyPadLeft", "Num Left"}, {"KeyPadRight", "Num Right"}, {"KeyPadUp", "Num Up"}, {"KeyPadDown", "Num Down"},
      {"KeyPadHome", "Num Home"}, {"KeyPadEnd", "Num End"},     {"KeyPadPageUp", "Num PgUp"},
      {"KeyPadPageDown", "Num PgDn"}, {"KeyPadInsert", "Num Ins"}, {"KeyPadDelete", "Num Del"},
      {"KeypadEnter", "Num Enter"}, {"PageUp", "Page Up"},     {"PageDown", "Page Down"}, {"CapsLock", "Caps Lock"},
      {"ScrollLock", "Scroll Lock"}, {"NumLock", "Num Lock"}, {"PrintScrn", "Print Screen"}, {"LeftBracket", "["},       {"RightBracket", "]"},        {"Clear", "Num 5"}};
  for (const auto& p : kPretty)
    if (std::strcmp(name, p.first) == 0) return s + p.second;
  if (std::strncmp(name, "Keypad", 6) == 0) return s + "Num " + (name + 6);
  if (name[0] && !name[1]) return s + char(std::toupper(static_cast<unsigned char>(name[0])));
  return s + name;
}

int from_message(unsigned vk, bool extended, bool shift, bool ctrl, bool alt) {
  if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) return 0;
  const int key = int(vk & 0xff) | (extended ? kExtended : 0);
  for (const KeyName& k : kNames)
    if (k.code == key) return key | (shift ? kShift : 0) | (ctrl ? kCtrl : 0) | (alt ? kAlt : 0);
  return 0;
}

int slots(const Command& cmd) { return cmd.kind == kGame ? 2 : 1; }

std::string blocked(const Command& cmd, int code) {
  const int key = code & (0xff | kExtended), vk = code & 0xff;
  if (vk == 0x1b || vk == 0x2c) return display(key) + " is reserved by the game.";
  // Quicksave and quickload take their key before the belt lookup (strafe.cpp hk_keymap), so they may use Shift+F5 and the like.
  // The other hotkeys are polled: the same press would still reach the belt slot.
  const bool before_belt = (std::strcmp(cmd.id, "u9r_quicksave") == 0 || std::strcmp(cmd.id, "u9r_quickload") == 0) &&
                           (code & (kShift | kCtrl | kAlt));
  if (vk >= 0x70 && vk <= 0x7b && !before_belt) return display(key) + " is a belt slot key (fixed by the game).";
  for (const Command& o : g_commands) {
    if (&o == &cmd) continue;
    for (int k : bound_keys(o)) {
      if (!clash(cmd.kind, code, o.kind, k)) continue;
      // A key of another item on this page moves to cmd (assign); Walk/run's Alt+/Ctrl+ variants do not.
      const bool movable = std::find(o.keys.begin(), o.keys.end(), k) != o.keys.end();
      if (!movable) return display(code) + " is used by " + o.label + ".";
    }
  }
  for (const auto& o : g_other)
    if (clash(cmd.kind, code, kGame, o.first)) return display(code) + " is used by the game command " + o.second + ".";
  return "";
}

const char* assign(Command& cmd, int slot, int code) {
  const char* from = nullptr;
  for (Command& c : g_commands)
    for (int& k : c.keys)
      if (code && clash(cmd.kind, code, c.kind, k)) {
        k = 0;
        if (&c != &cmd) from = c.label;
      }
  cmd.keys[size_t(slot)] = code;
  if (!cmd.keys[0] && cmd.keys[1]) std::swap(cmd.keys[0], cmd.keys[1]);
  return from;
}

}  // namespace u9r::launcher::keys
