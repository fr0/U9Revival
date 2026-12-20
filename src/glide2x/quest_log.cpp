#include "glide2x/quest_log.h"

#include <windows.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/hook.h"
#include "core/hotkey.h"
#include "core/log.h"
#include "glide2x/damage_numbers.h"
#include "glide2x/game_text.h"
#include "glide2x/quest_data.h"
#include "glide2x/window_input.h"

// Global flags: [0x1333e64] -> 0x400 bytes, one per flag (RE_NOTES "Quest log").
namespace u9r::quest_log {
namespace {

constexpr uintptr_t kFlagTable = 0x1333e64;
constexpr int kFlagCount = 0x400;
// More changes than this in one frame is a save load or a new game, not play.
constexpr int kLoadThreshold = 12;
constexpr DWORD kDiaryPollMs = 500;

uint8_t g_flags[kFlagCount] = {};
bool g_valid = false;

struct DiaryEntry {
  std::string day;  // "Day 1" when the entry opens a day, else empty.
  std::string text;
};
std::vector<DiaryEntry> g_diary;
std::string g_diary_key;  // All entries with single spaces, '\n' around each: lookup of unflagged notes.
FILETIME g_diary_time = {};
DWORD g_diary_checked = 0;
std::map<int, std::string> g_text_cache;

struct Row {
  int quest;
  bool done;
};
std::vector<Row> g_rows;
std::vector<bool> g_updated;  // Per quest: changed since the player last looked at it.
bool g_dirty = true;

int g_open = 0;  // 0 / 1, read by pause_test.
bool g_key_down = false;
int g_tab = 0;  // 0 quests, 1 journal, 2 character
int g_selected = -1;  // Index into quests().
bool g_scroll_to_selected = false, g_scroll_top = false, g_journal_end = false;
unsigned g_buttons = 0;  // Mouse buttons pressed on the log: their releases are ours too, even after it closed.
float g_scroll = 0.0f;  // Pending scroll of the text pane, in lines.

std::string g_message;
DWORD g_message_start = 0, g_message_ms = 0;

ID3D11Device* g_device = nullptr;  // Device the ImGui backend was created on.
UINT g_font_h = 0;
ImFont *g_body = nullptr, *g_title = nullptr;
int64_t g_last_qpc = 0;

// Own function: __try cannot share one with C++ objects that need unwinding.
bool read_flags(uint8_t* out) {
  __try {
    const auto* table = *reinterpret_cast<const uint8_t* const*>(kFlagTable);
    if (!table) return false;
    std::memcpy(out, table, kFlagCount);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

std::string game_path(const char* relative) {
  char path[MAX_PATH];
  const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
  std::string s(path, n);
  const size_t slash = s.find_last_of('\\');
  return s.substr(0, slash == std::string::npos ? 0 : slash + 1) + relative;
}

bool read_file(const std::string& path, std::vector<uint8_t>* out, FILETIME* time) {
  // Full sharing: the game rewrites diary.txt and must never find it locked by us.
  HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  const DWORD size = GetFileSize(h, nullptr);
  bool ok = size != INVALID_FILE_SIZE && size < 16u << 20;
  if (ok) {
    out->resize(size);
    DWORD got = 0;
    ok = !size || (ReadFile(h, out->data(), size, &got, nullptr) && got == size);
    if (time) GetFileTime(h, nullptr, nullptr, time);
  }
  CloseHandle(h);
  return ok;
}

std::string to_utf8(const std::wstring& w) {
  std::string s(size_t(WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr)), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), int(s.size()), nullptr, nullptr);
  return s;
}

// Single spaces, trimmed, typographic quotes as ASCII (the default glyph range has none).
std::wstring tidy(const std::wstring& in) {
  std::wstring out;
  for (wchar_t c : in) {
    if (c == 0x2018 || c == 0x2019 || c == 0x92 || c == 0x91) c = L'\'';
    if (c == 0x201c || c == 0x201d || c == 0x93 || c == 0x94) c = L'"';
    if (c <= L' ') {
      if (!out.empty() && out.back() != L' ') out += L' ';
    } else {
      out += c;
    }
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  return out;
}

// Text of a text.flx entry, with single spaces.
const std::string& game_text(int index) {
  auto it = g_text_cache.find(index);
  if (it == g_text_cache.end()) it = g_text_cache.emplace(index, to_utf8(tidy(game_text_entry(index)))).first;
  return it->second;
}

// diary.txt: entries closed by a line of three tabs and BC BD BE, "Day N: " before the first of a day.
void load_diary() {
  std::vector<uint8_t> raw;
  FILETIME time = {};
  if (!read_file(game_path("savegame\\diary.txt"), &raw, &time)) return;
  if (CompareFileTime(&time, &g_diary_time) == 0) return;
  g_diary_time = time;
  g_diary.clear();
  g_diary_key = "\n";
  const std::string all(raw.begin(), raw.end());
  const std::string mark = "\xbc\xbd\xbe";
  for (size_t at = 0; at < all.size();) {
    size_t end = all.find(mark, at);
    if (end == std::string::npos) end = all.size();
    std::string part = all.substr(at, end - at);
    at = end + mark.size();
    std::wstring w(part.size(), L'\0');
    if (!part.empty()) w.resize(size_t(MultiByteToWideChar(1252, 0, part.data(), int(part.size()), w.data(), int(w.size()))));
    DiaryEntry e;
    e.text = to_utf8(tidy(w));
    if (e.text.empty()) continue;
    const size_t colon = e.text.find(": ");
    size_t digits = colon;
    while (digits != std::string::npos && digits > 0 && e.text[digits - 1] >= '0' && e.text[digits - 1] <= '9') --digits;
    if (colon != std::string::npos && colon < 24 && digits < colon) {
      e.day = e.text.substr(0, colon);
      e.text.erase(0, colon + 2);
    }
    g_diary_key += e.text + "\n";
    g_diary.push_back(std::move(e));
  }
  g_dirty = true;
}

bool flag_set(int id) { return id > 0 && id < kFlagCount && g_flags[id]; }

bool in_diary(int text) {
  const std::string& s = game_text(text);
  return !s.empty() && g_diary_key.find("\n" + s + "\n") != std::string::npos;
}

bool known(const Note& n) { return n.flag ? flag_set(n.flag) : in_diary(n.text); }

bool is_done(const Quest& q) {
  if (q.done.empty()) return false;
  auto met = [](int id) { return id < 0 ? in_diary(-id) : flag_set(id); };
  return q.all_done ? std::all_of(q.done.begin(), q.done.end(), met) : std::any_of(q.done.begin(), q.done.end(), met);
}

bool is_started(const Quest& q) {
  return std::any_of(q.start.begin(), q.start.end(), flag_set) || std::any_of(q.notes.begin(), q.notes.end(), known);
}

void rebuild_rows() {
  g_dirty = false;
  g_rows.clear();
  const auto& all = quests();
  for (const bool done : {false, true})
    for (const Kind kind : {Kind::Main, Kind::Side, Kind::Notes})
      for (int i = 0; i < int(all.size()); ++i)
        if (all[i].kind == kind && is_started(all[i]) && is_done(all[i]) == done) g_rows.push_back({i, done});
  const bool present = std::any_of(g_rows.begin(), g_rows.end(), [](const Row& r) { return r.quest == g_selected; });
  if (!present) g_selected = g_rows.empty() ? -1 : g_rows.front().quest;
}

void poll() {
  uint8_t now[kFlagCount];
  if (!read_flags(now)) {
    g_valid = false;
    return;
  }
  if (g_valid && std::memcmp(now, g_flags, sizeof(now)) == 0) return;
  const auto& all = quests();
  g_updated.resize(all.size());
  int changes = 0;
  for (int i = 0; i < kFlagCount; ++i) changes += now[i] != g_flags[i];
  if (!g_valid || changes > kLoadThreshold) {
    std::fill(g_updated.begin(), g_updated.end(), false);
    std::string line;
    for (int i = 0; i < kFlagCount; ++i)
      if (now[i]) line += " " + std::to_string(i);
    U9R_LOG("quest log: flags loaded, set:%s", line.substr(0, 900).c_str());
  } else {
    for (int i = 0; i < kFlagCount; ++i) {
      if (now[i] == g_flags[i]) continue;
      U9R_LOG("quest log: flag %d: %d -> %d", i, g_flags[i], now[i]);
      for (size_t q = 0; q < all.size(); ++q) {
        const Quest& quest = all[q];
        const bool used = std::count(quest.done.begin(), quest.done.end(), i) ||
                          std::count(quest.start.begin(), quest.start.end(), i) ||
                          std::any_of(quest.notes.begin(), quest.notes.end(), [i](const Note& n) { return n.flag == i; });
        if (used && now[i]) g_updated[q] = true;
      }
    }
  }
  std::memcpy(g_flags, now, sizeof(now));
  g_valid = true;
  g_dirty = true;
}

void set_open(bool open) {
  if ((g_open != 0) == open) return;
  g_open = open;
  glide::take_cursor(open);
  if (ImGui::GetCurrentContext()) {
    ImGui::GetIO().ClearEventsQueue();
    ImGui::GetIO().ClearInputMouse();
  }
  if (open) {
    g_text_cache.clear();
    if (game_text(1464).empty()) U9R_LOG("quest log: no text from text.flx");
    load_diary();
    rebuild_rows();
    // Open on what changed last time the player was not looking.
    for (const Row& r : g_rows) {
      if (!g_updated[r.quest]) continue;
      g_selected = r.quest;
      break;
    }
    g_scroll_to_selected = g_scroll_top = g_journal_end = true;
    g_scroll = 0.0f;
  }
  U9R_LOG("quest log: %s (%d quests, %d journal entries)", open ? "opened" : "closed", int(g_rows.size()),
          int(g_diary.size()));
}

void move_selection(int by) {
  if (g_rows.empty()) return;
  int at = 0;
  for (int i = 0; i < int(g_rows.size()); ++i)
    if (g_rows[i].quest == g_selected) at = i;
  g_selected = g_rows[std::clamp(at + by, 0, int(g_rows.size()) - 1)].quest;
  g_scroll_to_selected = g_scroll_top = true;
}

// Avatar record [0x98f31c]: attribute levels 0..3 at +0x28 / +0x2c / +0x30 (raised by 0x4f40a0 / 0x4f40f0 /
// 0x4f4120, which also add 30 max health per strength level and 10 max mana per intelligence level), health
// +0x34 / +0x36, mana +0x3a / +0x3c, weapon training levels 0..3 at +0x124 + class x 4 (fists, one-handed,
// two-handed, staff, ranged; the debug start 0x554791..0x5548aa clamps them to 3).
void character() {
  const auto* r = *reinterpret_cast<const uint8_t* const*>(0x98f31c);
  if (!r) return;
  const auto u16 = [r](int o) { return int(*reinterpret_cast<const uint16_t*>(r + o)); };
  const auto level = [r](int o) { return std::clamp(*reinterpret_cast<const int*>(r + o), 0, 3); };
  const float col = ImGui::GetFontSize() * 9.0f;
  const auto row = [col](const char* name, const char* value) {
    ImGui::TextUnformatted(name);
    ImGui::SameLine(col);
    ImGui::TextUnformatted(value);
  };
  char v[48];
  // Three circles, filled up to the level, then the game's own word for it (its stats page strings at
  // 0x7932xx: "Weak" .. "Heroic", "Novice" .. "Master").
  using Words = const char* const[4];
  static Words kStrength = {"Weak", "Strong", "Powerful", "Heroic"};
  static Words kDexterity = {"Clumsy", "Nimble", "Proficient", "Adept"};
  static Words kIntelligence = {"Dim", "Smart", "Brilliant", "Genius"};
  static Words kSkill = {"Novice", "Apprentice", "Journeyman", "Master"};
  const auto levels = [col](const char* name, int n, Words& words) {
    ImGui::TextUnformatted(name);
    ImGui::SameLine(col);
    const float size = ImGui::GetTextLineHeight(), radius = size * 0.28f, step = size * 0.85f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 gold = IM_COL32(242, 204, 115, 255), rim = IM_COL32(140, 110, 56, 255);
    for (int i = 0; i < 3; ++i) {
      const ImVec2 c(at.x + radius + i * step, at.y + size * 0.5f);
      if (i < n) draw->AddCircleFilled(c, radius, gold, 24);
      else draw->AddCircle(c, radius, rim, 24, size * 0.07f);
    }
    ImGui::Dummy(ImVec2(2 * step + 2 * radius, size));
    ImGui::SameLine(0.0f, size * 0.6f);
    ImGui::TextUnformatted(words[n]);
  };
  ImGui::PushFont(g_title);
  ImGui::TextUnformatted("Attributes");
  ImGui::PopFont();
  levels("Strength", level(0x28), kStrength);
  levels("Dexterity", level(0x2c), kDexterity);
  levels("Intelligence", level(0x30), kIntelligence);
  snprintf(v, sizeof v, "%d / %d", u16(0x34), u16(0x36));
  row("Health", v);
  snprintf(v, sizeof v, "%d / %d", u16(0x3a), u16(0x3c));
  row("Mana", v);
  ImGui::Spacing();
  ImGui::PushFont(g_title);
  ImGui::TextUnformatted("Weapon training");
  ImGui::PopFont();
  static const char* const kClasses[] = {"Fists", "One-handed", "Two-handed", "Staff", "Ranged"};
  for (int c = 0; c < 5; ++c) levels(kClasses[c], level(0x124 + c * 4), kSkill);
}

void show_tab(int tab) {
  if (g_tab == tab) return;
  g_tab = tab;
  g_scroll_to_selected = g_scroll_top = g_journal_end = true;
}

void on_key(int vk) {
  switch (vk) {
    case VK_ESCAPE: set_open(false); return;
    case VK_LEFT: show_tab((g_tab + 2) % 3); return;
    case VK_RIGHT:
    case VK_TAB: show_tab((g_tab + 1) % 3); return;
    case VK_UP:
    case VK_DOWN: {
      const int by = vk == VK_UP ? -1 : 1;
      if (g_tab == 0) move_selection(by);
      else g_scroll += float(by) * 3.0f;
      return;
    }
    case VK_PRIOR: g_scroll -= 12.0f; return;
    case VK_NEXT: g_scroll += 12.0f; return;
  }
}

// The paused path skips the per-frame sound update (0x497829), without which the streaming music buffer
// repeats. Books and the map call it themselves (0x424d15, 0x5d05be), and so does the log.
void update_sound() {
  const auto global = [](uintptr_t a) { return *reinterpret_cast<uint8_t* const*>(a); };
  uint8_t* sound = global(0xad1324);
  const uint8_t* gate = global(0xae7c6c);
  // The callers' own conditions: sound on, updates not suspended.
  if (sound && global(0xad1320) && gate && !*reinterpret_cast<const int*>(gate + 0x34))
    reinterpret_cast<void(__fastcall*)(void*, void*)>(0x5351b0)(sound, nullptr);
}

bool prepare(ID3D11Device* device, ID3D11DeviceContext* ctx, UINT screen_h) {
  if (!ImGui::GetCurrentContext()) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
  }
  if (g_device != device) {
    if (g_device) ImGui_ImplDX11_Shutdown();
    g_device = nullptr;
    if (!ImGui_ImplDX11_Init(device, ctx)) {
      U9R_LOG("quest log: ImGui D3D11 init failed");
      return false;
    }
    g_device = device;
  }
  if (g_font_h != screen_h) {
    g_font_h = screen_h;
    const float scale = std::max(float(screen_h) / 1080.0f, 0.6f);
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    char dir[MAX_PATH];
    const UINT n = GetWindowsDirectoryA(dir, MAX_PATH);
    auto font = [&](const char* name, float px) {
      const std::string path = std::string(dir, n) + "\\Fonts\\" + name;
      ImFont* f = GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES
                      ? nullptr
                      : io.Fonts->AddFontFromFileTTF(path.c_str(), px * scale);
      if (f) return f;
      ImFontConfig cfg;
      cfg.SizePixels = px * scale;
      return io.Fonts->AddFontDefault(&cfg);
    };
    g_body = font("georgia.ttf", 21.0f);
    g_title = font("georgiab.ttf", 28.0f);
    ImGui_ImplDX11_InvalidateDeviceObjects();  // Recreated with the new fonts by NewFrame.
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 8.0f;
    st.WindowPadding = ImVec2(22, 18);
    st.ItemSpacing = ImVec2(10, 8);
    st.ScrollbarSize = 13.0f;
    st.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.055f, 0.04f, 1.0f);
    st.Colors[ImGuiCol_Border] = ImVec4(0.55f, 0.43f, 0.22f, 0.8f);
    st.Colors[ImGuiCol_Separator] = ImVec4(0.55f, 0.43f, 0.22f, 0.5f);
    st.Colors[ImGuiCol_Text] = ImVec4(0.93f, 0.89f, 0.80f, 1.0f);
    st.Colors[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.57f, 0.48f, 1.0f);
    st.Colors[ImGuiCol_Header] = ImVec4(0.42f, 0.31f, 0.13f, 0.85f);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.42f, 0.31f, 0.13f, 0.45f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(0.50f, 0.37f, 0.16f, 0.95f);
    st.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.42f, 0.31f, 0.13f, 0.85f);
    st.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.55f, 0.43f, 0.22f, 0.95f);
    st.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.70f, 0.55f, 0.28f, 1.0f);
    st.ScrollbarRounding = 4.0f;
    st.ScaleAllSizes(scale);
  }
  return true;
}

