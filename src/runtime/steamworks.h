#pragma once

#include "runtime/game_settings.h"
#include "runtime/profile_save_folder.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/types.h>

namespace playden::runtime {

// Steamworks emulation for games without a Steam client on the console: the game's
// steam_api.dll / steam_api64.dll is replaced by gbe_fork's (shipped in <runtime_dir>/steamworks,
// built as runtime/steamworks/README.md says, pinned below), the original is kept as <dll>.orig, and
// steam_settings/ beside it tells the emulator who plays and what they own. Every call is
// idempotent and must run while the game is stopped. Links are never followed.
inline constexpr const char* kSteamApi32Sha256 = "6afb5b3768e2abb92a38c24c49f00fb1f4591022acfb3cc915cfe8ffd665e718";
inline constexpr const char* kSteamApi64Sha256 = "41a233a07e718bf94ef81fce84973ba53681f7e6103f4df04570f232ce108133";

// The online bridge that nightlies put in the game's DLL slot for Steam features = Online before the Steam host
// replaced it. It is never installed now: a DLL with its marker is Playden's and goes back to the game's own (the
// .orig), and the emulator copy it kept beside it goes too. Its last builds, 64-bit and 32-bit:
inline constexpr const char* kSteamOnlineBridge64Sha256 = "762b02bd0eb6ec742c6f2b8e46c8b8d817850424c7d7833fbe7b4a665bb47f71";
inline constexpr const char* kSteamOnlineBridge32Sha256 = "770d43c73909bdcb37ae3e2cdff7e3ac91dc58247ef1ffea19ac37270b07063c";
inline constexpr const char* kSteamOnlineBridgeMarker = "playden-online-bridge";  // text in every bridge build
inline constexpr const char* kSteamOnlineEmulator64Name = "steam_api64_gbe.dll";
inline constexpr const char* kSteamOnlineEmulator32Name = "steam_api_gbe.dll";

// Steam features = Offline emulation, game's library (kSteamClientFeature): the game keeps its own steam_api(64).dll and
// gbe_fork answers one level lower, as the Steam client library Valve's DLL loads. These are gbe_fork's
// steamclient_experimental builds of the emulator's commit plus one change, the blocked-WinHTTP redirect
// (runtime/steamworks/README.md), 32-bit and 64-bit. For games that check their own steam_api file (Mortal Kombat 11
// hashes it) or carry Valve's inside their program (Resident Evil 5, behind Enigma Protector), where the emulator can't
// take the DLL's place.
inline constexpr const char* kSteamClientFeature = "steamclient";
inline constexpr const char* kSteamClient32Sha256 = "e979e489100988f41f49369802256850aeaa4a05a5b0dfda938317945a254e08";
inline constexpr const char* kSteamClient64Sha256 = "b7a4e3c258c89b6d5effae097297598fa08a329b97ccdcfbe4804bb3be4bc757";
// Where they go in the game's bottle, with the steam_settings/ gbe_fork reads beside them in this mode. Never in the game's
// folder: a game that checks its files finds them as Steam installed them.
inline constexpr const char* kSteamClientWindowsFolder = "C:\\playden\\steamclient";
// Valve's DLL loads the client named in HKCU\Software\Valve\Steam\ActiveProcess only while that key's pid is a running
// process. Playden writes the values before the game starts, so it names the first process of the title's Wine, which
// is the game itself. Checked on the console with runtime kit 0.24 (Mortal Kombat 11 started from the PS5 Home screen,
// one program, no launcher): 0x20 on each of three starts; any other pid gives "steamclient.dll is NOT running".
inline constexpr std::uint32_t kSteamClientGamePid = 0x20;

// The emulator builds earlier Playden versions shipped (32-bit, 64-bit). A game they set up
// still has one as its DLL: it is Playden's, replaced like the current one and never kept as
// the game's original. Add the outgoing pins here whenever the two above change.
std::vector<std::string> RetiredSteamApiSha256();

// A minimal steam.dll for games from before Steamworks (built from tools/steam-legacy, no imports):
// every call says Steam runs and the game is owned.
inline constexpr const char* kLegacySteamSha256 = "f813075716892ab19ee9b0c06000c328bd5f15e713692384a30ddbcfc9065e57";

// Where the emulator keeps ISteamRemoteStorage files: <local_save_path>/<app id>/remote, which
// is where Playden's Cloud mapping looks (steam/backend/cloud_mapping.h kEmulatorUserData).
inline constexpr const char* kSteamworksSavePath = "C:\\Program Files (x86)\\Steam\\userdata\\0";

// What the download recorded beside the game (SteamworksFactsFile): installed depots and the
// DLC this account owns.
inline constexpr const char* kSteamworksFactsFile = ".playden-steam";  // "depots=1,2\ndlc=3\nnodlc=4\napps=215\napps_account=7656…\n"

// The Source SDK Base apps (2006, 2007, 2013 Singleplayer, 2013 Multiplayer). A Source engine game can ask Steam
// whether the account owns one before it starts, and stop with "A Source engine game is required to run mods"
// when it doesn't (Black Mesa asks for 215). Each one the account's licenses grant is passed to the emulator as
// owned.
inline constexpr std::uint32_t kSourceSdkBaseApps[] = {215, 218, 243730, 243750};

struct SteamworksIdentity {
  std::uint32_t app_id = 0;
  std::string account_name;  // empty: "Playden"
  std::uint64_t steam_id = 0;
  std::string language = "english";
  std::vector<std::uint32_t> owned_dlc;
  std::vector<std::uint32_t> excluded_dlc;  // turned off at install: never added to owned_dlc
  std::vector<std::uint32_t> depots;  // empty: no depots.txt
  // Other apps the account owns that the game may ask Steam about (kSourceSdkBaseApps), as
  // steam_settings/owned_app_ids.txt (empty: none). The emulator reports them as owned, outside the DLC list.
  std::vector<std::uint32_t> owned_apps;
  std::uint64_t owned_apps_account = 0;  // the Steam account whose licenses gave owned_apps (0: unknown)
  // A steam_appid.txt beside a DLL that has none (Steam games). Off for a game whose app ID came from its
  // own steam_appid.txt or Game settings: the emulator reads steam_settings/steam_appid.txt, and a file
  // Playden left in the game's folder would later pass for the game's own.
  bool write_game_appid_file = true;
  // Relative paths that get a copy of the game's own DLL (the .orig) while the emulator stays where the game loads it
  // from, for a game that hashes the file it finds at one of these paths (GameRecipe::steam_api_copies).
  std::vector<std::string> steam_api_copies;
  // The game's Steam Input action sets (SteamInputActionSets), as steam_settings/controller/<name>.txt. With them the
  // emulator answers Steam Input with the controller it reads through XInput; with none it reports no controller.
  std::vector<std::pair<std::string, std::string>> steam_input_sets;  // action set name, file text
  // While the game reads those actions, the emulator tells the game's own XInput that nothing is pressed, as Steam keeps
  // the controller away from it: a game that reads both would get every press twice (#1582). Off for a layout that needs
  // the game's own XInput too (SteamInputGivesXboxInput) or that lost something on the way.
  bool hide_xinput = false;
  // Game settings › Steam network = Online (Offline emulation only): Steam is online and the emulator's own networking
  // (lobbies, P2P, server announcements between emulators on the same network) is on. Off: Steam is offline, no
  // networking.
  bool network = true;
  // The game's Steam Cloud save folders inside the Windows user folder (ProfileSaveFolders), relative to it with '/'
  // separators: Playden makes the missing ones in the bottle before the game starts, as Steam does on Windows.
  std::vector<std::string> save_folders;
  // An imported folder (Store::kLocal): a Steam emulator build Playden knows (gbe_fork's own release-2026_09_27 build is
  // one of its retired pins) with no .orig beside it is how the player's copy ships, not a swap of Playden's. It stays
  // as it is, and only steam_settings/ is written beside it (#1433). Not the online bridge, which only Playden put there. A Steam, GOG or Epic download can be verified
  // instead, so there it is refused as before.
  bool imported = false;
};

struct SteamworksResult {
  bool ok = false;
  std::string message;               // on failure: a sentence for the player
  std::vector<std::string> changed;  // DLL paths (relative) replaced or restored by this call
  std::vector<std::string> found;    // every steam_api DLL found (relative), without steam_api_copies
  std::vector<std::string> skipped;  // steam_api_copies with no folder to go in or no single original to copy
  std::vector<std::string> shipped;  // imported only: emulator builds with no .orig, left as the folder shipped them
  // EmulateSteamworks: the emulator answers the game from at least one library (its settings are beside it). False
  // for a game with no Steam library, or only one of another architecture than its name says.
  bool answers = false;
};

// steam_api.dll / steam_api64.dll below install_root (any case, at most 10 folders deep, no
// links, folders starting with a dot included but none of Playden's own ".playden*", any case),
// relative with '/' separators, sorted.
std::vector<std::string> FindSteamApi(const std::string& install_root);

// Whether an imported folder ships an earlier gbe_fork build that EmulateSteamworks leaves in place (SteamworksResult::
// shipped). It can't move the mouse with a stick, and would give the game a stick's position instead.
bool ShipsEarlierEmulator(const std::string& install_root, const std::vector<std::string>& steam_api_copies,
                          const std::vector<std::string>& retired = RetiredSteamApiSha256());

// Swaps every found DLL for the emulator and writes its steam_settings/. A DLL that already is
// the emulator, or an earlier build of it (retired), needs its .orig, which must be the game's
// own; a DLL that is neither (a newer original from an update) becomes the new .orig. No
// steam_api DLL: ok with nothing found. Then each of identity.steam_api_copies gets the .orig of the one found DLL with
// its file name; these paths are not swapped.
SteamworksResult EmulateSteamworks(const std::string& install_root, const std::string& emulator_dir,
                                   const SteamworksIdentity& identity,
                                   const std::vector<std::string>& retired = RetiredSteamApiSha256());

// Offline emulation, game's library: puts gbe_fork's steamclient.dll and steamclient64.dll (<emulator_dir>, pinned above)
// in the bottle at prefix (drive_c/playden/steamclient, kSteamClientWindowsFolder) with the steam_settings/ that
// EmulateSteamworks writes for identity. A DLL already in place is not written again. The game's own files are not
// touched: put its steam_api back with RestoreSteamworks first. found lists the two DLLs, changed those written.
SteamworksResult ProvideSteamClient(const std::string& prefix, const std::string& emulator_dir,
                                    const SteamworksIdentity& identity);

// The user.reg values that make Valve's steam_api find the client ProvideSteamClient put in the bottle, as a running
// Steam writes them: SteamPath, and ActiveProcess's pid (kSteamClientGamePid), SteamClientDll, SteamClientDll64,
// ActiveUser (steam_id's account number) and Universe.
std::vector<RegistryValue> SteamClientRegistryValues(std::uint64_t steam_id);

// What takes them away again in any other mode: the values SteamClientRegistryValues writes, for each key whose client or
// Steam path still names Playden's folder in user_reg (Wine's text). A value the Steam host or a real Steam wrote there
// since is left alone. Empty when nothing names the folder.
std::vector<RegistryValue> SteamClientRegistryRemoval(const std::string& user_reg);
// The same for the bottle at prefix: nothing for a bottle with no user.reg yet, nullopt when its user.reg can't be read
// (a link, or larger than Playden reads).
std::optional<std::vector<RegistryValue>> SteamClientRegistryRemovalIn(const std::string& prefix);

// A game the emulator gives a Steam Input controller (SteamworksIdentity::steam_input_sets) gets every press through its
// actions; one that also reads the controller itself through SDL (Slay the Spire 2, Godot 4.5) would get it twice
// (#1523). Steam keeps the controller it remaps away from such a game; Playden can't hook the game's input, so it puts
// the controller on SDL's own list of devices to skip (this variable, read when SDL scans), through the bottle's
// Environment key: the title's controller in xinput mode is an Xbox 360 controller (prospero-win patches 0951 and
// 0470). The emulator reads it through XInput, which the variable doesn't touch; for a game that reads XInput itself the
// emulator does the hiding (SteamworksIdentity::hide_xinput). The DualShock 4 of mode = playstation stays: the emulator finds no controller
// there, so the game's own reading is its only one.
inline constexpr char kSteamInputHiddenPadsName[] = "SDL_GAMECONTROLLER_IGNORE_DEVICES";
inline constexpr char kSteamInputHiddenPads[] = "0x045e/0x028e";
// The Environment value in user_reg (Wine's text): set while the emulator reports a Steam Input controller, unless the
// game's Environment variables set the variable themselves (player_sets: the profile's value is the player's); else
// removed when it is still Playden's. Empty when nothing needs changing.
std::vector<RegistryValue> SteamInputPadRegistryValues(bool steam_input_controller, bool player_sets,
                                                       const std::string& user_reg);
// The same for the bottle at prefix, whose user.reg is there: nullopt when it can't be read.
std::optional<std::vector<RegistryValue>> SteamInputPadRegistryValuesIn(bool steam_input_controller, bool player_sets,
                                                                        const std::string& prefix);

// The Steam host's mode for a game from another store: its folder stays as it shipped (no steam_appid.txt of Playden's,
// which would later pass for the game's own), so Valve's library learns the app ID as from Steam itself, from these
// variables, through the bottle's Environment key (#1625). Without one it asks Steam to start the game again, and then
// connects as app 0 and is refused. kSteamAppIdOwnerName holds the ID Playden wrote, which tells its values from a
// player's own.
inline constexpr char kSteamAppIdName[] = "SteamAppId";
inline constexpr char kSteamGameIdName[] = "SteamGameId";
inline constexpr char kSteamAppIdOwnerName[] = "PLAYDEN_STEAM_APP_ID";
// The Environment values in user_reg (Wine's text) that give the game app_id; 0 takes Playden's away, and so does either
// variable being the player's: player_sets_* (the game's Environment variables name it), or a value that is not
// Playden's. A player's own is never touched. Empty when nothing needs changing.
std::vector<RegistryValue> SteamAppIdRegistryValues(std::uint32_t app_id, bool player_sets_app, bool player_sets_game,
                                                    const std::string& user_reg);
// The same for the bottle at prefix, whose user.reg is there: nullopt when it can't be read.
std::optional<std::vector<RegistryValue>> SteamAppIdRegistryValuesIn(std::uint32_t app_id, bool player_sets_app,
                                                                     bool player_sets_game, const std::string& prefix);

// The Steam host's mode (runtime/steam_host.h): the game keeps its own Steam library, which asks the running client
// about the app in steam_appid.txt; without that file it would ask Steam to start the game again and quit. The library
// reads it from the game's working folder, which need not be its own (an Unreal game's library is elsewhere). Writes one
// with app_id beside each library in found (relative paths, as SteamworksResult lists them) and in each of
// start_folders (relative folders, "" for the game folder) that has none; never through a link, an absolute path or
// "..". False when one could not be written.
bool WriteSteamAppIdBeside(const std::string& install_root, const std::vector<std::string>& found,
                           const std::vector<std::string>& start_folders, std::uint32_t app_id);

// Puts each .orig back over a swapped DLL (the emulator, a retired build or the retired online bridge, whose emulator copy
// goes too); .orig and steam_settings/ stay. A file at one of steam_api_copies that holds a kept .orig is removed.
// imported: one of those with no .orig at all is the folder's own and stays (SteamworksIdentity::imported, shipped).
SteamworksResult RestoreSteamworks(const std::string& install_root,
                                   const std::vector<std::string>& retired = RetiredSteamApiSha256(),
                                   const std::vector<std::string>& steam_api_copies = {}, bool imported = false);

// Games from before Steamworks (GUN) load steam.dll from beside their program and quit with "Failed
// to find Steam." without it. For a game with no steam_api DLL, puts the minimal steam.dll
// (<emulator_dir>/steam.dll, pinned above) next to each 32-bit program (relative, '/' separators)
// whose folder has no steam.dll of its own. A game that doesn't load it is unaffected.
SteamworksResult ProvideLegacySteam(const std::string& install_root, const std::string& emulator_dir,
                                    const std::vector<std::string>& programs);

// Removes a steam.dll Playden put there (same bytes as the minimal one) from each program's folder.
SteamworksResult RemoveLegacySteam(const std::string& install_root, const std::vector<std::string>& programs);

// Interface versions a steam_api DLL asks for, as gbe_fork's generate_interfaces finds them.
std::vector<std::string> SteamInterfaces(std::string_view dll_bytes);
// The controller the emulator reports to a game whose Steam Input it answers ([app::controller] type): PS5 for a game
// whose interfaces (SteamInterfaces) include SteamInput002 or later, PS4 for an older one, as Steam does with a DualSense.
const char* SteamInputControllerType(const std::vector<std::string>& interfaces);

// The facts file the download writes, and its reader (missing or unreadable: false). `language`
// is the content language the depots were installed for; English, and files written before
// Playden could choose one, leave the line out. `excluded_dlc`: DLC the player turned off at install, which each
// prepare leaves out when it adds the account's owned DLC. `owned_apps` and `owned_apps_account`: SteamworksIdentity's,
// kept so a start before the next license read (or offline) still has them, for that account only. `save_folders`: one
// "save=" line each; a folder IsProfileSaveFolder refuses is left out, on writing and on reading (the rest of the file
// still reads), and so is any past kMaxProfileSaveFolders. Older Playden versions skip the lines.
std::string SerializeSteamworksFacts(const std::vector<std::uint32_t>& depots, const std::vector<std::uint32_t>& owned_dlc,
                                     const std::string& language = {}, const std::vector<std::uint32_t>& excluded_dlc = {},
                                     const std::vector<std::uint32_t>& owned_apps = {},
                                     std::uint64_t owned_apps_account = 0,
                                     const std::vector<std::string>& save_folders = {});
bool WriteSteamworksFacts(const std::string& install_root, const std::vector<std::uint32_t>& depots,
                          const std::vector<std::uint32_t>& owned_dlc, const std::string& language = {},
                          const std::vector<std::uint32_t>& excluded_dlc = {},
                          const std::vector<std::uint32_t>& owned_apps = {},
                          std::uint64_t owned_apps_account = 0,
                          const std::vector<std::string>& save_folders = {});
bool ReadSteamworksFacts(const std::string& install_root, SteamworksIdentity* identity);

// The account's CD key for a game Steam sells with one (appinfo legacykeyregistrationmethod and
// legacykeyregistrylocation), which the download asked Steam for: Steam's client hands it to the game's install script,
// which writes it where the game reads it (DOOM 3's base\doomkey). Kept beside the game, owner-only (0600), and never
// logged. "v1", then method=, location= and key= lines; each value is printable ASCII.
inline constexpr const char* kLegacyKeyFile = ".playden-legacy-key";
inline constexpr std::size_t kMaxLegacyKeyField = 512;
struct LegacyKey {
  std::string method;    // "registry" (or Steam's "disk")
  std::string location;  // registry: the value's path, HKEY_CURRENT_USER\...\SteamKey
  std::string key;
};
bool WriteLegacyKey(const std::string& install_root, const LegacyKey& key);
// None when the file is missing, unreadable or not this format, or a field is empty.
std::optional<LegacyKey> ReadLegacyKey(const std::string& install_root);

// The files a finished install's depots hold (steam/backend/depot_installer.h DepotInstaller::kFileTree): "v1", then
// "<sha1 hex>\t<size>\t<path>" a line each, path as installed.
inline constexpr const char* kDepotFileTree = ".playden-tree";
// Whether relative ('/' separators) under install_root is a regular file with the size and SHA-1 the install's file
// tree lists for it, as a download or an update leaves it. False without a tree, or when the tree doesn't list it.
bool SameAsDepotFile(const std::string& install_root, const std::string& relative);

// Writes bytes to path in place of what is there, through a temporary file in the same folder (".playden-<name>.tmp"),
// synced, given mode and then renamed; never through a link. The folder must exist.
bool WriteFileAtomically(const std::filesystem::path& path, std::string_view bytes, mode_t mode);

}  // namespace playden::runtime
