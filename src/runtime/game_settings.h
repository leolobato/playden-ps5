#pragma once

#include "library/game_ref.h"
#include "library/store.h"
#include "runtime/controller_layout.h"
#include "runtime/kit_version.h"
#include "runtime/prospero_profile.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// Per-game settings: the catalogue the settings sheet is drawn from, the recipe and preset
// data that supply defaults, and the effective values that become the prospero profile and
// dxvk.conf.
//
// Resolution order for each setting:
//   Playden default -> recipe default -> preset -> player override,
// except that a setting the recipe locks keeps the recipe value until the player chooses
// "Change anyway" (an "unlock.<id>" entry in the overrides). An absent override means
// "inherit"; an explicit value, including "off" or an empty text, is never treated as absent.
//
// A recipe only supplies starting values: the program, its folder and arguments, the
// arguments the game needs and the library overrides each have a row the player can change.

// Where the Game settings sheet lists a setting, in sheet order. Button mapping and Controller tuning are submenus of
// Controls; Compatibility (with its Graphics, Steam and Windows parts) and Advanced start collapsed.
// In the order the Game settings sheet lists them.
enum class SettingGroup {
  kGame,
  kOnline,  // Online play (needs online-steam); without it these rows go under Compatibility › Steam
  kStore,   // The game's own store and publisher (Epic sign-in, Ubisoft Connect, EA app): under the Store heading,
            // whatever online-steam says; first for a game from another store
  kDisplay,
  kControls,
  kButtonMapping,
  kControllerTuning,
  kSound,
  kCompatibility,
  kGraphics,
  kSteam,
  kWindows,
  kAdvanced,
};
enum class ApplyMode { kNextLaunch, kGameClosed, kPreparesBottle };
enum class SettingKind { kChoice, kText };
enum class ValueSource { kPlayden, kRecipe, kPreset, kUser };

// What the runtime kit can apply beyond the prospero profile.
struct KitCapabilities {
  bool dxvk_config = false;   // dxvk.conf in the game folder is read (roadmap step S0)
  bool dxvk_present = false;  // the display honors DXVK's present interval (VSync off)
  bool environment = false;  // prospero-win [environment] section (upstream U1, not released)
  bool registry = false;     // Playden can edit the stopped bottle's user.reg (decision D2)
  bool input_tuning = false;  // prospero-win [input] rumble (U4's controller tuning; only rumble is left)
  // prospero-win [audio] volume and [audio] microphone. Count only for a title that runs this kit's runtime, like
  // display_120hz: an older title refuses a profile with [audio].
  bool audio_volume = false;
  bool audio_volume_needs_update = false;
  bool audio_microphone = false;
  bool audio_microphone_needs_update = false;
  bool shared_sections = false;  // Wine maps unaligned shared PE sections as private copies (patch 0602)
  bool title_any_id = false;     // one title shell for every game; no fixed set of titles
  // The title finds a USB game's drive when it starts, so it can be published naming no mount.
  bool game_root_usb_search = false;
  // [steam] install_dir: the title shows a Steam game in steamapps\common (kKitSteamLibraryPath), when the game's Steam
  // library folder row is Steam's folder. Counts only for a title that runs this kit's runtime, like display_120hz.
  bool steam_library_path = false;
  bool steam_library_path_needs_update = false;
  // [runtime] system_locale and user_locale (kKitWindowsLocale): the Language and region and System locale rows.
  // Counts only for a title that runs this kit's runtime, like display_120hz.
  bool windows_locale = false;
  bool windows_locale_needs_update = false;
  // The runtime's built-in amd_ags_x64.dll (kKitAmdAgs): the AMD GPU Services row. Counts only for a title that runs
  // this kit's runtime, like display_120hz: an older title's Wine has no such library.
  bool amd_ags = false;
  bool amd_ags_needs_update = false;
  bool game_root_unowned = false;  // games start from drives that record no file owners (exFAT)
  // The title's start check admits Playden's folders and files at any mode of its user's (#868). Counts only for a
  // title made from this kit: an older title shell still wants them owner-only.
  bool publication_open_modes = false;
  bool title_shared_runtime = false;  // kKitTitleSharedRuntime: new titles share one runtime folder (#1001)
  bool opengl_zink = false;        // OpenGL games draw through Mesa's Zink, not the PS5 OpenGL SDK
  bool wine_mono = false;          // .NET programs start on the kit's Wine Mono
  bool vkd3d_proton = false;       // the kit's runtime carries vkd3d-proton's Direct3D 12 DLLs
  bool driver_threads = false;     // threads started in a hosted driver skip the game's thread attach (NW.js)
  // [display] refresh on every graphics path and [display] frame_rate (paced by the display). Counts only for a title
  // that runs this kit's runtime: an older runtime refuses a profile with frame_rate (KitForTitleRuntime).
  bool display_120hz = false;
  bool display_120hz_needs_update = false;  // the kit has it, but the game's title still runs an older runtime
  // [runtime] version = 2: the title applies the driver's defaults (wave32 pixel shaders), and keeps wave64 for a
  // profile without the key. Counts only for a title that runs this kit's runtime, like display_120hz.
  bool profile_version_2 = false;
  bool profile_version_2_needs_update = false;
  // [input] rumble = 0-100 alone, without the rest of controller tuning. Counts only for a title that runs this kit's
  // runtime, like display_120hz.
  bool input_rumble = false;
  bool input_rumble_needs_update = false;
  // [display] framegen = off|2|3|4 (frame generation in libvulkan.prx). Counts only for a title that runs this kit's
  // runtime, like display_120hz.
  bool display_framegen = false;
  // [display] fps_counter = true (the frame rate drawn by libvulkan.prx, for Direct3D 12 on vkd3d-proton). Counts only
  // for a title that runs this kit's runtime, like display_120hz.
  bool display_fps_counter = false;
  bool display_fps_counter_needs_update = false;
  // [display] hud = fps|frametimes|full (the runtime kit's performance overlay, drawn by libvulkan.prx on every game
  // that presents with Vulkan: DXVK, vkd3d-proton, Zink). Counts only for a title that runs this kit's runtime, like
  // display_120hz.
  bool display_hud = false;
  bool display_hud_needs_update = false;
  // [application] arguments up to 4096 bytes and profiles up to 16384 (kKitLaunchArguments4096). Counts only for a title
  // that runs this kit's runtime, like display_120hz.
  bool launch_arguments_4096 = false;
  bool launch_arguments_4096_needs_update = false;
  // [environment] WINE_LARGE_ADDRESS_AWARE = 1 gives a 32-bit program 4 GB (kKitLargeAddressAware). Counts only for a
  // title that runs this kit's runtime.
  bool large_address_aware = false;
  bool large_address_aware_needs_update = false;
  // [environment] PW_NSIPROXY_DISABLE = 1 keeps a 64-bit game from hosting nsiproxy, so it lists no network adapters
  // (kKitNsiproxySwitch). Counts only for a title that runs this kit's runtime.
  bool nsiproxy_switch = false;
  bool nsiproxy_switch_needs_update = false;
  // [environment] WINE_PS5_PARK_FILES and WINE_PS5_CACHED_FILES, the open-file budgets (kKitEnvironmentFileBudgets).
  // Counts only for a title that runs this kit's runtime.
  bool environment_file_budgets = false;
  bool environment_file_budgets_needs_update = false;
  bool launcher_mode = false;  // [launcher]: the game starts through a launcher (kKitLauncherMode)
  bool launcher_mode_needs_update = false;  // the kit has it, but the game's title still runs an older runtime
  // [launcher] chain_hops (kKitLauncherChainHops). Only for a title that runs this kit's runtime: an older one refuses
  // a profile that names it.
  bool launcher_chain_hops = false;
  // [launcher] after = N (kKitLauncherAfter): the launcher is the program the chain runs after N. Only for a title
  // that runs this kit's runtime: an older one refuses a profile that names it.
  bool launcher_after = false;
  // [launcher] chain = off: holding the touchpad swaps to a second preset, without a launcher (kKitTouchpadSwitch).
  // Counts only for a title that runs this kit's runtime, like launcher_mode.
  bool touchpad_switch = false;
  bool touchpad_switch_needs_update = false;
  bool display_framegen_needs_update = false;
  // [input] mode = playstation: the game finds the DualSense as a DualShock 4 on its HID bus, and no XInput
  // controller. Counts only for a title that runs this kit's runtime, like display_120hz.
  bool input_playstation = false;
  bool input_playstation_needs_update = false;
  // The title shows a PS5 notification a program asks for and answers an invite with L3 + R3 (kKitTitleNotify), so
  // Game invites can ask or only show. Counts only for a title that runs this kit's runtime, like display_120hz.
  bool title_notify = false;
  bool title_notify_needs_update = false;
  // The title runs a second program beside the game ([helper], kKitHelperProcess): the Steam host of Steam features =
  // Online. Counts only for a title that runs this kit's runtime, like display_120hz.
  bool helper_process = false;
  bool helper_process_needs_update = false;
  // [helper] identity = launcher: the title runs a publisher's launcher as the game's parent (prospero-win 1a2cc69,
  // first in kit 0.33). A title made with an older kit refuses the key, so it waits like helper_process.
  bool helper_launcher_identity = false;
  bool helper_launcher_identity_needs_update = false;
  // [debug] env PW_SUBPAGE_FIXES=1 turns on Wine's fixes for faults beside a protected page (prospero-win patches
  // 1033-1036, first in kit 0.33): the Memory fault fixes row. An older title's Wine ignores the variable, so the row
  // waits for its update like helper_launcher_identity.
  bool subpage_fixes = false;
  bool subpage_fixes_needs_update = false;
  // [debug] env PW_SYSCALL_DISPATCH=1 opts the game into kstuff-ng's syscall dispatch, which copy protection that makes
  // its own system calls (Denuvo) needs (kKitSyscallDispatch, prospero-win patch 1053): the DRM system calls row.
  // Runtime kits 0.38 to 0.40 dispatch for every game and have no such switch. An older title's Wine ignores the
  // variable, so the row waits for its update like subpage_fixes.
  bool syscall_dispatch = false;
  bool syscall_dispatch_needs_update = false;
  // [debug] env PW_MEDIA_NO_D3D11=1 decodes videos to system memory (prospero-win patch 0486, first in kit 0.45): the
  // Video decoding row. An older title's Wine ignores the variable, so the row waits for its update like subpage_fixes.
  bool system_memory_video = false;
  bool system_memory_video_needs_update = false;
  // Input-only USB controllers through Winebus.
  bool usb_hid = false;
  bool usb_hid_needs_update = false;
  // [input] map = 1 and a controller layout's lines (kKitInputMap): the Controller layout row. Counts only for a title
  // that runs this kit's runtime, like display_120hz.
  bool input_map = false;
  bool input_map_needs_update = false;
  // [launcher] map = 1 and a layout's lines (kKitLauncherMap): Touchpad hold's Switch to a template…. Counts only for
  // a title that runs this kit's runtime, like display_120hz.
  bool launcher_map = false;
  bool launcher_map_needs_update = false;
};

