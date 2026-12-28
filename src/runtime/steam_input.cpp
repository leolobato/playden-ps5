// steam_input.cpp - A game's Steam Input action map, for the offline Steam emulator.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/steam_input.h"

#include "runtime/steamworks.h"
#include "steam/backend/vdf.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

namespace fs = std::filesystem;
using steam::VdfNode;

constexpr std::size_t kMaxVdfFileBytes = 8u * 1024u * 1024u;
constexpr int kMaxManifestDepth = 6;
constexpr std::size_t kMaxEntries = 50000;  // a walk of a huge install stops here
constexpr std::size_t kMaxManifests = 16;
// Far more than a game declares. Each set is a file of its own beside the game.
constexpr std::size_t kMaxSets = 256;
constexpr std::size_t kMaxActions = 8192;

std::string Lower(std::string_view text) {
  std::string out(text);
  for (auto& value : out)
    if (value >= 'A' && value <= 'Z') value = static_cast<char>(value - 'A' + 'a');
  return out;
}

// A VDF file's text as the parser takes it: no UTF-8 byte order mark, and none of the NULs some tools leave at the end.
std::optional<VdfNode> Parse(std::string_view text) {
  if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
  while (!text.empty() && text.back() == '\0') text.remove_suffix(1);
  return steam::ParseVdf(text);
}

std::vector<std::string> Tokens(std::string_view text) {
  std::vector<std::string> out;
  std::size_t at = 0;
  while (at < text.size()) {
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at;
    const auto start = at;
    while (at < text.size() && text[at] != ' ' && text[at] != '\t') ++at;
    if (at > start) out.emplace_back(text.substr(start, at - start));
  }
  return out;
}

