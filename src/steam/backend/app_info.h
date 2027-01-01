#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playden::steam {

// One branch's manifest of a depot. An encrypted one (encryptedmanifests) needs the branch password
// to read its ID, so it is not usable.
struct BranchManifest {
  std::uint64_t gid = 0;
  std::uint64_t size = 0;
  std::uint64_t download = 0;
  bool encrypted = false;
};

struct DepotInfo {
  std::uint32_t id = 0;
  std::string name;
  std::string os_list;  // "windows", "macos,linux", "" = all
  std::string os_arch;
  std::string language;  // "" = all languages
  std::string realm;     // "steamglobal", "steamchina"; "" = global
  // sharedinstall "1": Steam installs the depot once, in the folder of the app it comes from (the Steamworks
  // redistributables). "2", with depotfromapp, is the other app's content installed in this app's own folder.
  bool shared_install = false;
  std::string shared_install_value;  // sharedinstall as appinfo writes it; empty when absent
  std::optional<std::uint32_t> depot_from_app;
  bool low_violence = false;  // config/lowviolence: the build for low-violence regions
  bool is_dlc = false;
  std::optional<std::uint32_t> dlc_app_id;
  // config/optionaldlc: the DLC this depot belongs to doesn't download by itself (tools, language packs).
  bool optional_dlc = false;
  // The public branch's manifest; in SelectDepots' result, the selected branch's.
  std::optional<std::uint64_t> manifest_gid;
  std::uint64_t size = 0;
  std::uint64_t download_size = 0;
  std::uint32_t source_app = 0;  // the app whose appinfo lists the depot
  // Whose content it is: the base app, the depot's dlcappid, or the DLC app that lists it.
  std::uint32_t owner_app = 0;
  // Every other branch's manifest (not "public": the fields above), by branch name as appinfo writes it.
  std::map<std::string, BranchManifest> branches;
};

struct AppLaunch {
  std::string id;
  std::string executable;
  std::string arguments;
  std::string working_directory;
  std::string os_list;
  std::string os_arch;
  std::string type;
  std::optional<std::uint32_t> required_dlc;
  std::optional<std::string> beta_key;
  std::optional<std::string> description;
};

// Steam Cloud ("ufs") save roots. Steam writes them as %Token% in appinfo and in Cloud file names.
enum class SavePathRoot {
  kNone, kGameInstall, kSteamUserData, kWinMyDocuments, kWinAppDataLocal, kWinAppDataLocalLow,
  kWinAppDataRoaming, kWinSavedGames, kWinProgramData, kRoot,
  kLinuxHome, kLinuxXdgDataHome, kLinuxXdgConfigHome, kMacHome, kMacAppSupport,
};
// Accepts the token with or without '%', case-insensitively, including Steam's aliases.
SavePathRoot ParseSavePathRoot(std::string_view token);
// The canonical token name without '%' ("WinMyDocuments"); empty for kNone.
const char* SavePathRootName(SavePathRoot root);
bool IsWindowsSavePathRoot(SavePathRoot root);

// One Windows save location, with any root override applied. Cloud file names are built from the
// root and path as Steam declared them (upload_root, upload_path), before overrides.
struct SaveFilePattern {
  SavePathRoot root = SavePathRoot::kNone;
  std::string path;     // forward slashes
  std::string pattern;  // file name glob
  int recursive = 0;
  SavePathRoot upload_root = SavePathRoot::kNone;
  std::string upload_path;
};

struct CloudSaveInfo {
  bool declared = false;  // the app has a ufs section
  std::uint64_t quota = 0;
  std::uint64_t max_num_files = 0;
  std::vector<SaveFilePattern> patterns;
};

// A branch (version) of the game, from depots/branches.
struct AppBranch {
  std::string name;
  std::uint64_t build_id = 0;
  std::string description;
  std::int64_t time_updated = 0;  // unix seconds; 0 = unknown
  bool pwd_required = false;
};