struct SettingChoice {
  std::string value;
  std::string label;
  std::string explanation;
  // The picker shows this as a heading over the choice when the one before it has another (Resolution's 4:3 sizes);
  // empty: no heading.
  std::string heading;
  // The first Playden release that reads this value, for a value added to a row from 0.13.0 on; empty for the values
  // older ones already read. An older Playden refuses a recipe whose value it doesn't know, as it does an unknown row,
  // so SettingsSinceJson lists these too.
  std::string since;
};

struct SettingDefinition {
  std::string id;
  std::string label;
  std::string effect;       // one-line description under the name
  // Names a player finds in Wine, DXVK or Steam tips online (WINEDEBUG, dxgi.maxFrameRate, a Steam launch option);
  // empty for Playden's own settings, whose profile keys mean nothing outside Playden.
  std::string also_called;
  SettingGroup group = SettingGroup::kGame;
  int phase = 1;            // roadmap phase that ships it
  ApplyMode apply = ApplyMode::kNextLaunch;
  SettingKind kind = SettingKind::kChoice;
  std::vector<SettingChoice> choices;  // empty for text and for launch_option (from the recipe)
  std::string playden_default;         // empty means "not written"
  // The first Playden release that reads the row ("0.13.0"), set on every row added from 0.12.0 on; empty for the
  // rows older ones already read. An older Playden refuses a recipe that names a row it doesn't know, so the
  // recipes release lists the newest `since` a recipe needs as its min_playden (SettingsSinceJson).
  std::string since;
};

const std::vector<SettingDefinition>& SettingsCatalogue();
const SettingDefinition* FindSetting(std::string_view id);

// settings-since.json for the recipes repository: {"format_version": 1, "settings": {"<id>": "<since>", ...}}, every
// row a recipe may name (the catalogue and the retired rows, which read as ""), sorted by id, then "choices":
// {"<id>": {"<value>": "<since>", ...}, ...}, the values added to a row after it shipped. docs/settings-since.json
// holds a copy that a test keeps equal to it.
std::string SettingsSinceJson();

// Whether the sheet lists a setting at all. Every setting is listed, so players see what is
// coming; one the kit, the game or Playden cannot apply yet is disabled with its reason
// (EffectiveValue::available). Button rows live under Button mapping.
bool SettingShown(const SettingDefinition& definition, const KitCapabilities& kit);

// online-steam in features.txt (app/experimental_features.h), set once at startup before any settings are evaluated.
// Off: Steam features has no Online choice, Steam sign-in and Steam network are not listed, and the emulator stays off
// the network.
void SetOnlineSteamEnabled(bool enabled);
bool OnlineSteamEnabled();
// Whether a setting's choice is offered at all (Steam features = Online only with online-steam).
bool SettingChoiceOffered(std::string_view id, std::string_view value);
// Whether a player's or preset's value is no choice at all (Graphics = Automatic, #1525): the value under it applies (a
// preset's, else the recipe's or the game probe's), so the profile never gets a bare auto that the title shell draws
// like GDI.
bool ChoiceFollowsGame(std::string_view id, std::string_view value);

// The 17 controller buttons prospero-win binds, as setting ids "button.<name>".
// The rows a controller preset sets, by preset id: setting id → value.
const std::map<std::string, std::map<std::string, std::string>>& ControllerPresetInputs();
const std::map<std::string, std::map<std::string, std::string>>& ControllerPresetButtons();
// Touchpad hold's menu preset, the [launcher] buttons it writes: the Mouse preset's clicks, the D-pad as keyboard
// arrows and Triangle as Esc.
const std::map<std::string, std::string>& TouchpadMenuButtons();
const std::vector<std::string>& ProsperoButtons();

struct LaunchEntry {
  std::string id;
  std::string label;
  std::string executable;         // relative to the install root, '/' or '\' separated
  std::string working_directory;  // relative to the install root; empty = executable's folder (see below)
  std::string arguments;          // this entry's own arguments, after the recipe's
  // With an empty working_directory: start in the install root instead, as Steam does for an
  // entry that names no folder.
  bool in_install_root = false;
};

// The folder an entry starts in, relative to the install root ("" is the root itself); nothing
// when its paths leave the game folder.
std::optional<std::string> LaunchWorkingFolder(const LaunchEntry& launch);

// One value Playden owns in the bottle's user.reg (HKEY_CURRENT_USER). An empty data
// removes the value, so the game inherits Wine's default again.
struct RegistryValue {
  std::string key;   // e.g. Software\Wine\AppDefaults\hl2.exe (single backslashes)
  std::string name;  // e.g. Version
  std::string data;  // Wine's text form: "\"win7\"" or "dword:00000078"; empty removes
  bool default_value = false;  // Wine uses @= for a key's unnamed value
};

// One value a recipe puts in an INI file of the game's own folder (runtime/recipe_ini.h): written
// only while the key is missing or empty, so the player's own choice is never replaced.
struct IniValue {
  std::string file;     // relative to the game folder, '/' separators, e.g. BmGame/Config/UserEngine.ini
  std::string section;  // without brackets, e.g. Engine.Engine
  std::string key;
  std::string value;
};

inline bool operator==(const IniValue& left, const IniValue& right) {
  return left.file == right.file && left.section == right.section && left.key == right.key && left.value == right.value;
}

struct GameRecipe {
  std::string id;
  int version = 0;
  // A Steam game's app ID, or the runtime number of a game from another store, which `game` names.
  std::uint32_t app_id = 0;
  // The game ("store"/"game" on disk, written only when not Steam). Default: the Steam game app_id
  // names, as in every shipped recipe; RecipeGame resolves it.
  GameId game;
  std::string name;
  std::vector<LaunchEntry> launch_entries;  // the first is the default
  // Arguments the game needs. "{resolution}" is replaced by resolution_arguments with
  // {w} and {h} filled from the Resolution setting. Player arguments are appended after.
  std::string arguments;
  std::string resolution_arguments;
  std::string dll_overrides;  // always written first; the player can only add entries
  std::string architecture = "pe32";
  std::string runtime = "wine-wow64";
  std::string prefix = "game";
  std::string graphics = "auto";
  std::map<std::string, std::string> defaults;  // setting id -> value
  std::set<std::string> locked;                 // setting ids the player cannot change
  std::string detected;  // generated recipes: what the game's files showed (GameDefaults::summary)
  // A settings-only community recipe filled from a generated recipe (FillSettingsOnlyRecipe): the generated recipe's
  // launch rules apply to the fields it took (UsesGeneratedLaunch). Never in a file; not serialized.
  bool generated_launch = false;
  int defaults_revision = 0;  // generated recipes: the DefaultsRevision of the defaults above
  // Values the bottle's user.reg gets when the game's files are prepared, as a Steam install
  // script's would be (docs/community-recipes.md): strings under HKEY_CURRENT_USER.
  std::vector<RegistryValue> registry;
  // Values the game's own INI files get when its files are prepared, for a setting the game's
  // launcher would write before starting the game, which the console can't do (Batman: Arkham Asylum).
  std::vector<IniValue> ini;
  // Where the game's own steam_api DLL must also be on disk while the emulator answers it, for a game that hashes the
  // file it finds there (docs/community-recipes.md). Shipped recipes only.
  std::vector<std::string> steam_api_copies;
  // With Steam features = Online, the game's SteamStub programs stay as Steam installed them, and Valve's client answers
  // the wrapper: for a game that checks its own program's bytes (DAVE THE DIVER, #1536). Other modes unpack them as
  // usual (runtime/steam_stub.h). Shipped recipes only.
  bool keep_steam_stub = false;
  // Files Playden ships in runtime/recipes/files/<recipe id>, placed at these paths in the game folder when its files
  // are prepared, for a game that can't run on the console without them (runtime/recipe_files.h). Shipped recipes only.
  std::vector<std::string> game_files;
  // Files an earlier version of this recipe placed with game_files, and the SHA-256 (64 lowercase hex) of each as it
  // was shipped: removed from the game folder when its files are prepared, if the file there still has those bytes
  // (runtime/recipe_files.h). Shipped recipes only.
  std::vector<std::pair<std::string, std::string>> retired_game_files;
  // How many programs in a row a launcher-mode game's exec chain records ([launcher] chain_hops, 1-4); 0: the
  // runtime's own limit. For a game whose own program starts a helper (a crash reporter) that must not restart the
  // title when the game ends. Written only when the kit has kKitLauncherChainHops. Shipped recipes only.
  int launcher_chain_hops = 0;
  // What the kit's template bottle must provide ("audio": "ps5"); see UnmetRecipeRequirements.
  std::map<std::string, std::string> requirements;
  // A community recipe's identity besides its id: the SHA-256 (64 lowercase hex) of its file as
  // published, set by whoever loaded it from the cache; never serialized. Empty for the recipes
  // Playden ships and generates, whose identity is `version`. See RecipeVersionTag.
  std::string revision;
};

// What an installed game's record (RuntimeInstall::recipe_version) and its publication carry as the
// recipe's version: the first kCommunityRevisionPrefixBytes of a community recipe's revision, else
// the whole number `version` as text. Every match of a recipe to an install compares this.
inline constexpr std::size_t kCommunityRevisionBytes = 64;
inline constexpr std::size_t kCommunityRevisionPrefixBytes = 32;
std::string RecipeVersionTag(const GameRecipe& recipe);
// 64 lowercase hex characters; a prefix: exactly 32.
bool IsCommunityRevision(std::string_view text);
bool IsCommunityRevisionPrefix(std::string_view text);
// Whether a tag (a record's recipe_version) names this revision: its first 32 characters.
bool RevisionHasTag(std::string_view revision, std::string_view tag);

struct SettingsPreset {
  std::string id;
  std::string name;
  std::string try_when;
  std::string short_hint;
  std::map<std::string, std::string> settings;  // only the settings it changes
};

// The community recipe the player wants for a game (docs/community-recipes.md): its id and the
// revision (64 hex) it was chosen at. A newer revision of the same recipe is never applied
// silently: the choice keeps its revision until the player chooses the updated one. game is the game the recipe is
// for when it is another game's (found by searching by name, docs/community-recipes.md); invalid for one of the game's
// own recipes (its GameRef's), as every record before linking. The runtime takes a recipe only for one of the two.
struct CommunityRecipeChoice {
  std::string id;
  std::string revision;
  GameRef game;
};
inline bool operator==(const CommunityRecipeChoice& left, const CommunityRecipeChoice& right) {
  return left.id == right.id && left.revision == right.revision && left.game == right.game;
}
inline bool operator!=(const CommunityRecipeChoice& left, const CommunityRecipeChoice& right) { return !(left == right); }
// The recipe a game's shared settings were sent as (Phase 5): the submission the service answered
// with and the recipe id it belongs to, so a later share updates it instead of making a new one. game is the
// GameRef the share was made for (invalid when unknown: an older record); a share is only updated for the same one.
struct SharedRecipeRef {
  std::string submission_id;
  std::string recipe_id;
  GameRef game;
};
inline bool operator==(const SharedRecipeRef& left, const SharedRecipeRef& right) {
  return left.submission_id == right.submission_id && left.recipe_id == right.recipe_id && left.game == right.game;
}
inline bool operator!=(const SharedRecipeRef& left, const SharedRecipeRef& right) { return !(left == right); }