// An action or action set name the emulator can take as a file name or a key.
bool Plain(std::string_view name) {
  if (name.empty() || name.size() > 128) return false;
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

// What a game's layout says an action is: a button, or an analog action with the emulator's input source mode.
struct Declared {
  std::string name;
  std::string mode;  // empty: a button
};
// Action set (lower case) to its name and actions (lower case, each kind apart), in the order they were declared.
struct DeclaredSet {
  std::string name;
  std::vector<Declared> actions;
  std::set<std::pair<std::string, bool>> known;  // name, analog
  std::map<std::string, std::string> analog;     // name to Declared::mode
};

// Whether the emulator's mode moves the mouse ("absolute_mouse=606").
bool MovesMouse(const std::string& mode) {
  return mode.rfind("absolute_mouse", 0) == 0 || mode.rfind("os_mouse", 0) == 0;
}

// One action set's lines. The emulator's names have no case, and a later line replaces an earlier one of the same name.
class Bindings {
 public:
  void Add(const std::string& action, const std::string& button, const std::string& mode = {}) {
    if (!Plain(action) || button.empty()) return;
    auto& entry = At(action);
    // One line has one mode and speed, and a stick's position is not a mouse's movement.
    if (!entry.mode.empty() && !mode.empty() && entry.mode != mode && (MovesMouse(entry.mode) || MovesMouse(mode))) {
      clashes_.push_back(action);
      return;
    }
    if (std::find(entry.buttons.begin(), entry.buttons.end(), button) == entry.buttons.end())
      entry.buttons.push_back(button);
    if (entry.mode.empty()) entry.mode = mode;
    acts_ = true;
  }

  // A button that clicks the mouse: a line of its own, with a name no action can have (Plain).
  void Click(const std::string& mouse_button, const std::string& button) {
    auto& entry = At("~" + mouse_button);
    if (std::find(entry.buttons.begin(), entry.buttons.end(), button) == entry.buttons.end())
      entry.buttons.push_back(button);
    entry.mode = mouse_button;
  }

  // An action nothing binds: the game still gets a handle for it, as Steam gives it one.
  void Declare(const Declared& action) {
    if (!Plain(action.name) || index_.count(Lower(action.name))) return;
    At(action.name).mode = action.mode;
  }

  std::string Text() const {
    std::string out;
    for (const auto& entry : entries_) {
      out += entry.action + "=";
      for (std::size_t i = 0; i < entry.buttons.size(); ++i) out += (i ? "," : "") + entry.buttons[i];
      if (!entry.mode.empty()) out += "=" + entry.mode;
      out += "\n";
    }
    return out;
  }

  bool Empty() const { return entries_.empty(); }
  bool Acts() const { return acts_; }  // something is bound to an action of the game's
  // Actions that lost a stick to another stick's mode.
  const std::vector<std::string>& Clashes() const { return clashes_; }

 private:
  struct Entry {
    std::string action;
    std::vector<std::string> buttons;
    std::string mode;
  };
  Entry& At(const std::string& action) {
    const auto [found, added] = index_.emplace(Lower(action), entries_.size());
    if (added) entries_.push_back(Entry{action, {}, {}});
    return entries_[found->second];
  }
  std::vector<Entry> entries_;
  std::map<std::string, std::size_t> index_;
  std::vector<std::string> clashes_;
  bool acts_ = false;
};

// The action of a "game_action <set> <action>, <label>" binding; empty for other bindings (keys, mouse, xinput).
std::string GameAction(std::string_view binding) {
  const auto tokens = Tokens(binding);
  if (tokens.size() < 3 || Lower(tokens[0]) != "game_action") return {};
  auto action = tokens[2];
  if (!action.empty() && action.back() == ',') action.pop_back();
  return action;
}

// The emulator's mode for a "mouse_button <LEFT|RIGHT|MIDDLE>, <label>" binding; empty for other bindings.
std::string MouseClick(std::string_view binding) {
  const auto tokens = Tokens(binding);
  if (tokens.size() < 2 || Lower(tokens[0]) != "mouse_button") return {};
  auto button = Lower(tokens[1]);
  if (!button.empty() && button.back() == ',') button.pop_back();
  return button == "left" || button == "right" || button == "middle" ? "mouse_" + button : std::string();
}

// What an ordinary press of one input of a group triggers (inputs/<input>/activators/Full_Press/bindings/binding). The emulator has no long, double or release presses: binding those to the plain button would fire an action
// meant for a hold on every tap, so they stay out.
std::vector<std::string_view> InputBindings(const VdfNode& input) {
  std::vector<std::string_view> out;
  const auto* activators = input.Find("activators");
  if (!activators) return out;
  for (const auto& [kind, activator] : activators->children) {
    if (Lower(kind) != "full_press") continue;
    const auto* bindings = activator.Find("bindings");
    if (!bindings) continue;
    for (const auto& [key, binding] : bindings->children)
      if (!binding.is_dict && Lower(key) == "binding")
        out.push_back(binding.value);
  }
  return out;
}

using Keymap = std::map<std::string, std::string>;

const Keymap& ButtonKeys() {
  static const Keymap keys = {
      {"button_a", "A"},          {"button_b", "B"},         {"button_x", "X"},           {"button_y", "Y"},
      {"dpad_north", "DUP"},      {"dpad_south", "DDOWN"},   {"dpad_east", "DRIGHT"},     {"dpad_west", "DLEFT"},
      {"button_escape", "START"}, {"button_menu", "BACK"},   {"left_bumper", "LBUMPER"},  {"right_bumper", "RBUMPER"},
  };
  return keys;
}

// Binds each input of the group through the keymap, or every input to `forced` when it is set.
void AddInputs(const VdfNode& group, const Keymap& keys, Bindings* bindings, const std::string& forced = {}) {
  const auto* inputs = group.Find("inputs");
  if (!inputs) return;
  for (const auto& [name, input] : inputs->children) {
    std::string button = forced;
    if (button.empty()) {
      const auto key = keys.find(Lower(name));
      if (key == keys.end()) continue;
      button = key->second;
    }
    for (const auto binding : InputBindings(input)) {
      if (const auto action = GameAction(binding); !action.empty()) bindings->Add(action, button);
      if (const auto click = MouseClick(binding); !click.empty()) bindings->Click(click, button);
    }
  }
}

// Whether any press of the group's inputs, long or double ones too, is an Xbox button for the game.
bool PressesXboxButton(const VdfNode& group) {
  const auto* inputs = group.Find("inputs");
  if (!inputs) return false;
  for (const auto& [name, input] : inputs->children) {
    const auto* activators = input.Find("activators");
    if (!activators) continue;
    for (const auto& [kind, activator] : activators->children) {
      const auto* bindings = activator.Find("bindings");
      if (!bindings) continue;
      for (const auto& [key, binding] : bindings->children) {
        if (binding.is_dict || Lower(key) != "binding") continue;
        if (const auto tokens = Tokens(binding.value); !tokens.empty() && Lower(tokens[0]) == "xinput_button") return true;
      }
    }
  }
  return false;
}

// Whether a stick or trigger group with no action for the game moves an Xbox controller's instead. A trigger does only
// when its settings name one (output_trigger 1 left, 2 right).
bool MovesXboxAxis(const VdfNode& group, const std::string& mode, bool trigger) {
  if (!trigger) return mode == "joystick_move" || mode == "joystick_camera";
  const auto* settings = group.Find("settings");
  const auto output = settings ? settings->String("output_trigger") : std::nullopt;
  return mode == "trigger" && output && (*output == "1" || *output == "2");
}

// The group's analog action for this action set (gameactions/<set>).
std::string GroupAction(const VdfNode& group, const std::string& set) {
  const auto* actions = group.Find("gameactions");
  const auto action = actions ? actions->String(set) : std::nullopt;
  return action ? std::string(*action) : std::string();
}

bool MouseMode(const std::string& mode) { return mode == "joystick_mouse" || mode == "absolute_mouse"; }

// Whether an action so declared can take a stick's mouse movement: one that expects a stick's position can't.
bool DrivesMouse(const std::string& declared_mode) {
  return declared_mode.empty() || declared_mode == "absolute_mouse" || declared_mode == "os_mouse";
}

// The emulator's mode for a stick that moves the mouse: "absolute_mouse", or "os_mouse" for an action that moves the
// pointer itself, and the layout's own speed ("=606", or "=606,-303" for x and y; 100 is Steam's default).
std::string MouseStickMode(const VdfNode& group, const std::string& declared_mode) {
  const auto* settings = group.Find("settings");
  const auto number = [&](const char* name, int fallback) {
    const auto text = settings ? settings->String(name) : std::nullopt;
    if (!text || text->empty() || text->size() > 6 || text->find_first_not_of("0123456789") != std::string_view::npos)
      return fallback;
    return std::clamp(std::atoi(std::string(*text).c_str()), 0, 10000);
  };
  const int speed = number("sensitivity", 100);
  int x = speed;
  int y = speed * number("sensitivity_vert_scale", 100) / 100;
  if (number("invert_x", 0)) x = -x;
  if (number("invert_y", 0)) y = -y;
  auto out = declared_mode == "os_mouse" ? std::string("os_mouse") : std::string("absolute_mouse");
  if (x != 100 || y != 100) out += "=" + std::to_string(x) + (x == y ? "" : "," + std::to_string(y));
  return out;
}

// `declared_mode`: how the layout declares the group's analog action (Declared::mode); empty when it doesn't.
void AddGroup(const std::string& source, const VdfNode& group, const std::string& set, const std::string& declared_mode,
              Bindings* bindings) {
  const auto mode = Lower(group.String("mode").value_or(""));
  if (source == "switch" || source == "button_diamond") {
    AddInputs(group, ButtonKeys(), bindings);
  } else if (source == "left_trigger" || source == "right_trigger") {
    const bool left = source == "left_trigger";
    if (mode == "trigger") bindings->Add(GroupAction(group, set), left ? "LTRIGGER" : "RTRIGGER", "trigger");
    AddInputs(group, ButtonKeys(), bindings, left ? "DLTRIGGER" : "DRTRIGGER");
  } else if (source == "joystick" || source == "right_joystick" || source == "dpad") {
    const bool left = source == "joystick";
    if (mode == "joystick_move" || mode == "joystick_camera") {
      bindings->Add(GroupAction(group, set), source == "dpad" ? "DPAD" : left ? "LJOY" : "RJOY", mode);
      if (source != "dpad") {
        static const Keymap left_click = {{"click", "LSTICK"}};
        static const Keymap right_click = {{"click", "RSTICK"}};
        AddInputs(group, left ? left_click : right_click, bindings);
      }
    } else if (mode == "dpad") {
      static const Keymap left_keys = {{"dpad_north", "DLJOYUP"}, {"dpad_south", "DLJOYDOWN"}, {"dpad_west", "DLJOYLEFT"},
                                       {"dpad_east", "DLJOYRIGHT"}, {"click", "LSTICK"}};
      static const Keymap right_keys = {{"dpad_north", "DRJOYUP"}, {"dpad_south", "DRJOYDOWN"}, {"dpad_west", "DRJOYLEFT"},
                                        {"dpad_east", "DRJOYRIGHT"}, {"click", "RSTICK"}};
      AddInputs(group, source == "dpad" ? ButtonKeys() : left ? left_keys : right_keys, bindings);
    } else if (source != "dpad" && MouseMode(mode)) {
      if (DrivesMouse(declared_mode)) bindings->Add(GroupAction(group, set), left ? "LJOY" : "RJOY", MouseStickMode(group, declared_mode));
      static const Keymap left_click = {{"click", "LSTICK"}};
      static const Keymap right_click = {{"click", "RSTICK"}};
      AddInputs(group, left ? left_click : right_click, bindings);
    }
  }
}

// A mode whose group gives only button presses: a "gameactions" entry left on such a group outputs nothing.
bool ButtonMode(const std::string& mode) {
  return mode == "dpad" || mode == "four_buttons" || mode == "switches" || mode == "single_button" ||
         mode == "touch_menu" || mode == "radial_menu";
}

// Whole regular file, not through a link, at most limit bytes.
std::optional<std::string> ReadFile(const fs::path& path, std::size_t limit) {
  // Non-blocking: a FIFO or device under the name fails the regular-file check instead of holding the worker in open().
  const int file = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (file < 0) return std::nullopt;
  struct stat info {};
  std::optional<std::string> out;
  if (::fstat(file, &info) == 0 && S_ISREG(info.st_mode) && static_cast<std::size_t>(info.st_size) <= limit) {
    std::string bytes(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t done = 0;
    while (done < bytes.size()) {
      const auto count = ::read(file, bytes.data() + done, bytes.size() - done);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      done += static_cast<std::size_t>(count);
    }
    if (done == bytes.size()) out = std::move(bytes);
  }
  ::close(file);
  return out;
}

// An entry of the folder whose name matches in any case, not through a link; empty when there is none.
fs::path EntryIn(const fs::path& folder, std::string_view name) {
  const auto wanted = Lower(name);
  std::error_code error;
  for (fs::directory_iterator it(folder, error), last; !error && it != last; it.increment(error))
    if (Lower(it->path().filename().string()) == wanted) {
      const auto status = it->symlink_status(error);
      if (error || fs::is_symlink(status)) return {};
      return it->path();
    }
  return {};
}

// A file named by a path in another file (a manifest, Steam's appinfo), below `folder`. Steam names files on a
// case-insensitive disk, so each part is looked up in any case; never out of the folder, never through a link.
fs::path FileBelow(const fs::path& folder, std::string relative) {
  std::replace(relative.begin(), relative.end(), '\\', '/');
  auto path = folder;
  bool any = false;
  for (std::size_t at = 0; at < relative.size();) {
    const auto end = std::min(relative.find('/', at), relative.size());
    const auto part = relative.substr(at, end - at);
    at = end + 1;
    if (part.empty() || part == ".") continue;
    if (part == "..") return {};
    path = EntryIn(path, part);
    if (path.empty()) return {};
    any = true;
  }
  return any ? path : fs::path{};
}

// The configurations an action manifest names, best first: Xbox, whose button names are the emulator's, then PlayStation.
std::vector<std::string> ConfigPaths(std::string_view manifest_vdf) {
  std::vector<std::string> out;
  const auto root = Parse(manifest_vdf);
  const auto* manifest = root ? root->Find("Action Manifest") : nullptr;
  const auto* configurations = manifest ? manifest->Find("configurations") : nullptr;
  if (!configurations) return out;
  for (const char* controller : {"controller_xboxone", "controller_xbox360", "controller_ps5", "controller_ps4"}) {
    const auto* entries = configurations->Find(controller);
    if (!entries || !entries->is_dict) continue;
    for (const auto& [index, entry] : entries->children)
      if (const auto path = entry.String("path"); path && !path->empty()) out.emplace_back(*path);
  }
  return out;
}

struct Manifest {
  std::string text;
  std::string configuration;
};

bool IsConfiguration(std::string_view text) {
  const auto root = Parse(text);
  const auto* mappings = root ? root->Find("controller_mappings") : nullptr;
  return mappings && mappings->is_dict;
}

// The manifest and the first configuration it names that is there and whole. None for any other file.
std::optional<Manifest> ReadManifest(const fs::path& path) {
  if (path.empty()) return std::nullopt;
  auto text = ReadFile(path, kMaxVdfFileBytes);
  if (!text) return std::nullopt;
  for (const auto& relative : ConfigPaths(*text))
    if (const auto file = FileBelow(path.parent_path(), relative); !file.empty())
      if (auto configuration = ReadFile(file, kMaxVdfFileBytes); configuration && IsConfiguration(*configuration))
        return Manifest{std::move(*text), std::move(*configuration)};
  return std::nullopt;
}

// Whether a file starts as an action manifest does ("Action Manifest" as its first word), without reading the rest: a
// game can hold many .vdf files, and large ones.
bool StartsAsManifest(const fs::path& path) {
  const int file = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (file < 0) return false;
  char head[4096];
  struct stat info {};
  const auto count = ::fstat(file, &info) == 0 && S_ISREG(info.st_mode) ? ::read(file, head, sizeof(head)) : -1;
  ::close(file);
  if (count <= 0) return false;
  auto text = Lower(std::string_view(head, static_cast<std::size_t>(count)));
  std::size_t at = text.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0;
  while (at < text.size()) {
    if (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n') ++at;
    else if (text.compare(at, 2, "//") == 0) at = std::min(text.find('\n', at), text.size());
    else break;
  }
  return text.compare(at, 17, "\"action manifest\"") == 0;
}

// The install's files that start as an action manifest, a folder's own files before its subfolders'.
struct ManifestFiles {
  std::vector<fs::path> usual;   // with the name Valve's documentation gives it
  std::vector<fs::path> others;  // one more than kMaxManifests at most
};
void FindManifests(const fs::path& folder, int depth, std::size_t* entries, ManifestFiles* found) {
  std::error_code error;
  std::vector<fs::path> files, folders;
  for (fs::directory_iterator it(folder, error), last; !error && it != last; it.increment(error)) {
    if (++*entries > kMaxEntries) break;
    const auto name = it->path().filename().string();
    if (name.empty() || name[0] == '.') continue;
    const auto status = it->symlink_status(error);
    if (error) { error.clear(); continue; }
    const auto extension = name.size() > 4 ? Lower(name.substr(name.size() - 4)) : std::string();
    if (fs::is_regular_file(status) && extension == ".vdf") files.push_back(it->path());
    if (fs::is_directory(status) && depth < kMaxManifestDepth) folders.push_back(it->path());
  }
  std::sort(files.begin(), files.end());
  for (const auto& file : files) {
    const bool usual = Lower(file.filename().string()) == "steam_input_manifest.vdf";
    auto& list = usual ? found->usual : found->others;
    if (list.size() < kMaxManifests + (usual ? 0 : 1) && StartsAsManifest(file)) list.push_back(file);
  }
  std::sort(folders.begin(), folders.end());
  for (const auto& sub : folders) {
    if (*entries > kMaxEntries) return;
    FindManifests(sub, depth + 1, entries, found);
  }
}

// The install's own manifest when Steam names none. The usual name wins; any other name counts only when one manifest is
// there and the whole install was seen: Half-Life 2 holds Portal's too, and nothing in the files says which is the game's.
std::optional<Manifest> SearchManifest(const fs::path& root, bool* cut_short) {
  std::size_t entries = 0;
  ManifestFiles files;
  FindManifests(root, 0, &entries, &files);
  *cut_short = entries > kMaxEntries;
  for (const auto& path : files.usual)
    if (auto manifest = ReadManifest(path)) return manifest;
  if (*cut_short || files.others.size() > kMaxManifests) return std::nullopt;
  std::optional<Manifest> only;
  for (const auto& path : files.others) {
    auto manifest = ReadManifest(path);
    if (!manifest) continue;
    if (only && (only->text != manifest->text || only->configuration != manifest->configuration)) return std::nullopt;
    if (!only) only = std::move(manifest);
  }
  return only;
}

using DeclaredSets = std::vector<DeclaredSet>;

DeclaredSet* SetNamed(DeclaredSets* sets, const std::string& name) {
  const auto lower = Lower(name);
  const auto found = std::find_if(sets->begin(), sets->end(), [&](const auto& set) { return Lower(set.name) == lower; });
  return found == sets->end() ? nullptr : &*found;
}

// The action sets and actions of an "actions" block, which a manifest and a configuration both have. False when there
// are more than a game's layout has.
bool ReadActions(const VdfNode* actions, DeclaredSets* sets) {
  if (!actions || !actions->is_dict) return true;
  if (actions->children.size() > kMaxSets) return false;
  std::size_t count = 0;
  for (const auto& set : *sets) count += set.actions.size();
  for (const auto& [name, declared] : actions->children) {
    if (!declared.is_dict || !Plain(name)) continue;
    auto* set = SetNamed(sets, name);
    if (!set) set = &sets->emplace_back(DeclaredSet{name, {}, {}, {}});
    for (const auto& [kind, group] : declared.children) {
      const auto type = Lower(kind);
      const bool button = type == "button";
      const bool trigger = type == "analogtrigger";
      if (!group.is_dict || (!button && !trigger && type != "stickpadgyro")) continue;
      for (const auto& [action, details] : group.children) {
        if (!Plain(action) || !set->known.emplace(Lower(action), !button).second) continue;
        std::string mode = button ? "" : trigger ? "trigger" : "joystick_move";
        if (!button && !trigger && Lower(details.String("input_mode").value_or("")) == "absolute_mouse")
          mode = details.String("os_mouse").value_or("0") == "1" ? "os_mouse" : "absolute_mouse";
        if (++count > kMaxActions) return false;
        if (!button) set->analog.emplace(Lower(action), mode);
        set->actions.push_back({action, std::move(mode)});
      }
    }
  }
  return true;
}

// How an analog action is declared in its set; empty when it isn't.
std::string DeclaredMode(DeclaredSets* sets, const std::string& set, const std::string& action) {
  const auto* found = SetNamed(sets, set);
  const auto mode = found ? found->analog.find(Lower(action)) : std::map<std::string, std::string>::const_iterator{};
  return found && mode != found->analog.end() ? mode->second : std::string();
}

}  // namespace

std::vector<SteamInputActionSet> ConvertSteamInputConfig(std::string_view controller_vdf,
                                                         std::vector<std::string>* lost_actions, bool keep_partial,
                                                         std::string_view manifest_vdf) {
  std::vector<std::string> lost;
  if (lost_actions) lost_actions->clear();
  const auto root = Parse(controller_vdf);
  const auto* mappings = root ? root->Find("controller_mappings") : nullptr;
  if (!mappings || !mappings->is_dict) return {};
  std::vector<std::string> sets;
  std::map<std::string, const VdfNode*> groups;
  DeclaredSets declared;
  // Steam declares what the game's manifest does; a configuration repeats it, sometimes from an earlier version.
  if (const auto manifest = manifest_vdf.empty() ? std::nullopt : Parse(manifest_vdf))
    if (const auto* actions = manifest->Find("Action Manifest"); actions && !ReadActions(actions->Find("actions"), &declared))
      return {};
  for (const auto& [key, child] : mappings->children) {
    const auto name = Lower(key);
    if (name == "actions" && child.is_dict) {
      for (const auto& [set, unused] : child.children) sets.push_back(set);
      if (sets.size() > kMaxSets || !ReadActions(&child, &declared)) return {};
    } else if (name == "group" && child.is_dict) {
      if (const auto id = child.String("id"); id && groups.find(std::string(*id)) == groups.end())
        groups[std::string(*id)] = &child;
    }
  }
  std::vector<std::pair<std::string, Bindings>> out;
  std::set<std::string> xbox_sets;  // lower case
  const auto named = [&](const std::string& name) {
    return std::find_if(out.begin(), out.end(), [&](const auto& set) { return Lower(set.first) == Lower(name); });
  };
  for (const auto& [key, preset] : mappings->children) {
    if (Lower(key) != "preset" || !preset.is_dict) continue;
    const auto name = preset.String("name");
    if (!name || !Plain(*name)) continue;
    const auto set = std::find_if(sets.begin(), sets.end(), [&](const std::string& s) { return Lower(s) == Lower(*name); });
    if (set == sets.end()) continue;  // an action layer, or the legacy "Default"
    const auto* sources = preset.Find("group_source_bindings");
    if (!sources) continue;
    Bindings bindings;
    for (const auto& [id, value] : sources->children) {
      const auto tokens = Tokens(value.value);
      // "<source> active": the group in use. "inactive" and "active modeshift" groups only take over on demand.
      if (value.is_dict || tokens.size() != 2 || Lower(tokens[1]) != "active") continue;
      const auto group = groups.find(id);
      if (group == groups.end()) continue;
      const auto source = Lower(tokens[0]);
      const auto analog = GroupAction(*group->second, *set);
      const auto declared_mode = DeclaredMode(&declared, *set, analog);
      AddGroup(source, *group->second, *set, declared_mode, &bindings);
      // A stick or trigger the emulator can't drive: one that moves the pointer with no game action, whose clicks would
      // be mouse buttons, or a mode the emulator doesn't have. Only what an Xbox controller has counts: a PlayStation
      // configuration's gyro and touchpad groups don't.
      const bool stick = source == "joystick" || source == "right_joystick" || source == "dpad";
      const bool trigger = source == "left_trigger" || source == "right_trigger";
      const auto mode = Lower(group->second->String("mode").value_or(""));
      if (PressesXboxButton(*group->second) ||
          ((stick || trigger) && analog.empty() && MovesXboxAxis(*group->second, mode, trigger)))
        xbox_sets.insert(Lower(*set));
      if ((!stick && !trigger) || ButtonMode(mode)) continue;
      const bool mouse = MouseMode(mode) && source != "dpad" && !analog.empty() && DrivesMouse(declared_mode);
      const bool drives = trigger ? mode == "trigger" : mode == "joystick_move" || mode == "joystick_camera" || mouse;
      // This group's own conversion counts: another group bound to the same action doesn't make up for it.
      if (!drives || (!analog.empty() && !Plain(analog))) lost.push_back(*set + "/" + (analog.empty() ? source : analog));
    }
    for (const auto& action : bindings.Clashes()) lost.push_back(*set + "/" + action);
    if (!bindings.Empty() && named(*set) == out.end()) out.emplace_back(*set, std::move(bindings));
  }
  if (lost_actions) *lost_actions = lost;
  // A game that also reads its controller without Steam Input hides that controller once Steam Input reports one.
  // With a stick or trigger missing from the map it would play worse than it does without the map, unless the player
  // asked for the map anyway (a game that reads its controller only through Steam Input).
  // A layout that only clicks the mouse has nothing for a game that asks for its actions.
  if (std::none_of(out.begin(), out.end(), [](const auto& set) { return set.second.Acts(); }) ||
      (!lost.empty() && !keep_partial))
    return {};
  // Steam gives a game a handle for every action set and action its layout declares, bound or not, and some games
  // (Black Mesa) set up no controller at all when one is missing. The emulator starts in the first set that has
  // something bound, so a set with nothing bound is only used once the game asks for it.
  for (const auto& set : declared) {
    auto found = named(set.name);
    if (found == out.end()) found = out.insert(out.end(), {set.name, {}});
    for (const auto& action : set.actions) found->second.Declare(action);
  }
  std::vector<SteamInputActionSet> texts;
  for (const auto& [name, bindings] : out) texts.push_back({name, bindings.Text(), xbox_sets.count(Lower(name)) != 0});
  return texts;
}

bool SteamInputGivesXboxInput(const std::vector<SteamInputActionSet>& sets) {
  return std::any_of(sets.begin(), sets.end(), [](const auto& set) { return set.xbox_input; });
}

bool SteamInputMovesMouse(const std::vector<SteamInputActionSet>& sets) {
  return std::any_of(sets.begin(), sets.end(), [](const auto& set) {
    return set.text.find("JOY=absolute_mouse") != std::string::npos || set.text.find("JOY=os_mouse") != std::string::npos;
  });
}

std::string SteamInputConfigPath(std::string_view manifest_vdf) {
  const auto paths = ConfigPaths(manifest_vdf);
  return paths.empty() ? std::string() : paths.front();
}

std::vector<SteamInputActionSet> SteamInputActionSets(const std::string& install_root,
                                                      std::vector<std::string>* lost_actions, bool keep_partial,
                                                      bool* manifest_found, const std::string& manifest_path) {
  if (lost_actions) lost_actions->clear();
  const fs::path root(install_root);
  bool cut_short = false;
  auto manifest = manifest_path.empty() ? std::nullopt : ReadManifest(FileBelow(root, manifest_path));
  if (!manifest) manifest = SearchManifest(root, &cut_short);
  // A walk cut short at kMaxEntries proves nothing: the game may ship one further on, and that one would win.
  if (manifest_found) *manifest_found = manifest || cut_short;
  if (!manifest) return {};
  return ConvertSteamInputConfig(manifest->configuration, lost_actions, keep_partial, manifest->text);
}

bool IsSteamInputManifestPath(std::string_view path) {
  return !path.empty() && path.size() <= 512 &&
         std::all_of(path.begin(), path.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x20 && c != 0x7f; });
}

std::optional<SteamInputConfigCache> ReadSteamInputConfigCache(const std::string& install_root) {
  const auto bytes = ReadFile(fs::path(install_root) / kSteamInputConfigFile, kSteamInputConfigMaxBytes + 256);
  if (!bytes) return std::nullopt;
  const auto end = bytes->find('\n');
  if (end == std::string::npos) return std::nullopt;
  const auto words = Tokens(std::string_view(*bytes).substr(0, end));
  // Version 1 (before 0.15.0) didn't ask for the manifest's path: what it holds is used until Steam is asked again.
  if (words.size() != 5 || words[0] != "playden-steam-input" || (words[1] != "1" && words[1] != "2")) return std::nullopt;
  const auto number = [](const std::string& text) -> std::optional<std::uint64_t> {
    if (text.empty() || text.size() > 20 || text.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    errno = 0;
    char* stop = nullptr;
    const auto value = std::strtoull(text.c_str(), &stop, 10);
    if (errno != 0 || !stop || *stop != '\0') return std::nullopt;
    return value;
  };
  const auto id = number(words[2]);
  const auto checked = number(words[4]);
  if (!id || !checked || *checked > static_cast<std::uint64_t>(INT64_MAX)) return std::nullopt;
  SteamInputConfigCache cache;
  cache.published_file_id = *id;
  cache.controller_type = words[3];
  cache.checked = static_cast<std::int64_t>(*checked);
  auto text_at = end + 1;
  cache.manifest_asked = words[1] == "2";
  if (cache.manifest_asked) {
    const auto line = bytes->find('\n', text_at);
    if (line == std::string::npos) return std::nullopt;
    cache.manifest_path = bytes->substr(text_at, line - text_at);
    if (!cache.manifest_path.empty() && !IsSteamInputManifestPath(cache.manifest_path)) return std::nullopt;
    text_at = line + 1;
  }
  cache.text = bytes->substr(text_at);
  if (cache.text.size() > kSteamInputConfigMaxBytes) return std::nullopt;
  if (cache.published_file_id != 0 && cache.text.empty()) return std::nullopt;
  return cache;
}

bool WriteSteamInputConfigCache(const std::string& install_root, const SteamInputConfigCache& cache) {
  if (cache.text.size() > kSteamInputConfigMaxBytes || cache.checked < 0) return false;
  std::string type = cache.published_file_id ? cache.controller_type : "-";
  if (type.empty() || type.find_first_of(" \t\r\n") != std::string::npos) return false;
  if (!cache.manifest_path.empty() && !IsSteamInputManifestPath(cache.manifest_path)) return false;
  const std::string head = "playden-steam-input 2 " + std::to_string(cache.published_file_id) + " " + type + " " +
                           std::to_string(cache.checked) + "\n" + cache.manifest_path + "\n";
  return WriteFileAtomically(fs::path(install_root) / kSteamInputConfigFile,
                             head + (cache.published_file_id ? cache.text : std::string()), 0644);
}

bool SteamInputConfigDue(const std::optional<SteamInputConfigCache>& cache, std::int64_t now) {
  if (!cache || !cache->manifest_asked) return true;
  const auto wait = cache->published_file_id != 0 || !cache->manifest_path.empty() ? kSteamInputConfigRefreshSeconds : kSteamInputConfigRecheckSeconds;
  return now < cache->checked || now - cache->checked >= wait;
}

}  // namespace playden::runtime