struct AppInfo {
  std::uint32_t app_id = 0;
  std::string name;
  std::string type;
  std::string install_dir;
  std::vector<DepotInfo> depots;  // Steam listing order (depot mounting order)
  std::vector<AppBranch> branches;
  std::vector<std::uint32_t> dlc_app_ids;  // extended/listofdlc, which Steam cuts at 64 entries
  // A DLC's game: extended/dlcforappid, else a DLC's common/parent. 0 for anything else.
  std::uint32_t dlc_for_app_id = 0;
  // A demo's game: common/parent when the type is demo. 0 for anything else.
  std::uint32_t demo_of_app_id = 0;
  // A soundtrack's game: common/parent when the type is music. 0 for anything else.
  std::uint32_t soundtrack_of_app_id = 0;
  bool free_app = false;  // extended/isfreeapp: anyone who owns the game can claim this DLC for free
  std::vector<AppLaunch> launches;  // sorted by id
  std::string controller_support;
  std::string icon;  // common/icon: the hash of the library icon, as GetOwnedGames img_icon_url
  CloudSaveInfo cloud;
  // extended/installscript: the Windows install script the app names, a path in its install folder (any slashes, as
  // written). Older apps name their script only here; newer ones flag it in their depot manifest instead.
  std::string install_script;
  // extended/legacykeyregistrationmethod and legacykeyregistrylocation: an app Steam sells with a CD key, and where
  // Steam's client puts the account's key before the install script runs ("registry" and a registry value's path,
  // HKEY_CURRENT_USER\Software\Valve\TestApp9050\SteamKey for DOOM 3). Empty for every other app.
  std::string legacy_key_method;
  std::string legacy_key_location;
};

// Parses a PICS app buffer (text VDF with optional trailing NULs) whose root is "appinfo".
std::optional<AppInfo> ParseAppInfo(std::uint32_t app_id, std::string_view buffer);

// An app can take content from another app: its appinfo lists the depot with depotfromapp and no manifest on any branch,
// and the other app's appinfo holds the manifest (sharedinstall 2: a demo and its game, DOOM 3: Resurrection of Evil
// and DOOM 3, a single-player and a multiplayer app with one install folder). Trims `source`'s appinfo to those depots,
// for SelectDepots' dlc_apps, which installs the listing that has a manifest. The rest of the other app stays out, even
// for an account that owns it.
void KeepBorrowedDepots(const AppInfo& borrower, AppInfo* source);

// The apps that hold the manifests of the depots `app` borrows, in listing order: the depotfromapp of each depot
// with no manifest on any branch, except shared installs (they go in the other app's folder) and the app's own DLC
// (read whole as DLC).
std::vector<std::uint32_t> BorrowedDepotSources(const AppInfo& app);
// The appinfo SelectDepots reads beside the app's: its DLC (listofdlc), then BorrowedDepotSources.
std::vector<std::uint32_t> RelatedApps(const AppInfo& app);
// Readies the appinfo of one of RelatedApps for SelectDepots' dlc_apps: an app depots are borrowed from is trimmed
// to them; a DLC stays whole.
void PrepareRelatedApp(const AppInfo& app, AppInfo* related);


// Steam `oslist`: empty means every platform; otherwise a comma list that must name windows.
bool OsListMatchesWindows(std::string_view os_list);
// Steam `realm`: empty means the global realm; otherwise a comma list that must name steamglobal. A depot of
// another realm (steamchina) is that region's build of the same files.
bool RealmIsGlobal(std::string_view realm);

// What an install asks for: the content language as Steam names it ("german"; empty: English)
// and the branch whose manifests are installed. `excluded_dlc`: DLC the player turned off, whose depots stay out.
struct DepotSelection {
  std::string language;
  std::string branch = "public";
  std::set<std::uint32_t> excluded_dlc;
};