const ImVec4 kGold(0.95f, 0.80f, 0.45f, 1.0f);
const ImVec4 kGreen(0.55f, 0.80f, 0.50f, 1.0f);

void apply_scroll() {
  if (g_scroll != 0.0f) ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + g_scroll * ImGui::GetTextLineHeight(), 0.0f, ImGui::GetScrollMaxY()));
  g_scroll = 0.0f;
}

// Text that acts as a button.
bool text_button(const char* text, bool active) {
  const ImVec2 at = ImGui::GetCursorScreenPos(), size = ImGui::CalcTextSize(text);
  const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, ImVec2(at.x + size.x, at.y + size.y));
  ImGui::TextColored(active ? kGold : ImGui::GetStyleColorVec4(hovered ? ImGuiCol_Text : ImGuiCol_TextDisabled), "%s", text);
  return hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

void quest_list() {
  const char* heading = nullptr;
  for (const Row& r : g_rows) {
    const Quest& q = quests()[r.quest];
    const char* h = r.done ? "Completed" : q.kind == Kind::Main ? "Main quests" : q.kind == Kind::Side ? "Side quests" : "Useful notes";
    if (h != heading) {
      if (heading) ImGui::Spacing();
      ImGui::TextColored(kGold, "%s", h);
      heading = h;
    }
    const bool selected = r.quest == g_selected;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(r.done && !selected ? ImGuiCol_TextDisabled : ImGuiCol_Text));
    if (ImGui::Selectable(("  " + std::string(q.title)).c_str(), selected)) {
      g_selected = r.quest;
      g_scroll_top = true;
    }
    ImGui::PopStyleColor();
    if (g_updated[r.quest]) {
      const float w = ImGui::CalcTextSize("New").x;
      ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - w);
      ImGui::TextColored(kGreen, "New");
    }
    if (selected && g_scroll_to_selected) ImGui::SetScrollHereY(0.5f);
  }
  g_scroll_to_selected = false;
}