// What Playden persists per game.
struct GameSettingsRecord {
  std::string preset_id;  // empty = Playden default
  std::map<std::string, std::string> overrides;
  std::uint64_t revision = 0;
  // A game from another store that uses Steamworks: its Steam app ID for the emulator, when the game's
  // folder has no steam_appid.txt (the game's own file wins). 0: not set. Saved only when set.
  std::uint32_t steam_app_id = 0;
  // A Steam game whose launch options are all for other branches: the program the player chose at
  // Install. Its option goes first when the game is prepared. Empty: not set. Saved only when set.
  std::string steam_launch;
  // The game's base is one choice: Playden default (both empty), a preset, or a community recipe.
  // ChooseCommunityRecipe and ChoosePreset keep them exclusive; a saved file naming both loads as the
  // community recipe alone. Saved only when set.
  CommunityRecipeChoice community_recipe;
  // Set once the game's settings were shared from Playden. Saved only when set.
  SharedRecipeRef shared_recipe;
  // Another game whose recipes the chooser lists beside the game's own, and whose newer revisions show as updates:
  // set when the player chose one of its recipes from a search, cleared by Unlink. Saved only when set.
  GameRef linked_game;
  // Loading changed the record (an earlier build's Graphics = Automatic dropped, its revision moved on): the file is
  // rewritten once at startup (SaveUpgradedGameSettingsFile). Not saved, not compared.
  bool changed_on_load = false;
};

inline bool operator==(const GameSettingsRecord& left, const GameSettingsRecord& right) {
  return left.preset_id == right.preset_id && left.overrides == right.overrides && left.revision == right.revision &&
         left.steam_app_id == right.steam_app_id && left.steam_launch == right.steam_launch &&
         left.community_recipe == right.community_recipe && left.shared_recipe == right.shared_recipe &&
         left.linked_game == right.linked_game;
}
inline bool operator!=(const GameSettingsRecord& left, const GameSettingsRecord& right) { return !(left == right); }

// The player chooses a community recipe as the game's base: clears the preset. Both bump revision. game: the game the
// recipe is for when it is another game's (CommunityRecipeChoice::game), which also becomes the linked game.
void ChooseCommunityRecipe(GameSettingsRecord* record, std::string id, std::string revision, GameRef game = {});
// The player chooses a preset (empty: Playden default) as the base: clears the community recipe.
void ChoosePreset(GameSettingsRecord* record, std::string preset_id);

struct EffectiveValue {
  std::string value;  // empty = not written
  ValueSource source = ValueSource::kPlayden;
  bool locked = false;
  bool unlocked = false;   // locked by the recipe, but the player chose "Change anyway"
  bool available = true;   // false: the row is disabled and the value is not applied
  std::string reason;      // why it is unavailable or locked
  // The row needs the kit's runtime, which the game's title does not run yet (KitCapabilities::
  // display_120hz_needs_update): it can be chosen and saved now, but `value` stays what the title's runtime takes
  // until the title is updated. after_update is the saved choice that applies then, when it differs from `value`.
  bool waits_for_update = false;
  std::string after_update;
  // What a disabled row shows when another row decides its value: Reported feature level shows the level typed in
  // Environment variables. Display only: `value` stays the row's own, for shares, presets and the bottle.
  std::string shown;
};

// Why a row's saved choice waits: the title must move to the kit's runtime first.
inline constexpr const char* kAppliesAfterKitUpdate = "Applies after the runtime kit update: Play or Maintenance > Update runtime.";
// The value a row shows and the player chose: the one that applies after the kit update, else the applied one.
inline const std::string& ChosenValue(const EffectiveValue& value) {
  return value.after_update.empty() ? value.value : value.after_update;
}

struct EffectiveSettings {
  std::map<std::string, EffectiveValue> values;
  // The program that starts: a recipe launch entry, or the player's own program
  // (id kProgramEntryId), with the player's folder and arguments applied. Null when the
  // recipe has no launch entry and the player chose no program yet.
  const LaunchEntry* launch = nullptr;
  std::shared_ptr<const LaunchEntry> launch_storage;  // owns *launch
  std::string arguments;                // full argument string written to the profile
  std::string dll_overrides;
  std::string graphics;
  std::string architecture;             // pe32 or pe64; follows the program
  // The runtime takes Environment variables as [debug] env lines (upstream prospero-win), not [environment].
  bool environment_as_debug_env = false;
  // The runtime reads [debug] env lines (Zink kits). With [environment] as well, a variable [environment] does not
  // take (PW_, GALLIUM_, ZINK_, VK_) still goes there.
  bool debug_env_lines = false;
  // Direct3D 12 through vkd3d-proton: ApplyD3D12Library puts its DLLs in the bottle before the game starts.
  bool vkd3d_proton = false;
  // The performance overlay is the runtime kit's (KitCapabilities::display_hud) for this game's graphics (DXVK or
  // OpenGL): Overlay detail goes to [display] hud, not to dxvk.hud or show_fps.
  bool display_hud = false;
  // Pixel shaders as the driver gets them: "wave32" or "wave64" adds a variable to the environment; empty (a kit
  // without environment variables) leaves the driver's default.
  std::string pixel_shader_waves;
  // The profile's [runtime] version: 2 when the game's title applies the driver's defaults (wave32 pixel shaders, so
  // Wave32 needs no variable); 1 (no key written) otherwise, and Wave32 adds pswave32 itself.
  int profile_version = 1;
  // The game's title takes 4096-byte arguments and a profile up to 16384 bytes (launch-arguments-4096).
  bool long_profile = false;
  // The title's runtime honors [display] refresh on every graphics path and paces [display] frame_rate itself
  // (KitCapabilities::display_120hz); without it Frame limit is DXVK's maxFrameRate, as before.
  bool display_120hz = false;
  bool display_120hz_needs_update = false;
  // The title's runtime takes [input] mode = playstation (KitCapabilities::input_playstation).
  bool input_playstation = false;
  bool input_playstation_needs_update = false;
  // The title's runtime shows a program's notifications (KitCapabilities::title_notify): Game invites Ask and
  // Only show need it.
  bool title_notify = false;
  bool title_notify_needs_update = false;
  // The title's runtime runs the Steam host beside the game (KitCapabilities::helper_process): Steam features = Online
  // needs it.
  bool helper_process = false;
  bool helper_process_needs_update = false;
  // It also takes [helper] identity = launcher (KitCapabilities::helper_launcher_identity): a publisher's launcher
  // that must be the game's parent needs it.
  bool helper_launcher_identity = false;
  bool helper_launcher_identity_needs_update = false;
  // The title's runtime reads the profile's [environment] section (KitCapabilities::environment).
  bool environment_section = false;
  // [launcher] chain_hops for a game started through a launcher: the recipe's, when the title's runtime reads it
  // (KitCapabilities::launcher_chain_hops); 0 writes nothing.
  int launcher_chain_hops = 0;
  // Whether the title's runtime reads chain_hops at all: an Epic profile then asks for one hop (epic-launch.exe starts
  // the game, and nothing the game starts restarts the title) unless the recipe names its own.
  bool launcher_chain_hops_available = false;
  // Whether the title's runtime reads [launcher] after: an Epic game started through its own launcher then gives the
  // launcher's preset to the program epic-launch.exe starts, not to epic-launch.exe (KitCapabilities::launcher_after).
  bool launcher_after_available = false;
  // The player's names for layouts (their layout templates), by ControllerLayoutNameKey: the switch notice names the
  // game's own controls by them. Built-in templates are named without it.
  std::map<std::string, std::string> layout_names;
};

// The mode a held layout plays in: its own, except the PlayStation controller, which only a game that sees the
// PlayStation controller itself keeps (the runtime gives a game one controller for the whole session: a held
// PlayStation layout would take an Xbox controller game's controller away). The Xbox controller then.
std::string HeldLayoutMode(std::string_view held_mode, std::string_view game_mode);

// The key layout_names uses for a layout: its mode, a line break, and its canonical text.
std::string ControllerLayoutNameKey(std::string_view mode, std::string_view canonical_layout);

// The launch entry of the game's own program, started in place of a store's launcher that only starts it (GameInsteadOf)
// or of a store's program the console can't start (a batch file, #1442).
inline constexpr const char* kGameEntryId = "game";
// The launch entry id of a program the player chose from the game folder.
inline constexpr const char* kProgramEntryId = "program";
// The launch entry id of the program a publisher's pack names for the game.
inline constexpr const char* kPublisherEntryId = "publisher";
// Override key prefix for "Change anyway" on a row the recipe locks: "unlock.<setting id>" = "on".
inline constexpr const char* kUnlockPrefix = "unlock.";
bool IsUnlockKey(std::string_view key);
// Override key prefix for the game's own Playden default of a row: "default.<setting id>" = value. Playden sets it, not
// the player (a Steam game installed by this Playden: Steam library folder = Steam's folder), so the row shows the value
// as Playden's default (ValueSource::kPlayden): not a change, never shared or put in a preset, and kept by Reset and by
// a switch of preset or recipe. Only the rows in IsGameDefaultKey take one.
inline constexpr const char* kGameDefaultPrefix = "default.";
bool IsGameDefaultKey(std::string_view key);
// The game's own defaults among its overrides (the IsGameDefaultKey entries), which a baseline of the game's settings
// without the player's changes keeps.
std::map<std::string, std::string> GameDefaultOverrides(const std::map<std::string, std::string>& overrides);
// Whether the overrides hold a choice of the player's: anything but the game's own defaults.
bool HasPlayerOverrides(const std::map<std::string, std::string>& overrides);

struct SettingsError {
  std::string setting_id;
  std::string message;
};

// A WINEDLLOVERRIDES list split at ';', without empty entries.
std::vector<std::string> SplitDllOverrides(const std::string& list);
// The DXVK entry a generated recipe adds while graphics is "dxvk": it follows graphics, so the
// player can't remove it from the list.
bool IsGraphicsDllOverride(const GameRecipe& recipe, const std::string& entry);

bool BuildEffectiveSettings(const GameRecipe& recipe, const SettingsPreset* preset,
                            const std::map<std::string, std::string>& overrides, const KitCapabilities& kit,
                            EffectiveSettings* settings, SettingsError* error);

// What a player preset made from a game keeps (My presets). kSave: what the player chose for the game, either as its
// base (a preset's values, a community recipe's) or as its own changes. kOwnChanges: its own changes alone, to move
// into the player preset it uses, including the input rows implied by a user-selected controller preset.
enum class PresetCapture { kSave, kOwnChanges };
// The settings a preset made from a game's effective settings holds: each row a preset may set (ValidatePresetSetting)
// whose value the player chose, as the row shows it (ChosenValue). Chosen means from the player (kUser) or a preset
// (kPreset, which includes the rows a chosen controller preset brings) and, for kSave on a community recipe (recipe
// is the one the settings were built from), the recipe's values other than its graphics. The game's own recipe
// (built-in or detected), a community recipe's graphics and Playden's defaults describe this game, so they are left
// out, as are rows the recipe locks (also when changed anyway) and rows that don't apply here (unavailable, except one
// that waits for the kit update). A chosen value
// equal to Playden's default is kept: it is what makes the row differ from a recipe or preset underneath, like the
// built-in OpenGL game preset's 60 Hz.
std::map<std::string, std::string> PresetSettingsFromGame(const GameRecipe& recipe, const EffectiveSettings& settings,
                                                          PresetCapture capture);

