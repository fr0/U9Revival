#pragma once

#include <vector>

namespace u9r::quest_log {

// One journal entry: the global flag the game sets when it writes it (0x61e160), and its index in
// static\text.flx. Flag 0 = written without a flag (0x61e1b0): known only from diary.txt.
struct Note {
  int flag;
  int text;
};

enum class Kind { Main, Side, Notes };

struct Quest {
  const char* title;
  const char* place;
  Kind kind;
  bool all_done;              // Every flag of `done` is needed instead of any.
  std::vector<int> done;      // Global flags; a negative number = the text index of an entry that ends it.
  std::vector<int> start;     // Flags that show the quest before any of its notes is known.
  std::vector<Note> notes;    // In story order.
};

const std::vector<Quest>& quests();

}  // namespace u9r::quest_log