void quest_detail() {
  if (g_selected < 0) return;
  const Quest& q = quests()[g_selected];
  const bool done = is_done(q);
  ImGui::PushFont(g_title);
  ImGui::TextColored(kGold, "%s", q.title);
  ImGui::PopFont();
  if (q.kind != Kind::Notes) {
    if (*q.place) {
      ImGui::TextDisabled("%s", q.place);
      ImGui::SameLine();
    }
    ImGui::TextColored(done ? kGreen : kGold, "%s", done ? "Completed" : "In progress");
  }
  ImGui::Separator();
  ImGui::Spacing();
  bool any = false;
  for (const Note& n : q.notes) {
    if (!known(n)) continue;
    const std::string& text = game_text(n.text);
    if (text.empty()) continue;
    any = true;
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::Spacing();
    ImGui::Spacing();
  }
  if (!any) ImGui::TextDisabled("The journal has no notes on this yet.");
}

void journal() {
  for (const DiaryEntry& e : g_diary) {
    if (!e.day.empty()) {
      ImGui::PushFont(g_title);
      ImGui::TextColored(kGold, "%s", e.day.c_str());
      ImGui::PopFont();
      ImGui::Separator();
    }
    ImGui::TextWrapped("%s", e.text.c_str());
    ImGui::Spacing();
    ImGui::Spacing();
  }
  if (g_diary.empty()) ImGui::TextDisabled("The journal is empty.");
}