// Why one choice of a row cannot apply with the other effective values (Frame limit 120 and 40 need 120 Hz output,
// Controller PlayStation a kit with input-playstation, Game invites Ask and Only show a runtime with title-notify), or
// empty when it can. BuildEffectiveSettings turns such a saved choice into the Playden default (Game invites: Ask and
// Only show into Off), with this reason.
// On a title that still runs an older runtime, a choice that needs the kit's (Frame limit 120 with 120 Hz output
// chosen) is not unavailable: it waits for the update (SettingChoiceWaitsForUpdate).
std::string SettingChoiceUnavailable(const EffectiveSettings& settings, std::string_view id, std::string_view value);
// Whether a choice SettingChoiceUnavailable allows applies only once the game's title runs the kit's runtime. It can
// be saved now; until then the row applies the Playden default (EffectiveValue::after_update).
bool SettingChoiceWaitsForUpdate(const EffectiveSettings& settings, std::string_view id, std::string_view value);
// What a choice does, under its name in the chooser: the catalogue's explanation, or one that fits what draws it here
// (Overlay detail with the runtime kit's overlay).
std::string SettingChoiceExplanation(const EffectiveSettings& settings, std::string_view id, std::string_view value);

// The controller layout (controller_layout, runtime/controller_layout.h).
// What the rows it replaces say while it applies.
inline constexpr const char* kSetByControllerLayout = "Set by the controller layout.";
// Whether a layout applies: set, and the game's title runs a runtime kit with input-map. The profile then gets map = 1
// and the layout's lines, and the rows SetByControllerLayout names are unavailable.
bool ControllerLayoutInEffect(const EffectiveSettings& settings);

// Whether the game's profile starts it through a launcher with the exec chain on ([launcher] without chain = off): Start
// through a launcher is on and the runtime kit takes the launcher's preset. Each program the launcher starts is then a new
// start of the title, with a Steam host of its own.
bool StartsThroughLauncher(const EffectiveSettings& settings);
// The rows a layout replaces: Controller preset, Pointer stick, Pointer speed and every button.<name>. Controller,
// Rumble and Touchpad hold stay.
bool SetByControllerLayout(std::string_view id);
// Why the game's runtime kit can't run a layout (text, possibly empty), naming the runtime kit it needs; empty when it
// can. kAppliesAfterKitUpdate when the kit can and only the game's title is older. An empty layout is checked for the
// row itself, which needs input-map.
std::string ControllerLayoutUnsupported(std::string_view text, const KitCapabilities& kit);
// A layout to start editing from, and the controller mode it is for: the layout in effect (or waiting for the title's
// update), or else one made from what
// the game uses now (the controller preset, the button rows, the touchpad binding and the pointer stick), which gives
// the game the same input. Every input gets a line. Touchpad hold has no part in it.
struct ControllerLayoutSeed {
  std::string text;  // canonical
  std::string mode;  // xinput, playstation or keyboard: the Controller row's value (its chosen value when it waits)
};
ControllerLayoutSeed SeedControllerLayout(const EffectiveSettings& settings);
// Saves a layout as the player's, with the controller mode it is for (empty mode: Controller is left as it is), so
// the mode travels with the layout into My presets and shares even when it came from a controller preset.
void SetControllerLayout(GameSettingsRecord* record, const std::string& text, const std::string& mode);
// Removes the player's layout: the game goes back to its preset and button rows. When the recipe or the preset sets a
// layout, the player's empty value keeps that one off too.
void ResetControllerLayout(GameSettingsRecord* record, const GameRecipe& recipe, const SettingsPreset* preset);

// The variables Environment variables accepts (IsProsperoEnvironmentEntry, IsProsperoDebugEnvEntry,
// IsBottleEnvironmentEntry and IsWindowsEnvironmentEntry), as the setting's description and a refusal tell the player.
inline constexpr char kEnvironmentNamesHint[] =
    "Names starting with DXVK_, MESA_, RADV_, SDL_, VK_, ZINK_, GALLIUM_ or PW_, and WINE_CPU_TOPOLOGY, "
    "WINE_LARGE_ADDRESS_AWARE, WINE_PS5_PARK_FILES and WINE_PS5_CACHED_FILES, reach Wine and the drivers. Any other "
    "name reaches the game's Windows programs only; other WINE names and Windows' own variables (PATH, TEMP...) are "
    "refused.";

// Checks one player value for one setting; used by the UI before saving an override.
bool ValidateSettingValue(const GameRecipe& recipe, std::string_view id, std::string_view value, std::string* reason);

struct ProfileTarget {
  std::string id;            // prospero profile id, also the file stem
  std::string install_root;  // console path of the game files
  // What the profile names instead, when not that: a USB game's search form (/mnt/usb/<folder>).
  std::string published_root;
  // A Steam game's folder in steamapps\common, for a title whose runtime shows it there ([steam], kit capability
  // steam-library-path); empty: the game is seen at its real path only. The profile names it only while the game's
  // Steam library folder row is Steam's folder.
  std::string steam_install_dir;
  // A launcher a publisher's pack runs beside the game ([helper], kit capability helper-process): its program
  // relative to install_root ('/' separated), the file below drive_c it writes when the game may start, and the
  // seconds to wait for it. Empty program: none. The Steam host of Steam features = Online takes the one helper
  // a title runs, so this one is left out for an Online game.
  std::string helper_program;
  std::string helper_ready;
  std::uint32_t helper_wait = 0;
  // "launcher" when the publisher helper is the game's required launcher: the profile marks it identity = launcher.
  std::string helper_identity;
  // True when the game uses Steam CEG DRM: [helper] runs steam-ceg.exe instead of steam.exe.
  bool steam_ceg = false;
  // True when the game's Steam page names Denuvo (RuntimeInstall::store_drm): DRM system calls = Automatic turns them
  // on.
  bool denuvo = false;
  // Arguments a publisher's pack adds after the game's own (its default title's program_args, for a game the player
  // turned the publisher on for: -upc_session_id for Ubisoft Connect). Empty: none.
  std::string publisher_arguments;
  std::string publisher_dll_overrides;
  // The libraries in the folder of each program the game may start with (LibrariesBesidePrograms): ProgramLibrariesKey
  // of the program -> their names without .dll. The Game's own libraries row picks from the started program's
  // (GameLibraryOverrides). Empty: nothing was looked up, and the profile names none.
  std::map<std::string, std::vector<std::string>> program_libraries;
  // Relative path of Playden's staged Epic launcher inside install_root (".playden-epic/epic-launch.exe") when an Epic
  // game's primary launch option starts through the [launcher] exec chain; empty for other stores and user-picked exes.
  std::string epic_launcher_executable;
};

// The full prospero profile: [application], [display], [input] and [debug].
// The dll_overrides line of the profile: the settings' list, and for an XNA game drawn with OpenGL kXnaOpenGlOverrides
// first, unless the list names d3d11 itself. AMD GPU Services = Runtime kit's adds kAmdAgsBuiltinOverride at the end,
// unless the list names amd_ags_x64 itself. Steam features = Online with the Steam host adds kSteamOverlayOffOverrides
// last, unless the list names an overlay library itself or has no room left for it.
std::string ProfileDllOverrides(const GameRecipe& recipe, const EffectiveSettings& settings);
// The Game's own libraries row. Its default: the shader compiler and D3DX, which Wine has its own builds of but games
// are tested with Microsoft's.
inline constexpr const char* kGameLibrariesDefault = "d3dcompiler_*,d3dx9_*,d3dx10_*,d3dx11_*";
// Whether value is the row's "off" or a ','-separated list of library names without .dll, each alone or ending in
// one '*' for every name that starts so.
bool IsGameLibraryPatterns(std::string_view value);
// The entry the profile's dll_overrides line gets for the row: the libraries (names without .dll) that one of the
// row's names matches and list doesn't name already, as "a,b=n,b", as many as fit the line after list. Empty: none.
std::string GameLibraryOverrides(std::string_view patterns, const std::vector<std::string>& libraries,
                                 const std::string& list);
bool RenderProsperoProfile(const GameRecipe& recipe, const EffectiveSettings& settings, const ProfileTarget& target,
                           ProsperoProfile* profile, std::string* reason);

// dxvk.conf for the game folder; empty when no DXVK option differs from DXVK's default.
std::string RenderDxvkConfig(const EffectiveSettings& settings);

// The PCI device IDs a game's DXGI adapter reports, in lower-case hex as games save them. Reported graphics card =
// Intel writes kIntelReportedDeviceId to dxvk.conf. RADV reports kRadvDeviceId (an AMD BC-250, the GPU its PS5 support
// copies) from runtime kit 0.36, the kit that also brought the built-in AMD GPU Services; older kits reported 0.
inline constexpr const char* kIntelReportedDeviceId = "56a0";
inline constexpr const char* kRadvDeviceId = "13fe";

// The device ID a start reports through DXGI, from the dxvk.conf text DXVK will read (empty when there is none): its
// dxgi.customDeviceId, else RADV's when radv_reports_id (a title runtime with the built-in AMD GPU Services: the two
// came in the same runtime kit). Nothing when it can't be known: NVIDIA's vendor ID (DXVK may pick a device ID with it),
// an older RADV, or the player's own DXVK_CONFIG_FILE in the Environment row, which names another file.
std::optional<std::string> ReportedGpuDeviceId(const EffectiveSettings& settings, const std::string& dxvk_config,
                                               bool radv_reports_id);

// One runtime log line's worth of the settings a launch runs with: whether the performance overlay is on (and its
// detail), then every row the player or the chosen preset set, as id=value ("chosen=-" when none). Text rows (Extra
// arguments, a program, environment variables) may hold anything the player typed, so only their id is named
// (id=set). A row that can't apply here says so: id=value(unavailable).
std::string SettingsLogSummary(const EffectiveSettings& settings);

// Writes what the next launch reads: <prospero_root>/profiles/<id>.profile (listed in
// profiles.lst) and <install_root>/dxvk.conf. An empty config removes Playden's dxvk.conf.
// A dxvk.conf Playden did not write (no Playden header) is never replaced or removed; the
// call fails with a reason instead. Call only while the game is not running.
bool ApplyGameSettings(const GameRecipe& recipe, const EffectiveSettings& settings, const ProfileTarget& target,
                       const std::string& prospero_root, std::string* reason);

// JSON data files: runtime/recipes/<id>.json and runtime/presets.json.
// The game a recipe is for: `game`, or by default the Steam game app_id names. Shipped and
// generated recipes are matched to a game by it, never by app_id alone.
GameId RecipeGame(const GameRecipe& recipe);
bool ParseGameRecipe(std::string_view json, GameRecipe* recipe, std::string* reason);
// Refuses a preset whose id starts with "my-": that prefix is the player's own presets' (my_presets.h).
bool ParseSettingsPresets(std::string_view json, std::vector<SettingsPreset>* presets, std::string* reason);
// Rows this build no longer has. Settings data written for an earlier build (presets, recipes, the player's presets)
// may still name them; they are dropped where read, so the file still loads.
bool RetiredSetting(std::string_view id);
// Whether a preset, built-in or the player's, may set id to value: a known setting that makes sense on any game.
// Never launch_option, architecture, start_check or free text other than button.*; the value must pass
// ValidateSettingValue. Graphics may be set (the OpenGL game preset); a community recipe's preset still leaves it out.
// A retired setting (RetiredSetting) is refused here: callers drop those first.
bool ValidatePresetSetting(std::string_view id, std::string_view value, std::string* reason);
bool ParseGameSettingsRecord(std::string_view json, GameSettingsRecord* record, std::string* reason);
// A Steam app ID as a steam_appid.txt or the "steam_app_id" setting holds it: canonical decimal
// 1..UINT32_MAX (no sign, no leading zero) once surrounding whitespace is trimmed; nothing otherwise.
std::optional<std::uint32_t> ParseSteamAppId(std::string_view text);
// The recipe as JSON that ParseGameRecipe reads back.
std::string SerializeGameRecipe(const GameRecipe& recipe);
// Whether a recipe's program, arguments and overrides are a generated recipe's, which BuildEffectiveSettings completes
// (the DXVK overrides that follow Graphics, Direct3D 12 arguments, Steam launch options that pick another graphics
// API): a generated recipe, or a settings-only community recipe filled from one.
bool UsesGeneratedLaunch(const GameRecipe& recipe);