struct SelectionResult {
  // A depot left out, and why: os, realm, shared, lowviolence, licence, dlc, dlc-off, branch, language, arch or
  // duplicate.
  struct Rejected {
    std::uint32_t id = 0;
    std::uint32_t source_app = 0;
    std::string reason;
  };
  std::vector<DepotInfo> depots;  // base listing order, then DLC apps in listofdlc order
  std::vector<Rejected> rejected;
  std::string effective_language;      // the language the game installs in
  std::vector<std::string> languages;  // the ones its base depots carry, listing order; empty when none is localised
  std::string reason;                  // short and user-facing, when selection fails
};

// Windows depot selection over the game's depots and those its DLC apps list (`dlc_apps`, the
// appinfo of DLC from the game's listofdlc, and the apps it borrows depots from). Each depot passes, in order: os,
// realm, shared install, low violence (a borrowed depot), licence (an owned depot or depotfromapp; every depot when the
// licenses are unknown), DLC ownership, the player's excluded DLC, and a manifest on the branch. A depot listed twice is kept once, from a listing
// with a manifest on the branch; two different manifests for one depot fail the selection.
//
// Then per owner (the game, or one DLC): the content language, then a usable 64-bit Windows
// depot excludes that owner's 32-bit alternates but not architecture-neutral content. A depot
// with no language belongs to every language. The game's language is resolved from its own
// remaining depots: the requested one when they carry it, else English, else the first one
// listed. Depots with no language count as English when some depot is localised, so a game with
// neutral content and a Russian voice depot installs neutral only for French; a game whose depots
// are all neutral installs in the requested language. Each DLC resolves from the requested
// language the same way, and a DLC with a single remaining depot keeps it.
//
// Returns false with `result->reason` when nothing is eligible or available, or when nothing selected is
// the game's own content (only DLC): `result->depots` then still holds that selection.
bool SelectDepots(const AppInfo& app, const std::vector<AppInfo>& dlc_apps, const std::set<std::uint32_t>& owned_apps,
                  const std::optional<std::set<std::uint32_t>>& owned_depots, const DepotSelection& selection,
                  SelectionResult* result);

// For install.log: each depot `app` lists from another app, what became of it in `result` (SelectDepots over
// `related`, on `branch`). `outcome` is "selected" or "rejected"; `detail` names the depot, its source app, its
// sharedinstall, where its manifest was found, whether the licenses list it, and why it was rejected.
struct BorrowedDepotReport {
  std::uint32_t depot = 0;
  std::string outcome;
  std::string detail;
};
std::vector<BorrowedDepotReport> DescribeBorrowedDepots(const AppInfo& app, const std::vector<AppInfo>& related,
                                                        const SelectionResult& result,
                                                        const std::optional<std::set<std::uint32_t>>& owned_depots,
                                                        const std::string& branch);

// What an install in one content language selects on a branch, in bytes.
struct LanguageBytes {
  std::string language;  // as Steam names it ("german")
  std::uint64_t install_bytes = 0;
  std::uint64_t download_bytes = 0;
};

// A version an install can choose: a branch with no password whose manifests give the game ≥ 1 depot
// of its own. Sizes are what an install of it selects, as the details estimate them.
struct BranchOffer {
  std::string name;  // as appinfo writes it; "public" for the default
  std::string description;
  std::int64_t time_updated = 0;
  std::uint64_t build_id = 0;
  std::uint64_t install_bytes = 0;
  std::uint64_t download_bytes = 0;
  // The same for each language the branch's own depots carry (empty when none is localised).
  std::vector<LanguageBytes> languages;
};

// The public branch first (always: it is what an install without a choice gets), then every other
// usable branch, the most recently updated first.
std::vector<BranchOffer> OfferedBranches(const AppInfo& app, const std::vector<AppInfo>& dlc_apps,
                                         const std::set<std::uint32_t>& owned_apps,
                                         const std::optional<std::set<std::uint32_t>>& owned_depots,
                                         const std::string& language);

// A DLC with files an install can leave out, for the install sheet's DLC list.
struct DlcOffer {
  std::uint32_t app_id = 0;
  std::string name;  // without the game's name in front; empty when Steam doesn't describe the DLC
  std::uint64_t install_bytes = 0;
  std::uint64_t download_bytes = 0;
  bool free = false;  // not owned yet: an install claims it, unless it is turned off
  bool optional = false;  // every depot of it is marked optional: Steam doesn't download it by itself
};