void panel(float w, float h) {
  const ImVec2 size(std::min(w * 0.92f, h * 1.35f), h * 0.82f);
  ImGui::SetNextWindowPos(ImVec2(w * 0.5f, h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(size, ImGuiCond_Always);
  ImGui::SetNextWindowBgAlpha(0.93f);
  ImGui::Begin("Quest log", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollWithMouse |
                   ImGuiWindowFlags_NoSavedSettings);
  // Like the game's journal: a right click, or a click beside it, closes.
  bool close = ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
               (ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                !ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem));
  const bool loaded = g_valid && std::any_of(std::begin(g_flags), std::end(g_flags), [](uint8_t f) { return f != 0; });
  if (!loaded) {
    ImGui::TextUnformatted("Load or start a game to see your quests.");
    ImGui::End();
    if (close) set_open(false);
    return;
  }
  ImGui::PushFont(g_title);
  if (text_button("Quests", g_tab == 0)) show_tab(0);
  ImGui::SameLine(0.0f, ImGui::GetFontSize() * 1.2f);
  if (text_button("Journal", g_tab == 1)) show_tab(1);
  ImGui::SameLine(0.0f, ImGui::GetFontSize() * 1.2f);
  if (text_button("Character", g_tab == 2)) show_tab(2);
  ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize("Close").x);
  if (text_button("Close", false)) close = true;
  ImGui::PopFont();
  ImGui::Separator();

  const float footer = ImGui::GetTextLineHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2.0f;
  if (g_tab == 0) {
    ImGui::BeginChild("list", ImVec2(ImGui::GetContentRegionAvail().x * 0.36f, -footer));
    quest_list();
    ImGui::EndChild();
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 1.4f);
  }
  ImGui::BeginChild(g_tab == 0 ? "detail" : g_tab == 1 ? "journal" : "character", ImVec2(0, -footer));
  apply_scroll();
  if (g_tab == 0) {
    if (g_scroll_top) ImGui::SetScrollY(0.0f);
    quest_detail();
    if (g_selected >= 0) g_updated[g_selected] = false;
  } else if (g_tab == 2) {
    character();
  } else {
    journal();
    if (g_journal_end) ImGui::SetScrollHereY(1.0f);  // Newest entry first in view.
    g_journal_end = false;
  }
  g_scroll_top = false;
  ImGui::EndChild();
  ImGui::Separator();
  ImGui::TextDisabled("%s", g_tab == 0 ? "Click or Up / Down: choose quest    Wheel or Page Up / Down: scroll    Right click or Esc: close"
                     : g_tab == 1 ? "Wheel or Up / Down: scroll    Left / Right: other tabs    Right click or Esc: close"
                                  : "Left / Right: other tabs    Right click or Esc: close");
  ImGui::End();
  if (close) set_open(false);
}