// Games without a shipped recipe get one generated from Steam's Windows launch options.
// Its id is playden::GeneratedRecipeId(game); it starts the first launch entry with the game's own
// arguments, takes graphics and engine arguments from the game's files (game_probe.h) and
// locks nothing. With graphics "dxvk", BuildEffectiveSettings adds kDxvkOverrides.
// A Steam game's generated recipe id, "steam-<app id>-auto" (playden::GeneratedRecipeId).
std::string GeneratedRecipeId(std::uint32_t app_id);
// "steam-<app id>-auto", "gog-<product id>-auto", "epic-<catalog item id>-auto", "ea-<content id>-auto" or
// "local-<uuid>-auto"; the GOG, Epic, EA and Local ones name a valid game.
bool IsGeneratedRecipeId(std::string_view id);
// A generated recipe set up with older defaults for its engine (DefaultsRevision) takes the current ones from its
// program's files: arguments, graphics and what those imply. Its id, version and programs stay, and what the player
// changed is kept apart from the recipe, so it still wins. False when nothing changed, also when the program can't be
// read now (a drive not plugged in): the next Play tries again. A 32-bit recipe set up before Watcom programs got
// Translator takes only that default when its program is one or loads a Watcom library (WatcomProgram). A recipe whose
// first program is a Unity bootstrap beside the player (UnityGameProgram) starts the player instead, and one whose first program is a Source
// game's 32-bit program beside <stem>_win64.exe (SourceGameProgram) starts that one. One whose first program is Steam's
// and now only starts the game is made again, as a new setup makes it, when that finds the game's own program. An
// Unreal recipe set up before DefaultsRevision 1 is read again only when its program sat beside an "engine" folder that
// isn't Unreal's (TakenForUnrealBefore: Cyberpunk 2077, #1163); any other keeps what it was set up with and takes the
// revision. So is one with no engine ("unknown") set up before DefaultsRevision 1: only a Steam program that now only
// starts the game (a Qt web-view launcher: Fahrenheit Remastered, #1197) gives way to the game's own program. One with
// no engine set up before DefaultsRevision 5 takes Ren'Py's defaults when its program is now detected as Ren'Py (#960,
// #1232), MonoGame's when detected as MonoGame DesktopGL (Stardew Valley, #1224; Quaver, #1607), ScummVM's when it is
// scummvm.exe (#440), or XNA's when it is a .NET program beside FNA.dll (Amorous, #1564).
bool RefreshRecipeDefaults(const std::string& install_root, const KitCapabilities& kit, GameRecipe* recipe);
// A generated recipe for a game that is known not to work right with the defaults its files give takes the ones it needs.
// A new setup calls it, and so does each Play for a game set up before. What the player chose is kept apart from the
// recipe, so it still wins. Steam games only. False when nothing changed.
// - Steam features (Quantum Break, #1211): replaces only Offline emulation, never Online (Steam CEG).
// - Videos decoded to system memory (Drunken Goddess Reflux, #1560): an Unreal 5 game that draws with Direct3D 11.
bool ApplyGameDefaults(GameRecipe* recipe);
// Sets each launch entry's working folder to its spelling on disk under install_root. Windows ignores case, so Steam
// and recipes made on it may name System/ as "system" (Unreal Tournament, #844); the console's disk doesn't. A folder
// that isn't there is left as named. True when an entry changed.
bool MatchWorkingFoldersToDisk(const std::string& install_root, GameRecipe* recipe);
// A community recipe (docs/community-recipes.md): community-<store>-<key>-<slug>, or community-<store>-<key> as Export
// as recipe writes it before the author picks a slug (CommunityRecipeRefusals refuses that form). Only the shape is
// checked (^community-(steam|epic|gog|imported)-[a-z0-9]+(-[a-z0-9]+)*$, at most 128 bytes): an id is only compared
// with one made from a game (CommunityRecipeIdFor), never split to find its game. Like a generated one, it is not a
// shipped recipe, so it does not force the game's own Steam library.
bool IsCommunityRecipeId(std::string_view id);
// A slug: lowercase ASCII letters, digits and single hyphens, 1-32 characters, no hyphen first or last.
inline constexpr std::size_t kCommunitySlugMaxBytes = 32;
inline constexpr std::size_t kCommunityRecipeIdMaxBytes = 128;
// The installed-game record and the game's title hold a recipe id in 64 bytes (settings_publication_journal.cpp,
// prospero-win's pw_title_launch.h). Every Steam game's fits (community-steam-<10 digits>-<32-byte slug> is 59 bytes);
// a longer one is published as its alias (InstalledRecipeId).
inline constexpr std::size_t kInstalledRecipeIdMaxBytes = 64;
// The id a game's record and title hold for a recipe: the id itself when it fits in 64 bytes, else the alias
// community-h-<the first 24 lowercase hex of the SHA-256 of the full id>. Playden maps an alias back from its own
// records: the recipe's object (loaded by the record's revision) and the game's settings name the full id.
std::string InstalledRecipeId(std::string_view id);
// community-h-<24 lowercase hex>.
bool IsCommunityRecipeAlias(std::string_view id);
// What a record may name for a community recipe: an id of at most 64 bytes (IsCommunityRecipeId) or an alias.
bool IsInstalledCommunityRecipeId(std::string_view id);
bool IsValidCommunitySlug(std::string_view slug);
// "community-<store>-<key>-<slug>"; "community-<store>-<key>" for an empty slug (the export's form).
std::string CommunityRecipeIdFor(const GameRef& game, std::string_view slug);
// The slug of an id made for game (CommunityRecipeIdFor with a valid slug); nothing for anything else, the export's
// slugless form included.
std::optional<std::string> CommunityRecipeSlug(std::string_view id, const GameRef& game);
// What the player chose in Game settings that changes how the recipe is generated.
struct RecipeChoices {
  std::string program;      // game-relative .exe to start (entry kProgramEntryId, first); empty: Steam's
  // Game-relative .exe a publisher's pack starts instead of Steam's launcher (entry
  // kPublisherEntryId, after the player's program and before Steam's, so it is the default).
  std::string publisher_program;
  std::string publisher_program_arguments;  // that entry's own arguments (Ubisoft Connect's -upc_session_id)
  bool try_anyway = false;  // soft refusals (.NET, a shared section) do not skip a program
};
// The player's choices from a settings record.
RecipeChoices RecipeChoicesFrom(const GameSettingsRecord& record);

// Builds that recipe from Steam's launch options (default first). Entries whose executable is
// not a game-relative .exe are skipped. The architecture comes from the first usable entry's
// PE header under install_root; entries built for the other architecture are skipped, and so
// are programs the console cannot run (SteamStub, Direct3D 12 only, NW.js on an older kit, and
// .NET or a shared section unless the player chose "Try anyway"). An Unreal root program from Steam is
// replaced by its *-Shipping.exe. When none of the store's programs can start and none was refused or is missing (a
// batch file: Epic's wonderboy.cmd, #1442), the game's own program from its files starts instead (entry "game"). The player's program comes first and Steam's entries stay
// as suggestions. On failure, reason is a short sentence for the player and refusal_soft
// says whether "Try anyway" or another program could get past it.
// What a recipe saw, for logs: the first SteamStub program and why it was not unpacked, and when Steam's default
// program only starts the game (a launcher, a .NET launcher, an installer), why and which program starts instead.
struct GameRecipeDiagnostics {
  std::string steam_stub_program;
  std::string steam_stub_detail;
  std::string steam_default;                  // Steam's default program, when it only starts the game
  // installer, dotnet-launcher, name-<word> (launch, updater, ...), or cannot-start: none of the store's programs could
  std::string steam_default_skipped_because;
  std::string game_instead;                   // the game's own program put first; empty: none found, the default stays
};
// The program Play starts when Playden found it in the game's files because Steam's default only starts the game
// (GameRecipeDiagnostics). current is the entry Play starts (EffectiveSettings::launch); null means the recipe's first.
// Nullopt when Play starts one of Steam's options or the player's program.
std::optional<std::string> ProgramInsteadOfSteamDefault(const GameRecipe& recipe, const LaunchEntry* current);
bool GenerateGameRecipe(std::uint32_t app_id, const std::string& name, const std::vector<LaunchEntry>& launches,
                        const std::string& install_root, GameRecipe* recipe, std::string* reason,
                        const KitCapabilities& kit = {}, const RecipeChoices& choices = {},
                        bool* refusal_soft = nullptr, GameRecipeDiagnostics* diagnostics = nullptr);
// The same for any game: app_id is its runtime number (a Steam game's app ID), the id
// playden::GeneratedRecipeId(game).
bool GenerateGameRecipe(const GameId& game, std::uint32_t runtime_number, const std::string& name,
                        const std::vector<LaunchEntry>& launches, const std::string& install_root, GameRecipe* recipe,
                        std::string* reason, const KitCapabilities& kit = {}, const RecipeChoices& choices = {},
                        bool* refusal_soft = nullptr, GameRecipeDiagnostics* diagnostics = nullptr);

// One Windows program in a game folder, for the Program picker.
struct GameProgram {
  std::string path;          // relative to the install root, '/' separated, as spelled on disk
  std::string architecture;  // pe32 or pe64; empty: not a program the console can start
  std::string refusal;       // why the console cannot run it; empty when it may
  bool refusal_soft = false; // "Try anyway" can get past the refusal
  std::string detected;      // GameDefaults::summary
  bool steam_stub = false;   // SteamStub DRM wraps it
  bool steam_stub_supported = false;  // ...in a form Playden unpacks
  std::string steam_stub_detail;  // the SteamStub variant, or why it is not unpacked (runtime/steam_stub.h)
  bool console_program = false;   // a command-line program (GameProbe::console_program)
};
inline constexpr std::size_t kMaxGamePrograms = 32;
// The .exe files under install_root, up to six folders deep, without following symbolic links
// or entering redistributable folders; at most kMaxGamePrograms, shallowest first.
std::vector<GameProgram> ListGamePrograms(const std::string& install_root, const KitCapabilities& kit = {});
// Only the paths ListGamePrograms walks to (the same folders, order and links skipped), at most limit of them.
std::vector<std::string> ListGameExecutables(const std::string& install_root, std::size_t limit);
// "pe32" or "pe64" for a game-relative program under install_root (any case); empty when it
// is missing or not a Windows program.
std::string GameProgramArchitecture(const std::string& install_root, const std::string& relative);
// Why the console won't start this program (a sentence for the player), or empty when it may:
// a soft refusal (.NET, a shared section) counts only without "Try anyway".
std::string GameProgramRefusal(const std::string& install_root, const std::string& relative, const KitCapabilities& kit,
                               bool try_anyway);