// The DLC an install of the game could hold, as SelectDepots selects them: owned DLC and free DLC this account can
// still claim (`refused`: free DLC Steam said no to). DLC with no files (most of them only unlock something) isn't
// listed. Sorted by name, DLC without a name last.
std::vector<DlcOffer> OfferedDlc(const AppInfo& app, const std::vector<AppInfo>& dlc_apps,
                                 const std::set<std::uint32_t>& owned_apps,
                                 const std::optional<std::set<std::uint32_t>>& owned_depots,
                                 const DepotSelection& selection, const std::set<std::uint32_t>& refused = {});

// `offers` in the list's order: by name, DLC without a name last.
void SortDlcOffers(std::vector<DlcOffer>* offers);

// What `depots` install and download, in bytes. Some appinfo reports a download larger than the
// install (FINAL FANTASY XIII, issue #5); compressed chunks never are, so the download is capped.
void DepotBytes(const std::vector<DepotInfo>& depots, std::uint64_t* install, std::uint64_t* download);

// The depots `app` lists that are its soundtrack, sold as an app of its own: that app has the depot's ID, and
// its appinfo says it is music whose parent is this game (140 lists its soundtrack's depot 662290 with nothing
// that tells it from game content). `depot_apps`: the appinfo of the apps with those depots' IDs, where Steam has one;
// a depot without one (Team Fortress 2's content depot 441) is never a soundtrack.
std::set<std::uint32_t> SoundtrackDepots(const AppInfo& app, const std::vector<AppInfo>& depot_apps);

// Depots that look like the game itself but the account's licenses do not grant: no oslist, no
// language, not DLC, with a public manifest, and together larger than the selected base (not DLC)
// depots. A selected base content depot of at least half the largest missing one holds the game, and
// so does selected base content that together is at least a quarter of it and at least the rest of the
// game's own selection. Empty
// when nothing is missing or the licenses are unknown. Installing the rest would look complete
// but not start (issue #58). `soundtracks` (SoundtrackDepots) are never missing.
std::vector<std::uint32_t> MissingBaseDepots(const AppInfo& app,
                                             const std::optional<std::set<std::uint32_t>>& owned_depots,
                                             const std::vector<DepotInfo>& selected,
                                             const std::set<std::uint32_t>& soundtracks = {});

// Steam `betakey`: empty, or a comma list that names "public" or "default".
bool BetaKeyMatchesPublic(std::string_view beta_key);
// Steam `betakey` for `branch` (empty: public): empty, or a comma list that names the branch
// (case-insensitively); for the public branch also "public" or "default".
bool BetaKeyMatchesBranch(std::string_view beta_key, std::string_view branch);

// A dedicated server or relay, by its file name: hlds.exe, hltv.exe, srcds.exe, or a name with the
// word "server" or "dedicated" (DedicatedServer.exe, game_server.exe; not Observer.exe).
bool IsDedicatedServerProgram(std::string_view executable);

// Windows launch entries usable on `branch` (empty: public), default type first, then by id. When no
// entry is for that branch, every branch's entries; `any_branch` then says so. A dedicated server is
// left out while another entry remains, and so is a VR entry while a flat one does (a flat
// one that needs a DLC counts only against VR entries that need one too).
bool EligibleLaunches(const AppInfo& app, const std::set<std::uint32_t>& owned_apps, std::string_view branch,
                      std::vector<AppLaunch>* launches, std::string* reason, bool* any_branch = nullptr);

// Normalizes a game-relative Windows path to forward slashes. Rejects absolute paths, drive
// colons, control characters, "..", and the download scratch folder.
std::optional<std::string> RelativeGamePath(std::string_view raw, bool allow_root = false);

// Microsoft CRT argument splitting into literal argv values.
std::optional<std::vector<std::string>> ParseWindowsArguments(std::string_view raw);

}  // namespace playden::steam