void message(float w, float h) {
  ImGui::SetNextWindowPos(ImVec2(w * 0.5f, h * 0.06f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
  ImGui::SetNextWindowBgAlpha(0.85f);
  ImGui::Begin("Message", nullptr,
               ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                   ImGuiWindowFlags_AlwaysAutoResize);
  ImGui::TextColored(kGold, "%s", g_message.c_str());
  ImGui::End();
}

// Replaces "cmp [0x1325a58], ebx" (ebx = 0) at 0x553a70, where the main loop chooses between the world
// update 0x497780 and the paused path of books and the map (logic with dt 0, then the render): not equal
// also while the log is open.
__declspec(naked) void pause_test() {
  __asm {
    cmp dword ptr ds:[0x1325a58], ebx
    jne done
    cmp dword ptr [g_open], ebx
  done:
    ret
  }
}

}  // namespace

void install() {
  if (!config().quest_log_key) return;
  static const uint8_t k_test[] = {0x39, 0x1d, 0x58, 0x5a, 0x32, 0x01, 0x74, 0x27};
  uint8_t call[8] = {0xe8, 0, 0, 0, 0, 0x90, 0x74, 0x27};
  const int32_t rel = int32_t(reinterpret_cast<uintptr_t>(&pause_test) - (0x553a70 + 5));
  std::memcpy(call + 1, &rel, 4);
  hook::patch(0x553a70, k_test, call, "main loop pause test (0x553a70, quest log)");
}

bool paused() { return g_open != 0; }

void notify(const char* text, DWORD ms) {
  g_message = text;
  g_message_start = GetTickCount();
  g_message_ms = ms;
}

// Returns true when the mouse message belongs to the log. The position comes from taken_cursor.
bool on_mouse(const MSG& m) {
  int button = -1;
  bool down = false;
  switch (m.message) {
    case WM_MOUSEMOVE: return g_open != 0;
    case WM_MOUSEWHEEL:
      if (g_open && ImGui::GetCurrentContext())
        ImGui::GetIO().AddMouseWheelEvent(0.0f, float(GET_WHEEL_DELTA_WPARAM(m.wParam)) / WHEEL_DELTA);
      return g_open != 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: down = true; [[fallthrough]];
    case WM_LBUTTONUP: button = 0; break;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK: down = true; [[fallthrough]];
    case WM_RBUTTONUP: button = 1; break;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK: down = true; [[fallthrough]];
    case WM_MBUTTONUP: button = 2; break;
    default: return false;
  }
  const unsigned bit = 1u << button;
  if (down) {
    g_buttons &= ~bit;
    if (!g_open) return false;
    g_buttons |= bit;
  } else {
    // A button held since before the log opened is released in the game (the right one walks).
    if (!(g_buttons & bit)) return false;
    g_buttons &= ~bit;
  }
  if (g_open && ImGui::GetCurrentContext()) ImGui::GetIO().AddMouseButtonEvent(button, down);
  return true;
}

void filter_message(MSG* m) {
  if (!on_mouse(*m)) {
    // Every press is ours: the paused world would queue it up. Releases always pass, so a key held since
    // before the log opened does not stick in the game; Alt combinations (WM_SYSKEYDOWN) pass too.
    if (!g_open || m->message != WM_KEYDOWN) return;
    if (GetKeyState(VK_CONTROL) >= 0) on_key(int(m->wParam));
  }
  m->message = WM_NULL;
  m->wParam = 0;
  m->lParam = 0;
}

bool frame(ID3D11Device* device, ID3D11DeviceContext* ctx, UINT screen_w, UINT screen_h) {
  if (config().quest_log_key) {
    poll();
    const bool down = hotkey_held(config().quest_log_key);
    if (down && !g_key_down) set_open(!g_open);
    g_key_down = down;
  }
  if (g_open) update_sound();
  if (!g_message.empty() && GetTickCount() - g_message_start > g_message_ms) g_message.clear();
  const bool damage = !g_open && damage_numbers::active();
  if ((!g_open && g_message.empty() && !damage) || !screen_w || !screen_h || !prepare(device, ctx, screen_h)) return false;
  if (g_open && GetTickCount() - g_diary_checked > kDiaryPollMs) {
    g_diary_checked = GetTickCount();
    load_diary();
  }
  if (g_open && g_dirty) rebuild_rows();

  LARGE_INTEGER now, freq;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&freq);
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(float(screen_w), float(screen_h));
  io.DeltaTime = std::clamp(float(double(now.QuadPart - g_last_qpc) / double(freq.QuadPart)), 0.001f, 0.1f);
  g_last_qpc = now.QuadPart;
  io.MouseDrawCursor = g_open != 0;  // The system cursor is hidden.
  float mx = 0.0f, my = 0.0f;
  if (g_open && glide::taken_cursor(&mx, &my)) io.AddMousePosEvent(mx * io.DisplaySize.x, my * io.DisplaySize.y);
  ImGui_ImplDX11_NewFrame();
  ImGui::NewFrame();
  ImGui::PushFont(g_body);
  if (damage) damage_numbers::draw(g_title, float(screen_w), float(screen_h));
  if (g_open) panel(float(screen_w), float(screen_h));
  if (!g_message.empty()) message(float(screen_w), float(screen_h));
  ImGui::PopFont();
  ImGui::Render();
  ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
  return true;
}

}  // namespace u9r::quest_log