std::string SerializeGameSettingsRecord(const GameSettingsRecord& record);

// Deletes the DXVK pipeline cache for the launch entry's executable (<install_root>/
// <exe stem>.dxvk-cache, next to where DXVK writes it from the working directory) and
// nothing else. Missing cache is success. Call only while the game is not running.
bool ClearShaderCache(const LaunchEntry& launch, const std::string& install_root, std::string* reason);

// The registry values the effective settings ask for: Windows version for the launch
// executable (AppDefaults, bound to `target.epic_launcher_executable` when Epic's launcher
// chain owns `profile.app.executable`) and text scale (Wine's LogPixels). Empty when the
// kit cannot edit the bottle.
std::vector<RegistryValue> RenderRegistryValues(const EffectiveSettings& settings, const ProfileTarget& target = {});

// vkd3d-proton's own variables (VKD3D_DEBUG, VKD3D_CONFIG, ...), which neither profile section takes. Environment
// variables accepts them and they reach the game through the bottle's HKEY_CURRENT_USER\Environment, which Wine adds
// to the environment of the program it starts.
bool IsBottleEnvironmentEntry(std::string_view name, std::string_view value);

// Whether an Environment variables value (NAME=value entries separated by ';') sets the variable name: the name
// before an entry's first '=', trimmed. A value that merely contains the name sets nothing.
bool EnvironmentSetsName(std::string_view entries, std::string_view name);

// Any other variable Environment variables takes: a name no profile section carries (none of the families above,
// and not WINE...), for the game's Windows programs, which see it through the same Environment key. Wine and the
// drivers don't. Windows' and Wine's own variables (PATH, TEMP, SystemRoot...) are refused: the bottle needs them.
// Names compare without case, as Windows does.
bool IsWindowsEnvironmentEntry(std::string_view name, std::string_view value);

// Where the bottle keeps the names of the Windows variables Playden wrote (';' separated), so a variable taken out of
// the row is removed on the next start even though its name is no fixed one.
inline constexpr char kBottleEnvironmentNamesKey[] = "Software\\Playden";
inline constexpr char kBottleEnvironmentNamesValue[] = "EnvironmentNames";

// The bottle's Environment values for those variables: each one Environment variables lists is set, every other one
// is removed, so a variable taken out of the row leaves the bottle as well. previous_names: the Windows variables
// written last time (kBottleEnvironmentNamesKey), removed unless the row still lists them; the list is rewritten.
std::vector<RegistryValue> RenderBottleEnvironment(const EffectiveSettings& settings,
                                                   const std::vector<std::string>& previous_names = {});

// The data of one value in a Wine registry file's text (key as the hive names it, Software\Playden; names in any
// case), in Wine's text form ("\"...\"" for a string, dword:00000001), or nothing when its key or the value isn't there
// or is written more than once.
std::optional<std::string> RegistryData(const std::string& text, const std::string& key, const std::string& name);

// The names kBottleEnvironmentNamesKey holds in a user.reg text; none when it isn't there.
std::vector<std::string> BottleEnvironmentNames(const std::string& user_reg);

// Writes RenderBottleEnvironment to the stopped bottle's user.reg, with the names the bottle recorded last time.
bool ApplyBottleEnvironment(const EffectiveSettings& settings, const std::string& prefix_dir, std::int64_t unix_time,
                            std::string* reason);

// Applies values to Wine's user.reg text, keeping every other line. Sections Playden adds
// carry the given Unix time. Returns false for text that is not a Wine registry file.
bool ApplyRegistryValues(std::string* user_reg, const std::vector<RegistryValue>& values, std::int64_t unix_time,
                         std::string* reason);

// Edits <prefix>/user.reg in place: copies it to user.reg.playden-backup first, then replaces
// it atomically. Call only while the bottle is stopped (no wineserver).
bool ApplyRegistrySettings(const EffectiveSettings& settings, const std::string& prefix_dir, std::int64_t unix_time,
                           std::string* reason);

// Applies values to one hive of the stopped bottle (user.reg or system.reg) the same way:
// backed up to <hive>.playden-backup first, replaced atomically, untouched when nothing changes.
bool ApplyBottleRegistryValues(const std::vector<RegistryValue>& values, const std::string& prefix_dir,
                               std::int64_t unix_time, const std::string& hive, std::string* reason);

// Merge the staged kit media values into a stopped bottle, and copy the kit's winegstreamer.dll into its system32
// and syswow64 when missing (Wine finds a builtin only through that file). Older kits without the file are unchanged.
bool ApplyMediaRegistry(const std::string& runtime_dir, const std::string& prefix_dir,
                        std::int64_t unix_time, std::string* reason);

// Puts the Direct3D 12 DLLs a game asked for in the stopped bottle's system32 and syswow64: vkd3d-proton's from
// <runtime_dir>/lib/vkd3d-proton when vkd3d_proton is set (the profile's overrides then load them as native), and
// otherwise the kit template's own copies back, but only where vkd3d-proton was put (a marker file next to the DLLs,
// or the current kit's bytes), so bottles that never used it are not touched. Every file is read before any is
// written, and files that already match are not rewritten. A bottle that does not exist yet is left for later.
bool ApplyD3D12Library(const std::string& runtime_dir, const std::string& template_dir, const std::string& prefix_dir,
                       bool vkd3d_proton, std::string* reason);

// Points the stopped bottle's Wine Mono (HKCU\Software\Wine\Mono RuntimePath) where the kit template's points: a
// bottle copied from an earlier kit names that kit's folder, which a renamed kit (or another Mono version) no longer
// has. Only a value that names a folder under /data/playden/kits changes; a bottle without the value (made before
// the kit had Mono), a template without it, or a bottle not made yet is left as it is. changed tells whether
// user.reg was written (with a user.reg.playden-backup, as ApplyBottleRegistryValues does).
bool PointBottleAtKitMono(const std::string& template_dir, const std::string& prefix_dir, std::int64_t unix_time,
                          bool* changed, std::string* reason);

// The Visual C++ runtime the kit's builtin DLLs are (msvcp140.dll, vcruntime140*.dll in system32 and syswow64).
inline constexpr std::uint32_t kVcRuntimeMajor = 14, kVcRuntimeMinor = 50, kVcRuntimeBuild = 35719, kVcRuntimeRevision = 0;
inline constexpr const char* kVcRuntimeVersion = "14.50.35719.0";
// Unreal's root launcher reads HKLM\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64 (Major, Minor, Bld,
// Rbld) and asks for the Visual C++ redistributable when it is older than the one the game was built with; the kit
// template says 14.42.34433.0 (Wine's wine.inf). This writes the builtin DLLs' version into the stopped bottle's
// system.reg, for x64 and x86 in both registry views, with a system.reg.playden-backup as ApplyBottleRegistryValues
// does. A key that already says this version or a later one is kept; a bottle not made yet is left for later.
// changed tells whether system.reg was written.
bool RaiseVcRuntimeVersion(const std::string& prefix_dir, std::int64_t unix_time, bool* changed, std::string* reason);

// The processor as Windows describes it under HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\<n>.
struct ProcessorDescription {
  std::uint32_t mhz = 0;   // ~MHz: the time-stamp counter's rate, which is what games time with it expect
  unsigned count = 0;      // one key per processor Wine reports
  std::string vendor;      // VendorIdentifier, e.g. AuthenticAMD
  std::string identifier;  // Identifier, e.g. AMD64 Family 23 Model 71 Stepping 0
  std::string name;        // ProcessorNameString
};

// wineboot writes the CentralProcessor keys at every Wine start, as volatile keys no bottle keeps, and kit bottles
// never run wineboot, so a game finds no ~MHz there. Death Stranding takes its timer rate from ~MHz * 1000000: with
// none, every time it measures is infinite and it never gets past its first frame. This writes the keys for
// processors 0 to count - 1 into the stopped bottle's system.reg, with a system.reg.playden-backup as
// ApplyBottleRegistryValues does. Values that already match are not rewritten; a bottle not made yet is left for
// later; a description without a rate or a count changes nothing. changed tells whether system.reg was written.
bool DescribeProcessors(const std::string& prefix_dir, const ProcessorDescription& processor, std::int64_t unix_time,
                        bool* changed, std::string* reason);

// The <InstallGuidString> of an Unreal Engine 3 (UDK) Binaries/InstallInfo.xml: exactly one,
// a 36-character 8-4-4-4-12 hex GUID once surrounding whitespace is trimmed.
bool ParseUe3InstallGuid(std::string_view install_info, std::string* guid);

// A UDK game (launch program in Binaries/Win32 or Binaries/Win64, InstallInfo.xml and
// UnSetup.exe in Binaries) asks for its EULA through UnSetup.exe on first start, and the PS5
// cannot start a second program. This marks the EULA accepted in the bottle's system.reg
// (HKLM Uninstall\UDK-<guid>, both registry views), backing the hive up first. Idempotent;
// the bottle must be stopped. found is false for other games, which are left alone.
struct Ue3EulaResult {
  bool found = false;
  bool ok = true;
  bool written = false;
  std::string guid;
  std::string message;  // on failure
};
Ue3EulaResult AcceptUe3Eula(const std::string& game_root, const std::vector<std::string>& programs,
                            const std::string& prefix_dir, std::int64_t unix_time);

// A Source game with an add-on installer (bin/engine.dll and bin/addoninstaller.exe: Left 4 Dead 2) checks at start
// that HKEY_CLASSES_ROOT\.vpk is "sourceaddonfile", and otherwise runs bin\addoninstaller.exe /register, which the PS5
// cannot start: the game then says "Unable to set VPK Association" at every start. This writes what /register writes
// (HKLM\Software\Classes\.vpk and sourceaddonfile, its icon and open command under install_dir, the game folder's
// Windows path) into the stopped bottle's system.reg, backing the hive up first. Idempotent; found is false for other
// games, which are left alone. The layout is looked for in the game folder, then in each launch program's folder
// (programs relative to the game folder, '/' or '\\'), and the paths name the folder where it was found.
struct SourceAddonResult {
  bool found = false;
  bool ok = true;
  bool written = false;
  std::string message;  // on failure
};
SourceAddonResult RegisterSourceAddonFiles(const std::string& game_root, const std::vector<std::string>& programs,
                                           const std::string& install_dir, const std::string& prefix_dir,
                                           std::int64_t unix_time);

// A prospero-win-profiles sidecar (sidecars/<id>.json, schema_version 1) as a preset for
// the game it describes: "Community · <name>", its newest console check as the hint, and
// only the settings this build knows and accepts. Returns false for other schema versions.
struct CommunityPreset {
  SettingsPreset preset;
  std::uint32_t steam_appid = 0;  // 0 when the sidecar names none
  std::string profile_id;
  std::string rating;             // newest check: works, playable or broken
  std::vector<std::string> requires_prospero_win;
};
bool ParseProfileSidecar(std::string_view json, CommunityPreset* community, std::string* reason);

// A game's effective settings in the community recipe format (docs/community-recipes.md):
// a Playden recipe that ParseGameRecipe reads, plus who tested it where.
// community.format_version: 1, a recipe with its program (launch_entries and executable), as Playden shares it; 2, a
// settings-only recipe, whose program and program-shaped fields come from Playden's own recipe for the copy
// (FillSettingsOnlyRecipe, runtime/recipe_choice.h). This build reads 1 to kNewestCommunityFormat; a file of another
// version is refused alone, so a release can carry recipes that only newer builds read.
inline constexpr int kCommunitySettingsOnlyFormat = 2;
inline constexpr int kNewestCommunityFormat = 2;

struct CommunityRecipe {
  // id community-<store>-<key>-<slug>; the effective program, arguments, overrides and settings. app_id and game are
  // not in the file: they name the installed game it is applied to (BindCommunityRecipe), 0 and none until then.
  // A settings-only recipe has no launch entries, architecture or program fields until it is filled.
  GameRecipe recipe;
  int format_version = 1;       // community.format_version
  GameRef game;                 // the game it is for ("game": {"store", "key", "name"})
  std::string game_name;        // that game's name as the sharer's store or folder showed it (IsGameName)
  // The store of the copy it was made with, when not game.store ("imported" for an imported copy shared under its
  // Steam app ID); empty otherwise.
  std::string made_on;
  // Identity: the program, relative to the install root; empty in a settings-only recipe, which is for its game alone.
  std::string executable;
  std::string title;            // what the chooser shows, 1-60 printable characters; empty in an export
  // The kit version it was tested with ("0.12", "0.12-dev.20261022.1"): information, not a requirement.
  std::string tested_kit;
  // The oldest kit version it needs, set by hand only when it does (a capability, a fix); the export never fills it.
  // Older files used it for what tested_kit is now and may hold a kit id there.
  std::string min_kit;
  std::string tested_firmware;  // PS5 system software, when known
  std::string tested_date;      // YYYY-MM-DD
  std::string status;           // works, playable, broken or untested
  std::string notes;
  std::string author;                     // who first shared it
  std::vector<std::string> contributors;  // people whose changes were merged into it since
  // Optional prospero-win-profiles profile used as the base; Playden's values apply on top.
  std::string base_repository;
  std::string base_path;
  std::string base_revision;
};
// The recipe the effective settings describe. Only values that differ from Playden's default
// and rows the runtime applies become defaults; rows the recipe locks stay locked unless the
// player changed them anyway.
// game, game_name and made_on name the game it is shared for (SharingGameRef); the id is the export's slugless form.
CommunityRecipe BuildCommunityRecipe(const GameRecipe& recipe, const EffectiveSettings& settings, const GameRef& game,
                                     std::string game_name, std::string made_on = {});
// A settings-only recipe (community.format_version 2) shared from a game whose base is the settings-only recipe `base`
// (as its file has it) and whose program the player didn't change. before: the effective settings of the base as it
// applies to this copy, without the player's changes; after: the game's. The base's defaults, plus every row whose
// value the player changed (not the program rows, which stay the base's), and graphics when it changed. Its program
// stays Playden's to fill in.
CommunityRecipe BuildSettingsOnlyRecipe(const CommunityRecipe& base, const EffectiveSettings& before,
                                        const EffectiveSettings& after, const GameRef& game, std::string game_name,
                                        std::string made_on = {});
// The rows that choose the program or how it starts, which a settings-only recipe takes from Playden's recipe: a
// player's change to one makes a share name its program.
bool IsProgramRow(std::string_view id);
// The player's own rows, which no community recipe carries and a share doesn't count as a change: Extra arguments,
// Known problems, Logging, the performance overlay, the Steam sign-in and invites (they hand over the player's
// Steam account), and Language and region (the player's language; System locale is the game's need). A recipe fixes
// the game.
bool IsPersonalSettingRow(std::string_view id);
std::string UsbHidSelection(std::string_view entries);
// Remove the local USB selector without affecting other environment variables.
std::string WithoutUsbHid(std::string_view entries);
// A community recipe as the recipe of one installed game: recipe.app_id its runtime number, recipe.game the game.
void BindCommunityRecipe(CommunityRecipe* community, const GameId& game, std::uint32_t runtime_number);
// A settings-only recipe (IsSettingsOnlyRecipe) is written without the fields Playden fills in, as format_version 2.
std::string SerializeCommunityRecipe(const CommunityRecipe& community);
// Reads a community recipe leniently: an export (no slug, no title, locks) and older files (a kit
// id in min_kit) read too. CommunityRecipeRefusals (runtime/community_rules.h) holds the strict
// rules the recipes repository and the console apply.
// newest_format is the newest community.format_version read; a smaller one reads as an older build does.
bool ParseCommunityRecipe(std::string_view json, CommunityRecipe* community, std::string* reason,
                          int newest_format = kNewestCommunityFormat);
// Whether a community recipe leaves its program to Playden (community.format_version 2).
inline bool IsSettingsOnlyRecipe(const CommunityRecipe& community) {
  return community.format_version == kCommunitySettingsOnlyFormat;
}

// Whether the kit's runtime has every newer profile feature the sidecar declares in
// requires.prospero_win: the kit capability names without "settings-" (profile-environment,
// input-tuning, audio-volume; see prospero-win-profiles SIDECARS.md), audio-microphone, and display-120hz, input-rumble,
// display-framegen and input-playstation, which need the game's own title on such a runtime: pass the kit as KitForTitleRuntime gives it
// for the game. Other entries (pull requests, versions) are not checked.
bool CommunityPresetSupported(const CommunityPreset& community, const KitCapabilities& kit);

// --- Integration contract (roadmap S4, integration Tasks 4-6 and 8) ---

// Capability names a runtime kit manifest may list for settings ("capabilities", sorted).
// The kit trust config should allow exactly these besides its own runtime names.
inline constexpr const char* kKitDxvkConfig = "settings-dxvk-config";        // DXVK reads dxvk.conf
// A kit that ships DXVK: DXVK reads dxvk.conf from the working directory, which prospero-win sets to the game's.
inline constexpr const char* kKitDxvk = "dxvk";
inline constexpr const char* kKitDxvkPresent = "settings-dxvk-present";      // VSync off honored
inline constexpr const char* kKitEnvironment = "settings-profile-environment";  // [environment]
inline constexpr const char* kKitInputTuning = "settings-input-tuning";      // rumble
inline constexpr const char* kKitAudioVolume = "settings-audio-volume";      // [audio] volume
// The title reads [audio] microphone = on|off: off lists no capture device for the game. Runtimes without it refuse the
// key.
inline constexpr const char* kKitAudioMicrophone = "audio-microphone";
// Runtime ability: Wine lists the console's microphone (the headset's, else the controller's) as the game's default
// capture device. Nothing in Playden depends on it.
inline constexpr const char* kKitAudioCapture = "audio-capture";
// Runtime ability (not a setting): games with a shared section, such as GameMaker's, can start.
inline constexpr const char* kKitSharedSections = "wine-shared-sections";
// Runtime ability: the kit carries one title shell for every game (an any-title variant), so
// Playden makes a new PS5 title per game instead of using a fixed set of titles.
inline constexpr const char* kKitTitleAnyId = "title-any-id";
// Runtime ability: the title shell reads /app0/runtime-root and loads the runtime kit's Wine, Mesa-Zink and OpenAL
// (win/) from the shared folder it names instead of its own copy (#1001). Playden then makes new titles without win/
// and keeps one folder per runtime content under /data/playden/runtimes.
inline constexpr const char* kKitTitleSharedRuntime = "title-shared-runtime";
// Runtime ability: launch admission accepts a game folder on a drive that records no file
// owners or permissions, such as an exFAT USB disk (publication metadata schema 3).
inline constexpr const char* kKitGameRootUnowned = "game-root-unowned";
// Runtime ability: launch admission accepts the bottle folders, the control folder, the lock, the receipt, the
// profiles, the input presets, user.reg and game-launch.json at any mode, as long as they are the app user's, have
// one link and are not links; the title makes its session folders 0777 (#868). Playden then keeps that title's
// bottle open (folders 0777) so the console owner can delete it over FTP.
inline constexpr const char* kKitPublicationOpenModes = "publication-open-modes";
// Runtime ability: OpenGL games draw through Mesa's WGL/Zink on Vulkan (prospero-win upstream #463-#465)
// instead of the PS5 OpenGL SDK, which had the 120 Hz output and the OpenGL worker thread.
inline constexpr const char* kKitOpenGLZink = "opengl-zink";
// Runtime ability: the kit carries Wine Mono (at mono/wine-mono-<version>) and its template bottle points
// Wine's mscoree at it, so .NET and mixed C++/CLI programs can start.
inline constexpr const char* kKitWineMono = "wine-mono";
// Runtime ability: the kit's runtime carries vkd3d-proton's d3d12.dll and d3d12core.dll at
// lib/vkd3d-proton/<arch>-windows, for games that draw with Direct3D 12 (with DXVK's dxgi).
inline constexpr const char* kKitVkd3dProton = "vkd3d-proton";
// Runtime ability: threads that start in ntoskrnl.exe or a driver skip DLL_THREAD_ATTACH and TLS callbacks, as Windows'
// system threads do, so a game's TLS callback can't stop its start in Xbox controller mode (NW.js).
inline constexpr const char* kKitDriverThreads = "wine-driver-threads";
inline constexpr const char* kKitGameRootUsbSearch = "game-root-usb-search";
// The kit's libvulkan.prx keeps 120 Hz output on a display with variable refresh, so Playden may declare a game's PS5
// title VRR-supported (param.json attribute3 0x40000). Older runtimes fall back to 60 Hz under VRR: they get no such title.
inline constexpr const char* kKitDisplayVrr = "display-vrr";
// The title takes [application] arguments of up to 4096 bytes and profiles of up to 16384; older ones 512 and 8192.
inline constexpr const char* kKitLaunchArguments4096 = "launch-arguments-4096";
// Wine gives a 32-bit program 4 GB of address space when [environment] sets WINE_LARGE_ADDRESS_AWARE = 1, as the
// large-address-aware flag would; older titles refuse the variable.
inline constexpr const char* kKitLargeAddressAware = "wine-large-address-aware";
inline constexpr const char* kKitNsiproxySwitch = "nsiproxy-switch";
// The title's Wine opts into kstuff-ng's syscall dispatch only when [debug] env sets PW_SYSCALL_DISPATCH=1 (prospero-win
// patch 1053). Older titles of kits 0.38 to 0.40 dispatch for every game, and older ones for none.
inline constexpr const char* kKitSyscallDispatch = "syscall-dispatch";
inline constexpr const char* kKitUsbHid = "usb-hid";
// The title takes WINE_PS5_PARK_FILES and WINE_PS5_CACHED_FILES in [environment]: the in-process server's open-file
// budgets. Older titles refuse them.
inline constexpr const char* kKitEnvironmentFileBudgets = "environment-file-budgets";
// The runtime honors [display] refresh = 60|120 on every graphics path (Wine reports the rate it asked for) and
// [display] frame_rate = 0|120|60|40|30, which the display paces. Runtimes without it refuse a profile with frame_rate.
inline constexpr const char* kKitDisplay120Hz = "display-120hz";
// The title reads [runtime] version: version 2 takes the driver's defaults (pixel shaders in wave32), a profile without
// it (version 1) keeps wave64. Runtimes without it refuse a profile with [runtime] version.
inline constexpr const char* kKitProfileVersion2 = "profile-version-2";
// The title scales the game's vibration, the DualSense's motors and its L2/R2 trigger vibration, by [input] rumble =
// 0-100 (0 turns it off). Runtimes without it refuse a profile with rumble.
inline constexpr const char* kKitInputRumble = "input-rumble";
// The title reads [display] framegen = off|2|3|4: the kit's libvulkan.prx shows that many pictures for each frame a
// Vulkan-presenting game (DXVK, Zink) draws, made by MihawkGen. Runtimes without it refuse a profile with framegen.
inline constexpr const char* kKitDisplayFramegen = "display-framegen";
// The title reads [display] fps_counter = true: the kit's libvulkan.prx draws the game's frame rate on each frame, for
// vkd3d-proton, which has no overlay of its own. Runtimes without it refuse a profile with fps_counter.
inline constexpr const char* kKitDisplayFpsCounter = "display-fps-counter";
// The title reads [display] hud = off|fps|frametimes|full: the kit's libvulkan.prx draws the performance overlay (frame
// rate; frame times and the lowest, average and highest frame rate; the game's size, CPU and memory) on every game that
// presents with Vulkan, in place of DXVK's and Mesa's. Runtimes without it refuse a profile with hud.
inline constexpr const char* kKitDisplayHud = "display-hud";
// The title reads [launcher]: the exec chain only for a game that asks for it, a second input for the first
// program, and the touchpad hold that swaps them. Runtimes without it refuse a profile with the section.
inline constexpr const char* kKitLauncherMode = "launcher-mode";
// [launcher] chain_hops = N: the runtime records only the first N programs in a row through the exec chain.
inline constexpr const char* kKitLauncherChainHops = "launcher-chain-hops";
// [launcher] after = N: the launcher is the program the exec chain runs after N others, so a starter in front of it
// (Epic's epic-launch.exe) starts on [input] and the launcher on the [launcher] lines.
inline constexpr const char* kKitLauncherAfter = "launcher-after";
// The title reads [launcher] chain = off: no exec chain, the game starts on [input], and holding the touchpad swaps to
// the [launcher] lines and back (Touchpad hold). Runtimes without it refuse a profile with the key.
inline constexpr const char* kKitTouchpadSwitch = "touchpad-switch";
// [launcher] takes map = 1 and a layout's lines: Touchpad hold can swap to a layout template (Touchpad hold layout).
inline constexpr const char* kKitLauncherMap = "launcher-map";
// The title takes [input] mode = playstation: the game's Wine finds the DualSense as a wired DualShock 4 on its HID
// bus, with the controller's own reports, and XInput reports no controller. Runtimes without it refuse the value.
inline constexpr const char* kKitInputPlaystation = "input-playstation";
// The title shows a PS5 notification a program in the game's bottle asks for, and while that program holds an invite
// open, L3 + R3 answers it without reaching the game or opening the in-game menu. Without it Game invites offers only
// Join at once and Off.
inline constexpr const char* kKitTitleNotify = "title-notify";
// The title reads [helper]: a second Windows program beside the game, in a local process on the same Wine server, and
// holds the game until that program is ready. The Steam host (Steam features = Online) runs this way. Runtimes without
// it refuse a profile with the section.
inline constexpr const char* kKitHelperProcess = "helper-process";
// The title reads [steam] install_dir and shows a Steam game to Wine in C:\Program Files (x86)\Steam\steamapps\common,
// where some games look for themselves before they use Steam (The Talos Principle). Runtimes without it refuse a
// profile with the section.
inline constexpr const char* kKitSteamLibraryPath = "steam-library-path";
// The title reads [runtime] system_locale and user_locale and sets the game's Windows system locale (its code page for
// programs that are not Unicode) and user locale (prospero-win Wine patch 1028). Runtimes without it refuse the keys.
inline constexpr const char* kKitWindowsLocale = "windows-locale";
// The runtime's Wine has a built-in amd_ags_x64.dll (prospero-win Wine patch 1042, from Proton): AMD GPU Services
// answered from Vulkan, as a recent AMD driver would. A game uses it in place of its own copy only when its DLL overrides
// put the built-in first (amd_ags_x64=b,n); with an older runtime that entry finds no built-in and loads the game's.
inline constexpr const char* kKitAmdAgs = "wine-amd-ags";
const std::vector<std::string>& SettingsKitCapabilityNames();

// Settings gates from a verified kit's capabilities. bottle_access: the adapter can edit the
// stopped bottle's user.reg (decision D2); it is not a kit property.
KitCapabilities KitCapabilitiesFromManifest(const std::vector<std::string>& capabilities, bool bottle_access);

// The installed kit's capabilities for one game's title. A prepared title keeps its own copy of the runtime until
// Update, so a capability that adds profile keys counts only when the title runs this kit's runtime
// (title_runtime_current: the title's owner markers name this kit, PackageInstaller::TitleCurrent). Otherwise such a
// capability (display_120hz, profile_version_2, input_rumble, helper_process, steam_library_path, windows_locale and
// the others in KitForTitleRuntime) is off, and its _needs_update says why, unless title_kit, the version of the kit
// the title was made with, already had it: a title on kit 0.35 keeps [helper] when kit 0.36 is installed.
KitCapabilities KitForTitleRuntime(KitCapabilities kit, bool title_runtime_current,
                                   std::optional<KitVersion> title_kit = std::nullopt);
// Whether any capability the kit has counts only for a title on its runtime: whether KitForTitleRuntime would turn
// something off for an older title. Reading the title's markers is worth it only then.
bool KitDependsOnTitleRuntime(const KitCapabilities& kit);

// Everything one game's settings put on disk for its next launch.
struct SettingsLaunchPlan {
  std::uint32_t app_id = 0;
  std::string recipe_id;
  std::string recipe_version;
  std::string profile_id;
  std::string profile_bytes;             // full prospero profile, checked for the kit's features
  std::uint64_t settings_revision = 0;   // GameSettingsRecord::revision it was built from
  std::string launch_entry_id;
  // Input preset files the profile references ([input] preset), as <name>.input and bytes.
  std::vector<std::pair<std::string, std::string>> input_presets;
  std::string dxvk_config;               // empty: no Playden dxvk.conf (an old one is removed)
  std::vector<RegistryValue> registry;   // empty unless the kit has bottle access
  LaunchEntry launch_entry;             // owned snapshot; recipe reloads cannot change the plan
};

struct SettingsLaunchInput {
  const GameRecipe* recipe = nullptr;
  const SettingsPreset* preset = nullptr;  // exact record preset; empty record accepts null or empty playden-default
  GameSettingsRecord record;
  KitCapabilities kit;
  ProfileTarget target;     // profile id and console path of the game files
  std::string runtime_dir;  // bundled settings data; input presets are read from <runtime_dir>/input
  std::map<std::string, std::string> layout_names;  // EffectiveSettings::layout_names, for the switch notice
};

// Builds the plan, or false with a reason (invalid override, missing input preset, a profile
// the kit's runtime would refuse). Pure apart from reading the input preset files.
bool BuildSettingsLaunchPlan(const SettingsLaunchInput& input, SettingsLaunchPlan* plan, std::string* reason);

// Writes the plan's game-folder and bottle files: dxvk.conf in the launch working folder
// (never replacing one Playden did not write) and the registry values in <prefix_dir>/user.reg
// (with a backup). If the registry edit fails, dxvk.conf is put back; should that rewrite itself
// fail, the folder keeps the new dxvk.conf and the call still returns false. The profile is not written here: the integration publishes profile_bytes
// through its journaled profile/descriptor publication. Call only while the title is stopped.
// Writes include file/directory durability barriers and preserve file modes. This helper
// is not a cross-directory transaction: the owner must journal apply/publication and
// block readiness on failure/interruption until reconciled. A failed config rollback
// returns a distinct reconciliation diagnostic; false does not promise unchanged files.
bool ApplySettingsFiles(const SettingsLaunchPlan& plan, const std::string& install_root, const std::string& prefix_dir,
                        std::int64_t unix_time, std::string* reason);

// A file in the settings folder (game-settings-private/, settings_storage.h; the name is from when it was owner-only):
// a regular file of any owner and mode, in a folder of the app user's at any mode (DirectoryPolicy::kOpenTree,
// #868: written 0666, and FTP tools running as root may rewrite or chmod it; #1427). A missing folder or file is
// kMissing; anything else that can't be read safely (a symlink, not a regular file, over 1 MiB, a read error) is
// kError, and why (if given) names the step that failed, its errno, the file's and folder's owner and mode, and
// Playden's uid.
enum class PrivateSettingsRead { kMissing, kPresent, kError };
PrivateSettingsRead ReadPrivateSettingsFile(const std::string& path, std::string* text, std::string* why = nullptr);
// Replaces it atomically (a synced temporary file renamed over it), mode 0666, owned by Playden again even when
// another owner's file was there.
bool WritePrivateSettingsFile(const std::string& path, const std::string& text);
// Renames it (of any owner) to aside_name in the same folder; never replaces a file already named so (false, EEXIST).
bool SetPrivateSettingsFileAside(const std::string& path, const std::string& aside_name);

// Per-game records in one small JSON file ({"version":1,"games":{"<key>":record}}), keyed by
// ToKey: a Steam game's app ID, "gog-<id>" for a GOG game, "local-<uuid>" for an imported game. A
// record under a key this build can't read is skipped. A missing file loads as no records. Saving
// replaces the file atomically.
bool LoadGameSettingsFile(const std::string& path, std::map<GameId, GameSettingsRecord>* records,
                          std::string* reason);
bool SaveGameSettingsFile(const std::string& path, const std::map<GameId, GameSettingsRecord>& records,
                          std::string* reason);
// Without online-steam, a game's Steam features = Online, its Steam sign-in and Game invites go back to the game's
// default, so Online has to be chosen again once the feature is back. True when the record changed.
bool DropOnlineSteamSettings(GameSettingsRecord* record);
// The same for every game in the file, saved only when one changed. *changed counts the games.
bool DropOnlineSteamSettingsFile(const std::string& path, std::size_t* changed, std::string* reason);
// Saves the file again when loading changed a record (GameSettingsRecord::changed_on_load), so the change and its
// revision are on disk before a title is published from them. *changed counts the games.
bool SaveUpgradedGameSettingsFile(const std::string& path, std::size_t* changed, std::string* reason);
// One-time import from the legacy approved state tree into an already-created
// private settings root. The owned legacy file must be 0600/0644; the private
// destination must be absent and is published as 0600. The source is preserved.
bool MigrateLegacyGameSettingsFile(const std::string& legacy_path,
                                   const std::string& private_path,
                                   std::string* reason);

// Loads <runtime_dir>/presets.json and the recipes listed in <runtime_dir>/recipes/recipes.lst.
// The console title cannot list folders, so recipes are found through the list file.
bool LoadSettingsData(const std::string& runtime_dir, std::vector<SettingsPreset>* presets,
                      std::vector<GameRecipe>* recipes, std::string* reason);

}  // namespace playden::runtime
