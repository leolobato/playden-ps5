// runtime_host.cpp - Worker-owned composition of the per-game runtime services.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#include "homebrew/runtime_host.hpp"

#include "homebrew/gog_icon.hpp"
#include "ea/install_manifest.h"
#include "ea/installer.h"
#include "ea/touchup_data.h"
#include "gog/dependencies.h"
#include "gog/install_script.h"
#include "gog/installer.h"
#include "pw_app_profile.h"
#include "platform/usb_mount.h"
#include "installs/install_record.h"

#include "platform/random_id.h"
#include "platform/storage.h"
#include "runtime/artifact_hash.h"
#include "runtime/community_rules.h"
#include "runtime/kit_version.h"
#include "runtime/private_directories.h"
#include "runtime/playden_removal.h"
#include "runtime/recipe_choice.h"
#include "runtime/prospero_profile.h"
#include "runtime/ea_installer.h"
#include "runtime/publisher_detect.h"
#include "runtime/publisher_runtime.h"
#include "runtime/publisher_stage.h"
#include "runtime/publisher_vendor.h"
#include "runtime/settings_publication_journal.h"
#include "runtime/dotnet_heap.h"
#include "runtime/epic_launch.h"
#include "runtime/game_migrations.h"
#include "runtime/recipe_files.h"
#include "runtime/recipe_ini.h"
#include "runtime/game_probe.h"
#include "runtime/install_script.h"
#include "runtime/layout_migration.h"
#include "runtime/redist_install.h"
#include "runtime/settings_publication_owner.h"
#include "runtime/session_storage.h"
#include "runtime/steam_input.h"
#include "runtime/steam_stub.h"
#include "runtime/steam_client_install.h"
#include "runtime/steam_host.h"
#include "runtime/steam_library.h"
#include "runtime/steamworks.h"
#include "runtime/self_heal.h"
#include "runtime/workshop_acf.h"
#include "runtime/workshop_mods.h"
#include "steam/secret.h"
#include "runtime/writable_folders.h"
#include "runtime/title_parameters.h"
#include "platform/data_roots.h"
#include "platform/managed_file_lock.h"
#include "steam/backend/cloud_mapping.h"
#include "steam/backend/json.h"
#include "steam/backend/workshop_items.h"
#include "steam/backend/workshop_legacy.h"
#include "steam/secret.h"
#include "stores/local/scanner.h"
#include "web/logs_source.h"
#include "web/title_log_header.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace playden::homebrew {
namespace rt = playden::runtime;
namespace {
// Stands in for the package layer while no verified kit is admitted. It reports
// unknown package state and refuses every action, so nothing is staged.
class UnavailablePackageInstaller final : public rt::PackageInstaller {
 public:
  explicit UnavailablePackageInstaller(std::string reason) : reason_(std::move(reason)) {}
  rt::PackageStatus Inspect(const rt::RuntimeInstall&) override { return {}; }
  rt::PackageActionResult StageTitle(const rt::RuntimeInstall&) override { return Refuse(); }
  rt::PackageActionResult CopyTemplate(const rt::RuntimeInstall&) override { return Refuse(); }
  rt::PackageActionResult ValidateArtifacts(const rt::RuntimeInstall&) override { return Refuse(); }
  rt::PackageActionResult PublishProfile(const rt::RuntimeInstall&) override { return Refuse(); }
 private:
  rt::PackageActionResult Refuse() const { return {rt::PackageActionState::kFailed, "kit-unavailable", reason_}; }
  std::string reason_;
};

constexpr int kMaxPreparationSteps = 64;
// Kept bottles: <games>/<install id>.kept (KeepBottle).
constexpr char kKeptSuffix[] = ".kept";
// Custom title art (#213) that could not be copied stops what would overwrite or lose it; any other refusal (a record
// the kit no longer resolves) is left for the step that writes the title to report.
bool ArtNotKept(const rt::PackageActionResult& result) {
  return result.state != rt::PackageActionState::kComplete && result.code == "title-art";
}
// A pending launch is polled at this interval, and Handoff trusts a preflight
// the worker made at most this long ago: the handoff can come several seconds after
// the check (a Play that first updated the runtime, a game on a slow drive), and an
// older check made Play fail as "native launch capability is unavailable".
constexpr auto kLaunchPollInterval = std::chrono::seconds(2);
constexpr std::int64_t kPreflightFreshMs = 30000;
// The console's process list could not show whether the title runs (the reason is in
// runtime.log). Closing the game cannot help when no game runs; a restart usually does.
constexpr char kActivityUnknown[] =
    "The PS5 could not tell Playden whether the game is running. Restart the PS5, then try again.";

// A relocated game's republish refused because its old publication can't be verified against the
// new folder (VerifyMovedPublication, or the title's artifacts): only a new title gets past that.
// The capture step reports its moved-publication check under its own code, so its words tell.
bool UnverifiableMovedPublication(const std::string& code, const std::string& message) {
  return code == "publication-moved" || code == "publication-preflight-previous" || code == "artifact-invalid" ||
         (code == "publication-request-capture" && message.find("not the verified publication") != std::string::npos);
}

// A moved game whose publication can't be redone: Recreate bottle (confirmed) prepares it again.
constexpr char kRecreateHint[] = " Use Maintenance > Recreate bottle on the game page to prepare it again.";
constexpr char kTitleMissing[] = "The game's PS5 title was deleted.";

// The game a request or record names: a default GameId stands for the Steam game its number is.
GameId GameOf(const GameId& game, std::uint32_t runtime_number) {
  return game == GameId{} && runtime_number ? GameId::Steam(runtime_number) : game;
}
// The game behind a record, for the callbacks named by game (settings, title icon).
GameId GameOf(const rt::RuntimeInstall& record) { return GameOf(record.game, record.runtime_number); }
// The game a request names.
GameId GameOf(const RuntimePrepareRequest& request) { return GameOf(request.game, request.runtime_number); }

// RuntimeInstall::store_publisher from what the controller says: only for a Steam game, and only a value the record
// takes; anything else is unknown ("").
std::string StorePublisherOf(const std::string& value, const GameId& game) {
  if (game.store != Store::kSteam) return {};
  return value == "none" || value == "ubisoft" ? value : std::string();
}
// RuntimeInstall::store_drm from what the controller says, the same way: "denuvo" or "none" for a Steam game.
std::string StoreDrmOf(const std::string& value, const GameId& game) {
  if (game.store != Store::kSteam) return {};
  return value == "none" || value == "denuvo" ? value : std::string();
}
// RuntimeInstall::store_drm for an Epic game, which has no Steam page to read: "denuvo" when one of its programs is laid
// out the way Denuvo's protector leaves it (rt::FindDenuvoExecutables), else "none". Empty for another store's game,
// while its folder isn't there (an unplugged drive), and when the walk left programs unread: unknown, not "none".
std::string EpicStoreDrm(const GameId& game, const std::filesystem::path& install_root) {
  if (game.store != Store::kEpic || install_root.empty()) return {};
  struct stat info{};
  if (lstat(install_root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return {};
  bool complete = true;
  if (!rt::FindDenuvoExecutables(install_root.string(), &complete).empty()) return "denuvo";
  return complete ? "none" : std::string();
}
// RuntimeInstall::store_drm_rule for what EpicStoreDrm found: only a "none" is read again by a newer rule.
unsigned EpicStoreDrmRule(const std::string& value) { return value == "none" ? rt::kDenuvoLayoutRule : 0; }
// Where a title that reads [steam] shows a Steam game in steamapps\common: Steam's folder name for it, or its app ID
// for a game prepared before Playden recorded the name (a game that looks for steamapps\common in its path finds it
// either way). Empty for another store's game, or a title whose runtime does not read [steam]. The profile names it
// only while the game's Steam library folder row is Steam's folder (RenderProsperoProfile).
std::string SteamLibraryFolder(const rt::KitCapabilities& kit, const rt::RuntimeInstall& record) {
  if (!kit.steam_library_path || GameOf(record).store != Store::kSteam || !record.runtime_number) return {};
  return record.steam_install_dir.empty() ? std::to_string(record.runtime_number) : record.steam_install_dir;
}

// The publisher's name for the player (before its manifest, which names its account, is read).
std::string PublisherDisplayName(rt::Publisher publisher) {
  switch (publisher) {
    case rt::Publisher::kRockstar: return "Rockstar Games";
    case rt::Publisher::kUbisoft: return "Ubisoft Connect";
    case rt::Publisher::kEA: return "EA";
  }
  return rt::PublisherName(publisher);
}

// Why the kit cannot run a recipe Playden ships (its requirements), for the player; empty when it
// can. The kit's own recipe is skipped: the kit's packager checked its template against it.
std::string KitLacksForRecipe(const rt::GameRecipe& recipe, const rt::VerifiedKitView& kit) {
  if (recipe.id == kit.recipe.id) return {};
  const auto unmet = rt::UnmetRecipeRequirements(recipe.requirements, kit);
  return unmet.empty() ? std::string()
                       : "The installed runtime kit lacks what this game needs (" + unmet + "); install a newer runtime kit.";
}

// Whether a record names a community recipe the installer may resolve (FilesystemPackageInstaller::AcceptRecipes)
// whether or not the recipe's object is still cached, so a game whose recipe left the cache stays inspectable and
// removable. Only the id's shape counts: an id of at most 64 bytes or the alias of a longer one (InstalledRecipeId). A
// record may name another game's recipe its settings no longer name (a choice changed since), and that record must
// still inspect and switch. The game check is where a plan or a publication is built: only from a loaded, hash-checked
// object whose game is the game's own or one its settings name, bound to the game (RuntimeHost::CommunityOf,
// SelectRecipeFor, CommunityRecipeAllowed).
bool CommunityRecipeNamesGame(const rt::RuntimeInstall& record) {
  return rt::IsInstalledCommunityRecipeId(record.recipe_id) && rt::IsCommunityRevisionPrefix(record.recipe_version);
}

// Private runtime state files, one per game or install.
std::string GeneratedRecipeFile(const std::string& recipe_id) { return "recipe-" + recipe_id + ".json"; }
std::string RecipeRegistryFile(const std::string& install_id) { return "recipe-registry-" + install_id + ".json"; }
constexpr const char* kLogSuggestionsFile = "log-suggestions.txt";

// Staged, its registration submitted, and only waiting for the mounter's next scan (with Playden open on
// ShadowMountPlus 1.7beta6 and later, once Playden quits on older ones): the game is ready to play from Home. A
// registration the console refused (a stale hook, a failed submission) is not.
bool AwaitingRegistration(const rt::RuntimeInstall& record) {
  return record.journal && (record.journal->step == "register" || record.journal->step == "await-native") &&
         (!record.last_failure || record.last_failure->code == "registration-uncertain");
}

// Rewrites the game_root= and prefix_root= lines of each <saves>/<id>/cloud-index.txt (the format
// steam/backend/cloud_sync.cpp WriteIndex writes) that lie inside `from` to the same place inside
// `to`, so a moved game keeps its quick-check index. Idempotent; returns how many changed.
std::size_t RebaseCloudIndexes(const std::filesystem::path& saves, const std::string& from, const std::string& to) {
  constexpr off_t kMaxIndexBytes = 16 * 1024 * 1024;
  std::size_t changed = 0;
  std::error_code error;
  for (std::filesystem::directory_iterator it(saves, error), end; !error && it != end; it.increment(error)) {
    std::error_code type_error;
    if (it->is_symlink(type_error) || !it->is_directory(type_error)) continue;
    const auto path = it->path() / "cloud-index.txt";
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) continue;
    struct stat info{};
    std::string text;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size <= kMaxIndexBytes) {
      text.resize(static_cast<std::size_t>(info.st_size));
      std::size_t done = 0;
      while (done < text.size()) {
        const auto count = read(fd, text.data() + done, text.size() - done);
        if (count <= 0) break;
        done += static_cast<std::size_t>(count);
      }
      text.resize(done);
    }
    close(fd);
    if (text.rfind("version=1\n", 0) != 0) continue;
    std::string rewritten;
    bool any = false;
    for (std::size_t start = 0; start < text.size();) {
      auto stop = text.find('\n', start);
      stop = stop == std::string::npos ? text.size() : stop + 1;
      std::string line = text.substr(start, stop - start);
      start = stop;
      for (const char* key : {"game_root=", "prefix_root="}) {
        const std::string_view name(key);
        if (line.compare(0, name.size(), name) != 0) continue;
        const bool newline = !line.empty() && line.back() == '\n';
        const auto value = line.substr(name.size(), line.size() - name.size() - (newline ? 1 : 0));
        if (const auto moved = rt::RebaseInstallPath(value, from, to)) {
          line = std::string(name) + *moved + (newline ? "\n" : "");
          any = true;
        }
      }
      rewritten += line;
    }
    if (!any) continue;
    const auto temporary = path.string() + ".playden-partial";
    const int out = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, info.st_mode & 0777);
    if (out < 0) continue;
    std::size_t written = 0;
    while (written < rewritten.size()) {
      const auto count = write(out, rewritten.data() + written, rewritten.size() - written);
      if (count <= 0) break;
      written += static_cast<std::size_t>(count);
    }
    // The original's mode, whatever the umask took from it.
    const bool ok = written == rewritten.size() && fchmod(out, info.st_mode & 0777) == 0 && fsync(out) == 0;
    if (close(out) != 0 || !ok || rename(temporary.c_str(), path.c_str()) != 0) {
      unlink(temporary.c_str());
      continue;
    }
    ++changed;
  }
  return changed;
}
}  // namespace

PlayRefusalView PlayRefusalFor(const RuntimeSnapshot& snapshot, std::uint32_t app) {
  const auto refused = snapshot.play_refusals.find(app);
  if (refused == snapshot.play_refusals.end()) return {};
  // The sign-in or the untested notice it asks for is its message.
  if (const auto code = snapshot.play_refusal_codes.find(app);
      code != snapshot.play_refusal_codes.end() &&
      (code->second == kPlayRefusalPublisherSignIn || code->second == kPlayRefusalPublisherUntested))
    return {};
  return {"Could not start: " + refused->second, snapshot.play_refusals_for_player.count(app) ? refused->second : std::string()};
}

// Newest wrapper session log under <data root>/library/logs, first 32 KiB and last 128 KiB.
// The first head and last tail bytes of a regular file, without following links; a
// marker line stands for what lies between them.
std::string FileTail(const std::filesystem::path& path, off_t tail, off_t head = 0) {
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return {};
  struct stat info{};
  std::string bytes;
  const auto read_range = [&](off_t start, off_t length) {
    std::string part(static_cast<std::size_t>(length), '\0');
    std::size_t done = 0;
    while (done < part.size()) {
      const auto count = pread(fd, part.data() + done, part.size() - done, start + static_cast<off_t>(done));
      if (count <= 0) break;
      done += static_cast<std::size_t>(count);
    }
    part.resize(done);
    return part;
  };
  if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
    if (info.st_size <= head + tail) {
      bytes = read_range(0, info.st_size);
    } else {
      // Whole lines only: a line cut at an edge could keep a value without the key that names it, and a copied log is
      // redacted by its keys (diagnostics::TitleLogCopy).
      std::string first = head > 0 ? read_range(0, head) : std::string();
      const auto first_end = first.rfind('\n');
      first.resize(first_end == std::string::npos ? 0 : first_end + 1);
      std::string last = read_range(info.st_size - tail, tail);
      const auto last_start = last.find('\n');
      last.erase(0, last_start == std::string::npos ? last.size() : last_start + 1);
      if (head > 0) {
        const auto left_out = static_cast<std::uint64_t>(info.st_size) - first.size() - last.size();
        bytes = first + "== ... " + std::to_string(left_out) + " bytes left out ...\n";
      }
      bytes += last;
    }
  }
  close(fd);
  return bytes;
}

// The newest regular file in folder whose name passes keep. Links are skipped.
template <typename Keep>
void Newest(const std::filesystem::path& folder, Keep keep, std::filesystem::path* newest,
            std::filesystem::file_time_type* newest_time) {
  namespace fs = std::filesystem;
  std::error_code error;
  for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
    if (!keep(it->path().filename().string()) || it->is_symlink(error) || !it->is_regular_file(error)) continue;
    const auto when = it->last_write_time(error);
    if (!error && (newest->empty() || when > *newest_time)) { *newest = it->path(); *newest_time = when; }
  }
}

// The subfolders of folder, links skipped.
std::vector<std::filesystem::path> Folders(const std::filesystem::path& folder) {
  namespace fs = std::filesystem;
  std::vector<fs::path> out;
  std::error_code error;
  for (fs::directory_iterator it(folder, error), end; !error && it != end && out.size() < 256; it.increment(error))
    if (!it->is_symlink(error) && it->is_directory(error)) out.push_back(it->path());
  return out;
}

// The newest session report of a game's bottle, followed by the newest log its engine wrote:
// Unity's AppData/LocalLow/<company>/<product>/Player.log or Unreal's
// AppData/Local/<project>/Saved/Logs/*.log in the bottle, or Unity 5's
// <program>_Data/output_log.txt beside the program, or an SCS game's Documents/<game>/game.log.txt
// (and its game.crash.txt). Those name the crash when the report stops short.
// When the run that began at `started` ended (unix seconds), from the title's session reports
// (library/logs/session-N.log): the title writes one per run while the game runs, so its last change is close to the
// run's end, also for a game closed from the PS5 menu, which leaves its session record at running (#446). This run's
// report is the oldest one changed since `started`: a report changed earlier is an older run's, and a later run's
// (the game started from Home before Playden noticed this one ended) changed after it. A long run's older chunk
// (session-N.previous.log) is not its end.
std::optional<std::int64_t> SessionReportEnd(const std::filesystem::path& data_root, std::int64_t started) {
  namespace fs = std::filesystem;
  std::optional<std::int64_t> end;
  std::error_code error;
  std::size_t seen = 0;
  for (fs::directory_iterator it(data_root / "library/logs", error), stop; !error && it != stop && ++seen <= 1024;
       it.increment(error)) {
    const auto name = it->path().filename().string();
    constexpr std::string_view kChunk = ".previous.log";
    if (name.rfind("session-", 0) != 0 ||
        (name.size() >= kChunk.size() && name.compare(name.size() - kChunk.size(), kChunk.size(), kChunk) == 0))
      continue;
    struct stat info {};
    if (::lstat(it->path().c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_mtime < started) continue;
    if (!end || info.st_mtime < *end) end = static_cast<std::int64_t>(info.st_mtime);
  }
  return end;
}

// How long the session `session_id` ran (SessionRunSeconds), from this run's session reports: those changed since
// `started` (unix seconds), at most a few megabytes read. Nothing when none shows it.
std::optional<double> SessionReportRunSeconds(const std::filesystem::path& data_root, std::int64_t started,
                                              const std::string& session_id) {
  namespace fs = std::filesystem;
  std::error_code error;
  std::size_t seen = 0, read = 0;
  for (fs::directory_iterator it(data_root / "library/logs", error), stop; !error && it != stop && ++seen <= 1024;
       it.increment(error)) {
    const auto name = it->path().filename().string();
    constexpr std::string_view kChunk = ".previous.log";
    if (name.rfind("session-", 0) != 0 ||
        (name.size() >= kChunk.size() && name.compare(name.size() - kChunk.size(), kChunk.size(), kChunk) == 0))
      continue;
    struct stat info {};
    if (::lstat(it->path().c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_mtime < started) continue;
    // A report chunk holds at most a megabyte, and the title keeps eight (TELEMETRY.md). A session whose running
    // record rotated into its older chunk isn't read: it wrote a megabyte, so it ran for a while.
    if (info.st_size > 2 * 1024 * 1024 || ++read > 8) continue;
    std::FILE* file = std::fopen(it->path().c_str(), "rb");
    if (!file) continue;
    std::string text(static_cast<std::size_t>(info.st_size), '\0');
    text.resize(std::fread(text.data(), 1, text.size(), file));
    std::fclose(file);
    if (const auto seconds = SessionRunSeconds(text, session_id)) return seconds;
  }
  return std::nullopt;
}

std::optional<std::string> NewestSessionLog(const std::filesystem::path& data_root,
                                            const std::filesystem::path& program) {
  namespace fs = std::filesystem;
  fs::path newest; fs::file_time_type newest_time{};
  Newest(data_root / "library/logs", [](const std::string& name) { return name.rfind("session-", 0) == 0; },
         &newest, &newest_time);
  if (newest.empty()) return std::nullopt;
  std::string text = "== " + newest.filename().string() + "\n" + FileTail(newest, 128 * 1024, 32 * 1024);
  std::optional<fs::file_time_type> crash_after;
  // Every report in the folder, newest first, and the start and end of the one before the newest: a run
  // that wrote little, or a rotated report, still shows which runs there were and how they began.
  {
    std::vector<std::pair<fs::file_time_type, fs::path>> reports;
    std::error_code error;
    for (fs::directory_iterator it(data_root / "library/logs", error), end; !error && it != end && reports.size() < 64;
         it.increment(error))
      if (it->path().filename().string().rfind("session-", 0) == 0 && !it->is_symlink(error) && it->is_regular_file(error))
        reports.emplace_back(it->last_write_time(error), it->path());
    std::sort(reports.begin(), reports.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    text += "\n== reports";
    for (const auto& [when, path] : reports) {
      std::error_code size_error;
      const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(when.time_since_epoch()).count();
      text += "\n" + path.filename().string() + " bytes=" + std::to_string(fs::file_size(path, size_error)) +
              " time=" + std::to_string(seconds);
    }
    // One file per run: a long run also leaves session-N.previous.log, its older chunk, beside its report.
    std::vector<std::pair<fs::file_time_type, fs::path>> runs;
    for (const auto& report : reports) {
      const auto name = report.second.filename().string();
      constexpr std::string_view kChunk = ".previous.log";
      if (name.size() < kChunk.size() || name.compare(name.size() - kChunk.size(), kChunk.size(), kChunk) != 0)
        runs.push_back(report);
    }
    // The run before the newest, its end too: when the player starts the game again after it closed, and opens
    // Playden to send a report, the newest run is a short one and the run that closed is this one.
    if (runs.size() > 1)
      text += "\n== " + runs[1].second.filename().string() + " (start and end)\n" +
              FileTail(runs[1].second, 64 * 1024, 32 * 1024);
    // The end of the run before that: an engine's crash file written before it is from an older run.
    if (runs.size() > 2) crash_after = runs[2].first;
  }
  const auto user = data_root / "library/prefixes/game" / playden::steam::cloud::kPrefixUserFolder / "AppData";
  fs::path engine; fs::file_time_type engine_time{};
  for (const auto& company : Folders(user / "LocalLow"))
    for (const auto& product : Folders(company))
      Newest(product, [](const std::string& name) { return name == "Player.log"; }, &engine, &engine_time);
  for (const auto& project : Folders(user / "Local"))
    Newest(project / "Saved/Logs", [](const std::string& name) {
      return name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0;
    }, &engine, &engine_time);
  if (!program.empty())
    Newest(program.parent_path() / (program.stem().string() + "_Data"),
           [](const std::string& name) { return name == "output_log.txt"; }, &engine, &engine_time);
  // SCS games (Euro Truck Simulator 2, American Truck Simulator) write game.log.txt in Documents/<game>, and on a
  // crash game.crash.txt beside it, which names the fault.
  const auto documents = data_root / "library/prefixes/game" / playden::steam::cloud::kPrefixUserFolder / "Documents";
  fs::path scs_crash; fs::file_time_type scs_crash_time{};
  for (const auto& game : Folders(documents)) {
    Newest(game, [](const std::string& name) { return name == "game.log.txt"; }, &engine, &engine_time);
    Newest(game, [](const std::string& name) { return name == "game.crash.txt"; }, &scs_crash, &scs_crash_time);
  }
  const auto shown_name = [&](const fs::path& path) {
    const auto shown = path.lexically_relative(data_root);
    return (shown.empty() || *shown.begin() == ".." ? path.parent_path().filename() / path.filename() : shown).string();
  };
  if (!engine.empty()) text += "\n== " + shown_name(engine) + "\n" + FileTail(engine, 64 * 1024);
  // Only a crash file from the last two runs: one left from an older crash would name the wrong fault.
  if (!scs_crash.empty() && (!crash_after || scs_crash_time >= *crash_after))
    text += "\n== " + shown_name(scs_crash) + "\n" + FileTail(scs_crash, 32 * 1024, 16 * 1024);
  // Steam features = Online (runtime/steam_host.h): the Steam host's own log in the bottle, which never holds a token,
  // and Wine's messages from its process, which the title writes beside the reports' folder (its start too: that is
  // where the host's libraries load).
  for (const auto& [name, path, head] : {std::tuple<const char*, fs::path, off_t>{
                                             "steam-host.log", data_root / "library/prefixes/game/drive_c/playden/steam-host.log", 0},
                                         {"epic-launch.log", data_root / "library/prefixes/game/drive_c/playden/epic-launch.log", 0},
                                         {"helper-wine.log", data_root / "library/helper-wine.log", 32 * 1024}}) {
    std::error_code error;
    if (!fs::is_symlink(path, error) && fs::is_regular_file(path, error))
      text += std::string("\n== ") + name + "\n" + FileTail(path, 32 * 1024, head);
  }
  return text;
}

std::optional<std::string> RandomUuid() { return playden::RandomUuid(); }

std::optional<double> SessionRunSeconds(std::string_view report, std::string_view session_id) {
  if (session_id.empty()) return std::nullopt;
  // A record's time: "REC seq=<n> t=<seconds> <record>".
  const auto time_of = [](std::string_view line) -> std::optional<double> {
    if (line.rfind("REC ", 0) != 0) return std::nullopt;
    const auto at = line.find(" t=");
    if (at == std::string_view::npos) return std::nullopt;
    const auto end = line.find(' ', at + 3);
    const std::string text(line.substr(at + 3, end == std::string_view::npos ? std::string_view::npos : end - at - 3));
    char* stop = nullptr;
    const double value = std::strtod(text.c_str(), &stop);
    if (text.empty() || stop != text.c_str() + text.size() || !std::isfinite(value) || value < 0) return std::nullopt;
    return value;
  };
  const std::string running = "PW_WINE64 session id=" + std::string(session_id) + " phase=running";
  std::optional<double> started;
  for (std::size_t position = 0; position < report.size();) {
    auto next = report.find('\n', position);
    if (next == std::string_view::npos) next = report.size();
    const auto line = report.substr(position, next - position);
    position = next + 1;
    if (!started) {
      if (line.find(running) != std::string_view::npos &&
          (line.size() == line.find(running) + running.size() || line[line.find(running) + running.size()] == ' '))
        started = time_of(line);
    } else if (line.find("PW_WINE64 session_end") != std::string_view::npos) {
      // A launcher's handoff to its game ends this report, not the session: the game's own report says how it went.
      if (line.find(" reason=exec-chain") != std::string_view::npos) return std::nullopt;
      const auto ended = time_of(line);
      if (!ended || *ended < *started) return std::nullopt;
      return *ended - *started;
    }
  }
  return std::nullopt;
}

// A game whose publisher's files Playden places: the publisher and its title folder (host path), found
// in the game folder the record named then (install_path).
struct RuntimeHost::InstallPublisher {
  rt::Publisher publisher = rt::Publisher::kRockstar;
  std::string title_folder;
  std::string install_path;
  // The title it is served with, for a publisher that serves only the games its pack lists (Ubisoft Connect): the
  // pack's entry, or its default title when the player turned the publisher on for a game it doesn't list. Unset for
  // the others, whose pack's entry is looked up by app id.
  std::optional<rt::PublisherTitleSpec> title;
  // Served through the default title: the player turned Game settings › Ubisoft Connect on, or left it automatic and
  // the game's Steam page names Ubisoft Connect. why says which, for the logs ("ubisoft_connect=on", ...).
  bool unlisted = false;
  std::string why;
  // Additional folders (e.g. sibling game executables in a multi-game EA collection) that need the same staged
  // stand-in DLL, ini and credential file as title_folder.
  std::vector<std::string> extra_title_folders;
  // The pack's key the title was found under when it isn't the game's own Steam app ID (an EA app copy added from a
  // folder, found by its content IDs); "" otherwise.
  std::string app;

  // The key the pack lists the game under: app, or the game's own number.
  std::string ListedAs(std::uint32_t runtime_number) const { return app.empty() ? std::to_string(runtime_number) : app; }

  std::vector<std::string> AllTitleFolders() const {
    std::vector<std::string> all;
    all.reserve(1 + extra_title_folders.size());
    all.push_back(title_folder);
    for (const auto& extra : extra_title_folders) all.push_back(extra);
    return all;
  }
};

// What PublisherOf decided for an install, and what it decided from: the game is looked at again when its folder, its
// program or the player's choice changes.
struct RuntimeHost::CachedPublisher {
  std::optional<InstallPublisher> game;
  std::string install_path;
  std::string program;
  std::string choice;  // the Ubisoft Connect row's value; "" when it didn't count
  // With listed_by set and no game: the folder an earlier serving placed files in, taken out at the next preparation.
  std::string folder;
  // The publisher whose pack listing decided (Ubisoft Connect's list, or EA's content IDs for a game from another
  // store), and that pack's version. A new pack decides again.
  std::optional<rt::Publisher> listed_by;
  std::string pack;
  std::string store;  // the install record's store_publisher it decided from
  std::vector<std::string> extra_folders;  // with folder: the other folders a serving placed files in
};

// A publisher account request for the worker. The credential is wiped when the request goes.
struct RuntimeHost::PublisherRequest {
  enum class Kind { kSignIn, kSignOut, kRefresh, kRenew, kToken } kind = Kind::kRefresh;
  rt::Publisher publisher = rt::Publisher::kRockstar;
  std::string credential;
  std::uint64_t serial = 0;
  bool renew = false;  // kToken: renew the account first
  ~PublisherRequest() { playden::steam::ZeroizeSecret(credential); }
};

// Construction order resolves the ownership cycle:
//   repository -> records -> installer -> registry -> coordinator -> owner -> service.
// The repository's availability query consults the coordinator, which is built
// later; the repository constructor never calls it, and Load/Reserve/Adopt only
// run after the whole composition exists. The installer's publication callback and
// the service's driver dereference the owner at call time. Members are destroyed
// in reverse order, so no collaborator outlives what it references.
struct RuntimeHost::Composition {
  explicit Composition(const RuntimeHostConfig& config)
      : storage(playden::Storage(config.state_root.string()).OpenTree()),
        repository(storage, "installs.json",
                   [this](const std::string& title) {
                     return coordinator ? coordinator->Availability(title) : rt::NativeTitleAvailability{};
                   }),
        records(repository),
        registry(config.registry_transport) {}

  playden::Storage storage;
  // PS5 titles removed while Playden runs: the console keeps their registration until Playden
  // quits, so a new game reusing one fails publication ("ownership is unavailable or incoherent").
  std::set<std::string> retired_titles;
  std::map<std::string, LeftoverDelete> leftover_deletes;
  std::set<std::string> blocked_leftover_titles;
  bool leftover_journals_known = true;
  rt::RuntimeInstallRepository repository;
  rt::RepositoryInstallRecordStore records;
  std::optional<RuntimeKit> kit;
  std::unique_ptr<rt::PackageInstaller> installer;
  ps5::TitleRegistry registry;
  std::unique_ptr<ps5::Ps5NativeCoordinator> coordinator;
  std::unique_ptr<rt::SettingsPublicationOwner> owner;
  std::unique_ptr<rt::RuntimeInstallService> service;
  std::filesystem::path request_directory;
  std::map<std::string, std::string> admission;  // install id -> last admission diagnostic
  // The recipes Playden ships and the ones it generated (never community recipes).
  std::vector<rt::GameRecipe> recipes;
  // Community recipes loaded from the cache this session, by full revision; their recipe.revision is
  // set. Pointers into the map stay valid (RecipeForPrepare hands them out).
  std::map<std::string, std::unique_ptr<rt::CommunityRecipe>> community;
  // Those bound to an installed game (BindCommunityRecipe), by full revision and runtime number. Pointers stay valid.
  std::map<std::pair<std::string, std::uint32_t>, std::unique_ptr<rt::CommunityRecipe>> bound_community;
  // The community revisions whose registry values are in a bottle (RecipeRegistryStep), by install id,
  // for RuntimeSnapshot::community_references.
  std::map<std::string, std::string> registry_revisions;
  // The installer above when it is the filesystem one (a kit was admitted), for RebindRecipe.
  rt::FilesystemPackageInstaller* filesystem_installer = nullptr;
  std::vector<rt::SettingsPreset> presets;
  // The player's presets found gone while resolving a record, so each is logged once.
  std::set<std::string> gone_presets;
  std::string settings_data_reason;
  std::unique_ptr<rt::StorageLaunchSessionJournal> launch_journal;
  std::unique_ptr<rt::FilesystemReconcileSessionSource> sessions;
  std::unique_ptr<rt::LaunchService> launch;
  // Last worker preflight per install, with its time, for Handoff.
  std::map<std::string, std::pair<rt::LaunchPreflight, std::int64_t>> preflights;
  // The old and new games root while the 0.6 games move is unfinished.
  std::optional<std::pair<std::string, std::string>> games_move;
  // Publisher games: the pack check, kept while it passes (it hashes every archive); each
  // publisher's unpacked release and manifest, or why not; the publisher found per install.
  struct LoadedPublisher {
    std::string directory;
    rt::PublisherStageManifest manifest;
    std::string pack_version;  // this build's, or the earlier one its games start with meanwhile
    std::string pinned_stamp;  // with an earlier one: this build's archive when it was loaded (size, time; "": none)
  };
  std::optional<rt::PublisherPackStatus> publisher_pack;
  std::map<rt::Publisher, LoadedPublisher> publishers;
  std::map<rt::Publisher, std::string> publisher_failures;
  std::map<rt::Publisher, std::uint64_t> publisher_checks;  // the latest RefreshPublishers done for each
  std::map<std::string, CachedPublisher> install_publishers;
  // Launcher hints of publisher games, offered once the pack says whether it covers the program (OfferPublisherHints).
  struct PublisherHint {
    rt::Publisher publisher = rt::Publisher::kRockstar;
    std::string program;
    std::string listed_as;  // the pack's key for the game (InstallPublisher::ListedAs)
  };
  std::map<std::uint32_t, PublisherHint> publisher_hints;
};

RuntimeHost::RuntimeHost(RuntimeHostConfig config) : config_(std::move(config)) {
  if (!config_.uuid) config_.uuid = RandomUuid;
  if (!config_.unix_time) config_.unix_time = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
  if (!config_.now_ms)
    config_.now_ms = [] {
      return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
    };
  if (!config_.moved_games_root)
    config_.moved_games_root = [state = config_.state_root]() -> std::optional<std::pair<std::string, std::string>> {
      const auto journal = rt::LoadLayoutJournal(state);
      if (!journal || journal->step != "games-moved") return std::nullopt;
      return std::make_pair(journal->from, journal->to);
    };
  if (!config_.finish_games_move)
    config_.finish_games_move = [state = config_.state_root](std::string* error) { return rt::MarkLayoutDone(state, error); };
  renew_check_at_ = std::chrono::steady_clock::now() + config_.publisher_renew_first_check;
  application_thread_ = pthread_self();
}
RuntimeHost::~RuntimeHost() { Shutdown(); }

bool RuntimeHost::Start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (started_) return true;
  pthread_attr_t attributes;
  if (pthread_attr_init(&attributes) != 0) return false;
  auto* thread = new pthread_t{};
  const bool ok = pthread_attr_setstacksize(&attributes, config_.stack_bytes) == 0 &&
                  pthread_create(thread, &attributes, &RuntimeHost::Entry, this) == 0;
  pthread_attr_destroy(&attributes);
  if (!ok) {
    delete thread;
    snapshot_.status = RuntimeHostStatus::kUnavailable;
    snapshot_.reason = "The runtime worker could not start.";
    ++snapshot_.revision;
    return false;
  }
  thread_ = thread;
  started_ = true;
  return true;
}

void RuntimeHost::Shutdown() {
  pthread_t* thread = nullptr;
  cancel_downloads_ = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    thread = static_cast<pthread_t*>(thread_);
    thread_ = nullptr;
  }
  wake_.notify_all();
  published_.notify_all();
  if (thread) {
    pthread_join(*thread, nullptr);
    delete thread;
  }
}

bool RuntimeHost::WaitForStartup() {
  std::unique_lock<std::mutex> lock(mutex_);
  published_.wait(lock, [this] { return stopping_ || snapshot_.status != RuntimeHostStatus::kStarting; });
  return snapshot_.status == RuntimeHostStatus::kReady;
}

RuntimeSnapshot RuntimeHost::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return snapshot_;
}

std::shared_ptr<const RuntimeSnapshot> RuntimeHost::Shared() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!shared_ || shared_revision_ != snapshot_.revision) {
    shared_ = std::make_shared<const RuntimeSnapshot>(snapshot_);
    shared_revision_ = snapshot_.revision;
  }
  return shared_;
}

// Every program of the folder wrapped in SteamStub, with the verdict and the form found, so a
// program the Program list greys out says why (#320).
void RuntimeHost::LogSteamStubPrograms(std::uint32_t app, const std::vector<rt::GameProgram>& programs) const {
  for (const auto& program : programs)
    if (program.steam_stub)
      Log("steamstub app=" + std::to_string(app) + " program=" + program.path +
          " supported=" + (program.steam_stub_supported ? "1" : "0") +
          " detail=" + (program.steam_stub_detail.empty() ? "unknown" : program.steam_stub_detail));
}

void RuntimeHost::Log(const std::string& line) const {
  if (config_.log) config_.log(line);
}

void RuntimeHost::Notify(const std::string& text) const {
  Log("system notification: " + text);
  if (config_.system_notification) config_.system_notification(text);
}

void RuntimeHost::ReportHomeStartsAtQuit(std::uint32_t app_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  report_home_start_ = app_id;
}

bool RuntimeHost::Stopping() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stopping_;
}

void RuntimeHost::Prepare(RuntimePrepareRequest request) {
  request.game = GameOf(request.game, request.runtime_number);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    // A game asked for again keeps its place, with the newer request (launch options may have arrived).
    const auto queued = std::find_if(prepare_requests_.begin(), prepare_requests_.end(),
                                     [&](const auto& waiting) { return waiting.runtime_number == request.runtime_number; });
    if (queued != prepare_requests_.end()) {
      *queued = std::move(request);
    } else {
      prepare_order_[request.runtime_number] = ++next_work_order_;
      snapshot_.queued_prepares.push_back(request.runtime_number);
      prepare_requests_.push_back(std::move(request));
    }
    ++snapshot_.revision;
  }
  published_.notify_all();
  wake_.notify_all();
}

bool RuntimeHost::PrepareNext(std::uint32_t app_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto queued = std::find_if(prepare_requests_.begin(), prepare_requests_.end(),
                                     [&](const auto& waiting) { return waiting.runtime_number == app_id; });
    if (queued == prepare_requests_.end()) return false;
    // The others keep their order behind it.
    std::vector<std::uint64_t> orders;
    for (const auto& request : prepare_requests_) orders.push_back(prepare_order_.at(request.runtime_number));
    std::rotate(prepare_requests_.begin(), queued, queued + 1);
    for (std::size_t i = 0; i < prepare_requests_.size(); ++i)
      prepare_order_[prepare_requests_[i].runtime_number] = orders[i];
    snapshot_.queued_prepares.clear();
    for (const auto& waiting : prepare_requests_) snapshot_.queued_prepares.push_back(waiting.runtime_number);
    ++snapshot_.revision;
  }
  published_.notify_all();
  return true;
}

bool RuntimeHost::WithdrawPrepare(std::uint32_t app_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto queued = std::find_if(prepare_requests_.begin(), prepare_requests_.end(),
                                     [&](const auto& waiting) { return waiting.runtime_number == app_id; });
    if (queued == prepare_requests_.end()) return false;
    prepare_requests_.erase(queued);
    prepare_order_.erase(app_id);
    std::erase(snapshot_.queued_prepares, app_id);
    ++snapshot_.revision;
  }
  published_.notify_all();
  return true;
}

void RuntimeHost::DismissPrepared(std::uint32_t app_id, std::int64_t finished_at) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    prepared_dismissals_.push_back({app_id, finished_at});
  }
  wake_.notify_all();
}

void RuntimeHost::ClearPrepared() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    prepared_clear_requested_ = true;
  }
  wake_.notify_all();
}

namespace {
constexpr const char* kPreparedHistory = "prepared-history";
// Playden's record of the Steam client it installed (SteamClientRecord).
constexpr const char* kSteamClientRecord = "steam-client";

// Whether an Environment variables value (NAME=value entries separated by ';') sets name to value, both trimmed.
bool EnvironmentSets(std::string_view entries, std::string_view name, std::string_view value) {
  const auto trim = [](std::string_view text) {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    return text;
  };
  std::size_t start = 0;
  while (start <= entries.size()) {
    const auto end = std::min(entries.find(';', start), entries.size());
    const auto entry = entries.substr(start, end - start);
    start = end + 1;
    const auto equals = entry.find('=');
    if (equals != std::string_view::npos && trim(entry.substr(0, equals)) == name)
      return trim(entry.substr(equals + 1)) == value;
  }
  return false;
}
}  // namespace

void RuntimeHost::LoadPreparedHistory() {
  prepared_history_.clear();
  // stdio, not iostream: the console's libc has no locale-aware number parsing.
  FILE* file = std::fopen((config_.state_root / kPreparedHistory).c_str(), "r");
  if (!file) return;
  char line[64];
  // Oldest first: a long file keeps its newest entries.
  while (std::fgets(line, sizeof(line), file)) {
    char* end = nullptr;
    const auto app = std::strtoul(line, &end, 10);
    const auto finished = std::strtoll(end, nullptr, 10);
    if (app == 0 || app > UINT32_MAX || finished <= 0) continue;
    prepared_history_.push_back({static_cast<std::uint32_t>(app), static_cast<std::int64_t>(finished)});
    if (prepared_history_.size() > kMaxPrepared * 8) prepared_history_.erase(prepared_history_.begin());
  }
  std::fclose(file);
}

void RuntimeHost::SavePreparedHistory() {
  // Only what Queue could still list is kept.
  const auto now = config_.unix_time();
  std::erase_if(prepared_history_, [now](const PreparedGame& entry) {
    return entry.finished_at > now || now - entry.finished_at > kPreparedDays * 24 * 60 * 60;
  });
  if (prepared_history_.size() > kMaxPrepared * 8)
    prepared_history_.erase(prepared_history_.begin(),
                            prepared_history_.end() - static_cast<std::ptrdiff_t>(kMaxPrepared * 8));
  std::string text;
  for (const auto& entry : prepared_history_)
    text += std::to_string(entry.runtime_number) + "\t" + std::to_string(entry.finished_at) + "\n";
  const auto path = config_.state_root / kPreparedHistory;
  const auto temporary = path.string() + ".playden-partial";
  const int out = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (out < 0) {
    Log("prepared history not saved: " + std::string(std::strerror(errno)));
    return;
  }
  (void)fchmod(out, 0666);  // open to FTP whatever the umask (#868)
  std::size_t written = 0;
  while (written < text.size()) {
    const auto count = write(out, text.data() + written, text.size() - written);
    if (count <= 0) break;
    written += static_cast<std::size_t>(count);
  }
  const bool ok = written == text.size() && fsync(out) == 0;
  if (close(out) != 0 || !ok || rename(temporary.c_str(), path.c_str()) != 0) {
    unlink(temporary.c_str());
    Log("prepared history not saved");
  }
}

std::vector<PreparedGame> RuntimeHost::ListPrepared(const Composition* c) const {
  // A game uninstalled, being removed or being prepared again is not listed as Ready.
  std::set<std::uint32_t> ready;
  if (c)
    for (const auto& record : c->repository.Snapshot())
      if (record.state == rt::PreparationState::kReady && !record.journal) ready.insert(record.runtime_number);
  const auto now = config_.unix_time();
  std::vector<PreparedGame> listed;
  for (auto it = prepared_history_.rbegin(); it != prepared_history_.rend() && listed.size() < kMaxPrepared; ++it)
    if (ready.count(it->runtime_number) && it->finished_at <= now && now - it->finished_at <= kPreparedDays * 24 * 60 * 60)
      listed.push_back(*it);
  std::stable_sort(listed.begin(), listed.end(),
                   [](const PreparedGame& left, const PreparedGame& right) { return left.finished_at > right.finished_at; });
  return listed;
}

void RuntimeHost::PublishPrepared(const Composition* c) {
  auto listed = ListPrepared(c);
  Publish([&](RuntimeSnapshot& s) {
    if (s.preparing_app) std::erase_if(listed, [&s](const PreparedGame& entry) { return entry.runtime_number == *s.preparing_app; });
    if (s.prepared != listed) s.prepared = std::move(listed);
  });
}

void RuntimeHost::HoldPreparations(bool hold) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (prepares_held_ == hold) return;
    prepares_held_ = hold;
    // A new revision: a quit waiting for the queue to hold checks again whether anything still runs.
    ++snapshot_.revision;
  }
  published_.notify_all();
  wake_.notify_all();
}

void RuntimeHost::PausePreparations(bool pause) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (prepares_paused_ == pause) return;
    prepares_paused_ = pause;
    ++snapshot_.revision;
  }
  published_.notify_all();
  wake_.notify_all();
}

void RuntimeHost::Play(std::uint32_t app_id, std::string setup_program, rt::OnlineLaunch online, bool untested_seen) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    play_requests_.push_back({app_id, std::move(setup_program), std::move(online), untested_seen});
  }
  wake_.notify_all();
}

void RuntimeHost::Remove(std::uint32_t app_id, bool delete_saves) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    remove_requests_.push_back({app_id, delete_saves, std::nullopt, ++next_work_order_});
  }
  wake_.notify_all();
}

void RuntimeHost::RemovePlayden(bool keep_saves) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    playden_removal_request_ = keep_saves;
    snapshot_.playden_removal.reset();
  }
  wake_.notify_all();
}

void RuntimeHost::DeleteKeptBottle(std::uint32_t app_id, std::int64_t kept_at) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    // Listed as queued at once, so the player sees it waiting its turn (one bottle takes seconds to delete).
    if (snapshot_.deleting_kept == app_id ||
        std::find(snapshot_.queued_kept_deletes.begin(), snapshot_.queued_kept_deletes.end(), app_id) !=
            snapshot_.queued_kept_deletes.end()) return;
    if (kept_at != 0) kept_delete_expected_[app_id] = kept_at;
    else kept_delete_expected_.erase(app_id);
    kept_delete_requests_.push_back(app_id);
    snapshot_.queued_kept_deletes.push_back(app_id);
    snapshot_.kept_delete_failures.erase(app_id);
    ++snapshot_.revision;
  }
  published_.notify_all();
  wake_.notify_all();
}

bool RuntimeHost::DeleteLeftoverTitle(const std::string& title_id, std::string* error) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return false;
    const auto found = std::find_if(snapshot_.leftover_titles.begin(), snapshot_.leftover_titles.end(),
                                    [&](const auto& title) { return title.title_id == title_id; });
    if (found == snapshot_.leftover_titles.end()) {
      if (error) *error = "This leftover PS5 title is no longer available.";
      return false;
    }
    if (snapshot_.deleting_leftover_title == title_id ||
        std::find(snapshot_.queued_leftover_deletes.begin(), snapshot_.queued_leftover_deletes.end(), title_id) !=
            snapshot_.queued_leftover_deletes.end()) return true;
    remove_requests_.push_back({0, false, LeftoverDelete{*found, {}, "retire"}, ++next_work_order_});
    snapshot_.queued_leftover_deletes.push_back(title_id);
    snapshot_.leftover_delete_failures.erase(title_id);
    ++snapshot_.revision;
  }
  published_.notify_all();
  wake_.notify_all();
  return true;
}

void RuntimeHost::SetGoneInstalls(std::set<std::string> install_ids) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || install_ids == gone_installs_) return;
    gone_installs_ = std::move(install_ids);
    gone_installs_changed_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::ScanPrograms(std::uint32_t app_id, std::string install_path) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    scan_requests_.emplace_back(app_id, std::move(install_path));
  }
  wake_.notify_all();
}

void RuntimeHost::RequestGameTrophies(std::uint32_t app_id) {
  if (app_id == 0) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    if (std::find(trophy_load_requests_.begin(), trophy_load_requests_.end(), app_id) ==
        trophy_load_requests_.end()) {
      trophy_load_requests_.push_back(app_id);
    }
  }
  wake_.notify_all();
}

void RuntimeHost::MeasureSaves() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    measure_requested_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::ReloadKit() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    kit_reload_requested_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::Maintain(std::uint32_t app_id, RuntimeMaintenance action) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    maintenance_requests_.emplace_back(app_id, action);
    snapshot_.maintenance[app_id] = {action, true, false, {}};
    ++snapshot_.revision;
  }
  wake_.notify_all();
}

void RuntimeHost::SetSteamAccount(std::string account_name, std::uint64_t steam_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    steam_account_name_ = std::move(account_name);
    steam_id_ = steam_id;
    steam_account_changed_ = true;
    steam_catch_up_due_ = true;  // the games whose emulator waited for the account (CatchUpSteamworks)
  }
  wake_.notify_all();
}

std::uint64_t RuntimeHost::SubmitPublisherSignIn(rt::Publisher publisher, std::string credential) {
  auto request = std::make_unique<PublisherRequest>();
  request->kind = PublisherRequest::Kind::kSignIn;
  request->publisher = publisher;
  request->credential = std::move(credential);
  playden::steam::ZeroizeSecret(credential);  // what a move may leave behind
  std::uint64_t serial = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return 0;
    serial = request->serial = ++publisher_serial_;
    publisher_requests_.push_back(std::move(request));
  }
  wake_.notify_all();
  return serial;
}

RuntimePublisherSignIn RuntimeHost::SubmitPublisherSignInNow(rt::Publisher publisher, std::string credential,
                                                             std::chrono::milliseconds timeout) {
  RuntimePublisherSignIn outcome;
  outcome.publisher = publisher;
  outcome.serial = SubmitPublisherSignIn(publisher, std::move(credential));
  if (outcome.serial == 0) {
    outcome.message = "Playden is closing.";
    return outcome;
  }
  std::unique_lock<std::mutex> lock(mutex_);
  const auto answered = [&] { return snapshot_.publisher_sign_in && snapshot_.publisher_sign_in->serial >= outcome.serial; };
  if (!published_.wait_for(lock, timeout, [&] { return stopping_ || answered(); }) && !answered()) {
    const auto queued = std::find_if(publisher_requests_.begin(), publisher_requests_.end(),
                                     [&](const auto& request) { return request->serial == outcome.serial; });
    if (queued != publisher_requests_.end()) {
      // Not taken yet: it leaves the queue, and its credential with it.
      playden::steam::ZeroizeSecret((*queued)->credential);
      publisher_requests_.erase(queued);
    } else if (keeping_sign_in_ == outcome.serial) {
      // Being kept right now (a write, or a sign-in exchange whose calls have their own budgets,
      // runtime/publisher_account.h): the answer says how that went.
      published_.wait(lock, [&] { return stopping_ || answered(); });
    } else {
      withdrawn_sign_ins_.insert(outcome.serial);
    }
  }
  if (!answered() || snapshot_.publisher_sign_in->serial != outcome.serial) {
    outcome.message = stopping_ ? "Playden is closing." : "Playden is busy. Try again in a moment.";
    return outcome;
  }
  return *snapshot_.publisher_sign_in;
}

void RuntimeHost::SignOutPublisher(rt::Publisher publisher) {
  auto request = std::make_unique<PublisherRequest>();
  request->kind = PublisherRequest::Kind::kSignOut;
  request->publisher = publisher;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    publisher_requests_.push_back(std::move(request));
  }
  wake_.notify_all();
}

void RuntimeHost::CheckPublisher(rt::Publisher publisher) {
  if (!config_.publisher_refresh) return;
  auto request = std::make_unique<PublisherRequest>();
  request->kind = PublisherRequest::Kind::kRenew;
  request->publisher = publisher;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    // One waiting check is enough.
    for (const auto& queued : publisher_requests_)
      if (queued->kind == PublisherRequest::Kind::kRenew && queued->publisher == publisher) return;
    publisher_requests_.push_back(std::move(request));
  }
  wake_.notify_all();
}

RuntimePublisherToken RuntimeHost::PublisherAccessToken(rt::Publisher publisher, bool renew,
                                                         std::chrono::milliseconds timeout,
                                                         const std::atomic<bool>* cancel) {
  RuntimePublisherToken answer;
  answer.status = RuntimePublisherToken::Status::kBusy;
  auto request = std::make_unique<PublisherRequest>();
  request->kind = PublisherRequest::Kind::kToken;
  request->publisher = publisher;
  request->renew = renew;
  std::uint64_t serial = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return answer;
    serial = request->serial = ++publisher_serial_;
    publisher_requests_.push_back(std::move(request));
  }
  wake_.notify_all();
  std::unique_lock<std::mutex> lock(mutex_);
  const auto answered = [&] { return publisher_tokens_.count(serial) != 0; };
  const auto canceled = [&] { return cancel && cancel->load(); };
  // In short waits, so a caller that stops (Playden closing) isn't held until the timeout: the flag wakes nobody.
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!stopping_ && !answered() && !canceled() && std::chrono::steady_clock::now() < deadline)
    published_.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
  if (!answered()) {
    const auto queued = std::find_if(publisher_requests_.begin(), publisher_requests_.end(),
                                     [&](const auto& queued) { return queued->serial == serial; });
    if (queued != publisher_requests_.end()) publisher_requests_.erase(queued);
    else withdrawn_tokens_.insert(serial);  // being read now: the worker drops the answer
    return answer;
  }
  auto found = publisher_tokens_.find(serial);
  answer.status = found->second.status;
  answer.token = std::move(found->second.token);
  answer.obtained_at = found->second.obtained_at;
  answer.display = std::move(found->second.display);
  publisher_tokens_.erase(found);
  return answer;
}

std::uint64_t RuntimeHost::RefreshPublishers() {
  std::uint64_t serial = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return 0;
    serial = ++publisher_serial_;
    for (const auto publisher : rt::kPublishers) {
      auto request = std::make_unique<PublisherRequest>();
      request->publisher = publisher;
      request->serial = serial;
      publisher_requests_.push_back(std::move(request));
    }
  }
  wake_.notify_all();
  return serial;
}

// A kit replaced after startup (an upload with --replace) keeps this Playden on the old kit's paths,
// which are gone: say so instead of failing on the first missing file.
std::string RuntimeHost::KitReplaced(const Composition& c) const {
  if (!c.kit || c.kit->manifest_sha256.empty() || !config_.package_operations.hash_file) return {};
  const auto current = config_.package_operations.hash_file(c.kit->view.root / "manifest.json");
  if (current && *current == c.kit->manifest_sha256) return {};
  return "The runtime kit changed while Playden was running. Quit Playden and start it again.";
}

// What a game's preparation steps work from: its recipe and effective settings, its folder, the bottle
// and the programs that may start.
static std::string WorkingFolder(const std::string& working, std::string program, bool in_install_root);

struct RuntimeHost::GameFiles {
  const rt::RuntimeInstall& record;
  const rt::GameRecipe* recipe = nullptr;
  std::optional<rt::GameSettingsRecord> saved;
  rt::EffectiveSettings settings;
  std::filesystem::path root;  // the game folder, as this process sees it
  std::string prefix;          // the game's bottle, as this process sees it
  std::vector<std::string> programs;
  // Start through a launcher: the program that starts may start another of the folder (SteamStubStep, and PhysX in
  // InstallScriptsStep).
  bool launcher_may_start = false;
  // An Epic game's program starts through epic-launch.exe with Epic's sign-in (RuntimeHost::EpicSignIn).
  bool epic_sign_in = false;
  // The INI values to apply: the recipe's, or for a game still on the recipe Playden generated, those of the recipe
  // Playden now ships for it (they touch only the game's own files, which the generated recipe doesn't name).
  const std::vector<rt::IniValue>* ini = nullptr;
  // Likewise, the steam_api DLL copies to keep.
  const std::vector<std::string>* steam_api_copies = nullptr;
  // Likewise, whether the game's SteamStub programs stay wrapped with Steam features = Online (GameRecipe::keep_steam_stub).
  bool keep_steam_stub = false;
  // Likewise, the files Playden ships for the game, and the recipe that names them.
  const rt::GameRecipe* game_files_recipe = nullptr;
  // What the game's title runtime can do (TitleKit).
  rt::KitCapabilities kit;
};

namespace {
// How many of a game folder's programs a step looks at for a launcher: each costs a read of its headers.
constexpr std::size_t kLauncherProgramScanLimit = 256;
// A steam_appid.txt's app ID (ParseSteamAppId); nothing when there is none or it holds something else.
std::optional<std::uint32_t> ReadSteamAppIdFile(const std::filesystem::path& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  struct stat info {};
  char buffer[64];
  ssize_t count = -1;
  if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size < static_cast<off_t>(sizeof(buffer)))
    count = ::read(fd, buffer, sizeof(buffer));
  ::close(fd);
  if (count <= 0 || count >= static_cast<ssize_t>(sizeof(buffer))) return std::nullopt;
  std::string_view text(buffer, static_cast<std::size_t>(count));
  if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);  // a UTF-8 byte order mark
  return rt::ParseSteamAppId(text);
}
}  // namespace

// Steam games: their own app ID. Other stores: the game's steam_appid.txt (the folder of the program that
// starts, then the game folder), else the one in Game settings, else none. The runtime number is never one.
SteamworksAppView RuntimeHost::SteamworksAppFor(const GameFiles& files) const {
  SteamworksAppView view;
  auto game = GameOf(files.record);
  // A record copy that doesn't carry its game (read back from a journal) is another store's when its
  // number is one of theirs: its number is not a Steam app ID.
  if (files.record.game == GameId{}) {
    std::lock_guard<std::mutex> lock(numbers_mutex_);
    for (const auto& [known, number] : numbers_)
      if (number == files.record.runtime_number) game = known;
  }
  if (const auto app = game.steam_app()) {
    view.app_id = *app;
    view.source = SteamworksAppView::Source::kStore;
    return view;
  }
  auto program = files.record.launch_path;
  std::replace(program.begin(), program.end(), '\\', '/');
  if (program.empty() && !files.programs.empty()) program = files.programs.front();
  std::vector<std::filesystem::path> places;
  if (!program.empty()) places.push_back((files.root / program).parent_path());
  if (places.empty() || places.front().lexically_normal() != files.root.lexically_normal()) places.push_back(files.root);
  for (const auto& folder : places)
    if (const auto app = ReadSteamAppIdFile(folder / "steam_appid.txt")) {
      view.app_id = *app;
      view.source = SteamworksAppView::Source::kGameFile;
      break;
    }
  const auto field = files.saved ? files.saved->steam_app_id : 0;
  if (view.app_id) {
    view.overridden = field && field != view.app_id;
  } else if (field) {
    view.app_id = field;
    view.source = SteamworksAppView::Source::kSettings;
  }
  return view;
}

// Generic step: the kit's media support in the bottle.
void RuntimeHost::MediaStep(Composition& c, const rt::RuntimeInstall& record) {
  if (!c.kit) return;
  std::string reason;
  // Media support is an upgrade for older bottles, not a condition to play: a game that doesn't use it
  // still starts, and the next Play tries again.
  if (!rt::ApplyMediaRegistry((c.kit->view.root / c.kit->view.runtime.path).string(),
                             (HostPath(record.data_root) / "library/prefixes/game").string(),
                             config_.unix_time(), &reason))
    Log("media upgrade app=" + std::to_string(record.runtime_number) + " skipped: " + reason);
}

// Steam-file step: a program wrapped in SteamStub can't start without the Steam client, whichever Steam
// library the game uses, so it is unpacked first (runtime/steam_stub.h). With Steam features = Online, Valve's client
// answers the wrapper: a game that checks its own program's bytes keeps it as Steam installed it (keep_steam_stub).
std::string RuntimeHost::SteamStubStep(const GameFiles& files) {
  const auto& record = files.record;
  const auto log = [&](const rt::SteamStubResult& unpacked, const char* which) {
    if (unpacked.found.empty() && unpacked.ok) return;
    std::string found, changed;
    for (const auto& path : unpacked.found) found += (found.empty() ? "" : ",") + path;
    for (const auto& path : unpacked.changed) changed += (changed.empty() ? "" : ",") + path;
    Log("steamstub app=" + std::to_string(record.runtime_number) + which + " found=" + found + " changed=" +
        (changed.empty() ? "-" : changed) + (unpacked.ok ? std::string() : " failed=" + unpacked.message));
  };
  const auto& features = files.settings.values.at("steam_features");
  if (files.keep_steam_stub && features.available && features.value == "online") {
    const auto kept = rt::RestoreSteamStubPrograms(files.root.string(), files.programs);
    log(kept, " kept");
    return kept.ok ? std::string() : kept.message;
  }
  const auto unpacked = rt::UnpackSteamStubPrograms(files.root.string(), files.programs);
  log(unpacked, "");
  if (!unpacked.ok) return unpacked.message;
  // A program a launcher starts through the exec chain is neither the recipe's nor the chosen one, so it would keep
  // its DRM and close at once (Fallout: New Vegas, #1105). Each other program of the folder still wrapped in a form
  // Playden unpacks is unpacked too, from its headers alone. One that can't be leaves the start to the launcher: it
  // may never start that program.
  if (!files.launcher_may_start) return {};
  for (const auto& path : rt::ListGameExecutables(files.root.string(), kLauncherProgramScanLimit)) {
    if (std::find(files.programs.begin(), files.programs.end(), path) != files.programs.end()) continue;
    if (rt::InspectSteamStub((files.root / path).string()).kind != rt::SteamStubKind::kSupported) continue;
    log(rt::UnpackSteamStubPrograms(files.root.string(), {path}), " launcher");
  }
  return {};
}

bool RuntimeHost::SuggestionApplies(Composition& c, const rt::RuntimeInstall& record, const rt::LogSuggestion& suggestion) {
  const auto* applied = RecipeOf(c, record);
  if (!applied) return false;
  // What the next Play takes: an earlier Playden's recipe may not have the game's defaults yet.
  auto recipe = *applied;
  rt::ApplyGameDefaults(&recipe);
  // Set by the recipe is set on purpose, like the player's own choice.
  auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  if (recipe.defaults.count(suggestion.setting) || (saved && saved->overrides.count(suggestion.setting))) return false;
  const auto resolved = saved ? RecordPreset(c, &*saved) : std::nullopt;
  if (resolved && resolved->settings.count(suggestion.setting)) return false;
  // With the change, as the player would save it: a value the profile has no room for isn't offered.
  auto overrides = saved ? saved->overrides : std::map<std::string, std::string>{};
  overrides[suggestion.setting] = suggestion.value;
  rt::EffectiveSettings settings;
  rt::SettingsError error;
  if (!rt::BuildEffectiveSettings(recipe, resolved ? &*resolved : nullptr, overrides, TitleKit(c, record), &settings, &error))
    return false;
  const auto& row = settings.values.at(suggestion.setting);
  return row.available && !row.locked && row.value == suggestion.value;
}

void RuntimeHost::SuggestFromLogs(Composition& c) {
  // Once per Playden start: the worker starts its services again when the runtime kit changes.
  if (std::exchange(logs_checked_, true)) return;
  // A problem from weeks ago isn't news, and a first look doesn't have to read every game's log.
  constexpr std::int64_t kRecentSeconds = 7 * 24 * 60 * 60;
  const auto began = std::chrono::steady_clock::now();
  const auto now = config_.now_ms() / 1000;
  const auto before = ReadLogSuggestionState(c);
  rt::LogSuggestionState state;  // games that are gone drop out
  std::vector<std::pair<rt::SessionReport, rt::RuntimeInstall>> reports;
  for (const auto& record : c.repository.Snapshot()) {
    const auto known = before.find(record.install_id);
    if (known != before.end()) state[record.install_id] = known->second;
    if (record.state != rt::PreparationState::kReady) continue;
    auto report = rt::NewestSessionReport((HostPath(record.data_root) / "library/logs").string());
    if (report.path.empty() || report.changed + kRecentSeconds < now ||
        (known != before.end() && known->second.report == report.changed))
      continue;
    reports.emplace_back(std::move(report), record);
  }
  // The game played last first. Once there is something to offer, the other reports wait for the next start.
  std::stable_sort(reports.begin(), reports.end(),
                   [](const auto& a, const auto& b) { return a.first.changed > b.first.changed; });
  std::size_t read = 0;
  for (const auto& [report, record] : reports) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) break;
    }
    const auto text = rt::ReadSessionReport(report);
    if (text.empty()) continue;  // not readable now: looked at again next time
    ++read;
    const rt::LogSuggestion* offer = nullptr;
    const auto known = state.find(record.install_id);
    for (const auto* found : rt::MatchLogSuggestions(text)) {
      const bool offered = known != state.end() && known->second.offered.count(found->id) != 0;
      const bool applies = !offered && SuggestionApplies(c, record, *found);
      Log("log suggestion app=" + std::to_string(record.runtime_number) + " id=" + found->id + " setting=" + found->setting +
          "=" + found->value + (applies ? " offered" : offered ? " not offered: offered before" : " not offered: doesn't apply"));
      if (applies && !offer) offer = found;
    }
    if (offer) {
      // Recorded once its dialog was shown (RecordShownSuggestion): it may wait for the library, or behind another one.
      offered_suggestion_ = OfferedSuggestion{record.install_id, report.changed, offer->id};
      Publish([&, number = record.runtime_number](RuntimeSnapshot& s) { s.setting_suggestions[number] = offer->id; });
      break;
    }
    state[record.install_id].report = report.changed;
  }
  if (rt::SerializeLogSuggestionState(state) != rt::SerializeLogSuggestionState(before)) WriteLogSuggestionState(c, state);
  Log("log suggestions checked reports=" + std::to_string(read) + " ms=" +
      std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
}

void RuntimeHost::RecordShownSuggestion(Composition& c) {
  if (!offered_suggestion_) return;
  auto state = ReadLogSuggestionState(c);
  auto& seen = state[offered_suggestion_->install_id];
  seen.report = offered_suggestion_->report;
  seen.offered.insert(offered_suggestion_->id);
  offered_suggestion_.reset();
  WriteLogSuggestionState(c, state);
}

rt::LogSuggestionState RuntimeHost::ReadLogSuggestionState(Composition& c) {
  const auto bytes = c.storage.Read(kLogSuggestionsFile, 256 * 1024);
  return bytes.ok() ? rt::ParseLogSuggestionState(std::string(bytes.value().begin(), bytes.value().end()))
                    : rt::LogSuggestionState{};
}

void RuntimeHost::WriteLogSuggestionState(Composition& c, const rt::LogSuggestionState& state) {
  const auto text = rt::SerializeLogSuggestionState(state);
  if (const auto written = c.storage.WriteAtomic(kLogSuggestionsFile, Bytes(text.begin(), text.end())); !written.ok())
    Log("log suggestions not saved: " + written.message());
}

void RuntimeHost::LogPlaySettings(Composition& c, const rt::RuntimeInstall& record) {
  const auto* recipe = RecipeOf(c, record);
  if (!recipe) return;
  auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const auto resolved = saved ? RecordPreset(c, &*saved) : std::nullopt;
  static const std::map<std::string, std::string> none;
  rt::EffectiveSettings settings;
  rt::SettingsError error;
  const bool built = rt::BuildEffectiveSettings(*recipe, resolved ? &*resolved : nullptr, saved ? saved->overrides : none,
                                                TitleKit(c, record), &settings, &error);
  Log("play settings app=" + std::to_string(record.runtime_number) + " revision=" +
      std::to_string(saved ? saved->revision : 0) + " preset=" + (resolved ? resolved->id : std::string("-")) + " " +
      (built ? rt::SettingsLogSummary(settings) : std::string("unreadable")));
}

RuntimeHost::OnlineHandoff RuntimeHost::OnlineHandoffFor(Composition& c, const rt::RuntimeInstall& record,
                                                         std::string* invites, bool* verbose, bool* adapters_off,
                                                         bool* launcher) {
  const auto* recipe = RecipeOf(c, record);
  if (!recipe) return OnlineHandoff::kNone;
  auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const auto resolved = saved ? RecordPreset(c, &*saved) : std::nullopt;
  static const std::map<std::string, std::string> none;
  rt::EffectiveSettings settings;
  rt::SettingsError error;
  if (!rt::BuildEffectiveSettings(*recipe, resolved ? &*resolved : nullptr, saved ? saved->overrides : none, TitleKit(c, record),
                                  &settings, &error) ||
      settings.values.at("steam_features").value != "online")
    return OnlineHandoff::kNone;
  // The value the row shows: on a title without notifications (title-notify), Ask and Only show are Off.
  if (invites) *invites = settings.values.at("game_invites").value;
  if (verbose) *verbose = settings.values.at("logging").value == "verbose";
  // The game's own choice about the console's network adapters holds for the Steam host too: it makes them listable
  // (Valve's client needs them for peer-to-peer), unless the game is set to go without them.
  if (adapters_off) {
    const auto& adapters = settings.values.at("network_adapters");
    const auto& environment = settings.values.at("environment");
    *adapters_off = (adapters.available && adapters.value == "off") ||
                    (environment.available && EnvironmentSets(environment.value, "PW_NSIPROXY_DISABLE", "1"));
  }
  // Run launcher or setup publishes its program through a launcher too (RepublishSettings run_launcher_mode), while the
  // saved settings may not say so.
  if (launcher)
    *launcher = rt::StartsThroughLauncher(settings) || (TitleKit(c, record).launcher_mode && !record.setup_program.empty());
  return settings.values.at("steam_sign_in").value == "kept" ? OnlineHandoff::kKept : OnlineHandoff::kAtPlay;
}

bool RuntimeHost::UsesSteamCeg(Composition& c, const rt::RuntimeInstall& record) {
  const auto* recipe = RecipeOf(c, record);
  return (recipe && rt::SummaryHasFact(recipe->detected, "steam-ceg")) ||
         !rt::FindSteamCegExecutables(HostPath(record.install_path).string()).empty();
}

std::optional<bool> RuntimeHost::PublishedSteamCeg(const rt::RuntimeInstall& record) const {
  if (record.default_profile_id.empty()) return std::nullopt;
  const auto path = HostPath(record.data_root) / "library/profiles" / (record.default_profile_id + ".profile");
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  // A profile is at most kProsperoMaxProfileBytes; one larger than this is not Playden's.
  constexpr std::size_t kLimit = 64 * 1024;
  std::string text;
  bool failed = false;
  char chunk[4096];
  for (;;) {
    const auto count = ::read(fd, chunk, sizeof(chunk));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) failed = true;
    if (count <= 0) break;
    text.append(chunk, static_cast<std::size_t>(count));
    if (text.size() > kLimit) { failed = true; break; }
  }
  ::close(fd);
  if (failed) return std::nullopt;
  const auto names = [&text](const char* program) {
    return text.find(std::string("\nprogram = ") + program + "\n") != std::string::npos;
  };
  if (names(rt::kSteamCegHostProgram)) return true;
  if (names(rt::kSteamHostProgram)) return false;
  return std::nullopt;
}

bool RuntimeHost::OnlineSessionStep(Composition& c, const rt::RuntimeInstall& record, bool renewal) {
  const auto began = std::chrono::steady_clock::now();
  const auto prefix = HostPath(record.data_root) / "library/prefixes/game";
  const auto number = std::to_string(record.runtime_number);
  std::string invites;
  bool verbose = false, adapters_off = false, launcher = false;
  const auto handoff = OnlineHandoffFor(c, record, &invites, &verbose, &adapters_off, &launcher);
  if (handoff == OnlineHandoff::kNone) {
    if (!rt::RemoveOnlineSignIn(prefix)) Log("online session app=" + number + " leftover could not be removed");
    rt::SetHostNotify(prefix, false);
    return false;
  }
  // Logging = Verbose: the title shows the Steam host's start, step by step, as notifications.
  if (!rt::SetHostNotify(prefix, verbose)) Log("online session app=" + number + " the steps' notify file could not be set");
  // Read before the batch took the effective-UID hold (the worker loop): the session store takes that hold under its
  // own lock, so reading it here could wait on a sign-in that waits on this batch.
  if (!batch_online_session_loaded_) {
    Log("online session app=" + number + " skipped: the session was not read for this work");
    return false;
  }
  auto session = batch_online_session_;
  if (!session) {
    if (!rt::RemoveOnlineSignIn(prefix)) Log("online session app=" + number + " leftover could not be removed");
    Log("online session app=" + number + " none: not signed in to Steam, the emulator answers alone");
    return false;
  }
  // The Steam app the emulator was set up with (a game from another store may name one in its settings).
  session->app_id = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = snapshot_.steamworks_apps.find(record.runtime_number);
    session->app_id = found != snapshot_.steamworks_apps.end() ? found->second.app_id : 0;
  }
  if (!session->app_id) session->app_id = GameOf(record).steam_app().value_or(0);
  session->keep = handoff == OnlineHandoff::kKept;
  // At each Play through a launcher: the launcher's Steam host leaves the session to the program the launcher starts.
  session->chain = !session->keep && launcher;
  session->invites = invites;
  // The host loads Valve's client only when it is the file Playden installed: the hash from Playden's own record.
  const auto client = SteamClientRecord();
  if (!client) {
    rt::RemoveOnlineSession(prefix);
    steam::ZeroizeSecret(session->refresh_token);
    Log("online session app=" + number + " none: Valve's client is not installed yet (the next Play downloads it)");
    return false;
  }
  // Which of Valve's clients the host loads: the one for the Steam host the title starts. A kept handoff renewed for the
  // account takes it from the title's published profile, which names that host: looking at the programs reads up to
  // 64 of them, seconds for a large game, and the sign-in at each start renews every kept game before the work waiting
  // behind it (#1449). Play, Finish setup and a preparation look at the programs.
  const auto published = renewal ? PublishedSteamCeg(record) : std::nullopt;
  const bool steam_ceg = published ? *published : UsesSteamCeg(c, record);
  if (steam_ceg) {
    if (client->client32_sha256.empty() || client->service_sha256.empty()) {
      rt::RemoveOnlineSession(prefix);
      steam::ZeroizeSecret(session->refresh_token);
      Log("online session app=" + number + " none: Valve's 32-bit CEG client files are missing");
      return false;
    }
    session->client_sha256 = client->client32_sha256;
    session->service_sha256 = client->service_sha256;
  } else {
    session->client_sha256 = client->client64_sha256;
  }
  session->invisible = steam_invisible_.load(std::memory_order_acquire);
  session->notice = steam_online_notice_.load(std::memory_order_acquire);
  session->adapters_off = adapters_off;
  const bool written = rt::WriteOnlineSession(prefix, *session);
  steam::ZeroizeSecret(session->refresh_token);
  Log("online session app=" + number +
      (!written ? " could not be written: the emulator answers alone"
                : session->keep ? " kept for the Home screen"
                : session->chain ? " handed over, for the launcher and the program it starts"
                                 : " handed over") +
      (written ? " invites=" + invites + (session->invisible ? " persona=invisible" : " persona=online") +
                     (session->adapters_off ? " adapters=off" : "") + (session->notice ? " notice=1" : "")
               : std::string()) +
      " client=" + (published ? "published" : "looked-up") + " ms=" +
      std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
  return written;
}

void RuntimeHost::SetSteamInvisible(bool invisible) { steam_invisible_.store(invisible, std::memory_order_release); }
void RuntimeHost::SetSteamOnlineNotice(bool notice) { steam_online_notice_.store(notice, std::memory_order_release); }

void RuntimeHost::SyncOnlineSessions(Composition& c, bool startup) {
  if (startup) PublishSteamClient();
  bool keeps = false;  // a game keeps its sign-in for the Home screen
  bool signed_in = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    signed_in = steam_id_ != 0;
  }
  for (const auto& record : c.repository.Snapshot()) {
    const auto number = std::to_string(record.runtime_number);
    const auto prefix = HostPath(record.data_root) / "library/prefixes/game";
    if (startup && GameOf(record).store == Store::kEpic) (void)rt::RemoveEpicOwnershipToken(prefix);
    // What a Play asked of the bridge once is never for a later start: at startup none is left, kept handoff or not.
    if (bool removed = false; startup && !rt::RemoveOnlineLaunch(prefix, &removed))
      Log("online launch app=" + number + " leftover could not be removed");
    else if (removed)
      Log("online launch app=" + number + " removed at startup");
    if (OnlineHandoffFor(c, record) == OnlineHandoff::kKept) {
      // Kept: the account's current session when it signs in (a renewed token); none after a sign-out, even one an
      // earlier run did not act on. At startup the file stays, tightened, while a session is stored.
      if (startup && startup_online_session_) {
        keeps = true;
        if (rt::OnlineSessionExists(prefix) && !rt::TightenOnlineSession(prefix))
          Log("online session app=" + number + " kept file could not be tightened");
        continue;
      }
      if (signed_in) {
        keeps = true;
        if (rt::OnlineSessionExists(prefix)) OnlineSessionStep(c, record, true);
        continue;
      }
    } else if (!startup && signed_in) {
      continue;  // a handoff Play just wrote is the game's to take
    }
    bool removed = false;
    if (!rt::RemoveOnlineSignIn(prefix, &removed))
      Log("online session app=" + number + " leftover could not be removed");
    else if (removed)
      Log("online session app=" + number + " removed " + (startup ? "at startup" : "after a sign-out"));
  }
  // A bottle kept after an uninstall is out of the records, so it lost its handoff when it was kept (KeepBottle).
  // The client folder's account list goes with the last kept sign-in. Not while signed in after startup: a handoff Play
  // just wrote may be in use.
  if (!keeps && (startup || !signed_in) && !rt::RemoveSteamClientSignIn(SteamClientFolder().string()))
    Log("steam client its saved sign-in could not be removed " + std::string(startup ? "at startup" : "after a sign-out"));
}

void RuntimeHost::OnlineLaunchStep(const rt::RuntimeInstall& record, bool handed, const rt::OnlineLaunch& online) {
  const auto prefix = HostPath(record.data_root) / "library/prefixes/game";
  const auto number = std::to_string(record.runtime_number);
  // An earlier Play's request never carries over, even when this one asks nothing.
  if (bool removed = false; !rt::RemoveOnlineLaunch(prefix, &removed))
    Log("online launch app=" + number + " leftover could not be removed");
  else if (removed)
    Log("online launch app=" + number + " leftover removed");
  // Only beside a handoff: without the session the bridge is not signed in and the game is not Online.
  const auto text = rt::RenderOnlineLaunch(online);
  if (!handed || text.empty()) return;
  std::size_t invites = 0;
  for (std::size_t at = 0; (at = text.find("invite=", at)) != std::string::npos; at += 7) ++invites;
  Log("online launch app=" + number + (rt::WriteOnlineLaunch(prefix, online) ? " written" : " could not be written") +
      " lobby=" + (online.connect_lobby ? "1" : "0") + " invites=" + std::to_string(invites));
}

bool RuntimeHost::HandOverOnline(Composition& c, const rt::RuntimeInstall& record, const rt::OnlineLaunch& online,
                                 const char* when) {
  SettleBottle(c, record, when);
  const bool handed = OnlineSessionStep(c, record);
  OnlineLaunchStep(record, handed, online);
  return handed;
}

// Finish setup quits to Home, where the PS5 adds the game once Playden is gone and the player starts it for the first
// time. Play is what hands an Online game its Steam session, so this quit does it instead, for that game only. Only
// with the settings its title has published: newer ones reach the title at Playden's next start, so until then the
// game runs as published, and a session beside an Offline title would only leave the token in the bottle. A game not
// set to Online is left exactly as it was. An unused handoff goes at Playden's next start (SyncOnlineSessions).
void RuntimeHost::HomeHandoff(Composition& c, std::uint32_t app) {
  const auto number = std::to_string(app);
  std::optional<rt::RuntimeInstall> record;
  for (const auto& candidate : c.repository.Snapshot())
    if (candidate.runtime_number == app) record = candidate;
  if (!record || !AwaitingRegistration(*record)) {
    Log("home handoff app=" + number + " skipped: not waiting for the PS5");
    return;
  }
  if (OnlineHandoffFor(c, *record) == OnlineHandoff::kNone) return;
  const auto saved = config_.settings_record ? config_.settings_record(GameOf(*record)) : std::nullopt;
  if (!saved || saved->revision != record->settings_revision) {
    Log("home handoff app=" + number + " skipped: the title has older settings (revision " +
        std::to_string(record->settings_revision) + ", saved " + (saved ? std::to_string(saved->revision) : "none") + ")");
    return;
  }
  if (!c.launch_journal) return;
  const auto pending = c.launch_journal->LoadPending();
  if (!pending.ok || pending.session) {
    Log("home handoff app=" + number + " skipped: " + (pending.ok ? "a launch is pending" : "the launch record is unreadable"));
    return;
  }
  const bool handed = HandOverOnline(c, *record, {}, "home");
  Log("home handoff app=" + number + (handed ? " handed over" : " no session"));
}

bool RuntimeHost::HandOverForHome(std::uint32_t app, std::chrono::milliseconds limit) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopping_) return false;
  home_handoff_requests_.push_back(app);
  const auto target = ++home_handoffs_requested_;
  wake_.notify_all();
  return published_.wait_for(lock, limit, [&] { return stopping_ || snapshot_.home_handoffs_handled >= target; }) &&
         snapshot_.home_handoffs_handled >= target;
}

void RuntimeHost::DropOnlineSession(const std::filesystem::path& bottle) {
  bool removed = false;
  if (!rt::RemoveOnlineSignIn(bottle / "library/prefixes/game", &removed))
    Log("online session " + bottle.filename().string() + " could not be removed from the kept bottle");
  else if (removed)
    Log("online session " + bottle.filename().string() + " removed: the bottle is kept without its game");
}

namespace {
// Steam Workshop items (#856) for gbe_fork: the items the player turned on, from the bottle's Workshop folder, as
// mods.json in each steam_settings/ the emulator reads in this mode (beside each emulated steam_api DLL, or beside the
// client in the bottle); Playden's mods.json leaves every other one. Never stops the preparation: a problem is logged and
// the game starts with what gbe_fork finds. found: the game's steam_api DLLs (relative). The log line has counts only.
void HandWorkshopItems(const std::filesystem::path& root, const std::string& prefix, std::uint32_t app_id, bool emulate,
                       bool client, const std::vector<std::string>& found, const std::function<void(const std::string&)>& log) {
  // Each steam_settings/ by its path from the folder it is opened from: the game's install root, or the bottle's drive_c.
  std::vector<std::string> game_folders;
  for (const auto& relative : found)
    game_folders.push_back((std::filesystem::path(relative).parent_path() / "steam_settings").string());
  std::sort(game_folders.begin(), game_folders.end());
  game_folders.erase(std::unique(game_folders.begin(), game_folders.end()), game_folders.end());
  const std::string drive = prefix + "/drive_c";
  const std::string client_folder = "playden/steamclient/steam_settings";
  std::vector<rt::WorkshopMod> items;
  const char* state_note = "";
  std::size_t listed = 0;
  if ((emulate || client) && app_id != 0) {
    const auto workshop = playden::steam::WorkshopFolder(prefix);
    struct stat info {};
    if (::lstat(workshop.c_str(), &info) != 0 && errno == ENOENT) {
      // No Workshop folder: this game never had items.
    } else if (const auto state = playden::steam::ReadWorkshopState(workshop, app_id)) {
      // Old-style items (#1319): the emulator serves their one file when the game asks Steam for it.
      const auto files = playden::steam::ReadWorkshopFiles(workshop, app_id).value_or(playden::steam::WorkshopFiles{});
      for (const auto& item : state->items) {
        if (!item.on || item.manifest == 0) continue;  // turned off, or a download that hasn't finished
        ++listed;
        rt::WorkshopMod mod;
        mod.id = item.id;
        mod.title = item.title;
        mod.time_updated = item.time_updated;
        mod.bytes = item.bytes;
        if (const auto file = files.find(item.id); file != files.end()) {
          mod.primary_filename = file->second.name;
          mod.owner = file->second.owner;
          // Dropped when it isn't there; never the item's own file under that name.
          if (file->second.name != playden::steam::kLegacyWorkshopPreviewName)
            mod.preview_filename = playden::steam::kLegacyWorkshopPreviewName;
        }
        items.push_back(std::move(mod));
      }
      items = rt::PresentWorkshopMods(workshop, app_id, std::move(items));
    } else {
      state_note = " state=unreadable";
    }
  }
  std::map<rt::WorkshopModsOutcome, std::size_t> outcomes;
  std::size_t hand_placed = 0;
  const auto real_folder = [](const std::string& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
  };
  // Every folder from the trusted one down is checked by ManagedDirectory, which never follows a link. The game's
  // folders are opened as unowned (a drive that keeps no owners, files put there by FTP), as EmulateSteamworks writes
  // them; the client's as ProvideSteamClient opens them.
  const auto apply = [&](const std::string& trusted, platform::DirectoryPolicy policy, const std::string& folder, bool active) {
    // Only a steam_settings/ the emulator's setup made: a DLL it skipped has none.
    if (active && !real_folder(trusted + "/" + folder)) return;
    const auto result = active ? rt::ApplyWorkshopMods(trusted, policy, folder, app_id, items)
                               : rt::RemoveWorkshopMods(trusted, policy, folder);
    ++outcomes[result.outcome];
    hand_placed += result.hand_placed;
  };
  for (const auto& folder : game_folders) apply(root.string(), platform::DirectoryPolicy::kUnownedTree, folder, emulate);
  apply(drive, platform::DirectoryPolicy::kApprovedTree, client_folder, client);
  outcomes.erase(rt::WorkshopModsOutcome::kNone);
  if (items.empty() && listed == 0 && outcomes.empty() && !*state_note) return;
  std::string line = std::string("workshop mods mode=") + (emulate ? "emulate" : client ? "steamclient" : "none") +
                     " items=" + std::to_string(items.size()) + " missing=" + std::to_string(listed - items.size()) +
                     " hand_placed=" + std::to_string(hand_placed) + state_note;
  const auto named = std::count_if(items.begin(), items.end(), [](const rt::WorkshopMod& mod) { return !mod.primary_filename.empty(); });
  if (named) line += " files=" + std::to_string(named);
  for (const auto& [outcome, count] : outcomes)
    line += std::string(" ") + rt::WorkshopModsOutcomeName(outcome) + "=" + std::to_string(count);
  log(line);
}

// Steam Workshop items (#856) for Valve's client in Online: every item Playden holds in the bottle (turned off or not:
// Steam installs every item the account subscribes to) joins the installed list in the client's appworkshop file, which
// it keeps beside the items only while the game is in the bottle's Steam library (Steam library folder = Steam's
// folder). Without that the client downloads nothing and the game sees none. Never stops the preparation; the log
// line has counts only.
void HandWorkshopItemsToSteam(const std::string& prefix, std::uint32_t app_id, bool steam_library,
                              const std::function<void(const std::string&)>& log) {
  if (app_id == 0) return;
  const auto workshop = playden::steam::WorkshopFolder(prefix);
  struct stat info {};
  if (::lstat(workshop.c_str(), &info) != 0 && errno == ENOENT) return;  // this game never had items
  const auto state = playden::steam::ReadWorkshopState(workshop, app_id);
  if (!state) {
    log("workshop acf=skipped state=unreadable");
    return;
  }
  // Old-style items (#1319) aren't Valve's client's to install: the game fetches them itself (into its own folder), and
  // their version is a UGC handle, not a manifest the client knows.
  const auto files = playden::steam::ReadWorkshopFiles(workshop, app_id).value_or(playden::steam::WorkshopFiles{});
  std::vector<rt::WorkshopMod> held;
  for (const auto& item : state->items) {
    if (item.manifest == 0) continue;  // a download that hasn't finished
    if (files.count(item.id)) continue;
    rt::WorkshopMod mod;
    mod.id = item.id;
    held.push_back(std::move(mod));
  }
  held = rt::PresentWorkshopMods(workshop, app_id, std::move(held));
  if (held.empty()) return;
  if (!steam_library) {
    log("workshop acf=skipped library=playden items=" + std::to_string(held.size()));
    return;
  }
  std::vector<rt::WorkshopAcfItem> items;
  for (const auto& mod : held)
    if (const auto* item = state->Find(mod.id)) items.push_back({item->id, item->bytes, item->time_updated, item->manifest});
  const auto outcome = rt::ApplyAppWorkshopAcf(workshop, app_id, items);
  log(std::string("workshop acf=") + rt::WorkshopAcfOutcomeName(outcome) + " items=" + std::to_string(items.size()));
}
}  // namespace

// The games whose emulator waited for the Steam account (SteamworksStep) get their Steam files now that it is known,
// so a start from the PS5 Home screen runs the emulator too. Only the Steam step runs, and no other game is touched. A
// game that is busy (running, recovering) keeps waiting: the next sign-in or the next game that waits tries it again,
// and Play applies it anyway.
void RuntimeHost::CatchUpSteamworks(Composition& c) {
  const auto waiting = steam_step_waiting_;
  for (const auto& install_id : waiting) {
    // A quit or a kit reload waits for one game at most.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_ || kit_reload_requested_) {
        steam_catch_up_due_ = true;
        return;
      }
    }
    const auto record = c.records.Find(install_id);
    if (!record || record->state != rt::PreparationState::kReady) {
      steam_step_waiting_.erase(install_id);
      continue;
    }
    const auto app = std::to_string(record->runtime_number);
    if (const auto busy = MaintenanceRefusal(c, *record); !busy.empty()) {
      Log("steamworks catch-up app=" + app + " waits: " + busy);
      continue;
    }
    GameFiles files{*record};
    if (!FillGameFiles(c, files, false)) {
      // Play reports the missing recipe or the invalid settings.
      steam_step_waiting_.erase(install_id);
      Log("steamworks catch-up app=" + app + " skipped: the game's settings can't be read");
      continue;
    }
    const auto refused = SteamworksStep(files, true);
    // Signed out meanwhile: the files name the emulator's default account, and the next sign-in tries again.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!steam_id_) {
        steam_step_waiting_.insert(install_id);
        steam_catch_up_due_ = true;
      }
    }
    // A first steamclient write makes the client's folder Wine-style (0700): an open bottle is opened again.
    if (c.installer->OpensBottle(*record) && rt::BottleNeedsOpening(HostPath(record->data_root)))
      SettleBottle(c, *record, "steamworks");
    Log("steamworks catch-up app=" + app + " " + (refused.empty() ? std::string("applied") : "failed: " + refused));
  }
}

// How long a failed ask for a game's Steam Input configuration waits before Play asks again.
constexpr std::chrono::minutes kSteamInputRetryWait{10};

// Steam-file step: the game's steam_api DLLs in the state its "Steam features" setting asks for, emulated
// with its Steam app ID (SteamworksAppFor) and the signed-in account, or the game's own; then the legacy
// steam.dll of a game from before Steamworks.
std::string RuntimeHost::SteamworksStep(const GameFiles& files, bool steam_account_known,
                                        std::uint32_t* other_store_app_id) {
  const auto& record = files.record;
  const auto& root = files.root;
  const auto steam_app = SteamworksAppFor(files);
  const bool other_store = steam_app.source != SteamworksAppView::Source::kStore;
  // An imported folder has no download to verify: a Steam emulator it ships with no backup stays (#1433).
  const bool imported = GameOf(record).store == Store::kLocal;
  if (other_store) {
    const char* source = steam_app.source == SteamworksAppView::Source::kGameFile ? "game-file"
                         : steam_app.source == SteamworksAppView::Source::kSettings ? "settings" : "none";
    Log("steamworks app=" + std::to_string(record.runtime_number) + " steam_app_id=" +
        (steam_app.app_id ? std::to_string(steam_app.app_id) : std::string("-")) + " source=" + source +
        (steam_app.overridden ? " overridden=settings" : ""));
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto found = snapshot_.steamworks_apps.find(record.runtime_number);
      changed = found == snapshot_.steamworks_apps.end() || found->second != steam_app;
    }
    if (changed) Publish([&](RuntimeSnapshot& s) { s.steamworks_apps[record.runtime_number] = steam_app; });
  }
  // Without a Steam app ID there is nothing to emulate: the game keeps its own Steam files.
  const auto& features = files.settings.values.at("steam_features").value;
  // Online runs the Steam host beside the game: the game keeps its own Steam library, which finds Valve's client
  // (runtime/steam_host.h). Online is only chosen on a title that runs it (BuildEffectiveSettings falls back otherwise).
  const bool steam_host = features == "online" && files.settings.helper_process && steam_app.app_id != 0;
  const bool emulate = features == "emulate" && steam_app.app_id != 0;
  // Offline emulation, game's library: the game keeps its own Steam library, and gbe_fork answers it as the Steam client
  // library in the bottle (runtime/steamworks.h kSteamClientFeature).
  const bool client = features == rt::kSteamClientFeature && steam_app.app_id != 0;
  rt::SteamworksResult result;
  rt::SteamworksResult provided;
  std::uint64_t client_steam_id = 0;  // the account the client's registry values name
  bool steam_input_controller = false;  // the emulator reports a Steam Input controller (identity.steam_input_sets)
  // The emulator's files name the signed-in account; before it is known they keep what Play wrote.
  const bool emulator_waits = (emulate || client) && !steam_account_known;
  // A game whose emulator waits gets its Steam files once the account is known (CatchUpSteamworks), not only at Play.
  if (emulator_waits) {
    steam_step_waiting_.insert(record.install_id);
    std::lock_guard<std::mutex> lock(mutex_);
    steam_catch_up_due_ = true;
  } else {
    steam_step_waiting_.erase(record.install_id);
  }
  // Valve's library reads steam_appid.txt from the working folder: each program's own, and the one the chosen program
  // starts in.
  const auto start_folders = [&] {
    std::vector<std::string> folders;
    for (const auto& program : files.programs) folders.push_back(std::filesystem::path(program).parent_path().generic_string());
    if (!record.launch_working_directory.empty()) {
      auto working = record.launch_working_directory;
      std::replace(working.begin(), working.end(), '\\', '/');
      folders.push_back(working);
    } else if (record.launch_in_install_root) {
      folders.emplace_back();
    }
    return folders;
  };
  if (emulator_waits) {
    Log("steamworks app=" + std::to_string(record.runtime_number) + " mode=" + (client ? "steamclient" : "emulate") +
        " waits: the Steam account is not known yet");
  } else if (emulate || client) {
    rt::SteamworksIdentity identity;
    identity.app_id = steam_app.app_id;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      identity.account_name = steam_account_name_;
      identity.steam_id = steam_id_;
    }
    const bool facts = rt::ReadSteamworksFacts(root.string(), &identity);
    if (!facts)
      Log("steamworks app=" + std::to_string(record.runtime_number) + " no download facts: no DLC or depots listed");
    // DLC the account owns that the download didn't record. They stay in the facts, so a start before the
    // next license read (or offline) still has them.
    const auto listed = [](const std::vector<std::uint32_t>& ids, std::uint32_t id) {
      return std::find(ids.begin(), ids.end(), id) != ids.end();
    };
    std::vector<std::uint32_t> added_dlc;
    // DLC turned off at install stays out: the game would look for files that aren't there.
    if (config_.owned_dlc)
      for (const auto dlc : config_.owned_dlc(identity.steam_id, steam_app.app_id))
        if (dlc != steam_app.app_id && !listed(identity.owned_dlc, dlc) && !listed(added_dlc, dlc) &&
            !listed(identity.excluded_dlc, dlc))
          added_dlc.push_back(dlc);
    identity.owned_dlc.insert(identity.owned_dlc.end(), added_dlc.begin(), added_dlc.end());
    // The Source SDK Base apps the account owns: a license read of this account gives the whole list, which
    // replaces the saved one (an app it no longer grants goes). Without one, the saved list stands for the
    // account that saved it; another account gets none, and the saved list is kept for its own account.
    auto saved_apps = identity.owned_apps;
    std::sort(saved_apps.begin(), saved_apps.end());
    const auto saved_account = identity.owned_apps_account;
    bool apps_changed = false;
    // No account (0) has no license read either.
    const auto read = config_.owned_sdk_apps && identity.steam_id ? config_.owned_sdk_apps(identity.steam_id) : std::nullopt;
    if (read) {
      identity.owned_apps.clear();
      for (const auto app : *read)
        if (app != steam_app.app_id && !listed(identity.owned_apps, app)) identity.owned_apps.push_back(app);
      std::sort(identity.owned_apps.begin(), identity.owned_apps.end());
      identity.owned_apps_account = identity.owned_apps.empty() ? 0 : identity.steam_id;
      apps_changed = saved_apps != identity.owned_apps || saved_account != identity.owned_apps_account;
    } else if (identity.owned_apps_account != identity.steam_id) {
      identity.owned_apps.clear();
    }
    if (!added_dlc.empty() || apps_changed) {
      const bool kept = !facts || other_store ||
                        rt::WriteSteamworksFacts(root.string(), identity.depots, identity.owned_dlc, identity.language,
                                                 identity.excluded_dlc, apps_changed ? identity.owned_apps : saved_apps,
                                                 apps_changed ? identity.owned_apps_account : saved_account,
                                                 identity.save_folders);
      const std::string failed = kept ? "" : " facts=write-failed";
      if (!added_dlc.empty()) {
        // Which DLC, so a report shows whether the one the player misses reached the emulator. A game with hundreds of
        // DLC keeps the line short.
        constexpr std::size_t kLoggedDlc = 32;
        std::string ids;
        for (std::size_t i = 0; i < added_dlc.size() && i < kLoggedDlc; ++i)
          ids += (i ? "," : "") + std::to_string(added_dlc[i]);
        if (added_dlc.size() > kLoggedDlc) ids += ",...";
        Log("steamworks app=" + std::to_string(record.runtime_number) + " owned dlc added=" + std::to_string(added_dlc.size()) +
            " total=" + std::to_string(identity.owned_dlc.size()) + " ids=" + ids + failed);
      }
      if (apps_changed) {
        std::string ids;
        for (const auto app : identity.owned_apps) ids += (ids.empty() ? "" : ",") + std::to_string(app);
        Log("steamworks app=" + std::to_string(record.runtime_number) + " owned sdk apps=" + (ids.empty() ? "-" : ids) + failed);
      }
    }
    const auto emulator = config_.steamworks_dir.empty() ? config_.runtime_dir + "/steamworks" : config_.steamworks_dir;
    // A game from another store keeps its folder as it shipped: no steam_appid.txt of Playden's would hide
    // the game's lack of one, so a later app ID in Game settings still reaches the emulator.
    identity.write_game_appid_file = !other_store;
    identity.steam_api_copies = *files.steam_api_copies;
    identity.imported = imported;
    // Game settings › Steam Input: Automatic leaves out a map that loses a stick or trigger, Steam Input keeps it,
    // Game's own gives none. No sets also takes away the files an earlier start wrote.
    const auto& steam_input_setting = files.settings.values.at("steam_input").value;
    const bool keeps_own = steam_input_setting == "auto" && rt::AutomaticKeepsOwnController(steam_app.app_id);
    const std::string steam_input = keeps_own ? "off" : steam_input_setting;
    std::vector<std::string> lost_actions;
    const char* input_source = "game";
    // What Steam says about the game's layout, asked once and kept beside the game: where its manifest is, or, for a
    // game that ships none, the configuration its developer published (#1500).
    std::optional<rt::SteamInputConfigCache> cache;
    if (steam_input != "off" && !other_store) {
      cache = rt::ReadSteamInputConfigCache(root.string());
      const auto failed = steam_input_failed_.find(steam_app.app_id);
      const bool waits = failed != steam_input_failed_.end() &&
                         std::chrono::steady_clock::now() - failed->second < kSteamInputRetryWait;
      // Only for work the player started (Play, Prepare, maintenance), never for background republishing.
      if (rt::SteamInputConfigDue(cache, static_cast<std::int64_t>(std::time(nullptr))) && config_.steam_input_config &&
          redist_work_.downloads && !waits) {
        if (!batch_online_session_) {
          Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input config not asked: " +
              (batch_online_session_loaded_ ? "not signed in to Steam" : "the session was not read for this work"));
        } else {
          std::string detail;
          auto fetched = config_.steam_input_config(steam_app.app_id, *batch_online_session_, cancel_downloads_, &detail);
          if (fetched) {
            fetched->checked = static_cast<std::int64_t>(std::time(nullptr));
            // The install may not have the manifest Steam names (another branch): the configuration kept so far stays
            // for that.
            if (!fetched->manifest_path.empty() && fetched->published_file_id == 0 && cache && cache->published_file_id != 0) {
              fetched->published_file_id = cache->published_file_id;
              fetched->controller_type = cache->controller_type;
              fetched->text = cache->text;
            }
            const bool kept = rt::WriteSteamInputConfigCache(root.string(), *fetched);
            Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input config from steam: " +
                (!fetched->manifest_path.empty() ? "manifest=" + fetched->manifest_path
                 : fetched->published_file_id    ? "file=" + std::to_string(fetched->published_file_id) + " type=" +
                                                    fetched->controller_type
                                                 : std::string("none")) +
                " " + detail + (kept ? "" : " cache=write-failed"));
            cache = std::move(fetched);
            steam_input_failed_.erase(steam_app.app_id);
          } else {
            steam_input_failed_[steam_app.app_id] = std::chrono::steady_clock::now();
            Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input config from steam failed: " +
                detail + (cache ? " kept=1" : ""));
          }
        }
      }
    }
    if (steam_input != "off") {
      bool manifest_found = false;
      auto sets = rt::SteamInputActionSets(root.string(), &lost_actions, steam_input == "on", &manifest_found,
                                           cache ? cache->manifest_path : std::string());
      // A manifest the game ships always wins, even one that converts to none.
      if (!manifest_found && cache && cache->published_file_id != 0) {
        input_source = "steam";
        sets = rt::ConvertSteamInputConfig(cache->text, &lost_actions, steam_input == "on");
      }
      // An imported copy keeps the emulator it ships, and an earlier one takes a stick that moves the mouse for a plain
      // stick.
      if (steam_input != "on" && emulate && imported && rt::SteamInputMovesMouse(sets) &&
          rt::ShipsEarlierEmulator(root.string(), *files.steam_api_copies)) {
        sets.clear();
        lost_actions.assign(1, "mouse sticks (the game's own emulator is older)");
      }
      identity.hide_xinput = !sets.empty() && lost_actions.empty() && !rt::SteamInputGivesXboxInput(sets);
      for (auto& set : sets) identity.steam_input_sets.emplace_back(std::move(set.name), std::move(set.text));
    }
    if (steam_input == "off") {
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input off: " +
          (keeps_own ? "automatic keeps the game's own controller support" : "settings"));
    } else if (!identity.steam_input_sets.empty()) {
      Log("steamworks app=" + std::to_string(record.runtime_number) +
          " steam input action sets=" + std::to_string(identity.steam_input_sets.size()) + " source=" + input_source +
          (lost_actions.empty() ? std::string() : " lost=" + std::to_string(lost_actions.size()) + " kept=settings") +
          (identity.hide_xinput ? " xinput=hidden" : " xinput=shown"));
    } else if (!lost_actions.empty()) {
      std::string lost;
      for (std::size_t i = 0; i < lost_actions.size() && i < 4; ++i) lost += (i ? "," : "") + lost_actions[i];
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input map left out: lost=" +
          std::to_string(lost_actions.size()) + " " + lost + (lost_actions.size() > 4 ? ",..." : ""));
    }
    identity.network = files.settings.values.at("steam_network").value != "offline";
    if (emulate) {
      result = rt::EmulateSteamworks(root.string(), emulator, identity);
      steam_input_controller = result.answers && !identity.steam_input_sets.empty();
    } else {
      // The game's own library goes back in its place; the client and its settings go in the bottle.
      result = rt::RestoreSteamworks(root.string(), rt::RetiredSteamApiSha256(), *files.steam_api_copies, imported);
      client_steam_id = identity.steam_id;
      if (result.ok) provided = rt::ProvideSteamClient(files.prefix, emulator, identity);
      steam_input_controller = provided.ok && !identity.steam_input_sets.empty();
      if (result.ok && !provided.ok) {
        result.ok = false;
        result.message = provided.message;
      }
      // A game from another store has no Steam app of its own to name.
      if (result.ok && !other_store &&
          !rt::WriteSteamAppIdBeside(root.string(), result.found, start_folders(), steam_app.app_id))
        Log("steamworks app=" + std::to_string(record.runtime_number) + " steam_appid.txt could not be written");
    }
  } else {
    result = rt::RestoreSteamworks(root.string(), rt::RetiredSteamApiSha256(), *files.steam_api_copies, imported);
    // A game from another store has no Steam app of its own to name.
    if (steam_host && result.ok && !other_store &&
        !rt::WriteSteamAppIdBeside(root.string(), result.found, start_folders(), steam_app.app_id))
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steam_appid.txt could not be written");
  }
  // Valve's library finds the client through the registry values a running Steam writes. In this mode they name the
  // client in the bottle; in any other they go, or Valve's library would still load it (the Steam host writes its own
  // only once it has a session). A bottle that has no user.reg yet gets them on the next preparation.
  struct stat hive {};
  if (!emulator_waits && result.ok && ::lstat((files.prefix + "/user.reg").c_str(), &hive) == 0) {
    const auto found = client ? std::optional<std::vector<rt::RegistryValue>>(rt::SteamClientRegistryValues(client_steam_id))
                              : rt::SteamClientRegistryRemovalIn(files.prefix);
    const auto values = found.value_or(std::vector<rt::RegistryValue>{});
    std::string reason;
    if (!found) {
      result.ok = false;
      result.message = "Playden could not read the game's registry to check its Steam values.";
    } else if (!values.empty() && !rt::ApplyBottleRegistryValues(values, files.prefix, config_.unix_time(), "user.reg", &reason)) {
      result.ok = false;
      result.message = "Playden could not write the game's Steam registry values: " + reason + ".";
    } else if (!client && !values.empty()) {
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steamclient registry removed=" +
          std::to_string(values.size()));
    }
  }
  // The Steam host's app ID for a game from another store, whose folder gets no steam_appid.txt of Playden's
  // (SteamAppIdStep writes it).
  if (other_store_app_id) *other_store_app_id = steam_host && other_store ? steam_app.app_id : 0;
  // The controller the emulator stands in for, hidden from the game's own SDL while the emulator gives it a Steam Input
  // one, or each press would come twice (#1523). While the emulator waits for the account its files stay as they were,
  // and so does this, unless the game's Environment variables set the variable now: Wine puts the bottle's value over
  // the profile's, so Playden's goes.
  const auto& environment = files.settings.values.at("environment");
  const bool player_sets = environment.available && rt::EnvironmentSetsName(environment.value, rt::kSteamInputHiddenPadsName);
  if ((emulator_waits ? player_sets : result.ok) && ::lstat((files.prefix + "/user.reg").c_str(), &hive) == 0) {
    const auto read_pad = rt::SteamInputPadRegistryValuesIn(steam_input_controller, player_sets, files.prefix);
    const auto pad = read_pad.value_or(std::vector<rt::RegistryValue>{});
    std::string reason;
    if (!read_pad) {
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input pad: registry unreadable");
      if (!emulator_waits) {
        result.ok = false;
        result.message = "Playden could not read the game's registry to check its controller values.";
      }
    } else if (!pad.empty() && !rt::ApplyBottleRegistryValues(pad, files.prefix, config_.unix_time(), "user.reg", &reason)) {
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input pad: registry write failed " + reason);
      if (!emulator_waits) {
        result.ok = false;
        result.message = "Playden could not write the game's controller values: " + reason + ".";
      }
    } else if (!pad.empty()) {
      Log("steamworks app=" + std::to_string(record.runtime_number) + " steam input pad " +
          (pad.front().data.empty() ? "shown to sdl" : "hidden from sdl"));
    }
  }
  if (!emulator_waits) {
    std::string changed;
    for (const auto& path : result.changed) changed += (changed.empty() ? "" : ",") + path;
    std::string skipped;
    for (const auto& path : result.skipped) skipped += (skipped.empty() ? "" : ",") + path;
    std::string shipped;
    for (const auto& path : result.shipped) shipped += (shipped.empty() ? "" : ",") + path;
    Log("steamworks app=" + std::to_string(record.runtime_number) + " mode=" +
        (steam_host ? "steam-host" : emulate ? "emulate" : client ? "steamclient" : "game") +
        ((emulate || client) && files.settings.values.at("steam_network").value == "offline" ? " network=offline" : "") +
        " found=" + std::to_string(result.found.size()) + " changed=" + (changed.empty() ? "-" : changed) +
        (client ? " client=" + std::string(provided.changed.empty() ? "kept" : "written") : std::string()) +
        (skipped.empty() ? std::string() : " copies_skipped=" + skipped) +
        (shipped.empty() ? std::string() : " shipped_emulator=" + shipped) + (result.ok ? std::string() : " failed=" + result.message));
    if (!result.ok) return result.message;
    // The Steam host gives no Steam Input controller either (kSteamOverlayOffOverrides). An imported copy left with the
    // emulator it ships decides for itself, so what the game saved stays.
    game_migrations_.erase(record.install_id);
    if (emulate || result.shipped.empty()) {
      game_migrations_[record.install_id] = {steam_app.app_id, steam_input_controller};
      GameMigrationStep(record);
    }
    const auto log_workshop = [&](const std::string& line) {
      Log("steamworks app=" + std::to_string(record.runtime_number) + " " + line);
    };
    HandWorkshopItems(root, files.prefix, steam_app.app_id, emulate, client, result.found, log_workshop);
    if (steam_host) {
      // As SteamLibraryStep: only a game shown in steamapps\common is in the bottle's Steam library.
      const auto library = files.settings.values.find("steam_library_path");
      const bool steam_library = library != files.settings.values.end() && library->second.available &&
                                 library->second.value == "steam";
      HandWorkshopItemsToSteam(files.prefix, steam_app.app_id, steam_library, log_workshop);
    }
  }
  // A game from before Steamworks (no steam_api DLL) checks for Steam through steam.dll instead
  // (GUN: "Failed to find Steam."); emulation gives it the minimal one, the game's mode takes it away.
  if (!emulator_waits && (!emulate || result.found.empty())) {
    const auto emulator = config_.steamworks_dir.empty() ? config_.runtime_dir + "/steamworks" : config_.steamworks_dir;
    const auto legacy = emulate ? rt::ProvideLegacySteam(root.string(), emulator, files.programs)
                                : rt::RemoveLegacySteam(root.string(), files.programs);
    if (!legacy.changed.empty() || !legacy.ok) {
      std::string added;
      for (const auto& path : legacy.changed) added += (added.empty() ? "" : ",") + path;
      Log("legacy steam app=" + std::to_string(record.runtime_number) + (emulate ? " added=" : " removed=") + added +
          (legacy.ok ? std::string() : " failed=" + legacy.message));
    }
    if (!legacy.ok) return legacy.message;
  }
  return {};
}

// What the game saved for a controller this start doesn't give it (runtime/game_migrations.h), part of the Steam files'
// step so that it follows them when they wait for the account. Logged, never a refusal: the player can still choose the
// controller in the game, and the next Play tries again. Again when kept saves come back, after that step: without one
// this session the files still wait for the account, and the step comes with it.
void RuntimeHost::GameMigrationStep(const rt::RuntimeInstall& record) {
  const auto decided = game_migrations_.find(record.install_id);
  if (decided == game_migrations_.end()) return;
  const auto [steam_app, steam_input] = decided->second;
  const auto migrated = rt::MigrateGameFiles((HostPath(record.data_root) / "library/prefixes/game").string(), steam_app,
                                             steam_input);
  if (migrated.changed.empty() && migrated.failed.empty()) return;
  std::string line = "game migration app=" + std::to_string(record.runtime_number) + " steam_input=" +
                     (steam_input ? "1" : "0") + " files=" + std::to_string(migrated.files) + " changed=" +
                     std::to_string(migrated.changed.size());
  for (const auto& failed : migrated.failed) line += " failed=" + failed;
  Log(line);
}

// Generic step: an Unreal Engine 3 game asks for its EULA through a second program the PS5 cannot start.
std::string RuntimeHost::Ue3EulaStep(const GameFiles& files) {
  const auto& record = files.record;
  const auto eula = rt::AcceptUe3Eula(files.root.string(), files.programs, files.prefix, config_.unix_time());
  if (eula.found)
    Log("ue3 eula app=" + std::to_string(record.runtime_number) + " guid=" + (eula.guid.empty() ? "-" : eula.guid) +
        " written=" + (eula.written ? "1" : "0") + (eula.ok ? std::string() : " failed=" + eula.message));
  if (!eula.ok) return "The game's EULA could not be marked accepted: " + eula.message + ".";
  return {};
}

// Generic step: a Source game with an add-on installer (Left 4 Dead 2) registers .vpk files through a second program
// the PS5 cannot start, and says "Unable to set VPK Association" at every start when that fails (#1329). Logged, never
// a refusal: the notice is all that goes wrong, and the next Play tries again. A bottle not made yet is left for later.
void RuntimeHost::SourceAddonStep(const GameFiles& files) {
  struct stat hive {};
  if (::lstat((files.prefix + "/system.reg").c_str(), &hive) != 0) return;
  const auto install_dir = rt::ProsperoWindowsPath(files.record.install_path);
  const auto addon = rt::RegisterSourceAddonFiles(files.root.string(), files.programs, install_dir.value_or(""), files.prefix,
                                                  config_.unix_time());
  if (addon.written || !addon.ok)
    Log("source addons app=" + std::to_string(files.record.runtime_number) +
        (addon.ok ? std::string(" registered .vpk") : " failed=" + addon.message));
}

// Generic step: Direct3D 12 through vkd3d-proton: its DLLs go into the bottle, where the profile's overrides
// load them.
std::string RuntimeHost::Direct3D12Step(Composition& c, const GameFiles& files) {
  if (!c.kit) return {};
  const auto& record = files.record;
  const auto& settings = files.settings;
  std::string reason;
  if (!rt::ApplyD3D12Library((c.kit->view.root / c.kit->view.runtime.path).string(),
                             (c.kit->view.root / c.kit->view.template_path).string(), files.prefix,
                             settings.vkd3d_proton, &reason)) {
    Log("d3d12 app=" + std::to_string(record.runtime_number) + " vkd3d-proton=" + (settings.vkd3d_proton ? "1" : "0") +
        " failed=" + reason);
    return std::string(settings.vkd3d_proton ? "vkd3d-proton could not be set up: "
                                             : "Wine's Direct3D 12 could not be put back: ") + reason + ".";
  } else if (settings.vkd3d_proton) {
    Log("d3d12 app=" + std::to_string(record.runtime_number) + " vkd3d-proton=1");
  }
  return {};
}

// Generic step: the bottle's Wine Mono path follows the kit's (a bottle copied from a kit under another id names
// that folder). Logged, never a refusal: only .NET programs need it, and the next Play tries again.
void RuntimeHost::KitMonoStep(Composition& c, const rt::RuntimeInstall& record, const char* when) {
  if (!c.kit || record.data_root.empty()) return;
  bool changed = false;
  std::string reason;
  const auto ok = rt::PointBottleAtKitMono((c.kit->view.root / c.kit->view.template_path).string(),
                                           (HostPath(record.data_root) / "library/prefixes/game").string(),
                                           config_.unix_time(), &changed, &reason);
  if (changed || !ok)
    Log(std::string("mono path app=") + std::to_string(record.runtime_number) + " when=" + when +
        (ok ? " pointed at kit " + c.kit->view.kit_id : " failed=" + reason));
}

// Generic step: the bottle's Visual C++ runtime key says the version of the kit's builtin DLLs, which Unreal's root
// launcher checks before it starts the game. Logged, never a refusal: most games never read it, and the next Play
// tries again.
void RuntimeHost::VcRuntimeStep(const GameFiles& files) {
  bool changed = false;
  std::string reason;
  const auto ok = rt::RaiseVcRuntimeVersion(files.prefix, config_.unix_time(), &changed, &reason);
  if (changed || !ok)
    Log("vc runtime app=" + std::to_string(files.record.runtime_number) +
        (ok ? std::string(" version=") + rt::kVcRuntimeVersion : " failed=" + reason));
}

// Generic step: the bottle describes the console's processor under HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor,
// as wineboot would at every Wine start (kit bottles never run it). A game that times with the time-stamp counter
// reads its rate from ~MHz there. Logged, never a refusal: the next Play tries again.
void RuntimeHost::ProcessorStep(const GameFiles& files) {
  if (!config_.processor) return;
  const auto processor = config_.processor();
  if (!processor) return;
  bool changed = false;
  std::string reason;
  const auto ok = rt::DescribeProcessors(files.prefix, *processor, config_.unix_time(), &changed, &reason);
  if (changed || !ok)
    Log("processor app=" + std::to_string(files.record.runtime_number) +
        (ok ? " mhz=" + std::to_string(processor->mhz) + " count=" + std::to_string(processor->count)
            : " failed=" + reason));
}

// Steam-file step: the folders of the game's Steam Cloud saves in the Windows user folder, which its download recorded
// (SteamworksIdentity::save_folders), are made in the bottle when missing, as Steam makes them on Windows before a game
// starts: Leaf It Alone watches its Saves folder at start-up and stops when it isn't there. Logged, never a refusal.
void RuntimeHost::SaveFoldersStep(Composition& c, const GameFiles& files) {
  if (!c.installer) return;
  rt::SteamworksIdentity identity;
  if (!rt::ReadSteamworksFacts(files.root.string(), &identity) || identity.save_folders.empty()) return;
  std::vector<std::string> added, failed;
  c.installer->AddProfileFolders(files.record, identity.save_folders, &added, &failed);
  if (added.empty() && failed.empty()) return;
  std::string line = "save folders app=" + std::to_string(files.record.runtime_number);
  for (const auto& folder : added) line += " added=" + folder;
  for (const auto& folder : failed) line += " failed=" + folder;
  Log(line);
}

// Generic step: vkd3d-proton's variables and the other Windows variables Environment variables lists reach the game
// through the bottle's Environment key. Some change how it draws, so a bottle that exists but cannot take them stops
// the start; one not made yet gets them on the next Play.
std::string RuntimeHost::BottleEnvironmentStep(const GameFiles& files) {
  struct stat hive {};
  std::string reason;
  if (::lstat((files.prefix + "/user.reg").c_str(), &hive) == 0 &&
      !rt::ApplyBottleEnvironment(files.settings, files.prefix, config_.unix_time(), &reason)) {
    Log("bottle environment app=" + std::to_string(files.record.runtime_number) + " failed=" + reason);
    return "The game's environment variables could not be written: " + reason + ".";
  }
  return {};
}

std::string RuntimeHost::SteamAppIdStep(const GameFiles& files, std::uint32_t app_id) {
  // A bottle that has no user.reg yet gets it on the next preparation.
  struct stat hive {};
  if (::lstat((files.prefix + "/user.reg").c_str(), &hive) != 0) return {};
  const auto& environment = files.settings.values.at("environment");
  const auto player_sets = [&](const char* name) {
    return environment.available && rt::EnvironmentSetsName(environment.value, name);
  };
  const std::string app = "steamworks app=" + std::to_string(files.record.runtime_number) + " steam app id";
  const auto values = rt::SteamAppIdRegistryValuesIn(app_id, player_sets(rt::kSteamAppIdName),
                                                     player_sets(rt::kSteamGameIdName), files.prefix);
  if (!values) {
    Log(app + ": registry unreadable");
    return "Playden could not read the game's registry to check its Steam app ID.";
  }
  if (values->empty()) return {};
  std::string reason;
  if (!rt::ApplyBottleRegistryValues(*values, files.prefix, config_.unix_time(), "user.reg", &reason)) {
    Log(app + ": registry write failed " + reason);
    return "Playden could not write the game's Steam app ID: " + reason + ".";
  }
  Log(app + (values->front().data.empty() ? " taken away" : " given to the game"));
  return {};
}

// Steam-file step: registry keys Steam's install script writes on a game's first start (Fallout: New Vegas's
// launcher wants its install path there), and the redistributables those scripts run.
std::string RuntimeHost::InstallScriptsStep(Composition& c, const GameFiles& files) {
  const auto& record = files.record;
  const auto install_dir = rt::ProsperoWindowsPath(record.install_path);
  if (!install_dir) return {};
  // The game's language comes from its download; a game with no facts (imported) gets the English values.
  rt::SteamworksIdentity identity;
  rt::ReadSteamworksFacts(files.root.string(), &identity);
  // A game sold with a CD key: the account's key its download asked Steam for, which the scripts hand the game.
  const auto legacy_key = rt::ReadLegacyKey(files.root.string());
  const auto script = rt::ApplyInstallScripts(files.root.string(), *install_dir, identity.language, files.prefix,
                                              config_.unix_time(), legacy_key ? &*legacy_key : nullptr);
  if (legacy_key || !script.templates.empty())
    Log("install script app=" + std::to_string(record.runtime_number) + " cd_key=" +
        (script.legacy_key ? "registry" : legacy_key ? "unused" : "none") +
        " templates=" + std::to_string(script.templates.size()));
  if (!script.found.empty()) {
    std::string names;
    for (const auto& name : script.found) names += (names.empty() ? "" : ",") + name;
    Log("install script app=" + std::to_string(record.runtime_number) + " found=" + names +
        " values=" + std::to_string(script.values) + " skipped=" + std::to_string(script.skipped.size()) +
        " dropped=" + std::to_string(script.dropped_count) + (script.ok ? std::string() : " failed=" + script.message));
    // Each value left out, so a game that misses one shows why in its report (a few; the count says if there were more).
    constexpr std::size_t kDroppedShown = 8;
    for (std::size_t index = 0; index < script.dropped.size() && index < kDroppedShown; ++index)
      Log("install script app=" + std::to_string(record.runtime_number) + " dropped " + script.dropped[index]);
  }
  if (!script.ok) return "The game's install script could not be applied: " + script.message + ".";
  // The redistributables those scripts run (PhysX and the like): packages Playden can install
  // go into the bottle once; a package that fails is logged and the game still starts.
  // A game that needs PhysX may ship it with no script to say so (an imported folder).
  const auto program_uses_physx = [&files](const std::string& program) {
    return rt::ProgramUsesPhysx(files.root.string(), program);
  };
  const auto uses_physx = std::any_of(files.programs.begin(), files.programs.end(), program_uses_physx);
  // A launcher rarely uses PhysX itself: the program it starts does (Mass Effect 2's MassEffect2.exe and ME2Game.exe).
  // Another program of the folder may be a tool nobody starts, so it only brings in a package the game ships: no
  // download, no notice that PhysX is missing.
  bool folder_uses_physx = uses_physx;
  if (!uses_physx && files.launcher_may_start) {
    const auto others = rt::ListGameExecutables(files.root.string(), kLauncherProgramScanLimit);
    folder_uses_physx = std::any_of(others.begin(), others.end(), program_uses_physx);
  }
  // The installers of a staged publisher are its pack's job.
  std::vector<std::string> publisher_installers;
  if (const auto* game = PublisherOf(c, record))
    if (const auto loaded = c.publishers.find(game->publisher);
        loaded != c.publishers.end() && PublisherTitle(c, *game, record.runtime_number)) {
      const auto& manifest = loaded->second.manifest;
      if (manifest.runtime) publisher_installers = manifest.runtime->installers;
      publisher_installers.insert(publisher_installers.end(), manifest.covered_installers.begin(),
                                  manifest.covered_installers.end());
    }
  // A package being installed shows on the game's page as the rest of its setup does: words and a percentage.
  const auto number = record.runtime_number;
  bool shown = false;
  const auto progress = [&](const std::string& name, std::size_t done, std::size_t total) {
    if (!shown) {
      shown = true;
      const bool physx = rt::RedistIsPhysx(name);
      Publish([&](RuntimeSnapshot& s) { s.play_progress[number] = physx ? kPlayInstallingPhysx : kPlayInstallingComponent; });
    }
    ReportWork(done, total);
  };
  const auto progress_done = [&] {
    if (!shown) return;
    shown = false;
    ClearWork();
    Publish([&](RuntimeSnapshot& s) { s.play_progress.erase(number); });
  };
  const auto redist = rt::InstallRedistributables(files.root.string(), *install_dir, files.prefix, config_.unix_time(),
                                                  folder_uses_physx, progress, publisher_installers);
  progress_done();
  // Names and reasons come from the game's files: one line each, whatever they hold.
  const auto field = [](std::string text) {
    if (text.size() > 240) text.resize(240);
    for (auto& value : text)
      if (static_cast<unsigned char>(value) < 0x20 || value == 0x7f) value = '?';
    return text;
  };
  const auto log_outcomes = [&](const rt::RedistInstallResult& installed) {
    for (const auto& outcome : installed.outcomes)
      if (outcome.result != "already" && outcome.result != "covered")
        Log("redist app=" + std::to_string(record.runtime_number) + " script=" + field(outcome.script) + " name=" +
            field(outcome.name) + " result=" + outcome.result + " detail=" + field(outcome.detail) +
            (outcome.files ? " files=" + std::to_string(outcome.files) : std::string()));
  };
  log_outcomes(redist);
  if (GameOf(record).store == Store::kGog) GogRedistStep(files, *install_dir, progress, log_outcomes);
  if (GameOf(record).store == Store::kEpic) EpicRedistStep(files, *install_dir, progress, log_outcomes);
  progress_done();
  // A program still without the PhysX engine it was built for once the game's own packages are in (none, or a setup
  // program the console can't run): NVIDIA's package from Steam's shared depot, when one has that engine.
  if (uses_physx && config_.shared_redist) {
    if (const auto missing = rt::MissingPhysxEngine(files.root.string(), files.programs, files.prefix, program_uses_physx)) {
      const auto line = "redist app=" + std::to_string(number) + " physx engine=" + (missing->empty() ? "unknown" : *missing);
      const auto package = rt::SteamPhysxFor(*missing);
      if (!package) {
        Log(line + " skipped: no Steam package has it");
      } else {
        const auto from = line + " depot " + std::to_string(package->depot);
        bool downloaded = false, not_downloaded = false;
        std::string why;
        const auto file = SharedRedistFile(package->depot, package->package, kPlayDownloadingPhysx, &downloaded, &not_downloaded, &why);
        if (file.empty()) {
          Log(from + " skipped: " + why);
        } else {
          const auto began = std::chrono::steady_clock::now();
          const auto outcome = rt::InstallPhysxPackage(file, "PhysX", files.prefix, config_.unix_time(), progress);
          progress_done();
          const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
          Log(from + " result=" + outcome.result + (downloaded ? " downloaded" : " kept") + " detail=" + outcome.detail +
              (outcome.files ? " files=" + std::to_string(outcome.files) : std::string()) + " ms=" + std::to_string(ms));
        }
      }
    }
  }
  if (redist.physx_missing) Log("redist app=" + std::to_string(record.runtime_number) + " physx needed, no package in the game folder");
  // Still without the engine the game was built for, and a package added to its folder would be found: say which.
  std::optional<std::string> physx_needed;
  if (redist.physx_searched)
    physx_needed = rt::MissingPhysxEngine(files.root.string(), files.programs, files.prefix, program_uses_physx);
  if (physx_needed) Log("redist app=" + std::to_string(number) + " physx engine missing version=" + (physx_needed->empty() ? "unknown" : *physx_needed));
  // Kept in the bottle: the game's page says it again after Playden restarts, before the next Play checks.
  if (!rt::RecordPhysxNeeded(files.prefix, physx_needed)) Log("redist app=" + std::to_string(number) + " physx note not saved");
  Publish([&](RuntimeSnapshot& s) {
    if (physx_needed) s.physx_needed[number] = *physx_needed;
    else s.physx_needed.erase(number);
  });
  return {};
}

// GOG step: the setRegistry values of each installed product's goggame-<id>.script, written into the bottle before
// every start, as Galaxy writes them at install: `{app}` is the game folder as Wine sees it, so a move is followed.
// HKLM Software keys go to both registry views, as for Steam's scripts. It runs after RecipeRegistryStep: a value the
// recipe sets (user.reg) is the recipe's and is left alone, and a value an earlier recipe set and RecipeRegistryStep
// just removed gets the script's again in the same start. An unchanged hive is not written, and a hive the bottle
// doesn't have yet gets its values on the next start. A hive that can't be written refuses the start, as for Steam's
// scripts.
std::string RuntimeHost::GogRegistryStep(const GameFiles& files) {
  const auto& record = files.record;
  if (GameOf(record).store != Store::kGog) return {};
  const auto windows_app = rt::ProsperoWindowsPath(record.install_path);
  if (!windows_app) return {};
  const auto& install_dir = *windows_app;
  const auto installed = installs::ReadInstallRecord((files.root / installs::kInstallRecordName).string());
  if (!installed || !installed->gog) return {};  // GogScriptStep says so
  const auto root = files.root.string();
  std::vector<rt::RegistryValue> machine, user;
  std::size_t scripts = 0, values = 0, skipped = 0, recipe = 0;
  for (const auto product : installed->gog->products) {
    const auto path = gog::FindScriptFile(root, product);
    const auto script = path ? gog::ReadScript(*path) : std::nullopt;  // an unreadable one: GogScriptStep says so
    if (!script) continue;
    gog::ScriptContext context;
    context.game_root = root;
    context.product = std::to_string(product);
    context.gog_language = installed->gog->language;
    context.windows_app = install_dir;
    std::size_t left_out = 0;
    const auto settings = gog::PlanRegistry(*script, context, &left_out);
    if (settings.empty() && left_out == 0) continue;
    ++scripts;
    skipped += left_out;
    // Registry names match ignoring ASCII case.
    const auto same = [](const std::string& a, const std::string& b) {
      const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
      return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return lower(x) == lower(y); });
    };
    for (const auto& setting : settings) {
      const auto owned_by_recipe = [&](const std::string& key) {
        if (setting.machine || !files.recipe) return false;
        return std::any_of(files.recipe->registry.begin(), files.recipe->registry.end(), [&](const rt::RegistryValue& value) {
          return value.default_value == setting.default_value && same(value.key, key) && same(value.name, setting.name);
        });
      };
      std::string data;
      if (setting.type == gog::RegistrySetting::Type::kDword) {
        char text[16];
        std::snprintf(text, sizeof(text), "dword:%08lx", std::strtoul(setting.data.c_str(), nullptr, 10));
        data = text;
      } else {
        data = rt::RegistryString(setting.data);
      }
      bool counted = false;
      for (const auto& key : rt::InstallScriptKeys(setting.machine, setting.key)) {
        if (owned_by_recipe(key)) {
          if (!counted) ++recipe;
          counted = true;
          continue;
        }
        // A later action's value replaces an earlier one's, across products too.
        rt::SetRegistryValue(setting.machine ? &machine : &user, {key, setting.name, data, setting.default_value});
      }
      if (!counted) ++values;
    }
  }
  if (scripts == 0) return {};
  std::string failure;
  for (const auto& [hive, list] : {std::pair<const char*, const std::vector<rt::RegistryValue>*>{"system.reg", &machine},
                                   std::pair<const char*, const std::vector<rt::RegistryValue>*>{"user.reg", &user}}) {
    struct stat info {};
    if (list->empty() || ::lstat((files.prefix + "/" + hive).c_str(), &info) != 0) continue;
    std::string reason;
    if (!rt::ApplyBottleRegistryValues(*list, files.prefix, config_.unix_time(), hive, &reason)) {
      failure = reason;
      break;
    }
  }
  Log("gog registry app=" + std::to_string(record.runtime_number) + " values=" + std::to_string(values) +
      " skipped=" + std::to_string(skipped) + (recipe ? " recipe=" + std::to_string(recipe) : std::string()) +
      (failure.empty() ? std::string() : " failed=" + failure));
  if (!failure.empty()) return "The game's install script could not be applied: " + failure + ".";
  return {};
}

// The language an EA game Playden installed was downloaded in (its install record's locale, such as fr_FR): what its
// registry Locale and the EA pack's ${locale} say, so the game starts in it (#1502). "" for any other game, and for
// a record whose locale isn't a plain language code.
static std::string EaInstallLocale(const installs::InstalledRecord& installed) {
  if (!installed.ea) return {};
  const auto& locale = installed.ea->locale;
  const bool plain = locale.size() <= 16 && std::all_of(locale.begin(), locale.end(), [](unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
  });
  return plain ? locale : std::string();
}

// EA step: what EA's installer (Touchup) writes into the registry at install, which Playden doesn't run: the game's key
// from its installerdata.xml (ea::TouchupRegistryFor) with its folder as Wine sees it, so a move is followed, and the
// language the install record holds, so the game starts in the language installed. Both registry views. Only a game
// Playden installed (its record has `ea`). A manifest without a key (older builds such as Dead Space 2) falls back to
// the key its __Installer/Touchup.dat names (ea::TouchupDataRegistryFor), with the other values that file writes the
// game's folder to; with neither, nothing is written. An
// unchanged hive is not written, and one the bottle doesn't have yet gets the values on the next start. A hive that
// can't be written refuses the start.
std::string RuntimeHost::EaRegistryStep(const GameFiles& files) {
  const auto& record = files.record;
  if (GameOf(record).store != Store::kEa) return {};
  const auto windows_app = rt::ProsperoWindowsPath(record.install_path);
  if (!windows_app) return {};
  const auto installed = installs::ReadInstallRecord((files.root / installs::kInstallRecordName).string());
  if (!installed || !installed->ea) return {};
  const auto locale = EaInstallLocale(*installed);
  std::string xml;
  {
    const auto path = ea::InstallManifestPath(files.root.string());
    FILE* in = path ? std::fopen(path->c_str(), "rb") : nullptr;
    if (!in) return {};
    xml.resize(ea::kMaxInstallManifestBytes + 1);
    xml.resize(std::fread(xml.data(), 1, xml.size(), in));
    std::fclose(in);
  }
  ea::InstallManifest manifest;
  if (!ea::ParseInstallManifest(xml, &manifest)) {
    Log("ea registry app=" + std::to_string(record.runtime_number) + " manifest=refused");
    return {};
  }
  auto touchup = ea::TouchupRegistryFor(manifest, locale, *windows_app);
  std::string from;
  if (touchup.key.empty()) {
    // Its manifest names no registry key (older manifests): Touchup's own data may.
    const auto path = ea::TouchupDataPath(files.root.string());
    FILE* in = path ? std::fopen(path->c_str(), "rb") : nullptr;
    if (in) {
      std::string data(ea::kMaxTouchupDataBytes + 1, '\0');
      data.resize(std::fread(data.data(), 1, data.size(), in));
      std::fclose(in);
      touchup = ea::TouchupDataRegistryFor(data, locale, *windows_app);
      from = " key=touchup";
    }
  }
  if (touchup.key.empty()) {
    // Neither names one: its language reaches it another way, such as the pack.
    Log("ea registry app=" + std::to_string(record.runtime_number) + " key=none");
    return {};
  }
  std::vector<rt::RegistryValue> machine;
  for (const auto& [name, data] : touchup.values)
    for (const auto& key : rt::InstallScriptKeys(true, touchup.key))
      rt::SetRegistryValue(&machine, {key, name, rt::RegistryString(data), false});
  struct stat info {};
  std::string failure, reason;
  if (::lstat((files.prefix + "/system.reg").c_str(), &info) == 0 &&
      !rt::ApplyBottleRegistryValues(machine, files.prefix, config_.unix_time(), "system.reg", &reason))
    failure = reason;
  Log("ea registry app=" + std::to_string(record.runtime_number) + from + " values=" + std::to_string(touchup.values.size()) +
      " locale=" + (locale.empty() ? std::string("none") : locale) +
      (failure.empty() ? std::string() : " failed=" + failure));
  if (!failure.empty()) return "The EA game's registry values could not be written: " + failure + ".";
  return {};
}

// Publisher step: the machine registry values a publisher's pack names (stage manifest "registry"), at every Play, for
// a game the pack lists: Ubisoft Connect's loader finds its SDK DLL through HKLM Software\Ubisoft\Launcher InstallDir.
// Both registry views, as for an install script's HKLM keys.
std::string RuntimeHost::PublisherRegistryStep(Composition& c, const GameFiles& files) {
  const auto& record = files.record;
  const auto* game = PublisherOf(c, record);
  if (!game) return {};
  const auto loaded = c.publishers.find(game->publisher);
  if (loaded == c.publishers.end() || loaded->second.manifest.registry.empty() ||
      !PublisherTitle(c, *game, record.runtime_number))
    return {};
  // The title folder as the game sees it: the install root's Windows path and the folder below it.
  const auto folder = std::filesystem::path(game->title_folder).lexically_relative(HostPath(record.install_path));
  const auto root = rt::ProsperoWindowsPath(record.install_path);
  if (!root || folder.empty() || folder.generic_string().rfind("..", 0) == 0)
    return "The " + PublisherDisplayName(game->publisher) + " registry values can't name the game's folder.";
  std::string windows = *root;
  for (const auto& part : folder)
    if (part != ".") windows += "\\" + part.string();
  std::vector<rt::PublisherRegistryValue> values;
  std::string reason;
  if (!rt::ExpandPublisherRegistry(loaded->second.manifest, windows, &values, &reason))
    return "The " + PublisherDisplayName(game->publisher) + " registry values could not be made: " + reason + ".";
  std::vector<rt::RegistryValue> machine;
  for (const auto& value : values)
    for (const auto& key : rt::InstallScriptKeys(true, value.key))
      rt::SetRegistryValue(&machine, {key, value.name, rt::RegistryString(value.value), false});
  struct stat info {};
  std::string failure;
  if (::lstat((files.prefix + "/system.reg").c_str(), &info) != 0)
    failure = "the bottle has no system.reg";
  else if (!rt::ApplyBottleRegistryValues(machine, files.prefix, config_.unix_time(), "system.reg", &reason))
    failure = reason;
  Log("publisher registry app=" + std::to_string(record.runtime_number) + " values=" + std::to_string(machine.size()) +
      (failure.empty() ? std::string() : " failed=" + failure));
  if (!failure.empty())
    return "The " + PublisherDisplayName(game->publisher) + " registry values could not be written: " + failure + ".";
  return {};
}

// GOG step: the redistributables a GOG build names, downloaded into .playden-gog/redist/ with the game (its
// redist.list says which program runs each, with which arguments). Installed into the bottle as a Steam script's are,
// and a Burn bundle's Windows Installer packages too (.NET desktop runtimes); what Wine provides is skipped. Only the
// game folder is read, so it works signed out and offline. A package that fails is logged and the game still starts.
void RuntimeHost::GogRedistStep(const GameFiles& files, const std::string& install_dir, const rt::RedistProgress& progress,
                                const std::function<void(const rt::RedistInstallResult&)>& log) {
  const auto list = gog::ReadRedistList(files.root.string());
  // No list is an install with no redistributables (or one from before Playden downloaded them): nothing to say.
  if (list.status == gog::RedistList::Status::kMissing) return;
  if (list.status != gog::RedistList::Status::kOk) {
    Log("gog redist app=" + std::to_string(files.record.runtime_number) + " list=refused");
    return;
  }
  auto base = install_dir;
  while (!base.empty() && base.back() == '\\') base.pop_back();
  // What the list says Play can't run (no package, no program, unusable arguments) is logged as not run.
  rt::RedistInstallResult skipped;
  std::vector<rt::RedistEntry> entries;
  for (const auto& entry : list.entries) {
    if (!entry.package) {
      skipped.outcomes.push_back({"gog", entry.id, "not-run", gog::RedistSkipName(entry.skip), 0});
      continue;
    }
    auto program = entry.program;
    std::replace(program.begin(), program.end(), '/', '\\');
    entries.push_back(rt::RedistEntry{entry.id, base + "\\" + program, entry.arguments, ""});
  }
  if (!entries.empty())
    log(rt::InstallRedistEntries(files.root.string(), install_dir, files.prefix, config_.unix_time(), entries, "gog",
                                 /*burn_bundles=*/true, progress));
  log(skipped);
}

void RuntimeHost::EpicRedistStep(const GameFiles& files, const std::string& install_dir,
                                 const rt::RedistProgress& progress,
                                 const std::function<void(const rt::RedistInstallResult&)>& log) {
  const auto installed = installs::ReadInstallRecord((files.root / installs::kInstallRecordName).string());
  if (!installed || !installed->epic || installed->epic->prereq_path.empty()) return;
  auto base = install_dir;
  while (!base.empty() && base.back() == '\\') base.pop_back();
  auto program = installed->epic->prereq_path;
  std::replace(program.begin(), program.end(), '/', '\\');
  const std::string name = installed->epic->prereq_name.empty() ? "epic-prereq" : installed->epic->prereq_name;
  std::vector<rt::RedistEntry> entries{rt::RedistEntry{name, base + "\\" + program, installed->epic->prereq_args, ""}};
  log(rt::InstallRedistEntries(files.root.string(), install_dir, files.prefix, config_.unix_time(), entries, "epic",
                               /*burn_bundles=*/true, progress));
}

bool RuntimeHost::EpicSignIn(Composition& c, const rt::RuntimeInstall& record, const std::string& setup_program,
                             const rt::EffectiveSettings* settings) {
  if (GameOf(record).store != Store::kEpic || !setup_program.empty()) return false;
  // One publication's profile and its config follow one answer, whenever the settings are read in between.
  if (epic_sign_in_pin_ && epic_sign_in_pin_->active) {
    const auto pinned = epic_sign_in_pin_->decided.find(record.runtime_number);
    if (pinned != epic_sign_in_pin_->decided.end()) return pinned->second;
  }
  rt::EffectiveSettings read;
  if (!settings) {
    // Settings that can't be read leave the row at Automatic: publication reports them.
    if (const auto* recipe = RecipeOf(c, record)) {
      auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
      const auto resolved = saved ? RecordPreset(c, &*saved) : std::nullopt;
      static const std::map<std::string, std::string> none;
      rt::SettingsError error;
      if (rt::BuildEffectiveSettings(*recipe, resolved ? &*resolved : nullptr, saved ? saved->overrides : none,
                                     TitleKit(c, record), &read, &error))
        settings = &read;
    }
  }
  std::string sign_in = "auto";
  if (settings)
    if (const auto row = settings->values.find("epic_sign_in"); row != settings->values.end() && row->second.available)
      sign_in = row->second.value;
  const auto root = HostPath(record.install_path);
  const auto installed = installs::ReadInstallRecord((root / installs::kInstallRecordName).string());
  // Without the install record, Epic's launcher is named: EpicLaunchStep says what is wrong.
  const bool offline = installed && installed->epic && installed->epic->can_run_offline;
  const bool token = !installed || !installed->epic || installed->epic->ownership_token;
  auto program = record.launch_path;
  std::replace(program.begin(), program.end(), '\\', '/');
  // A recipe's entry may be called "game" too: a program Epic lists is Epic's own, whatever its entry.
  bool listed = false;
  if (installed)
    for (auto launch : installed->launches) {
      std::replace(launch.executable.begin(), launch.executable.end(), '\\', '/');
      listed = listed || std::equal(launch.executable.begin(), launch.executable.end(), program.begin(), program.end(),
                                    [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    }
  // The answer holds while the program and the build stay the same: an update (a new manifest) reads it again.
  const std::string manifest = installed && installed->epic ? installed->epic->manifest_sha1 : std::string();
  const auto uses_epic_services = [&] {
    const auto path = (root / program).string();
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) return true;
    const auto seen = epic_services_seen_.find(path);
    if (seen != epic_services_seen_.end() && seen->second.size == static_cast<std::uintmax_t>(info.st_size) &&
        seen->second.changed == static_cast<std::int64_t>(info.st_mtime) && seen->second.manifest == manifest)
      return seen->second.uses;
    const bool uses = rt::UsesEpicServices(root.string(), program);
    epic_services_seen_[path] = {static_cast<std::uintmax_t>(info.st_size), static_cast<std::int64_t>(info.st_mtime),
                                 manifest, uses};
    Log("epic launch app=" + std::to_string(record.runtime_number) + " program=" + program +
        " epic_services=" + (uses ? "1" : "0"));
    return uses;
  };
  const bool given = rt::EpicSignInGiven(sign_in, record.launch_entry_id == rt::kProgramEntryId,
                                         record.launch_entry_id == rt::kGameEntryId && !listed, offline, token,
                                         uses_epic_services);
  if (epic_sign_in_pin_ && epic_sign_in_pin_->active) epic_sign_in_pin_->decided[record.runtime_number] = given;
  return given;
}

// While a publication runs, EpicSignIn answers each game once (RuntimeHost::epic_sign_in_pin_).
struct RuntimeHost::EpicSignInPinScope {
  RuntimeHost& host;
  bool outer;
  explicit EpicSignInPinScope(RuntimeHost& owner) : host(owner) {
    if (!host.epic_sign_in_pin_) host.epic_sign_in_pin_.emplace();
    outer = !host.epic_sign_in_pin_->active;
    host.epic_sign_in_pin_->active = true;
  }
  ~EpicSignInPinScope() {
    if (!outer) return;
    host.epic_sign_in_pin_->active = false;
    host.epic_sign_in_pin_->decided.clear();
  }
  EpicSignInPinScope(const EpicSignInPinScope&) = delete;
  EpicSignInPinScope& operator=(const EpicSignInPinScope&) = delete;
};

void RuntimeHost::EpicLauncherTarget(Composition& c, const rt::RuntimeInstall& record, const std::string& setup_program,
                                     rt::ProfileTarget* target) {
  if (!target) return;
  if (!EpicSignIn(c, record, setup_program)) {
    target->epic_launcher_executable.clear();
    return;
  }
  target->epic_launcher_executable = rt::kEpicLauncherRelativePath;
}

std::string RuntimeHost::EpicLaunchStep(const GameFiles& files, const rt::KitCapabilities& kit,
                                        const std::string& setup_program) {
  const auto& record = files.record;
  if (GameOf(record).store != Store::kEpic) return {};
  // A launcher, setup or alternate program, and one set to start without Epic's sign-in (EpicSignIn), starts without
  // Epic's launcher, so it never gets Epic's arguments. The game's own launch config stays: the title keeps starting
  // epic-launch.exe from Home until another publication commits, which may never happen if this one is refused.
  if (!files.epic_sign_in) {
    if (setup_program.empty())
      Log("epic launch app=" + std::to_string(record.runtime_number) + " entry=" + record.launch_entry_id +
          " sign_in=0");
    (void)rt::RemoveEpicOwnershipToken(files.prefix);
    return {};
  }
  if (!kit.launcher_mode) {
    return "This version of the runtime kit can't start Epic games from Home. Update to the new runtime kit.";
  }
  const auto installed = installs::ReadInstallRecord((files.root / installs::kInstallRecordName).string());
  if (!installed || !installed->epic) {
    return "Playden could not read this Epic game's install record; repair or reinstall the game.";
  }
  if (!files.settings.launch) return {};
  const auto working = rt::LaunchWorkingFolder(*files.settings.launch);
  if (!working) return "The game's working folder is not inside its install folder.";
  // The profile names epic-launch.exe, so its checks don't see the game's own program: epic-launch.exe joins the game
  // folder and the program into a path that must fit Windows' 260 characters, as a profile's would.
  if (("Z:" + record.install_path + "/" + files.settings.launch->executable).size() >= PW_APP_PATH_CAPACITY ||
      ("Z:" + record.install_path + "/" + *working).size() >= PW_APP_PATH_CAPACITY) {
    return "This game's program path is too long to start on the PS5.";
  }

  if (!config_.runtime_dir.empty()) {
    const auto source_exe = std::filesystem::path(config_.runtime_dir) / "epic-launch/epic-launch.exe";
    std::string stage_reason;
    if (!rt::StageEpicLauncher(source_exe, files.root, &stage_reason)) {
      Log("epic launch app=" + std::to_string(record.runtime_number) + " stage=failed detail=" + stage_reason);
      return "Playden could not prepare Epic's launcher helper: " + stage_reason + ".";
    }
  }

  // Convert user_root (publisher_account_root on PS5, or state_root in tests) to its console path, then Z:\ path.
  const std::filesystem::path raw_user_root =
      config_.publisher_account_root.empty() ? config_.state_root : config_.publisher_account_root;
  std::string console_user_root = raw_user_root.generic_string();
  if (!config_.host_namespace_prefix.empty()) {
    const std::string ns = config_.host_namespace_prefix.generic_string();
    if (!ns.empty() && console_user_root.rfind(ns + "/", 0) == 0) {
      console_user_root.erase(0, ns.size());
    }
  }
  const auto session_win = rt::ProsperoWindowsPath(console_user_root + "/epic/session");
  const auto config_win = rt::ProsperoWindowsPath(console_user_root + "/epic/client-config");
  if (!session_win) {
    return "Playden could not map Epic's session path for Wine.";
  }

  rt::EpicLaunchSpec spec;
  spec.executable_rel = files.settings.launch->executable;
  spec.working_directory_rel = *working;
  spec.arguments = files.settings.arguments;
  spec.app_name = installed->epic->app_name;
  spec.namespace_id = installed->epic->namespace_id;
  spec.catalog_item_id = installed->epic->catalog_item_id;
  spec.deployment_id = installed->epic->deployment_id;
  spec.locale = rt::EpicLocaleForSteamLanguage(installed->language);
  spec.session_path = *session_win;
  if (config_win) spec.config_path = *config_win;
  spec.installed_account_id = installed->epic->installed_account_id;
  spec.selected_dlc = installed->epic->selected_dlc;
  spec.can_run_offline = installed->epic->can_run_offline;
  spec.ownership_token = installed->epic->ownership_token;

  // The publication's registry list is the profile program's (epic-launch.exe) and the title checks exactly that, so
  // the real game program's Windows Version is a bottle value Playden writes beside it.
  std::optional<rt::RegistryValue> windows_version;
  if (const auto version_it = files.settings.values.find("windows_version");
      version_it != files.settings.values.end() && version_it->second.available) {
    auto game_exe = files.settings.launch->executable;
    std::replace(game_exe.begin(), game_exe.end(), '\\', '/');
    const auto slash = game_exe.rfind('/');
    if (slash != std::string::npos) game_exe.erase(0, slash + 1);
    std::string lower_exe = game_exe;
    for (char& c : lower_exe) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (!game_exe.empty() && lower_exe != "epic-launch.exe") {
      const std::string data = version_it->second.value == "win10" ? std::string() : "\"" + version_it->second.value + "\"";
      windows_version = rt::RegistryValue{"Software\\Wine\\AppDefaults\\" + game_exe, "Version", data};
    }
  }

  std::string write_reason;
  if (epic_launch_deferred_) {
    // A publication follows: Home keeps starting what the install record names until it commits.
    if (!rt::StageEpicLaunchConfig(files.prefix, spec, &write_reason)) {
      Log("epic launch app=" + std::to_string(record.runtime_number) + " stage=failed detail=" + write_reason);
      return "Playden could not write Epic's launch configuration: " + write_reason + ".";
    }
    pending_epic_launch_ = PendingEpicLaunch{record.runtime_number, files.prefix, windows_version};
    Log("epic launch app=" + std::to_string(record.runtime_number) + " staged=1 offline=" +
        (spec.can_run_offline ? "1" : "0") + " ovt=" + (spec.ownership_token ? "1" : "0"));
    return {};
  }
  if (!rt::WriteEpicLaunchConfig(files.prefix, spec, &write_reason)) {
    Log("epic launch app=" + std::to_string(record.runtime_number) + " config=failed detail=" + write_reason);
    return "Playden could not write Epic's launch configuration: " + write_reason + ".";
  }
  pending_epic_launch_ = PendingEpicLaunch{record.runtime_number, files.prefix, windows_version};
  CommitPendingEpicLaunch();
  Log("epic launch app=" + std::to_string(record.runtime_number) + " ready=1 offline=" +
      (spec.can_run_offline ? "1" : "0") + " ovt=" + (spec.ownership_token ? "1" : "0"));
  return {};
}

void RuntimeHost::CommitPendingEpicLaunch() {
  if (!pending_epic_launch_) return;
  const auto pending = std::move(*pending_epic_launch_);
  pending_epic_launch_.reset();
  const auto app = std::to_string(pending.runtime_number);
  std::string reason;
  switch (rt::CommitStagedEpicLaunchConfig(pending.prefix, &reason)) {
    case rt::EpicLaunchCommit::kCommitted: Log("epic launch app=" + app + " committed=1"); break;
    // Home may keep starting the earlier program until the next preparation puts this one in place.
    case rt::EpicLaunchCommit::kFailed: Log("epic launch app=" + app + " committed=failed detail=" + reason); break;
    case rt::EpicLaunchCommit::kNothingStaged: break;
  }
  struct stat user_hive {};
  if (pending.windows_version && ::lstat((pending.prefix + "/user.reg").c_str(), &user_hive) == 0) {
    std::string reg_reason;
    if (!rt::ApplyBottleRegistryValues({*pending.windows_version}, pending.prefix, config_.unix_time(), "user.reg",
                                       &reg_reason))
      Log("epic launch app=" + app + " windows_version=failed detail=" + reg_reason);
  }
}

void RuntimeHost::DropPendingEpicLaunch() {
  if (!pending_epic_launch_) return;
  if (rt::DropStagedEpicLaunchConfig(pending_epic_launch_->prefix))
    Log("epic launch app=" + std::to_string(pending_epic_launch_->runtime_number) + " staged=dropped");
  pending_epic_launch_.reset();
}

// Sets what MfcStep may do for the work in its scope (RedistWork), and puts the default back after it.
struct RuntimeHost::RedistWorkScope {
  RedistWork& work;
  RedistWorkScope(RedistWork& target, bool downloads, std::optional<std::uint32_t> play_app = std::nullopt)
      : work(target) {
    work = RedistWork{downloads, play_app, {}};
  }
  ~RedistWorkScope() { work = RedistWork{}; }
  RedistWorkScope(const RedistWorkScope&) = delete;
  RedistWorkScope& operator=(const RedistWorkScope&) = delete;
};

std::string RuntimeHost::SharedRedistFile(std::uint32_t depot, const std::string& name, const char* progress_text,
                                          bool* downloaded, bool* not_downloaded, std::string* why) {
  using Status = RuntimeHostConfig::SharedDepot::Status;
  const auto began = std::chrono::steady_clock::now();
  const auto depot_name = "depot " + std::to_string(depot);
  const auto key = "steam-" + std::to_string(depot);
  const auto failed = redist_download_failed_.find(key);
  const bool waits = failed != redist_download_failed_.end() && began - failed->second < config_.redist_retry_wait;
  *downloaded = false;
  *not_downloaded = false;
  auto got = config_.shared_redist(depot, name, nullptr, cancel_downloads_);
  if (got.status == Status::kNotCached && redist_work_.downloads && !waits && !cancel_downloads_) {
    // The session the worker read before its hold; none (not signed in) leaves only what else there is.
    if (batch_online_session_) {
      if (redist_work_.play_app) Publish([&](RuntimeSnapshot& s) { s.play_progress[*redist_work_.play_app] = progress_text; });
      got = config_.shared_redist(depot, name, &*batch_online_session_, cancel_downloads_);
      if (redist_work_.play_app) Publish([&](RuntimeSnapshot& s) { s.play_progress.erase(*redist_work_.play_app); });
    } else {
      got.status = Status::kUnavailable;
      got.detail = batch_online_session_loaded_ ? "not signed in to Steam" : "the session was not read for this work";
    }
    if (got.status == Status::kReady) redist_download_failed_.erase(key);
    else if (got.status != Status::kNotCached) redist_download_failed_[key] = std::chrono::steady_clock::now();
  }
  if (got.status == Status::kReady) {
    *downloaded = got.downloaded;
    return got.file;
  }
  *not_downloaded = true;
  if (got.status == Status::kNotCached)
    *why = depot_name + (waits ? " download failed " +
                                     std::to_string(std::chrono::duration_cast<std::chrono::seconds>(began - failed->second).count()) +
                                     " s ago"
                         : redist_work_.downloads ? std::string(" not downloaded")
                                                  : std::string(" waits for Play"));
  else
    *why = depot_name + " " +
           (got.status == Status::kRefused ? "refused" : got.status == Status::kUnavailable ? "unavailable" : "failed") +
           (got.detail.empty() ? std::string() : ": " + got.detail);
  return {};
}

// Generic step: Microsoft's MFC for a game whose files import it (Wine has none; a Unity plugin of Moonlighter's
// stops the game without it), downloaded once per console and installed into the bottle once. It comes from Steam's
// shared depot of that Visual C++ version (config_.shared_redist), else from Microsoft's pinned download where
// Playden has one (MFC 14, and MFC 8 for x86). An upgrade, not a condition: a failed download or install is logged,
// the game still starts, and the next Play tries again. Only work the player started downloads (redist_work_);
// start-up and other background work install from a kept copy or leave it for Play.
void RuntimeHost::MfcStep(const GameFiles& files) {
  const auto app = std::to_string(files.record.runtime_number);
  struct stat hive {};
  if (::lstat((files.prefix + "/system.reg").c_str(), &hive) != 0) return;  // the bottle comes later
  // Paths come from the game's files: one line each, whatever they hold.
  const auto field = [](std::string text) {
    if (text.size() > 240) text.resize(240);
    for (auto& value : text)
      if (static_cast<unsigned char>(value) < 0x20 || value == 0x7f) value = '?';
    return text;
  };
  const auto redist_for = [&](const std::string& architecture, const std::string& mfc) -> const rt::VcRedist* {
    for (const auto& candidate : config_.vc_redists)
      if (candidate.architecture == architecture && candidate.mfc == mfc) return &candidate;
    return nullptr;
  };
  const auto split = [](const std::string& kind) {
    const auto dash = kind.find('-');
    return dash == std::string::npos ? std::make_pair(kind, std::string())
                                     : std::make_pair(kind.substr(0, dash), kind.substr(dash + 1));
  };
  const auto installed = [&](const std::string& kind) {
    const auto [architecture, mfc] = split(kind);
    return rt::MfcInstalledFrom(files.prefix, mfc, architecture, config_.vc_redists);
  };
  // The latest scan stands while the game's files are the ones it read, or while everything it found is
  // installed and the files can't be told apart (a folder without Playden's file list); otherwise the folder is
  // walked again. An update the fingerprint shows is walked again even then: it may bring a program needing another
  // MFC (a game with MFC 14 installed gaining one that imports MFC 8).
  const auto fingerprint = rt::GameFilesFingerprint(files.root.string());
  auto scan = rt::ReadMfcScan(files.prefix);
  const bool changed = scan && !fingerprint.empty() && !scan->fingerprint.empty() && scan->fingerprint != fingerprint;
  const bool reuse = scan && !changed && ((!fingerprint.empty() && scan->fingerprint == fingerprint) ||
                              (!scan->programs.empty() && std::all_of(scan->programs.begin(), scan->programs.end(),
                                                                      [&](const auto& found) { return installed(found.first); })));
  if (!reuse) {
    const auto began = std::chrono::steady_clock::now();
    const auto found = rt::FindMfcImports(files.root.string());
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    std::string kinds;
    for (const auto& [kind, program] : found.programs) kinds += " " + kind + "=" + field(program);
    Log("mfc scan app=" + app + " programs=" + std::to_string(found.programs_read) + " folders=" + std::to_string(found.folders) +
        " ms=" + std::to_string(ms) + (found.truncated ? " stopped early" : "") + (kinds.empty() ? " none" : kinds));
    scan = rt::MfcScanRecord{fingerprint, found.programs};
    if (!rt::WriteMfcScan(files.prefix, *scan)) Log("mfc scan app=" + app + " could not be kept in the bottle");
  }
  const auto cache = HostPath(config_.package_paths.console_data_root + "/playden/redist").string();
  const auto progress = [&](bool on) {
    if (!redist_work_.play_app) return;
    if (on) Publish([&](RuntimeSnapshot& s) { s.play_progress[*redist_work_.play_app] = kPlayDownloadingMfc; });
    else Publish([&](RuntimeSnapshot& s) { s.play_progress.erase(*redist_work_.play_app); });
  };
  for (const auto& [kind, program] : scan->programs) {
    const auto [architecture, mfc] = split(kind);
    if (mfc.empty() || installed(kind)) continue;
    const auto line = "mfc upgrade app=" + app + " arch=" + architecture + " mfc=" + mfc + " program=" + field(program);
    const auto began = std::chrono::steady_clock::now();
    const auto seconds_since = [&](std::chrono::steady_clock::time_point then) {
      return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(began - then).count());
    };
    // Steam's shared depot first. Why it didn't install, for the log; whether that was the download.
    std::string steam_why;
    bool steam_not_downloaded = false;
    if (const auto shared = rt::SteamVcRedistFor(mfc); shared && config_.shared_redist) {
      const auto depot_name = "depot " + std::to_string(shared->depot);
      bool downloaded = false;
      const auto file = SharedRedistFile(shared->depot, architecture == "x64" ? shared->x64_program : shared->x86_program,
                                         kPlayDownloadingMfc, &downloaded, &steam_not_downloaded, &steam_why);
      if (!file.empty()) {
        const auto result = rt::InstallMfcFromProgram(file, mfc, architecture, files.prefix, config_.unix_time());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
        if (result.result == "already") continue;
        if (result.result == "installed") {
          Log(line + " installed files=" + std::to_string(result.files) + " from=steam " + depot_name +
              (downloaded ? " downloaded" : " kept") + " ms=" + std::to_string(ms));
          continue;
        }
        steam_why = depot_name + ": " + result.detail;
      }
    }
    // Microsoft's pinned download, where Playden has one.
    const auto* redist = redist_for(architecture, mfc);
    if (!redist) {
      Log(line + " skipped: " + (steam_why.empty() ? std::string("no redistributable for it") : steam_why));
      if (redist_work_.play_app && !steam_why.empty())
        redist_work_.notice = steam_not_downloaded ? kPlayMfcNotDownloaded : kPlayMfcNotInstalled;
      continue;
    }
    if (!steam_why.empty()) Log(line + " steam " + steam_why + "; Microsoft's download instead");
    // A download that failed a moment ago (the same preparation, or a Play right after) isn't tried again yet;
    // a kept copy still installs.
    const auto failed = redist_download_failed_.find(redist->sha256);
    const bool waits = failed != redist_download_failed_.end() && began - failed->second < config_.redist_retry_wait;
    const bool downloads = redist_work_.downloads && !waits && config_.fetch_range;
    bool shown = false;
    rt::RangeFetch fetch;
    if (downloads)
      fetch = [&](const std::string& url, std::uint64_t offset, std::uint64_t length, std::string* error) -> std::optional<std::string> {
        if (cancel_downloads_) {
          *error = "Playden is closing";
          return std::nullopt;
        }
        if (!shown) {
          shown = true;
          progress(true);
        }
        return config_.fetch_range(url, offset, length, cancel_downloads_, error);
      };
    const auto result = rt::InstallMfcRuntime(*redist, cache, files.prefix, fetch, config_.unix_time());
    if (shown) progress(false);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    if (result.result == "already") continue;
    if (result.result == "installed") {
      redist_download_failed_.erase(redist->sha256);
      Log(line + " installed files=" + std::to_string(result.files) + " from=" + result.source + " ms=" + std::to_string(ms) +
          (result.cache_problem.empty() ? std::string() : " not kept: " + result.cache_problem));
      continue;
    }
    if (result.download_failed) redist_download_failed_[redist->sha256] = std::chrono::steady_clock::now();
    const bool not_downloaded = !fetch && !waits;  // no kept copy, and this work doesn't download
    if (not_downloaded)
      Log(line + " waits for Play: " + (redist_work_.downloads ? std::string("Playden can't download here")
                                                                 : std::string("start-up and background work don't download")));
    else if (waits && !result.download_failed)
      Log(line + " skipped: its download failed " + seconds_since(failed->second) + " s ago; it is tried again from " +
          std::to_string(config_.redist_retry_wait.count()) + " s");
    else
      Log(line + " skipped: " + result.detail);
    if (redist_work_.play_app)
      redist_work_.notice = result.download_failed || waits || not_downloaded ? kPlayMfcNotDownloaded : kPlayMfcNotInstalled;
  }
}

std::filesystem::path RuntimeHost::SteamClientFolder() const {
  return HostPath(config_.package_paths.console_data_root + "/playden/steam-client/client");
}

void RuntimeHost::SteamLibraryStep(Composition& c, const GameFiles& files) {
  const auto& features = files.settings.values.at("steam_features").value;
  if (features != "online" || !files.settings.helper_process || !SteamClientRecord()) return;
  // Only a game shown in steamapps\common (Steam library folder = Steam's folder) is in the bottle's Steam library.
  if (const auto library = files.settings.values.find("steam_library_path");
      library == files.settings.values.end() || !library->second.available || library->second.value != "steam")
    return;
  const auto folder = SteamLibraryFolder(TitleKit(c, files.record), files.record);
  if (folder.empty()) return;
  const auto app = std::to_string(files.record.runtime_number);
  std::string client = std::string("Z:") + rt::kSteamClientFolder;
  std::replace(client.begin(), client.end(), '/', '\\');
  const bool listed = rt::WriteSteamLibraryFolders(SteamClientFolder(), client);
  const auto record = installs::ReadInstallRecord((std::filesystem::path(files.root) / installs::kInstallRecordName).string());
  if (!record) {
    Log("steam library app=" + app + " listed=" + (listed ? "1" : "0") + " manifest skipped: no install record");
    return;
  }
  rt::SteamAppManifest manifest;
  manifest.app_id = files.record.runtime_number;
  manifest.name = files.recipe ? files.recipe->name : std::string();
  // A recipe Playden made from the PS5 title's name may carry its store suffix (TitleStoreSuffix); Steam's name doesn't.
  if (constexpr std::string_view suffix = " (Steam)";
      manifest.name.size() > suffix.size() && manifest.name.compare(manifest.name.size() - suffix.size(), suffix.size(), suffix) == 0)
    manifest.name.resize(manifest.name.size() - suffix.size());
  manifest.install_dir = folder;
  manifest.last_updated = config_.unix_time ? config_.unix_time() : 0;
  manifest.record = *record;
  const auto ceg_exes = rt::FindSteamCegExecutables(files.root);
  const bool steam_ceg = !ceg_exes.empty() || (files.recipe && rt::SummaryHasFact(files.recipe->detected, "steam-ceg"));
  if (!ceg_exes.empty()) {
    for (auto path : ceg_exes) {
      std::replace(path.begin(), path.end(), '/', '\\');
      manifest.check_guids.push_back(std::move(path));
    }
  } else if (steam_ceg && files.recipe) {
    std::set<std::string> seen;
    for (const auto& entry : files.recipe->launch_entries) {
      if (entry.executable.empty()) continue;
      std::string path = entry.executable;
      std::replace(path.begin(), path.end(), '/', '\\');
      std::string lower = path;
      std::transform(lower.begin(), lower.end(), lower.begin(),
                     [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
      if (seen.insert(lower).second) manifest.check_guids.push_back(std::move(path));
    }
  }
  const bool mui = !steam_ceg || rt::EnsureSteamCegBottleFolders(files.prefix);
  const bool written = rt::WriteSteamAppManifest(files.prefix, manifest.app_id, rt::SteamAppManifestText(manifest));
  Log("steam library app=" + app + " folder=" + folder + " listed=" + (listed ? "1" : "0") +
      " manifest=" + (written ? "1" : "0") + " depots=" + std::to_string(record->depots.size()) +
      (steam_ceg ? " ceg=1 mui=" + std::string(mui ? "1" : "0") + " checkguids=" + std::to_string(manifest.check_guids.size())
                 : std::string()));
}

// Playden's own record of the client it installed, in its private state:
// "<version> <steamclient64.dll SHA-256> <steamclient.dll SHA-256> <SteamService.dll SHA-256>".
// The client folder is open to everyone; the record isn't. It counts only while that version is installed there.
std::optional<RuntimeHost::InstalledSteamClient> RuntimeHost::SteamClientRecord() const {
  const auto installed = rt::SteamClientInstalled(SteamClientFolder().string(), rt::kSteamHostSha256, rt::kSteamCegHostSha256);
  if (!installed) return std::nullopt;
  FILE* file = std::fopen((config_.state_root / kSteamClientRecord).c_str(), "r");
  if (!file) return std::nullopt;
  char line[320] = {};
  const bool read = std::fgets(line, sizeof line, file) != nullptr;
  std::fclose(file);
  if (!read) return std::nullopt;
  std::string text(line);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  std::vector<std::string> fields;
  for (std::size_t at = 0; at <= text.size();) {
    const auto space = text.find(' ', at);
    const auto end = space == std::string::npos ? text.size() : space;
    fields.push_back(text.substr(at, end - at));
    if (space == std::string::npos) break;
    at = space + 1;
  }
  const auto valid_optional_hash = [](const std::string& field) { return field == "-" || field.size() == 64; };
  if (fields.size() != 4 || fields[0] != *installed || fields[1].size() != 64 ||
      !valid_optional_hash(fields[2]) || !valid_optional_hash(fields[3]))
    return std::nullopt;
  return InstalledSteamClient{std::move(fields[0]), std::move(fields[1]),
                              fields[2] == "-" ? std::string() : std::move(fields[2]),
                              fields[3] == "-" ? std::string() : std::move(fields[3])};
}

bool RuntimeHost::SaveSteamClientRecord(const InstalledSteamClient& client) {
  const auto path = config_.state_root / kSteamClientRecord;
  const auto temporary = path.string() + ".playden-partial";
  const std::string text = client.version + " " + client.client64_sha256 + " " +
                           (client.client32_sha256.empty() ? std::string("-") : client.client32_sha256) + " " +
                           (client.service_sha256.empty() ? std::string("-") : client.service_sha256) + "\n";
  const int out = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (out < 0) return false;
  (void)fchmod(out, 0666);  // open to FTP whatever the umask (#868)
  const bool ok = write(out, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && fsync(out) == 0;
  close(out);
  if (!ok || std::rename(temporary.c_str(), path.c_str()) != 0) {
    unlink(temporary.c_str());
    return false;
  }
  return true;
}

void RuntimeHost::PublishSteamClient() {
  const auto client = SteamClientRecord();
  Publish([&](RuntimeSnapshot& s) {
    s.steam_client_version = client ? client->version : std::string();
    s.steam_client_folder = SteamClientFolder().string();
  });
}

void RuntimeHost::SteamClientStep(const GameFiles& files) {
  const auto& features = files.settings.values.at("steam_features").value;
  if (features != "online" || !files.settings.helper_process) return;
  const auto app = std::to_string(files.record.runtime_number);
  const auto folder = SteamClientFolder().string();
  // The client's own saved sign-in stays only for a game that keeps its sign-in for the Home screen: the account list
  // in its folder, and the token in the game's bottle. Removed first, whatever the install below does; the host does
  // not sign in from one it finds for a game that is not kept (tools/steam-host).
  const auto& sign_in = files.settings.values.at("steam_sign_in");
  if (!(sign_in.available && sign_in.value == "kept")) {
    const bool list = rt::RemoveSteamClientSignIn(folder);
    const bool token = rt::RemoveSteamClientBottleSignIn(HostPath(files.record.data_root) / "library/prefixes/game");
    if (!list || !token) Log("steam client app=" + app + " its saved sign-in could not be removed");
  }
  const bool downloads = redist_work_.downloads && config_.fetch_range;
  const auto recorded = SteamClientRecord();
  // Valve's current client, from its manifest, at a Play (downloads on). Without it (no network, or settings applied
  // outside a Play) the installed client stays.
  std::optional<rt::SteamClientManifest> manifest;
  std::string reason = "not downloaded yet";
  if (downloads && config_.fetch_text) {
    if (const auto text = config_.fetch_text(std::string(rt::kSteamClientCdn) + rt::kSteamClientManifest, 64 * 1024,
                                             cancel_downloads_, &reason)) {
      manifest = rt::ParseSteamClientManifest(*text);
      if (!manifest) reason = "Valve's client manifest could not be read";
    }
  }
  if (!manifest || (recorded && recorded->version == manifest->version)) {
    if (recorded) {
      if (!manifest && downloads) Log("steam client app=" + app + " version=" + recorded->version + " kept: " + reason);
    } else {
      Log("steam client app=" + app + (downloads ? " skipped: " + reason : std::string(" waits for Play: ") + reason));
      if (redist_work_.play_app) redist_work_.notice = kPlaySteamClientNotDownloaded;
    }
    PublishSteamClient();
    return;
  }
  bool shown = false;
  rt::RangeFetch fetch = [&](const std::string& url, std::uint64_t offset, std::uint64_t length,
                             std::string* error) -> std::optional<std::string> {
    if (cancel_downloads_) {
      *error = "Playden is closing";
      return std::nullopt;
    }
    if (redist_work_.play_app && !shown) {
      shown = true;
      Publish([&](RuntimeSnapshot& s) { s.play_progress[*redist_work_.play_app] = kPlayDownloadingSteamClient; });
    }
    return config_.fetch_range(url, offset, length, cancel_downloads_, error);
  };
  const auto began = std::chrono::steady_clock::now();
  // Without Playden's record of the installed client it is put in again: the record is what the host checks against.
  const auto result = rt::InstallSteamClient(folder, config_.runtime_dir + "/steam-host/steam.exe", fetch, *manifest,
                                             /*replace=*/!recorded, rt::kSteamHostSha256, rt::kSteamCegHostSha256);
  if (shown) Publish([&](RuntimeSnapshot& s) { s.play_progress.erase(*redist_work_.play_app); });
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
  const InstalledSteamClient next{result.version, result.client_dll_sha256, result.client32_dll_sha256,
                                  result.service_dll_sha256};
  if (result.result == "installed" && !SaveSteamClientRecord(next)) {
    Log("steam client app=" + app + " installed version=" + result.version + " but its record could not be saved");
  } else if (result.result == "installed") {
    Log("steam client app=" + app + " installed version=" + result.version +
        (recorded ? " (was " + recorded->version + ")" : "") +
        " files=" + std::to_string(result.files) + " ms=" + std::to_string(ms));
  } else if (result.result != "already") {
    Log("steam client app=" + app + " version=" + manifest->version + " skipped: " + result.detail +
        (recorded && SteamClientRecord() ? "; keeps version=" + recorded->version : std::string()));
    if (redist_work_.play_app && !SteamClientRecord()) redist_work_.notice = kPlaySteamClientNotDownloaded;
  }
  PublishSteamClient();
}

// Generic step: registry values the recipe carries (docs/community-recipes.md), written the way an install
// script's are. What was written is tracked per install (runtime::RecipeRegistryState in the private runtime
// state), so another recipe (a switch, or Playden's own after a community recipe) first removes the values the
// earlier one wrote that it doesn't set; the game's own values are never touched, and a value the recipe owns is
// written again even when the game changed it. Each run reconciles the bottle with the file, so an interrupted
// switch finishes on the next preparation.
std::string RuntimeHost::RecipeRegistryStep(Composition& c, const GameFiles& files) {
  const auto file = RecipeRegistryFile(files.record.install_id);
  std::optional<rt::RecipeRegistryState> previous;
  if (const auto bytes = c.storage.Read(file, 64 * 1024); bytes.ok()) {
    rt::RecipeRegistryState tracked;
    std::string reason;
    if (rt::ParseRecipeRegistryState(std::string(bytes.value().begin(), bytes.value().end()), &tracked, &reason))
      previous = std::move(tracked);
    else
      Log("recipe registry state unreadable install=" + files.record.install_id + " " + reason);
  }
  rt::RecipeRegistryState next;
  const auto values = rt::RecipeRegistryTransition(previous ? &*previous : nullptr, *files.recipe, &next);
  if (values.empty() && !previous) return {};
  // Tracked first, with everything the bottle may hold once the values are in: an interruption leaves a
  // superset tracked, never a bottle holding values the file doesn't list.
  if (!values.empty()) {
    const auto interim = rt::SerializeRecipeRegistryState(rt::RecipeRegistryInterim(previous ? &*previous : nullptr, next));
    const auto noted = c.storage.WriteAtomic(file, Bytes(interim.begin(), interim.end()));
    if (!noted.ok()) {
      Log("recipe registry state write failed install=" + files.record.install_id + " " + noted.message());
      return "The recipe's registry values could not be recorded: " + noted.message() + ".";
    }
  }
  std::string reason;
  const bool ok = values.empty() || rt::ApplyBottleRegistryValues(values, files.prefix, config_.unix_time(), "user.reg", &reason);
  std::size_t removed = 0;
  for (const auto& value : values) removed += value.data.empty();
  Log("recipe registry app=" + std::to_string(files.record.runtime_number) + " recipe=" + files.recipe->id +
      " values=" + std::to_string(values.size() - removed) + " removed=" + std::to_string(removed) +
      (previous ? " after=" + previous->recipe_id : std::string()) + (ok ? std::string() : " failed=" + reason));
  if (!ok) return "The recipe's registry values could not be applied: " + reason + ".";
  // The final file (just the recipe's own values) is written once the values are in.
  if (next.values.empty()) {
    c.storage.Remove(file);
    c.registry_revisions.erase(files.record.install_id);
    return {};
  }
  const auto text = rt::SerializeRecipeRegistryState(next);
  const auto written = c.storage.WriteAtomic(file, Bytes(text.begin(), text.end()));
  if (!written.ok()) {
    Log("recipe registry state write failed install=" + files.record.install_id + " " + written.message());
    return "The recipe's registry values could not be recorded: " + written.message() + ".";
  }
  if (next.revision.empty()) c.registry_revisions.erase(files.record.install_id);
  else c.registry_revisions[files.record.install_id] = next.revision;
  return {};
}

// Generic step: values the recipe puts in the game's own INI files (docs/community-recipes.md), only where the key
// is missing or empty, for a setting the game's launcher would write before starting the game.
std::string RuntimeHost::RecipeIniStep(const GameFiles& files) {
  if (!files.ini || files.ini->empty()) return {};
  const auto& ini = *files.ini;
  const auto applied = rt::ApplyRecipeIniValues(files.root.string(), ini);
  std::string changed, skipped;
  for (const auto& file : applied.changed) changed += (changed.empty() ? "" : ",") + file;
  for (const auto& file : applied.skipped) skipped += (skipped.empty() ? "" : ",") + file;
  Log("recipe ini app=" + std::to_string(files.record.runtime_number) + " values=" + std::to_string(ini.size()) +
      " changed=" + (changed.empty() ? "-" : changed) + (skipped.empty() ? std::string() : " skipped=" + skipped) +
      (applied.ok ? std::string() : " failed=" + applied.message));
  return applied.ok ? std::string() : applied.message;
}

// UNCHARTED: Legacy of Thieves Collection saves the GPU's device ID in its game folder's screeninfo.cfg. When the one
// DXGI reports at start differs, it asks in a Windows box, before its first frame, whether to reset its graphics
// settings; the box takes no controller input, so the game never gets past it (#1298). On the PS5 the ID changes with
// Playden, not with the GPU: Reported graphics card = Intel reports kIntelReportedDeviceId, runtime kits before 0.36
// reported 0, and later ones kRadvDeviceId. Before each start the saved ID becomes the one this start reports, and
// the player's settings stay. Logged, never a refusal: the box is all that goes wrong, and the next Play tries again.
// A Play that publishes new settings runs the preparation steps before the publication writes dxvk.conf, so it runs
// this again once the publication has committed (SavedGpuIdAfterPublish).
void RuntimeHost::SavedGpuIdStep(const GameFiles& files) {
  SyncSavedGpuId(files.record, files.root, files.settings, files.kit);
}

void RuntimeHost::SavedGpuIdAfterPublish(Composition& c, const rt::RuntimeInstall& record) {
  const auto* recipe = RecipeOf(c, record);
  if (!recipe) return;
  auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const auto resolved = saved ? RecordPreset(c, &*saved) : std::nullopt;
  static const std::map<std::string, std::string> none;
  rt::EffectiveSettings settings;
  rt::SettingsError error;
  const auto kit = TitleKit(c, record);
  if (!rt::BuildEffectiveSettings(*recipe, resolved ? &*resolved : nullptr, saved ? saved->overrides : none, kit,
                                  &settings, &error))
    return;
  SyncSavedGpuId(record, HostPath(record.install_path), settings, kit);
}

void RuntimeHost::SyncSavedGpuId(const rt::RuntimeInstall& record, const std::filesystem::path& root,
                                 const rt::EffectiveSettings& settings, const rt::KitCapabilities& kit) {
  struct SavedGpuIdFile {
    std::uint32_t steam_app;
    const char* path;
    const char* key;
  };
  static constexpr SavedGpuIdFile kFiles[] = {{1659420, "Uncharted4_data/screeninfo.cfg", "DeviceId"}};
  if (GameOf(record).store != Store::kSteam) return;
  const auto entry = std::find_if(std::begin(kFiles), std::end(kFiles),
                                  [&](const SavedGpuIdFile& item) { return item.steam_app == record.runtime_number; });
  if (entry == std::end(kFiles)) return;
  // The dxvk.conf this start reads, as published: a copy that hasn't been republished since its recipe changed (the
  // Intel one wrote 56a0 there) still reports what its file says.
  std::string dxvk_config;
  const auto config = root / WorkingFolder(record.launch_working_directory, record.launch_path,
                                                 record.launch_in_install_root) / "dxvk.conf";
  if (const int fd = ::open(config.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC); fd >= 0) {
    char chunk[4096];
    for (ssize_t count; dxvk_config.size() < 64 * 1024 && (count = ::read(fd, chunk, sizeof(chunk))) > 0;)
      dxvk_config.append(chunk, static_cast<std::size_t>(count));
    ::close(fd);
  }
  const auto device = rt::ReportedGpuDeviceId(settings, dxvk_config, kit.amd_ags);
  if (!device) return;
  const auto saved = rt::ReplaceGameFileValue(root.string(), entry->path, entry->key, *device);
  if (saved.changed || !saved.ok)
    Log("saved gpu id app=" + std::to_string(record.runtime_number) + " " + entry->path + " " + saved.previous + " -> " +
        *device + (saved.ok ? std::string() : " failed=" + saved.message));
}

// GOG step: the setIni and folder steps of each installed product's goggame-<id>.script, before every start, as the
// install ran them. `{app}` is the game folder as Wine sees it (the console path, which a move changes: ScummVM's game
// `path`). The script's copies ran once at install and never again: they could overwrite the player's files. A
// failure is logged and never stops the start.
void RuntimeHost::GogScriptStep(const GameFiles& files) {
  const auto& record = files.record;
  if (GameOf(record).store != Store::kGog) return;
  const auto app = "gog script app=" + std::to_string(record.runtime_number);
  const auto root = files.root.string();
  const auto installed = installs::ReadInstallRecord((files.root / installs::kInstallRecordName).string());
  if (!installed || !installed->gog) {
    Log(app + " failed=the install record has no GOG build");
    return;
  }
  const auto windows_app = rt::ProsperoWindowsPath(record.install_path);
  if (!windows_app) {
    Log(app + " failed=the game folder has no Windows path");
    return;
  }
  std::size_t scripts = 0, ini = 0, changed = 0, skipped = 0, failed = 0;
  std::string failure;
  for (const auto product : installed->gog->products) {
    const auto path = gog::FindScriptFile(root, product);
    if (!path) continue;
    ++scripts;
    const auto script = gog::ReadScript(*path);
    if (!script) {
      ++failed;
      if (failure.empty()) failure = "goggame-" + std::to_string(product) + ".script can't be read";
      continue;
    }
    gog::ScriptContext context;
    context.game_root = root;
    context.support_root = root + "/" + gog::kGogDirName + "/support/" + std::to_string(product);
    context.product = std::to_string(product);
    context.gog_language = installed->gog->language;
    context.windows_app = *windows_app;
    std::size_t left_out = 0;
    const auto steps = gog::PlanScript(*script, context, /*skip_copies=*/true, &left_out);
    ini += static_cast<std::size_t>(std::count_if(steps.begin(), steps.end(), [](const gog::ScriptStep& step) {
      return step.kind == gog::ScriptStep::Kind::kSetIni;
    }));
    const auto run = gog::RunScript(steps);
    changed += run.changed;
    skipped += left_out + run.skipped;
    failed += run.failed;
    if (failure.empty()) failure = run.failure;
  }
  if (scripts == 0) return;
  Log(app + " ini=" + std::to_string(ini) + " changed=" + std::to_string(changed) + " skipped=" +
      std::to_string(skipped) + (failed ? " failed=" + (failure.empty() ? std::to_string(failed) : failure) : std::string()));
}

// Generic step: files Playden ships for a game that can't run on the console without them (docs/community-recipes.md).
std::string RuntimeHost::RecipeFilesStep(const GameFiles& files) {
  if (!files.game_files_recipe) return {};
  const auto& recipe = *files.game_files_recipe;
  if (!recipe.retired_game_files.empty()) {
    const auto retired = rt::RetireRecipeFiles(files.root.string(), recipe.retired_game_files);
    if (!retired.changed.empty() || !retired.skipped.empty() || !retired.ok) {
      std::string removed, kept;
      for (const auto& file : retired.changed) removed += (removed.empty() ? "" : ",") + file;
      for (const auto& file : retired.skipped) kept += (kept.empty() ? "" : ",") + file;
      Log("recipe files app=" + std::to_string(files.record.runtime_number) + " retired=" + (removed.empty() ? "-" : removed) +
          (kept.empty() ? std::string() : " kept=" + kept) + (retired.ok ? std::string() : " failed=" + retired.message));
    }
    if (!retired.ok) return retired.message;
  }
  if (recipe.game_files.empty()) return {};
  const auto applied = rt::ApplyRecipeFiles(files.root.string(), config_.runtime_dir + "/recipes/files/" + recipe.id, recipe.game_files);
  std::string changed, skipped;
  for (const auto& file : applied.changed) changed += (changed.empty() ? "" : ",") + file;
  for (const auto& file : applied.skipped) skipped += (skipped.empty() ? "" : ",") + file;
  Log("recipe files app=" + std::to_string(files.record.runtime_number) + " files=" + std::to_string(recipe.game_files.size()) +
      " changed=" + (changed.empty() ? "-" : changed) + (skipped.empty() ? std::string() : " skipped=" + skipped) +
      (applied.ok ? std::string() : " failed=" + applied.message));
  return applied.ok ? std::string() : applied.message;
}

// Generic step: self-contained .NET games reserve more address space than the console grants unless their
// garbage collector is given a heap limit (runtime/dotnet_heap.h).
std::string RuntimeHost::DotnetHeapStep(const GameFiles& files) {
  const auto dotnet = rt::LimitDotnetHeap(files.root.string());
  if (!dotnet.found.empty() || !dotnet.ok) {
    std::string limited;
    for (const auto& path : dotnet.changed) limited += (limited.empty() ? "" : ",") + path;
    Log("dotnet heap app=" + std::to_string(files.record.runtime_number) + " found=" + std::to_string(dotnet.found.size()) +
        " changed=" + (limited.empty() ? "-" : limited) + (dotnet.ok ? std::string() : " failed=" + dotnet.message));
  }
  return dotnet.ok ? std::string() : dotnet.message;
}

// The steps run in this order for every game, whatever its store: generic ones (media, EULA, Direct3D 12, Wine
// Mono, the bottle's Environment, MFC, the Visual C++ runtime key, the recipe's registry and INI values and files, the
// .NET heap), GOG's install script registry and INI values, and Steam-file ones, which act only on the Steam files a game has
// (SteamStub, Steamworks and steam.dll, install scripts and redistributables, Cloud save folders).
bool RuntimeHost::FillGameFiles(Composition& c, GameFiles& files, bool run_through_launcher,
                                const std::string& setup_program) {
  const auto& record = files.record;
  files.recipe = RecipeOf(c, record);
  if (!files.recipe) return false;
  files.ini = &files.recipe->ini;
  files.steam_api_copies = &files.recipe->steam_api_copies;
  files.keep_steam_stub = files.recipe->keep_steam_stub;
  files.game_files_recipe = files.recipe;
  if (rt::IsGeneratedRecipeId(files.recipe->id))
    for (const auto& candidate : c.recipes)
      if (rt::RecipeGame(candidate) == GameOf(record) && candidate.app_id == record.runtime_number &&
          !rt::IsGeneratedRecipeId(candidate.id)) {
        files.ini = &candidate.ini;
        files.steam_api_copies = &candidate.steam_api_copies;
        files.keep_steam_stub = candidate.keep_steam_stub;
        files.game_files_recipe = &candidate;
      }
  files.saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const auto resolved = files.saved ? RecordPreset(c, &*files.saved) : std::nullopt;
  const rt::SettingsPreset* preset = resolved ? &*resolved : nullptr;
  rt::SettingsError error;
  static const std::map<std::string, std::string> none;
  const auto kit = TitleKit(c, record);
  if (!rt::BuildEffectiveSettings(*files.recipe, preset, files.saved ? files.saved->overrides : none, kit, &files.settings,
                                  &error))
    return false;
  files.kit = kit;
  files.root = config_.host_namespace_prefix.empty()
      ? std::filesystem::path(record.install_path)
      : config_.host_namespace_prefix / std::filesystem::path(record.install_path).relative_path();
  files.prefix = (HostPath(record.data_root) / "library/prefixes/game").string();
  for (const auto& entry : files.recipe->launch_entries) {
    auto program = entry.executable;
    std::replace(program.begin(), program.end(), '\\', '/');
    files.programs.push_back(std::move(program));
  }
  // A program picked from the game folder may not be one of the recipe's.
  if (auto own = record.launch_path; !own.empty()) {
    std::replace(own.begin(), own.end(), '\\', '/');
    if (std::find(files.programs.begin(), files.programs.end(), own) == files.programs.end())
      files.programs.push_back(std::move(own));
  }
  // A launcher starts another program of the folder through the exec chain, past these steps: with Start through a
  // launcher (or a program run once in launcher mode) the SteamStub step also looks at the folder's other programs.
  const auto& through_launcher = files.settings.values.at("start_through_launcher");
  files.epic_sign_in = EpicSignIn(c, record, setup_program, &files.settings);
  const bool epic_primary_chain = files.epic_sign_in;
  files.launcher_may_start = run_through_launcher || epic_primary_chain ||
                             (kit.launcher_mode && !record.setup_program.empty()) ||
                             (through_launcher.available && through_launcher.value == "on");
  return true;
}

std::string RuntimeHost::ApplyPreparationSteps(Composition& c, const rt::RuntimeInstall& record, bool steam_account_known,
                                               bool run_through_launcher, const std::string& setup_program) {
  MediaStep(c, record);
  GameFiles files{record};
  // A missing recipe or invalid settings: publication reports them.
  if (!FillGameFiles(c, files, run_through_launcher, setup_program)) return {};
  if (auto refused = SteamStubStep(files); !refused.empty()) return refused;
  std::uint32_t steam_app_id = 0;
  if (auto refused = SteamworksStep(files, steam_account_known, &steam_app_id); !refused.empty()) return refused;
  // Steam sign-in follows the saved value at once, like the Steam files: kept now, or gone.
  if (OnlineHandoffFor(c, record) == OnlineHandoff::kKept) {
    if (steam_account_known) OnlineSessionStep(c, record);
  } else if (bool removed = false; !rt::RemoveOnlineSignIn(HostPath(record.data_root) / "library/prefixes/game", &removed)) {
    Log("online session app=" + std::to_string(record.runtime_number) + " could not be removed");
  } else if (removed) {
    Log("online session app=" + std::to_string(record.runtime_number) + " removed: no longer kept");
  }
  // A publisher's games get its files in their folder (runtime/publisher_stage.h); other games
  // are left as they are.
  if (const auto publisher = StagePublisher(c, record); !publisher.empty()) return publisher;
  if (auto refused = Ue3EulaStep(files); !refused.empty()) return refused;
  SourceAddonStep(files);
  if (auto refused = Direct3D12Step(c, files); !refused.empty()) return refused;
  KitMonoStep(c, record, "prepare");
  if (auto refused = BottleEnvironmentStep(files); !refused.empty()) return refused;
  // After the game's Environment variables, which can name the same ones.
  if (auto refused = SteamAppIdStep(files, steam_app_id); !refused.empty()) return refused;
  if (auto refused = InstallScriptsStep(c, files); !refused.empty()) return refused;
  MfcStep(files);
  SteamClientStep(files);
  SaveFoldersStep(c, files);
  SteamLibraryStep(c, files);
  // After the redistributables (install scripts, MFC): one that writes an older runtime key doesn't stay.
  VcRuntimeStep(files);
  ProcessorStep(files);
  if (auto refused = RecipeRegistryStep(c, files); !refused.empty()) return refused;
  if (auto refused = GogRegistryStep(files); !refused.empty()) return refused;
  if (auto refused = EaRegistryStep(files); !refused.empty()) return refused;
  if (auto refused = PublisherRegistryStep(c, files); !refused.empty()) return refused;
  if (auto refused = RecipeIniStep(files); !refused.empty()) return refused;
  SavedGpuIdStep(files);
  GogScriptStep(files);
  if (auto refused = EpicLaunchStep(files, files.kit, setup_program); !refused.empty()) return refused;
  if (auto refused = RecipeFilesStep(files); !refused.empty()) return refused;
  return DotnetHeapStep(files);
}

void RuntimeHost::SetTitleNames(std::map<std::uint32_t, std::string> names) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || names == title_names_) return;
    title_names_ = std::move(names);
    title_names_changed_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::SetStorePublishers(std::map<std::uint32_t, std::string> values) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || values == store_publishers_) return;
    store_publishers_ = std::move(values);
    store_publishers_changed_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::RecordStorePublishers(Composition& c, const std::map<std::uint32_t, std::string>& values) {
  if (!c.repository.Loaded()) return;
  for (auto record : c.repository.Snapshot()) {
    const auto found = values.find(record.runtime_number);
    if (found == values.end()) continue;
    const auto value = StorePublisherOf(found->second, record.game);
    if (value.empty() || value == record.store_publisher) continue;
    Log("store publisher app=" + std::to_string(record.runtime_number) + " " +
        (record.store_publisher.empty() ? std::string("unknown") : record.store_publisher) + "->" + value);
    record.store_publisher = value;
    if (const auto written = c.repository.Update(record); !written.ok())
      Log("store publisher app=" + std::to_string(record.runtime_number) + " not recorded: " + written.message());
  }
}

void RuntimeHost::SetStoreDrm(std::map<std::uint32_t, std::string> values) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || values == store_drm_) return;
    store_drm_ = std::move(values);
    store_drm_changed_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::RecordStoreDrm(Composition& c, const std::map<std::uint32_t, std::string>& values) {
  if (!c.repository.Loaded()) return;
  for (auto record : c.repository.Snapshot()) {
    const auto found = values.find(record.runtime_number);
    if (found == values.end()) continue;
    const auto value = StoreDrmOf(found->second, record.game);
    if (value.empty() || value == record.store_drm) continue;
    Log("store drm app=" + std::to_string(record.runtime_number) + " " +
        (record.store_drm.empty() ? std::string("unknown") : record.store_drm) + "->" + value);
    record.store_drm = value;
    if (const auto written = c.repository.Update(record); !written.ok())
      Log("store drm app=" + std::to_string(record.runtime_number) + " not recorded: " + written.message());
  }
}

void RuntimeHost::RecheckInstalls() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    installs_recheck_requested_ = true;
  }
  wake_.notify_all();
}

bool RuntimeHost::FilesChanged(const rt::RuntimeInstall& record) const {
  if (record.install_path.empty()) return false;
  struct stat info{};
  return lstat((HostPath(record.install_path) / installs::kFilesChangedName).c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

void RuntimeHost::SettingSuggestionShown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    suggestion_shown_ = true;
  }
  wake_.notify_all();
}

void RuntimeHost::CheckActivity(std::uint32_t app_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    activity_requests_.push_back(app_id);
  }
  wake_.notify_all();
}

void RuntimeHost::ShareRuntimeFiles() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    share_runtime_requested_ = true;
    snapshot_.sharing_runtime = true;
    ++snapshot_.revision;
  }
  published_.notify_all();
  wake_.notify_all();
}

void RuntimeHost::CleanUpRequests() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    cleanup_requested_ = true;
  }
  wake_.notify_all();
}

std::size_t RuntimeHost::LeftoverRequests(Composition& c, bool remove) {
  static constexpr std::string_view prefix = "settings-request-", suffix = ".v1";
  std::set<std::string> referenced;
  for (const auto& record : c.repository.Snapshot())
    if (record.journal) referenced.insert(record.journal->operation_id);
  // A later build's game may have a publication of its own pending: its request stays for that build.
  for (const auto& foreign : c.repository.ForeignInstalls())
    if (!foreign.journal_operation_id.empty()) referenced.insert(foreign.journal_operation_id);
  const auto& directory = c.request_directory;
  std::vector<std::string> leftovers;
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
    const auto name = it->path().filename().string();
    if (name.size() <= prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) != 0 ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
      continue;
    const auto transaction = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (!referenced.count(transaction)) leftovers.push_back(name);
  }
  if (!remove) return leftovers.size();
  auto storage = playden::Storage(directory.string()).OpenTree();
  std::size_t kept = 0;
  for (const auto& name : leftovers) {
    const auto removed = storage.RemoveDurable(name);
    Log("leftover request " + name + (removed.ok() ? " removed" : " kept: " + removed.message()));
    if (!removed.ok()) ++kept;
  }
  return kept;
}

// A finished publication's request is no longer named by any journal, so updating many games doesn't pile them up.
void RuntimeHost::RemoveFinishedRequests(Composition& c) {
  const auto kept = LeftoverRequests(c, true);
  Publish([&](RuntimeSnapshot& s) { s.leftover_requests = kept; });
}

bool RuntimeHost::Handoff() {
  {
    std::lock_guard<std::mutex> lock(launch_mutex_);
    if (!launch_ || launch_->Snapshot().state != rt::LaunchState::kReadyToHandoff) return false;
  }
  // The handoff writes the launch journal, whose ownership checks need the app user's effective
  // UID: root raised elsewhere waits until it is done. Taken before launch_mutex_, like the worker.
  const auto held = config_.hold_effective_uid ? config_.hold_effective_uid() : nullptr;
  rt::LaunchResult result;
  std::string install_id;
  {
    std::lock_guard<std::mutex> lock(launch_mutex_);
    if (!launch_ || !launch_composition_) return false;
    const auto before = launch_->Snapshot();
    if (before.state != rt::LaunchState::kReadyToHandoff) return false;
    install_id = before.install_id;
    result = launch_->Handoff();
    rt::LaunchSnapshot after;
    if (result.accepted) {
      after.install_id = install_id;
      after.session_id = result.session_id;
      after.state = rt::LaunchState::kLaunching;
    } else {
      // A refused handoff leaves the service's own state: still prepared, a
      // recorded failure, or launching when only the last write failed. None
      // of these read wrapper evidence on this thread.
      after = launch_->Snapshot();
    }
    PublishLaunch(*launch_composition_, after);
  }
  Log("play handoff install=" + install_id + " accepted=" + std::to_string(result.accepted) + " session=" +
      result.session_id + " code=" + result.code + " message=" + result.message);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    launch_poll_ = true;
  }
  wake_.notify_all();
  return true;
}

void* RuntimeHost::Entry(void* self) {
  static_cast<RuntimeHost*>(self)->Run();
  return nullptr;
}

void RuntimeHost::Publish(const std::function<void(RuntimeSnapshot&)>& change) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    change(snapshot_);
    ++snapshot_.revision;
  }
  published_.notify_all();
}

std::optional<std::uint32_t> RuntimeHost::RuntimeNumberFor(const GameId& game, bool* busy) {
  if (busy) *busy = false;
  if (const auto app = game.steam_app()) return app;
  if (!game.valid()) {
    Log("runtime number refused: invalid game " + ToKey(game));
    return std::nullopt;
  }
  {
    std::lock_guard<std::mutex> lock(numbers_mutex_);
    if (const auto found = numbers_.find(game); found != numbers_.end()) return found->second;
  }
  // A new number is written to installs.json, which takes the effective-UID hold: taken here first,
  // before the repository's lock. The worker holds it around startup and each batch while using the
  // repository, so a lookup already inside the repository would wait for the worker and the worker
  // for the lookup.
  std::shared_ptr<void> held;
  if (busy && config_.try_hold_effective_uid) {
    held = config_.try_hold_effective_uid(busy);
    if (*busy) return std::nullopt;
  } else if (config_.hold_effective_uid) {
    held = config_.hold_effective_uid();
  }
  std::uint32_t number = 0;
  {
    // The repository serializes this with the worker's own use of it (its writes included).
    std::lock_guard<std::mutex> lock(numbers_mutex_);
    if (const auto found = numbers_.find(game); found != numbers_.end()) return found->second;
    if (!numbers_repository_) {
      Log("runtime number for " + ToKey(game) + " refused: the runtime records are not loaded");
      return std::nullopt;
    }
    const auto allocated = numbers_repository_->RuntimeNumberFor(game);
    if (!allocated.ok()) {
      Log("runtime number for " + ToKey(game) + " refused: " + allocated.message());
      return std::nullopt;
    }
    number = allocated.value();
    numbers_.emplace(game, number);
  }
  Log("runtime number for " + ToKey(game) + " is " + std::to_string(number));
  Publish([&](RuntimeSnapshot& s) { s.runtime_games[number] = game; });
  return number;
}

void RuntimeHost::LearnNumber(const GameId& game, std::uint32_t runtime_number) {
  if (game.store == Store::kSteam || !game.valid()) return;
  {
    std::lock_guard<std::mutex> lock(numbers_mutex_);
    numbers_[game] = runtime_number;
  }
  Publish([&](RuntimeSnapshot& s) { s.runtime_games[runtime_number] = game; });
}

void RuntimeHost::ShareNumbers(rt::RuntimeInstallRepository* repository) {
  std::vector<rt::RuntimeInstall> records;
  {
    std::lock_guard<std::mutex> lock(numbers_mutex_);
    numbers_repository_ = repository;
    if (repository) records = repository->Snapshot();
  }
  for (const auto& record : records) LearnNumber(record.game, record.runtime_number);
}

rt::NativeActivity RuntimeHost::ActivityNow(std::uint32_t app_id, std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopping_) return rt::NativeActivity::kUnknown;
  const auto before = snapshot_.activity_serial;
  activity_requests_.push_back(app_id);
  wake_.notify_all();
  const auto answered = [&] {
    const auto found = snapshot_.activity.find(app_id);
    return found != snapshot_.activity.end() && found->second.second > before;
  };
  if (!published_.wait_for(lock, timeout, [&] { return stopping_ || answered(); }) || !answered())
    return rt::NativeActivity::kUnknown;
  return snapshot_.activity.at(app_id).first;
}

RuntimeRelocationResult RuntimeHost::Relocate(RuntimeRelocation request, std::chrono::milliseconds timeout) {
  RuntimeRelocationResult busy;
  busy.outcome = RuntimeRelocationResult::Outcome::kBusy;
  busy.message = "Playden is busy with this game. Try again in a moment.";
  RuntimeRelocationResult closing = busy;
  closing.message = kRelocationClosing;
  auto pending = std::make_shared<PendingRelocation>();
  pending->request = std::move(request);
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopping_ || closing_) return closing;
  relocation_requests_.push_back(pending);
  wake_.notify_all();
  const auto settled = [&] { return pending->result.has_value() || (stopping_ && !pending->started); };
  const bool answered = published_.wait_for(lock, timeout, [&] { return settled() || pending->started || closing_; });
  if (!answered || (!pending->started && !pending->result)) {
    // Not started yet: it never will.
    pending->abandoned = true;
    return answered ? closing : busy;
  }
  // Once started it runs to the end (the files may be moving): wait for its answer.
  published_.wait(lock, settled);
  if (!pending->result) return busy;
  return *pending->result;
}

void RuntimeHost::BeginClosing() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    closing_ = true;
  }
  published_.notify_all();
}

void RuntimeHost::ReportWork(std::uint64_t done, std::uint64_t total) {
  if (total == 0) return;
  const int percent = static_cast<int>(std::min<std::uint64_t>(done, total) * 100 / total);
  // Every publish rebuilds the UI's runtime state: only whole-percent changes go out.
  if (percent == work_percent_) return;
  work_percent_ = percent;
  Publish([percent](RuntimeSnapshot& s) { s.work_progress = static_cast<float>(percent) / 100.0F; });
}

void RuntimeHost::ClearWork() {
  if (work_percent_ < 0) return;
  work_percent_ = -1;
  Publish([](RuntimeSnapshot& s) { s.work_progress.reset(); });
}

// A setup that stopped before Ready, which Prepare starts again from its saved step (Retry) or from the start.
static bool SetupRestarts(const rt::RuntimeInstall& record) {
  return record.state == rt::PreparationState::kFailed || record.state == rt::PreparationState::kUnavailable ||
         record.state == rt::PreparationState::kDownloaded;
}

// Whether the install is bound to exactly the installed kit's runtime artifacts.
static bool ArtifactsBound(const auto& kit_artifacts, const rt::RuntimeInstall& record) {
  return record.artifacts.size() == kit_artifacts.size() &&
         std::all_of(kit_artifacts.begin(), kit_artifacts.end(), [&](const auto& artifact) {
           return std::any_of(record.artifacts.begin(), record.artifacts.end(), [&](const auto& bound) {
             return bound.artifact_id == artifact.artifact_id && bound.identity == artifact.identity &&
                    bound.sha256 == artifact.sha256;
           });
         });
}

void RuntimeHost::PublishInstalls(const Composition& composition, const std::string& only) {
  // title_current, runtime_current, setup_other_kit, title_icon_current, title_icon_file, title_kit_version
  std::map<std::string, std::tuple<bool, bool, bool, bool, std::string, std::optional<rt::KitVersion>>> checked;
  std::map<std::string, bool> opens_bottle;  // the others' OpensBottle, as last found
  if (!only.empty()) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& view : snapshot_.installs) {
      checked[view.install_id] = {view.title_current, view.runtime_current, view.setup_other_kit, view.title_icon_current,
                                  view.title_icon_file, view.title_kit_version};
      opens_bottle[view.install_id] = view.opens_bottle;
    }
  }
  std::vector<RuntimeInstallView> installs;
  for (const auto& record : composition.repository.Snapshot()) {
    RuntimeInstallView view;
    view.install_id = record.install_id; view.runtime_number = record.runtime_number; view.title_id = record.title_id;
    view.game = GameOf(record.game, record.runtime_number);
    view.install_path = record.install_path;
    view.moving = record.journal && record.journal->operation == "remove-move";
    view.removal_deletes_saves = record.state == rt::PreparationState::kRemoving && record.journal &&
                                 record.journal->operation == "remove-saves";
    view.republish_pending = !record.moved_from.empty();
    view.store_drm = record.store_drm;
    if (!record.data_root.empty()) view.prefix_root = record.data_root + "/library/prefixes/game";
    if (const auto known = opens_bottle.find(record.install_id); record.install_id != only && known != opens_bottle.end())
      view.opens_bottle = known->second;
    else
      view.opens_bottle = composition.installer && composition.installer->OpensBottle(record);
    view.state = record.state;
    if (record.journal) view.step = record.journal->step;
    view.recovery_pending = record.journal.has_value();
    view.awaiting_registration = AwaitingRegistration(record);
    if (record.last_failure) {
      view.failure = record.last_failure->message;
      view.failure_code = record.last_failure->code;
    }
    if (const auto kept = checked.find(record.install_id); !only.empty() && record.install_id != only && kept != checked.end()) {
      std::tie(view.title_current, view.runtime_current, view.setup_other_kit, view.title_icon_current,
               view.title_icon_file, view.title_kit_version) = kept->second;
    } else if (record.state == rt::PreparationState::kReady && composition.kit) {
      const bool files_current = composition.installer->TitleCurrent(record);
      view.title_current = files_current && composition.installer->TitleMetadataCurrent(record) && TitleNameCurrent(composition, record) &&
                           TitleVariableRefreshCurrent(composition, record);
      const auto icon_file = GameIconFile(record);
      if (!icon_file.empty()) view.title_icon_file = record.install_path + "/" + icon_file;
      view.title_icon_current = TitleIconCurrent(composition, record, icon_file);
      view.runtime_current = files_current && ArtifactsBound(composition.kit->view.artifacts, record);
      if (!view.runtime_current) view.title_kit_version = TitleCapabilityKit(composition, record);
    } else if (composition.kit && SetupRestarts(record) && !view.moving) {
      view.setup_other_kit = composition.installer->SetupFromOtherKit(record);
    }
    if (const auto found = composition.admission.find(record.install_id); found != composition.admission.end())
      view.admission = found->second;
    view.title_missing = TitleFolderMissing(record);
    view.files_changed = record.state == rt::PreparationState::kReady && FilesChanged(record);
    view.settings_revision = record.settings_revision;
    view.launch_entry_id = record.launch_entry_id;
    view.launch_path = record.launch_path;
    view.launch_working_directory = record.launch_working_directory;
    view.launch_in_install_root = record.launch_in_install_root;
    view.recipe_id = record.recipe_id;
    view.recipe_version = record.recipe_version;
    if (const auto found = composition.install_publishers.find(record.install_id);
        found != composition.install_publishers.end() && found->second.game) {
      view.publisher = found->second.game->publisher;
      // The parser keeps a pack's keys within 32 bits.
      view.publisher_listed_as =
          static_cast<std::uint32_t>(std::stoul(found->second.game->ListedAs(record.runtime_number)));
    }
    std::error_code error;
    for (std::filesystem::directory_iterator it(SaveBackupRoot(record.install_id), error), end; !error && it != end;
         it.increment(error)) {
      const auto stamp = std::strtoll(it->path().filename().c_str(), nullptr, 10);
      if (stamp <= 0) continue;
      ++view.save_backups;
      view.latest_save_backup = std::max<std::int64_t>(view.latest_save_backup, stamp);
    }
    installs.push_back(std::move(view));
  }
  const bool known = composition.repository.Loaded();
  Publish([&](RuntimeSnapshot& s) {
    s.installs = std::move(installs);
    s.installs_known = known;
  });
  PublishPrepared(&composition);
  PublishCommunityReferences(composition);
}

bool RuntimeHost::TitleRuntimeCurrent(const Composition& c, const rt::RuntimeInstall& record) const {
  return c.kit && c.installer->TitleCurrent(record) && ArtifactsBound(c.kit->view.artifacts, record);
}

rt::KitCapabilities RuntimeHost::TitleKit(const Composition& c, const rt::RuntimeInstall& record) const {
  if (!c.kit) return {};
  const auto kit = rt::KitCapabilitiesFromManifest(c.kit->capabilities, true);
  // The title's markers are read only when the kit has something an older runtime would refuse.
  if (!rt::KitDependsOnTitleRuntime(kit)) return kit;
  if (TitleRuntimeCurrent(c, record)) return kit;
  // A Ready title keeps what the kit it was made with already had (TitleCapabilityKit), so a settings change
  // doesn't take [helper] from a title that runs one.
  return rt::KitForTitleRuntime(kit, false, TitleCapabilityKit(c, record));
}

std::optional<rt::KitVersion> RuntimeHost::TitleCapabilityKit(const Composition& c, const rt::RuntimeInstall& record) const {
  if (!c.kit || !c.filesystem_installer || record.state != rt::PreparationState::kReady || TitleRuntimeCurrent(c, record))
    return std::nullopt;
  const auto revision = c.filesystem_installer->TitleRuntimeRevision(record);
  const auto text = revision ? rt::KitVersionTextFromArtifactRevision(*revision) : std::nullopt;
  return text ? rt::CapabilityKitVersion(*text) : std::nullopt;
}

// With no working folder set, the profile runs the program from its own folder
// (prospero_profile.cpp), so that is where dxvk.conf goes.
static std::string WorkingFolder(const std::string& working, std::string program, bool in_install_root) {
  if (!working.empty() && working != ".") return working;
  if (in_install_root) return {};
  std::replace(program.begin(), program.end(), '\\', '/');
  const auto slash = program.rfind('/');
  return slash == std::string::npos ? std::string() : program.substr(0, slash);
}

std::optional<rt::SettingsPreset> RuntimeHost::RecordPreset(Composition& c, rt::GameSettingsRecord* record) {
  std::vector<rt::MyPreset> mine;
  if (record && rt::IsMyPresetId(record->preset_id) && config_.my_presets) mine = config_.my_presets();
  const auto wanted = record ? record->preset_id : std::string();
  bool gone = false;
  auto preset = rt::ResolveRecordPreset(c.presets, mine, record, &gone);
  if (gone && c.gone_presets.insert(wanted).second)
    Log("settings preset " + wanted + " is gone: the game plays as Playden default with its own changes");
  return preset;
}

// next starts as the install record: it comes back naming the program and folder the settings (and, in a recipe
// switch, the new recipe) choose, checked on disk. The caller sets the recipe the record names. Empty, or why not
// (for the player).
std::string RuntimeHost::FollowChosenLaunch(const rt::GameRecipe& recipe, const rt::SettingsPreset* preset,
                                            const rt::KitCapabilities& kit, const rt::GameSettingsRecord& saved,
                                            rt::RuntimeInstall* next, bool recipe_switch) {
  const auto record = *next;
  rt::EffectiveSettings desired;
  rt::SettingsError ignored;
  const auto same = [](std::string left, std::string right) {
    std::replace(left.begin(), left.end(), '\\', '/');
    std::replace(right.begin(), right.end(), '\\', '/');
    return (left == "." ? std::string() : left) == (right == "." ? std::string() : right);
  };
  if (rt::BuildEffectiveSettings(recipe, preset, saved.overrides, kit, &desired, &ignored) && desired.launch) {
    const auto& launch = *desired.launch;
    if (launch.id != record.launch_entry_id || !same(launch.executable, record.launch_path) ||
        !same(launch.working_directory, record.launch_working_directory) ||
        launch.in_install_root != record.launch_in_install_root) {
      const auto root = HostPath(record.install_path).string();
      const auto architecture = rt::GameProgramArchitecture(root, launch.executable);
      if (architecture.empty())
        return "The program " + launch.executable + (recipe_switch ? " the recipe starts" : " chosen in Game settings") +
               " is missing or not a Windows program.";
      if (const auto refusal = rt::GameProgramRefusal(root, launch.executable, kit, rt::RecipeChoicesFrom(saved).try_anyway);
          !refusal.empty())
        return refusal;
      // Checked here, before a publication starts: one that fails part way leaves the title
      // waiting for recovery.
      const auto folder = WorkingFolder(launch.working_directory, launch.executable, launch.in_install_root);
      struct stat folder_info{};
      if (!folder.empty() && (lstat((HostPath(record.install_path) / folder).c_str(), &folder_info) != 0 ||
                              !S_ISDIR(folder_info.st_mode)))
        return "The program folder " + folder + " chosen in Game settings is missing.";
      // A kit that admits unowned game folders gets them as they are (mods, FTP edits).
      const auto records_ownership = kit.game_root_unowned ? std::optional<bool>(false)
                                                           : platform::RecordsOwnership(HostPath(record.install_path));
      if (records_ownership && *records_ownership)
        if (const auto refused = TightenWorkingFolder(HostPath(record.install_path),
                                                      WorkingFolder(launch.working_directory, launch.executable,
                                                                    launch.in_install_root));
            !refused.empty())
          return refused;
      next->launch_entry_id = launch.id;
      next->launch_path = launch.executable;
      next->launch_working_directory = launch.working_directory == "." ? std::string() : launch.working_directory;
      next->launch_in_install_root = launch.in_install_root && next->launch_working_directory.empty();
      // Without a recipe switch, the recipe stays the one the game was prepared with: its graphics and
      // engine arguments came from the first program's files, and only a preparation sees Steam's
      // launch options.
      Log("program switch app=" + std::to_string(record.runtime_number) + " from=" + record.launch_entry_id + ":" +
          record.launch_path + " to=" + next->launch_entry_id + ":" + next->launch_path + " recipe=" + recipe.id);
    }
  }
  return {};
}

// The complete OWNER protocol for the publish-profile step: persist the exact
// requested plan, arm OWNER, then capture, publish, register and commit Ready.
// Recovery journals resume their saved request or frozen operation; nothing is
// regenerated from newer settings.
rt::PackageActionResult RuntimeHost::DrivePublication(Composition& c, const rt::RuntimeInstall& record) {
  const EpicSignInPinScope epic_sign_in_pin(*this);
  auto failed = [](std::string code, std::string message) {
    return rt::PackageActionResult{rt::PackageActionState::kFailed, std::move(code), std::move(message)};
  };
  if (!record.journal) return failed("publication-journal", "No preparation journal to publish.");
  const auto& prefix = config_.host_namespace_prefix;
  // Saved request, control setup and frozen publication journals all resume
  // through the persisted request; ResumeRequested hands a frozen publication
  // to Resume itself.
  if (record.journal->operation != "prepare") {
    const auto resumed = c.owner->ResumeRequested(record, c.request_directory, prefix);
    Log("publication resume journal=" + record.journal->operation + "/" + record.journal->step + " state=" +
        std::to_string(static_cast<int>(resumed.state)) + " code=" + resumed.code + " message=" + resumed.message);
    return resumed;
  }
  if (!c.kit) return failed("kit-unavailable", "No verified runtime kit is installed.");

  const rt::GameRecipe* recipe = RecipeOf(c, record);
  if (!recipe) return failed("recipe-unavailable", "Playden no longer knows how to start this game; prepare it again.");
  rt::SettingsLaunchInput input;
  input.recipe = recipe;
  // The player's layout templates name the game's own controls in the Touchpad hold notice.
  if (config_.my_templates) input.layout_names = rt::MyTemplateNames(config_.my_templates());
  input.record = config_.settings_record
                     ? config_.settings_record(GameOf(record)).value_or(rt::GameSettingsRecord{})
                                         : rt::GameSettingsRecord{};
  const auto resolved = RecordPreset(c, &input.record);
  input.preset = resolved ? &*resolved : nullptr;
  input.kit = TitleKit(c, record);
  input.target = {record.default_profile_id, record.install_path, UsbSearchRoot(c, record),
                  SteamLibraryFolder(input.kit, record)};
  PublisherHelperTarget(c, record, &input.target);
  input.runtime_dir = config_.runtime_dir;
  rt::SettingsLaunchPlan plan;
  std::string reason;
  if (input.record.revision < record.settings_revision)
    return failed("settings-older", std::string("The game's saved settings are older than the ones its setup started with.") + kRecreateHint);
  // Settings saved since the title was reserved: nothing is published yet, so this publication takes
  // them up, the program they choose included. The title and the bottle stay, as for a Ready game.
  auto current = record;
  if (input.record.revision > record.settings_revision) {
    if (const auto refused = FollowChosenLaunch(*recipe, input.preset, input.kit, input.record, &current); !refused.empty())
      return failed("settings-plan", refused);
    // Its architecture comes from the file, whatever the sheet says now, as for a Ready game.
    if (current.launch_entry_id == rt::kProgramEntryId) {
      const auto architecture = rt::GameProgramArchitecture(HostPath(current.install_path).string(), current.launch_path);
      if (!architecture.empty()) input.record.overrides["architecture"] = architecture;
    }
    current.settings_revision = input.record.revision;
    if (input.kit.game_root_unowned) {
      const auto working = WorkingFolder(current.launch_working_directory, current.launch_path, current.launch_in_install_root);
      if (const auto unwritable = EnsureWritable(current.install_path, working); !unwritable.empty())
        return failed("settings-plan", unwritable);
    }
  }
  // The program settled above decides this: a copy of another program on another drive doesn't count.
  input.target.published_root = UsbSearchRoot(c, current);
  EpicLauncherTarget(c, current, {}, &input.target);
  // The first start may come from the PS5 Home screen, so the game's Steam files are set up now.
  if (const auto steamworks = ApplyPreparationSteps(c, current); !steamworks.empty()) return failed("steamworks", steamworks);
  if (!rt::BuildSettingsLaunchPlan(input, &plan, &reason)) {
    Log("publication plan refused: " + reason);
    return failed("settings-plan", reason);
  }
  // Written only once the settings can be published, so a refusal leaves the record as it was.
  if (current.settings_revision != record.settings_revision) {
    if (const auto updated = c.records.Update(current); !updated.ok)
      return failed("settings-record", updated.message);
    Log("prepare settings app=" + std::to_string(record.runtime_number) + " revision=" +
        std::to_string(record.settings_revision) + "->" + std::to_string(current.settings_revision));
  }
  const auto transaction = config_.uuid();
  if (!transaction) return failed("random-unavailable", "No secure random source for the publication transaction.");
  rt::SettingsPublicationRequest request;
  request.transaction_id = *transaction;
  request.kit_id = c.kit->view.kit_id;
  request.install = current;
  request.plan = std::move(plan);
  request.registry_unix_time = config_.unix_time();
  const auto requested = c.owner->Request(request, c.request_directory);
  Log("publication request transaction=" + request.transaction_id + " state=" +
      std::to_string(static_cast<int>(requested.state)) + " code=" + requested.code + " message=" + requested.message);
  if (requested.state != rt::PackageActionState::kComplete) return requested;
  const auto armed = c.records.Find(record.install_id);
  if (!armed) return failed("publication-owner", "The armed OWNER record is missing.");
  const auto resumed = c.owner->ResumeRequested(*armed, c.request_directory, prefix);
  Log("publication resume state=" + std::to_string(static_cast<int>(resumed.state)) + " code=" + resumed.code +
      " message=" + resumed.message);
  if (resumed.state == rt::PackageActionState::kComplete) RemoveFinishedRequests(c);
  return resumed;
}

// The game root or its working folder when either isn't a folder (a stale record, an unplugged
// drive): nothing can be published for it. root is the host path of the record's install_path.
static std::optional<std::filesystem::path> MissingGameFolder(const std::filesystem::path& root,
                                                              const rt::RuntimeInstall& record) {
  const auto folder = WorkingFolder(record.launch_working_directory, record.launch_path, record.launch_in_install_root);
  const auto working = folder.empty() ? root : root / folder;
  struct stat info{};
  const auto is_directory = [&info](const std::filesystem::path& path) {
    return lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
  };
  if (!is_directory(root)) return root;
  if (!is_directory(working)) return working;
  return std::nullopt;
}

// The folders from the game root down to the program's working folder (where dxvk.conf
// goes) get the same treatment as the root: an owned, world-writable download folder
// becomes 0755. Folders that don't exist yet, links and folders owned by anyone else are
// left alone; publication then refuses them. The caller skips a root on a drive that
// keeps no owners.
std::string RuntimeHost::TightenWorkingFolder(const std::filesystem::path& root, const std::string& working) {
  if (working.empty() || working == ".") return {};
  auto folder = root;
  for (const auto& part : std::filesystem::path(working)) {
    if (part.empty() || part == "." || part == "..") return {};
    folder /= part;
    struct stat info{};
    if (lstat(folder.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid()) return {};
    if ((info.st_mode & 07777) == 0700 || (info.st_mode & 07777) == 0755) continue;
    if (chmod(folder.c_str(), 0755) != 0) return "The game's working folder permissions could not be tightened.";
    char mode[8]; std::snprintf(mode, sizeof(mode), "%04o", unsigned(info.st_mode & 07777));
    Log("game folder mode " + std::string(mode) + " -> 0755 path=" + folder.string());
  }
  return {};
}

// The publication being replaced is checked before its settings change, and that needs the folder its
// program ran in. A folder the player deleted comes back empty so another program can still be chosen.
// The folders it made, outermost first; empty when none was missing or the game folder itself is gone.
// `mode`: 0777 under an unowned publication (FTP can delete it, #868), 0755 under an owned one, whose start
// check refuses a folder others can write.
static std::vector<std::filesystem::path> RestorePublishedFolder(const std::filesystem::path& root,
                                                                 const std::string& working, mode_t mode) {
  std::vector<std::filesystem::path> made;
  struct stat info{};
  if (working.empty() || lstat(root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return made;
  for (const auto& part : std::filesystem::path(working))
    if (part.empty() || part == "." || part == "..") return made;
  // A link above the game folder is for the publication check to refuse too.
  std::filesystem::path above;
  for (const auto& part : root) {
    above /= part;
    if (lstat(above.c_str(), &info) == 0 && S_ISLNK(info.st_mode)) return made;
  }
  auto folder = root;
  for (const auto& part : std::filesystem::path(working)) {
    folder /= part;
    // Something else there, such as a link, is for the publication check to refuse: nothing is made through it.
    if (lstat(folder.c_str(), &info) == 0) {
      if (!S_ISDIR(info.st_mode)) break;
      continue;
    }
    if (errno != ENOENT || mkdir(folder.c_str(), mode) != 0) break;
    chmod(folder.c_str(), mode);  // whatever the umask
    made.push_back(folder);
  }
  return made;
}

std::string RuntimeHost::EnsureWritable(const std::string& install_path, const std::string& working) {
  std::vector<std::filesystem::path> folders;
  for (const auto& folder : config_.writable_folders) folders.push_back(HostPath(folder));
  if (!install_path.empty()) {
    folders.push_back(HostPath(install_path));
    const std::filesystem::path relative(working);
    if (!working.empty() && working != "." && relative.is_relative() &&
        std::none_of(relative.begin(), relative.end(), [](const auto& part) { return part == ".."; }))
      folders.push_back(HostPath(install_path) / relative);
  }
  return rt::EnsureWritableFolders(folders, config_.as_root, [this](const std::string& line) { Log(line); },
                                    config_.host_namespace_prefix.empty() ? "/" : config_.host_namespace_prefix);
}

bool RuntimeHost::NeedsUnownedPublication(const Composition& c, const rt::RuntimeInstall& record) {
  if (!c.kit || record.state != rt::PreparationState::kReady || record.journal ||
      !rt::KitCapabilitiesFromManifest(c.kit->capabilities, true).game_root_unowned)
    return false;
  return rt::PublishedGameRootUnowned(record, config_.host_namespace_prefix) == std::optional<bool>(false);
}

std::string RuntimeHost::UsbSearchRoot(const Composition& c, const rt::RuntimeInstall& record) const {
  const auto root = platform::WithoutUsbMountNumber(record.install_path);
  if (!platform::IsUsbSearchPath(root)) return {};
  // A title older than the kit reads this form if it is already published in it: a kit change doesn't pin it to a mount.
  if (!TitleKit(c, record).game_root_usb_search && rt::PublishedGameRoot(record, config_.host_namespace_prefix) != root) return {};
  // An Epic game's profile names epic-launch.exe or the game's program (EpicSignIn, which this const check can't ask):
  // both have to fit, and a copy of either on another drive counts.
  std::vector<std::string> programs = {record.launch_path};
  if (GameOf(record).store == Store::kEpic && record.setup_program.empty())
    programs.push_back(rt::kEpicLauncherRelativePath);
  for (auto& program : programs) std::replace(program.begin(), program.end(), '\\', '/');
  // The title puts the mount's number in, and the profile's limit is on the real paths too.
  const auto working = WorkingFolder(record.launch_working_directory, record.launch_path, record.launch_in_install_root);
  for (const auto& program : programs)
    if (("Z:" + record.install_path + "/" + program).size() >= PW_APP_PATH_CAPACITY) return {};
  if (("Z:" + record.install_path + "/" + working).size() >= PW_APP_PATH_CAPACITY) return {};
  // A copy on another drive makes the title refuse the search: this drive's copy is named outright.
  for (int number = 0; number < platform::kUsbMounts; ++number) {
    const auto other = platform::OnUsbMount(record.install_path, number);
    if (other == record.install_path) continue;
    for (const auto& program : programs) {
      struct stat info{};
      if (lstat((HostPath(other) / program).c_str(), &info) == 0 && S_ISREG(info.st_mode)) return {};
    }
  }
  return root;
}

bool RuntimeHost::NeedsDrivePublication(const Composition& c, const rt::RuntimeInstall& record) const {
  if (!c.kit || record.state != rt::PreparationState::kReady || record.journal || !record.moved_from.empty() ||
      platform::WithoutUsbMountNumber(record.install_path) == record.install_path)
    return false;
  const auto published = rt::PublishedGameRoot(record, config_.host_namespace_prefix);
  if (!published || platform::WithoutUsbMountNumber(*published) != platform::WithoutUsbMountNumber(record.install_path)) return false;
  const auto wanted = UsbSearchRoot(c, record);
  return *published != (wanted.empty() ? record.install_path : wanted);
}

bool RuntimeHost::DropUpgradeRequest(Composition& c, const std::string& install_id, const std::string& why) {
  const auto current = c.records.Find(install_id);
  if (!current || current->state != rt::PreparationState::kReady || !current->moved_from.empty() || !current->journal ||
      current->journal->operation != "settings-request" || current->journal->step != "capture-update")
    return false;
  // Only the saved request tells the upgrade (its plan at the record's revision) from a newer
  // settings update, whose request waits for Resume as before.
  const auto loaded = rt::LoadSettingsPublicationRequest(c.request_directory, current->journal->operation_id);
  if (loaded.state != rt::PublicationRecoveryState::kValid || !loaded.request ||
      loaded.request->plan.settings_revision != current->settings_revision)
    return false;
  const auto dropped = c.owner->DiscardRequested(*current, c.request_directory, config_.host_namespace_prefix);
  Log("settings update app=" + std::to_string(current->runtime_number) + " unowned upgrade request " + current->journal->operation_id +
      (dropped.state == rt::PackageActionState::kComplete ? " dropped" : " kept") + ": " + why +
      (dropped.code.empty() ? std::string{} : " code=" + dropped.code) +
      (dropped.message.empty() ? std::string{} : " " + dropped.message));
  if (dropped.state != rt::PackageActionState::kComplete) return false;
  PublishInstalls(c, install_id);
  return true;
}

void RuntimeHost::OpenGameFolders(const Composition& c, const rt::RuntimeInstall& record) {
  // Only under an unowned publication: an owned one fails the title's start check at 0777.
  if (!c.kit || record.install_path.empty() ||
      !rt::KitCapabilitiesFromManifest(c.kit->capabilities, true).game_root_unowned ||
      rt::PublishedGameRootUnowned(record, config_.host_namespace_prefix) != std::optional<bool>(true))
    return;
  const auto working = WorkingFolder(record.launch_working_directory, record.launch_path, record.launch_in_install_root);
  auto folder = HostPath(record.install_path);
  // Each folder through its descriptor, never through a link (the walk stops at one).
  const auto open_up = [this](int fd, const std::filesystem::path& path) {
    struct stat info{};
    if (fstat(fd, &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 07777) != 0755)
      return;
    const bool opened = fchmod(fd, 0777) == 0;
    Log("game folder mode 0755 -> 0777 path=" + path.string() + (opened ? "" : " failed errno=" + std::to_string(errno)));
  };
  const auto refused = [this](const std::filesystem::path& path) {
    Log("game folder open stops path=" + path.string() + " errno=" + std::to_string(errno) +
        (errno == ELOOP ? " (a link)" : ""));
  };
  int fd = rt::OpenFolderNoFollow(folder);
  if (fd < 0) return refused(folder);
  open_up(fd, folder);
  if (!working.empty() && working != ".")
    for (const auto& part : std::filesystem::path(working)) {
      if (part.empty() || part == "." || part == ".." || part.is_absolute()) break;
      const int child = rt::OpenChildFolderNoFollow(fd, folder, part.string());
      close(fd);
      fd = child;
      folder /= part;
      if (fd < 0) return refused(folder);
      open_up(fd, folder);
    }
  close(fd);
}

void RuntimeHost::SettleBottle(Composition& c, const rt::RuntimeInstall& record, const char* when) {
  // The publication lock, held through the mode changes: a title that runs holds it shared, and one that starts
  // meanwhile waits for it, so its start check never sees its folders change. A bottle not published yet has none.
  std::optional<platform::ManagedFileLock> lease;
  {
    const auto control_path = HostPath(record.data_root) / ".playden-control";
    auto control = platform::ManagedDirectory::Open(control_path, platform::DirectoryPolicy::kOpenTree);
    struct stat lock{};
    if (control && control->InspectChild("publication.lock", &lock)) {
      lease = platform::ManagedFileLock::Acquire(*control, "publication.lock", platform::LockMode::kPublisher);
      if (!lease) {
        Log(std::string("bottle modes ") + when + " install=" + record.install_id + " skipped: publication lock held");
        return;
      }
    }
  }
  const auto settled = c.installer->SettleBottleModes(record);
  if (settled.state != rt::PackageActionState::kComplete)
    Log(std::string("bottle modes ") + when + " install=" + record.install_id + " code=" + settled.code + " " +
        settled.message);
}

std::string RuntimeHost::UnlinkDxvkConfig(const rt::RuntimeInstall& record) {
  if (record.install_path.empty()) return {};
  const std::filesystem::path working(WorkingFolder(record.launch_working_directory, record.launch_path, record.launch_in_install_root));
  if (working.is_absolute() ||
      std::any_of(working.begin(), working.end(), [](const auto& part) { return part == ".."; }))
    return {};
  const auto path = HostPath(record.install_path) / working / "dxvk.conf";
  struct stat info{};
  if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink <= 1) return {};
  const auto failed = [&](const char* step) {
    Log("dxvk.conf unlink app=" + std::to_string(record.runtime_number) + " failed at " + step + " errno=" + std::to_string(errno));
    return std::string("The game's dxvk.conf has more than one link and could not be replaced by a copy.");
  };
  constexpr off_t kMaxBytes = 256 * 1024;
  if (info.st_size > kMaxBytes) return failed("size");
  std::string bytes;
  {
    const int in = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat opened{};
    if (in < 0) return failed("open");
    if (fstat(in, &opened) != 0 || opened.st_ino != info.st_ino || opened.st_dev != info.st_dev) {
      close(in);
      return failed("identity");
    }
    char buffer[16384];
    for (;;) {
      const auto count = read(in, buffer, sizeof(buffer));
      if (count < 0 && errno == EINTR) continue;
      if (count < 0 || bytes.size() + static_cast<std::size_t>(std::max<ssize_t>(count, 0)) > std::size_t(kMaxBytes)) {
        close(in);
        return failed("read");
      }
      if (count == 0) break;
      bytes.append(buffer, static_cast<std::size_t>(count));
    }
    close(in);
  }
  const auto temporary = path.parent_path() / ".dxvk.conf.playden-unlink";
  unlink(temporary.c_str());
  const int out = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (out < 0) return failed("create");
  std::size_t written = 0;
  while (written < bytes.size()) {
    const auto count = write(out, bytes.data() + written, bytes.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    written += static_cast<std::size_t>(count);
  }
  const bool ok = written == bytes.size() && fchmod(out, info.st_mode & 0777) == 0 && fsync(out) == 0;
  if (close(out) != 0 || !ok || rename(temporary.c_str(), path.c_str()) != 0) {
    unlink(temporary.c_str());
    return failed("write");
  }
  Log("dxvk.conf unlink app=" + std::to_string(record.runtime_number) + " links=" + std::to_string(info.st_nlink) +
      " replaced by a copy path=" + path.string());
  return {};
}

std::string RuntimeHost::RepublishSettings(Composition& c, const rt::RuntimeInstall& record, bool* published,
                                           bool steam_account_known, bool* prepare_again,
                                           std::string* upgrade_deferred, std::string* code, bool force,
                                           const std::string& setup_program) {
  if (published) *published = false;
  if (code) code->clear();
  if (prepare_again) *prepare_again = false;
  if (upgrade_deferred) upgrade_deferred->clear();
  // The publication is checked against the title's descriptor: with the title deleted (#1584) it would only leave a
  // journal that can't finish. A game that moved goes on: its caller makes the title again when this fails.
  if (record.moved_from.empty() && TitleFolderMissing(record)) return std::string(kTitleMissing) + kRecreateHint;
  // A recipe this kit cannot run is refused before the game's files or bottle change: a shipped
  // recipe's requirements, a community recipe's requirements and min_kit (for the title's runtime).
  if (c.kit) {
    if (const auto* community = CommunityOf(c, record)) {
      if (const auto lacks = rt::CommunityRecipeFits(*community, c.kit->view, TitleKitVersion(c, &record)); !lacks.empty())
        return lacks;
    } else if (const auto* recipe = RecipeOf(c, record)) {
      if (const auto lacks = KitLacksForRecipe(*recipe, c.kit->view); !lacks.empty()) return lacks;
    }
  }
  // A publisher's program the recipe doesn't list yet becomes its default before anything else.
  if (const auto refused = AdoptPublisherProgram(c, record); !refused.empty()) return refused;
  // Only the unowned upgrade of a game that did not move, with no newer settings: the game
  // played under its owned publication, which stays when the upgrade fails. A forced publication
  // (another runtime) reports its refusal instead.
  const auto saved_revision = config_.settings_record
      ? config_.settings_record(GameOf(record)).value_or(rt::GameSettingsRecord{}).revision : 0;
  const bool upgrade_only = !force && setup_program.empty() && record.setup_program.empty() && record.moved_from.empty() &&
                            saved_revision <= record.settings_revision &&
                            (NeedsUnownedPublication(c, record) || NeedsDrivePublication(c, record));
  // A game folder that isn't there (a stale record, an unplugged drive) can't be published, and
  // arming the request first would leave a journal on the record: nothing is armed for it.
  if (upgrade_only || !record.moved_from.empty()) {
    if (const auto missing = MissingGameFolder(HostPath(record.install_path), record)) {
      if (!upgrade_only) return "The moved game's working folder is missing at its new place (" + missing->string() + ").";
      Log("settings update app=" + std::to_string(record.runtime_number) + " unowned upgrade skipped: game folder missing (" +
          missing->string() + ")");
      if (upgrade_deferred) *upgrade_deferred = "The game folder is missing.";
      return {};
    }
  }
  // An Epic game prepared before Playden read its programs for Denuvo, or read as "none" by a Playden that knew fewer of
  // its layouts (DEATHLOOP, #1571): they are read once, so DRM system calls = Automatic can follow them
  // (PublishSavedSettings).
  const rt::RuntimeInstall* publishing = &record;
  rt::RuntimeInstall drm_read;
  if (record.store_drm.empty() || (record.store_drm == "none" && record.store_drm_rule < rt::kDenuvoLayoutRule))
    if (auto value = EpicStoreDrm(GameOf(record), HostPath(record.install_path)); !value.empty()) {
      drm_read = record;
      drm_read.store_drm = std::move(value);
      drm_read.store_drm_rule = EpicStoreDrmRule(drm_read.store_drm);
      // Published from what was read even if the record can't keep it: the next Play reads the programs again.
      Log("store drm app=" + std::to_string(record.runtime_number) + " " +
          (record.store_drm.empty() ? std::string("unknown") : record.store_drm) + "->" + drm_read.store_drm +
          " (programs read)");
      if (const auto written = c.repository.Update(drm_read); !written.ok())
        Log("store drm app=" + std::to_string(record.runtime_number) + " not recorded: " + written.message());
      publishing = &drm_read;
    }
  auto refused = PublishSavedSettings(c, *publishing, published, steam_account_known, prepare_again, code, force, false,
                                      setup_program);
  // The publication makes its folders (control, profiles, input) 0700: an open bottle's are opened once.
  if (refused.empty() && c.installer->OpensBottle(record) && rt::BottleNeedsOpening(HostPath(record.data_root)) &&
      c.coordinator->Activity(record.title_id) == rt::NativeActivity::kStopped)
    SettleBottle(c, record, "publish");
  if (refused.empty() || !upgrade_only) return refused;
  Log("settings update app=" + std::to_string(record.runtime_number) + " unowned upgrade deferred, owned publication kept: " +
      refused);
  if (prepare_again) *prepare_again = false;
  if (upgrade_deferred) *upgrade_deferred = refused;
  // One that left a journal waits for recovery like any other update (Play refuses it).
  const auto current = c.records.Find(record.install_id);
  if (!current || current->journal) return refused;
  // As before the upgrade existed: Play brings the Steam files in line; startup leaves them.
  return steam_account_known ? ApplyPreparationSteps(c, *current, true) : std::string{};
}

std::string RuntimeHost::PublishSavedSettings(Composition& c, const rt::RuntimeInstall& record, bool* published,
                                              bool steam_account_known, bool* prepare_again, std::string* code,
                                              bool force, bool defaults_published, const std::string& setup_program) {
  const EpicSignInPinScope epic_sign_in_pin(*this);
  if (code) code->clear();
  // Refusals only a new preparation gets past (the title's recipe or settings can't be published again).
  const auto again = [prepare_again](std::string message) {
    if (prepare_again) *prepare_again = true;
    return message;
  };
  const auto stored = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  auto saved = stored.value_or(rt::GameSettingsRecord{});
  // A forced publication republishes the title's own revision for another runtime, so it needs the saved settings of
  // that revision or a newer one: Playden defaults standing in for a missing or unreadable record are not they.
  if (force && (!stored ? !(defaults_published && record.settings_revision == 0) : saved.revision < record.settings_revision)) {
    Log("forced republish skipped app=" + std::to_string(record.runtime_number) + " saved=" +
        (stored ? std::to_string(saved.revision) : std::string("none")) +
        " title=" + std::to_string(record.settings_revision));
    return {};
  }
  // Run launcher or setup: the saved settings with that program and the Mouse controller preset (its rows as the preset
  // sets them, so a recipe's or the player's controller choices don't hide the pointer) in their place. The title
  // keeps that profile until the next publication without one puts the saved settings back (RuntimeInstall::
  // setup_program), whatever their revision.
  const bool restoring = setup_program.empty() && !record.setup_program.empty();
  // With launcher mode the game's own controls stay for the game the program starts, and the program gets the
  // launcher preset.
  const bool run_launcher_mode = !setup_program.empty() && TitleKit(c, record).launcher_mode;
  if (!setup_program.empty()) {
    auto& overrides = saved.overrides;
    std::erase_if(overrides, [&](const auto& entry) {
      static const std::set<std::string> program = {"program", "architecture", "program_folder", "program_arguments",
                                                    "start_check"};
      return program.count(entry.first) || (!run_launcher_mode && entry.first.rfind("button.", 0) == 0);
    });
    overrides["launch_option"] = rt::kProgramEntryId;
    overrides["program"] = setup_program;
    if (run_launcher_mode) {
      overrides["start_through_launcher"] = "on";
    } else {
      overrides["controller_preset"] = "mouse";
      for (const auto& [id, value] : rt::ControllerPresetInputs().at("mouse")) overrides[id] = value;
      // No controller layout either: it would replace the Mouse preset.
      overrides["controller_layout"] = "";
      // Nor a Touchpad hold swap away from it: the run stays on the Mouse preset.
      overrides["touchpad_hold"] = "off";
      overrides["touchpad_hold_layout"] = "";
    }
  }
  // A game whose folder moved (RuntimeInstall::moved_from) is published again at its revision, so
  // its descriptor, profile and dxvk.conf name the new folder.
  const bool moved = !record.moved_from.empty();
  // So is an owned publication the kit can replace by an unowned one (folders opened for mods).
  // So is a USB game the other way round: naming no mount once its title can find the drive, and naming its mount
  // once a copy on another drive would make the title refuse.
  const bool unowned_upgrade = !moved && (NeedsUnownedPublication(c, record) || NeedsDrivePublication(c, record));
  if (unowned_upgrade) Log("settings update app=" + std::to_string(record.runtime_number) + " publishes the game folder unowned");
  // The recipe the title plays under (applied), and the one the player wants now. They differ after
  // the player chose a community recipe, another revision of it, or Playden's own recipe again: the
  // switch is this publication, built from the new recipe, and the record names it only once the
  // publication commits. A wanted recipe the kit (or the title's older runtime) can't run, or whose
  // object the cache lost, never replaces the applied one: the game keeps playing as before and the
  // sheet shows why (RuntimeSnapshot::recipe_fallbacks). Decided on every call, so a choice that fell
  // back once is switched to by the next Play, Apply settings or Update once its object is cached or
  // the kit fits, whatever the settings revision.
  const bool applied_is_community = rt::IsInstalledCommunityRecipeId(record.recipe_id);
  const rt::GameRecipe* applied = RecipeOf(c, record);
  const rt::GameRecipe* recipe = applied;
  rt::RecipeSelection selection;
  bool switching = false;
  std::string switch_failure;
  if (c.kit) {
    selection = SelectRecipeFor(c, GameOf(record), record.runtime_number, &record, saved);
    if (selection.community) {
      switching = rt::InstalledRecipeId(selection.recipe->id) != record.recipe_id ||
                  rt::RecipeVersionTag(*selection.recipe) != record.recipe_version;
      if (switching) recipe = selection.recipe;
    } else if (applied_is_community && saved.community_recipe.id.empty()) {
      // Back to Playden's own recipe: the shipped one, else the one generated when the game was prepared.
      if (selection.recipe) { switching = true; recipe = selection.recipe; }
      else switch_failure = "Playden has no recipe of its own for this game, so it keeps the community recipe.";
    }
    Publish([&](RuntimeSnapshot& s) {
      if (selection.fallback_reason.empty()) s.recipe_fallbacks.erase(record.runtime_number);
      else s.recipe_fallbacks[record.runtime_number] = selection.fallback_reason;
      if (!switch_failure.empty()) s.recipe_switch_failures[record.runtime_number] = "The switch didn't finish: " + switch_failure;
    });
  }
  // "Steam features" only swaps the game's own files, so it follows the saved value at once. So do the
  // steps a recipe switch that committed did not get to (its registry values): once they are in, and
  // the wanted recipe is the applied one, the switch is finished. run_steps: false when they already ran.
  const auto settled = [&](bool run_steps) {
    const auto steps = run_steps ? ApplyPreparationSteps(c, record, steam_account_known) : std::string{};
    if (steps.empty() && selection.fallback_reason.empty() && switch_failure.empty())
      Publish([&](RuntimeSnapshot& s) { s.recipe_switch_failures.erase(record.runtime_number); });
    return steps;
  };
  // The presets file can disappear, become unreadable, or be restored without changing the
  // game's revision. Compare the resulting profile even at the same revision in that case.
  const bool refresh_player_preset = rt::IsMyPresetId(saved.preset_id) && saved.revision == record.settings_revision;
  const bool usual = !force && !switching && setup_program.empty() && !restoring &&
                     saved.revision <= record.settings_revision && !moved && !unowned_upgrade;
  // So can a recipe Playden ships, changed in place by a Playden update (same id and version, #1319): the game
  // takes it at its next Play or Apply settings, and an unchanged profile isn't published again. Only a refresh:
  // whatever would refuse it before the publication starts leaves the game playing as published (refresh_steps_ran
  // says whether the steps ran on the way).
  // And a game with Ubisoft Connect's loader, whose serving can change without its revision (its Steam page read, a
  // new pack): the publisher's arguments in its profile follow. And a game whose Steam page was read for Denuvo
  // (RuntimeInstall::store_drm): DRM system calls = Automatic follows it.
  const bool publisher_candidate = [&] {
    if (!usual || refresh_player_preset) return false;
    PublisherOf(c, record);
    const auto cached = c.install_publishers.find(record.install_id);
    return cached != c.install_publishers.end() && cached->second.listed_by.has_value();
  }();
  // And a game whose recipe took the pack's program after it was prepared (AdoptPublisherProgram): its next Play
  // starts that program, unless the player chose one (GTA IV, #1471: Steam's stub only starts an installer).
  // So does a settings-only community recipe whose program is the generated recipe's, unless the recipe names one.
  const bool publisher_program_candidate = [&] {
    if (!usual || refresh_player_preset || !applied || record.launch_entry_id == rt::kPublisherEntryId ||
        saved.overrides.count("launch_option") || saved.overrides.count("program"))
      return false;
    if (applied_is_community) {
      bool names_program = false;
      if (!SettingsOnlyProgramSource(c, record, &names_program) || names_program) return false;
    } else if (!rt::IsGeneratedRecipeId(applied->id)) {
      return false;
    }
    return std::any_of(applied->launch_entries.begin(), applied->launch_entries.end(),
                       [](const rt::LaunchEntry& entry) { return entry.id == rt::kPublisherEntryId; });
  }();
  // A community recipe never changes in place (a settings-only one only with Playden's program, above), but DRM system
  // calls = Automatic can follow a page read since: only when the title takes the switch, the row is left at
  // Automatic, and the published profile disagrees with the page.
  const bool drm_candidate = [&] {
    if (!usual || refresh_player_preset || record.store_drm.empty() || !c.kit || !TitleKit(c, record).syscall_dispatch)
      return false;
    if (const auto row = saved.overrides.find("syscall_dispatch"); row != saved.overrides.end() && row->second != "auto")
      return false;
    std::string published;
    const auto path = HostPath(record.data_root) / "library/profiles" / (record.default_profile_id + ".profile");
    if (const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC); fd >= 0) {
      char chunk[4096];
      for (ssize_t count; (count = ::read(fd, chunk, sizeof(chunk))) > 0;)
        published.append(chunk, static_cast<std::size_t>(count));
      close(fd);
    }
    const bool dispatching = published.find("env = PW_SYSCALL_DISPATCH=1\n") != std::string::npos;
    return dispatching != (record.store_drm == "denuvo");
  }();
  // An Epic game whose published profile names epic-launch.exe when its program now starts on its own, or the other way
  // round (Epic sign-in, EpicSignIn): a title published before Playden told the game program from Epic's (#1451).
  const bool epic_candidate = [&] {
    if (!usual || refresh_player_preset || GameOf(record).store != Store::kEpic || !c.kit) return false;
    std::string published;
    const auto path = HostPath(record.data_root) / "library/profiles" / (record.default_profile_id + ".profile");
    if (const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC); fd >= 0) {
      char chunk[4096];
      for (ssize_t count; (count = ::read(fd, chunk, sizeof(chunk))) > 0;)
        published.append(chunk, static_cast<std::size_t>(count));
      close(fd);
    }
    if (published.empty()) return false;
    std::string launcher = rt::kEpicLauncherRelativePath;
    std::replace(launcher.begin(), launcher.end(), '/', '\\');
    const bool names_launcher = published.find("\\" + launcher + "\n") != std::string::npos;
    return names_launcher != EpicSignIn(c, record, {});
  }();
  // A game under a settings-only community recipe that leaves Video decoding to Playden, published before Playden set it
  // for the game (ApplyGameDefaults). The bottle's Direct3D 12 files follow at Play (Direct3D12Step), so the profile has
  // to as well (#1560).
  const bool video_candidate = [&] {
    if (!usual || refresh_player_preset || !applied || !applied_is_community || saved.overrides.count("video_decoding"))
      return false;
    const auto row = applied->defaults.find("video_decoding");
    if (row == applied->defaults.end() || row->second != "memory") return false;
    std::string published;
    const auto path = HostPath(record.data_root) / "library/profiles" / (record.default_profile_id + ".profile");
    if (const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC); fd >= 0) {
      char chunk[4096];
      for (ssize_t count; (count = ::read(fd, chunk, sizeof(chunk))) > 0;)
        published.append(chunk, static_cast<std::size_t>(count));
      close(fd);
    }
    return !published.empty() && published.find("env = PW_MEDIA_NO_D3D11=") == std::string::npos;
  }();
  const bool refresh_recipe = usual && !refresh_player_preset && c.kit && applied && saved.revision == record.settings_revision &&
                              ((!applied_is_community && (!rt::IsGeneratedRecipeId(applied->id) || publisher_candidate)) ||
                               publisher_program_candidate || drm_candidate || epic_candidate || video_candidate);
  bool refresh_armed = false;
  bool refresh_steps_ran = false;
  // A refusal while switching is the switch not finishing: the game plays on with its applied recipe.
  const auto refuse = [&](std::string message) {
    if (refresh_recipe && !refresh_armed) {
      Log("settings refresh app=" + std::to_string(record.runtime_number) + " kept the published settings: " + message);
      if (prepare_again) *prepare_again = false;
      if (code) code->clear();
      return settled(!refresh_steps_ran);
    }
    if (switching)
      Publish([&](RuntimeSnapshot& s) { s.recipe_switch_failures[record.runtime_number] = "The switch didn't finish: " + message; });
    return message;
  };
  if (usual && !refresh_player_preset && !refresh_recipe) return settled(true);
  if (!c.kit) return "No verified runtime kit is installed.";
  if (saved.revision < record.settings_revision)
    return again("The game's saved settings are older than its PS5 title's; prepare it again.");
  if (!recipe) return refuse(again("Playden no longer knows how to start this game; prepare it again."));
  if (switching)
    Log("recipe switch app=" + std::to_string(record.runtime_number) + " from=" + record.recipe_id + ":" + record.recipe_version +
        " to=" + recipe->id + ":" + rt::RecipeVersionTag(*recipe));
  const auto resolved = RecordPreset(c, &saved);
  const rt::SettingsPreset* preset = resolved ? &*resolved : nullptr;
  // The run's buttons are the Mouse preset's (runtime/input/mouse.input): the recipe's and the settings preset's
  // bindings stay out of it, and the recipe's locks don't keep its program or controls.
  std::optional<rt::GameRecipe> run_recipe;
  std::optional<rt::SettingsPreset> run_preset;
  if (!setup_program.empty()) {
    const auto button = [](const auto& entry) { return entry.first.rfind("button.", 0) == 0; };
    run_recipe = *recipe;
    // The recipe's graphics came from the program the game was prepared for. An OpenGL program among Direct3D ones
    // can't draw with those, unless the player chose them or the recipe requires them.
    const auto chosen_graphics = saved.overrides.find("graphics");
    const bool player_graphics = chosen_graphics != saved.overrides.end() &&
                                 !rt::ChoiceFollowsGame(chosen_graphics->first, chosen_graphics->second);
    if (!player_graphics && !recipe->locked.count("graphics") &&
        rt::ProgramDrawsWithOpenGLOnly(HostPath(record.install_path).string(), setup_program))
      run_recipe->graphics = "opengl";
    if (!run_launcher_mode) std::erase_if(run_recipe->defaults, button);
    std::erase_if(run_recipe->locked, [&](const std::string& id) {
      if (run_launcher_mode) return id == "launch_option" || id == "program" || id == "start_through_launcher";
      static const std::set<std::string> controls = {"launch_option", "program", "controller_preset", "controller",
                                                     "pointer_stick", "pointer_speed", "controller_layout"};
      return controls.count(id) || id.rfind("button.", 0) == 0;
    });
    recipe = &*run_recipe;
    if (preset && !run_launcher_mode) {
      run_preset = *preset;
      std::erase_if(run_preset->settings, button);
      preset = &*run_preset;
    }
  }
  const auto kit = TitleKit(c, record);
  // Another program or folder chosen in Game settings: the PS5 title and the bottle stay, and
  // the install record names the new program when this publication commits (Reconcile), so a
  // crash in between resumes with it. Callers run this only while the game is stopped.
  auto next = record;
  if (const auto refused = FollowChosenLaunch(*recipe, preset, kit, saved, &next, switching); !refused.empty())
    return refuse(refused);
  // The publication carries the recipe it is built from; the record takes it at the commit (Reconcile,
  // like the program above).
  next.recipe_id = rt::InstalledRecipeId(recipe->id);
  next.recipe_version = rt::RecipeVersionTag(*recipe);
  // An unowned folder is published as it is, so one made over FTP (root's, 0755) is opened up
  // before dxvk.conf is written into it, as preparation does.
  if (kit.game_root_unowned) {
    const auto working = WorkingFolder(next.launch_working_directory, next.launch_path, next.launch_in_install_root);
    if (const auto unwritable = EnsureWritable(next.install_path, working); !unwritable.empty()) return refuse(unwritable);
  }
  // SteamStub unpacking and the Steam emulator follow the program that starts now. A recipe switch
  // runs the steps after its publication commits instead, so a publication that fails leaves the
  // bottle as the applied recipe had it.
  // Epic's launch config and the game program's Windows Version follow the program this publication names: staged
  // by the steps, applied once it commits (or when nothing needs publishing), dropped on any other way out, so a
  // refused publication never leaves Home starting a program the install record doesn't name.
  struct PendingEpicLaunchGuard {
    RuntimeHost& host;
    ~PendingEpicLaunchGuard() { host.DropPendingEpicLaunch(); }
  } pending_epic_launch_guard{*this};
  if (!switching) {
    epic_launch_deferred_ = true;
    const auto steamworks = ApplyPreparationSteps(c, next, steam_account_known, run_launcher_mode, setup_program);
    epic_launch_deferred_ = false;
    if (!steamworks.empty()) return steamworks;
    refresh_steps_ran = true;
  }
  rt::SettingsLaunchInput input;
  input.recipe = recipe;
  // The player's layout templates name the game's own controls in the Touchpad hold notice.
  if (config_.my_templates) input.layout_names = rt::MyTemplateNames(config_.my_templates());
  input.record = saved;
  // The program and its folder are the install record's; the switch above moved them to the
  // settings' choice.
  auto& overrides = input.record.overrides;
  overrides["launch_option"] = next.launch_entry_id;
  if (next.launch_entry_id == rt::kProgramEntryId) {
    overrides["program"] = next.launch_path;
    // Its architecture comes from the file, whatever the sheet says now.
    const auto architecture = rt::GameProgramArchitecture(HostPath(next.install_path).string(), next.launch_path);
    if (!architecture.empty()) overrides["architecture"] = architecture;
  } else {
    overrides.erase("program");
  }
  // "." is the install root, empty the program's own folder (BuildEffectiveSettings).
  overrides["program_folder"] = next.launch_in_install_root ? std::string(".") : next.launch_working_directory;
  input.preset = preset;
  input.kit = kit;
  input.target = {next.default_profile_id, next.install_path, UsbSearchRoot(c, next), SteamLibraryFolder(input.kit, next)};
  PublisherHelperTarget(c, next, &input.target);
  EpicLauncherTarget(c, next, setup_program, &input.target);
  input.runtime_dir = config_.runtime_dir;
  rt::SettingsLaunchPlan plan;
  std::string reason;
  if (!rt::BuildSettingsLaunchPlan(input, &plan, &reason)) {
    Log("settings update plan refused app=" + std::to_string(record.runtime_number) + ": " + reason);
    return refuse(again("The settings could not be applied: " + reason));
  }
  if (plan.app_id != record.runtime_number || plan.recipe_id != next.recipe_id || plan.recipe_version != next.recipe_version ||
      plan.launch_entry_id != next.launch_entry_id || plan.profile_id != record.default_profile_id)
    return refuse(again("The settings no longer match this game's PS5 title; prepare it again."));
  // A forced publication runs only when the new runtime changes what the settings write (120 Hz output), so a
  // respin that changes nothing there keeps its publication, registration and bottle as they are.
  // So is a program's run, or the return from one, that publishes what the title already has. A recipe
  // switch always publishes: its descriptor names the new recipe.
  if ((force || refresh_player_preset || refresh_recipe || !setup_program.empty() || restoring) && !switching) {
    // POSIX reads, as elsewhere here: the PS5 libc++ has no locale support for file streams.
    const auto read = [](const std::filesystem::path& path) {
      std::string bytes;
      const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd < 0) return bytes;
      char chunk[4096];
      for (ssize_t count; (count = ::read(fd, chunk, sizeof(chunk))) > 0;)
        bytes.append(chunk, static_cast<std::size_t>(count));
      close(fd);
      return bytes;
    };
    const auto profile = HostPath(record.data_root) / "library/profiles" / (plan.profile_id + ".profile");
    const auto config = HostPath(record.install_path) / WorkingFolder(next.launch_working_directory, next.launch_path,
                                                                                 next.launch_in_install_root) /
                        "dxvk.conf";
    if (read(profile) == plan.profile_bytes && read(config) == plan.dxvk_config) {
      CommitPendingEpicLaunch();  // nothing to publish: the record already names what was staged
      if (restoring) return MarkSetupProgram(c, record.install_id, {});
      if (refresh_recipe) return settled(false);
      return refresh_player_preset ? ApplyPreparationSteps(c, record, steam_account_known) : std::string{};
    }
    if (refresh_recipe)
      Log("settings refresh app=" + std::to_string(record.runtime_number) + " publishes again: the profile from recipe " +
          record.recipe_id + " differs from the published one" + (publisher_candidate ? " (the publisher pack's listing)" : "") +
          (publisher_program_candidate ? " (the publisher's program)" : "") +
          (drm_candidate ? " store_drm=" + record.store_drm : std::string()) +
          (epic_candidate ? " (Epic sign-in)" : ""));
  }
  // Recorded before the program's profile is published, so a publication cut off part way still gets the saved
  // settings back.
  if (!setup_program.empty())
    if (const auto marked = MarkSetupProgram(c, record.install_id, setup_program); !marked.empty()) return marked;
  const auto transaction = config_.uuid();
  if (!transaction) return refuse("No secure random source for the settings update.");
  std::vector<std::filesystem::path> restored_folders;
  if (record.moved_from.empty())
    restored_folders = RestorePublishedFolder(HostPath(record.install_path),
                                              WorkingFolder(record.launch_working_directory, record.launch_path,
                                                            record.launch_in_install_root),
                                              rt::PublishedGameRootUnowned(record, config_.host_namespace_prefix) ==
                                                      std::optional<bool>(false) ? 0755 : 0777);
  for (const auto& folder : restored_folders) Log("settings update restored missing folder " + folder.string());
  rt::SettingsPublicationRequest request;
  request.transaction_id = *transaction;
  request.kit_id = c.kit->view.kit_id;
  request.install = next;
  request.install.settings_revision = saved.revision;  // the revision the update commits
  request.plan = std::move(plan);
  request.registry_unix_time = config_.unix_time();
  refresh_armed = true;  // from here a refusal is the publication's, as for any other update
  const auto requested = c.owner->Request(request, c.request_directory);
  Log("settings update request app=" + std::to_string(record.runtime_number) + " transaction=" + request.transaction_id +
      " revision=" + std::to_string(record.settings_revision) + "->" + std::to_string(saved.revision) + " state=" +
      std::to_string(static_cast<int>(requested.state)) + " code=" + requested.code + " message=" + requested.message);
  if (requested.state != rt::PackageActionState::kComplete) {
    // A later try would not know these were made for it.
    for (auto folder = restored_folders.rbegin(); folder != restored_folders.rend(); ++folder) rmdir(folder->c_str());
    if (code) *code = requested.code;
    return refuse("The settings could not be applied: " + requested.message);
  }
  const auto armed = c.records.Find(record.install_id);
  if (!armed) return refuse("The game's install record is missing.");
  const auto resumed = c.owner->ResumeRequested(*armed, c.request_directory, config_.host_namespace_prefix);
  Log("settings update resume app=" + std::to_string(record.runtime_number) + " state=" +
      std::to_string(static_cast<int>(resumed.state)) + " code=" + resumed.code + " message=" + resumed.message);
  // Removed again unless the new settings start the program in or below them, and the title's start check
  // needs them; a folder with anything in it stays.
  if (resumed.state == rt::PackageActionState::kComplete) {
    const auto used = (HostPath(record.install_path) /
                       WorkingFolder(next.launch_working_directory, next.launch_path, next.launch_in_install_root))
                          .lexically_normal().generic_string() + "/";
    for (auto folder = restored_folders.rbegin(); folder != restored_folders.rend(); ++folder)
      if (used.rfind(folder->lexically_normal().generic_string() + "/", 0) != 0) rmdir(folder->c_str());
  }
  // The title's start check now finds the new folder.
  if (moved && resumed.state == rt::PackageActionState::kComplete)
    if (const auto current = c.records.Find(record.install_id))
      c.admission[record.install_id] = c.installer->QuickAdmission(*current);
  // The upgrade alone is optional: one that failed before its publication began (the request
  // arm is still on the record) is dropped, and the game keeps playing under its owned publication.
  if (resumed.state != rt::PackageActionState::kComplete && unowned_upgrade && saved.revision == record.settings_revision)
    DropUpgradeRequest(c, record.install_id, resumed.message);
  PublishInstalls(c, record.install_id);
  // A failed update keeps its journal, so Play waits until Resume on the PS5 title finishes it.
  if (resumed.state != rt::PackageActionState::kComplete) {
    if (code) *code = resumed.code;
    return refuse("The settings could not be applied: " + resumed.message);
  }
  if (published) *published = true;
  RemoveFinishedRequests(c);
  // The publication committed: the Epic launch config and Windows Version staged for it take effect.
  CommitPendingEpicLaunch();
  // The steps ran before this publication rewrote dxvk.conf; the saved GPU follows the file it left.
  if (!switching)
    if (const auto current = c.records.Find(record.install_id)) SavedGpuIdAfterPublish(c, *current);
  if (switching) {
    // The record names the new recipe now: the owner markers follow it, then the bottle and the game's
    // files get what the new recipe asks for (its registry values, the earlier recipe's removed). A
    // failure here leaves the switch unfinished; the next Play or Apply settings runs both again.
    const auto current = c.records.Find(record.install_id);
    if (!current) return refuse("The game's install record is missing.");
    if (const auto rebound = RebindRecipeMarkers(c, *current); !rebound.empty()) return refuse(rebound);
    if (const auto steps = ApplyPreparationSteps(c, *current, steam_account_known); !steps.empty()) return refuse(steps);
    Publish([&](RuntimeSnapshot& s) { s.recipe_switch_failures.erase(record.runtime_number); });
    PublishInstalls(c, record.install_id);
  }
  if (const auto current = c.records.Find(record.install_id)) OpenGameFolders(c, *current);
  if (moved) FinishGamesMove(c);
  if (restoring) return MarkSetupProgram(c, record.install_id, {});
  return {};
}

std::string RuntimeHost::MarkSetupProgram(Composition& c, const std::string& install_id, const std::string& program) {
  auto record = c.records.Find(install_id);
  if (!record) return "The game's install record is missing.";
  if (record->setup_program == program) return {};
  Log("setup program app=" + std::to_string(record->runtime_number) + " " +
      (program.empty() ? "done: " + record->setup_program : "runs once: " + program));
  record->setup_program = program;
  const auto written = c.repository.Update(*record);
  PublishInstalls(c, install_id);
  return written.ok() ? std::string{} : "The program's run could not be recorded: " + written.message();
}

bool RuntimeHost::MoveGames(Composition& c, std::string* error) {
  auto move = config_.moved_games_root ? config_.moved_games_root() : std::nullopt;
  auto journal = rt::LoadLayoutJournal(config_.state_root);
  const bool rename_pending = config_.layout_paths && journal && journal->step == "games";
  const auto console_path = [this](const std::filesystem::path& path) {
    if (config_.host_namespace_prefix.empty()) return path.string();
    return (std::filesystem::path("/") / path.lexically_relative(config_.host_namespace_prefix)).string();
  };
  if (rename_pending) move = std::make_pair(console_path(config_.layout_paths->app_root / "games"),
                                           console_path(config_.layout_paths->games_root));
  if (!move) return true;
  for (auto* path : {&move->first, &move->second})
    if (!config_.host_namespace_prefix.empty()) {
      const auto relative = std::filesystem::path(*path).lexically_relative(config_.host_namespace_prefix);
      if (!relative.empty() && *relative.begin() != "..") *path = (std::filesystem::path("/") / relative).string();
    }
  // All leases precede every activity check and survive the rename AND record rewrite.
  std::vector<platform::ManagedFileLock> leases;
  const auto postpone = [&](const std::string& why) {
    Log("layout games postponed: " + why);
    struct stat old_games{};
    if (rename_pending && ::lstat((config_.layout_paths->app_root / "games").c_str(), &old_games) == 0 &&
        S_ISDIR(old_games.st_mode)) return true;
    *error = "The games move could not finish: " + why;
    return false;
  };
  for (const auto& record : c.repository.Snapshot()) {
    if (!rt::RebaseInstallPath(record.install_path, move->first, move->second)) continue;
    const auto rebased = rt::RebaseInstallPath(record.install_path, move->first, move->second);
    // Missing game folders have nothing Home can be using at either location.
    bool present = false;
    for (const auto& path : {record.install_path, *rebased}) {
      std::error_code status_error;
      present |= std::filesystem::is_directory(HostPath(path), status_error);
      if (status_error && status_error != std::errc::no_such_file_or_directory)
        return postpone("the game folder " + path + " cannot be inspected: " + status_error.message());
    }
    if (!present) continue;
    const auto control_path = HostPath(record.data_root) / ".playden-control";
    auto control = platform::ManagedDirectory::Open(control_path, platform::DirectoryPolicy::kOpenTree);
    auto lease = control ? platform::ManagedFileLock::Acquire(*control, "publication.lock", platform::LockMode::kPublisher)
                         : std::nullopt;
    if (!lease) return postpone("the publication lock for " + record.title_id + " is unavailable or held");
    leases.push_back(std::move(*lease));
  }
  if (rename_pending) {
    auto ops = config_.layout_operations;
    ops.defer_games = false;
    ops.as_root = config_.as_root;
    ops.log = [this](const std::string& line) { Log(line); };
    ops.title_running = [&c](const std::string& title) -> std::optional<bool> {
      const auto activity = c.coordinator->Activity(title);
      if (activity == rt::NativeActivity::kUnknown) return std::nullopt;
      return activity != rt::NativeActivity::kStopped;
    };
    const auto moved = rt::MigrateLayout(*config_.layout_paths, ops);
    if (!moved.runtime_ready) { *error = moved.notice; return false; }
    if (!moved.games_moved) return true;
  }
  if (!MoveGameRecords(c)) { *error = "The moved games' records could not be saved."; return false; }
  return true;
}

bool RuntimeHost::MoveGameRecords(Composition& c) {
  c.games_move = config_.moved_games_root ? config_.moved_games_root() : std::nullopt;
  if (!c.games_move) return true;
  if (!config_.host_namespace_prefix.empty()) {
    for (auto* path : {&c.games_move->first, &c.games_move->second}) {
      const auto relative = std::filesystem::path(*path).lexically_relative(config_.host_namespace_prefix);
      if (!relative.empty() && *relative.begin() != "..") *path = (std::filesystem::path("/") / relative).string();
    }
  }
  const auto& [from, to] = *c.games_move;
  // Records on other drives (USB, M.2) stay; the ones under the old root name the new one and
  // keep the old one until a publication names the new folder.
  std::vector<rt::RuntimeInstall> moved;
  for (auto record : c.repository.Snapshot()) {
    const auto path = rt::RebaseInstallPath(record.install_path, from, to);
    if (!path) continue;
    record.moved_from = record.install_path;
    record.install_path = *path;
    moved.push_back(std::move(record));
  }
  if (!moved.empty()) {
    const auto written = c.repository.UpdateAll(moved);
    Log("layout move records=" + std::to_string(moved.size()) + " from=" + from + " to=" + to + " " +
        (written.ok() ? std::string("rewritten") : "failed: " + written.message()));
    // Nothing is marked done while the records still name the old root.
    if (!written.ok()) { c.games_move.reset(); return false; }
  }
  const auto indexes = RebaseCloudIndexes(HostPath(to) / ".playden-saves", from, to);
  if (indexes) Log("layout move cloud indexes=" + std::to_string(indexes));
  return true;
}

namespace {
// A Ready game whose publication still names the mount its USB drive had.
bool NeedsDriveUpdate(const rt::RuntimeInstall& record) {
  return record.state == rt::PreparationState::kReady && !record.moved_from.empty() &&
         record.moved_from != record.install_path &&
         platform::WithoutUsbMountNumber(record.moved_from) == platform::WithoutUsbMountNumber(record.install_path);
}
}  // namespace

void RuntimeHost::RunDriveUpdateStep(Composition& c) {
  constexpr auto kBusyRetry = std::chrono::seconds(3);
  const auto finish = [&](std::size_t total) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      drive_updates_pending_ = false;
    }
    Publish([&](RuntimeSnapshot& s) { s.drive_updates_done = total; s.drive_updates_total = total; });
  };
  const auto left = [&] {
    std::vector<rt::RuntimeInstall> records;
    for (const auto& record : c.repository.Snapshot())
      if ((NeedsDriveUpdate(record) || NeedsDrivePublication(c, record)) && !drive_update_tried_.count(record.install_id))
        records.push_back(record);
    return records;
  };
  const auto total = Snapshot().drive_updates_total;
  const auto records = left();
  if (records.empty() || !c.kit) return finish(total);
  // A game that is running or needs its title's recovery holds back only itself. Recovery is not this job's to do,
  // so that game counts as not updated; a running one is tried again once nothing else is left.
  const rt::RuntimeInstall* next = nullptr;
  std::size_t needs_recovery = 0;
  for (const auto& candidate : records) {
    if (candidate.journal) {
      Log("drive update app=" + std::to_string(candidate.runtime_number) + " failed: its title needs recovery");
      drive_update_tried_.insert(candidate.install_id);
      ++needs_recovery;
    } else if (!next && MaintenanceRefusal(c, candidate).empty()) {
      next = &candidate;
    }
  }
  if (needs_recovery) {
    const auto remaining = left().size();
    Publish([&](RuntimeSnapshot& s) {
      s.drive_updates_done = total > remaining ? total - remaining : 0;
      s.drive_updates_failed += needs_recovery;
    });
  }
  if (!next) {
    if (left().empty()) return finish(total);
    std::lock_guard<std::mutex> lock(mutex_);
    drive_update_not_before_ = std::chrono::steady_clock::now() + kBusyRetry;
    return;
  }
  const auto& record = *next;
  bool published = false;
  std::string deferred;
  // The Steam account may not be known yet: install scripts wait for Play, the emulator's files for the account
  // (CatchUpSteamworks).
  const auto refused = RepublishSettings(c, record, &published, false, nullptr, &deferred);
  Log("drive update app=" + std::to_string(record.runtime_number) + " " +
      (published ? std::string("republished") : !deferred.empty() ? "deferred: " + deferred : "failed: " + refused));
  drive_update_tried_.insert(record.install_id);
  PublishInstalls(c, record.install_id);
  const auto remaining = left().size();
  // Whatever the reason, its publication still names the old mount.
  Publish([&](RuntimeSnapshot& s) {
    s.drive_updates_done = total > remaining ? total - remaining : 0;
    s.drive_updates_failed += published ? 0 : 1;
  });
}

bool RuntimeHost::RebaseUsbRecord(Composition& c, rt::RuntimeInstall record, const std::string& install_path) {
  const auto from = record.install_path;
  // What the publication names stays in moved_from, so a drive that goes back to its mount needs nothing published.
  // Published naming no mount, nothing does: only this record says where the drive is.
  const auto named = rt::PublishedGameRoot(record, config_.host_namespace_prefix);
  const auto published = record.moved_from.empty() ? from : record.moved_from;
  record.moved_from = published == install_path || (named && platform::IsUsbSearchPath(*named)) ? std::string() : published;
  record.install_path = install_path;
  const auto written = c.repository.UpdateAll({record});
  Log("usb drive follows app=" + std::to_string(record.runtime_number) + " from=" + from + " to=" + install_path + " " +
      (written.ok() ? std::string("rewritten") : "failed: " + written.message()));
  if (!written.ok()) return false;
  if (!config_.cloud_saves_root.empty()) RebaseCloudIndexes(HostPath(config_.cloud_saves_root), from, install_path);
  return true;
}

void RuntimeHost::FollowUsbDrives(Composition& c) {
  for (const auto& record : c.repository.Snapshot()) {
    // A publication in progress names its folder: it finishes first, and the next start follows.
    if (record.journal || platform::WithoutUsbMountNumber(record.install_path) == record.install_path) continue;
    auto program = record.launch_path;
    std::replace(program.begin(), program.end(), '\\', '/');
    const auto holds = [&](const std::string& root) {
      struct stat info{};
      const auto folder = HostPath(root);
      if (lstat(folder.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return false;
      return program.empty() || lstat((folder / program).c_str(), &info) == 0;
    };
    if (holds(record.install_path)) continue;
    std::vector<std::string> found;
    for (int number = 0; number < platform::kUsbMounts; ++number)
      if (const auto root = platform::OnUsbMount(record.install_path, number); holds(root)) found.push_back(root);
    if (found.size() == 1) RebaseUsbRecord(c, record, found.front());
    else if (found.size() > 1) Log("usb drive app=" + std::to_string(record.runtime_number) + " on " + std::to_string(found.size()) + " drives: stays");
  }
}

void RuntimeHost::FinishGamesMove(Composition& c) {
  if (!c.games_move) return;
  // Games not prepared yet (or failed) keep their mark; their next preparation publishes the new folder.
  // So does a Ready one whose folder is gone (installed again elsewhere): it can't be republished
  // (RepublishSettings), and Uninstall or Recreate bottle clears its mark.
  for (const auto& record : c.repository.Snapshot())
    if (!record.moved_from.empty() && record.state == rt::PreparationState::kReady &&
        !MissingGameFolder(HostPath(record.install_path), record))
      return;
  std::string error;
  const bool done = config_.finish_games_move && config_.finish_games_move(&error);
  Log(std::string("layout move ") + (done ? "done" : "not marked done: " + error));
  if (done) c.games_move.reset();
}

RuntimeRelocationResult RuntimeHost::RunRelocate(Composition& c, const RuntimeRelocation& request) {
  using Outcome = RuntimeRelocationResult::Outcome;
  const auto answer = [](Outcome outcome, std::string message = {}) {
    RuntimeRelocationResult result;
    result.outcome = outcome;
    result.message = std::move(message);
    return result;
  };
  const auto app = std::to_string(request.runtime_number);
  // A queued preparation names the old folder and would move the game back there (RunPrepare's
  // drive move): it goes first, and the caller tries again later.
  if (request.runtime_number != 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::any_of(prepare_requests_.begin(), prepare_requests_.end(),
                    [&](const auto& waiting) { return waiting.runtime_number == request.runtime_number; })) {
      Log("relocate app=" + app + " waits: a preparation is queued");
      return answer(Outcome::kBusy, "Finish setting up the game first.");
    }
  }
  std::optional<rt::RuntimeInstall> found;
  if (request.runtime_number != 0)
    for (const auto& record : c.repository.Snapshot())
      if (record.runtime_number == request.runtime_number) found = record;
  if (!found) {
    // No PS5 title: nothing names the folder but the caller's own records. Preparations run on
    // this worker too, so none starts until the files are in place.
    if (!request.move_files) return answer(Outcome::kDone);
    const auto moved = request.move_files();
    Log("relocate app=" + app + " to=" + request.to + " no title " + (moved.empty() ? "moved" : "failed: " + moved));
    return moved.empty() ? answer(Outcome::kDone) : answer(Outcome::kFailed, moved);
  }
  auto record = *found;
  if (record.install_path != request.to) {
    if (record.state == rt::PreparationState::kRemoving)
      return answer(Outcome::kBusy, "This game's PS5 title is being removed. Uninstall or Play finishes that first.");
    // As the 0.6 games move: the lease first, then the title's activity, both held through the
    // move and the record write.
    const auto control_path = HostPath(record.data_root) / ".playden-control";
    auto control = platform::ManagedDirectory::Open(control_path, platform::DirectoryPolicy::kOpenTree);
    auto lease = control ? platform::ManagedFileLock::Acquire(*control, "publication.lock", platform::LockMode::kPublisher)
                         : std::nullopt;
    if (!lease) {
      Log("relocate app=" + app + " waits: the publication lock for " + record.title_id + " is unavailable or held");
      return answer(Outcome::kBusy, "The game's PS5 title is in use. Close it, then try again.");
    }
    std::string refusal;
    if (record.state == rt::PreparationState::kReady) {
      refusal = MaintenanceRefusal(c, record);
    } else if (record.state == rt::PreparationState::kPreparing || record.state == rt::PreparationState::kRegistering) {
      // Staged titles name the old folder and nothing would republish them.
      refusal = "Finish setting up the game first.";
    } else if (record.journal) {
      refusal = "Finish the PS5 title's recovery first.";
    } else if (!record.title_id.empty()) {
      const auto activity = c.coordinator->Activity(record.title_id);
      if (activity == rt::NativeActivity::kUnknown) refusal = kActivityUnknown;
      else if (activity != rt::NativeActivity::kStopped) refusal = "Close the game first.";
    }
    if (!refusal.empty()) {
      Log("relocate app=" + app + " waits: " + refusal);
      return answer(Outcome::kBusy, refusal);
    }
    if (request.move_files) {
      if (const auto moved = request.move_files(); !moved.empty()) {
        Log("relocate app=" + app + " move failed: " + moved);
        return answer(Outcome::kFailed, moved);
      }
    }
    // One write names the new folder. A published title keeps the old one in moved_from until a
    // publication names the new folder; one never published has nothing to verify.
    const auto from = record.install_path;
    if (record.state == rt::PreparationState::kReady) record.moved_from = from;
    record.install_path = request.to;
    if (!request.volume_id.empty()) record.volume_id = request.volume_id;
    const auto written = c.repository.UpdateAll({record});
    Log("relocate app=" + app + " title=" + record.title_id + " from=" + from + " to=" + request.to + " " +
        (written.ok() ? std::string("record rewritten") : "failed: " + written.message()));
    PublishInstalls(c, record.install_id);
    if (!written.ok()) return answer(Outcome::kFailed, "The game's record could not be saved. Try again.");
    // The publication takes the lease itself.
  }
  const auto current = c.records.Find(record.install_id);
  if (!current || current->moved_from.empty() || current->state != rt::PreparationState::kReady)
    return answer(Outcome::kDone);
  // The marked republish, as after the 0.6 games move: same revision, the new folder in the
  // descriptor, profile and dxvk.conf; the old publication is checked against the new folder.
  if (const auto busy = MaintenanceRefusal(c, *current); !busy.empty()) {
    // Committed: Play and the next start publish it.
    Log("relocate app=" + app + " republish waits: " + busy);
    return answer(Outcome::kDone, busy);
  }
  bool published = false;
  std::string code;
  const auto refused = RepublishSettings(c, *current, &published, true, nullptr, nullptr, &code);
  if (refused.empty()) {
    Log("relocate app=" + app + " republished at " + request.to);
    return answer(Outcome::kDone);
  }
  if (!c.kit || !UnverifiableMovedPublication(code, refused)) {
    // Anything else (the title running or its activity unknown, the lease or the storage busy, no
    // kit): the record stays marked moved, and Play or the next start publishes it, as after the
    // 0.6 games move.
    Log("relocate app=" + app + " republish waits" + (code.empty() ? std::string() : " code=" + code) + ": " + refused);
    return answer(Outcome::kDone, refused);
  }
  // The moved publication can't be verified: as for a game installed again on another drive, the
  // old title goes, keeping its saves, and the game is prepared again where it is now.
  Log("relocate app=" + app + " republish failed code=" + code + ", removing the old title keeping saves: " + refused);
  auto result = answer(Outcome::kDone);
  result.prepare_again = true;
  Publish([&](RuntimeSnapshot& s) { s.removing_app = request.runtime_number; });
  const auto removed = RunRemove(c, request.runtime_number, false, true);
  PublishKeptBottles(c);
  Publish([&](RuntimeSnapshot& s) { s.removing_app.reset(); });
  if (!removed.empty()) {
    Log("relocate app=" + app + " old title removal stopped: " + removed);
    result.message = "The game's old PS5 title could not be removed yet. Play tries again.";
  }
  return result;
}

// Fresh facts for one launch, from the package layer, the bottle's start check
// and the console's inventory and activity. Runs on the worker; the application
// thread reuses the worker's latest result while it is fresh.
// A bottle opened up over FTP (a recursive chmod) fails an older title shell's start check: its modes go
// back first. A title whose shell has publication-open-modes keeps its bottle open (#868): one that isn't
// (made before, or put back for an older title) is opened, and Playden's publication files a recursive
// chmod widened go back to 0600. The title can't have started from a refused bottle, but one that is running
// or suspended (a chmod while it played) keeps its bottle as it is: a mode change reads as ESTALE there.
void RuntimeHost::HealBottle(Composition& c, const std::string& data_root, const std::string& title_id,
                             const rt::RuntimeInstall* record) {
  // With its title deleted nothing starts the bottle, and nothing says which modes it had: it stays as it is, so an
  // open one can still be copied over FTP before Recreate bottle (#1584).
  if (record && TitleFolderMissing(*record)) return;
  const auto bottle = HostPath(data_root);
  const bool open = record && c.installer->OpensBottle(*record);
  if (open ? !rt::BottleNeedsOpening(bottle) : !rt::BottleTooOpen(bottle)) return;
  if (!title_id.empty()) {
    const auto activity = c.coordinator->Activity(title_id);
    if (activity != rt::NativeActivity::kStopped) {
      Log("bottle heal skipped path=" + data_root + " title=" + title_id + " activity=" +
          std::to_string(static_cast<int>(activity)));
      return;
    }
  }
  if (open) {
    // The hives not while a settings publication is pending: its recovery compares their mode with the one it froze.
    const auto files = rt::TightenBottleFiles(bottle, [this](const std::string& line) { Log(line); }, !record->journal);
    Log("bottle heal open path=" + data_root + " files=" + std::to_string(files.tightened) +
        " left=" + std::to_string(files.foreign) + " failed=" + std::to_string(files.failed));
    SettleBottle(c, *record, "heal");
    return;
  }
  const auto healed = rt::TightenBottleModes(bottle, [this](const std::string& line) { Log(line); });
  Log("bottle heal path=" + data_root + " tightened=" + std::to_string(healed.tightened) +
      " left=" + std::to_string(healed.foreign) + " failed=" + std::to_string(healed.failed));
}

rt::LaunchPreflight RuntimeHost::Preflight(Composition& c, const rt::RuntimeInstall& record) {
  if (!pthread_equal(pthread_self(), application_thread_)) {
    HealBottle(c, record.data_root, record.title_id, &record);
    rt::LaunchPreflight p;
    p.capability_available = c.kit.has_value() && static_cast<bool>(config_.launch_title);
    const auto root = config_.host_namespace_prefix.empty()
        ? std::filesystem::path(record.install_path)
        : config_.host_namespace_prefix / std::filesystem::path(record.install_path).relative_path();
    struct stat info{};
    p.volume_mounted = lstat(root.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
    // One full inspection. Its publication check opens the title's publication the way
    // the title's start check does, so when it passes the start check passes; only a
    // refusal asks the diagnostic for its reason.
    const auto package = c.installer->Inspect(record);
    const auto admission = package.profile_published ? std::string("ok") : c.installer->AdmissionDiagnostic(record);
    c.admission[record.install_id] = admission;
    p.bottle_present = package.mutable_bottle_present && package.mutable_bottle_owned && admission == "ok";
    p.runtime_present = package.artifacts_valid;
    p.helper_valid = package.title_staged && package.manifest_matches && c.installer->TitleCurrent(record);
    p.profile_present = package.profile_published;
    p.settings_revision = package.profile_settings_revision;
    // The title's files and runtime were just checked above; the console's lists only
    // need to name this install's title (no second full inspection).
    const auto native = c.coordinator->QueryOwnership(record);
    p.title_owned = native.installed && native.owned_manifest_matches && !native.collision;
    p.inventory_confirmed = native.available && !native.scan_pending;
    p.activity = c.coordinator->Activity(record.title_id);
    c.preflights[record.install_id] = {p, config_.now_ms()};
    Log("play preflight install=" + record.install_id + " capability=" + std::to_string(p.capability_available) +
        " volume=" + std::to_string(p.volume_mounted) + " bottle=" + std::to_string(p.bottle_present) +
        " admission=" + admission + " runtime=" + std::to_string(p.runtime_present) +
        " helper=" + std::to_string(p.helper_valid) + " profile=" + std::to_string(p.profile_present) +
        " title=" + std::to_string(p.title_owned) + " inventory=" + std::to_string(p.inventory_confirmed) +
        " activity=" + std::to_string(static_cast<int>(p.activity)) + " revision=" + std::to_string(p.settings_revision) +
        (p.title_owned || native.reason.empty() ? std::string() : " title_reason=" + native.reason));
    return p;
  }
  const auto cached = c.preflights.find(record.install_id);
  if (cached == c.preflights.end() || config_.now_ms() - cached->second.second > kPreflightFreshMs ||
      config_.now_ms() < cached->second.second)
    return {};
  return cached->second.first;
}

rt::LaunchEvidence RuntimeHost::Evidence(Composition& c, const rt::RuntimeInstall& record,
                                         const std::string& session_id) {
  rt::LaunchEvidence evidence;
  evidence.state = rt::LaunchEvidenceState::kNone;
  const auto listed = c.sessions->Read(record, session_id);
  if (!listed.ok) {
    Log("play evidence install=" + record.install_id + " unavailable code=" + listed.code + " message=" + listed.message);
    return evidence;
  }
  for (const auto& session : listed.sessions) {
    if (session.session_id != session_id) continue;
    evidence.session_id = session.session_id;
    evidence.install_id = session.install_id;
    evidence.title_id = session.title_id;
    evidence.runtime_bundle_id = session.runtime_bundle_id;
    evidence.settings_revision = session.settings_revision;
    evidence.exit_code = session.exit_code;
    // A Playden handoff must come back as a Playden session.
    evidence.valid = session.origin == rt::SessionOrigin::kPlayden;
    switch (session.phase) {
      case rt::WrapperSessionPhase::kStarting: evidence.state = rt::LaunchEvidenceState::kStarting; break;
      case rt::WrapperSessionPhase::kRunning: evidence.state = rt::LaunchEvidenceState::kRunning; break;
      case rt::WrapperSessionPhase::kExited: evidence.state = rt::LaunchEvidenceState::kExited; break;
      case rt::WrapperSessionPhase::kFailed:
        evidence.state = rt::LaunchEvidenceState::kFailed;
        evidence.code = "wrapper-start-failed";
        evidence.message = "The game did not start.";
        break;
    }
  }
  return evidence;
}

void RuntimeHost::PublishLaunch(Composition& c, const rt::LaunchSnapshot& launch, std::optional<std::int64_t> played_seconds,
                                std::optional<double> run_seconds) {
  RuntimeLaunchView view;
  view.played_seconds = played_seconds;
  view.run_seconds = run_seconds;
  view.install_id = launch.install_id;
  view.state = launch.state;
  view.code = launch.code;
  view.message = launch.message;
  view.exit_code = launch.exit_code;
  if (const auto record = c.records.Find(launch.install_id)) {
    view.runtime_number = record->runtime_number;
    view.game = GameOf(record->game, record->runtime_number);
    view.title_id = record->title_id;
  }
  Publish([&](RuntimeSnapshot& s) {
    // The ended session's play time stays with it until another session starts.
    if (!view.played_seconds && s.launch && s.launch->install_id == view.install_id && s.launch->state == view.state) {
      view.played_seconds = s.launch->played_seconds;
      view.run_seconds = s.launch->run_seconds;
    }
    // So does what the publisher's refusal said about it (read once, when the session ended).
    if (s.launch && s.launch->install_id == view.install_id && s.launch->state == view.state &&
        s.launch->code == kLaunchPublisherNotActivated && view.code != kLaunchPublisherNotActivated) {
      view.code = s.launch->code;
      view.message = s.launch->message;
    }
    s.handoff_ready = launch.state == rt::LaunchState::kReadyToHandoff;
    if (launch.state == rt::LaunchState::kIdle && launch.install_id.empty()) s.launch.reset();
    else s.launch = view;
  });
}

void RuntimeHost::RunPlay(Composition& c, std::uint32_t app_id, const std::string& setup_program,
                          const rt::OnlineLaunch& online, bool untested_seen) {
  // The player waits on this Play: Microsoft's MFC may be downloaded for it, with a progress line.
  RedistWorkScope redist(redist_work_, true, app_id);
  std::optional<rt::RuntimeInstall> record;
  for (const auto& candidate : c.repository.Snapshot())
    if (candidate.runtime_number == app_id) record = candidate;
  rt::LaunchResult result;
  rt::LaunchSnapshot snapshot;
  std::string refusal_code;
  // The refusal is guidance written for the player (play_refusals_for_player), not a diagnostic for the logs.
  bool for_player = false;
  {
    std::lock_guard<std::mutex> lock(launch_mutex_);
    if (!c.launch) {
      result = rt::LaunchResult::Failure(rt::LaunchError::kPersistence, "Play is unavailable.");
      for_player = true;
    } else if (!record) {
      result = rt::LaunchResult::Failure(rt::LaunchError::kNotFound, "This game has no PS5 title yet.");
      for_player = true;
    } else if (const auto replaced = KitReplaced(c); !replaced.empty()) {
      result = rt::LaunchResult::Failure(rt::LaunchError::kPreflight, replaced);
      for_player = true;
    } else if (record->state == rt::PreparationState::kReady && FilesChanged(*record)) {
      // Its launch names the files from before the update: Prepare makes it again first.
      result = rt::LaunchResult::Failure(rt::LaunchError::kPreflight,
                                         "This game was updated. Press Play again to set it up for the new version.");
      for_player = true;
    } else if (const auto unwritable = EnsureWritable(record->install_path,
                                                      WorkingFolder(record->launch_working_directory, record->launch_path, record->launch_in_install_root));
               !unwritable.empty()) {
      // It names the folder, which the player can fix over FTP.
      result = rt::LaunchResult::Failure(rt::LaunchError::kPreflight, unwritable);
      for_player = true;
    } else {
      // Settings changed since the title's publication take effect now, while nothing of
      // the game runs: Home and Playden then start the same published profile.
      bool idle = false;
      if (c.launch_journal) {
        const auto pending = c.launch_journal->LoadPending();
        idle = pending.ok && !pending.session && !record->journal &&
               record->state == rt::PreparationState::kReady &&
               c.coordinator->Activity(record->title_id) == rt::NativeActivity::kStopped;
      }
      // A bottle opened over FTP is given its modes back before the settings below read it (#568): the
      // launch preflight heals it too, but only after them.
      if (idle) HealBottle(c, record->data_root, record->title_id, &*record);
      // A publisher game: the status its last session left first (an expired sign-in asks for a
      // new one), then its files, then the credential, the last of them.
      if (idle) ApplyPublisherStatus(c, *record, false, true);
      std::string settings;
      if (!setup_program.empty()) {
        // Another program for one run: its profile is published now, so nothing of the game may be running.
        if (!idle) {
          auto busy = MaintenanceRefusal(c, *record);
          settings = busy.empty() ? std::string("Close the game first.") : std::move(busy);
          for_player = true;
        } else if (!record->moved_from.empty()) {
          settings = "This game needs an update for Playden 0.6 first: press Play once.";
          for_player = true;
        } else {
          settings = RepublishSettings(c, *record, nullptr, true, nullptr, nullptr, nullptr, false, setup_program);
        }
        Log("play setup program app=" + std::to_string(app_id) + " program=" + setup_program + " " +
            (settings.empty() ? "published" : settings));
      } else if (!record->moved_from.empty()) {
        // Its folder moved in 0.6: the title starts only once its publication names the new one.
        if (!idle) {
          auto busy = MaintenanceRefusal(c, *record);
          settings = "This game needs an update for Playden 0.6 first: " + (busy.empty() ? "Close the game first." : busy);
          for_player = true;
        } else {
          Publish([&](RuntimeSnapshot& s) { s.play_progress[app_id] = kPlayUpdatingForLayout; });
          bool again = false;
          settings = RepublishSettings(c, *record, nullptr, true, &again);
          Publish([&](RuntimeSnapshot& s) { s.play_progress.erase(app_id); });
          if (!settings.empty())
            settings = "This game could not be updated for Playden 0.6: " + settings + (again ? kRecreateHint : "");
          Log("play moved app=" + std::to_string(app_id) + " " + (settings.empty() ? "republished" : settings));
        }
      } else if (idle) {
        // A recipe switch that committed but stopped before its markers followed finishes first.
        settings = RebindRecipeMarkers(c, *record);
        if (settings.empty()) {
          RefreshGeneratedRecipeDefaults(c, *record);
          const auto current = c.records.Find(record->install_id);
          if (!current) settings = "The game's install record is missing.";
          // A refresh that stopped halfway waits for recovery, which needs the bottle's registry as it is now.
          else if (current->journal) settings = "The game's settings update didn't finish. Choose Resume to finish it.";
          else settings = RepublishSettings(c, *current);
        }
      }
      bool placed = false;
      if (idle && settings.empty())
        settings = PlacePublisherCredential(c, *record, &refusal_code, &placed, nullptr,
                                            untested_seen ? UntestedCheck::kSeen : UntestedCheck::kAsk);
      // Saves the game wrote and FTP edits made since, once nothing of the bottle is held and
      // only when Play goes ahead: a refused Play changes no modes.
      std::optional<rt::RuntimeInstall> current;
      if (idle && settings.empty())
        if ((current = c.records.Find(record->install_id))) HandOverOnline(c, *current, online, "play");
      // A launcher or setup run publishes its own program and controls: "play setup program" names it instead.
      if (settings.empty() && setup_program.empty())
        if (const auto latest = current ? current : c.records.Find(record->install_id)) LogPlaySettings(c, *latest);
      if (refusal_code == kPlayRefusalPublisherUnsupported) for_player = true;
      result = settings.empty() ? c.launch->Request(record->install_id)
                                : rt::LaunchResult::Failure(rt::LaunchError::kPreflight, settings);
      // What this Play asked of the bridge once is for this start only, kept handoff or not.
      if (bool removed = false; current && !result.accepted &&
                                !rt::RemoveOnlineLaunch(HostPath(current->data_root) / "library/prefixes/game", &removed))
        Log("online launch app=" + std::to_string(app_id) + " could not be removed after a refused Play");
      else if (removed)
        Log("online launch app=" + std::to_string(app_id) + " removed: the Play was refused");
      // A game that does not start leaves no session behind, unless it is kept for the Home screen.
      bool removed = false;
      if (current && !result.accepted && OnlineHandoffFor(c, *current) != OnlineHandoff::kKept &&
          !rt::RemoveOnlineSignIn(HostPath(current->data_root) / "library/prefixes/game", &removed))
        Log("online session app=" + std::to_string(app_id) + " could not be removed after a refused Play");
      else if (removed)
        Log("online session app=" + std::to_string(app_id) + " removed: the Play was refused");
      if (!refusal_code.empty() && !result.accepted) result.code = refusal_code;
      // A refused request hands nothing to the game: its credential leaves the folder again.
      if (placed && !result.accepted) RemovePublisherCredentialFor(c, *record);
    }
    if (result.accepted) {
      snapshot = c.launch->Snapshot();
      PublishLaunch(c, snapshot);
    }
  }
  // A refused request leaves any pending session as it is; the refusal is
  // shown for this game only.
  Publish([&](RuntimeSnapshot& s) {
    ++s.plays_handled;
    if (result.accepted) s.play_refusals.erase(app_id);
    else s.play_refusals[app_id] = result.message.empty() ? "The game could not start." : result.message;
    // What it went ahead without (Microsoft's MFC), until a Play gets it.
    if (result.accepted && !redist_work_.notice.empty()) s.play_notices[app_id] = redist_work_.notice;
    else if (result.accepted) s.play_notices.erase(app_id);
    if (result.accepted || refusal_code.empty()) s.play_refusal_codes.erase(app_id);
    else s.play_refusal_codes[app_id] = refusal_code;
    if (result.accepted || !for_player || result.message.empty()) s.play_refusals_for_player.erase(app_id);
    else s.play_refusals_for_player.insert(app_id);
  });
  Log("play request app=" + std::to_string(app_id) + " accepted=" + std::to_string(result.accepted) +
      " session=" + result.session_id + " code=" + result.code + " message=" + result.message);
  PublishInstalls(c);
}

bool RuntimeHost::PollLaunch(Composition& c) {
  std::lock_guard<std::mutex> lock(launch_mutex_);
  if (!c.launch) return false;
  auto snapshot = c.launch->Snapshot();
  if (snapshot.state == rt::LaunchState::kReadyToHandoff) {
    PublishLaunch(c, snapshot);
    return true;
  }
  std::int64_t handoff_ms = 0;
  const bool pending = c.launch_journal && [&] {
    const auto loaded = c.launch_journal->LoadPending();
    if (loaded.ok && loaded.session) handoff_ms = loaded.session->handoff_ms;
    return loaded.ok && loaded.session.has_value();
  }();
  if (pending && snapshot.state == rt::LaunchState::kFailed) {
    // A failure read from bad or missing evidence says nothing about the title
    // itself: end the session only once the console shows the title stopped.
    const auto record = c.records.Find(snapshot.install_id);
    if (record && c.coordinator->Activity(record->title_id) != rt::NativeActivity::kStopped) {
      PublishLaunch(c, snapshot);
      return true;
    }
  }
  if (pending && (snapshot.state == rt::LaunchState::kExited || snapshot.state == rt::LaunchState::kFailed)) {
    // How long it played, for the feedback prompt: from the handoff to now (the end was seen now). A
    // launch that failed counts too: a game that doesn't start is what "Did it start?" asks about.
    std::optional<std::int64_t> played_seconds;
    if (handoff_ms > 0)
      if (const auto now = config_.now_ms(); now >= handoff_ms) played_seconds = (now - handoff_ms) / 1000;
    const auto finished = c.launch->Finish();
    // The folders and saves the game just made are Wine's (0700/0600): an open bottle is opened to FTP again.
    if (finished.accepted)
      if (const auto record = c.records.Find(snapshot.install_id);
          record && c.installer->OpensBottle(*record) &&
          c.coordinator->Activity(record->title_id) == rt::NativeActivity::kStopped)
        SettleBottle(c, *record, "session");
    // A game that waited for the Steam account while this session made every title busy is tried again now.
    if (finished.accepted && !steam_step_waiting_.empty()) {
      std::lock_guard<std::mutex> lock(mutex_);
      steam_catch_up_due_ = true;
    }
    // A title that failed before the game loaded the bridge leaves its Steam session behind. A kept one stays, but not
    // what the Play asked of the bridge once.
    if (const auto record = c.records.Find(snapshot.install_id);
        record && GameOf(*record).store == Store::kEpic) {
      (void)rt::RemoveEpicOwnershipToken(HostPath(record->data_root) / "library/prefixes/game");
    }
    if (const auto record = c.records.Find(snapshot.install_id);
        record && OnlineHandoffFor(c, *record) != OnlineHandoff::kKept) {
      bool removed = false;
      if (!rt::RemoveOnlineSignIn(HostPath(record->data_root) / "library/prefixes/game", &removed))
        Log("online session install=" + snapshot.install_id + " could not be removed after the session");
      else if (removed)
        Log("online session install=" + snapshot.install_id + " removed: the game ended without taking it");
    } else if (bool removed = false;
               record && !rt::RemoveOnlineLaunch(HostPath(record->data_root) / "library/prefixes/game", &removed)) {
      Log("online launch install=" + snapshot.install_id + " could not be removed after the session");
    } else if (removed) {
      Log("online launch install=" + snapshot.install_id + " removed: the game ended without taking it");
    }
    Log("play finished install=" + snapshot.install_id + " session=" + snapshot.session_id + " state=" +
        std::to_string(static_cast<int>(snapshot.state)) + " code=" + snapshot.code + " exit=" +
        (snapshot.exit_code ? std::to_string(*snapshot.exit_code) : std::string("unknown")) +
        " cleared=" + std::to_string(finished.accepted) + " " + finished.code +
        (played_seconds ? " played_s=" + std::to_string(*played_seconds) : std::string()));
    // A program's run ended (one closed from the PS5 menu is seen only now, after a restart): the game's own
    // settings go back at once, so its Home tile starts the game again.
    bool setup_run = false;
    if (const auto record = c.records.Find(snapshot.install_id)) setup_run = !record->setup_program.empty();
    if (finished.accepted)
      if (const auto record = c.records.Find(snapshot.install_id);
          record && !record->setup_program.empty() && MaintenanceRefusal(c, *record).empty()) {
        const auto refused = RepublishSettings(c, *record, nullptr, false);
        if (!refused.empty()) Log("setup program app=" + std::to_string(record->runtime_number) + " kept: " + refused);
      }
    // A publisher game leaves a status file when its sign-in was refused. A failed session whose game the publisher
    // hasn't added to the account says so in its dialog (#1275).
    if (const auto record = c.records.Find(snapshot.install_id)) {
      std::string not_activated;
      ApplyPublisherStatus(c, *record, false, false, &not_activated);
      if (!not_activated.empty() && snapshot.state == rt::LaunchState::kFailed) {
        snapshot.code = kLaunchPublisherNotActivated;
        snapshot.message = std::move(not_activated);
      } else if (!not_activated.empty()) {
        Notify(GameName(*record) + ": " + not_activated);
      }
    }
    // Playden's play history (#446), once per session (only the Finish that ends it is accepted). It ended when
    // the title last wrote its session record or its session report, which can be long before now if Playden was
    // closed while the game ran. A game closed from the PS5 menu leaves its record at running: the report says more.
    if (finished.accepted && snapshot.state == rt::LaunchState::kExited && handoff_ms > 0)
      if (const auto record = c.records.Find(snapshot.install_id); record && play_history_saveable_) {
        const std::int64_t started = handoff_ms / 1000;
        const std::int64_t now = std::max(config_.now_ms() / 1000, started);
        // Its report, else its record (a record left at running says only when the game got going). Neither: the
        // date, not a time, rather than the hours Playden may have been closed.
        std::optional<std::int64_t> written = SessionReportEnd(HostPath(record->data_root), started);
        if (!written && c.sessions) written = c.sessions->SessionPlayed(*record, snapshot.session_id);
        const std::int64_t ended = written ? std::clamp(*written, started, now) : started;
        const auto seconds = ended > started ? static_cast<std::uint64_t>(ended - started) : 0;
        if (ended > 0 && RecordPlay(play_history_, GameOf(*record), ended, seconds)) CommitPlayHistory();
      }
    // How long the game itself ran, for a start that quit at once (a Steam CEG program to restore, say).
    // A one-off setup program's run isn't the game's.
    std::optional<double> run_seconds;
    if (snapshot.state == rt::LaunchState::kExited && handoff_ms > 0 && !setup_run)
      if (const auto record = c.records.Find(snapshot.install_id))
        run_seconds = SessionReportRunSeconds(HostPath(record->data_root), handoff_ms / 1000, snapshot.session_id);
    if (run_seconds) {
      char ran[32];
      std::snprintf(ran, sizeof ran, "%.1f", *run_seconds);
      Log("play session install=" + snapshot.install_id + " ran_s=" + ran);
    }
    PublishLaunch(c, snapshot, played_seconds, run_seconds);
    return !finished.accepted;
  }
  PublishLaunch(c, snapshot);
  return pending;
}

namespace {
// JSON string body for a title name: quotes, backslashes and control characters escaped.
std::string JsonEscaped(const std::string& text) {
  std::string out;
  for (const unsigned char ch : text) {
    if (ch == '"' || ch == '\\') { out += '\\'; out += static_cast<char>(ch); }
    else if (ch < 0x20) { char code[8]; std::snprintf(code, sizeof(code), "\\u%04x", ch); out += code; }
    else out += static_cast<char>(ch);
  }
  return out;
}
}  // namespace

namespace {
// The "titleName" value of a param.json, or nothing.
std::optional<std::string> TitleNameOf(const std::string& param) {
  static constexpr std::string_view key = "\"titleName\"";
  const auto at = param.find(key);
  if (at == std::string::npos) return std::nullopt;
  auto cursor = param.find_first_not_of(" \t\r\n", at + key.size());
  if (cursor == std::string::npos || param[cursor] != ':') return std::nullopt;
  cursor = param.find_first_not_of(" \t\r\n", cursor + 1);
  if (cursor == std::string::npos || param[cursor] != '"') return std::nullopt;
  std::string value;
  for (auto i = cursor + 1; i < param.size(); ++i) {
    if (param[i] == '"') return value;
    if (param[i] == '\\' && i + 1 < param.size()) ++i;
    value += param[i];
  }
  return std::nullopt;
}
}  // namespace

std::optional<std::string> RuntimeHost::InstalledTitleParameters(const rt::RuntimeInstall& record) const {
  if (record.data_root.empty()) return std::nullopt;
  const auto root = config_.host_namespace_prefix.empty()
      ? std::filesystem::path(record.data_root)
      : config_.host_namespace_prefix / std::filesystem::path(record.data_root).relative_path();
  const auto path = root / "title-metadata/sce_sys/param.json";
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  std::string bytes;
  char chunk[4096];
  for (ssize_t count; (count = read(fd, chunk, sizeof(chunk))) > 0 && bytes.size() < 64 * 1024;)
    bytes.append(chunk, static_cast<std::size_t>(count));
  close(fd);
  return bytes;
}

std::optional<std::string> RuntimeHost::InstalledTitleName(const rt::RuntimeInstall& record) const {
  const auto param = InstalledTitleParameters(record);
  return param ? TitleNameOf(*param) : std::nullopt;
}

bool RuntimeHost::KitDeclaresVariableRefresh(const Composition& c) {
  return c.kit && std::find(c.kit->capabilities.begin(), c.kit->capabilities.end(), rt::kKitDisplayVrr) !=
                      c.kit->capabilities.end();
}

bool RuntimeHost::TitleVariableRefreshCurrent(const Composition& c, const rt::RuntimeInstall& record) const {
  const auto param = InstalledTitleParameters(record);
  const auto attribute3 = param ? rt::TitleAttribute3(*param) : std::nullopt;
  // Writing again would not change a layout Playden can't edit.
  if (!attribute3) return true;
  return ((*attribute3 & rt::kTitleAttribute3VariableRefresh) != 0) == KitDeclaresVariableRefresh(c);
}

bool RuntimeHost::TitleNameCurrent(const Composition& c, const rt::RuntimeInstall& record) const {
  std::string wanted;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = title_names_.find(record.runtime_number);
    if (found == title_names_.end() || found->second.empty()) return true;  // nothing asked for
    wanted = found->second;
  }
  const auto installed = InstalledTitleName(record);
  return installed && (*installed == wanted || TitleNameIsCustom(c, record, *installed));
}

bool RuntimeHost::TitleNameIsCustom(const Composition& c, const rt::RuntimeInstall& record,
                                    const std::string& installed) const {
  // A name the player gave the title with another app (#213) is the one Playden writes.
  const auto custom = c.installer->CustomTitleName(record);
  return custom && *custom == installed;
}

// The source recorded with a title's icon (PackageInstaller::TitleIconSource): the game's icon file, by name.
static std::string IconSourceOf(const std::string& icon_file) { return icon_file.empty() ? std::string() : "file:" + icon_file; }

std::string RuntimeHost::GameIconFile(const rt::RuntimeInstall& record) const {
  if (record.install_path.empty()) return {};
  return GogIconFile(HostPath(record.install_path).string(), record.launch_path);
}

bool RuntimeHost::TitleIconCurrent(const Composition& c, const rt::RuntimeInstall& record,
                                   const std::string& icon_file) const {
  const auto recorded = c.installer->TitleIconSource(record);
  return recorded && *recorded == IconSourceOf(icon_file);
}

rt::PackageActionResult RuntimeHost::WriteTitleMetadata(Composition& c, const rt::RuntimeInstall& record,
                                                       const std::string& title_name) {
  const auto failed = [](std::string message) {
    return rt::PackageActionResult{rt::PackageActionState::kFailed, "title-metadata", std::move(message)};
  };
  if (!c.kit) return failed("No verified runtime kit is installed.");
  const rt::KitTitleVariant* variant = rt::KitVariantFor(c.kit->view, record.title_id);
  if (!variant) return failed("The runtime kit has no title for this game.");
  // The kit's param.json with the game's name in place of the kit's.
  std::string param;
  {
    const auto path = c.kit->view.root / variant->path / "sce_sys/param.json";
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return failed("The runtime kit's title parameters are unreadable.");
    char chunk[4096];
    for (ssize_t count; (count = read(fd, chunk, sizeof(chunk))) > 0 && param.size() < 64 * 1024;)
      param.append(chunk, static_cast<std::size_t>(count));
    close(fd);
  }
  // Replaces the value of the single "<key>": "<value>" entry; false for any other layout.
  const auto replace_value = [&param](std::string_view key, const std::string& value) {
    const std::string quoted = "\"" + std::string(key) + "\"";
    const auto at = param.find(quoted);
    if (at == std::string::npos || param.find(quoted, at + quoted.size()) != std::string::npos) return false;
    auto cursor = param.find_first_not_of(" \t\r\n", at + quoted.size());
    if (cursor == std::string::npos || param[cursor] != ':') return false;
    cursor = param.find_first_not_of(" \t\r\n", cursor + 1);
    if (cursor == std::string::npos || param[cursor] != '"') return false;
    const auto end = param.find('"', cursor + 1);
    if (end == std::string::npos) return false;
    param.replace(cursor + 1, end - cursor - 1, value);
    return true;
  };
  // The any-title shell is one title for every game: each copy gets its own title ID.
  if (variant->any_title &&
      !(replace_value("titleId", record.title_id) && replace_value("conceptId", record.title_id.substr(4)) &&
        replace_value("contentId", "UP9000-" + record.title_id + "_00-PROSPEROWIN00001")))
    return failed("The runtime kit's title parameters have an unexpected layout.");
  // A name the player gave the title with another app stays (#213).
  const auto custom_name = c.installer->CustomTitleName(record);
  const std::string name = custom_name ? *custom_name
                           : title_name.empty() ? "Steam game " + std::to_string(record.runtime_number) : title_name;
  if (!replace_value("titleName", JsonEscaped(name)))
    Log("title metadata app=" + std::to_string(record.runtime_number) + " keeps the kit's name: unexpected layout");
  // VRR support only with a runtime that keeps 120 Hz under VRR: older ones would cap a VRR display at 60 Hz.
  const bool variable_refresh = KitDeclaresVariableRefresh(c);
  if (!rt::SetTitleVariableRefresh(&param, variable_refresh))
    Log("title metadata app=" + std::to_string(record.runtime_number) + " keeps the kit's attribute3: unexpected layout");
  // No download-data area: a game title never uses /download0, and the system would keep a 256 MiB
  // download0.dat per title for it (#1001).
  const bool download_data_removed = rt::RemoveTitleDownloadData(&param);
  if (!download_data_removed)
    Log("title metadata app=" + std::to_string(record.runtime_number) +
        " keeps the kit's downloadDataSize: unexpected layout");
  std::filesystem::path program;
  if (auto launch = record.launch_path; !launch.empty() && !record.install_path.empty()) {
    std::replace(launch.begin(), launch.end(), '\\', '/');
    program = HostPath(record.install_path) / launch;
  }
  // The game's own icon file, the same one its library poster shows (PublishInstalls).
  const auto icon_file = GameIconFile(record);
  const auto icon = config_.title_icon ? config_.title_icon(GameOf(record), program,
                                                            icon_file.empty() ? std::filesystem::path()
                                                                              : HostPath(record.install_path) / icon_file)
                                       : std::nullopt;
  Log("title metadata app=" + std::to_string(record.runtime_number) + " name=" + name + " icon=" +
      (icon ? std::to_string(icon->size()) + "B" : std::string("kit")) + (icon_file.empty() ? "" : " icon-file=" + icon_file) +
      " vrr=" + (variable_refresh ? "1" : "0") + " download-data=" + (download_data_removed ? "none" : "kit"));
  return c.installer->WriteTitleMetadata(record, param, icon, IconSourceOf(icon_file));
}

const rt::GameRecipe* RuntimeHost::ShippedRecipeFor(const Composition& c, const GameId& game,
                                                   std::uint32_t runtime_number) const {
  for (const auto& candidate : c.recipes)
    if (rt::RecipeGame(candidate) == game && candidate.app_id == runtime_number && !rt::IsGeneratedRecipeId(candidate.id))
      return &candidate;
  return nullptr;
}

std::string RuntimeHost::RefreshChangedFiles(Composition& c, const RuntimePrepareRequest& request,
                                             const rt::RuntimeInstall& record) {
  const auto app = std::to_string(record.runtime_number);
  // A recipe Playden generated from the old files is made again from the new ones, with the launch options and
  // Game settings choices a fresh preparation uses: a program the player chose still starts while it is there,
  // and one that is gone is refused as a fresh preparation refuses it. A shipped recipe names its programs itself.
  if (rt::IsGeneratedRecipeId(record.recipe_id)) {
    // The game keeps its generated recipe even when Playden ships one for it now.
    std::string reason;
    const auto* recipe = GenerateRecipeForPrepare(c, request, &reason, false);
    if (!recipe) {
      Log("files changed app=" + app + " recipe refused: " + reason);
      return reason;
    }
    if (recipe->id != record.recipe_id || std::to_string(recipe->version) != record.recipe_version) {
      Log("files changed app=" + app + " recipe " + record.recipe_id + "/" + record.recipe_version + " became " + recipe->id +
          "/" + std::to_string(recipe->version));
      return std::string("This game's setup changed with its update.") + kRecreateHint;
    }
  } else if (const auto* community = CommunityOf(c, record);
             community && rt::IsSettingsOnlyRecipe(*community) && !ShippedRecipeFor(c, GameOf(record), record.runtime_number)) {
    // A settings-only recipe starts the program of Playden's generated recipe, which is made again from the new files
    // as for a game that runs it; the recipe is bound to it again when the settings are published below.
    std::string reason;
    if (!GenerateRecipeForPrepare(c, request, &reason, false)) {
      Log("files changed app=" + app + " generated recipe for the settings-only recipe refused: " + reason);
      return reason;
    }
  }
  // Settings older than the title's can't be published over it (a forced publication skips them silently).
  if (const auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
      saved && saved->revision < record.settings_revision)
    return "The game's saved settings are older than its PS5 title's; prepare it again.";
  // Published again with the new recipe: a program that is gone moves to the one the recipe starts now.
  bool published = false;
  const auto refused = PublishSavedSettings(c, record, &published, true, nullptr, nullptr, true, true);
  const auto current = c.records.Find(record.install_id);
  Log("files changed app=" + app + " published=" + std::to_string(published) + " launch=" +
      (current ? current->launch_entry_id + ":" + current->launch_path : std::string("-")) +
      (refused.empty() ? std::string() : " refused=" + refused));
  if (!refused.empty()) return refused;
  // A marker that can't go only means the next Play sets the game up again (publishing nothing new).
  const auto marker = HostPath(record.install_path) / installs::kFilesChangedName;
  if (unlink(marker.c_str()) != 0 && errno != ENOENT)
    Log("files changed app=" + app + " marker unlink errno=" + std::to_string(errno));
  PublishInstalls(c, record.install_id);
  return {};
}

const rt::GameRecipe* RuntimeHost::GeneratedRecipeFor(const Composition& c, const GameId& game,
                                                     std::uint32_t runtime_number) const {
  for (const auto& candidate : c.recipes)
    if (rt::RecipeGame(candidate) == game && candidate.app_id == runtime_number && rt::IsGeneratedRecipeId(candidate.id))
      return &candidate;
  return nullptr;
}

std::optional<rt::KitVersion> RuntimeHost::TitleKitVersion(const Composition& c, const rt::RuntimeInstall* record) const {
  if (!c.kit) return std::nullopt;
  // A Ready title keeps the runtime it was made with until Update: its owner marker names that runtime,
  // so a recipe it already runs (its min_kit was met then) is not refused after a kit swap. A title not
  // made yet gets this kit's.
  if (record && record->state == rt::PreparationState::kReady && !TitleRuntimeCurrent(c, *record)) {
    const auto revision = c.filesystem_installer ? c.filesystem_installer->TitleRuntimeRevision(*record) : std::nullopt;
    return revision ? rt::KitVersionFromArtifactRevision(*revision) : std::nullopt;
  }
  return rt::KitVersionFromArtifactRevision(c.kit->view.runtime.artifact_revision);
}

RuntimeHost::CommunityLoad RuntimeHost::LoadCommunityRecipe(Composition& c, std::string_view key) {
  CommunityLoad load;
  const bool full = rt::IsCommunityRevision(key);
  if (!full && !rt::IsCommunityRevisionPrefix(key)) {
    load.state = rt::CommunityObjectState::kUnreadable;
    load.reason = "not a recipe revision";
    return load;
  }
  for (const auto& [revision, recipe] : c.community)
    if (full ? revision == key : rt::RevisionHasTag(revision, key)) {
      load.recipe = recipe.get();
      load.state = rt::CommunityObjectState::kLoaded;
      return load;
    }
  if (!config_.community_recipe_bytes) {
    load.reason = "no recipes cache";
    return load;
  }
  const auto bytes = config_.community_recipe_bytes(key);
  if (!bytes) {
    load.reason = "not in the recipes cache";
    return load;  // kMissing
  }
  load.state = rt::CommunityObjectState::kUnreadable;
  // The revision is the file's hash: a file that doesn't hash to its name is not the recipe.
  const auto digest = rt::HashArtifactBytes(*bytes);
  if (!digest || (full ? *digest != key : !rt::RevisionHasTag(*digest, key))) {
    load.reason = "the cached file does not match its revision";
    Log("community recipe refused revision=" + std::string(key) + " " + load.reason);
    return load;
  }
  auto community = std::make_unique<rt::CommunityRecipe>();
  std::string reason;
  if (!rt::ParseCommunityRecipe(*bytes, community.get(), &reason)) {
    load.reason = reason;
    Log("community recipe refused revision=" + std::string(key) + " " + reason);
    return load;
  }
  // The strict rules again on the console: a file that passed review but not this build's rules is not offered.
  if (const auto refusals = rt::CommunityRecipeRefusals(*community); !refusals.empty()) {
    load.reason = refusals.front();
    for (const auto& refusal : refusals) Log("community recipe refused revision=" + std::string(key) + " " + refusal);
    return load;
  }
  community->recipe.revision = *digest;
  Log("community recipe loaded id=" + community->recipe.id + " revision=" + *digest + " title=" + community->title);
  load.recipe = c.community.emplace(*digest, std::move(community)).first->second.get();
  load.state = rt::CommunityObjectState::kLoaded;
  return load;
}

const rt::CommunityRecipe* RuntimeHost::BoundCommunityRecipe(Composition& c, const rt::CommunityRecipe& loaded,
                                                             const GameId& game, std::uint32_t runtime_number,
                                                             const std::string& install_path,
                                                             const rt::GameSettingsRecord& saved) {
  auto fresh = std::make_unique<rt::CommunityRecipe>(loaded);
  rt::BindCommunityRecipe(fresh.get(), game, runtime_number);
  // Another game's recipe as it applies to this copy: the program it selects with this copy's architecture, or, when
  // this copy hasn't it, the game's own program (Playden's choice).
  const auto own_ref = MatchingRefOf(game, runtime_number, saved);
  if (rt::IsSettingsOnlyRecipe(loaded)) {
    // A settings-only recipe, for any game: the program and its fields are Playden's own for this copy.
    const auto* own = ShippedRecipeFor(c, game, runtime_number);
    if (!own) own = GeneratedRecipeFor(c, game, runtime_number);
    const auto root = install_path.empty() ? std::string() : HostPath(install_path).string();
    const auto missing = rt::FillSettingsOnlyRecipe(&fresh->recipe, own ? *own : rt::GameRecipe{}, [&](const std::string& program) {
      // Without the copy's folder (none given), its program is taken as Playden's recipe says; preparation binds again.
      return root.empty() ? (own ? own->architecture : std::string()) : rt::GameProgramArchitecture(root, program);
    });
    if (fresh->recipe.launch_entries.empty())
      Log("community recipe app=" + std::to_string(runtime_number) + " id=" + loaded.recipe.id +
          " is settings-only and Playden has no program for this copy");
    else if (!missing.empty())
      Log("community recipe app=" + std::to_string(runtime_number) + " id=" + loaded.recipe.id + " program " + missing +
          " not in this copy: Playden's program is used");
  } else if (!install_path.empty() && (!own_ref || loaded.game != *own_ref)) {
    const auto* own = ShippedRecipeFor(c, game, runtime_number);
    if (!own) own = GeneratedRecipeFor(c, game, runtime_number);
    const auto root = HostPath(install_path).string();
    const auto architecture = fresh->recipe.architecture;
    const auto missing = rt::UseOwnProgram(&fresh->recipe, own ? *own : rt::GameRecipe{}, [&](const std::string& program) {
      return rt::GameProgramArchitecture(root, program);
    });
    if (!missing.empty())
      Log("community recipe app=" + std::to_string(runtime_number) + " id=" + loaded.recipe.id + " program " + missing +
          " not in this copy: Playden's program is used");
    else if (fresh->recipe.architecture != architecture)
      Log("community recipe app=" + std::to_string(runtime_number) + " id=" + loaded.recipe.id + " program " +
          rt::SelectedProgram(fresh->recipe) + " is " + fresh->recipe.architecture + " in this copy, not " + architecture);
  }
  // A recipe shared from Windows, or exported from a setup made before Playden matched Steam's folder to the disk, may
  // name System/ as "system" (#844): the title and publication open the folder by its name on disk.
  const bool respelled = !install_path.empty() && rt::MatchWorkingFoldersToDisk(HostPath(install_path).string(), &fresh->recipe);
  // Kept for the session, so pointers stay valid; updated in place when the copy or Playden's own recipe changed.
  auto& bound = c.bound_community[{loaded.recipe.revision, runtime_number}];
  bool changed = true;
  if (!bound) bound = std::move(fresh);
  else if (rt::SerializeGameRecipe(bound->recipe) != rt::SerializeGameRecipe(fresh->recipe) ||
           bound->recipe.generated_launch != fresh->recipe.generated_launch)
    *bound = std::move(*fresh);
  else changed = false;
  if (respelled && changed)
    Log("community recipe app=" + std::to_string(runtime_number) + " id=" + loaded.recipe.id +
        " working folder spelled as on disk");
  return bound.get();
}

std::optional<GameRef> RuntimeHost::MatchingRefOf(const GameId& game, std::uint32_t runtime_number,
                                                  const rt::GameSettingsRecord& saved) const {
  // Another store's game: the Steam app ID its Steamworks emulator was given at its last preparation (its own
  // steam_appid.txt wins), else the one in Game settings, as the game's page shows it.
  std::uint32_t steam_app = saved.steam_app_id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto found = snapshot_.steamworks_apps.find(runtime_number);
        found != snapshot_.steamworks_apps.end() && found->second.app_id &&
        found->second.source == SteamworksAppView::Source::kGameFile)
      steam_app = found->second.app_id;
  }
  return MatchingGameRef(game, steam_app);
}

bool RuntimeHost::CommunityRecipeAllowed(const GameId& game, std::uint32_t runtime_number, const rt::GameSettingsRecord& saved,
                                         const GameRef& recipe_game, bool linked) const {
  if (!recipe_game.valid()) return false;
  if (const auto own = MatchingRefOf(game, runtime_number, saved); own && recipe_game == *own) return true;
  if (saved.community_recipe.game.valid() && recipe_game == saved.community_recipe.game) return true;
  return linked && saved.linked_game.valid() && recipe_game == saved.linked_game;
}

const rt::CommunityRecipe* RuntimeHost::CommunityOf(Composition& c, const rt::RuntimeInstall& record) {
  if (!rt::IsInstalledCommunityRecipeId(record.recipe_id)) return nullptr;
  // The record holds the revision's first 32 hex: the object found by it names the full id, which the record holds
  // as its alias when it is longer than 64 bytes (RecipeMatchesInstall compares InstalledRecipeId).
  const auto load = LoadCommunityRecipe(c, record.recipe_version);
  if (!load.recipe) return nullptr;
  // Binding makes any recipe this game's, so its own game is checked first: the game's own GameRef, or the game its
  // choice or its link records (a choice changed since the record was written). A record naming another game's recipe
  // that nothing authorizes resolves to nothing, so no plan or publication is built from it.
  const auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const auto settings = saved.value_or(rt::GameSettingsRecord{});
  if (!CommunityRecipeAllowed(GameOf(record), record.runtime_number, settings, load.recipe->game, true)) {
    Log("community recipe app=" + std::to_string(record.runtime_number) + " id=" + load.recipe->recipe.id + " is for " +
        ToText(load.recipe->game) + ", which neither the game nor its settings name: refused");
    return nullptr;
  }
  // What the title plays under: bound to the record's game whatever its GameRef is now (a changed Steam app ID).
  const auto* bound = BoundCommunityRecipe(c, *load.recipe, GameOf(record), record.runtime_number, record.install_path,
                                           settings);
  return rt::RecipeMatchesInstall(bound->recipe, record) ? bound : nullptr;
}

const rt::GameRecipe* RuntimeHost::RecipeOf(Composition& c, const rt::RuntimeInstall& record) {
  if (rt::IsInstalledCommunityRecipeId(record.recipe_id)) {
    const auto* community = CommunityOf(c, record);
    return community ? &community->recipe : nullptr;
  }
  for (const auto& candidate : c.recipes)
    if (rt::RecipeMatchesInstall(candidate, record)) return &candidate;
  return nullptr;
}

rt::RecipeSelection RuntimeHost::SelectRecipeFor(Composition& c, const GameId& game, std::uint32_t runtime_number,
                                                 const rt::RuntimeInstall* record, const rt::GameSettingsRecord& saved,
                                                 const std::string& install_path) {
  rt::RecipeCandidates candidates;
  candidates.shipped = ShippedRecipeFor(c, game, runtime_number);
  candidates.generated = GeneratedRecipeFor(c, game, runtime_number);
  if (c.kit) {
    candidates.kit = &c.kit->view;
    candidates.kit_version = rt::KitVersionFromArtifactRevision(c.kit->view.runtime.artifact_revision);
    candidates.title_kit_version = TitleKitVersion(c, record);
  }
  if (!saved.community_recipe.id.empty()) {
    candidates.wanted = &saved.community_recipe;
    const auto load = LoadCommunityRecipe(c, saved.community_recipe.revision);
    candidates.community_state = load.state;
    // The object must be a recipe for this game's GameRef, or for the other game the choice names (chosen from a
    // search); anything else reads as unreadable.
    if (load.recipe && CommunityRecipeAllowed(game, runtime_number, saved, load.recipe->game, false))
      candidates.community = BoundCommunityRecipe(c, *load.recipe, game, runtime_number,
                                                  record ? record->install_path : install_path, saved);
    else if (load.recipe)
      candidates.community_state = rt::CommunityObjectState::kUnreadable;
  }
  auto selection = rt::SelectRecipe(candidates);
  if (candidates.wanted)
    Log("recipe selection app=" + std::to_string(runtime_number) + " wanted=" + candidates.wanted->id + "@" +
        candidates.wanted->revision.substr(0, rt::kCommunityRevisionPrefixBytes) +
        (candidates.wanted->game.valid() ? " for=" + ToText(candidates.wanted->game) : std::string()) +
        (selection.community ? std::string(" selected") : " fallback: " + selection.fallback_reason));
  return selection;
}

// The recipe a game is prepared with (runtime::SelectRecipe): the community recipe the player
// chose when its object is cached and fits the kit, else Playden's shipped one, otherwise one
// generated from Steam's launch options and saved so recovery and later settings changes use
// the same launch entries. Returns null with the reason for the player.
const rt::GameRecipe* RuntimeHost::RecipeForPrepare(Composition& c, const RuntimePrepareRequest& request,
                                                    std::string* reason) {
  const auto saved = config_.settings_record ? config_.settings_record(GameOf(request)) : std::nullopt;
  // Another game's recipe may need Playden's own program, and a settings-only recipe always does
  // (BoundCommunityRecipe): it is generated first when the game has none yet.
  const auto needs_own = [&] {
    if (!saved || saved->community_recipe.id.empty()) return false;
    if (saved->community_recipe.game.valid()) return true;
    const auto load = LoadCommunityRecipe(c, saved->community_recipe.revision);
    return load.recipe && rt::IsSettingsOnlyRecipe(*load.recipe);
  };
  if (needs_own() && !ShippedRecipeFor(c, GameOf(request), request.runtime_number) &&
      !GeneratedRecipeFor(c, GameOf(request), request.runtime_number)) {
    std::string ignored;
    GenerateRecipeForPrepare(c, request, &ignored, true);
  }
  const auto selection = SelectRecipeFor(c, GameOf(request), request.runtime_number, nullptr,
                                         saved.value_or(rt::GameSettingsRecord{}), request.install_path);
  Publish([&](RuntimeSnapshot& s) {
    if (selection.fallback_reason.empty()) s.recipe_fallbacks.erase(request.runtime_number);
    else s.recipe_fallbacks[request.runtime_number] = selection.fallback_reason;
  });
  if (selection.community) {
    // Playden's own recipe is kept beside it, so the player can switch back without Steam: generated
    // now when the game has no shipped one and none was generated yet (a refusal changes nothing).
    if (!ShippedRecipeFor(c, GameOf(request), request.runtime_number) &&
        !GeneratedRecipeFor(c, GameOf(request), request.runtime_number)) {
      std::string ignored;
      GenerateRecipeForPrepare(c, request, &ignored, true);
      Log("generated fallback app=" + std::to_string(request.runtime_number) + " " +
          (GeneratedRecipeFor(c, GameOf(request), request.runtime_number) ? std::string("saved") : "not made: " + ignored));
    }
    return selection.recipe;
  }
  if (selection.recipe && !rt::IsGeneratedRecipeId(selection.recipe->id)) return selection.recipe;
  // The generated recipe is made again at every preparation: Steam's launch options may have changed.
  return GenerateRecipeForPrepare(c, request, reason, false);
}

const rt::GameRecipe* RuntimeHost::GenerateRecipeForPrepare(Composition& c, const RuntimePrepareRequest& request,
                                                            std::string* reason, bool quiet) {
  if (!c.settings_data_reason.empty()) { *reason = c.settings_data_reason; return nullptr; }
  const auto root = config_.host_namespace_prefix.empty()
      ? std::filesystem::path(request.install_path)
      : config_.host_namespace_prefix / std::filesystem::path(request.install_path).relative_path();
  // The program the player chose and "Try anyway" come from Game settings, so a game whose
  // Steam launch options don't work can still be started.
  const auto saved = config_.settings_record ? config_.settings_record(GameOf(request)) : std::nullopt;
  auto choices = saved ? rt::RecipeChoicesFrom(*saved) : rt::RecipeChoices{};
  // An imported game has no launch options: with no program in its settings, Playden's own recipe for it (the one a
  // settings-only recipe takes its program from) is made from the program its settings-only recipe names when the copy
  // has it (#1034: a recipe.json from its folder took the player's out), else from the one it was added with.
  if (choices.program.empty() && request.launches.empty() && !request.added_program.empty()) {
    if (saved && !saved->community_recipe.id.empty()) {
      const auto load = LoadCommunityRecipe(c, saved->community_recipe.revision);
      if (load.recipe && rt::IsSettingsOnlyRecipe(*load.recipe)) {
        const auto named = load.recipe->recipe.defaults.find("program");
        if (named != load.recipe->recipe.defaults.end() &&
            rt::ValidateSettingValue(rt::GameRecipe{}, "program", named->second, nullptr) &&
            !rt::GameProgramArchitecture(root.string(), *steam::RelativeGamePath(named->second)).empty())
          choices.program = *steam::RelativeGamePath(named->second);
      }
    }
    if (choices.program.empty() && rt::ValidateSettingValue(rt::GameRecipe{}, "program", request.added_program, nullptr))
      choices.program = *steam::RelativeGamePath(request.added_program);
  }
  const auto kit = c.kit ? rt::KitCapabilitiesFromManifest(c.kit->capabilities, true) : rt::KitCapabilities{};
  // A publisher's pack may name the program that starts the game: Steam's entry would be a
  // launcher that starts the game as another process, which the console can't do. It becomes the
  // default; Steam's entries stay choices. The pack lists its games by Steam app ID.
  if (GameOf(request).store == Store::kSteam) {
    std::vector<std::string> targets;
    for (const auto& launch : request.launches) targets.push_back(launch.executable);
    const auto detected = rt::DetectPublisher(root.string(), targets);
    std::string arguments;
    // Ubisoft Connect or EA app = Off: the game's own files, so Steam's program, not the one the pack names.
    const std::string row = detected.found ? rt::PublisherChoiceSetting(detected.publisher) : "";
    const auto chosen = saved && !row.empty() ? saved->overrides.find(row) : decltype(saved->overrides.end()){};
    const bool off = saved && !row.empty() && chosen != saved->overrides.end() && chosen->second == "off";
    if (detected.found && !off)
      if (auto program = PublisherProgram(c, request.runtime_number, detected.publisher, &arguments, root.string());
          !program.empty()) {
        Log("publisher program app=" + std::to_string(request.runtime_number) + " program=" + program);
        if (rt::GameProgramArchitecture(root.string(), program).empty()) {
          *reason = "The " + PublisherDisplayName(detected.publisher) + " game program " + program +
                    " is missing or not a Windows program; verify the download.";
          return nullptr;
        }
        choices.publisher_program = std::move(program);
        choices.publisher_program_arguments = std::move(arguments);
      }
  }
  // Steam's options all for other branches: the program the player chose goes first, and with no
  // choice yet, the options whose program is in the folder decide (the import rules: one clear
  // program starts the game, two or more are the player's choice).
  auto launches = request.launches;
  const auto same_program = [](const std::string& path, const std::string& other) {
    return std::equal(path.begin(), path.end(), other.begin(), other.end(), [](char a, char b) {
      return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
  };
  const auto put_first = [&](const std::string& program) {
    std::stable_partition(launches.begin(), launches.end(), [&](const rt::LaunchEntry& launch) {
      const auto path = steam::RelativeGamePath(launch.executable);
      return path && same_program(*path, program);
    });
  };
  std::vector<SteamLaunchChoice> steam_choices;
  if (saved && !saved->steam_launch.empty()) {
    put_first(saved->steam_launch);
  } else if (request.launches_any_branch && choices.program.empty() && choices.publisher_program.empty()) {
    for (const auto& launch : launches) {
      const auto path = steam::RelativeGamePath(launch.executable);
      if (!path || rt::GameProgramArchitecture(root.string(), *path).empty()) continue;
      if (std::none_of(steam_choices.begin(), steam_choices.end(),
                       [&](const SteamLaunchChoice& other) { return same_program(*path, other.path); }))
        steam_choices.push_back({*path, stores::local::IsLikelyHelper(*path)});
    }
    if (const auto clear = stores::local::ClearGameProgram(steam_choices)) put_first(steam_choices[*clear].path);
    if (steam_choices.size() < 2 || stores::local::ClearGameProgram(steam_choices)) steam_choices.clear();
  }
  if (!steam_choices.empty()) {
    *reason = "Choose the program that starts this game.";
    if (quiet) return nullptr;  // a fallback waits for nobody
    Log("prepare waits app=" + std::to_string(request.runtime_number) + " steam programs=" +
        std::to_string(steam_choices.size()));
    Publish([&](RuntimeSnapshot& s) {
      auto& setup = s.game_setups[request.runtime_number];
      setup.steam_choices = std::move(steam_choices);
      setup.draft.reset();
      setup.refusal_soft = false;
    });
    return nullptr;
  }
  rt::GameRecipe generated;
  bool soft = true;
  rt::GameRecipeDiagnostics diagnostics;
  bool made = (!launches.empty() || !choices.program.empty() || !choices.publisher_program.empty()) &&
      rt::GenerateGameRecipe(GameOf(request), request.runtime_number, request.title_name, launches, root.string(),
                             &generated, reason, kit, choices, &soft, &diagnostics);
  // The publisher's program must be the default (a program the player chose may come first).
  if (made && !choices.publisher_program.empty() && choices.program.empty()) {
    const auto first = std::find_if(generated.launch_entries.begin(), generated.launch_entries.end(),
                                    [](const rt::LaunchEntry& entry) { return entry.id != rt::kProgramEntryId; });
    if (first == generated.launch_entries.end() || first->id != rt::kPublisherEntryId) {
      *reason = "The game program " + choices.publisher_program + " can't be started on this console.";
      soft = true;
      made = false;
    }
  }
  // The same line an unpack writes, so a refused SteamStub program is found the same way.
  // A recipe made from another of Steam's programs says which one it skipped and why (The Saboteur, #320).
  if (!diagnostics.steam_stub_program.empty())
    Log("steamstub app=" + std::to_string(request.runtime_number) + " found=" + diagnostics.steam_stub_program +
        " changed=- " + (made ? std::string("skipped") : "failed=" + *reason) + " (" +
        (diagnostics.steam_stub_detail.empty() ? "unknown" : diagnostics.steam_stub_detail) + ")");
  // Steam's default only starts the game: which program starts instead and why, so a report shows the choice.
  if (!diagnostics.steam_default.empty())
    Log("steam default skipped app=" + std::to_string(request.runtime_number) + " default=" + diagnostics.steam_default +
        " why=" + diagnostics.steam_default_skipped_because + " instead=" +
        (diagnostics.game_instead.empty() ? "-" : diagnostics.game_instead));
  if (!made && launches.empty() && choices.program.empty() && choices.publisher_program.empty())
    *reason = request.launch_reason.empty() ? "Steam lists no Windows program this console can start for this game."
                                            : request.launch_reason;
  // A refused game gets the folder's programs and a draft for Game settings to start from; a
  // prepared one is scanned when its Program picker opens (ScanPrograms). A refused fallback
  // (quiet) changes nothing: the community recipe prepares the game.
  if (!made && quiet) return nullptr;
  std::vector<rt::GameProgram> programs;
  std::optional<rt::GameRecipe> draft;
  if (!made) {
    programs = rt::ListGamePrograms(root.string(), kit);
    LogSteamStubPrograms(request.runtime_number, programs);
    auto tried = choices;
    tried.try_anyway = true;
    rt::GameRecipe permissive;
    std::string ignored;
    if (!rt::GenerateGameRecipe(GameOf(request), request.runtime_number, request.title_name, launches, root.string(),
                                &permissive, &ignored, kit, tried)) {
      // No program yet: the sheet starts from the Program row.
      permissive = {};
      permissive.id = playden::GeneratedRecipeId(GameOf(request));
      permissive.version = 2;
      permissive.app_id = request.runtime_number;
      if (GameOf(request).store != Store::kSteam) permissive.game = GameOf(request);
      permissive.name = request.title_name;
      permissive.defaults["steam_features"] = "emulate";
      rt::ApplyGameDefaults(&permissive);
    }
    draft = std::move(permissive);
    Log("prepare refused app=" + std::to_string(request.runtime_number) + " soft=" + std::to_string(soft) +
        " programs=" + std::to_string(programs.size()) + " " + *reason);
  }
  Publish([&](RuntimeSnapshot& s) {
    auto& setup = s.game_setups[request.runtime_number];
    setup.steam_choices.clear();
    if (!made) setup.programs = std::move(programs), setup.scanned = true;
    setup.draft = std::move(draft);
    setup.refusal_soft = !made && soft;
  });
  if (!made) return nullptr;
  const auto text = rt::SerializeGameRecipe(generated);
  const auto written = c.storage.WriteAtomic(GeneratedRecipeFile(generated.id), Bytes(text.begin(), text.end()));
  if (!written.ok()) {
    Log("generated recipe write failed app=" + std::to_string(request.runtime_number) + " message=" + written.message());
    *reason = "Playden could not save how to start this game.";
    return nullptr;
  }
  Log("generated recipe app=" + std::to_string(request.runtime_number) + " detected=" + generated.detected +
      " architecture=" + generated.architecture +
      " entries=" + std::to_string(generated.launch_entries.size()) + " executable=" +
      generated.launch_entries.front().executable);
  c.recipes.erase(std::remove_if(c.recipes.begin(), c.recipes.end(),
                                 [&](const rt::GameRecipe& recipe) { return recipe.id == generated.id; }),
                  c.recipes.end());
  c.recipes.push_back(std::move(generated));
  PublishRecipes(c);
  return &c.recipes.back();
}

void RuntimeHost::RefreshGeneratedRecipeDefaults(Composition& c, const rt::RuntimeInstall& record) {
  const auto kit = c.kit ? rt::KitCapabilitiesFromManifest(c.kit->capabilities, true) : rt::KitCapabilities{};
  const auto app = std::to_string(record.runtime_number);
  for (auto& candidate : c.recipes) {
    if (candidate.id != record.recipe_id || !rt::RecipeForGame(candidate, record)) continue;
    auto refreshed = candidate;
    bool changed = rt::RefreshRecipeDefaults(HostPath(record.install_path).string(), kit, &refreshed);
    changed = rt::ApplyGameDefaults(&refreshed) || changed;
    // A game whose shipped recipe keeps its SteamStub program (keep_steam_stub) starts only with Valve's client: an
    // install set up before that recipe shipped takes Online as its default once, as a new install does. A value the
    // player chose stays.
    if (kit.helper_process)
      for (const auto& shipped : c.recipes)
        if (shipped.keep_steam_stub && !rt::IsGeneratedRecipeId(shipped.id) && rt::RecipeGame(shipped) == GameOf(record) &&
            shipped.app_id == record.runtime_number) {
          if (auto& features = refreshed.defaults["steam_features"]; features != "online") {
            features = "online";
            changed = true;
          }
          break;
        }
    if (!changed) return;
    // Settings older than the title's can't be published over it, and a forced publication skips them without a word:
    // the recipe would be marked as refreshed with the old profile still in place.
    const auto stored = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
    if (stored ? stored->revision < record.settings_revision : record.settings_revision != 0) {
      Log("generated recipe refresh app=" + app + " waits: saved settings older than the title's");
      return;
    }
    if (c.kit)
      if (const auto lacks = KitLacksForRecipe(refreshed, c.kit->view); !lacks.empty()) {
        Log("generated recipe refresh app=" + app + " refused=" + lacks);
        return;
      }
    const auto before = candidate;
    candidate = std::move(refreshed);
    // Forced because the player's settings didn't change, only what Playden sets up for the game, and a game with no
    // saved settings is published from the defaults. It publishes nothing when the profile comes out the same
    // (arguments the player typed). The recipe is saved only once this worked. A request whose publication never began
    // is dropped, so the game starts as it did and the next Play tries again; one that began waits for recovery, like
    // any settings update.
    const auto refused = PublishSavedSettings(c, record, nullptr, true, nullptr, nullptr, true, true);
    if (!refused.empty()) {
      Log("generated recipe refresh app=" + app + " refused=" + refused);
      for (auto& again : c.recipes)
        if (again.id == before.id) again = before;
      DropUpgradeRequest(c, record.install_id, refused);
      return;
    }
    const auto saved = rt::SerializeGameRecipe(candidate);
    const auto written = c.storage.WriteAtomic(GeneratedRecipeFile(candidate.id), Bytes(saved.begin(), saved.end()));
    Log("generated recipe refreshed app=" + app + " defaults revision " + std::to_string(before.defaults_revision) + " to " +
        std::to_string(candidate.defaults_revision) + (written.ok() ? std::string() : " not saved: " + written.message()));
    PublishRecipes(c);
    return;
  }
}

// Every installed game's generated recipe: the one its record names (at the record's version), or the
// fallback kept beside a community recipe, so a switch back to Playden's own recipe works offline.
void RuntimeHost::LoadGeneratedRecipes(Composition& c) {
  for (const auto& record : c.repository.Snapshot()) {
    const auto game = GameOf(record);
    const auto id = playden::GeneratedRecipeId(game);
    const bool applied = rt::IsGeneratedRecipeId(record.recipe_id);
    if (applied && record.recipe_id != id) continue;  // not this game's (a record without its game)
    if (GeneratedRecipeFor(c, game, record.runtime_number)) continue;
    const auto bytes = c.storage.Read(GeneratedRecipeFile(id), 256 * 1024);
    if (!bytes.ok() && !applied) continue;  // no fallback was kept
    rt::GameRecipe recipe;
    std::string reason;
    if (!bytes.ok() ||
        !rt::ParseGameRecipe(std::string(bytes.value().begin(), bytes.value().end()), &recipe, &reason) ||
        recipe.id != id || !rt::RecipeForGame(recipe, record) ||
        (applied && !rt::RecipeMatchesInstall(recipe, record))) {
      Log("generated recipe unavailable install=" + record.install_id + " " +
          (bytes.ok() ? reason : bytes.message()));
      continue;
    }
    // One kept beside a community recipe isn't refreshed at Play: a settings-only recipe takes its Steam features from it.
    if (!applied) rt::ApplyGameDefaults(&recipe);
    c.recipes.push_back(std::move(recipe));
  }
  // The registry values community recipes left in bottles, for the cache's garbage collection. A later build's game
  // (a foreign record) keeps its own too.
  std::vector<std::string> install_ids;
  for (const auto& record : c.repository.Snapshot()) install_ids.push_back(record.install_id);
  for (const auto& foreign : c.repository.ForeignInstalls()) install_ids.push_back(foreign.install_id);
  for (const auto& install_id : install_ids) {
    const auto bytes = c.storage.Read(RecipeRegistryFile(install_id), 64 * 1024);
    rt::RecipeRegistryState state;
    std::string reason;
    if (bytes.ok() && rt::ParseRecipeRegistryState(std::string(bytes.value().begin(), bytes.value().end()), &state, &reason) &&
        rt::IsCommunityRevision(state.revision))
      c.registry_revisions[install_id] = state.revision;
  }
  PublishRecipes(c);
}

std::string RuntimeHost::RebindRecipeMarkers(Composition& c, const rt::RuntimeInstall& record) {
  if (!c.filesystem_installer || record.state != rt::PreparationState::kReady) return {};
  const auto rebound = c.filesystem_installer->RebindRecipe(record);
  if (rebound.state == rt::PackageActionState::kComplete) return {};
  // A record the installer can't resolve (a recipe the kit refuses) is for the caller's own checks to report.
  if (rebound.code == "kit-invalid") return {};
  Log("recipe rebind app=" + std::to_string(record.runtime_number) + " code=" + rebound.code + " message=" + rebound.message);
  return "The PS5 title could not take the new recipe: " + rebound.message + ".";
}

void RuntimeHost::PublishCommunityReferences(const Composition& c) {
  std::set<std::string> references;
  // An unfinished settings transaction carries the recipe it publishes.
  const auto pending = [&](const std::string& operation, const std::string& operation_id) {
    if (operation != "settings-request" && operation != "settings-publication") return;
    const auto loaded = rt::LoadSettingsPublicationRequest(c.request_directory, operation_id);
    if (loaded.request && rt::IsInstalledCommunityRecipeId(loaded.request->install.recipe_id) &&
        rt::IsCommunityRevisionPrefix(loaded.request->install.recipe_version))
      references.insert(loaded.request->install.recipe_version);
  };
  for (const auto& record : c.repository.Snapshot()) {
    if (rt::IsInstalledCommunityRecipeId(record.recipe_id) && rt::IsCommunityRevisionPrefix(record.recipe_version))
      references.insert(record.recipe_version);
    if (record.journal) pending(record.journal->operation, record.journal->operation_id);
  }
  // A later build's game keeps the community recipe it was published with. Its recipe id names a store this build
  // can't read, so only its shape is checked; a request that doesn't parse here keeps nothing.
  for (const auto& foreign : c.repository.ForeignInstalls()) {
    if (foreign.recipe_id.rfind("community-", 0) == 0 && rt::IsCommunityRevisionPrefix(foreign.recipe_version))
      references.insert(foreign.recipe_version);
    if (!foreign.journal_operation_id.empty()) pending(foreign.journal_operation, foreign.journal_operation_id);
  }
  for (const auto& [install_id, revision] : c.registry_revisions) references.insert(revision);
  std::vector<std::string> list(references.begin(), references.end());
  Publish([&](RuntimeSnapshot& s) { s.community_references = std::move(list); });
}

void RuntimeHost::PublishRecipes(const Composition& c) {
  std::vector<rt::GameRecipe> generated;
  for (const auto& recipe : c.recipes)
    if (rt::IsGeneratedRecipeId(recipe.id)) {
      generated.push_back(recipe);
      // Game settings shows the value the next Play takes, so a player who picks the earlier one has it saved.
      rt::ApplyGameDefaults(&generated.back());
    }
  Publish([&](RuntimeSnapshot& s) { s.generated_recipes = std::move(generated); });
}

std::string RuntimeHost::RunPrepare(Composition& c, const RuntimePrepareRequest& request, bool* awaiting) {
  if (!c.leftover_journals_known) return "The PS5 title removal records cannot be read; restart Playden before preparing games.";
  if (!c.kit) return Snapshot().kit_reason;
  if (const auto replaced = KitReplaced(c); !replaced.empty()) return replaced;
  // Where the time before the first step goes: the recipe, the reservation and the title's metadata.
  const auto began = std::chrono::steady_clock::now();
  const auto elapsed_ms = [&began] {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
  };
  // A game being started or played keeps its title and bottle as they are.
  if (c.launch_journal) {
    const auto pending = c.launch_journal->LoadPending();
    if (!pending.ok) return "The launch record cannot be read; restart Playden before preparing.";
    if (pending.session && pending.session->install_id == ToInstallId(GameOf(request.game, request.runtime_number)))
      return "Close the game before updating or repairing its PS5 title.";
  }
  // Before anything is written (or a managed folder opened): folders made over FTP may need a fix.
  if (const auto unwritable = EnsureWritable(request.install_path, {}); !unwritable.empty()) return unwritable;
  std::optional<rt::RuntimeInstall> existing;
  for (const auto& record : c.repository.Snapshot())
    if (record.runtime_number == request.runtime_number) existing = record;
  HealBottle(c, config_.package_paths.console_data_root + "/playden/games/" +
                    (existing ? existing->install_id : ToInstallId(GameOf(request.game, request.runtime_number))),
             existing ? existing->title_id : std::string(), existing ? &*existing : nullptr);
  // A title being removed because its game moved drives is finished here; any other removal by Uninstall.
  const bool moving = existing && existing->state == rt::PreparationState::kRemoving && existing->journal &&
                      existing->journal->operation == "remove-move";
  if (existing && existing->state == rt::PreparationState::kRemoving && !moving)
    return "This game's PS5 title is still being removed. Uninstall the game again to finish.";
  // RunRemove runs inline, so removals_handled (the controller's uninstall progress) does not move.
  // A pending move finishes whatever the paths say now (the game may be back in its first folder).
  // The same folder on another USB mount: its drive changed places, and the game hasn't gone anywhere.
  if (existing && !moving && !existing->journal && existing->install_path != request.install_path &&
      platform::WithoutUsbMountNumber(existing->install_path) == platform::WithoutUsbMountNumber(request.install_path)) {
    if (!RebaseUsbRecord(c, *existing, request.install_path)) return "The game's new drive could not be recorded.";
    existing = c.records.Find(existing->install_id);
    if (!existing) return "The game's install record is missing.";
  }
  // What the game's record knew of its Steam page, kept across a move that removes the record.
  const std::string recorded_store_drm = existing ? existing->store_drm : std::string();
  const unsigned recorded_store_drm_rule = existing ? existing->store_drm_rule : 0;
  if (existing && (moving || (!existing->journal && existing->install_path != request.install_path))) {
    // Installed again on another drive (an uninstall that stopped part way can leave the title behind):
    // the old title starts files that are no longer the game's. It goes, keeping its saves, and the
    // game is prepared from where it is now; the saves come back after (RestoreKeptSaves), as with
    // Recreate bottle: the Windows user folders, not the bottle's registry or other folders.
    struct stat info{};
    if (lstat(HostPath(request.install_path).c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
      return "The game's folder is missing; download it again.";
    Log("moved install app=" + std::to_string(request.runtime_number) + " title=" + existing->title_id + " from=" +
        existing->install_path + " to=" + request.install_path);
    // The art the player gave the title goes with its data to the new title (#213). A move resumed after
    // its title was removed has nothing left to adopt.
    if (const auto adopted = c.installer->AdoptCustomTitleArt(*existing); ArtNotKept(adopted))
      return adopted.message;
    // Recorded as a move, so a removal that stops part way is finished by the next Play or Prepare
    // and never turns into an uninstall of the game's new download.
    if (const auto removed = RunRemove(c, request.runtime_number, false, true); !removed.empty()) {
      Log("moved install app=" + std::to_string(request.runtime_number) + " removal stopped: " + removed);
      return "The game's old PS5 title could not be removed yet. Play tries again.";
    }
    existing.reset();
  }
  // Steam's folder name for the game, which a title with [steam] shows it in: recorded whenever a preparation has it.
  const std::string steam_install_dir =
      rt::IsProsperoSteamInstallDir(request.steam_install_dir) ? request.steam_install_dir : std::string();
  if (existing && !steam_install_dir.empty() && existing->steam_install_dir != steam_install_dir) {
    auto named = *existing;
    named.steam_install_dir = steam_install_dir;
    if (c.records.Update(named).ok) existing = named;
  }
  // Whether the game's Steam page names Ubisoft Connect (Game settings › Ubisoft Connect = Automatic): recorded whenever
  // a preparation knows; unknown keeps what was recorded.
  const std::string store_publisher = StorePublisherOf(request.store_publisher, GameOf(request));
  if (existing && !store_publisher.empty() && existing->store_publisher != store_publisher) {
    auto named = *existing;
    named.store_publisher = store_publisher;
    if (c.records.Update(named).ok) existing = named;
  }
  // Whether its Steam page names Denuvo (Game settings › DRM system calls = Automatic), the same way.
  // A request queued before the page was read takes this run's answer (SetStoreDrm), else what the record knew.
  std::string store_drm = StoreDrmOf(request.store_drm, GameOf(request));
  if (store_drm.empty()) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto known = store_drm_.find(request.runtime_number); known != store_drm_.end())
      store_drm = StoreDrmOf(known->second, GameOf(request));
  }
  if (store_drm.empty()) store_drm = recorded_store_drm;
  unsigned store_drm_rule = recorded_store_drm_rule;
  // An Epic game's programs are read for it instead, at each preparation: an update can add Denuvo or drop it. Not
  // while the record names another folder: what this one holds is not the recorded game's.
  if (const auto epic = !existing || existing->install_path == request.install_path
                            ? EpicStoreDrm(GameOf(request), HostPath(request.install_path))
                            : std::string();
      !epic.empty()) {
    if (epic != store_drm)
      Log("store drm app=" + std::to_string(request.runtime_number) + " " +
          (store_drm.empty() ? std::string("unknown") : store_drm) + "->" + epic + " (programs read)");
    store_drm = epic;
    store_drm_rule = EpicStoreDrmRule(epic);
  }
  if (existing && !store_drm.empty() &&
      (existing->store_drm != store_drm || existing->store_drm_rule != store_drm_rule)) {
    auto named = *existing;
    named.store_drm = store_drm;
    named.store_drm_rule = store_drm_rule;
    if (c.records.Update(named).ok) existing = named;
  }
  // The game's files may have changed (an update): its publisher is looked for again.
  c.install_publishers.erase(existing ? existing->install_id : ToInstallId(GameOf(request)));
  rt::InstallServiceResult started = rt::InstallServiceResult::Success();
  bool game_root_owned = true;
  const auto tighten_working = [&](const std::string& working) -> std::string {
    // The root was checked above; the working folder is known only now (it is where dxvk.conf goes).
    if (!working.empty())
      if (auto unwritable = EnsureWritable(request.install_path, working); !unwritable.empty()) return unwritable;
    return game_root_owned ? TightenWorkingFolder(HostPath(request.install_path), working) : std::string();
  };
  // A kit with game-root-unowned admits a game folder of any owner and mode (publication
  // metadata schema 3), so files a user adds or changes over FTP (mods) are left as they are.
  // Otherwise settings publication writes dxvk.conf into the game folder and requires that
  // folder to belong to the app user without group/other write access. Console
  // downloads are created world-writable; tighten an owned root to 0755. A root
  // owned by anyone else is refused, never taken over. A drive that records no
  // owners or permissions (exFAT) has nothing to check or tighten; the kit must
  // then admit such folders.
  const bool unowned_kit = rt::KitCapabilitiesFromManifest(c.kit->capabilities, true).game_root_unowned;
  if (unowned_kit) {
    struct stat info{};
    if (lstat(HostPath(request.install_path).c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
      return "The game's folder is unavailable.";
    game_root_owned = false;
  } else {
    const auto root = config_.host_namespace_prefix.empty()
        ? std::filesystem::path(request.install_path)
        : config_.host_namespace_prefix / std::filesystem::path(request.install_path).relative_path();
    struct stat info{};
    if (lstat(root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
      return "The game's folder is unavailable.";
    const auto records_ownership = platform::RecordsOwnership(root);
    if (!records_ownership) return "The game's folder can't be written.";
    if (!*records_ownership) {
      if (!rt::KitCapabilitiesFromManifest(c.kit->capabilities, true).game_root_unowned)
        return "This drive doesn't keep file owners, and the installed runtime kit can't start games from it. "
               "Install the game on console storage, or update the runtime kit.";
      Log("game root without ownership path=" + request.install_path);
      game_root_owned = false;
    } else if (info.st_uid != geteuid()) {
      return "The game's folder belongs to another user.";
    } else if ((info.st_mode & 07777) != 0700 && (info.st_mode & 07777) != 0755) {
      if (chmod(root.c_str(), 0755) != 0) return "The game's folder permissions could not be tightened.";
      char mode[8]; std::snprintf(mode, sizeof(mode), "%04o", unsigned(info.st_mode & 07777));
      Log("game root mode " + std::string(mode) + " -> 0755 path=" + request.install_path);
    }
  }
  if (existing) {
    if (const auto refused = tighten_working(WorkingFolder(existing->launch_working_directory, existing->launch_path,
                                                                 existing->launch_in_install_root));
        !refused.empty())
      return refused;
  }
  // Reservations survive a failed allow-list or metadata write. Complete these
  // prerequisites again before a fresh start. Nothing is published yet (a title or
  // bottle left by another kit is refused first), so a reservation bound to an
  // earlier kit's artifacts is bound to this kit's.
  const auto initialize_reserved = [&](rt::RuntimeInstall& record) -> std::string {
    std::vector<rt::RuntimeArtifactIdentity> current;
    for (const auto& artifact : c.kit->view.artifacts)
      current.push_back({artifact.artifact_id, artifact.identity, artifact.sha256});
    const bool bound_current =
        record.artifacts.size() == current.size() &&
        std::all_of(current.begin(), current.end(), [&](const rt::RuntimeArtifactIdentity& wanted) {
          return std::any_of(record.artifacts.begin(), record.artifacts.end(), [&](const auto& bound) {
            return bound.artifact_id == wanted.artifact_id && bound.identity == wanted.identity &&
                   bound.sha256 == wanted.sha256;
          });
        });
    if (!bound_current) {
      if (!record.artifacts.empty()) Log("prepare rebinds app=" + std::to_string(record.runtime_number) + " to the kit's artifacts");
      record.artifacts = std::move(current);
      const auto bound = c.repository.Update(record);
      if (!bound.ok()) return "The runtime kit artifacts could not be recorded: " + bound.message();
    }
    // The art the player gave the title before a move or an uninstall comes back from the kept data (#213),
    // and art in a title left part way is kept, before the metadata is written again.
    const auto kept = HostPath(record.data_root).parent_path() / (record.install_id + kKeptSuffix);
    if (const auto imported = c.installer->ImportCustomTitleArt(record, kept); ArtNotKept(imported))
      return imported.message;
    if (const auto adopted = c.installer->AdoptCustomTitleArt(record); ArtNotKept(adopted))
      return adopted.message;
    // An imported game's first title gets the art in its folder (#444), kept as the player's art (#213). Never a
    // reason to stop: the title keeps Playden's art.
    if (config_.folder_title_art && GameOf(record).store == Store::kLocal && !record.install_path.empty()) {
      const auto game = GameOf(record);
      const auto root = HostPath(record.install_path);
      const auto seeded = c.installer->SeedCustomTitleArt(record, [&] { return config_.folder_title_art(game, root); });
      if (seeded.state != rt::PackageActionState::kComplete)
        Log("prepare keeps no folder art app=" + std::to_string(record.runtime_number) + ": " + seeded.message);
    } else if (config_.store_title_art && GameOf(record).store != Store::kLocal) {
      const auto game = GameOf(record);
      const auto seeded =
          c.installer->SeedCustomTitleArt(record, [&] { return config_.store_title_art(game, request.hero_url); });
      if (seeded.state != rt::PackageActionState::kComplete)
        Log("prepare keeps no store art app=" + std::to_string(record.runtime_number) + ": " + seeded.message);
    }
    if (!c.installer->TitleMetadataCurrent(record) || !TitleVariableRefreshCurrent(c, record) ||
        !TitleIconCurrent(c, record, GameIconFile(record))) {
      const auto written = WriteTitleMetadata(c, record, request.title_name);
      if (written.state != rt::PackageActionState::kComplete) return written.message;
    }
    return {};
  };
  if (existing) {
    // Startup may have failed to publish the list. Never install a rule shell
    // until its durable reservation is admitted by the helper.
    if (const auto listed = SyncTitleAllowList(c); !listed.empty()) return listed;
    if (existing->state == rt::PreparationState::kReady) {
      if (c.coordinator->Activity(existing->title_id) != rt::NativeActivity::kStopped)
        return "Close the game before updating or repairing its PS5 title.";
      // Its title folder was deleted outside Playden: the refresh and an interrupted settings update both read it, so
      // they would fail on every try (#1584). It isn't made again here: that loses what the bottle holds beside the
      // saves, which the player confirms with Recreate bottle.
      if (TitleFolderMissing(*existing)) {
        Log("prepare refused app=" + std::to_string(request.runtime_number) + ": title folder missing title=" + existing->title_id);
        PublishInstalls(c);
        return std::string(kTitleMissing) + kRecreateHint;
      }
      // An interrupted settings update resumes its saved request; nothing is regenerated.
      if (existing->journal) {
        const auto resumed = DrivePublication(c, *existing);
        PublishInstalls(c);
        if (resumed.state == rt::PackageActionState::kComplete) {
          // A resumed recipe switch: the markers and the bottle follow the record's new recipe.
          const auto committed = c.records.Find(existing->install_id);
          if (!committed) return "The game's install record is missing.";
          if (const auto rebound = RebindRecipeMarkers(c, *committed); !rebound.empty()) return rebound;
          if (const auto steps = ApplyPreparationSteps(c, *committed, true); !steps.empty()) return steps;
          Publish([&](RuntimeSnapshot& s) { s.recipe_switch_failures.erase(request.runtime_number); });
          PublishInstalls(c, committed->install_id);
          return {};
        }
        // An unowned upgrade's request that never reached its publication is dropped: the game
        // keeps its owned publication, and the update goes on below as for any Ready game.
        if (!DropUpgradeRequest(c, existing->install_id, resumed.message)) return resumed.message;
        existing = c.records.Find(existing->install_id);
        if (!existing) return "The game's install record is missing.";
      }
      bool changed = false;
      // A recipe switch that committed but stopped before its markers followed: finished here first,
      // or the title would read as another kit's.
      if (const auto rebound = RebindRecipeMarkers(c, *existing); !rebound.empty()) return rebound;
      // Art and a name the player gave the title with another app are kept before anything is written (#213).
      if (const auto adopted = c.installer->AdoptCustomTitleArt(*existing); ArtNotKept(adopted))
        return adopted.message;
      // Older titles carry the kit's generic name and icon: give them the game's.
      const auto installed_name = InstalledTitleName(*existing);
      const bool metadata_current = c.installer->TitleMetadataCurrent(*existing) &&
                                    (request.title_name.empty() || installed_name == request.title_name ||
                                     (installed_name && TitleNameIsCustom(c, *existing, *installed_name))) &&
                                    TitleVariableRefreshCurrent(c, *existing) &&
                                    TitleIconCurrent(c, *existing, GameIconFile(*existing));
      if (!metadata_current) {
        const auto written = WriteTitleMetadata(c, *existing, request.title_name);
        if (written.state != rt::PackageActionState::kComplete) return written.message;
      }
      if (!c.installer->TitleCurrent(*existing) || !metadata_current) {
        // Same kit id and recipe; title files changed (a new wrapper build) or
        // the runtime was rebuilt (same artifacts, new bytes). The registration
        // and publication stay as they are. A rebuilt runtime is copied into the
        // title first and its new artifact hashes recorded only after that.
        auto target = *existing;
        bool runtime_upgrade = false;
        if (target.artifacts.size() == c.kit->view.artifacts.size()) {
          std::vector<rt::RuntimeArtifactIdentity> upgraded;
          bool same_set = true;
          for (const auto& artifact : c.kit->view.artifacts) {
            bool found = false;
            for (const auto& bound : target.artifacts)
              if (bound.artifact_id == artifact.artifact_id) {
                found = true;
                // The recipe must be the one this install was prepared from.
                if (artifact.artifact_id != "runtime" && bound.sha256 != artifact.sha256) same_set = false;
              }
            same_set = same_set && found;
            upgraded.push_back({artifact.artifact_id, artifact.identity, artifact.sha256});
          }
          const auto differs = [&] {
            for (const auto& wanted : upgraded) {
              bool equal = false;
              for (const auto& bound : target.artifacts)
                equal |= bound.artifact_id == wanted.artifact_id && bound.identity == wanted.identity &&
                         bound.sha256 == wanted.sha256;
              if (!equal) return true;
            }
            return false;
          };
          if (same_set && differs()) {
            target.artifacts = std::move(upgraded);
            runtime_upgrade = true;
          }
        }
        const auto refreshed = c.installer->RefreshTitle(target);
        if (runtime_upgrade && refreshed.state == rt::PackageActionState::kComplete) {
          const auto recorded = c.repository.Update(target);
          Log("runtime upgrade app=" + std::to_string(request.runtime_number) + " recorded=" + std::to_string(recorded.ok()));
          if (!recorded.ok()) return "The runtime kit was updated but could not be recorded; press Update again.";
          *existing = target;
        }
        Log("title refresh app=" + std::to_string(request.runtime_number) + " state=" +
            std::to_string(static_cast<int>(refreshed.state)) + " code=" + refreshed.code + " message=" + refreshed.message);
        PublishInstalls(c);
        if (refreshed.state != rt::PackageActionState::kComplete) return refreshed.message;
        changed = true;
      }
      // A game whose folder moved in 0.6 is published again for the new folder first, and an
      // owned publication again as unowned. A moved game whose publication can't be redone
      // (settings older than its title, a recipe Playden no longer has) stays as it is: the way
      // out is the player's confirmed choice.
      if (!existing->moved_from.empty() || NeedsUnownedPublication(c, *existing) || NeedsDrivePublication(c, *existing)) {
        bool again = false;
        std::string deferred;
        if (const auto refused = RepublishSettings(c, *existing, nullptr, true, &again, &deferred); !refused.empty())
          return again ? refused + kRecreateHint : refused;
        const auto install_id = existing->install_id;
        existing = c.records.Find(install_id);
        if (!existing) return "The game's install record is missing.";
        if (deferred.empty()) changed = true;
      }
      // A refreshed title may now admit the kit's modes for its bottle.
      SettleBottle(c, *existing, "update");
      if (const auto unlinked = UnlinkDxvkConfig(*existing); !unlinked.empty()) return unlinked;
      auto admission = c.installer->AdmissionDiagnostic(*existing);
      if (rt::AdmissionNeedsRepair(admission)) {
        const auto repaired = c.installer->RepairBottle(*existing);
        admission = c.installer->AdmissionDiagnostic(*existing);
        Log("bottle repair app=" + std::to_string(request.runtime_number) + " state=" +
            std::to_string(static_cast<int>(repaired.state)) + " code=" + repaired.code + " admission=" + admission);
        if (repaired.state != rt::PackageActionState::kComplete) {
          c.admission[existing->install_id] = admission; PublishInstalls(c);
          return repaired.message;
        }
        changed = true;
      }
      c.admission[existing->install_id] = admission;
      PublishInstalls(c);
      if (rt::AdmissionNeedsRepair(admission)) return "The PS5 title still fails its start check: " + admission;
      OpenGameFolders(c, *existing);
      // An update changed the game's files since its launch was set up: the launch is made again from them.
      if (FilesChanged(*existing)) {
        if (const auto refused = RefreshChangedFiles(c, request, *existing); !refused.empty()) return refused;
        changed = true;
        existing = c.records.Find(existing->install_id);
        if (!existing) return "The game's install record is missing.";
      }
      // The profile was built for the runtime the title had then; the kit's may take more keys (120 Hz output) or
      // fewer. Every Update that gets here publishes the saved settings again when they now write something else
      // (nothing otherwise), so an Update that failed after its title refresh is finished by the next one.
      {
        if (const auto before = c.records.Find(existing->install_id)) RefreshGeneratedRecipeDefaults(c, *before);
        const auto current = c.records.Find(existing->install_id);
        if (!current) return "The game's install record is missing.";
        // As at Play: recovery needs the bottle's registry as the unfinished refresh left it.
        if (current->journal) return "The game's settings update didn't finish. Choose Resume to finish it.";
        bool republished = false;
        const auto refused = RepublishSettings(c, *current, &republished, true, nullptr, nullptr, nullptr, true);
        Log("update republish app=" + std::to_string(request.runtime_number) + " published=" + std::to_string(republished) +
            (refused.empty() ? std::string() : " refused=" + refused));
        if (!refused.empty()) return refused;
        changed = changed || republished;
      }
      return changed ? std::string{} : "This game is already prepared.";
    }
    if (existing->install_path != request.install_path)
      return "The game's files moved since preparation started; recovery is not connected yet.";
    // A recipe that could not be read back (a generated one made again, a community recipe no longer
    // cached) is resolved again before a fresh start; another outcome means a new setup.
    const bool fresh_start = existing->state == rt::PreparationState::kFailed ||
                             existing->state == rt::PreparationState::kUnavailable ||
                             existing->state == rt::PreparationState::kDownloaded;
    if (fresh_start && !RecipeOf(c, *existing)) {
      std::string reason;
      const auto* recipe = rt::IsGeneratedRecipeId(existing->recipe_id) ? GenerateRecipeForPrepare(c, request, &reason, false)
                                                                        : RecipeForPrepare(c, request, &reason);
      if (!recipe) return reason;
      if (rt::InstalledRecipeId(recipe->id) != existing->recipe_id || rt::RecipeVersionTag(*recipe) != existing->recipe_version)
        return "This game's setup changed; remove its PS5 title before preparing it again.";
    }
    // A setup that stopped before a kit swap left its title or bottle made with the earlier kit. Neither
    // Retry nor a fresh start finishes over it (both check them against this kit's), so each Try again
    // would fail the same way: Recreate bottle removes the title and prepares the game again.
    if (fresh_start && c.installer->SetupFromOtherKit(*existing)) {
      Log("prepare refused app=" + std::to_string(request.runtime_number) + ": title or bottle from another kit");
      return std::string("This game's setup was started with another runtime kit.") + kRecreateHint;
    }
    if (fresh_start)
      if (const auto initialized = initialize_reserved(*existing); !initialized.empty()) return initialized;
    if (existing->state == rt::PreparationState::kFailed || existing->state == rt::PreparationState::kUnavailable)
      started = c.service->Retry(existing->install_id);
    else if (existing->state == rt::PreparationState::kDownloaded)
      started = c.service->Prepare(existing->install_id);
    else if (!existing->journal)
      return "The preparation record has no journal to continue.";
    // Re-ensure the staged title (idempotent for a matching title; it also
    // repairs directory modes from earlier builds) before resuming.
    if (existing->state == rt::PreparationState::kPreparing || existing->state == rt::PreparationState::kRegistering) {
      // Only when the next step can run: each step stops while the title may run, and a
      // folder rebuilt here (one the player deleted, say) would put the title back on Home.
      const auto activity = c.coordinator->Activity(existing->title_id);
      if (activity == rt::NativeActivity::kUnknown) return kActivityUnknown;
      if (activity != rt::NativeActivity::kStopped) return "Close the game first.";
      const auto staged = c.installer->StageTitle(*existing);
      Log("resume title check state=" + std::to_string(static_cast<int>(staged.state)) + " code=" + staged.code +
          " message=" + staged.message);
    }
    // Otherwise this is an explicit resume of the saved journal: the service
    // routes it to the saved request or frozen operation, never a new plan, and
    // never resubmits an uncertain registration.
  } else {
    std::string reason;
    const rt::GameRecipe* recipe = RecipeForPrepare(c, request, &reason);
    if (!recipe) return reason;
    // Playden ships its recipes (runtime/recipes) and the kit carries a copy of one of them;
    // only that one must agree with the kit, as the kit's shell was packaged for it.
    if (recipe->id == c.kit->view.recipe.id && rt::RecipeVersionTag(*recipe) != c.kit->view.recipe.version)
      return "The installed runtime kit was built for another version of this game's setup.";
    if (const auto lacks = KitLacksForRecipe(*recipe, c.kit->view); !lacks.empty()) return lacks;
    if (recipe->launch_entries.empty()) return "Steam lists no Windows program this console can start for this game.";
    const auto settings = config_.settings_record ? config_.settings_record(GameOf(request)) : std::nullopt;
    // The title is made for the launch option the player chose, so its publication matches.
    rt::LaunchEntry launch = recipe->launch_entries.front();
    if (settings) {
      auto record = *settings;
      const auto resolved = RecordPreset(c, &record);
      const rt::SettingsPreset* preset = resolved ? &*resolved : nullptr;
      rt::EffectiveSettings effective;
      rt::SettingsError ignored;
      if (rt::BuildEffectiveSettings(*recipe, preset, settings->overrides, rt::KitCapabilitiesFromManifest(c.kit->capabilities, true),
                                     &effective, &ignored) && effective.launch)
        launch = *effective.launch;
      // A program the player picked is checked on disk: it must be there, built as the sheet says.
      if (effective.launch && effective.launch->id == rt::kProgramEntryId) {
        const auto root = HostPath(request.install_path).string();
        const auto found = rt::GameProgramArchitecture(root, launch.executable);
        if (found.empty()) return "The program " + launch.executable + " chosen in Game settings is missing or not a Windows program.";
        if (found != effective.architecture)
          return "The program " + launch.executable + " is " + (found == "pe64" ? "64-bit" : "32-bit") +
                 " but Game settings says otherwise; choose it again in Game settings.";
        // "Don't start" holds for the picked program too, even when another launch option made the recipe.
        const auto refusal = rt::GameProgramRefusal(root, launch.executable, rt::KitCapabilitiesFromManifest(c.kit->capabilities, true),
                                                    rt::RecipeChoicesFrom(*settings).try_anyway);
        if (!refusal.empty()) return refusal;
      }
    }
    if (const auto refused = tighten_working(WorkingFolder(launch.working_directory, launch.executable, launch.in_install_root));
        !refused.empty())
      return refused;
    rt::ReserveRequest reserve;
    // Steam: "steam-<app>" and "playden-steam-<app>", as before.
    const auto game = GameOf(request.game, request.runtime_number);
    reserve.install_id = ToInstallId(game);
    reserve.runtime_number = request.runtime_number;
    reserve.game = game;
    reserve.default_profile_id = ProfileId(game);
    reserve.runtime_bundle_id = c.kit->view.runtime.bundle_id;
    reserve.recipe_id = rt::InstalledRecipeId(recipe->id);
    reserve.recipe_version = rt::RecipeVersionTag(*recipe);
    reserve.settings_revision = settings ? settings->revision : 0;
    reserve.launch_entry_id = launch.id;
    reserve.launch_path = launch.executable;
    reserve.launch_working_directory = launch.working_directory;
    reserve.launch_in_install_root = launch.in_install_root;
    reserve.install_path = request.install_path;
    reserve.volume_id = request.volume_id;
    reserve.steam_install_dir = steam_install_dir;
    reserve.store_publisher = store_publisher;
    reserve.store_drm = store_drm;
    reserve.store_drm_rule = store_drm_rule;
    // Titles removed during this run go last: a kit with fixed titles still gets one back.
    std::vector<std::string> retired;
    for (auto& title : rt::KitTitleCandidates(c.kit->view)) {
      if (c.blocked_leftover_titles.count(title)) continue;
      (c.retired_titles.count(title) ? retired : reserve.kit_title_variants).push_back(std::move(title));
    }
    reserve.kit_title_variants.insert(reserve.kit_title_variants.end(), retired.begin(), retired.end());
    // Only a ShadowMountPlus that does not answer at all is fixed by loading it again. Asked once before the titles
    // are: each of up to 999 would wait for its timeout.
    constexpr const char* kShadowMountSilent =
        "ShadowMountPlus isn't answering. Load it again (or restart the PS5 and jailbreak it again), then try again.";
    if (!c.repository.Find(reserve.install_id) && !reserve.kit_title_variants.empty() &&
        c.registry.Query(reserve.kit_title_variants.front()).reason == "no-response") {
      Log("title reservation refused app=" + std::to_string(request.runtime_number) + " shadowmount=no-response");
      return kShadowMountSilent;
    }
    auto reserved = c.repository.Reserve(reserve);
    if (!reserved.ok()) {
      // Short: the Queue shows it on one line.
      constexpr const char* kNoFreeTitle = "Every PS5 title is in use. Uninstall a game or delete titles in Kept game data (Settings).";
      if (reserved.error() == rt::RepositoryError::kBounds) {
        Log("title reservation refused app=" + std::to_string(request.runtime_number) +
            " held=" + std::to_string(c.repository.ReservedTitles().size()) + ": " + reserved.message());
        return kNoFreeTitle;
      }
      if (reserved.error() != rt::RepositoryError::kTitleVariantsExhausted)
        return "A PS5 title could not be reserved: " + reserved.message();
      // Every ID refused at once usually means one source cannot answer, not that every ID is taken:
      // ask the IDs no other game holds what each source says, until one is not clearly in use.
      std::set<std::string> held;
      for (const auto& title : c.repository.ReservedTitles()) held.insert(title);  // a later build's games' too
      const auto log_prefix = "title reservation refused app=" + std::to_string(request.runtime_number) +
                              " candidates=" + std::to_string(reserve.kit_title_variants.size()) +
                              " held=" + std::to_string(held.size());
      std::size_t occupied = 0;
      std::string first_occupied;
      for (const auto& title : reserve.kit_title_variants) {
        if (held.count(title)) continue;
        const auto report = c.coordinator->ReportAvailability(title);
        const bool unknown = report.database == rt::TitleAvailability::kUnknown ||
                             report.folder == rt::TitleAvailability::kUnknown ||
                             report.shadowmount.state == ps5::RegistrationState::kUnavailable ||
                             report.activity == rt::NativeActivity::kUnknown;
        if (!unknown) {
          if (!occupied++) first_occupied = title + " " + report.Text();
          continue;
        }
        Log(log_prefix + " occupied=" + std::to_string(occupied) + " " + title + " " + report.Text());
        if (report.shadowmount.reason == "no-response")
          return kShadowMountSilent;
        return "Playden could not check that a PS5 title is free for this game. Try again; if it still fails, "
               "open Logs in Settings for details.";
      }
      Log(log_prefix + " occupied=" + std::to_string(occupied) + (first_occupied.empty() ? "" : " first=" + first_occupied));
      return kNoFreeTitle;
    }
    auto record = reserved.value();
    // Before the title exists: it may only start once its helper lists it.
    Log("prepare reserved app=" + std::to_string(request.runtime_number) + " title=" + record.title_id + " ms=" + elapsed_ms());
    if (const auto listed = SyncTitleAllowList(c); !listed.empty()) return listed;
    if (const auto initialized = initialize_reserved(record); !initialized.empty()) return initialized;
    Log("prepare metadata app=" + std::to_string(request.runtime_number) + " ms=" + elapsed_ms());
    PublishInstalls(c);
    started = c.service->Prepare(record.install_id);
  }
  PublishInstalls(c);
  Log("prepare start app=" + std::to_string(request.runtime_number) + " root=" + request.install_path +
      " ok=" + std::to_string(started.ok()) + " ms=" + elapsed_ms() + " message=" + started.message);
  if (!started.ok()) return started.message;
  const auto install_id = existing ? existing->install_id : ToInstallId(GameOf(request.game, request.runtime_number));
  bool checked_after_submit = false;
  for (int steps = 0; steps < kMaxPreparationSteps && !Stopping(); ++steps) {
    const auto current = c.records.Find(install_id);
    if (!current) return "The preparation record disappeared.";
    if (current->state == rt::PreparationState::kReady) {
      OpenGameFolders(c, *current);
      return {};
    }
    if (current->state != rt::PreparationState::kPreparing && current->state != rt::PreparationState::kRegistering)
      return current->last_failure ? current->last_failure->message : "Preparation stopped.";
    const auto before = current->journal ? current->journal->step : std::string{};
    const auto step_began = std::chrono::steady_clock::now();
    const auto step = c.service->Step(install_id);
    const auto step_ended = std::chrono::steady_clock::now();
    ClearWork();  // a step's progress ends with it
    PublishInstalls(c);
    const auto ms = [](auto from, auto to) {
      return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
    };
    const auto after_step = c.records.Find(install_id);
    Log("prepare step app=" + std::to_string(request.runtime_number) + " from=" + before +
        " step_ms=" + ms(step_began, step_ended) + " publish_ms=" + ms(step_ended, std::chrono::steady_clock::now()) +
        " ok=" + std::to_string(step.ok()) + " error=" + std::to_string(static_cast<int>(step.error())) +
        " state=" + (after_step ? std::to_string(static_cast<int>(after_step->state)) : std::string("-")) +
        " to=" + (after_step && after_step->journal ? after_step->journal->step : std::string{}) +
        " code=" + (after_step && after_step->last_failure ? after_step->last_failure->code : std::string("-")) +
        " message=" + step.message);
    // Preparation doesn't wait for a submitted registration: an older ShadowMountPlus registers titles only
    // while no title runs, Playden included. The console is asked once more right away (a title may already be
    // registered); otherwise preparation ends here, and the worker keeps asking the mounter while Playden runs
    // (CheckWaitingRegistrations). Later checks only query the console and never resubmit an armed registration.
    const bool pending = !step.ok() && step.error() == rt::InstallServiceError::kRegistrationPending;
    if (!step.ok() && !pending) return step.message;
    const auto after = c.records.Find(install_id);
    if (pending || (after && after->journal && after->journal->step == "await-native")) {
      if (pending || checked_after_submit) {
        if (awaiting) *awaiting = true;
        return {};
      }
      checked_after_submit = true;
    }
  }
  return Stopping() ? "Preparation was interrupted." : "Preparation did not finish.";
}

namespace {
// Kept bottles: <games>/<install id>.kept, identified by this marker inside.
constexpr char kKeptMarker[] = "playden-kept.json";
// In a bottle once its kept saves were brought back: a kept copy still beside it is then older.
constexpr char kRestoredMarker[] = ".playden-saves-restored";
// In a bottle whose kept saves came back but for files that could not be read: the kept copy stays beside it, as it
// still holds those files, but is not brought back again.
constexpr char kPartlyRestoredMarker[] = ".playden-saves-partly-restored";
// Save backups: <games>/<install id>.saves/<Unix time>/users, the newest few kept.
constexpr char kSaveBackupSuffix[] = ".saves";
constexpr std::size_t kSaveBackupsKept = 3;

// "steam-<app id>", "gog-<id>", "epic-<id>", "ea-<content id>" or "local-<uuid>": the install IDs a kept bottle may
// carry.
bool KeptInstallId(const std::string& id) { return ParseInstallId(id).has_value(); }

// Deletes a tree with lstat/unlink/rmdir: links are removed as links and never
// followed (Wine prefixes link z: to /). std::filesystem::remove_all crashed the
// console title on a retired title folder, so it is not used here. A missing root
// is not an error; the first failure is reported and the walk continues.
// `removed`, when given, is called after each entry the walk deletes (or fails to).
void RemoveTreeNoFollow(const std::string& path, std::error_code& error,
                        const std::function<void()>* removed = nullptr) {
  struct stat info{};
  if (lstat(path.c_str(), &info) != 0) {
    if (errno != ENOENT && !error) error = std::error_code(errno, std::generic_category());
    return;
  }
  if (S_ISDIR(info.st_mode)) {
    if (DIR* directory = opendir(path.c_str())) {
      while (const dirent* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        RemoveTreeNoFollow(path + "/" + name, error, removed);
      }
      closedir(directory);
    } else if (!error) {
      error = std::error_code(errno, std::generic_category());
    }
    if (rmdir(path.c_str()) != 0 && !error) error = std::error_code(errno, std::generic_category());
    if (removed) (*removed)();
    return;
  }
  if (unlink(path.c_str()) != 0 && !error) error = std::error_code(errno, std::generic_category());
  if (removed) (*removed)();
}
void RemoveTreeNoFollow(const std::filesystem::path& path, std::error_code& error,
                        const std::function<void()>* removed = nullptr) {
  error.clear();
  RemoveTreeNoFollow(path.string(), error, removed);
}

// Bytes of the regular files under a tree; links are not followed.
std::uint64_t SizeTreeNoFollow(const std::string& path, int depth = 0) {
  struct stat info{};
  if (depth > 24 || lstat(path.c_str(), &info) != 0) return 0;
  if (S_ISREG(info.st_mode)) return static_cast<std::uint64_t>(info.st_size);
  if (!S_ISDIR(info.st_mode)) return 0;
  std::uint64_t total = 0;
  if (DIR* directory = opendir(path.c_str())) {
    while (const dirent* entry = readdir(directory)) {
      const std::string name = entry->d_name;
      if (name != "." && name != "..") total += SizeTreeNoFollow(path + "/" + name, depth + 1);
    }
    closedir(directory);
  }
  return total;
}

// Entries under a tree, the root included, for deletion progress; links are not followed.
std::uint64_t CountTreeNoFollow(const std::string& path) {
  struct stat info{};
  if (lstat(path.c_str(), &info) != 0) return 0;
  std::uint64_t count = 1;
  if (S_ISDIR(info.st_mode))
    if (DIR* directory = opendir(path.c_str())) {
      while (const dirent* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") count += CountTreeNoFollow(path + "/" + name);
      }
      closedir(directory);
    }
  return count;
}

// Bytes of the regular files under a tree; links are not followed.
std::uint64_t TreeBytes(const std::filesystem::path& root) {
  std::uint64_t total = 0;
  std::error_code error;
  std::size_t entries = 0;
  for (std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, error), end;
       !error && it != end && ++entries < 500000; it.increment(error)) {
    std::error_code ignored;
    if (it->is_symlink(ignored)) { it.disable_recursion_pending(); continue; }
    if (it->is_regular_file(ignored)) total += it->file_size(ignored);
  }
  return total;
}

// The game's own name: a PS5 title name may carry its store, "Half-Life 2 (Steam)" or "(GOG)", "(Epic)", "(EA)".
// Imported games carry none.
std::string WithoutStoreSuffix(std::string name) {
  for (const auto store : {Store::kSteam, Store::kGog, Store::kEpic, Store::kEa}) {
    const auto suffix = " (" + std::string(Traits(store).name) + ")";
    if (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
      name.resize(name.size() - suffix.size());
      break;
    }
  }
  return name;
}

std::optional<KeptBottleView> ReadKeptMarker(const std::filesystem::path& kept, const std::string& install_id) {
  const int fd = open((kept / kKeptMarker).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  std::string bytes(4096, '\0');
  const auto count = read(fd, bytes.data(), bytes.size());
  close(fd);
  if (count <= 0) return std::nullopt;
  bytes.resize(static_cast<std::size_t>(count));
  const auto json = playden::steam::json::Parse(bytes, {4096, 4, 64, 4096});
  if (!json) return std::nullopt;
  const auto* app = json->Find("app_id");
  const auto* name = json->Find("name");
  const auto* kept_at = json->Find("kept_at");
  const auto* size = json->Find("bytes");
  const auto* install = json->Find("install_id");
  // Written for games from other stores; absent means the Steam game app_id names.
  const auto* store = json->Find("store");
  const auto* game = json->Find("game");
  if (!app || !app->is_number() || !install || !install->is_string() || install->text() != install_id) return std::nullopt;
  if ((store == nullptr) != (game == nullptr) || (store && (!store->is_string() || !game->is_string()))) return std::nullopt;
  KeptBottleView view;
  view.install_id = install_id;
  view.runtime_number = static_cast<std::uint32_t>(std::strtoul(app->text().c_str(), nullptr, 10));
  if (name && name->is_string()) view.name = WithoutStoreSuffix(name->text());  // markers written before the name was stripped
  if (kept_at && kept_at->is_number()) view.kept_at = std::strtoll(kept_at->text().c_str(), nullptr, 10);
  if (size && size->is_number()) view.bytes = std::strtoull(size->text().c_str(), nullptr, 10);
  if (store) {
    const auto parsed = ParseStoreKey(store->text());
    if (!parsed) return std::nullopt;
    view.game = GameId{*parsed, game->text()};
    if (!view.game.valid() || ToInstallId(view.game) != install_id || view.runtime_number < rt::kFirstRuntimeNumber ||
        view.runtime_number > rt::kLastRuntimeNumber)
      return std::nullopt;
  } else {
    view.game = GameId::Steam(view.runtime_number);
    if (!view.game.valid() || ToInstallId(view.game) != install_id) return std::nullopt;
  }
  return view;
}

// Copies a saves tree into a private bottle: directories 0700, files keep their
// owner bits, links are skipped (Wine links point outside the bottle).
// Files with another link are skipped (logged): their content may be another file's (a private
// one linked into the profile), which the copy would make the profile's own.
// With `unreadable`, a file or folder that cannot be read is skipped (logged, its path relative to the
// first `from` added) and the rest is copied; without it, the copy stops there. Writing stops it either way.
bool CopySavesTree(const std::filesystem::path& from, const std::filesystem::path& to, std::string* error,
                   const std::function<void(const std::string&)>& log,
                   std::vector<std::string>* unreadable = nullptr, const std::string& relative = {}) {
  struct stat info{};
  if (lstat(to.c_str(), &info) != 0) {
    if (mkdir(to.c_str(), 0700) != 0) { *error = "cannot create " + to.filename().string(); return false; }
  } else if (!S_ISDIR(info.st_mode)) {
    *error = to.filename().string() + " is not a folder"; return false;
  }
  const auto skip = [&](const std::string& path, int code) {
    log("saves copy skips " + path + ": cannot read (errno " + std::to_string(code) + ")");
    unreadable->push_back(path);
  };
  std::error_code iteration;
  for (std::filesystem::directory_iterator it(from, iteration), end; !iteration && it != end; it.increment(iteration)) {
    const auto source = it->path();
    const auto target = to / source.filename();
    const auto name = relative.empty() ? source.filename().string() : relative + "/" + source.filename().string();
    if (lstat(source.c_str(), &info) != 0) {
      // A folder that can be listed but not searched: its entries cannot be looked at, so they count as unread.
      if (unreadable && errno != ENOENT) skip(name, errno);
      continue;
    }
    if (S_ISLNK(info.st_mode)) continue;
    if (S_ISDIR(info.st_mode)) {
      if (!CopySavesTree(source, target, error, log, unreadable, name)) return false;
      continue;
    }
    if (!S_ISREG(info.st_mode)) continue;
    if (info.st_nlink != 1) {
      log("saves copy skips " + source.string() + ": it has " + std::to_string(info.st_nlink) + " links");
      continue;
    }
    const int input = open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (input < 0 && unreadable) {
      skip(name, errno);
      continue;
    }
    struct stat opened{};
    if (input >= 0 && (fstat(input, &opened) != 0 || opened.st_ino != info.st_ino || opened.st_dev != info.st_dev ||
                       opened.st_nlink != 1)) {
      close(input);
      log("saves copy skips " + source.string() + ": it changed while being copied");
      continue;
    }
    const auto temporary = target.parent_path() / ("." + target.filename().string() + ".restore");
    unlink(temporary.c_str());
    const int output = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            (info.st_mode & 0700) | 0600);
    bool ok = input >= 0 && output >= 0;
    int read_error = 0;
    std::vector<char> buffer(64 * 1024);  // heap: console worker stacks are small
    while (ok) {
      const auto count = read(input, buffer.data(), buffer.size());
      if (count < 0 && errno == EINTR) continue;
      if (count < 0) read_error = errno;
      if (count <= 0) { ok = count == 0; break; }
      for (ssize_t offset = 0; ok && offset < count;) {
        const auto written = write(output, buffer.data() + offset, static_cast<std::size_t>(count - offset));
        if (written < 0 && errno == EINTR) continue;
        ok = written > 0; offset += written > 0 ? written : 0;
      }
    }
    ok = ok && fsync(output) == 0;
    if (input >= 0) close(input);
    if (output >= 0) ok = close(output) == 0 && ok;
    if (!ok && read_error != 0 && unreadable) {
      unlink(temporary.c_str());
      skip(name, read_error);
      continue;
    }
    if (!ok || rename(temporary.c_str(), target.c_str()) != 0) {
      unlink(temporary.c_str());
      *error = "cannot copy " + source.filename().string();
      return false;
    }
  }
  if (iteration && unreadable) {
    skip(relative.empty() ? from.filename().string() : relative, iteration.value());
    return true;
  }
  if (iteration) { *error = "cannot list " + from.filename().string(); return false; }
  return true;
}
}  // namespace

std::string RuntimeHost::MaintenanceRefusal(Composition& c, const rt::RuntimeInstall& record) {
  if (record.state != rt::PreparationState::kReady) return "Prepare the game first.";
  if (record.journal) return "Finish the PS5 title's recovery first.";
  if (!c.launch_journal) return "Play is unavailable.";
  const auto pending = c.launch_journal->LoadPending();
  if (!pending.ok) return "The launch record cannot be read; restart Playden.";
  if (pending.session) return "Close the game first.";
  const auto activity = c.coordinator->Activity(record.title_id);
  if (activity == rt::NativeActivity::kUnknown) return kActivityUnknown;
  if (activity != rt::NativeActivity::kStopped) return "Close the game first.";
  return {};
}

void RuntimeHost::SweepRuntimes(Composition& c) {
  if (!c.filesystem_installer) return;
  if (const auto swept = c.filesystem_installer->SweepRuntimes(); swept.state != rt::PackageActionState::kComplete)
    Log("runtime sweep " + swept.code + ": " + swept.message);
  PublishRuntimeCopies(c);
}

void RuntimeHost::PublishRuntimeCopies(Composition& c) {
  std::size_t copies = 0;
  std::uint64_t bytes = 0;
  // The first game to share a folder that is not there yet makes it: that much is not freed.
  std::set<std::string> made;
  if (c.filesystem_installer)
    for (const auto& record : c.repository.Snapshot()) {
      if (record.state != rt::PreparationState::kReady || record.journal) continue;
      std::string folder;
      bool present = true;
      if (const auto own = c.filesystem_installer->TitleRuntimeCopyBytes(record, &folder, &present); own > 0) {
        ++copies;
        if (present || !made.insert(folder).second) bytes += own;
      }
    }
  Publish([&](RuntimeSnapshot& s) {
    s.runtime_copies = copies;
    s.runtime_copy_bytes = bytes;
  });
}

// Share runtime kit files (#1001): each game's title made before its runtime kit could share them carries its own
// copy (about 0.5 GB). A stopped game whose title is current names the shared folder and its copy goes; a game that
// runs or needs Update keeps its copy, and the message says so.
std::string RuntimeHost::ShareRuntimes(Composition& c, bool* ok) {
  *ok = false;
  if (!c.filesystem_installer) return "No runtime kit is installed.";
  if (const auto replaced = KitReplaced(c); !replaced.empty()) return replaced;
  std::size_t shared = 0, update = 0, running = 0, failed = 0;
  std::uint64_t freed = 0;
  std::string failure;
  const auto records = c.repository.Snapshot();
  std::size_t done = 0;
  for (const auto& record : records) {
    if (Stopping()) break;
    ReportWork(done++, records.size());
    if (record.state != rt::PreparationState::kReady || record.journal || record.title_id.empty()) continue;
    struct stat info{};
    const auto win = HostPath(config_.package_paths.console_data_root + "/homebrew/" + record.title_id + "/win");
    if (lstat(win.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) continue;
    bool present = true;
    const auto bytes = c.filesystem_installer->TitleRuntimeCopyBytes(record, nullptr, &present);
    if (bytes == 0) {
      // Not current: its shell can't read the pointer until Update. A current title that still can't share is left.
      if (!c.filesystem_installer->TitleCurrent(record)) ++update;
      continue;
    }
    if (!MaintenanceRefusal(c, record).empty()) { ++running; continue; }
    const auto result = c.filesystem_installer->ShareTitleRuntime(
        record, [&] { return MaintenanceRefusal(c, record).empty(); });
    Log("runtime share app=" + std::to_string(record.runtime_number) + " title=" + record.title_id +
        " state=" + std::to_string(static_cast<int>(result.state)) + " code=" + result.code);
    if (result.state == rt::PackageActionState::kComplete) {
      ++shared;
      if (present) freed += bytes;  // the first game made the folder: its copy moved there
    } else if (result.code == "title-running") {
      ++running;
    } else {
      ++failed;
      if (failure.empty()) failure = result.message;
    }
  }
  SweepRuntimes(c);
  const auto games = [](std::size_t count) { return std::to_string(count) + (count == 1 ? " game" : " games"); };
  char gigabytes[32];
  std::snprintf(gigabytes, sizeof(gigabytes), "%.1f GB", static_cast<double>(freed) / 1e9);
  std::string message = shared == 0 ? std::string("No game's files were shared.")
                                    : games(shared) + (shared == 1 ? " now shares" : " now share") + " the runtime kit's files" +
                                          (freed > 0 ? std::string(" · ") + gigabytes + " freed." : std::string("."));
  if (update > 0) message += " " + games(update) + " need Update first.";
  if (running > 0) message += " " + games(running) + (running == 1 ? " is" : " are") + " running: close " +
                              (running == 1 ? "it" : "them") + " and try again.";
  if (failed > 0) message += " " + games(failed) + " could not share: " + failure;
  *ok = failed == 0;
  return message;
}

// The console keeps the parameters a title was registered with (its download-data area, #1001) until it is
// registered again. The title folder, the bottle, the record and the settings stay; the PS5 forgets the title's
// play time and Home places it again. The record goes through the preparation's registration steps from
// query-native, saved before the title is unregistered, so an interrupted run resumes like any registration.
std::string RuntimeHost::RegisterTitleAgain(Composition& c, const rt::RuntimeInstall& ready, bool* ok) {
  const auto app = std::to_string(ready.runtime_number);
  if (!config_.unregister_title) return "Registering a PS5 title again is not available in this build.";
  // Everything registration checks must hold now: the steps never stage the title or the bottle again.
  if (!TitleRuntimeCurrent(c, ready) || FilesChanged(ready) ||
      rt::AdmissionNeedsRepair(c.installer->AdmissionDiagnostic(ready)))
    return "Update the game first: press Update on the game page.";
  const auto native = c.coordinator->Query(ready);
  if (!native.available) return "The PS5's list of titles can't be read right now. Try again in a moment.";
  if (native.collision || !native.installed || !native.source_available || !native.owned_manifest_matches)
    return "The PS5 title is not registered as Playden's game; Repair it first.";
  const auto package = c.installer->Inspect(ready);
  if (!package.known || !package.template_owned || !package.mutable_bottle_present || !package.mutable_bottle_owned)
    return "The game's bottle is not in place; Repair it first.";
  // The title gets the parameters Playden writes now, with the player's own art and name (#213).
  if (const auto adopted = c.installer->AdoptCustomTitleArt(ready); ArtNotKept(adopted)) return adopted.message;
  std::string name;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto found = title_names_.find(ready.runtime_number); found != title_names_.end()) name = found->second;
  }
  if (name.empty()) name = InstalledTitleName(ready).value_or(std::string());
  if (const auto written = WriteTitleMetadata(c, ready, name); written.state != rt::PackageActionState::kComplete)
    return written.message;
  if (!c.installer->TitleMetadataCurrent(ready)) {
    const auto refreshed = c.installer->RefreshTitle(ready);
    Log("register again app=" + app + " refresh state=" + std::to_string(static_cast<int>(refreshed.state)) +
        " code=" + refreshed.code);
    if (refreshed.state != rt::PackageActionState::kComplete) return refreshed.message;
  }
  const auto parameters = InstalledTitleParameters(ready);
  if (!parameters || rt::TitleRequestsDownloadData(*parameters))
    return "The PS5 title's parameters could not be written without a download area.";
  const auto nonce = config_.uuid();
  if (!nonce) return "No secure random source for the title remover.";
  auto record = ready;
  record.state = rt::PreparationState::kRegistering;
  record.journal = rt::PreparationJournal{"prepare-" + record.install_id, "prepare", "query-native"};
  record.last_failure.reset();
  if (const auto armed = c.repository.Update(record); !armed.ok())
    return "Registering the PS5 title again could not be recorded: " + armed.message();
  PublishInstalls(c, record.install_id);
  Log("register again app=" + app + " title=" + record.title_id + " unregister");
  const auto unregistered = UnregisterTitle(c, record.title_id, *nonce);
  // Registration takes over from query-native: a title still registered is Ready again at once, one gone is
  // submitted, and the mounter registers it at its next scan (on an older ShadowMountPlus, once Playden quits).
  rt::InstallServiceResult step = rt::InstallServiceResult::Success();
  for (int round = 0; round < 4 && !Stopping(); ++round) {
    step = c.service->Step(record.install_id);
    const auto current = c.records.Find(record.install_id);
    if (!step.ok() || !current || !current->journal || current->journal->step == "await-native") break;
  }
  PublishInstalls(c, record.install_id);
  const auto after = c.records.Find(record.install_id);
  Log("register again app=" + app + " unregistered=" + std::to_string(!unregistered) + " step_ok=" +
      std::to_string(step.ok()) + " state=" + (after ? std::to_string(static_cast<int>(after->state)) : std::string("-")) +
      " to=" + (after && after->journal ? after->journal->step : std::string()) + " message=" + step.message);
  if (unregistered) return unregistered->message;
  const bool pending = !step.ok() && step.error() == rt::InstallServiceError::kRegistrationPending;
  if (!step.ok() && !pending) return step.message;
  *ok = true;
  if (after && after->state == rt::PreparationState::kReady) return "The PS5 title is registered again.";
  return "Back on Home soon, or once you quit Playden. Its play time on the PS5 starts from zero.";
}

// ShadowMountPlus 1.7beta6 and later scan while a homebrew title runs, Playden included: a game waiting for the PS5
// may be registered while Playden is open. An older ShadowMountPlus registers it only once Playden quits, and the
// check finds nothing until then.
void RuntimeHost::CheckWaitingRegistrations(Composition& c) {
  std::set<std::uint32_t> busy;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    busy.insert(snapshot_.queued_prepares.begin(), snapshot_.queued_prepares.end());
    if (snapshot_.preparing_app) busy.insert(*snapshot_.preparing_app);
  }
  std::set<std::string> waiting;
  std::set<std::uint32_t> named;
  bool found = false;
  for (const auto& record : c.repository.Snapshot()) {
    if (!AwaitingRegistration(record)) continue;
    waiting.insert(record.install_id);
    if (registered_named_.count(record.install_id)) {
      named.insert(record.runtime_number);
      continue;
    }
    // A game queued or being prepared is checked by that preparation.
    if (busy.count(record.runtime_number)) continue;
    if (c.registry.Query(record.title_id).state != ps5::RegistrationState::kReady) continue;
    Log("registration check app=" + std::to_string(record.runtime_number) + " title=" + record.title_id + " registered");
    registered_named_.insert(record.install_id);
    named.insert(record.runtime_number);
    found = true;
  }
  std::erase_if(registered_named_, [&waiting](const std::string& id) { return !waiting.count(id); });
  // Published only when it changes: the check runs every few seconds.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!found && snapshot_.registered_waiting == named) return;
  }
  Publish([&](RuntimeSnapshot& s) {
    s.registered_waiting = std::move(named);
    if (found) ++s.registered_serial;
  });
}

void RuntimeHost::ScheduleRegistrationCheck(Composition* c) {
  bool waiting = false;
  if (c && c->repository.Loaded())
    for (const auto& record : c->repository.Snapshot())
      if (AwaitingRegistration(record)) { waiting = true; break; }
  bool cleared = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!waiting) {
      registration_check_at_.reset();
      registered_named_.clear();
      if (!snapshot_.registered_waiting.empty()) {
        snapshot_.registered_waiting.clear();
        ++snapshot_.revision;
        cleared = true;
      }
    } else if (!registration_check_at_) {
      registration_check_at_ = std::chrono::steady_clock::now() + config_.registration_poll_interval;
    }
  }
  if (cleared) published_.notify_all();
}

std::filesystem::path RuntimeHost::SaveBackupRoot(const std::string& install_id) const {
  return HostPath(config_.package_paths.console_data_root + "/playden/games") / (install_id + kSaveBackupSuffix);
}

std::string RuntimeHost::RunMaintenance(Composition& c, std::uint32_t app, RuntimeMaintenance action, bool* ok) {
  *ok = false;
  std::optional<rt::RuntimeInstall> record;
  for (const auto& candidate : c.repository.Snapshot())
    if (candidate.runtime_number == app) record = candidate;
  if (!record) return "This game has no PS5 title yet.";
  if (const auto replaced = KitReplaced(c); !replaced.empty()) return replaced;
  if (const auto refused = MaintenanceRefusal(c, *record); !refused.empty()) {
    // Settings saved while the game runs reach it on the next Play from Playden.
    if (action == RuntimeMaintenance::kApplySettings) return "Changes apply the next time Playden starts the game.";
    return refused;
  }
  // The game is stopped: a bottle opened over FTP gets its modes back before anything reads it (#568).
  HealBottle(c, record->data_root, record->title_id, &*record);
  // Saves can still be backed up and shaders cleared; everything else reads or writes the title's folder.
  if (action != RuntimeMaintenance::kBackupSaves && action != RuntimeMaintenance::kClearShaderCache &&
      TitleFolderMissing(*record)) {
    Log("maintenance refused app=" + std::to_string(app) + ": title folder missing title=" + record->title_id);
    PublishInstalls(c, record->install_id);
    return std::string(kTitleMissing) + kRecreateHint;
  }
  switch (action) {
    case RuntimeMaintenance::kApplySettings: {
      bool published = false;
      auto refused = RepublishSettings(c, *record, &published);
      if (!refused.empty()) return refused;
      *ok = true;
      return published ? "Settings applied." : "Settings are up to date.";
    }
    case RuntimeMaintenance::kClearShaderCache: {
      rt::LaunchEntry launch{record->launch_entry_id, {}, record->launch_path, record->launch_working_directory, {},
                             record->launch_in_install_root};
      std::string reason;
      if (!rt::ClearShaderCache(launch, HostPath(record->install_path).string(), &reason))
        return "The shader cache could not be cleared: " + reason + ".";
      *ok = true;
      return "Shader cache cleared. Shaders compile again on the next start.";
    }
    case RuntimeMaintenance::kRepair: {
      // An owned publication with a kit that admits unowned folders fails the start check once
      // the player opened the folder; it is published again as unowned, just below.
      const bool unowned_upgrade = NeedsUnownedPublication(c, *record) || NeedsDrivePublication(c, *record);
      const auto working = WorkingFolder(record->launch_working_directory, record->launch_path, record->launch_in_install_root);
      if (const auto unwritable = EnsureWritable(record->install_path, working); !unwritable.empty())
        return unwritable;
      if (const auto unlinked = UnlinkDxvkConfig(*record); !unlinked.empty()) return unlinked;
      const auto repaired = c.installer->RepairBottle(*record);
      const auto admission = c.installer->AdmissionDiagnostic(*record);
      c.admission[record->install_id] = admission;
      Log("maintenance repair app=" + std::to_string(app) + " state=" + std::to_string(static_cast<int>(repaired.state)) +
          " code=" + repaired.code + " admission=" + admission);
      PublishInstalls(c, record->install_id);
      if (repaired.state != rt::PackageActionState::kComplete) return "The bottle could not be repaired: " + repaired.message;
      // A game whose folder moved fails the check until it is published again, just below.
      if (rt::AdmissionNeedsRepair(admission) && record->moved_from.empty() && !unowned_upgrade)
        return "The PS5 title still fails its start check: " + admission;
      std::string deferred;
      if (auto refused = RepublishSettings(c, *record, nullptr, true, nullptr, &deferred); !refused.empty())
        return refused;
      if (!record->moved_from.empty() || unowned_upgrade)
        if (const auto current = c.records.Find(record->install_id))
          if (const auto checked = c.installer->AdmissionDiagnostic(*current); checked != "ok")
            return (deferred.empty() ? std::string() : "The game folder could not be published for mods: " + deferred + " ") +
                   "The PS5 title still fails its start check: " + checked;
      *ok = true;
      if (const auto current = c.records.Find(record->install_id)) OpenGameFolders(c, *current);
      if (!deferred.empty()) return "Repaired, but the game folder could not be published for mods: " + deferred;
      if (!c.installer->TitleCurrent(*record) || !c.installer->TitleMetadataCurrent(*record))
        return "Repaired. The PS5 title also has an update: press Update on the game page.";
      return "Repaired. The game's start files and settings are in place.";
    }
    case RuntimeMaintenance::kRegisterAgain:
      return RegisterTitleAgain(c, *record, ok);
    case RuntimeMaintenance::kRepairPublisher: {
      const auto* game = PublisherOf(c, *record);
      if (!game) return "This game has no publisher files.";
      const auto name = PublisherDisplayName(game->publisher);
      if (auto failed = RestorePublisher(c, *record); !failed.empty()) return failed;
      if (auto refused = RepublishSettings(c, *record); !refused.empty()) return refused;
      *ok = true;
      return "The " + name + " files are in place again.";
    }
    case RuntimeMaintenance::kBackupSaves: {
      const auto users = HostPath(record->data_root) / "library/prefixes/game/drive_c/users";
      struct stat info{};
      if (lstat(users.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return "The game has no Windows user folders to back up.";
      const auto root = SaveBackupRoot(record->install_id);
      if (lstat(root.c_str(), &info) != 0 && (mkdir(root.c_str(), 0777) != 0 || chmod(root.c_str(), 0777) != 0))
        return "The backup folder could not be made.";
      const auto stamp = std::to_string(config_.unix_time());
      const auto staging = root / ("." + stamp + ".partial");
      const auto target = root / stamp;
      std::error_code error;
      RemoveTreeNoFollow(staging, error);
      if (mkdir(staging.c_str(), 0777) != 0) return "The backup folder could not be made.";
      std::string reason;
      // The copy is private like the bottle it comes from; no title uses a backup, so it is opened to FTP
      // whole (#868), launcher sign-ins aside, before it takes its name.
      const bool copied = CopySavesTree(users, staging / "users", &reason, [this](const std::string& line) { Log(line); });
      if (copied) OpenKeptBottle(staging, "users/prospero");
      if (!copied || rename(staging.c_str(), target.c_str()) != 0) {
        RemoveTreeNoFollow(staging, error);
        Log("maintenance backup failed app=" + std::to_string(app) + " " + reason);
        return "The saves could not be backed up" + (reason.empty() ? std::string(".") : ": " + reason + ".");
      }
      // Keep the newest few; older ones are removed (and so is any partial copy).
      std::vector<std::pair<long long, std::filesystem::path>> backups;
      for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().string();
        if (!name.empty() && name.front() == '.') { std::error_code ignored; RemoveTreeNoFollow(it->path(), ignored); continue; }
        backups.emplace_back(std::strtoll(name.c_str(), nullptr, 10), it->path());
      }
      std::sort(backups.begin(), backups.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
      for (std::size_t index = kSaveBackupsKept; index < backups.size(); ++index) {
        std::error_code ignored;
        RemoveTreeNoFollow(backups[index].second, ignored);
      }
      Log("maintenance backup app=" + std::to_string(app) + " stamp=" + stamp);
      PublishInstalls(c, record->install_id);
      *ok = true;
      return "Saves backed up. Playden keeps the newest " + std::to_string(kSaveBackupsKept) + " backups.";
    }
  }
  return {};
}

std::filesystem::path RuntimeHost::HostPath(const std::string& console_path) const {
  return config_.host_namespace_prefix.empty()
      ? std::filesystem::path(console_path)
      : config_.host_namespace_prefix / std::filesystem::path(console_path).relative_path();
}

std::string RuntimeHost::SyncTitleAllowList(Composition& c) {
  if (!c.kit || std::none_of(c.kit->view.variants.begin(), c.kit->view.variants.end(),
                             [](const rt::KitTitleVariant& variant) { return variant.any_title; }))
    return {};
  if (!config_.write_title_allow_list) return "This console can't let new PS5 titles start.";
  std::set<std::string> titles;
  for (const auto& record : c.repository.Snapshot())
    if (rt::KitVariantFor(c.kit->view, record.title_id)) titles.insert(record.title_id);
  // A later build's game keeps starting from Home: its title stays reserved, so it stays allowed.
  for (const auto& foreign : c.repository.ForeignInstalls())
    if (rt::KitVariantFor(c.kit->view, foreign.title_id)) titles.insert(foreign.title_id);
  std::string contents;
  for (const auto& title : titles) contents += title + "\n";
  std::string error;
  if (!config_.write_title_allow_list(contents, &error)) {
    Log("title allow-list write failed titles=" + std::to_string(titles.size()) + " error=" + error);
    return "The list of PS5 titles allowed to start could not be written: " + error;
  }
  Log("title allow-list titles=" + std::to_string(titles.size()));
  return {};
}

bool RuntimeHost::TitleListed(Composition& c, const std::string& title_id) {
  if (c.coordinator->Inventory(title_id) != rt::TitleAvailability::kFree) return true;
  struct stat info{};
  return lstat(HostPath("/user/app/" + title_id).c_str(), &info) == 0;
}

void RuntimeHost::PublishKeptBottles(Composition& c) {
  std::set<std::string> recorded;
  for (const auto& record : c.repository.Snapshot()) recorded.insert(record.install_id);
  for (const auto& foreign : c.repository.ForeignInstalls()) recorded.insert(foreign.install_id);
  std::vector<KeptBottleView> kept;
  const auto games = HostPath(config_.package_paths.console_data_root + "/playden/games");
  std::error_code error;
  for (std::filesystem::directory_iterator it(games, error), end; !error && it != end; it.increment(error)) {
    const auto name = it->path().filename().string();
    const std::size_t suffix = std::strlen(kKeptSuffix);
    if (name.size() <= suffix || name.compare(name.size() - suffix, suffix, kKeptSuffix) != 0) continue;
    const auto install_id = name.substr(0, name.size() - suffix);
    if (!KeptInstallId(install_id) || recorded.count(install_id)) continue;
    std::error_code ignored;
    if (it->is_symlink(ignored) || !it->is_directory(ignored)) continue;
    if (auto view = ReadKeptMarker(it->path(), install_id)) {
      // A game from another store keeps its number: installed again, it gets the same one back.
      if (const auto remembered = c.repository.RememberNumber(view->game, view->runtime_number); !remembered.ok()) {
        Log("kept bottle skipped install=" + install_id + ": " + remembered.message());
        continue;
      }
      view->data_root = config_.package_paths.console_data_root + "/playden/games/" + name;
      kept.push_back(std::move(*view));
    }
  }
  for (const auto& view : kept) LearnNumber(view.game, view.runtime_number);
  std::sort(kept.begin(), kept.end(), [](const auto& a, const auto& b) { return a.kept_at > b.kept_at; });
  Publish([&](RuntimeSnapshot& s) { s.kept_bottles = std::move(kept); });
}

std::optional<RuntimeHost::RemovalFailure> RuntimeHost::RetireTitle(
    Composition& c, const std::string& title_id, const std::string& operation_id,
    const rt::LeftoverTitle* expected) {
  const auto source = config_.homebrew_root / title_id;
  // ShadowMount must no longer discover the source before the native title goes.
  const auto manual = c.registry.RemoveManualSource(title_id);
  Log("remove manual source title=" + title_id + " ok=" + std::to_string(manual.ok) + " stage=" + manual.stage);
  struct stat info{};
  if (LstatTitleSource(source, &info) != 0) {
    if (errno == ENOENT) return std::nullopt;
    return RemovalFailure{"source-unavailable", "The PS5 title's folder cannot be checked."};
  }
  if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid())
    return RemovalFailure{"source-foreign", "The PS5 title's folder is not Playden's; it was left as it is."};
  if (expected && (expected->device != static_cast<std::uint64_t>(info.st_dev) ||
                   expected->inode != static_cast<std::uint64_t>(info.st_ino)))
    return RemovalFailure{"source-changed", "The PS5 title's folder changed since it was found; it was left as it is."};
  std::string reason;
  const auto trash = config_.state_root / "trash";
  // Moved already by a removal that stopped before it recorded so: the old name still leads there (#1473).
  if (struct stat moved{}; lstat((trash / (title_id + "-" + operation_id)).c_str(), &moved) == 0 && S_ISDIR(moved.st_mode) &&
                           moved.st_dev == info.st_dev && moved.st_ino == info.st_ino) {
    Log("remove retired already title=" + title_id);
    return std::nullopt;
  }
  if (!rt::EnsureOpenDirectories(config_.boundary, config_.state_root, trash, &reason)) {
    Log("remove trash unavailable title=" + title_id + ": " + reason);
    return RemovalFailure{"trash-unavailable", "Playden could not prepare its trash folder; try again to finish."};
  }
  auto homebrew = platform::ManagedDirectory::Open(config_.homebrew_root, platform::DirectoryPolicy::kApprovedTree);
  auto destination = platform::ManagedDirectory::Open(trash, platform::DirectoryPolicy::kApprovedTree);
  struct stat checked{};
  if (!homebrew || !destination || !homebrew->InspectChild(title_id, &checked) ||
      checked.st_dev != info.st_dev || checked.st_ino != info.st_ino || checked.st_uid != info.st_uid ||
      !homebrew->RenameChild(title_id, *destination, title_id + "-" + operation_id, false) ||
      !homebrew->Sync() || !destination->Sync()) {
    Log("remove retire failed title=" + title_id + " errno=" + std::to_string(errno));
    return RemovalFailure{"retire-failed", "The PS5 title's folder could not be moved away; try again to finish."};
  }
  Log("remove retired title=" + title_id);
  return std::nullopt;
}

std::optional<RuntimeHost::RemovalFailure> RuntimeHost::UnregisterTitle(
    Composition& c, const std::string& title_id, const std::string& operation_id) {
  bool listed = TitleListed(c, title_id);
  TitleRemoverResult result;
  if (listed) {
    if (!config_.unregister_title)
      return RemovalFailure{"remover-unavailable", "Removing PS5 titles is not available in this build."};
    result = config_.unregister_title(title_id, operation_id);
    Log("remove unregister title=" + title_id + " sent=" + std::to_string(result.sent) + " code=" +
        (result.code ? std::to_string(*result.code) : std::string("none")) + " detail=" + result.detail);
    for (int poll = 0; listed && poll < config_.removal_confirm_polls && !Stopping(); ++poll) {
      listed = TitleListed(c, title_id);
      if (!listed) break;
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait_for(lock, config_.removal_poll_interval, [this] { return stopping_; });
    }
    if (listed) listed = TitleListed(c, title_id);
  }
  if (!listed) return std::nullopt;
  if (!result.sent)
    return RemovalFailure{"remover-unavailable", "Playden could not start its title remover. Retry to try again."};
  if (result.code && *result.code != 0) {
    char code[16]; std::snprintf(code, sizeof(code), "0x%08x", static_cast<unsigned>(*result.code));
    Log("remove unregister refused title=" + title_id + " code=" + code);
    return RemovalFailure{"unregister-refused", "The console refused to remove the PS5 title; try again to finish."};
  }
  return RemovalFailure{"unregister-unconfirmed",
                        "The console has not confirmed that the PS5 title is gone. Retry checks again."};
}

std::string RuntimeHost::DeleteRetiredTitle(const std::string& title_id, const std::string& operation_id) {
  const auto trash = config_.state_root / "trash" / (title_id + "-" + operation_id);
  struct stat info{};
  if (lstat(trash.c_str(), &info) != 0 && errno == ENOENT) return {};
  auto parent = platform::ManagedDirectory::Open(trash.parent_path(), platform::DirectoryPolicy::kOpenTree);
  if (!parent || !parent->InspectChild(trash.filename().string(), &info) ||
      !S_ISDIR(info.st_mode) || info.st_uid != geteuid())
    return "The retired PS5 title's folder is not Playden's; it was left as it is.";
  const auto total = CountTreeNoFollow(trash.string());
  std::uint64_t done = 0;
  const std::function<void()> removed = [&] { ReportWork(++done, total); };
  std::error_code error;
  RemoveTreeNoFollow(trash, error, &removed);
  ClearWork();
  if (!error) return {};
  Log("remove retired folder not deleted title=" + title_id + ": " + error.message());
  return "The PS5 title's files could not be deleted; try again to finish.";
}

int RuntimeHost::LstatTitleSource(const std::filesystem::path& source, struct stat* info) const {
  errno = 0;
  return config_.lstat_title_source ? config_.lstat_title_source(source, info) : lstat(source.c_str(), info);
}

bool RuntimeHost::TitleFolderMissing(const rt::RuntimeInstall& record) const {
  if (record.state != rt::PreparationState::kReady || record.title_id.empty()) return false;
  struct stat info{};
  if (LstatTitleSource(config_.homebrew_root / record.title_id, &info) == 0 || errno != ENOENT) return false;
  return lstat(config_.homebrew_root.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

RuntimeHost::RetiredSource RuntimeHost::CheckRetiredSource(const std::string& title_id, const std::string& operation_id,
                                                           bool delete_retired) {
  const auto source = config_.homebrew_root / title_id;
  const auto read = [&](struct stat* info) { return LstatTitleSource(source, info); };
  struct stat info{};
  if (read(&info) != 0) {
    if (errno == ENOENT) return RetiredSource::kGone;
    Log("remove source unreadable title=" + title_id + " errno=" + std::to_string(errno));
    return RetiredSource::kUnknown;
  }
  // The console can go on resolving a folder's old name after the folder was moved (#1473): seen with ShadowMount
  // scanning a manual source as it was moved to the trash. The listing no longer shows the name, which leads to the
  // folder in the trash until that folder is deleted. Only that same folder counts; any other is a new one.
  const auto retired = config_.state_root / "trash" / (title_id + "-" + operation_id);
  struct stat moved{};
  if (lstat(retired.c_str(), &moved) != 0 || !S_ISDIR(moved.st_mode) || moved.st_uid != geteuid() ||
      moved.st_dev != info.st_dev || moved.st_ino != info.st_ino) {
    Log("remove source still there title=" + title_id + " ino=" + std::to_string(info.st_ino));
    return RetiredSource::kPresent;
  }
  Log("remove source name leads to the retired folder title=" + title_id + " ino=" + std::to_string(info.st_ino));
  if (!delete_retired) return RetiredSource::kGone;
  // Deleted now, while the journal can still bring the uninstall back here: that ends the old name.
  if (const auto failed = DeleteRetiredTitle(title_id, operation_id); !failed.empty()) return RetiredSource::kPresent;
  struct stat after{};
  if (read(&after) != 0) return errno == ENOENT ? RetiredSource::kGone : RetiredSource::kUnknown;
  // Still the same, now deleted, folder: nothing is left under that name to remove.
  if (after.st_dev == moved.st_dev && after.st_ino == moved.st_ino) {
    Log("remove source name outlasts the retired folder title=" + title_id);
    return RetiredSource::kGone;
  }
  return RetiredSource::kPresent;
}

namespace {
std::string LeftoverDeleteFile(const std::string& title) { return "leftover-" + title + ".json"; }

bool LeftoverOperationId(const std::string& operation) {
  if (operation.size() != 36) return false;
  for (std::size_t i = 0; i < operation.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) { if (operation[i] != '-') return false; }
    else if (!((operation[i] >= '0' && operation[i] <= '9') ||
               (operation[i] >= 'a' && operation[i] <= 'f'))) return false;
  }
  return true;
}
}  // namespace

std::string RuntimeHost::SaveLeftoverDelete(Composition& c, const LeftoverDelete& request) {
  const auto& title = request.title;
  const auto text = "{\"schema\":1,\"title\":\"" + title.title_id + "\",\"operation_id\":\"" + request.operation_id +
      "\",\"step\":\"" + request.step + "\",\"device\":" + std::to_string(title.device) +
      ",\"inode\":" + std::to_string(title.inode) + ",\"name\":\"" + JsonEscaped(title.name) +
      "\",\"bytes\":" + std::to_string(title.bytes) + "}\n";
  // Storage's durable writer uses ManagedDirectory and creates the journal 0600 before writing.
  c.blocked_leftover_titles.insert(title.title_id);
  const auto saved = c.storage.WriteDurable(LeftoverDeleteFile(title.title_id), Bytes(text.begin(), text.end()));
  if (!saved.ok()) {
    // A failed sync may follow a successful rename: only a fresh journal read after restart may
    // decide which step is durable. Never continue using the previous in-memory step.
    c.leftover_deletes.erase(title.title_id);
    Log("leftover delete journal not saved title=" + title.title_id + ": " + saved.message());
    return "The removal could not be recorded; restart Playden, then try again.";
  }
  c.leftover_deletes[title.title_id] = request;
  return {};
}

bool RuntimeHost::FilesGone(const rt::RuntimeInstall& record) {
  // A game moving to another drive is not gone: its files are on their way.
  if (record.title_id.empty() || record.install_path.empty() || !record.moved_from.empty() ||
      (record.journal && record.journal->operation == "remove-move"))
    return false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!gone_installs_.count(record.install_id)) return false;
  }
  // Checked again here, not only by the install service: files put back (over FTP, say) since its last look count.
  struct stat info{};
  return lstat(HostPath(record.install_path).c_str(), &info) != 0 && errno == ENOENT;
}

void RuntimeHost::PublishLeftoverTitles(Composition& c) {
  // Every title a record holds, a later build's games' included, is never a leftover.
  // But a game whose files are gone (#1167): its title is a leftover too, which Delete uninstalls (RunDeleteLeftover).
  std::unordered_set<std::string> gone;
  for (const auto& record : c.repository.Snapshot())
    if (FilesGone(record)) gone.insert(record.title_id);
  const auto reserved_titles = c.repository.ReservedTitles();
  std::unordered_set<std::string> reserved;
  for (const auto& title : reserved_titles)
    if (!gone.count(title)) reserved.insert(title);
  for (const auto& foreign : c.repository.ForeignInstalls()) reserved.insert(foreign.title_id);
  auto titles = rt::FindLeftoverTitles(config_.homebrew_root, c.repository.Loaded() && c.leftover_journals_known,
                                      c.repository.Snapshot(), reserved, gone,
                                      [&c](const std::string& title) { return c.coordinator->Activity(title); }, geteuid());
  // A retired title still waiting for the remover remains available to retry, even though its
  // source has left the scan root. Its private journal reserves the ID until completion.
  if (c.repository.Loaded())
    for (const auto& [id, request] : c.leftover_deletes) {
      if (reserved.count(id) || c.coordinator->Activity(id) != rt::NativeActivity::kStopped) continue;
      if (std::none_of(titles.begin(), titles.end(), [&](const auto& title) { return title.title_id == id; }))
        titles.push_back(request.title);
    }
  std::sort(titles.begin(), titles.end(), [](const auto& a, const auto& b) { return a.title_id < b.title_id; });
  std::string ids;
  for (const auto& title : titles) ids += " " + title.title_id;
  Log("leftover titles found=" + std::to_string(titles.size()) + ids);
  Publish([&](RuntimeSnapshot& s) { s.leftover_titles = std::move(titles); });
}

std::string RuntimeHost::RunDeleteLeftover(Composition& c, LeftoverDelete request) {
  const auto id = request.title.title_id;
  const auto fail = [&](const std::string& message) {
    Log("leftover delete failed title=" + id + " step=" + request.step + " " + message);
    return message;
  };
  if (!c.leftover_journals_known) return fail("The PS5 title removal records cannot be read; restart Playden before retrying.");
  if (!c.repository.Loaded()) {
    const auto loaded = c.repository.Load();
    PublishInstalls(c);
    if (!loaded.ok()) {
      Log("leftover delete records unavailable: " + loaded.message());
      return fail("Playden's records of PS5 titles cannot be read.");
    }
  }
  // A game whose files are gone still has its record (#1167): its title goes as an uninstall does, saves kept.
  const auto records = c.repository.Snapshot();
  for (const auto& record : records) {
    if (record.title_id != id) continue;
    if (!FilesGone(record)) return fail("This PS5 title now belongs to an installed game; it was left as it is.");
    // RunRemove finds its record by number: another record with it would be the one removed.
    if (std::count_if(records.begin(), records.end(),
                      [&](const rt::RuntimeInstall& other) { return other.runtime_number == record.runtime_number; }) != 1)
      return fail("Another PS5 title belongs to this game; uninstall it from the game's page.");
    // An uninstall that deletes saves, stopped part way, would go on deleting them: this one promises to keep them.
    if (record.journal && record.journal->operation == "remove-saves")
      return fail("An uninstall that deletes this game's saves is unfinished; uninstall it from the game's page.");
    // The folder found is the one removed: a folder put in its place since is left alone.
    struct stat title_info{};
    if (lstat((config_.homebrew_root / id).c_str(), &title_info) == 0 &&
        (request.title.device != static_cast<std::uint64_t>(title_info.st_dev) ||
         request.title.inode != static_cast<std::uint64_t>(title_info.st_ino)))
      return fail("The PS5 title's folder changed since it was found; it was left as it is.");
    Log("leftover delete uninstalls install=" + record.install_id + " title=" + id + ": its game files are gone");
    Publish([](RuntimeSnapshot& s) { s.deleting_leftover_step = "Removing PS5 title…"; });
    const auto app = record.runtime_number;
    if (const auto refusal = RunRemove(c, app, false); !refusal.empty()) return fail(refusal);
    PublishKeptBottles(c);
    if (std::erase_if(prepared_history_, [app](const PreparedGame& entry) { return entry.runtime_number == app; })) {
      SavePreparedHistory();
      PublishPrepared(&c);
    }
    Log("leftover delete complete title=" + id);
    return {};
  }
  // A later build's game holds its title too (ReservedTitles names every record's).
  for (const auto& title : c.repository.ReservedTitles())
    if (title == id) return fail("This PS5 title now belongs to an installed game; it was left as it is.");
  if (const auto pending = c.leftover_deletes.find(id); pending != c.leftover_deletes.end()) request = pending->second;
  else if (c.blocked_leftover_titles.count(id))
    return fail("The removal record cannot be read; restart Playden before retrying.");
  auto homebrew = platform::ManagedDirectory::Open(config_.homebrew_root, platform::DirectoryPolicy::kApprovedTree);
  if (!homebrew) return fail("The PS5 title's folder cannot be checked.");
  const auto activity = c.coordinator->Activity(id);
  if (activity == rt::NativeActivity::kActive) return fail("Close the game before uninstalling it.");
  if (activity != rt::NativeActivity::kStopped) return fail(kActivityUnknown);
  const auto source = config_.homebrew_root / id;
  struct stat info{};
  if (request.step != "retire" && !request.operation_id.empty() &&
      CheckRetiredSource(id, request.operation_id, false) == RetiredSource::kGone) {
    // Past "retire" the folder is in the trash: gone, or its old name still leads there (#1473). Its last step deletes it.
  } else if (LstatTitleSource(source, &info) == 0) {
    if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid())
      return fail("The PS5 title's folder is not Playden's; it was left as it is.");
    if (request.step != "retire" || request.title.device != static_cast<std::uint64_t>(info.st_dev) ||
        request.title.inode != static_cast<std::uint64_t>(info.st_ino))
      return fail("The PS5 title's folder changed since it was found; it was left as it is.");
  } else if (errno != ENOENT) return fail("The PS5 title's folder cannot be checked.");
  else if (request.operation_id.empty()) return fail("This leftover PS5 title is no longer available.");
  if (!request.operation_id.empty()) {
    const auto trash = config_.state_root / "trash";
    const auto retired = trash / (id + "-" + request.operation_id);
    if (lstat(retired.c_str(), &info) == 0) {
      const auto parent = platform::ManagedDirectory::Open(trash, platform::DirectoryPolicy::kOpenTree);
      if (!parent || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() ||
          request.title.device != static_cast<std::uint64_t>(info.st_dev) ||
          request.title.inode != static_cast<std::uint64_t>(info.st_ino))
        return fail("The retired PS5 title's folder changed; it was left as it is.");
    } else if (errno != ENOENT) return fail("The retired PS5 title's folder cannot be checked.");
  }
  // Check the inventory before retiring: an unavailable remover must leave a listed title's source intact.
  if (TitleListed(c, id) && !config_.unregister_title)
    return fail("Removing PS5 titles is not available in this build.");
  if (request.operation_id.empty()) {
    const auto operation = config_.uuid();
    if (!operation || !LeftoverOperationId(*operation)) return fail("No secure random source for the removal.");
    request.operation_id = *operation;
    if (const auto error = SaveLeftoverDelete(c, request); !error.empty()) return fail(error);
  }
  if (request.step == "retire") {
    Publish([](RuntimeSnapshot& s) { s.deleting_leftover_step = "Removing PS5 title…"; });
    if (const auto error = RetireTitle(c, id, request.operation_id, &request.title)) return fail(error->message);
    request.step = "unregister";
    if (const auto error = SaveLeftoverDelete(c, request); !error.empty()) return fail(error);
  }
  if (request.step == "unregister") {
    Publish([](RuntimeSnapshot& s) { s.deleting_leftover_step = "Removing PS5 title…"; });
    if (Stopping()) return fail("The removal will continue when Playden starts again.");
    if (const auto error = UnregisterTitle(c, id, request.operation_id)) return fail(error->message);
    request.step = "trash";
    if (const auto error = SaveLeftoverDelete(c, request); !error.empty()) return fail(error);
  }
  // A restart or a retry still checks the native inventory before clearing the durable journal.
  if (TitleListed(c, id)) return fail("The console has not confirmed that the PS5 title is gone. Retry checks again.");
  Publish([](RuntimeSnapshot& s) { s.deleting_leftover_step = "Deleting title files…"; });
  if (const auto error = DeleteRetiredTitle(id, request.operation_id); !error.empty()) return fail(error);
  const auto cleared = c.storage.RemoveDurable(LeftoverDeleteFile(id));
  if (!cleared.ok()) {
    c.leftover_deletes.erase(id);
    Log("leftover delete journal not cleared title=" + id + ": " + cleared.message());
    return fail("The removal could not be finished; restart Playden, then try again.");
  }
  c.leftover_deletes.erase(id);
  c.blocked_leftover_titles.erase(id);
  c.retired_titles.insert(id);
  Log("leftover delete complete title=" + id);
  return {};
}

void RuntimeHost::ResumeLeftoverDeletes(Composition& c) {
  // Every entry named like a journal counts, whatever it is: one that cannot be inspected still
  // reserves its title. A listing that stops early leaves the journals unknown.
  std::vector<std::string> names;
  DIR* directory = opendir(config_.state_root.c_str());
  if (!directory && errno != ENOENT) {
    c.leftover_journals_known = false;
    Log("leftover removal journals unavailable: errno " + std::to_string(errno));
    return;
  }
  if (directory) {
    for (;;) {
      errno = 0;
      const dirent* entry = readdir(directory);
      if (!entry) break;
      const std::string name = entry->d_name;
      if (name.rfind("leftover-", 0) == 0) names.push_back(name);
    }
    const int listing_error = errno;
    closedir(directory);
    if (listing_error != 0) {
      c.leftover_journals_known = false;
      Log("leftover removal journals unavailable: errno " + std::to_string(listing_error));
      return;
    }
  }
  for (const auto& entry_name : names) {
    // A journal is written before the removal changes anything, so a half-written one alone (.tmp) holds nothing.
    if (entry_name.size() > 4 && entry_name.compare(entry_name.size() - 4, 4, ".tmp") == 0) continue;
    const auto id = entry_name.size() == 23 && entry_name.substr(18) == ".json" ? entry_name.substr(9, 9) : std::string();
    if (!rt::IsManagedTitle(id)) {
      Log("leftover removal journal name not understood: " + entry_name);
      continue;
    }
    c.blocked_leftover_titles.insert(id);
    const auto directory = platform::ManagedDirectory::Open(config_.state_root, platform::DirectoryPolicy::kOpenTree);
    struct stat journal_info{};
    if (!directory || !directory->InspectChild(entry_name, &journal_info) || !S_ISREG(journal_info.st_mode) ||
        journal_info.st_uid != geteuid()) {
      Log("leftover removal journal permissions invalid title=" + id); continue;
    }
    const auto bytes = c.storage.ReadDurable(entry_name, 8192);
    const auto json = bytes.ok() ? steam::json::Parse(std::string(bytes.value().begin(), bytes.value().end())) : std::nullopt;
    if (!json || !json->is_object()) { Log("leftover removal journal invalid title=" + id); continue; }
    const auto schema = json->Find("schema"), title = json->Find("title"), operation = json->Find("operation_id"),
               step = json->Find("step"), device = json->Find("device"), inode = json->Find("inode"),
               name = json->Find("name"), size = json->Find("bytes");
    if (json->object().size() != 8 || !schema || schema->AsUint64() != 1 || !title || !title->is_string() ||
        title->text() != id || !operation || !operation->is_string() || !LeftoverOperationId(operation->text()) ||
        !step || !step->is_string() || (step->text() != "retire" && step->text() != "unregister" && step->text() != "trash") ||
        !device || !device->AsUint64() || !inode || !inode->AsUint64() || !name || !name->is_string() ||
        name->text().size() > 4096 || !size || !size->AsUint64()) {
      Log("leftover removal journal invalid title=" + id); continue;
    }
    LeftoverDelete request;
    request.title = {id, config_.homebrew_root / id, name->text(), *size->AsUint64(), *device->AsUint64(), *inode->AsUint64()};
    request.operation_id = operation->text();
    request.step = step->text();
    c.leftover_deletes[id] = request;
  }
  // Each journal is reconciled before startup's trash housekeeping; failed ones retain their folder.
  const auto pending = c.leftover_deletes;
  for (const auto& [id, request] : pending) {
    Publish([&](RuntimeSnapshot& s) { s.deleting_leftover_title = id; });
    const auto error = RunDeleteLeftover(c, request);
    ClearWork();
    Publish([&](RuntimeSnapshot& s) {
      s.deleting_leftover_title.reset();
      s.deleting_leftover_step.clear();
      if (!error.empty()) s.leftover_delete_failures[id] = error;
      else s.leftover_delete_failures.erase(id);
      ++s.leftover_deletes_handled;
    });
  }
}

std::optional<RuntimeHost::RemovalFailure> RuntimeHost::KeepBottle(
    const std::filesystem::path& bottle, const std::string& install_id, const GameId& game,
    std::uint32_t runtime_number, const std::string& name, const std::string& operation_id) {
  const auto kept = bottle.parent_path() / (install_id + kKeptSuffix);
  const auto keep_failed = [&](const char* message, int error) {
    Log("remove keeps no bottle install=" + install_id + " errno=" + std::to_string(error));
    return RemovalFailure{"bottle-keep", message};
  };
  DropOnlineSession(bottle);
  // An Epic ownership token left by a start that never finished is an entitlement: never kept, and never opened to
  // everyone with the rest of the bottle.
  if (!rt::RemoveEpicOwnershipToken(bottle / "library/prefixes/game"))
    Log("epic ownership token " + bottle.filename().string() + " could not be removed from the kept bottle");
  std::error_code error;
  struct stat info{};
  const bool restored = lstat((bottle / kRestoredMarker).c_str(), &info) == 0;
  const bool partly_restored = lstat((bottle / kPartlyRestoredMarker).c_str(), &info) == 0;
  const bool kept_before = lstat(kept.c_str(), &info) == 0;
  // A bottle that becomes the kept copy leaves the runtime kit's Windows folder behind (#1450): about 480 MB of the
  // template's system files, made again with the next install, which brings back only the Windows user folders
  // (RestoreKeptSaves). Done before the rename, so an uninstall that stops here trims the rest when it resumes. A
  // bottle set aside (an older kept copy still holds the saves) stays whole. A failure is only logged. Every folder on
  // the way must be the bottle's own: one a player linked elsewhere (#868) is never followed, and the trim is skipped.
  if (!kept_before || restored || partly_restored) {
    auto folder = bottle;
    bool own = true, linked = false;
    for (const char* part : {"library", "prefixes", "game", "drive_c"}) {
      folder /= part;
      if (!own) break;
      const bool found = lstat(folder.c_str(), &info) == 0;
      own = found && S_ISDIR(info.st_mode);
      linked = found ? !own : errno != ENOENT;
    }
    if (own) {
      RemoveTreeNoFollow(folder / "windows", error);  // links are removed, never followed
      if (error) Log("kept bottle keeps part of its Windows folder install=" + install_id + ": " + error.message());
      error.clear();
    } else if (linked) {
      Log("kept bottle keeps its Windows folder install=" + install_id + ": drive C is not the bottle's own folder");
    }
  }
  // A Steam game's marker is as before; another store's also names its game.
  const auto identity = game.store == Store::kSteam ? std::string()
      : ",\"store\":\"" + std::string(Traits(game.store).key) + "\",\"game\":\"" + JsonEscaped(game.value) + "\"";
  const auto marker = "{\"schema\":1,\"install_id\":\"" + install_id + "\",\"app_id\":" +
                      std::to_string(runtime_number) + identity + ",\"name\":\"" + JsonEscaped(name) +
                      "\",\"kept_at\":" + std::to_string(config_.unix_time ? config_.unix_time() : std::int64_t(time(nullptr))) +
                      ",\"bytes\":" + std::to_string(TreeBytes(bottle)) + "}\n";
  const int fd = open((bottle / kKeptMarker).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
  const bool written = fd >= 0 && write(fd, marker.data(), marker.size()) == static_cast<ssize_t>(marker.size()) &&
                       fsync(fd) == 0;
  if (fd >= 0) close(fd);
  if (!written) return RemovalFailure{"bottle-keep", "The game's saves could not be marked as kept; try again to finish."};
  if (kept_before && partly_restored) {
    // The kept copy came back but for files that could not be read: this bottle has the newer saves and becomes the
    // kept copy; the older one, which still holds those files, is set aside beside it, never deleted.
    const auto aside = bottle.parent_path() / (install_id + ".set-aside-" + operation_id);
    Log("remove sets the partly restored kept bottle aside install=" + install_id);
    if (rename(kept.c_str(), aside.c_str()) != 0)
      return keep_failed("An older copy of the game's saves could not be set aside; try again to finish.", errno);
    if (rename(bottle.c_str(), kept.c_str()) != 0)
      return keep_failed("The game's saves could not be kept; try again to finish.", errno);
  } else if (kept_before && !restored) {
    // The kept copy's saves were never brought back into this bottle (a preparation after a move or
    // reinstall stopped before that): the kept copy holds them and stays. The newer bottle is set
    // aside beside it, never deleted.
    const auto aside = bottle.parent_path() / (install_id + ".set-aside-" + operation_id);
    Log("remove keeps the unrestored kept bottle install=" + install_id + "; newer bottle set aside");
    if (rename(bottle.c_str(), aside.c_str()) != 0)
      return keep_failed("The game's newer bottle could not be set aside; try again to finish.", errno);
  } else if (kept_before) {
    // An older kept copy whose saves this bottle already has: the bottle replaces it.
    Log("remove replaces older kept bottle install=" + install_id);
    RemoveTreeNoFollow(kept, error);
    if (error) return RemovalFailure{"bottle-keep", "An older copy of the game's saves could not be replaced; try again to finish."};
    if (rename(bottle.c_str(), kept.c_str()) != 0)
      return keep_failed("The game's saves could not be kept; try again to finish.", errno);
  } else if (rename(bottle.c_str(), kept.c_str()) != 0) {
    return keep_failed("The game's saves could not be kept; try again to finish.", errno);
  }
  // No title starts a kept or set-aside bottle, so it is opened to FTP whole (#868), launcher sign-ins
  // (runtime::PrivateProfilePaths) aside. A failure is only logged: the saves are kept either way.
  OpenKeptBottle(kept);
  OpenKeptBottle(bottle.parent_path() / (install_id + ".set-aside-" + operation_id));
  return std::nullopt;
}

void RuntimeHost::OpenKeptBottle(const std::filesystem::path& folder, const std::filesystem::path& profile) {
  struct stat info{};
  if (lstat(folder.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return;
  rt::SharedTreeOptions options;
  options.private_paths = {};
  options.open_private_folders = true;
  for (const auto& path : rt::PrivateProfilePaths()) options.private_paths.push_back(profile / path);
  options.keep_file = [](const std::filesystem::path& relative) {
    return platform::data_roots::IsSecretFile(relative.filename().string());
  };
  const auto opened = rt::OpenTreeToEveryone(folder, options);
  if (!opened.ok || opened.skipped || opened.truncated)
    Log("kept bottle not fully opened path=" + folder.string() + " changed=" + std::to_string(opened.changed) +
        " skipped=" + std::to_string(opened.skipped) + " truncated=" + std::to_string(opened.truncated));
}

PlaydenRemovalOutcome RuntimeHost::RunRemovePlayden(Composition& c, bool keep_saves) {
  PlaydenRemovalOutcome outcome;
  const auto paths = rt::ConsoleRemovalPaths(config_.host_namespace_prefix);
  const auto stop = [&](std::string message) {
    Log("playden removal stopped: " + message);
    outcome.message = std::move(message);
    PublishInstalls(c);
    PublishKeptBottles(c);
    PublishLeftoverTitles(c);
    return outcome;
  };
  // Nothing of a game may run: its title is removed, and Wine holds its bottle.
  if (c.launch_journal) {
    const auto pending = c.launch_journal->LoadPending();
    if (!pending.ok) return stop("The launch record cannot be read. Restart Playden and try again.");
    if (pending.session) return stop("Close the game first. A game started from Playden may still be running or suspended.");
  }
  const auto records = c.repository.Snapshot();
  for (const auto& record : records)
    if (c.coordinator->Activity(record.title_id) != rt::NativeActivity::kStopped)
      return stop("Close every game first: " + record.title_id + " is running or suspended.");
  // A drive that isn't there keeps its playden folder: the player is told which.
  std::set<std::string> disconnected;
  for (const auto& record : records) {
    const auto path = std::filesystem::path(record.install_path);
    auto it = path.begin();
    if (path.is_absolute() && ++it != path.end() && *it == "mnt" && ++it != path.end()) {
      const auto mount = std::filesystem::path("/mnt") / *it;
      struct stat info{};
      if (lstat(HostPath(mount.string()).c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) disconnected.insert(mount.string());
    }
  }
  outcome.disconnected.assign(disconnected.begin(), disconnected.end());
  Log("playden removal starts games=" + std::to_string(records.size()) + " keep_saves=" + std::to_string(keep_saves) +
      " disconnected=" + std::to_string(disconnected.size()));
  if (!rt::SaveRemovalJournal(paths.data_root, {rt::RemovalStep::kTitles, keep_saves}))
    return stop("Playden could not record that it is being removed (" + std::string(std::strerror(errno)) + ").");
  // 1. Every game's PS5 title, as Uninstall does (its bottle kept as <id>.kept with keep_saves).
  for (const auto& record : records) {
    Publish([&](RuntimeSnapshot& s) { s.removing_app = record.runtime_number; });
    const auto refusal = RunRemove(c, record.runtime_number, !keep_saves);
    Publish([](RuntimeSnapshot& s) { s.removing_app.reset(); });
    if (!refusal.empty()) return stop("A game's PS5 title could not be removed (" + record.title_id + "): " + refusal);
  }
  // 2. Titles of Playden's with no game record left (an interrupted uninstall, an older version).
  PublishLeftoverTitles(c);
  for (const auto& title : Snapshot().leftover_titles) {
    const auto refusal = RunDeleteLeftover(c, LeftoverDelete{title, {}, "retire"});
    if (!refusal.empty()) return stop("A leftover PS5 title could not be removed (" + title.title_id + "): " + refusal);
  }
  // 3. No title left to allow (the list itself goes with Playden's files).
  if (const auto refused = SyncTitleAllowList(c); !refused.empty()) Log("playden removal allow-list: " + refused);
  if (!rt::SaveRemovalJournal(paths.data_root, {rt::RemovalStep::kFiles, keep_saves}))
    return stop("Playden could not record that its PS5 titles are gone.");
  Log("playden removal titles done; removing files");
  // 4. The files. Nothing is logged after this: the log folder is gone.
  const auto removed = rt::RemovePlaydenFiles(paths, keep_saves, config_.as_root, {});
  outcome.complete = removed.complete;
  outcome.kept = removed.kept;
  outcome.failed = removed.failed;
  if (!removed.complete) outcome.message = "Some of Playden's files could not be removed.";
  return outcome;
}

void RuntimeHost::KeepUnrecordedBottles(Composition& c) {
  // Every reason to doubt which bottles are unrecorded stops the whole pass: a kept bottle is
  // renamed away from where its game's title looks for it.
  // A leftover deletion journal, even an unreadable one, may stand for a retired title that still names a bottle.
  if (!c.repository.Loaded() || !c.leftover_journals_known || !c.blocked_leftover_titles.empty()) return;
  const auto records = c.repository.Snapshot();
  std::set<std::string> recorded_installs;
  for (const auto& record : records) recorded_installs.insert(record.install_id);
  for (const auto& foreign : c.repository.ForeignInstalls()) recorded_installs.insert(foreign.install_id);
  // A PS5 title starts the bottle its game-launch.json names, running or not, whatever owns its folder and
  // whatever the records say about it: that bottle stays until the title is deleted (Storage lists it as a leftover).
  std::set<std::string> named_installs, named_roots;
  {
    std::error_code error;
    for (std::filesystem::directory_iterator it(config_.homebrew_root, error), end; !error && it != end;
         it.increment(error)) {
      const auto title = it->path().filename().string();
      if (!rt::IsManagedTitle(title)) continue;
      struct stat info{};
      if (lstat(it->path().c_str(), &info) != 0) {
        Log("unrecorded bottles not kept: " + title + " cannot be inspected");
        return;
      }
      if (!S_ISDIR(info.st_mode)) continue;
      const int fd = open((it->path() / "game-launch.json").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      std::string bytes;
      if (fd >= 0) {
        char chunk[4096];
        for (ssize_t count; (count = read(fd, chunk, sizeof(chunk))) > 0 && bytes.size() <= 8192;)
          bytes.append(chunk, static_cast<std::size_t>(count));
        close(fd);
      } else if (errno == ENOENT) {
        continue;  // no descriptor: the title names no bottle
      }
      const auto json = bytes.size() <= 8192 ? playden::steam::json::Parse(bytes) : std::nullopt;
      const auto* install = json ? json->Find("install_id") : nullptr;
      const auto* root = json ? json->Find("data_root") : nullptr;
      if (!install || !install->is_string() || !root || !root->is_string()) {
        Log("unrecorded bottles not kept: the game-launch.json of " + title + " cannot be read");
        return;
      }
      named_installs.insert(install->text());
      named_roots.insert(root->text());
    }
    if (error) {
      Log("unrecorded bottles not kept: " + config_.homebrew_root.string() + " cannot be listed");
      return;
    }
  }
  const auto console_games = config_.package_paths.console_data_root + "/playden/games";
  const auto games = HostPath(console_games);
  std::vector<std::string> found;
  {
    std::error_code error;
    for (std::filesystem::directory_iterator it(games, error), end; !error && it != end; it.increment(error)) {
      const auto install_id = it->path().filename().string();
      if (!KeptInstallId(install_id) || recorded_installs.count(install_id) || named_installs.count(install_id) ||
          named_roots.count(console_games + "/" + install_id))
        continue;
      struct stat info{};
      if (lstat(it->path().c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid()) continue;
      found.push_back(install_id);
    }
  }
  bool kept_any = false;
  for (const auto& install_id : found) {
    const auto game = ParseInstallId(install_id);
    if (!game) continue;
    std::uint32_t number = 0;
    if (const auto app = game->steam_app()) {
      number = *app;
    } else {
      const auto assigned = c.repository.RuntimeNumberFor(*game);
      if (!assigned.ok()) {
        Log("unrecorded bottle not kept install=" + install_id + ": " + assigned.message());
        // A failed write leaves the records unread: every later decision would rest on them.
        if (!c.repository.Loaded()) return;
        continue;
      }
      number = assigned.value();
    }
    const auto operation = config_.uuid();
    if (!operation) { Log("unrecorded bottles not kept: no secure random source"); return; }
    const auto bottle = games / install_id;
    std::string name;
    {
      const int fd = open((bottle / "title-metadata/sce_sys/param.json").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd >= 0) {
        std::string bytes;
        char chunk[4096];
        for (ssize_t count; (count = read(fd, chunk, sizeof(chunk))) > 0 && bytes.size() < 64 * 1024;)
          bytes.append(chunk, static_cast<std::size_t>(count));
        close(fd);
        name = WithoutStoreSuffix(TitleNameOf(bytes).value_or(std::string{}));
      }
    }
    if (const auto failed = KeepBottle(bottle, install_id, *game, number, name, *operation)) {
      Log("unrecorded bottle not kept install=" + install_id + ": " + failed->message);
      continue;
    }
    Log("unrecorded bottle kept install=" + install_id);
    kept_any = true;
  }
  if (kept_any) PublishKeptBottles(c);
}

// Removal of a game's PS5 title, journaled in its install record so an interrupted
// removal continues where it stopped: retire the title folder out of ShadowMount's
// scan root, unregister the title through the one-shot remover, keep or delete the
// bottle, then drop the record once the console no longer lists the title.
std::string RuntimeHost::RunRemove(Composition& c, std::uint32_t app, bool delete_saves, bool moving) {
  // After a failed write the records are unknown until read again, and an empty list would read
  // as "no PS5 title": the game's files would then be deleted under a title that still exists.
  if (!c.repository.Loaded()) {
    const auto loaded = c.repository.Load();
    PublishInstalls(c);
    if (!loaded.ok()) {
      Log("remove records unavailable: " + loaded.message());
      return "Playden's records of PS5 titles cannot be read.";
    }
    Log("remove records read again installs=" + std::to_string(c.repository.Snapshot().size()));
  }
  std::optional<rt::RuntimeInstall> found;
  for (const auto& record : c.repository.Snapshot())
    if (record.runtime_number == app) found = record;
  if (!found) return {};  // no PS5 title: nothing to remove
  auto record = *found;
  if (!config_.unregister_title) return "Removing PS5 titles is not available in this build.";
  if (c.launch_journal) {
    const auto pending = c.launch_journal->LoadPending();
    if (!pending.ok) return "The launch record cannot be read; restart Playden before uninstalling.";
    if (pending.session && pending.session->install_id == record.install_id)
      return "Close the game before uninstalling it.";
  }
  const auto activity = c.coordinator->Activity(record.title_id);
  if (activity == rt::NativeActivity::kActive) return "Close the game before uninstalling it.";
  if (activity != rt::NativeActivity::kStopped) return kActivityUnknown;
  const bool resuming = record.state == rt::PreparationState::kRemoving && record.journal &&
                        record.journal->operation.rfind("remove", 0) == 0;
  // The game's name for the kept bottle, read before its title folder goes.
  std::string game_name;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto named = title_names_.find(app); named != title_names_.end()) game_name = named->second;
  }
  if (game_name.empty()) game_name = InstalledTitleName(record).value_or(std::string{});
  game_name = WithoutStoreSuffix(std::move(game_name));
  auto save = [&](const char* where) -> std::string {
    const auto updated = c.repository.Update(record);
    PublishInstalls(c);
    if (!updated.ok()) {
      Log(std::string("remove record update failed at ") + where + ": " + updated.message());
      return std::string("The uninstall could not be recorded.");
    }
    return {};
  };
  if (!resuming) {
    const auto operation = config_.uuid();
    if (!operation) return "No secure random source for the removal.";
    record.state = rt::PreparationState::kRemoving;
    record.journal = rt::PreparationJournal{*operation, delete_saves ? "remove-saves" : moving ? "remove-move" : "remove",
                                            "retire"};
    record.last_failure.reset();
    if (auto failed = save("start"); !failed.empty()) return failed;
  }
  // An uninstall that deletes saves takes over a removal its game's move started (that one keeps them).
  if (resuming && delete_saves && record.journal->operation == "remove-move") {
    record.journal->operation = "remove-saves";
    if (auto failed = save("adopt"); !failed.empty()) return failed;
  }
  delete_saves = record.journal->operation == "remove-saves";
  // The player reads one short sentence; the details stay in the log.
  const auto fail = [&](const std::string& code, const std::string& message, const std::string& detail = {}) {
    record.last_failure = rt::RuntimeFailure{code, message};
    save("failure");
    Log("remove failed install=" + record.install_id + " step=" + record.journal->step + " code=" + code + ": " +
        (detail.empty() ? message : detail));
    return message;
  };
  const auto advance = [&](const char* step) {
    record.journal->step = step;
    record.last_failure.reset();
    return save(step);
  };
  Log("remove install=" + record.install_id + " title=" + record.title_id + " step=" + record.journal->step +
      " delete_saves=" + std::to_string(delete_saves));
  const auto source = config_.homebrew_root / record.title_id;
  if (record.journal->step == "retire") {
    // Saves kept: so is the art the player gave the title (#213), for a reinstall. Never a reason to stop an uninstall.
    if (!delete_saves)
      if (const auto adopted = c.installer->AdoptCustomTitleArt(record); adopted.state != rt::PackageActionState::kComplete)
        Log("remove keeps no title art install=" + record.install_id + ": " + adopted.message);
    // The game's files stay (Steam removes them, or the game is prepared again): its publisher's
    // files leave with the title. A failure is logged; it doesn't hold the removal back.
    if (const auto restored = RestorePublisher(c, record, true); !restored.empty())
      Log("remove publisher files install=" + record.install_id + " kept: " + restored);
    if (const auto failed = RetireTitle(c, record.title_id, record.journal->operation_id))
      return fail(failed->code, failed->message);
    if (auto failed = advance("unregister"); !failed.empty()) return failed;
  }
  if (record.journal->step == "unregister") {
    if (const auto failed = UnregisterTitle(c, record.title_id, record.journal->operation_id))
      return fail(failed->code, failed->message);
    if (auto failed = advance("bottle"); !failed.empty()) return failed;
  }
  if (record.journal->step == "bottle") {
    const auto bottle = HostPath(record.data_root);
    const auto kept = bottle.parent_path() / (record.install_id + kKeptSuffix);
    std::error_code error;
    struct stat info{};
    const bool present = lstat(bottle.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
    if (delete_saves) {
      // Deleting a bottle takes a while: its progress is the entries removed of those counted.
      const std::uint64_t total = CountTreeNoFollow(kept.string()) + (present ? CountTreeNoFollow(bottle.string()) : 0);
      std::uint64_t done = 0;
      const std::function<void()> removed = [&] { ReportWork(++done, total); };
      RemoveTreeNoFollow(kept, error, &removed);  // links are removed, never followed
      if (!error && present) RemoveTreeNoFollow(bottle, error, &removed);
      if (!error) RemoveTreeNoFollow(SaveBackupRoot(record.install_id), error);
      ClearWork();
      if (error) return fail("bottle-delete", "The game's saves could not be deleted; try again to finish.", error.message());
      // The bottle's recipe registry values went with it.
      c.storage.Remove(RecipeRegistryFile(record.install_id));
      c.registry_revisions.erase(record.install_id);
    } else if (present) {
      if (const auto failed = KeepBottle(bottle, record.install_id, GameOf(record), record.runtime_number, game_name,
                                         record.journal->operation_id))
        return fail(failed->code, failed->message);
    }
    if (auto failed = advance("erase"); !failed.empty()) return failed;
  }
  // Erase: both the console inventory and the title folder must be gone.
  rt::NativeTitleAvailability confirmed;
  confirmed.inventory = TitleListed(c, record.title_id) ? rt::TitleAvailability::kOccupied : rt::TitleAvailability::kFree;
  // The folder is checked only once the console no longer lists the title: that check may delete the retired copy.
  const auto source_state = confirmed.inventory == rt::TitleAvailability::kFree
      ? CheckRetiredSource(record.title_id, record.journal->operation_id, true) : RetiredSource::kUnknown;
  confirmed.source_path = source_state == RetiredSource::kGone ? rt::TitleAvailability::kFree : rt::TitleAvailability::kOccupied;
  // Saves an uninstall deletes after a move had already kept them (it took over past the bottle step):
  // gone before the record, so a failure keeps the journal and the next attempt deletes them again.
  if (delete_saves) {
    const auto kept = HostPath(record.data_root).parent_path() / (record.install_id + kKeptSuffix);
    std::error_code error;
    struct stat kept_info{};
    if (lstat(kept.c_str(), &kept_info) == 0) RemoveTreeNoFollow(kept, error);
    if (!error) RemoveTreeNoFollow(SaveBackupRoot(record.install_id), error);
    if (error) return fail("bottle-delete", "The game's saves could not be deleted; try again to finish.", error.message());
    c.storage.Remove(RecipeRegistryFile(record.install_id));
    c.registry_revisions.erase(record.install_id);
  }
  const auto erased = c.repository.EraseAfterUnregister(record.install_id, confirmed);
  if (!erased.ok()) {
    const char* const states[] = {"gone", "present", "unknown"};
    const auto detail = erased.message() + " inventory=" + (confirmed.inventory == rt::TitleAvailability::kFree ? "free" : "listed") +
                        " source=" + states[static_cast<int>(source_state)];
    if (confirmed.inventory != rt::TitleAvailability::kFree)
      return fail("erase", "The console still lists the PS5 title; try again to finish.", detail);
    if (source_state == RetiredSource::kPresent)
      return fail("erase", "The PS5 title's folder is still there; try again to finish.", detail);
    if (source_state == RetiredSource::kUnknown)
      return fail("erase", "The PS5 title's folder can't be checked; try again to finish.", detail);
    return fail("erase", "The uninstall could not be finished; try again to finish.", detail);
  }
  // The title is gone; a stale entry would only let a later title with its ID start early.
  if (const auto listed = SyncTitleAllowList(c); !listed.empty()) Log("remove allow-list: " + listed);
  // The game's generated recipe (applied, or kept beside a community recipe) is made again from
  // Steam's launch options on the next prepare.
  {
    const auto generated_id = playden::GeneratedRecipeId(GameOf(record));
    c.storage.Remove(GeneratedRecipeFile(generated_id));
    const auto before = c.recipes.size();
    c.recipes.erase(std::remove_if(c.recipes.begin(), c.recipes.end(),
                                   [&](const rt::GameRecipe& recipe) { return recipe.id == generated_id; }),
                    c.recipes.end());
    if (c.recipes.size() != before) PublishRecipes(c);
  }
  c.admission.erase(record.install_id);
  c.install_publishers.erase(record.install_id);
  Publish([&](RuntimeSnapshot& s) {
    s.recipe_fallbacks.erase(record.runtime_number);
    s.recipe_switch_failures.erase(record.runtime_number);
  });
  // A normal uninstall's record is already erased; leftover failures keep their private journal.
  DeleteRetiredTitle(record.title_id, record.journal->operation_id);
  // Deleting the retired folder ends a stale name of it (#1473); the log says when one outlasts it.
  if (struct stat left{}; lstat(source.c_str(), &left) == 0)
    Log("remove source name still resolves title=" + record.title_id + " ino=" + std::to_string(left.st_ino));
  PublishInstalls(c);
  Log("remove complete install=" + record.install_id + " title=" + record.title_id);
  c.retired_titles.insert(record.title_id);
  return {};
}

std::string RuntimeHost::RestoreKeptSaves(Composition& c, std::uint32_t app) {
  std::optional<rt::RuntimeInstall> record;
  for (const auto& candidate : c.repository.Snapshot())
    if (candidate.runtime_number == app && (candidate.state == rt::PreparationState::kReady || AwaitingRegistration(candidate)))
      record = candidate;
  if (!record) return {};
  const auto bottle = HostPath(record->data_root);
  const auto kept = bottle.parent_path() / (record->install_id + kKeptSuffix);
  struct stat info{};
  if (lstat(kept.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return {};
  // This bottle already has the kept saves (some files of them, for a partial restore): the kept copy is older than
  // what the game saved since, and is not copied over it.
  if (lstat((bottle / kRestoredMarker).c_str(), &info) == 0 || lstat((bottle / kPartlyRestoredMarker).c_str(), &info) == 0)
    return {};
  const auto from = kept / "library/prefixes/game/drive_c/users";
  const auto to = bottle / "library/prefixes/game/drive_c/users";
  std::string reason;
  // Files that cannot be read (left by FTP with another owner, or a mode that shuts Playden out) are skipped: the
  // rest comes back, and the kept copy, which still holds them, stays.
  std::vector<std::string> unreadable;
  if (lstat(from.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
    if (lstat(to.parent_path().c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
      return "The game's new bottle has no drive C for its kept saves.";
    if (!CopySavesTree(from, to, &reason, [this](const std::string& line) { Log(line); }, &unreadable)) {
      Log("restore kept saves failed app=" + std::to_string(app) + " " + reason);
      return "The saves kept from the previous install could not be brought back: " + reason;
    }
    GameMigrationStep(*record);
    // The restored saves are opened to FTP like the rest of an open bottle.
    if (c.installer->OpensBottle(*record)) SettleBottle(c, *record, "restore");
  }
  {
    const auto marker = bottle / (unreadable.empty() ? kRestoredMarker : kPartlyRestoredMarker);
    std::string skipped;
    for (const auto& path : unreadable) skipped += path + "\n";
    // In an open bottle the player reads it over FTP (#868), which runs as root with no permission bypass on /data.
    const mode_t mode = c.installer->OpensBottle(*record) ? 0666 : 0600;
    const int fd = open(marker.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode);
    const bool marked = fd >= 0 && fchmod(fd, mode) == 0 &&
                        (skipped.empty() || write(fd, skipped.data(), skipped.size()) == static_cast<ssize_t>(skipped.size())) &&
                        fsync(fd) == 0;
    if (fd >= 0) close(fd);
    if (!marked) return "The saves were brought back, but that could not be recorded.";
  }
  if (!unreadable.empty()) {
    Log("restore kept saves app=" + std::to_string(app) + " skipped=" + std::to_string(unreadable.size()) +
        " kept_removed=0");
    PublishKeptBottles(c);
    return {};
  }
  std::error_code error;
  RemoveTreeNoFollow(kept, error);
  Log("restore kept saves app=" + std::to_string(app) + " kept_removed=" + std::to_string(!error));
  PublishKeptBottles(c);
  return {};
}

std::string RuntimeHost::DeleteKept(Composition& c, std::uint32_t app) {
  // The kept bottle listed with this number; a Steam game's is named by its app ID.
  std::string install_id = ToInstallId(GameId::Steam(app));
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::optional<std::int64_t> expected;
    if (const auto found = kept_delete_expected_.find(app); found != kept_delete_expected_.end()) {
      expected = found->second;
      kept_delete_expected_.erase(found);
    }
    for (const auto& view : snapshot_.kept_bottles)
      if (view.runtime_number == app) {
        install_id = view.install_id;
        // Other data was kept under this number since the player chose it: it isn't what they asked to delete.
        if (expected && view.kept_at != *expected) return "This kept data changed after it was chosen. Choose it again to delete it.";
      }
  }
  const auto kept = HostPath(config_.package_paths.console_data_root + "/playden/games") / (install_id + kKeptSuffix);
  struct stat info{};
  if (lstat(kept.c_str(), &info) != 0) {
    if (errno == ENOENT) return {};  // already gone
    return std::string("The kept saves could not be checked: ") + std::strerror(errno);
  }
  if (!S_ISDIR(info.st_mode) || !ReadKeptMarker(kept, install_id)) return "This folder is not kept game data.";
  std::error_code error;
  RemoveTreeNoFollow(kept, error);  // links are removed, never followed
  if (!error) RemoveTreeNoFollow(SaveBackupRoot(install_id), error);
  if (error) return "The kept saves could not be deleted: " + error.message();
  // The bottle's recipe registry values went with it.
  c.storage.Remove(RecipeRegistryFile(install_id));
  c.registry_revisions.erase(install_id);
  return {};
}

void RuntimeHost::CopyTitleLogs(const Composition& c) {
  for (const auto& record : c.repository.Snapshot()) {
    if (Stopping()) return;
    const auto root = config_.host_namespace_prefix.empty()
        ? std::filesystem::path(record.data_root)
        : config_.host_namespace_prefix / std::filesystem::path(record.data_root).relative_path();
    const auto install = config_.host_namespace_prefix.empty()
        ? std::filesystem::path(record.install_path)
        : config_.host_namespace_prefix / std::filesystem::path(record.install_path).relative_path();
    const auto program = record.install_path.empty() || record.launch_path.empty()
        ? std::filesystem::path() : install / record.launch_path;
    const auto text = NewestSessionLog(root, program);
    if (!text) continue;
    // The log names its game, so it keeps that name once the title is gone or a later game reuses the title ID.
    // Read as the web page reads the title's name (logs_source.cpp), which tells a reused title by a changed name.
    const auto param = InstalledTitleParameters(record);
    std::string name = param ? web::TitleNameFromParam(*param) : std::string();
    if (name.empty()) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (const auto found = title_names_.find(record.runtime_number); found != title_names_.end())
        name = WithoutStoreSuffix(found->second);  // TitleNameFromParam takes one suffix off already
    }
    config_.title_log(record.title_id, web::TitleLogHeader(record.install_id, name) + *text);
  }
}

namespace {
// One extraction per runtime folder at a time, whichever host or thread asks.
std::shared_ptr<std::mutex> RuntimeRootLock(const std::string& root) {
  static std::mutex mutex;
  static std::map<std::string, std::weak_ptr<std::mutex>> locks;
  std::lock_guard<std::mutex> guard(mutex);
  auto lock = locks[root].lock();
  if (!lock) locks[root] = lock = std::make_shared<std::mutex>();
  return lock;
}

std::string Joined(const std::vector<std::string>& paths) {
  std::string out;
  for (const auto& path : paths) out += (out.empty() ? "" : ",") + path;
  return out.empty() ? "-" : out;
}
}  // namespace

std::filesystem::path RuntimeHost::PublisherAccountRoot() const {
  return config_.publisher_account_root.empty() ? config_.state_root : config_.publisher_account_root;
}

std::string RuntimeHost::GameName(const rt::RuntimeInstall& record) const {
  std::string name;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto found = title_names_.find(record.runtime_number); found != title_names_.end()) name = found->second;
  }
  if (name.empty()) name = InstalledTitleName(record).value_or(std::string{});
  name = WithoutStoreSuffix(std::move(name));
  return name.empty() ? "This game" : name;
}

std::string RuntimeHost::PublisherChoiceOf(Composition& c, const rt::RuntimeInstall& record, rt::Publisher publisher) {
  const std::string id = rt::PublisherChoiceSetting(publisher);
  if (id.empty()) return "auto";
  const auto* recipe = RecipeOf(c, record);
  if (!recipe) return "auto";
  auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const auto resolved = saved ? RecordPreset(c, &*saved) : std::nullopt;
  static const std::map<std::string, std::string> none;
  rt::EffectiveSettings settings;
  rt::SettingsError error;
  if (!rt::BuildEffectiveSettings(*recipe, resolved ? &*resolved : nullptr, saved ? saved->overrides : none,
                                  TitleKit(c, record), &settings, &error))
    return "auto";
  const auto row = settings.values.find(id);
  return row == settings.values.end() ? std::string("auto") : row->second.value;
}

std::string RuntimeHost::PublisherPackVersion(Composition& c, std::optional<rt::Publisher> publisher) {
  if (!publisher) return {};
  const auto loaded = c.publishers.find(*publisher);
  return loaded == c.publishers.end() ? std::string() : loaded->second.pack_version;
}

const RuntimeHost::InstallPublisher* RuntimeHost::PublisherOf(Composition& c, const rt::RuntimeInstall& record) {
  // A game whose folder moved since (its USB drive changed places, the 0.6 games move), whose program changed, whose
  // publisher row (Ubisoft Connect, EA app) changed, or whose deciding pack changed, is looked at again.
  if (const auto found = c.install_publishers.find(record.install_id);
      found != c.install_publishers.end() && found->second.install_path == record.install_path &&
      found->second.program == record.launch_path &&
      (!found->second.listed_by || found->second.pack == PublisherPackVersion(c, found->second.listed_by)) &&
      (found->second.choice.empty() ||
       (found->second.listed_by && found->second.choice == PublisherChoiceOf(c, record, *found->second.listed_by) &&
        found->second.store == record.store_publisher)))
    return found->second.game ? &*found->second.game : nullptr;
  std::optional<InstallPublisher> result;
  std::string choice, unserved_folder;
  std::vector<std::string> unserved_extra_folders;
  std::optional<rt::Publisher> listed_by;
  const auto root = HostPath(record.install_path);
  const auto number = std::to_string(record.runtime_number);
  // The game's own program and its arch, which a pack's default title takes.
  const auto program_arch = [&](std::string* program, std::string* architecture) -> std::optional<rt::StageArch> {
    *program = record.launch_path;
    if (program->empty())
      if (const auto* recipe = RecipeOf(c, record); recipe && !recipe->launch_entries.empty())
        *program = recipe->launch_entries.front().executable;
    std::replace(program->begin(), program->end(), '\\', '/');
    *architecture = program->empty() ? std::string() : rt::GameProgramArchitecture(root.string(), *program);
    if (*architecture == "pe32") return rt::StageArch::kX86;
    if (*architecture == "pe64") return rt::StageArch::kX64;
    return std::nullopt;
  };
  // An EA game, from any store: Game settings › EA app decides with the pack's list (rt::EAPublisherTitleFor). The
  // pack's listing and the row decide: a new pack or another choice decides again, and what an earlier serving placed
  // in its folders comes out when it no longer serves the game (StagePublisher). False when nothing could be decided
  // (no pack, for a game from another store): looked at again later.
  const auto decide_ea = [&](const rt::PublisherDetection& detected, bool steam) {
    const auto folder = (detected.title_directory.empty() ? root : root / detected.title_directory).string();
    std::vector<std::string> extra_folders;
    extra_folders.reserve(detected.extra_title_directories.size());
    for (const auto& rel : detected.extra_title_directories)
      extra_folders.push_back((rel.empty() ? root : root / rel).string());
    choice = PublisherChoiceOf(c, record, rt::Publisher::kEA);
    listed_by = rt::Publisher::kEA;
    unserved_folder = folder;
    unserved_extra_folders = extra_folders;
    std::string program, architecture;
    const auto arch = program_arch(&program, &architecture);
    // The program's folder: an unlisted game's stand-in goes beside the program Playden starts, which may not be the
    // one EA's installer data names (or none, when its folder holds several programs).
    const auto slash = program.rfind('/');
    const auto program_dir = slash == std::string::npos ? std::string() : program.substr(0, slash);
    // Whatever was served before, what Playden may have placed beside the program comes out when it no longer is.
    const auto program_folder = (program_dir.empty() ? root : root / program_dir).string();
    if (!program.empty() && program_folder != folder &&
        std::find(unserved_extra_folders.begin(), unserved_extra_folders.end(), program_folder) ==
            unserved_extra_folders.end())
      unserved_extra_folders.push_back(program_folder);
    const auto at = detected.title_directory.empty() ? std::string(".") : detected.title_directory;
    if (choice == "off") {
      Log("publisher app=" + number + " publisher=ea left as it is: ea_app=off evidence=" + detected.evidence);
      return true;
    }
    if (const auto failed = LoadPublisher(c, rt::Publisher::kEA); !failed.empty()) {
      if (!steam) {
        Log("publisher app=" + number + " publisher=ea left as it is: no pack (" + failed + ") evidence=" +
            detected.evidence);
        return false;
      }
      // A Steam game that starts through the EA app is EA's: Play says what the pack lacks. Decided again once the
      // pack is loaded, since its version no longer matches.
      result = InstallPublisher{rt::Publisher::kEA, folder, record.install_path, std::nullopt, false, {}, extra_folders};
      Log("publisher app=" + number + " publisher=ea folder=" + at + " no pack yet (" + failed + ") evidence=" +
          detected.evidence);
      return true;
    }
    rt::EAInstallerMetadata meta;
    std::string unread;
    if (!rt::LoadEAInstallerMetadata(root.string(), &meta, &unread)) meta = {};
    // EA's licence check can't pass without the EA app, and the stand-in reaches the game through it. A folder that
    // holds only an earlier serving's record doesn't count.
    bool activation = rt::HasEAActivation(root.string(), detected.title_directory) ||
                      (!program.empty() && rt::HasEAActivation(root.string(), program_dir));
    for (const auto& rel : detected.extra_title_directories)
      activation = activation || rt::HasEAActivation(root.string(), rel);
    std::string app;
    bool unlisted = false;
    const auto game = GameOf(record);
    auto title = rt::EAPublisherTitleFor(c.publishers.at(rt::Publisher::kEA).manifest, steam ? number : std::string(),
                                         meta.content_ids, meta.title, rt::PublisherChoiceFromSetting(choice), arch,
                                         activation, &app, &unlisted,
                                         game.store == Store::kEa ? game.value : std::string());
    const std::string why = "ea_app=" + choice + (activation ? " activation" : "");
    if (title) {
      auto served_folder = folder;
      if (unlisted && !program.empty() && program_folder != folder) {
        // Beside the program it starts; the folder EA's data named becomes one of the others.
        if (std::find(extra_folders.begin(), extra_folders.end(), folder) == extra_folders.end() &&
            rt::HasEAActivation(root.string(), detected.title_directory))
          extra_folders.push_back(folder);
        extra_folders.erase(std::remove(extra_folders.begin(), extra_folders.end(), program_folder), extra_folders.end());
        served_folder = program_folder;
      }
      const auto extra = extra_folders.size();
      const auto served_at = served_folder == folder ? at : (program_dir.empty() ? std::string(".") : program_dir);
      result = InstallPublisher{rt::Publisher::kEA, served_folder, record.install_path, std::move(title), unlisted, why,
                                std::move(extra_folders), app};
      // An unlisted game: the line a shared log needs to add it to the pack's list.
      Log("publisher app=" + number + " publisher=ea folder=" + served_at +
          (extra == 0 ? std::string() : " extra_folders=" + std::to_string(extra)) +
          (meta.content_ids.empty() ? std::string() : " content_ids=" + Joined(meta.content_ids)) +
          (app.empty() ? std::string() : " listed_as=" + app) +
          (unlisted ? " " + why + " unlisted program=" + program + " arch=" + architecture : std::string()) +
          " evidence=" + detected.evidence);
    } else if (choice != "on" && !activation) {
      Log("publisher app=" + number + " publisher=ea left as it is: " +
          (meta.content_ids.empty() ? std::string("the pack doesn't list it")
                                    : "the pack lists none of content_ids=" + Joined(meta.content_ids)) +
          " " + why + " evidence=" + detected.evidence);
    } else {
      const auto because =
          meta.content_ids.empty() ? "no content IDs (" + (unread.empty() ? std::string("none listed") : unread) + ")"
          : !c.publishers.at(rt::Publisher::kEA).manifest.default_title
              ? std::string("the pack has no default title")
              : "the program " + (program.empty() ? std::string("-") : program) + " is not a Windows program";
      Log("publisher app=" + number + " publisher=ea left as it is: " + why + " but " + because +
          (meta.content_ids.empty() ? std::string() : " content_ids=" + Joined(meta.content_ids)) +
          " evidence=" + detected.evidence);
    }
    return true;
  };
  // The pack lists its games by Steam app ID: a game from another store is left as it is, but for EA's.
  if (!record.install_path.empty() && GameOf(record).store == Store::kSteam) {
    std::vector<std::string> targets;
    if (const auto* recipe = RecipeOf(c, record))
      for (const auto& entry : recipe->launch_entries) targets.push_back(entry.executable);
    if (!record.launch_path.empty()) targets.push_back(record.launch_path);
    const auto detected = rt::DetectPublisher(root.string(), targets);
    const auto& app = number;
    const auto folder = (detected.title_directory.empty() ? root : root / detected.title_directory).string();
    std::vector<std::string> extra_folders;
    extra_folders.reserve(detected.extra_title_directories.size());
    for (const auto& rel : detected.extra_title_directories)
      extra_folders.push_back((rel.empty() ? root : root / rel).string());
    if (detected.found && !PublisherAvailable(detected.publisher)) {
      // A publisher this build has no pack for (Ubisoft before its pack is pinned) leaves its games as they were.
      Log("publisher app=" + app + " publisher=" + rt::PublisherSlug(detected.publisher) +
          " ignored: this Playden has no pack for it evidence=" + detected.evidence);
    } else if (detected.found && detected.publisher == rt::Publisher::kEA) {
      if (!decide_ea(detected, true)) {
        c.install_publishers.erase(record.install_id);
        return nullptr;
      }
    } else if (detected.found && rt::PublisherClaimsOnlyListedGames(detected.publisher)) {
      // Only a game its pack lists is the publisher's, unless the player says otherwise (Game settings › Ubisoft
      // Connect). Without the pack, nothing is decided yet: looked at again later (the player may upload it while
      // Playden runs).
      choice = PublisherChoiceOf(c, record, detected.publisher);
      listed_by = detected.publisher;
      const auto slug = std::string(rt::PublisherSlug(detected.publisher));
      const std::string row = rt::PublisherChoiceSetting(detected.publisher);
      unserved_folder = folder;
      unserved_extra_folders = extra_folders;
      if (choice == "off") {
        Log("publisher app=" + app + " publisher=" + slug + " left as it is: " + row + "=off evidence=" +
            detected.evidence);
      } else if (const auto failed = LoadPublisher(c, detected.publisher); !failed.empty()) {
        Log("publisher app=" + app + " publisher=" + slug + " left as it is: no pack (" + failed + ") evidence=" +
            detected.evidence);
        c.install_publishers.erase(record.install_id);  // nothing decided: no earlier decision counts either
        return nullptr;
      } else {
        const auto& manifest = c.publishers.at(detected.publisher).manifest;
        // A served game's own program decides the arch of the pack's default title.
        std::string program, architecture;
        const auto arch = program_arch(&program, &architecture);
        // Automatic serves a game the pack doesn't list too when its Steam page names the publisher's launcher.
        const bool store_names = choice == "auto" && record.store_publisher == slug;
        auto title = rt::PublisherTitleFor(manifest, app, rt::PublisherChoiceFromSetting(choice), arch, store_names);
        const std::string why = row + "=" + choice + (store_names ? " steam_names=" + slug : std::string());
        if (title) {
          const bool unlisted = !manifest.titles.count(app);
          result = InstallPublisher{detected.publisher, folder, record.install_path, std::move(title), unlisted, why,
                                    extra_folders};
          // An unlisted game served by the player's choice or Steam's page: the line a shared log needs to add it to
          // the pack's list.
          Log("publisher app=" + app + " publisher=" + slug + " folder=" +
              (detected.title_directory.empty() ? "." : detected.title_directory) +
              (unlisted ? " " + why + " unlisted program=" + program + " arch=" + architecture : std::string()) +
              " evidence=" + detected.evidence);
        } else if (choice == "on" || store_names) {
          Log("publisher app=" + app + " publisher=" + slug + " left as it is: " + why + " but " +
              (manifest.default_title ? "the program " + (program.empty() ? std::string("-") : program) +
                                            " is not a Windows program"
                                      : std::string("the pack has no default title")) +
              " evidence=" + detected.evidence);
        } else {
          Log("publisher app=" + app + " publisher=" + slug + " left as it is: the pack doesn't list it steam_names=" +
              (record.store_publisher.empty() ? std::string("unknown") : record.store_publisher) +
              " evidence=" + detected.evidence);
        }
      }
    } else if (detected.found) {
      result = InstallPublisher{detected.publisher, folder, record.install_path, std::nullopt, false, {}, extra_folders};
      Log("publisher app=" + app + " publisher=" + rt::PublisherSlug(detected.publisher) +
          " folder=" + (detected.title_directory.empty() ? "." : detected.title_directory) +
          (extra_folders.empty() ? std::string() : " extra_folders=" + std::to_string(extra_folders.size())) +
          " evidence=" + detected.evidence);
    }
    // The row a player could turn on: shown on the game's page for a game with the loader, or EA's.
    const bool ubisoft = detected.found && rt::PublisherClaimsOnlyListedGames(detected.publisher);
    const bool ea = detected.found && detected.publisher == rt::Publisher::kEA && PublisherAvailable(detected.publisher);
    const auto runtime_number = record.runtime_number;
    Publish([&](RuntimeSnapshot& s) {
      if (ubisoft) s.publisher_choice_games.insert(runtime_number);
      else s.publisher_choice_games.erase(runtime_number);
      if (ea) s.ea_choice_games.insert(runtime_number);
      else s.ea_choice_games.erase(runtime_number);
    });
  } else if (!record.install_path.empty() && rt::HasEAInstallerData(root.string())) {
    // A game from another store or a folder: the EA pack knows it by the content IDs in its installerdata.xml. Other
    // publishers list theirs by Steam app ID only, so their games (any without EA's installer data) are left as they
    // are, without a look through their folders.
    const auto detected = rt::DetectPublisher(root.string(), {record.launch_path});
    const bool ea = detected.found && detected.publisher == rt::Publisher::kEA && PublisherAvailable(detected.publisher);
    const auto runtime_number = record.runtime_number;
    Publish([&](RuntimeSnapshot& s) {
      if (ea) s.ea_choice_games.insert(runtime_number);
      else s.ea_choice_games.erase(runtime_number);
    });
    if (ea && !decide_ea(detected, false)) {
      c.install_publishers.erase(record.install_id);  // nothing decided: looked at again once the pack is there
      return nullptr;
    }
  }
  auto& slot = c.install_publishers[record.install_id];
  slot = CachedPublisher{std::move(result), record.install_path, record.launch_path, choice, unserved_folder, listed_by,
                         PublisherPackVersion(c, listed_by), record.store_publisher, std::move(unserved_extra_folders)};
  return slot.game ? &*slot.game : nullptr;
}

const rt::PublisherTitleSpec* RuntimeHost::PublisherTitle(Composition& c, const InstallPublisher& game,
                                                          std::uint32_t app_id) {
  if (game.title) return &*game.title;
  const auto loaded = c.publishers.find(game.publisher);
  if (loaded == c.publishers.end()) return nullptr;
  const auto title = loaded->second.manifest.titles.find(std::to_string(app_id));
  return title == loaded->second.manifest.titles.end() ? nullptr : &title->second;
}

bool RuntimeHost::PublisherAvailable(rt::Publisher publisher) const {
  return config_.publisher_release || rt::PinnedPublisherRelease(publisher) ||
         std::any_of(config_.earlier_publisher_packs.begin(), config_.earlier_publisher_packs.end(),
                     [&](const rt::PublisherPackPin& pin) { return pin.release.publisher == publisher; });
}

void RuntimeHost::OfferPublisherHints(Composition& c, rt::Publisher publisher) {
  const auto loaded = c.publishers.find(publisher);
  // Without the pack nobody knows yet: the hint waits for a check that finds it.
  if (loaded == c.publishers.end()) return;
  const auto& manifest = loaded->second.manifest;
  const auto lower = [](std::string text) {
    std::replace(text.begin(), text.end(), '\\', '/');
    while (text.rfind("./", 0) == 0) text.erase(0, 2);
    for (auto& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
  };
  std::map<std::uint32_t, std::string> offered;
  for (auto it = c.publisher_hints.begin(); it != c.publisher_hints.end();) {
    if (it->second.publisher != publisher) {
      ++it;
      continue;
    }
    const auto app = it->first;
    const auto wanted = lower(it->second.program);
    const auto covers = [&](const std::vector<std::string>& installers) {
      return std::any_of(installers.begin(), installers.end(),
                         [&](const std::string& installer) { return lower(installer) == wanted; });
    };
    // A game the pack lists gets its publisher's launcher from the pack, as InstallScriptsStep leaves those installers.
    if (manifest.titles.count(it->second.listed_as.empty() ? std::to_string(app) : it->second.listed_as) &&
        (covers(manifest.covered_installers) || (manifest.runtime && covers(manifest.runtime->installers)))) {
      Log("launcher hint app=" + std::to_string(app) + " program=" + it->second.program +
          " not offered: the publisher pack covers it");
    } else {
      Log("launcher hint app=" + std::to_string(app) + " program=" + it->second.program);
      offered[app] = it->second.program;
    }
    it = c.publisher_hints.erase(it);
  }
  if (!offered.empty())
    Publish([&](RuntimeSnapshot& s) {
      for (auto& [app, program] : offered) s.launcher_hints[app] = std::move(program);
    });
}

std::string RuntimeHost::LoadPublisher(Composition& c, rt::Publisher publisher) {
  // This build's archive as it is on disk: its size and time, or "" when it isn't there.
  const auto* pinned_release = rt::PinnedPublisherRelease(publisher);
  const auto pinned_stamp = [&] {
    struct stat info{};
    if (!pinned_release) return std::string();
    const auto pinned = HostPath(config_.publisher_root) / rt::kPublisherPackVersion / pinned_release->archive;
    if (lstat(pinned.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return std::string();
    return std::to_string(static_cast<std::uint64_t>(info.st_size)) + ":" +
           std::to_string(static_cast<std::int64_t>(info.st_mtime));
  };
  if (const auto loaded = c.publishers.find(publisher); loaded != c.publishers.end()) {
    // An earlier pack stays until this build's archive shows up or changes (an upload, the builds page's Install):
    // looked for with one stat, so a damaged one isn't hashed again on every use.
    if (config_.publisher_release || loaded->second.pack_version == rt::kPublisherPackVersion) return {};
    const auto stamp = pinned_stamp();
    if (stamp.empty() || stamp == loaded->second.pinned_stamp) return {};
    Log("publisher pack " + std::string(rt::PublisherSlug(publisher)) + " " + rt::kPublisherPackVersion +
        " changed: checking it again over earlier pack " + loaded->second.pack_version);
    c.publisher_pack.reset();
    c.publishers.erase(loaded);
  }
  const auto name = PublisherDisplayName(publisher);
  PublisherReleaseResult release;
  if (config_.publisher_release) {
    release = config_.publisher_release(publisher);
  } else {
    const auto root = HostPath(config_.publisher_root).string();
    // The check hashes every archive of the pack: once while it passes. A pack that is missing
    // costs nothing to look for again (the player may upload it while Playden runs).
    if (!pinned_release) {
      // This build has no pack for the publisher yet (nor did an earlier one).
      release.message = "This Playden can't start games from " + name + " yet.";
    } else if (!c.publisher_pack || !rt::PublisherSupported(*c.publisher_pack, publisher)) {
      auto status = rt::CheckPublisherPack(root);
      Log("publisher pack " + status.message);
      if (!rt::PublisherSupported(status, publisher) && config_.publisher_pack_download)
        release.message = "Games from " + name + " need the " + name +
                          " pack. Playden downloads it by itself; if the download stopped, try again in Settings › "
                          "Publishers.";
      else if (!status.present)
        release.message = "Games from " + name + " need the publisher pack. Install it from builds.playden.club.";
      else if (!rt::PublisherSupported(status, publisher))
        release.message = status.message;
      else
        c.publisher_pack = std::move(status);
    }
    if (release.message.empty()) {
      const auto cache = HostPath(config_.publisher_cache_root.empty() ? config_.publisher_work_root + "/cache"
                                                                       : config_.publisher_cache_root);
      std::string directory, reason;
      if (rt::PreparePublisherRelease(root, cache.string(), *pinned_release, &directory, &reason)) {
        release.ok = true;
        release.directory = directory;
      } else {
        Log("publisher release " + std::string(rt::PublisherSlug(publisher)) + " unavailable: " + reason);
        release.message = "The publisher pack could not be unpacked: " + reason;
      }
    }
    // Meanwhile the games start with an earlier pack still on the console. RefreshPublishers looks for this
    // build's again once its download is in place.
    if (!release.ok) {
      const auto cache = HostPath(config_.publisher_cache_root.empty() ? config_.publisher_work_root + "/cache"
                                                                       : config_.publisher_cache_root);
      std::string version, directory;
      if (rt::PrepareEarlierPublisherRelease(root, cache.string(), publisher, config_.earlier_publisher_packs, &version,
                                             &directory)) {
        Log("publisher pack " + std::string(rt::PublisherSlug(publisher)) + " using earlier pack " + version +
            " until " + rt::kPublisherPackVersion + " is ready");
        release = {true, directory, release.message, version};
      }
    }
  }
  if (!release.ok) {
    c.publisher_failures[publisher] = release.message.empty() ? name + " games can't be started yet." : release.message;
    return c.publisher_failures[publisher];
  }
  rt::PublisherStageManifest manifest;
  std::string reason;
  if (!rt::LoadPublisherStageManifest(release.directory, &manifest, &reason)) {
    Log("publisher manifest " + std::string(rt::PublisherSlug(publisher)) + " unavailable: " + reason);
    // An earlier pack this build can't read: why this build's pack isn't there.
    c.publisher_failures[publisher] = !release.version.empty() && !release.message.empty()
        ? release.message
        : "The publisher pack can't start games from " + name + ". Install a newer pack from builds.playden.club.";
    return c.publisher_failures[publisher];
  }
  Log("publisher " + std::string(rt::PublisherSlug(publisher)) + " ready titles=" + std::to_string(manifest.titles.size()) +
      " files=" + std::to_string(manifest.files.size()));
  c.publisher_failures.erase(publisher);
  c.publishers[publisher] = {release.directory, std::move(manifest),
                             release.version.empty() ? std::string(rt::kPublisherPackVersion) : release.version,
                             release.version.empty() || config_.publisher_release ? std::string() : pinned_stamp()};
  return {};
}

PublisherRuntimeResult RuntimeHost::EnsurePublisherRuntime(const rt::PublisherRuntimeSpec& spec,
                                                           const std::string& install_root, rt::Publisher publisher,
                                                           const rt::PublisherRuntimeHolder& holder) {
  PublisherRuntimeResult result;
  const bool present = std::any_of(spec.installers.begin(), spec.installers.end(), [&](const std::string& path) {
    struct stat info{};
    return rt::PublisherRuntimePathAllowed(path) &&
           lstat((std::filesystem::path(install_root) / path).c_str(), &info) == 0 && S_ISREG(info.st_mode);
  });
  if (!present && !spec.steam_depot) {
    result.reason = "The game's " + spec.label + " installer is missing. Verify the game's files.";
    return result;
  }
  const auto root = (HostPath(config_.publisher_work_root) / "runtime" / rt::PublisherSlug(publisher)).string();
  const auto lock = RuntimeRootLock(root);
  std::lock_guard<std::mutex> held(*lock);
  rt::PublisherRuntimeDepotFetch fetch_pinned;
  if (spec.steam_depot && config_.pinned_depot_file) {
    // Like the MFC download (SharedRedistFile): only for work the player started, with the account the worker read
    // before its hold, not tried again within redist_retry_wait of a failure, and shown on the game's page.
    fetch_pinned = [&](const rt::PublisherRuntimeDepotPin& pin, std::string* why) -> std::optional<std::string> {
      char* end = nullptr;
      const unsigned long app_id = std::strtoul(holder.game.c_str(), &end, 10);
      if (holder.game.empty() || !end || *end != '\0' || app_id == 0 || app_id > UINT32_MAX) {
        *why = "no Steam app id";
        return std::nullopt;
      }
      const auto key = "steam-pinned-" + std::to_string(pin.depot_id) + "-" + std::to_string(pin.manifest_id);
      const auto began = std::chrono::steady_clock::now();
      if (const auto failed = redist_download_failed_.find(key);
          failed != redist_download_failed_.end() && began - failed->second < config_.redist_retry_wait) {
        *why = "download failed " +
               std::to_string(std::chrono::duration_cast<std::chrono::seconds>(began - failed->second).count()) +
               " s ago";
        return std::nullopt;
      }
      const bool downloads = redist_work_.downloads && !cancel_downloads_;
      const rt::OnlineSession* session = downloads && batch_online_session_ ? &*batch_online_session_ : nullptr;
      // Without a session only a kept copy answers.
      if (downloads) {
        Publish([&](RuntimeSnapshot& s) { s.work_step = "Downloading " + spec.label; });
      }
      const auto got = config_.pinned_depot_file(
          static_cast<std::uint32_t>(app_id), pin.depot_id, pin.manifest_id, pin.file, session, cancel_downloads_,
          [this](std::uint64_t done, std::uint64_t total) { ReportWork(done, total); });
      if (downloads) {
        ClearWork();
        Publish([&](RuntimeSnapshot& s) { s.work_step = "Preparing " + spec.label; });
      }
      if (got.status == RuntimeHostConfig::SharedDepot::Status::kReady && !got.file.empty()) {
        redist_download_failed_.erase(key);
        return got.file;
      }
      if (!downloads)
        *why = "waits for Play";
      else if (!session)
        *why = batch_online_session_loaded_ ? "not signed in to Steam" : "the session was not read for this work";
      else
        *why = got.detail.empty() ? "pinned depot download failed" : got.detail;
      if (session) redist_download_failed_[key] = std::chrono::steady_clock::now();
      return std::nullopt;
    };
  }
  const auto made = rt::EnsurePublisherRuntime(
      spec, install_root, root, [this](std::uint64_t done, std::uint64_t total) { ReportWork(done, total); },
      [this] { return Stopping(); }, holder, fetch_pinned);
  Log("publisher runtime " + std::string(rt::PublisherSlug(publisher)) + " app=" + holder.game + " version=" +
      (made.version.empty() ? "-" : made.version) + " extracted=" + std::to_string(made.extracted) +
      " ok=" + std::to_string(made.ok) + (made.ok ? std::string() : " reason=" + made.reason) +
      (made.from_pinned_depot ? " source=pinned-depot" : std::string()) +
      (!made.pin_fallback_reason.empty() ? " pin_fallback=" + made.pin_fallback_reason : std::string()) +
      (made.kept ? " kept: the installer holds " + (made.installer_version.empty() ? "an unreadable version" : made.installer_version)
                 : std::string()));
  // The pinned installer is extracted: its version folder answers from now on, so the download isn't kept.
  if (made.ok && made.from_pinned_depot && config_.drop_pinned_depot) {
    std::string why;
    if (!config_.drop_pinned_depot(spec.steam_depot->depot_id, spec.steam_depot->manifest_id, &why))
      Log("publisher runtime " + std::string(rt::PublisherSlug(publisher)) + " pinned depot copy kept: " + why);
  }
  result.ok = made.ok;
  result.version_dir = made.version_dir;
  // The extractor's own sentences stand alone; its short reasons get the runtime's name.
  if (!made.ok)
    result.reason = Stopping() ? "Preparation was interrupted."
                    : !made.reason.empty() && std::isupper(static_cast<unsigned char>(made.reason[0]))
                        ? made.reason
                        : spec.label + " could not be prepared: " + made.reason + ".";
  return result;
}

std::string RuntimeHost::PublisherVendorDirectory(rt::Publisher publisher) const {
  return (HostPath(config_.publisher_work_root) / "vendor" / rt::PublisherSlug(publisher)).string();
}

std::string RuntimeHost::StagePublisher(Composition& c, const rt::RuntimeInstall& record) {
  const auto* game = PublisherOf(c, record);
  if (!game) {
    // Not served now, for certain (the pack doesn't list it, or the player turned Ubisoft Connect off): what an earlier
    // serving placed comes out, from the record in the game's folder. Without the pack nothing is decided, so a game's
    // files stay.
    const auto cached = c.install_publishers.find(record.install_id);
    if (cached == c.install_publishers.end() || !cached->second.listed_by || cached->second.folder.empty())
      return {};
    // Every folder the serving placed files in (an EA collection's other programs too).
    rt::PublisherStageResult restored;
    restored.ok = true;
    bool any = false;
    std::vector<std::string> folders{cached->second.folder};
    folders.insert(folders.end(), cached->second.extra_folders.begin(), cached->second.extra_folders.end());
    for (const auto& folder : folders) {
      struct stat info{};
      if (::lstat((std::filesystem::path(folder) / rt::kPublisherStageRecordName).c_str(), &info) != 0) continue;
      any = true;
      const auto one = rt::RestorePublisherRecord(folder);
      restored.changed.insert(restored.changed.end(), one.changed.begin(), one.changed.end());
      if (!one.ok && restored.ok) restored.ok = false, restored.message = one.message;
    }
    if (!any) return {};
    Log("publisher unstage app=" + std::to_string(record.runtime_number) +
        (cached->second.choice.empty()
             ? " publisher=" + std::string(rt::PublisherSlug(*cached->second.listed_by)) + " not listed"
             : " " + std::string(rt::PublisherChoiceSetting(*cached->second.listed_by)) + "=" + cached->second.choice) +
        " changed=" + Joined(restored.changed) + (restored.ok ? std::string() : " failed=" + restored.message));
    return restored.ok ? std::string()
                       : "Playden's " + PublisherDisplayName(*cached->second.listed_by) +
                             " files could not be taken out of the game's folder: " + restored.message + ".";
  }
  const auto app = std::to_string(record.runtime_number);
  const auto slug = std::string(rt::PublisherSlug(game->publisher));
  if (auto failed = LoadPublisher(c, game->publisher); !failed.empty()) {
    PublishPublishers(c);
    Log("publisher stage app=" + app + " publisher=" + slug + " failed=" + failed);
    return failed;
  }
  PublishPublishers(c);
  const auto& loaded = c.publishers.at(game->publisher);
  // A game the pack doesn't list is left as it is; Play says it isn't supported yet.
  const auto* title = PublisherTitle(c, *game, record.runtime_number);
  if (!title) {
    Log("publisher stage app=" + app + " publisher=" + slug + " skipped: not in the pack");
    return {};
  }
  const auto served = *title;  // a copy: the pack may be loaded again below
  std::string vendor_dir;
  if (const auto& vendor = loaded.manifest.vendor) {
    // The publisher's own files (Ubisoft Connect's SDK DLLs), from its installer once per console.
    vendor_dir = PublisherVendorDirectory(game->publisher);
    // Only the files this title stages: a 32-bit game doesn't wait for the 64-bit DLLs a newer pack added.
    auto needed = *vendor;
    for (auto it = needed.files.begin(); it != needed.files.end();)
      it = std::any_of(loaded.manifest.files.begin(), loaded.manifest.files.end(),
                       [&](const rt::PublisherStageFile& file) {
                         return file.vendor == it->first && (!file.arch || *file.arch == served.arch);
                       })
               ? std::next(it)
               : needed.files.erase(it);
    const auto lock = RuntimeRootLock(vendor_dir);
    std::lock_guard<std::mutex> held(*lock);
    const bool ready = rt::PublisherVendorReady(needed, vendor_dir);
    // A download that failed a moment ago (Ubisoft replaced its installer, the network is down) isn't tried again yet.
    const auto failed = vendor_download_failed_.find(game->publisher);
    if (!ready && failed != vendor_download_failed_.end() &&
        std::chrono::steady_clock::now() - failed->second.first < config_.redist_retry_wait) {
      Log("publisher vendor app=" + app + " publisher=" + slug + " waits: failed a moment ago");
      return vendor->label + "'s files could not be downloaded (" + failed->second.second +
             "). Check the network connection and try again in a minute.";
    }
    // Downloaded only for work the player started (Play, Prepare, maintenance), never by a republish at start-up or
    // in the background: the publisher's files are left as they are until Play (which stages them), nothing is
    // refused, and nothing counts as a failed download. Like the MFC download.
    if (!ready && !redist_work_.downloads) {
      Log("publisher vendor app=" + app + " publisher=" + slug + " waits for Play: start-up and background work don't download");
      return {};
    }
    const auto words = "Downloading " + vendor->label + "'s files";
    if (!ready) Publish([&](RuntimeSnapshot& s) { s.work_app = record.runtime_number; s.work_step = words; });
    rt::PublisherVendorFetch fetch;
    if (config_.fetch_size && config_.fetch_range) {
      fetch.size = [this](const std::string& url, std::string* error) -> std::optional<std::uint64_t> {
        if (cancel_downloads_) {
          *error = "Playden is closing";
          return std::nullopt;
        }
        return config_.fetch_size(url, cancel_downloads_, error);
      };
      fetch.range = [this](const std::string& url, std::uint64_t offset, std::uint64_t length,
                           std::string* error) -> std::optional<std::string> {
        if (cancel_downloads_) {
          *error = "Playden is closing";
          return std::nullopt;
        }
        return config_.fetch_range(url, offset, length, cancel_downloads_, error);
      };
    }
    const auto made = rt::EnsurePublisherVendor(
        needed, HostPath(config_.publisher_work_root).string(), vendor_dir, fetch, [this](std::uint64_t done, std::uint64_t total) { ReportWork(done, total); },
        [this] { return Stopping(); });
    if (!ready) {
      ClearWork();
      Publish([](RuntimeSnapshot& s) { s.work_app.reset(); s.work_step.clear(); });
    }
    if (made.ok) vendor_download_failed_.erase(game->publisher);
    else if (!Stopping()) vendor_download_failed_[game->publisher] = {std::chrono::steady_clock::now(), made.reason};
    Log("publisher vendor app=" + app + " publisher=" + slug + " ok=" + std::to_string(made.ok) +
        " downloaded=" + std::to_string(made.downloaded) + " taken=" + Joined(made.taken) +
        (made.ok ? std::string() : " reason=" + made.reason));
    if (!made.ok)
      return Stopping() ? "Preparation was interrupted."
                        : vendor->label + "'s files could not be downloaded (" + made.reason +
                              "). Check the network connection and try again.";
  }
  std::string runtime_path;
  if (const auto& runtime = loaded.manifest.runtime) {
    // A step of its own on the game page, with the extraction's progress.
    const auto words = "Preparing " + runtime->label;
    Publish([&](RuntimeSnapshot& s) { s.work_app = record.runtime_number; s.work_step = words; });
    const auto install_root = HostPath(record.install_path).string();
    // The game keeps the version it already uses while the pack stays the same.
    const rt::PublisherRuntimeHolder holder{app, loaded.pack_version};
    const auto made = config_.ensure_publisher_runtime
        ? config_.ensure_publisher_runtime(*runtime, install_root, game->publisher, holder)
        : EnsurePublisherRuntime(*runtime, install_root, game->publisher, holder);
    ClearWork();
    Publish([](RuntimeSnapshot& s) { s.work_app.reset(); s.work_step.clear(); });
    if (!made.ok) {
      Log("publisher runtime app=" + app + " publisher=" + slug + " failed=" + made.reason);
      return made.reason.empty() ? runtime->label + " is not ready yet." : made.reason;
    }
    // The game sees console paths: the host test namespace is left out.
    auto console = std::filesystem::path(made.version_dir);
    if (!config_.host_namespace_prefix.empty()) {
      const auto relative = console.lexically_relative(config_.host_namespace_prefix);
      if (!relative.empty() && *relative.begin() != "..") console = "/" / relative;
    }
    const auto windows = rt::ProsperoWindowsPath(console.string());
    if (!windows) return runtime->label + " can't be reached from the game.";
    runtime_path = *windows;
  }
  // An EA game Playden installed tells the pack the language it was installed in (#1502).
  std::string locale;
  if (game->publisher == rt::Publisher::kEA && GameOf(record).store == Store::kEa)
    if (const auto installed =
            installs::ReadInstallRecord((HostPath(record.install_path) / installs::kInstallRecordName).string()))
      locale = EaInstallLocale(*installed);
  std::vector<std::string> all_changed;
  for (const auto& folder : game->AllTitleFolders()) {
    const auto staged =
        rt::ApplyPublisherStage(loaded.manifest, loaded.directory, folder, game->ListedAs(record.runtime_number), served,
                                runtime_path, vendor_dir, locale);
    all_changed.insert(all_changed.end(), staged.changed.begin(), staged.changed.end());
    if (!staged.ok) {
      Log("publisher stage app=" + app + " publisher=" + slug + (game->unlisted ? " " + game->why + " unlisted" : "") +
          " changed=" + Joined(all_changed) + " failed=" + staged.message);
      return "The " + PublisherDisplayName(game->publisher) + " files could not be placed in the game's folder: " +
             staged.message + ".";
    }
  }
  Log("publisher stage app=" + app + " publisher=" + slug + (game->unlisted ? " " + game->why + " unlisted" : "") +
      (locale.empty() ? std::string() : " locale=" + locale) + " changed=" + Joined(all_changed));
  return {};
}

std::string RuntimeHost::PublisherProgram(Composition& c, std::uint32_t app_id, rt::Publisher publisher,
                                          std::string* arguments, const std::string& install_root) {
  if (arguments) arguments->clear();
  const auto failed = LoadPublisher(c, publisher);
  PublishPublishers(c);
  if (failed.empty()) {
    const auto& titles = c.publishers.at(publisher).manifest.titles;
    if (const auto title = titles.find(std::to_string(app_id)); title != titles.end() && !title->second.program.empty()) {
      if (arguments) *arguments = title->second.program_args;
      return title->second.program;
    }
  }
  if (publisher == rt::Publisher::kEA && !install_root.empty()) {
    rt::EAInstallerMetadata meta;
    std::string exe;
    if (rt::LoadEAInstallerMetadata(install_root, &meta) && rt::ResolveEAExecutable(meta, install_root, &exe))
      return exe;
  }
  return {};
}

void RuntimeHost::PublisherHelperTarget(Composition& c, const rt::RuntimeInstall& record, rt::ProfileTarget* target) {
  target->steam_ceg = !rt::FindSteamCegExecutables(HostPath(record.install_path).string()).empty();
  target->denuvo = record.store_drm == "denuvo";
  const auto* game = PublisherOf(c, record);
  if (!game || !LoadPublisher(c, game->publisher).empty()) return;
  // A game the player turned Ubisoft Connect on for starts its own program: the default title's program_args
  // (-upc_session_id) go after its arguments. A listed game's program carries them itself (PublisherProgram).
  if (game->unlisted && game->title) target->publisher_arguments = game->title->program_args;
  if (const auto* title = PublisherTitle(c, *game, record.runtime_number))
    target->publisher_dll_overrides = rt::PublisherDllOverridesFor(c.publishers.at(game->publisher).manifest, *title);
  const auto& helper = c.publishers.at(game->publisher).manifest.helper;
  if (!helper) return;
  // The pack's path is relative to the title folder, the profile's to the install root.
  auto folder = std::filesystem::path(game->title_folder).lexically_relative(HostPath(record.install_path)).generic_string();
  if (folder.empty() || folder == ".") folder.clear();
  else if (folder.rfind("..", 0) == 0) return;
  target->helper_program = folder.empty() ? helper->program : folder + "/" + helper->program;
  target->helper_ready = helper->ready;
  target->helper_wait = helper->wait;
  target->helper_identity = helper->identity;
  Log("publisher helper app=" + std::to_string(record.runtime_number) + " program=" + target->helper_program);
}

rt::GameRecipe* RuntimeHost::SettingsOnlyProgramSource(Composition& c, const rt::RuntimeInstall& record,
                                                       bool* names_program) {
  if (names_program) *names_program = false;
  if (!rt::IsInstalledCommunityRecipeId(record.recipe_id)) return nullptr;
  // Only while Game settings still want it: a switch to another recipe is decided by the publication.
  const auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  if (!saved || rt::InstalledRecipeId(saved->community_recipe.id) != record.recipe_id ||
      !rt::RevisionHasTag(saved->community_recipe.revision, record.recipe_version))
    return nullptr;
  const auto* community = CommunityOf(c, record);
  if (!community || !rt::IsSettingsOnlyRecipe(*community)) return nullptr;
  // As BoundCommunityRecipe fills it: from the shipped recipe when there is one, which names its own programs.
  if (ShippedRecipeFor(c, GameOf(record), record.runtime_number)) return nullptr;
  if (names_program) {
    // A program row of the file's own that binding kept: one this copy lacks gives way to Playden's program.
    const auto load = LoadCommunityRecipe(c, record.recipe_version);
    const auto named = [](const rt::GameRecipe& recipe, const char* id) {
      const auto row = recipe.defaults.find(id);
      return row != recipe.defaults.end() && !row->second.empty();
    };
    if (load.recipe)
      for (const char* id : {"launch_option", "program"})
        if (named(load.recipe->recipe, id) && named(community->recipe, id)) *names_program = true;
  }
  for (auto& candidate : c.recipes)
    if (rt::RecipeGame(candidate) == GameOf(record) && candidate.app_id == record.runtime_number &&
        rt::IsGeneratedRecipeId(candidate.id))
      return &candidate;
  return nullptr;
}

std::string RuntimeHost::AdoptPublisherProgram(Composition& c, const rt::RuntimeInstall& record) {
  // The generated recipe takes the program: the title's own, or the one a settings-only community recipe takes its
  // programs from (#1471 follow-up). A shipped or full community recipe names its own programs.
  rt::GameRecipe* recipe = nullptr;
  bool recipe_names_program = false;
  if (rt::IsGeneratedRecipeId(record.recipe_id)) {
    for (auto& candidate : c.recipes)
      if (rt::RecipeMatchesInstall(candidate, record)) recipe = &candidate;
  } else {
    recipe = SettingsOnlyProgramSource(c, record, &recipe_names_program);
  }
  if (!recipe) return {};  // publication reports a missing recipe
  const auto* game = PublisherOf(c, record);
  if (!game) return {};
  std::string arguments;
  // A game the pack found by its content IDs is listed under another key than its own number.
  const auto listed = static_cast<std::uint32_t>(std::stoul(game->ListedAs(record.runtime_number)));
  const auto root = HostPath(record.install_path).string();
  auto program = PublisherProgram(c, listed, game->publisher, &arguments, root);
  // The pack names the program where Steam's copy has it. A copy from another store may lay its files out otherwise:
  // then the program its own installerdata.xml names.
  // (Its path as the pack spells it: a title opens the program by that path, letter case included.)
  struct stat named{};
  if (!game->app.empty() && !program.empty() &&
      (rt::GameProgramArchitecture(root, program).empty() || ::lstat((root + "/" + program).c_str(), &named) != 0)) {
    rt::EAInstallerMetadata meta;
    std::string exe;
    if (rt::LoadEAInstallerMetadata(root, &meta) && rt::ResolveEAExecutable(meta, root, &exe)) {
      Log("publisher program app=" + std::to_string(record.runtime_number) + " program=" + program +
          " not in this copy: installerdata.xml names " + exe);
      program = std::move(exe);
    }
  }
  if (program.empty()) return {};
  const auto lower = [](std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    return path;
  };
  for (const auto& entry : recipe->launch_entries)
    if (entry.id == rt::kPublisherEntryId && lower(entry.executable) == lower(program) && entry.arguments == arguments)
      return {};
  // A program the player chose wins, as does one the settings-only recipe names; the publisher's is only the default.
  const auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
  const bool chosen = recipe_names_program ||
                      (saved && (saved->overrides.count("launch_option") || saved->overrides.count("program")));
  const auto name = PublisherDisplayName(game->publisher);
  const auto architecture = rt::GameProgramArchitecture(HostPath(record.install_path).string(), program);
  if (architecture.empty()) {
    Log("publisher program app=" + std::to_string(record.runtime_number) + " program=" + program + " missing");
    return chosen ? std::string()
                  : "The " + name + " game program " + program + " is missing or not a Windows program; verify the download.";
  }
  // A program of the other architecture (GTA IV's 32-bit game after Steam's 64-bit stub, #1471) becomes the recipe's,
  // as a program the player picks does: every title runs wine-wow64, so the title needs no new preparation. A recipe
  // the player's own program starts keeps its architecture.
  if (architecture != recipe->architecture) {
    Log("publisher program app=" + std::to_string(record.runtime_number) + " program=" + program + " architecture=" +
        architecture + " recipe=" + recipe->architecture + (chosen ? " (kept for the player's program)" : ""));
    if (chosen) return {};
  }
  auto amended = *recipe;
  auto& entries = amended.launch_entries;
  // A recipe has one architecture: Steam's entries of the other one go, as they do from a recipe prepared with the
  // program (the stub stays a choice of Program).
  const bool other = architecture != recipe->architecture;
  amended.architecture = architecture;
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](const rt::LaunchEntry& entry) {
                                 if (entry.id == rt::kPublisherEntryId) return true;
                                 if (!other) return false;
                                 const auto path = steam::RelativeGamePath(entry.executable);
                                 return !path || rt::GameProgramArchitecture(HostPath(record.install_path).string(),
                                                                             *path) != architecture;
                               }),
                entries.end());
  const auto slash = program.rfind('/');
  rt::LaunchEntry entry{rt::kPublisherEntryId, slash == std::string::npos ? program : program.substr(slash + 1), program,
                        "", arguments};
  // Before Steam's entries, after a program the player chose: the default launch entry.
  entries.insert(std::find_if(entries.begin(), entries.end(),
                              [](const rt::LaunchEntry& listed) { return listed.id != rt::kProgramEntryId; }),
                 std::move(entry));
  rt::GameRecipe checked;
  std::string why;
  if (!rt::ParseGameRecipe(rt::SerializeGameRecipe(amended), &checked, &why))
    return "Playden could not add the " + name + " game program to this game's setup: " + why;
  const auto text = rt::SerializeGameRecipe(checked);
  const auto written = c.storage.WriteAtomicPrivate(GeneratedRecipeFile(checked.id), Bytes(text.begin(), text.end()));
  if (!written.ok()) {
    Log("generated recipe write failed app=" + std::to_string(record.runtime_number) + " message=" + written.message());
    return "Playden could not save how to start this game.";
  }
  *recipe = std::move(checked);
  PublishRecipes(c);
  Log("publisher program app=" + std::to_string(record.runtime_number) + " program=" + program + " added to recipe=" +
      recipe->id + (recipe->id != record.recipe_id ? " for recipe=" + record.recipe_id : std::string()) +
      (chosen ? " (the player's program stays)" : ""));
  return {};
}

std::string RuntimeHost::PlacePublisherCredential(Composition& c, const rt::RuntimeInstall& record, std::string* code,
                                                  bool* placed, std::string* failure, UntestedCheck untested) {
  *placed = false;
  const auto* game = PublisherOf(c, record);
  if (!game) return {};
  if (auto failed = LoadPublisher(c, game->publisher); !failed.empty()) {
    if (failure) *failure = failed;
    return failed;
  }
  const auto& loaded = c.publishers.at(game->publisher);
  const auto app = std::to_string(record.runtime_number);
  const auto* served = PublisherTitle(c, *game, record.runtime_number);
  if (!served) {
    *code = kPlayRefusalPublisherUnsupported;
    return "This game isn't supported yet.";
  }
  if (game->unlisted) Log("publisher play app=" + app + " publisher=" + rt::PublisherSlug(game->publisher) + " " +
                          game->why + " unlisted: report it if it works, so the pack can list it");
  // A game the pack doesn't list is served through its default title, which every such game shares: the game page
  // already says it is untested, and a notice for the pack's stand-in would say nothing about the game itself.
  const auto title_untested = served->untested && !game->unlisted;
  const auto name = PublisherDisplayName(game->publisher);
  const auto root = PublisherAccountRoot().string();
  // Nobody has played this one through the pack yet: Play tells the player once, before anything is placed.
  if (title_untested && untested != UntestedCheck::kSkip) {
    if (untested == UntestedCheck::kSeen) {
      untested_seen_this_run_.insert(record.runtime_number);
      std::string reason;
      if (rt::NotePublisherUntestedNoticeSeen(root, game->publisher, record.runtime_number, &reason))
        Log("publisher untested app=" + app + " notice seen");
      else
        Log("publisher untested app=" + app + " notice seen, not remembered: " + reason);
    } else if (!untested_seen_this_run_.count(record.runtime_number) &&
               !rt::PublisherUntestedNoticeSeen(root, game->publisher, record.runtime_number)) {
      *code = kPlayRefusalPublisherUntested;
      Log("publisher untested app=" + app + " asks the player first");
      return "This game hasn't been tested with Playden yet.";
    }
  }
  // A publisher without sign-in (Ubisoft Connect offline): nothing to place.
  if (!loaded.manifest.needs_account()) return {};
  // The game gets a credential only minutes old when the pack can renew it (an expired one is refused below).
  RenewPublisher(c, game->publisher, true);
  const auto account = rt::LoadPublisherAccount(root, game->publisher);
  if (account.state != rt::PublisherAccountState::kSignedIn) {
    *code = kPlayRefusalPublisherSignIn;
    // A credential an earlier Play left is of no use any more.
    RemovePublisherCredentialFor(c, record);
    PublishPublishers(c);
    return GameName(record) + " needs a " + name + " account.";
  }
  std::string value, reason;
  if (!rt::PublisherStageValue(root, game->publisher, loaded.manifest.account, &value, &reason)) {
    playden::steam::ZeroizeSecret(value);
    *code = kPlayRefusalPublisherSignIn;
    if (failure) *failure = reason;
    return reason;
  }
  std::vector<std::string> written_folders;
  for (const auto& folder : game->AllTitleFolders()) {
    std::string copy = value;
    const bool wrote = rt::WritePublisherCredential(loaded.manifest, folder, copy, &reason);
    playden::steam::ZeroizeSecret(copy);
    if (!wrote) {
      playden::steam::ZeroizeSecret(value);
      for (const auto& prev : written_folders) {
        std::string ignored;
        rt::RemovePublisherCredential(loaded.manifest, prev, &ignored);
      }
      Log("publisher credential app=" + app + " failed=" + reason);
      if (failure) *failure = reason;
      return "The " + name + " sign-in could not be placed in the game's folder: " + reason + ".";
    }
    written_folders.push_back(folder);
  }
  playden::steam::ZeroizeSecret(value);
  *placed = true;
  Log("publisher credential app=" + app + " placed");
  return {};
}

void RuntimeHost::PlacePublisherCredentialForHome(Composition& c, const rt::RuntimeInstall& record) {
  if (!PublisherOf(c, record)) return;
  std::string code;
  bool placed = false;
  const auto refusal = PlacePublisherCredential(c, record, &code, &placed);
  if (!placed)
    Log("publisher credential app=" + std::to_string(record.runtime_number) + " not placed for a start from Home: " +
        (refusal.empty() ? std::string("no publisher files to place") : refusal));
}

void RuntimeHost::RemovePublisherCredentialFor(Composition& c, const rt::RuntimeInstall& record) {
  const auto* game = PublisherOf(c, record);
  const auto loaded = game ? c.publishers.find(game->publisher) : c.publishers.end();
  if (loaded == c.publishers.end()) return;
  bool removed = true;
  std::string reason;
  for (const auto& folder : game->AllTitleFolders()) {
    std::string folder_reason;
    if (!rt::RemovePublisherCredential(loaded->second.manifest, folder, &folder_reason)) {
      removed = false;
      if (reason.empty()) reason = folder_reason;
    }
  }
  Log("publisher credential app=" + std::to_string(record.runtime_number) + (removed ? " removed" : " not removed: " + reason));
}

void RuntimeHost::RemovePublisherCredentialsOf(Composition& c, rt::Publisher publisher) {
  for (const auto& record : c.repository.Snapshot()) {
    const auto* game = PublisherOf(c, record);
    if (game && game->publisher == publisher) {
      RemovePublisherCredentialFor(c, record);
      continue;
    }
    // A game no longer served (its row turned off, or its pack stopped listing it) whose files haven't come out yet
    // may still hold the credential an earlier serving placed for a start from Home.
    const auto cached = c.install_publishers.find(record.install_id);
    const auto loaded = c.publishers.find(publisher);
    if (game || cached == c.install_publishers.end() || cached->second.listed_by != publisher ||
        cached->second.folder.empty() || loaded == c.publishers.end() || !loaded->second.manifest.needs_account())
      continue;
    std::vector<std::string> folders{cached->second.folder};
    folders.insert(folders.end(), cached->second.extra_folders.begin(), cached->second.extra_folders.end());
    for (const auto& folder : folders) {
      struct stat info {};
      if (::lstat((std::filesystem::path(folder) / loaded->second.manifest.credential_file).c_str(), &info) != 0) continue;
      std::string reason;
      const bool removed = rt::RemovePublisherCredential(loaded->second.manifest, folder, &reason);
      Log("publisher credential app=" + std::to_string(record.runtime_number) + " not served" +
          (removed ? " removed" : " not removed: " + reason));
    }
  }
}

void RuntimeHost::RenewPublisher(Composition& c, rt::Publisher publisher, bool before_launch) {
  if (!config_.publisher_refresh || !LoadPublisher(c, publisher).empty()) return;
  const auto& manifest = c.publishers.at(publisher).manifest;
  if (!manifest.refresh) return;
  const auto& recipe = *manifest.refresh;
  const std::uint64_t max_age =
      before_launch ? static_cast<std::uint64_t>(recipe.before_launch_minutes) * 60 : std::uint64_t(recipe.every_hours) * 3600;
  if (before_launch && max_age == 0) return;
  const auto account = rt::LoadPublisherAccount(PublisherAccountRoot().string(), publisher);
  if (account.state != rt::PublisherAccountState::kSignedIn) return;
  const auto now = static_cast<std::uint64_t>(std::max<std::int64_t>(0, config_.unix_time()));
  // A clock set back makes the last renewal look new: renewing then is harmless.
  if (now >= account.renewed_at && now - account.renewed_at < max_age) return;
  RenewPublisherNow(c, publisher, before_launch ? "launch" : "schedule");
}

std::optional<rt::PublisherRefreshResult> RuntimeHost::RenewPublisherNow(Composition& c, rt::Publisher publisher,
                                                                         const char* why) {
  if (!config_.publisher_refresh || !LoadPublisher(c, publisher).empty()) return std::nullopt;
  const auto& manifest = c.publishers.at(publisher).manifest;
  if (!manifest.refresh) return std::nullopt;
  const auto root = PublisherAccountRoot().string();
  const auto account = rt::LoadPublisherAccount(root, publisher);
  if (account.state != rt::PublisherAccountState::kSignedIn) return std::nullopt;
  const auto now = static_cast<std::uint64_t>(std::max<std::int64_t>(0, config_.unix_time()));
  const auto outcome =
      rt::RefreshPublisherAccount(root, publisher, manifest.account, *manifest.refresh, config_.publisher_refresh, now);
  const auto slug = std::string(rt::PublisherSlug(publisher));
  // Only the result and status are logged: the request and answer hold the sign-in's secrets.
  Log("publisher refresh publisher=" + slug + " before=" + why +
      " age_s=" + std::to_string(now >= account.renewed_at ? now - account.renewed_at : 0) +
      " result=" + rt::PublisherRefreshResultName(outcome.result) +
      (outcome.status ? " status=" + std::to_string(outcome.status) : std::string()) +
      (outcome.reason.empty() ? std::string() : " reason=" + outcome.reason));
  if (outcome.result == rt::PublisherRefreshResult::kExpired) {
    RemovePublisherCredentialsOf(c, publisher);
    PublishPublishers(c);
    return outcome.result;
  }
  if (outcome.result != rt::PublisherRefreshResult::kRefreshed) return outcome.result;
  // A start from Home reads the credential a game's folder already holds: those get the renewed one.
  for (const auto& record : c.repository.Snapshot()) {
    const auto* game = PublisherOf(c, record);
    if (!game || game->publisher != publisher) continue;
    bool has_any = false;
    for (const auto& folder : game->AllTitleFolders()) {
      struct stat info {};
      if (::lstat((std::filesystem::path(folder) / manifest.credential_file).c_str(), &info) == 0 &&
          S_ISREG(info.st_mode)) {
        has_any = true;
        break;
      }
    }
    if (!has_any) continue;
    std::string value, reason;
    bool ok = rt::PublisherStageValue(root, publisher, manifest.account, &value, &reason);
    if (ok) {
      for (const auto& folder : game->AllTitleFolders()) {
        std::string copy = value;
        const bool wrote = rt::WritePublisherCredential(manifest, folder, copy, &reason);
        playden::steam::ZeroizeSecret(copy);
        if (!wrote) {
          ok = false;
          break;
        }
      }
    }
    if (ok)
      Log("publisher credential app=" + std::to_string(record.runtime_number) + " renewed");
    else
      Log("publisher credential app=" + std::to_string(record.runtime_number) + " not renewed: " + reason);
    playden::steam::ZeroizeSecret(value);
  }
  PublishPublishers(c);
  return outcome.result;
}

void RuntimeHost::ApplyPublisherStatus(Composition& c, const rt::RuntimeInstall& record, bool from_home,
                                       bool before_play, std::string* not_activated) {
  const auto* found = PublisherOf(c, record);
  if (!found || !LoadPublisher(c, found->publisher).empty()) return;
  // Copies: the renewal below may load a newer pack, which replaces both.
  const auto game = *found;
  const auto manifest = c.publishers.at(game.publisher).manifest;
  if (!manifest.status) return;
  const auto root = PublisherAccountRoot().string();
  const auto name = PublisherDisplayName(game.publisher);
  rt::PublisherSessionStatus session;
  std::string reason;
  bool ok = true;
  for (const auto& folder : game.AllTitleFolders()) {
    rt::PublisherSessionStatus candidate;
    std::string folder_reason;
    if (!rt::ReadPublisherSessionStatus(folder, *manifest.status, &candidate, &folder_reason)) {
      ok = false;
      if (reason.empty()) reason = folder_reason;
      continue;
    }
    if (candidate.verdict != rt::PublisherSessionVerdict::kNone &&
        (session.verdict == rt::PublisherSessionVerdict::kNone ||
         candidate.written_at >= session.written_at)) {
      session = std::move(candidate);
    }
  }
  bool expired = false, renewed = false, unrenewed = false, earlier = false, signin_refused = false;
  if (ok && session.verdict == rt::PublisherSessionVerdict::kExpired) {
    const auto account = rt::LoadPublisherAccount(root, game.publisher);
    const auto credential_at = std::max(account.obtained_at, account.renewed_at);
    // A status written before the account's current credential (a sign-in or renewal since, another game's
    // status that renewed it, a read that renewed but couldn't remove the file) was about an earlier one.
    earlier = account.state == rt::PublisherAccountState::kSignedIn && session.written_at &&
              session.written_at < credential_at;
    // The publisher refused the sign-in the game was given. A renewal is what tells whether the account
    // still holds: a sign-in that hasn't been renewed lately is renewed once. Its age is the age the game
    // saw (when the status was written; the status may be read much later), and the pack's
    // before_launch_minutes (30 when it has none) is "lately".
    const std::uint64_t window =
        manifest.refresh && manifest.refresh->before_launch_minutes ? manifest.refresh->before_launch_minutes * 60ULL : 1800;
    // A status with no usable time can't show the sign-in was old: it counts as fresh.
    const bool fresh = !session.written_at ||
                       (session.written_at >= credential_at && session.written_at - credential_at < window);
    const bool renewed_lately = account.refreshed && fresh;
    std::optional<rt::PublisherRefreshResult> result;
    bool same_credential = false;
    if (!earlier && account.state == rt::PublisherAccountState::kSignedIn && !renewed_lately) {
      std::string before, ignored;
      rt::PublisherStageValue(root, game.publisher, manifest.account, &before, &ignored);
      result = RenewPublisherNow(c, game.publisher, "refused");
      std::string after;
      if (result == rt::PublisherRefreshResult::kRefreshed) {
        // A renewal whose answer kept the refused credential renewed nothing, but the account holds.
        renewed = rt::PublisherStageValue(root, game.publisher, manifest.account, &after, &ignored) && after != before;
        same_credential = !renewed;
      }
      playden::steam::ZeroizeSecret(before);
      playden::steam::ZeroizeSecret(after);
      // No answer, or one that wasn't understood, says nothing about the sign-in: it stays for the next start.
      unrenewed = result == rt::PublisherRefreshResult::kFailed;
    }
    // #1252: Rockstar refused sign-ins minutes old, and each new sign-in the same way. Only the renewal can
    // say the account expired (its server's refusal marked it already). A fresh credential the game was
    // refused, or one the renewal kept, is the publisher refusing this account's sign-in for the game: the
    // account stays, since signing in again gives the same refusal.
    signin_refused = !earlier && account.state == rt::PublisherAccountState::kSignedIn && !renewed && !unrenewed &&
                     result != rt::PublisherRefreshResult::kExpired && (same_credential || fresh);
    // Only an account this read found signed in is marked: one it couldn't read stays as it is.
    if (account.state == rt::PublisherAccountState::kSignedIn && !earlier && !renewed && !unrenewed && !signin_refused) {
      // A renewal the server refused marked the account expired already; otherwise it is marked now.
      ok = rt::MarkPublisherAccountExpired(root, game.publisher, &reason);  // the file stays for the next read
      expired = ok;
    }
  }
  if (ok) {
    for (const auto& folder : game.AllTitleFolders()) {
      std::string folder_reason;
      if (!rt::RemovePublisherSessionStatus(folder, *manifest.status, &folder_reason)) {
        ok = false;
        if (reason.empty()) reason = folder_reason;
      }
    }
  }
  const bool missing = ok && session.verdict == rt::PublisherSessionVerdict::kMissing;
  const bool refused = ok && session.verdict == rt::PublisherSessionVerdict::kRefused;
  // #1275: Rockstar Games has no Steam purchase of the game on the account until its own launcher started the game
  // through Steam once, and then refuses the game's launch data.
  const bool unactivated = refused && game.publisher == rt::Publisher::kRockstar && rt::PublisherTitleNotActivated(session);
  // An expired sign-in must not stay in any game's folder.
  if (expired) RemovePublisherCredentialsOf(c, game.publisher);
  if (session.verdict != rt::PublisherSessionVerdict::kNone || !ok)
    Log("publisher status app=" + std::to_string(record.runtime_number) + " expired=" + std::to_string(expired) +
        " missing=" + std::to_string(missing) + (renewed ? " renewed=1" : "") + (unrenewed ? " renewal-failed=1" : "") +
        (earlier ? " earlier-credential=1" : "") + (signin_refused ? " signin-refused=1" : "") +
        (refused ? " refused=1" : "") + (unactivated ? " not-activated=1" : "") +
        (session.detail.empty() ? std::string() : " detail=\"" + session.detail + "\"") +
        (from_home ? " from Home" : "") + (before_play ? " before Play" : "") +
        (ok ? std::string() : " failed=" + reason));
  if (expired) PublishPublishers(c);
  // Neither is shown anywhere else, so the player is told; a Play starting now uses the renewed sign-in itself.
  if (renewed && !before_play)
    Notify(GameName(record) + ": " + name + " didn't accept your sign-in, so Playden renewed it. Start the game again.");
  else if (unrenewed && !before_play)
    Notify(GameName(record) + ": " + name + " didn't accept your sign-in, and Playden couldn't reach " + name +
           " to renew it. Start the game again.");
  else if (signin_refused)
    Notify(GameName(record) + ": " + name + " refused your account's sign-in for this game. You're still signed in; "
           "signing in again won't change this.");
  else if (unactivated) {
    const auto told = name + " hasn't added this game to your account yet. Play it once through Steam on a PC, with "
                      "the Rockstar Games Launcher signed in to the same account, then start it here again.";
    // A session Playden started ends in its dialog; a start from Home or a status read later gets a notice.
    if (not_activated) *not_activated = told;
    else Notify(GameName(record) + ": " + told);
  } else if (refused)
    Notify(GameName(record) + ": " + name + " refused to start this game for your account. Signing in again won't "
           "change this.");
  // Playden's own sessions end in Playden, which shows the account; a start from Home is told about.
  if (!from_home) return;
  // A status file that could not be removed is read again next time; say it once it is gone.
  if (expired && ok)
    Notify(GameName(record) + ": your " + name + " sign-in expired. Sign in again in Settings.");
  else if (missing)
    Notify(GameName(record) + ": press Play in Playden to sign in to " + name + ".");
}

void RuntimeHost::ApplyHomeStatuses(Composition& c, rt::Publisher publisher) {
  if (!c.launch_journal || !c.coordinator || !LoadPublisher(c, publisher).empty()) return;
  const auto& manifest = c.publishers.at(publisher).manifest;
  if (!manifest.status) return;
  // A session Playden started is read when it ends (PollLaunch); an unreadable journal waits for Play.
  const auto pending = c.launch_journal->LoadPending();
  if (!pending.ok) return;
  for (const auto& record : c.repository.Snapshot()) {
    const auto* game = PublisherOf(c, record);
    if (!game || game->publisher != publisher || record.title_id.empty()) continue;
    if (pending.session && pending.session->install_id == record.install_id) continue;
    bool has_status = false;
    for (const auto& folder : game->AllTitleFolders()) {
      struct stat info {};
      if (::lstat((folder + "/" + manifest.status->file).c_str(), &info) == 0) {
        has_status = true;
        break;
      }
    }
    if (!has_status) continue;
    // A game still running from Home may not be done with its sign-in yet.
    if (c.coordinator->Activity(record.title_id) != rt::NativeActivity::kStopped) continue;
    ApplyPublisherStatus(c, record, true);
  }
}

void RuntimeHost::ReportHomeStarts(Composition& c, std::uint32_t app_id) {
  // Only the game the player chose Play on starts from Home next; others waiting stay unmentioned.
  const auto records = c.repository.Snapshot();
  const auto found = std::find_if(records.begin(), records.end(), [app_id](const rt::RuntimeInstall& candidate) {
    return candidate.runtime_number == app_id && AwaitingRegistration(candidate);
  });
  if (found == records.end()) return;
  const auto& record = *found;
  const auto* game = PublisherOf(c, record);
  if (!game) return;
  const auto publisher = game->publisher;
  // Placed again now: a sign-in since the game was prepared counts.
  std::string code, failure;
  bool placed = false;
  const auto refusal = PlacePublisherCredential(c, record, &code, &placed, &failure);
  if (placed || refusal.empty()) return;
  if (code == kPlayRefusalPublisherUnsupported) {
    Log("publisher credential app=" + std::to_string(record.runtime_number) + " not placed at quit: " + refusal);
    return;
  }
  const auto name = PublisherDisplayName(publisher);
  const auto account = rt::LoadPublisherAccount(PublisherAccountRoot().string(), publisher).state;
  if (code == kPlayRefusalPublisherSignIn && account == rt::PublisherAccountState::kSignedOut) {
    Notify(GameName(record) + ": not signed in to " + name + ". The game starts without your " + name +
           " account. Sign in from Playden \u203a Settings \u203a Account.");
  } else if (code == kPlayRefusalPublisherSignIn && account == rt::PublisherAccountState::kExpired) {
    Notify(GameName(record) + ": your " + name + " sign-in has expired. Sign in again in Playden first.");
  } else {
    auto why = failure.empty() ? refusal : failure;
    while (!why.empty() && (why.back() == '.' || why.back() == ' ')) why.pop_back();
    Notify(GameName(record) + ": Playden could not prepare the " + name + " sign-in (" + why + ").");
  }
}

std::string RuntimeHost::RestorePublisher(Composition& c, const rt::RuntimeInstall& record, bool removing) {
  const auto* game = PublisherOf(c, record);
  if (!game && removing && !record.install_path.empty() &&
      (GameOf(record).store == Store::kSteam || rt::HasEAInstallerData(HostPath(record.install_path).string()))) {
    // Not the publisher's now (its pack is gone, so a pack that serves only the games it lists, or knows a game from
    // another store by its EA content IDs, decides nothing): what Playden placed while it was still leaves with the
    // title, from the record in the game's folder.
    std::vector<std::string> targets;
    if (const auto* recipe = RecipeOf(c, record))
      for (const auto& entry : recipe->launch_entries) targets.push_back(entry.executable);
    if (!record.launch_path.empty()) targets.push_back(record.launch_path);
    const auto root = HostPath(record.install_path);
    const auto detected = rt::DetectPublisher(root.string(), targets);
    if (!detected.found) return {};
    std::vector<std::string> all_changed;
    std::string first_error;
    for (const auto& rel : detected.AllTitleDirectories()) {
      const auto folder = rel.empty() ? root : root / rel;
      const auto recorded = rt::RestorePublisherRecord(folder.string());
      all_changed.insert(all_changed.end(), recorded.changed.begin(), recorded.changed.end());
      if (!recorded.ok && first_error.empty()) first_error = recorded.message;
    }
    if (!all_changed.empty() || !first_error.empty())
      Log("publisher restore app=" + std::to_string(record.runtime_number) + " from record (not the publisher's now) changed=" +
          Joined(all_changed) + (first_error.empty() ? std::string() : " failed=" + first_error));
    return first_error;
  }
  if (!game) return {};
  if (auto failed = LoadPublisher(c, game->publisher); !failed.empty()) {
    if (!removing) return failed;
    // Without the pack the record in the folder still says what Playden placed.
    std::vector<std::string> all_changed;
    std::string first_error;
    for (const auto& folder : game->AllTitleFolders()) {
      const auto recorded = rt::RestorePublisherRecord(folder);
      all_changed.insert(all_changed.end(), recorded.changed.begin(), recorded.changed.end());
      if (!recorded.ok && first_error.empty()) first_error = recorded.message;
    }
    Log("publisher restore app=" + std::to_string(record.runtime_number) + " from record (" + failed + ") changed=" +
        Joined(all_changed) + (first_error.empty() ? std::string() : " failed=" + first_error));
    return first_error;
  }
  const auto& loaded = c.publishers.at(game->publisher);
  std::vector<std::string> all_changed;
  std::string first_error;
  for (const auto& folder : game->AllTitleFolders()) {
    const auto restored = rt::RestorePublisherStage(loaded.manifest, loaded.directory, folder,
                                                    game->ListedAs(record.runtime_number),
                                                    PublisherVendorDirectory(game->publisher));
    all_changed.insert(all_changed.end(), restored.changed.begin(), restored.changed.end());
    if (!restored.ok && first_error.empty()) first_error = restored.message;
  }
  Log("publisher restore app=" + std::to_string(record.runtime_number) + " changed=" + Joined(all_changed) +
      (first_error.empty() ? std::string() : " failed=" + first_error));
  if (!first_error.empty())
    return "The " + PublisherDisplayName(game->publisher) + " files could not be taken out of the game's folder: " +
           first_error + ".";
  return {};
}

void RuntimeHost::PublishPublishers(Composition& c) {
  std::map<rt::Publisher, RuntimePublisherView> views;
  for (const auto publisher : rt::kPublishers) {
    // Settings lists only the publishers this build can start games from.
    if (!PublisherAvailable(publisher)) continue;
    RuntimePublisherView view;
    view.publisher = publisher;
    view.name = PublisherDisplayName(publisher);
    view.needs_account = rt::PublisherNeedsAccount(publisher);
    if (const auto check = c.publisher_checks.find(publisher); check != c.publisher_checks.end())
      view.pack_check = check->second;
    const auto account = rt::LoadPublisherAccount(PublisherAccountRoot().string(), publisher);
    view.account = account.state;
    view.display = account.display;
    view.obtained_at = account.obtained_at;
    if (const auto loaded = c.publishers.find(publisher); loaded != c.publishers.end()) {
      const auto& manifest = loaded->second.manifest;
      view.pack_checked = view.pack_ready = true;
      if (!manifest.signin_page.empty()) view.signin_page = loaded->second.directory + "/" + manifest.signin_page;
      if (manifest.runtime) view.runtime_label = manifest.runtime->label;
      view.launcher = manifest.helper.has_value();
      view.paste_signin = manifest.signin_exchange.has_value();
      view.needs_account = manifest.needs_account();
      for (const auto& [app, title] : manifest.titles) {
        const auto number = static_cast<std::uint32_t>(std::stoul(app));  // the parser keeps ids within 32 bits
        view.listed_titles.insert(number);
        if (title.untested) view.untested_titles.insert(number);
      }
    } else if (const auto failed = c.publisher_failures.find(publisher); failed != c.publisher_failures.end()) {
      view.pack_checked = true;
      view.pack_message = failed->second;
    }
    views[publisher] = std::move(view);
  }
  Publish([&](RuntimeSnapshot& s) { s.publishers = std::move(views); });
}

void RuntimeHost::RunPublisherRequest(Composition* c, PublisherRequest& request) {
  const auto slug = std::string(rt::PublisherSlug(request.publisher));
  if (request.kind == PublisherRequest::Kind::kRefresh) {
    if (!c) return;
    // The pack is looked for and checked again; accounts are read again.
    c->publisher_pack.reset();
    c->publishers.erase(request.publisher);
    c->publisher_failures.erase(request.publisher);
    LoadPublisher(*c, request.publisher);
    c->publisher_checks[request.publisher] = request.serial;
    PublishPublishers(*c);
    // A game the pack's listing decides (an EA copy from another store) may be the publisher's now, or no longer.
    for (const auto& record : c->repository.Snapshot()) PublisherOf(*c, record);
    PublishInstalls(*c);
    OfferPublisherHints(*c, request.publisher);
    // Starts from the PS5 Home screen since Playden last ran left their statuses.
    ApplyHomeStatuses(*c, request.publisher);
    return;
  }
  if (request.kind == PublisherRequest::Kind::kRenew) {
    if (c) RenewPublisher(*c, request.publisher, true);
    return;
  }
  if (request.kind == PublisherRequest::Kind::kToken) {
    RuntimePublisherToken answer;
    std::optional<rt::PublisherRefreshResult> renewed;
    if (c && request.renew) renewed = RenewPublisherNow(*c, request.publisher, "store");
    const auto root = PublisherAccountRoot().string();
    const auto account = rt::LoadPublisherAccount(root, request.publisher);
    answer.obtained_at = account.obtained_at;
    answer.display = account.display;
    if (!c || !LoadPublisher(*c, request.publisher).empty() ||
        account.state == rt::PublisherAccountState::kSignedOut) {
      answer.status = RuntimePublisherToken::Status::kSignedOut;
    } else if (account.state == rt::PublisherAccountState::kExpired) {
      answer.status = RuntimePublisherToken::Status::kExpired;
    } else if (request.renew && renewed != rt::PublisherRefreshResult::kRefreshed) {
      // Not renewed (no answer, or a pack that can't renew): the token just refused is not given again.
      answer.status = RuntimePublisherToken::Status::kFailed;
    } else {
      std::string value, reason;
      if (rt::PublisherStageValue(root, request.publisher, c->publishers.at(request.publisher).manifest.account,
                                  &value, &reason)) {
        answer.token = value.substr(0, value.find('\n'));
        answer.status = answer.token.empty() ? RuntimePublisherToken::Status::kSignedOut
                                             : RuntimePublisherToken::Status::kOk;
      } else {
        answer.status = RuntimePublisherToken::Status::kSignedOut;
      }
      playden::steam::ZeroizeSecret(value);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (withdrawn_tokens_.erase(request.serial)) return;  // the answer's destructor wipes the token
      publisher_tokens_[request.serial] = std::move(answer);
    }
    published_.notify_all();
    return;
  }
  if (request.kind == PublisherRequest::Kind::kSignOut) {
    std::string reason;
    const bool ok = !c || rt::SignOutPublisherAccount(PublisherAccountRoot().string(), request.publisher, &reason);
    Log("publisher sign-out publisher=" + slug + " ok=" + std::to_string(ok) + (ok ? std::string() : " " + reason));
    if (c && ok) RemovePublisherCredentialsOf(*c, request.publisher);
    if (c) PublishPublishers(*c);
    return;
  }
  RuntimePublisherSignIn outcome;
  outcome.serial = request.serial;
  outcome.publisher = request.publisher;
  if (!c) {
    outcome.message = "The runtime services are unavailable.";
  } else if (auto failed = LoadPublisher(*c, request.publisher); !failed.empty()) {
    outcome.message = failed;
  } else if ([&] {
               // A sign-in its waiter gave up on (it answered busy) is never kept.
               std::lock_guard<std::mutex> lock(mutex_);
               if (withdrawn_sign_ins_.erase(request.serial)) return true;
               keeping_sign_in_ = request.serial;
               return false;
             }()) {
    playden::steam::ZeroizeSecret(request.credential);
    Log("publisher sign-in publisher=" + slug + " withdrawn: the sign-in page was told Playden is busy");
    return;
  } else {
    // The credential is never logged: only whether it was taken.
    const auto& manifest = c->publishers.at(request.publisher).manifest;
    bool usable = true;
    if (rt::PublisherSignInNeedsExchange(request.credential, manifest)) {
      // A token pasted from the publisher's page becomes a sign-in here, on the console (two HTTPS calls within
      // the phone page's wait: the waiter waits on a sign-in being kept). The log gets the step and status only.
      auto exchange = rt::ExchangePublisherSignIn(request.credential, *manifest.signin_exchange, manifest.account,
                                                  config_.publisher_refresh);
      playden::steam::ZeroizeSecret(request.credential);
      Log("publisher sign-in publisher=" + slug + " " + exchange.log);
      usable = exchange.ok;
      if (exchange.ok) request.credential = std::move(exchange.blob);
      else outcome.message = exchange.message;
      playden::steam::ZeroizeSecret(exchange.blob);
    }
    if (usable) {
      std::string reason;
      outcome.ok = rt::AcceptPublisherCredential(PublisherAccountRoot().string(), request.publisher,
                                                 request.credential, manifest.account,
                                                 static_cast<std::uint64_t>(config_.unix_time()), &outcome.display,
                                                 &reason);
      outcome.message = reason;
    }
  }
  playden::steam::ZeroizeSecret(request.credential);
  Log("publisher sign-in publisher=" + slug + " ok=" + std::to_string(outcome.ok) +
      (outcome.ok ? std::string() : " " + outcome.message));
  if (c) PublishPublishers(*c);
  // A game that waits for the PS5 to register it starts from Home: it gets this account now.
  if (c && outcome.ok)
    for (const auto& record : c->repository.Snapshot()) {
      const auto* game = PublisherOf(*c, record);
      if (game && game->publisher == request.publisher && AwaitingRegistration(record))
        PlacePublisherCredentialForHome(*c, record);
    }
  Publish([&](RuntimeSnapshot& s) { s.publisher_sign_in = outcome; });
  // Answered: a waiter that gave up on it meanwhile has nothing left to withdraw.
  std::lock_guard<std::mutex> lock(mutex_);
  withdrawn_sign_ins_.erase(request.serial);
}

void RuntimeHost::Run() {
  // Before the services and apart from them: a console without a runtime kit still shows what was played.
  {
    const auto load_hold = config_.hold_effective_uid ? config_.hold_effective_uid() : nullptr;
    LoadPlayHistory();
  }
  while (RunServices()) Log("kit reload: starting the runtime services again");
}

void RuntimeHost::LoadPlayHistory() {
  if (config_.play_history_root.empty()) return;
  Storage storage(config_.play_history_root);
  const auto loaded = PlayHistoryStore(storage).Load();
  if (!loaded.ok()) {
    // A newer Playden's file, or one that can't be read: kept as it is, and nothing is saved over it.
    Log("play history unavailable: " + loaded.message());
    return;
  }
  play_history_ = loaded.value();
  play_history_saveable_ = true;
  Log("play history loaded games=" + std::to_string(play_history_.size()));
  Publish([&](RuntimeSnapshot& s) {
    s.play_history = play_history_;
    ++s.play_history_serial;
  });
}

void RuntimeHost::CommitPlayHistory() {
  if (!play_history_saveable_) return;
  Storage storage(config_.play_history_root);
  if (const auto saved = PlayHistoryStore(storage).Save(play_history_); !saved.ok())
    Log("play history not saved: " + saved.message());
  Publish([&](RuntimeSnapshot& s) {
    s.play_history = play_history_;
    ++s.play_history_serial;
  });
}

bool RuntimeHost::ScanPlays(Composition& c) {
  if (!play_history_saveable_ || !c.sessions) return false;
  bool changed = false;
  std::size_t found = 0;
  for (const auto& record : c.repository.Snapshot()) {
    if (record.state != rt::PreparationState::kReady || record.title_id.empty()) continue;
    // A record dated ahead of the clock (set back since) is passed over, so it never stays ahead of real plays.
    const auto played = c.sessions->LastPlayed(record, config_.now_ms() / 1000 + 60);
    if (!played) continue;
    ++found;
    // When it ran, not for how long: the record of a Home start says only when it last changed.
    if (RecordPlay(play_history_, GameOf(record), *played, 0)) changed = true;
  }
  Log("play history scan played=" + std::to_string(found) + " changed=" + std::to_string(changed));
  return changed;
}

void RuntimeHost::ScanPlayHistory() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;
    play_scan_requested_ = true;
  }
  wake_.notify_all();
}

bool RuntimeHost::RunServices() {
  const auto hold = [this] { return config_.hold_effective_uid ? config_.hold_effective_uid() : nullptr; };
  // Read before the hold (see the batch preload below): with no stored Steam session, kept handoffs go at startup.
  if (config_.online_session) {
    auto session = config_.online_session();
    startup_online_session_ = session.has_value();
    if (session) steam::ZeroizeSecret(session->refresh_token);
  }
  auto startup_hold = hold();
  auto unavailable = [this](std::string reason) {
    Publish([&](RuntimeSnapshot& s) { s.status = RuntimeHostStatus::kUnavailable; s.reason = std::move(reason); });
  };
  std::string reason;
  const auto request_directory = config_.state_root / "requests";
  const bool private_ready =
      rt::EnsureOpenDirectories(config_.boundary, config_.state_root, config_.state_root, &reason) &&
      rt::EnsureOpenDirectories(config_.boundary, config_.state_root, request_directory, &reason);
  if (!private_ready) {
    Log("runtime unavailable: " + reason);
    unavailable("Runtime state is unavailable: " + reason);
  }
  std::unique_ptr<Composition> composition;
  if (private_ready) {
    composition = std::make_unique<Composition>(config_);
    auto& c = *composition;
    c.request_directory = request_directory;
    if (!rt::LoadSettingsData(config_.runtime_dir, &c.presets, &c.recipes, &c.settings_data_reason) &&
        c.settings_data_reason.empty())
      c.settings_data_reason = "Game settings data is unavailable.";
    std::string kit_reason;
    c.kit = config_.admit_kit ? config_.admit_kit(&kit_reason) : std::nullopt;
    if (c.kit) {
      auto operations = config_.package_operations;
      operations.canceled = [this] { return Stopping(); };
      operations.progress = [this](std::uint64_t done, std::uint64_t total) { ReportWork(done, total); };
      operations.log = [this](const std::string& line) { Log(line); };
      // Kraken Mount (on ShadowMountPlus's port) gets no overlay for the game's title, from its first launch on.
      operations.before_title_published = [this, &c](const std::string& title) {
        const auto off = c.registry.TurnOverlayOff(title);
        Log("overlay off title=" + title + " ok=" + std::to_string(off.ok) + " code=" + std::to_string(off.code));
      };
      auto installer = std::make_unique<rt::FilesystemPackageInstaller>(c.kit->view, config_.package_paths, operations);
      // Records prepared with a recipe Playden ships resolve whatever recipe the kit carries,
      // as long as the kit's template provides what the recipe requires.
      std::vector<std::string> shipped;
      for (const auto& recipe : c.recipes) {
        if (rt::IsGeneratedRecipeId(recipe.id)) continue;
        if (const auto lacks = KitLacksForRecipe(recipe, c.kit->view); lacks.empty()) shipped.push_back(recipe.id);
        else Log("recipe " + recipe.id + " refused kit=" + c.kit->view.kit_id + " " + lacks);
      }
      installer->AcceptShippedRecipes(std::move(shipped));
      // Community recipes resolve by their id's form (CommunityRecipeNamesGame); the object itself, and its game, are
      // required only where a plan is built from it (RecipeOf).
      installer->AcceptRecipes(CommunityRecipeNamesGame);
      const auto capabilities = rt::KitCapabilitiesFromManifest(c.kit->capabilities, true);
      installer->AdmitOpenModes(capabilities.publication_open_modes);
      installer->ShareRuntime(capabilities.title_shared_runtime);
      c.filesystem_installer = installer.get();
      c.installer = std::move(installer);
    } else {
      if (kit_reason.empty()) kit_reason = "No verified runtime kit is installed.";
      c.installer = std::make_unique<UnavailablePackageInstaller>(kit_reason);
    }
    auto native = config_.native;
    if (!native.log) native.log = [this](const std::string& line) { Log(line); };
    c.coordinator = std::make_unique<ps5::Ps5NativeCoordinator>(
        c.records, *c.installer, c.registry, config_.homebrew_root, std::move(native));
    c.owner = std::make_unique<rt::SettingsPublicationOwner>(
        c.records, *c.installer, *c.coordinator,
        c.kit && rt::KitCapabilitiesFromManifest(c.kit->capabilities, true).game_root_unowned,
        config_.host_namespace_prefix);
    c.owner->SetLog([this](const std::string& line) { Log(line); });
    c.service = std::make_unique<rt::RuntimeInstallService>(
        c.records, *c.installer, *c.coordinator,
        [this, &c](const rt::RuntimeInstall& record) {
          if (RecipeOf(c, record)) return rt::CompatibilityResult{true, {}};
          return rt::CompatibilityResult{false, "Playden no longer knows how to start this game; prepare it again."};
        },
        [this] { return Stopping(); },
        [this, &c](const rt::RuntimeInstall& record) { return DrivePublication(c, record); });
    Log("startup loading records");
    // Each startup step's time, for a report of a slow start: the first frame waits for all of them.
    auto step_began = std::chrono::steady_clock::now();
    const auto step = [&](const char* name) {
      const auto now = std::chrono::steady_clock::now();
      Log(std::string("startup step=") + name + " ms=" +
          std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - step_began).count()));
      step_began = now;
    };
    const auto loaded = c.repository.Load();
    std::string move_error;
    if (!loaded.ok() || !MoveGames(c, &move_error)) {
      Log("runtime records unavailable: " + loaded.message());
      unavailable(move_error.empty() ? "Runtime install records are unavailable: " + loaded.message() : move_error);
      composition.reset();
    } else {
      // Kept bottles first: their games' numbers are taken before anyone may ask for a new one.
      PublishKeptBottles(c);
      Log("startup kept bottles published");
      ShareNumbers(&c.repository);
      // Install records with a journal wait for an explicit recovery action. Leftover-title
      // deletion journals are resumed separately before their retired folders can be swept.
      Log("startup records loaded installs=" + std::to_string(c.repository.Snapshot().size()) +
          " foreign=" + std::to_string(c.repository.ForeignInstalls().size()));
      FollowUsbDrives(c);
      LoadGeneratedRecipes(c);
      Log("startup generated recipes loaded");
      step("records");
      // Which games are a staged publisher's (a look at their folders); the pack is checked after
      // startup, and the accounts are read now.
      for (const auto& record : c.repository.Snapshot()) PublisherOf(c, record);
      PublishPublishers(c);
      PublishInstalls(c);
      Log("startup installs published");
      step("publish");
      SyncOnlineSessions(c, true);
      ResumeLeftoverDeletes(c);
      PublishLeftoverTitles(c);
      step("leftovers");
      KeepUnrecordedBottles(c);
      // Retired title folders left by an earlier removal are outside the scan
      // root already; deleting them is only housekeeping.
      if (c.leftover_journals_known) {
        std::error_code error;
        for (std::filesystem::directory_iterator it(config_.state_root / "trash", error), end; !error && it != end;
             it.increment(error)) {
          const auto entry = it->path().filename().string();
          const bool pending = std::any_of(c.blocked_leftover_titles.begin(), c.blocked_leftover_titles.end(),
                                           [&](const auto& title) { return entry.rfind(title + "-", 0) == 0; });
          if (pending) continue;
          std::error_code ignored;
          RemoveTreeNoFollow(it->path(), ignored);  // never follows links
        }
      }
      Log("startup trash emptied");
      step("trash");
      SweepRuntimes(c);
      step("runtimes");
      if (const auto listed = SyncTitleAllowList(c); !listed.empty()) Log("startup allow-list: " + listed);
      step("allow-list");
      if (c.kit)
        for (const auto& record : c.repository.Snapshot())
          if (record.state == rt::PreparationState::kReady) {
            // The quick form: what a game run changes and Repair fixes. Play and Update
            // run the title's whole start check.
            Log("admission check title=" + record.title_id + " quick");
            c.admission[record.install_id] = c.installer->QuickAdmission(record);
            Log("admission check title=" + record.title_id + " result=" + c.admission[record.install_id]);
          }
      PublishInstalls(c);
      step("admission+publish");
      // A title's last run ended before this start (a game's start closes Playden).
      {
        std::map<std::uint32_t, std::string> hints;
        for (const auto& record : c.repository.Snapshot()) {
          if (record.state != rt::PreparationState::kReady || record.install_path.empty()) continue;
          const auto program = rt::TakeRefusedGameProgram((HostPath(record.data_root) / "library/prefixes/game").string(),
                                                          record.install_path, HostPath(record.install_path).string(),
                                                          record.launch_path);
          if (program.empty()) continue;
          // A publisher's own launcher installer (a Rockstar game that started without its sign-in asks for it) is
          // the pack's job: started through it, the game only runs the installer and ends. Whether the pack covers
          // the program is known once it is checked, after startup (RefreshPublishers).
          if (const auto* game = PublisherOf(c, record)) {
            Log("launcher hint app=" + std::to_string(record.runtime_number) + " program=" + program +
                " waits for the publisher pack");
            c.publisher_hints[record.runtime_number] = {game->publisher, program, game->ListedAs(record.runtime_number)};
            continue;
          }
          Log("launcher hint app=" + std::to_string(record.runtime_number) + " program=" + program);
          hints[record.runtime_number] = program;
        }
        if (!hints.empty()) Publish([&](RuntimeSnapshot& s) { s.launcher_hints = std::move(hints); });
        // What the last check found: a game missing its PhysX engine says so before its next Play.
        std::map<std::uint32_t, std::string> physx;
        for (const auto& record : c.repository.Snapshot()) {
          if (record.state != rt::PreparationState::kReady) continue;
          if (auto needed = rt::RecordedPhysxNeeded((HostPath(record.data_root) / "library/prefixes/game").string()))
            physx[record.runtime_number] = std::move(*needed);
        }
        if (!physx.empty()) Publish([&](RuntimeSnapshot& s) { s.physx_needed = std::move(physx); });
      }
      step("hints");
      // Play: the launch journal sits beside the install records. A session
      // pending from before a restart is polled, never handed off again.
      c.launch_journal = std::make_unique<rt::StorageLaunchSessionJournal>(c.storage);
      c.sessions = std::make_unique<rt::FilesystemReconcileSessionSource>(
          rt::HostDataRootForTests{config_.session_data_root});
      rt::LaunchDependencies launch;
      launch.preflight = [this, &c](const rt::RuntimeInstall& record) { return Preflight(c, record); };
      launch.evidence = [this, &c](const rt::RuntimeInstall& record, const std::string& session) {
        return Evidence(c, record, session);
      };
      launch.activity = [&c](const rt::RuntimeInstall& record) { return c.coordinator->Activity(record.title_id); };
      launch.backend = [this](const rt::RuntimeInstall& record, const std::string& session) {
        return config_.launch_title(record.title_id, {"session=" + session});
      };
      // Playden's own state is already durable; nothing waits to be written.
      launch.flush = [] { return rt::LaunchActionResult::Success(); };
      launch.uuid = [this] { return config_.uuid().value_or(std::string{}); };
      launch.now_ms = config_.now_ms;
      launch.is_application_thread = [this] { return pthread_equal(pthread_self(), application_thread_) != 0; };
      launch.evidence_wait_ms = config_.launch_evidence_wait_ms;
      {
        std::lock_guard<std::mutex> lock(launch_mutex_);
        c.launch = std::make_unique<rt::LaunchService>(c.records, *c.launch_journal, std::move(launch));
        launch_ = c.launch.get();
        launch_composition_ = &c;
      }
      if (PollLaunch(c)) {
        std::lock_guard<std::mutex> lock(mutex_);
        launch_poll_ = true;
      }
      step("launch");
      // A recipe switch cut off between its commit and its markers (RebindRecipeMarkers) finishes
      // before anything reads the markers: the bottle's modes, the republish passes, the installs view.
      if (c.kit) {
        bool changed = false;
        for (const auto& record : c.repository.Snapshot()) {
          if (record.state != rt::PreparationState::kReady || !MaintenanceRefusal(c, record).empty()) continue;
          const bool was_current = c.installer->TitleCurrent(record);
          if (const auto rebound = RebindRecipeMarkers(c, record); !rebound.empty())
            Log("startup recipe rebind app=" + std::to_string(record.runtime_number) + " " + rebound);
          changed = changed || was_current != c.installer->TitleCurrent(record);
        }
        if (changed) PublishInstalls(c);
      }
      step("rebind");
      // Bottles from a kit with another folder name point Wine Mono at it: games started from Home find Mono only
      // once they name this kit's. Busy titles wait for Play.
      if (c.kit)
        for (const auto& record : c.repository.Snapshot())
          if (record.state == rt::PreparationState::kReady && MaintenanceRefusal(c, record).empty())
            KitMonoStep(c, record, "startup");
      step("mono");
      // An unowned upgrade's request cut off before its publication began (a crash, a capture
      // refused on an earlier start) is dropped first: the game plays under its owned publication,
      // and the pass below tries the upgrade again. Moved games and newer settings keep theirs.
      for (const auto& record : c.repository.Snapshot())
        if (record.state == rt::PreparationState::kReady && record.journal && record.moved_from.empty() &&
            record.journal->operation == "settings-request" && record.journal->step == "capture-update")
          DropUpgradeRequest(c, record.install_id, "left by an earlier start");
      step("drop-requests");
      // Games whose folder moved with the games root (0.6) start from Home only once their
      // publication names the new folder: republished now, busy titles wait for Play.
      // So are games published owned while the kit admits unowned folders (folders opened for
      // mods). The Steam account is not known yet, so the emulator's files wait for it (CatchUpSteamworks).
      for (const auto& record : c.repository.Snapshot()) {
        if (record.state != rt::PreparationState::kReady) continue;
        const bool moved = !record.moved_from.empty();
        if (!moved && !NeedsUnownedPublication(c, record)) continue;
        // The background job does these, after the first frame (below, with NeedsDrivePublication).
        if (NeedsDriveUpdate(record)) continue;
        const auto busy = c.kit ? MaintenanceRefusal(c, record) : std::string("no verified runtime kit");
        bool published = false;
        std::string deferred;
        const auto refused = busy.empty() ? RepublishSettings(c, record, &published, false, nullptr, &deferred) : busy;
        Log(std::string(moved ? "startup moved app=" : "startup unowned app=") + std::to_string(record.runtime_number) + " " +
            (published ? std::string("republished")
             : !deferred.empty() ? "deferred: " + deferred
                                 : (busy.empty() ? "failed: " : "waits: ") + refused));
      }
      FinishGamesMove(c);
      step("republish");
      // Settings saved while Playden was closed, or before a title was stopped, are published
      // now, so a start from the PS5 Home screen uses them too. Busy titles wait for Play.
      if (c.kit)
        for (const auto& record : c.repository.Snapshot()) {
          // Newer settings, and player presets whose file may have changed independently: the Steam
          // account is not known yet, so Steam files wait for it (CatchUpSteamworks). Also restore a program's run
          // (RuntimeInstall::setup_program), whatever its revision.
          const auto saved = config_.settings_record ? config_.settings_record(GameOf(record)) : std::nullopt;
          const bool newer = saved && saved->revision > record.settings_revision;
          const bool player_preset = saved && rt::IsMyPresetId(saved->preset_id);
          if ((!newer && !player_preset && record.setup_program.empty()) || !record.moved_from.empty() ||
              !MaintenanceRefusal(c, record).empty()) continue;
          bool published = false;
          const auto refused = RepublishSettings(c, record, &published, false);
          if (published || !refused.empty())
            Log("startup settings app=" + std::to_string(record.runtime_number) + " " + (refused.empty() ? "applied" : refused));
        }
      RemoveFinishedRequests(c);
      step("settings");
      RefreshPublishers();  // hashes the pack: after startup, on the worker's first pass
      const bool kit_available = c.kit.has_value();
      Log("runtime ready installs=" + std::to_string(c.repository.Snapshot().size()) + " kit=" +
          (kit_available ? c.kit->view.kit_id : "none (" + kit_reason + ")") +
          (c.settings_data_reason.empty() ? std::string{} : " settings_data=" + c.settings_data_reason));
      std::size_t drive_updates = 0;
      drive_update_tried_.clear();
      for (const auto& record : c.repository.Snapshot()) drive_updates += NeedsDriveUpdate(record) || NeedsDrivePublication(c, record) ? 1 : 0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        drive_updates_pending_ = drive_updates > 0;
        drive_update_not_before_ = {};
        // Uninstall Playden stopped while removing PS5 titles (the console went off): it goes on now.
        if (const auto journal = rt::LoadRemovalJournal(rt::ConsoleRemovalPaths(config_.host_namespace_prefix).data_root);
            journal && journal->step == rt::RemovalStep::kTitles && !playden_removal_request_)
          playden_removal_request_ = journal->keep_saves;
      }
      Publish([&](RuntimeSnapshot& s) {
        s.status = RuntimeHostStatus::kReady; s.reason.clear();
        s.drive_updates_done = 0; s.drive_updates_total = drive_updates; s.drive_updates_failed = 0;
        s.kit_available = kit_available; s.kit_reason = kit_available ? std::string{} : kit_reason;
        s.kit = c.kit;
        // The UI reads the kit's identity and capabilities; its file and artifact lists (thousands of
        // entries) stay on the worker, or every Snapshot() on the application thread would copy them.
        if (s.kit) {
          s.kit->view.files.clear();
          s.kit->view.files.shrink_to_fit();
          s.kit->view.artifacts.clear();
          s.kit->view.artifacts.shrink_to_fit();
        }
      });
    }
  }
  if (private_ready) {
    LoadPreparedHistory();
    PublishPrepared(composition.get());
  }
  startup_hold.reset();
  // Each title's newest session reports, copied to the logs folder for a report: reading every bottle's logs takes a
  // while with many games, and nothing at start needs them, so the first frame doesn't wait for them.
  if (composition && composition->repository.Loaded() && config_.title_log) {
    const auto logs_hold = hold();
    CopyTitleLogs(*composition);
  }
  // Games started from their Home tile since Playden last looked: after the first frame, like the logs.
  if (composition && composition->repository.Loaded()) {
    const auto scan_hold = hold();
    if (ScanPlays(*composition)) CommitPlayHistory();
  }
  // Games started from Home (and Playden's, which close Playden) left Wine's 0700 folders and 0600 saves: an open
  // bottle (#868) is opened to FTP again once its title is stopped. A walk of the bottle's folders, so only for one
  // that isn't open yet or where a session ran since the last one, and after the first frame, like the logs.
  if (composition && composition->repository.Loaded() && composition->installer) {
    const auto open_hold = hold();
    auto& c = *composition;
    const auto began = std::chrono::steady_clock::now();
    std::size_t settled = 0;
    for (const auto& record : c.repository.Snapshot())
      if (c.installer->OpensBottle(record) &&
          (rt::BottleNeedsOpening(HostPath(record.data_root)) || rt::BottleSessionsSinceOpened(HostPath(record.data_root))) &&
          MaintenanceRefusal(c, record).empty()) {
        SettleBottle(c, record, "startup");
        ++settled;
      }
    if (settled)
      Log("startup bottles opened=" + std::to_string(settled) + " ms=" +
          std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
  }
  // After the first frame too: the logs of the games played since the last look.
  if (composition && composition->repository.Loaded()) {
    const auto suggest_hold = hold();
    SuggestFromLogs(*composition);
  }
  bool reload = false;
  ScheduleRegistrationCheck(composition.get());
  for (;;) {
    std::vector<PlayRequest> plays;
    std::vector<RemovalRequest> removals;
    std::vector<std::uint32_t> kept_deletes;
    std::optional<bool> remove_playden;  // keep_saves
    std::vector<std::pair<std::uint32_t, RuntimeMaintenance>> maintenance;
    std::vector<std::pair<std::uint32_t, std::string>> scans;
    std::vector<std::uint32_t> trophy_loads;
    bool poll = false;
    bool cleanup = false;
    bool measure = false;
    bool play_scan = false;
    std::vector<std::uint32_t> checks;
    std::vector<std::unique_ptr<PublisherRequest>> publisher_requests;
    bool names_changed = false;
    std::optional<std::map<std::uint32_t, std::string>> store_values;
    std::optional<std::map<std::uint32_t, std::string>> store_drm_values;
    bool gone_changed = false;
    bool account_changed = false;
    bool prepare_pending = false;
    std::vector<PreparedGame> dismissals;
    bool clear_prepared = false;
    std::vector<std::shared_ptr<PendingRelocation>> relocations;
    std::vector<std::uint32_t> home_handoffs;
    bool renew_check = false;
    bool registration_check = false;
    bool share_runtime = false;
    bool suggestion_shown = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      // Preparation changes install records that Handoff reads on the
      // application thread, so it waits while a handoff is pending.
      const auto ready = [this] {
        return stopping_ || (!prepare_requests_.empty() && !snapshot_.handoff_ready && !PreparesHeldLocked()) ||
               !play_requests_.empty() ||
               cleanup_requested_ || measure_requested_ || (share_runtime_requested_ && !snapshot_.handoff_ready) || play_scan_requested_ || !activity_requests_.empty() ||
               (!trophy_load_requests_.empty() && !snapshot_.handoff_ready) ||
               title_names_changed_ || store_publishers_changed_ || store_drm_changed_ ||
               gone_installs_changed_ || suggestion_shown_ ||
               installs_recheck_requested_ ||
               steam_account_changed_ ||
               (steam_catch_up_due_ && steam_id_ != 0 && !snapshot_.handoff_ready) ||
               (!remove_requests_.empty() && !snapshot_.handoff_ready) ||
               (!kept_delete_requests_.empty() && !snapshot_.handoff_ready) ||
               (playden_removal_request_ && !snapshot_.handoff_ready) ||
               !scan_requests_.empty() || !prepared_dismissals_.empty() || prepared_clear_requested_ ||
               (!maintenance_requests_.empty() && !snapshot_.handoff_ready) ||
               (!publisher_requests_.empty() && !snapshot_.handoff_ready) ||
               (!home_handoff_requests_.empty() && !snapshot_.handoff_ready) ||
               (!relocation_requests_.empty() && !snapshot_.handoff_ready) ||
               (kit_reload_requested_ && !snapshot_.handoff_ready && !launch_poll_) ||
               (drive_updates_pending_ && !snapshot_.handoff_ready && !launch_poll_ && !PreparesHeldLocked() &&
                std::chrono::steady_clock::now() >= drive_update_not_before_) ||
               (config_.publisher_refresh && !snapshot_.handoff_ready && !launch_poll_ &&
                std::chrono::steady_clock::now() >= renew_check_at_) ||
               RegistrationCheckDueLocked();
      };
      // The next sign-in renewal check and the next registration check wake the worker too (neither while a launch
      // is handed off or followed).
      const auto deadline = [&](std::chrono::steady_clock::time_point other) {
        const auto at = config_.publisher_refresh ? std::min(other, renew_check_at_) : other;
        return registration_check_at_ ? std::min(at, *registration_check_at_) : at;
      };
      // A held or paused queue holds the drive update too: its deadline wakes nothing until the hold ends.
      if (launch_poll_) wake_.wait_for(lock, kLaunchPollInterval, ready);
      else if (drive_updates_pending_ && !PreparesHeldLocked()) wake_.wait_until(lock, deadline(drive_update_not_before_), [&] { return ready() || launch_poll_; });
      else if (config_.publisher_refresh) wake_.wait_until(lock, deadline(renew_check_at_), [&] { return ready() || launch_poll_; });
      else if (registration_check_at_) wake_.wait_until(lock, *registration_check_at_, [&] { return ready() || launch_poll_; });
      else wake_.wait(lock, [&] { return ready() || launch_poll_; });
      suggestion_shown = std::exchange(suggestion_shown_, false);
      if (stopping_) {
        if (suggestion_shown && composition) {
          lock.unlock();
          RecordShownSuggestion(*composition);
          lock.lock();
        }
        // A sign-out not acted on yet still takes the kept sessions with it.
        if (steam_account_changed_ && !steam_id_ && composition) {
          steam_account_changed_ = false;
          lock.unlock();
          const auto stop_hold = hold();
          SyncOnlineSessions(*composition, false);
        }
        break;
      }
      // Between batches, with no launch to hand off or follow: the services hold no work, and PS5
      // titles run their own copy of the runtime, so the kit's folder can change under them.
      if (kit_reload_requested_ && !snapshot_.handoff_ready && !launch_poll_) {
        kit_reload_requested_ = false;
        reload = true;
        break;
      }
      plays.swap(play_requests_);
      // Removal changes install records that Handoff reads, like preparation.
      if (!snapshot_.handoff_ready && !remove_requests_.empty() &&
          (prepare_requests_.empty() || PreparesHeldLocked() ||
           remove_requests_.front().order < prepare_order_.at(prepare_requests_.front().runtime_number))) {
        removals.push_back(std::move(remove_requests_.front()));
        remove_requests_.erase(remove_requests_.begin());
      }
      if (!snapshot_.handoff_ready) kept_deletes.swap(kept_delete_requests_);
      if (!snapshot_.handoff_ready && playden_removal_request_) {
        remove_playden = playden_removal_request_;
        playden_removal_request_.reset();
      }
      scans.swap(scan_requests_);
      if (!snapshot_.handoff_ready) trophy_loads.swap(trophy_load_requests_);
      // Maintenance changes the bottle and install record, like removal.
      if (!snapshot_.handoff_ready) maintenance.swap(maintenance_requests_);
      // A Home handoff writes into the bottle, like maintenance.
      if (!snapshot_.handoff_ready) home_handoffs.swap(home_handoff_requests_);
      // A relocation rewrites the install record, like maintenance.
      if (!snapshot_.handoff_ready) relocations.swap(relocation_requests_);
      // A pack check hashes for a while: it waits for a pending handoff too.
      if (!snapshot_.handoff_ready) publisher_requests.swap(publisher_requests_);
      poll = launch_poll_;
      cleanup = cleanup_requested_;
      cleanup_requested_ = false;
      // Sharing changes title folders, like maintenance.
      if (!snapshot_.handoff_ready) share_runtime = std::exchange(share_runtime_requested_, false);
      measure = measure_requested_;
      measure_requested_ = false;
      play_scan = std::exchange(play_scan_requested_, false);
      checks.swap(activity_requests_);
      names_changed = title_names_changed_ || installs_recheck_requested_;
      title_names_changed_ = false;
      if (std::exchange(store_publishers_changed_, false)) store_values = store_publishers_;
      if (std::exchange(store_drm_changed_, false)) store_drm_values = store_drm_;
      installs_recheck_requested_ = false;
      gone_changed = std::exchange(gone_installs_changed_, false);
      account_changed = steam_account_changed_;
      steam_account_changed_ = false;
      prepare_pending = !prepare_requests_.empty();
      dismissals.swap(prepared_dismissals_);
      clear_prepared = prepared_clear_requested_;
      prepared_clear_requested_ = false;
      if (config_.publisher_refresh && !snapshot_.handoff_ready && !launch_poll_ &&
          std::chrono::steady_clock::now() >= renew_check_at_) {
        renew_check = true;
        renew_check_at_ = std::chrono::steady_clock::now() + config_.publisher_renew_interval;
      }
      if (RegistrationCheckDueLocked()) {
        registration_check = true;
        registration_check_at_.reset();
      }
    }
    if (suggestion_shown && composition) RecordShownSuggestion(*composition);
    // Work that may hand a game the Steam session (OnlineSessionStep) reads it now, before the hold: the session
    // store takes the hold under its own lock, and a sign-in in progress holds that lock. Wiped after the batch.
    struct ForgetOnlineSession {
      RuntimeHost* host;
      ~ForgetOnlineSession() {
        if (host->batch_online_session_) steam::ZeroizeSecret(host->batch_online_session_->refresh_token);
        host->batch_online_session_.reset();
        host->batch_online_session_loaded_ = false;
      }
    } forget_online_session{this};
    if (composition && config_.online_session &&
        (account_changed || prepare_pending || !plays.empty() || !maintenance.empty() || !relocations.empty() ||
         !home_handoffs.empty())) {
      batch_online_session_ = config_.online_session();
      batch_online_session_loaded_ = true;
    }
    const auto batch_hold = hold();
    if (private_ready && (clear_prepared || !dismissals.empty())) {
      if (clear_prepared) prepared_history_.clear();
      for (const auto& dismissal : dismissals) std::erase(prepared_history_, dismissal);
      SavePreparedHistory();
      PublishPrepared(composition.get());
    }
    if (store_values && composition) RecordStorePublishers(*composition, *store_values);
    if (store_drm_values && composition) RecordStoreDrm(*composition, *store_drm_values);
    if (names_changed && composition) PublishInstalls(*composition);
    if (gone_changed && composition) PublishLeftoverTitles(*composition);
    if (account_changed && composition) SyncOnlineSessions(*composition, false);
    for (auto& request : publisher_requests) RunPublisherRequest(composition.get(), *request);
    publisher_requests.clear();
    if (renew_check && composition)
      for (const auto publisher : rt::kPublishers) RenewPublisher(*composition, publisher, false);
    for (const auto& [app, install_path] : scans) {
      const auto kit = composition && composition->kit
          ? rt::KitCapabilitiesFromManifest(composition->kit->capabilities, true) : rt::KitCapabilities{};
      auto programs = rt::ListGamePrograms(HostPath(install_path).string(), kit);
      Log("program scan app=" + std::to_string(app) + " programs=" + std::to_string(programs.size()));
      LogSteamStubPrograms(app, programs);
      Publish([&](RuntimeSnapshot& s) {
        auto& setup = s.game_setups[app];
        setup.programs = std::move(programs);
        setup.scanned = true;
      });
    }
    for (const auto app : checks) {
      // Unknown unless the console says otherwise; no runtime means unknown too.
      auto activity = rt::NativeActivity::kUnknown;
      if (composition) {
        activity = rt::NativeActivity::kStopped;
        for (const auto& record : composition->repository.Snapshot())
          if (record.runtime_number == app && !record.title_id.empty()) activity = composition->coordinator->Activity(record.title_id);
      }
      Publish([&](RuntimeSnapshot& s) { s.activity[app] = {activity, ++s.activity_serial}; });
    }
    if (measure && composition) {
      std::map<std::uint32_t, std::uint64_t> sizes;
      constexpr const char* kUsers = "/library/prefixes/game/drive_c/users";
      for (const auto& record : composition->repository.Snapshot())
        if (!record.data_root.empty()) sizes[record.runtime_number] = SizeTreeNoFollow(HostPath(record.data_root + kUsers).string());
      const auto kept = Snapshot().kept_bottles;
      for (const auto& bottle : kept)
        if (!sizes.count(bottle.runtime_number)) sizes[bottle.runtime_number] = SizeTreeNoFollow(HostPath(bottle.data_root + kUsers).string());
      Publish([&](RuntimeSnapshot& s) { s.save_bytes = std::move(sizes); });
    }
    if (play_scan && composition && ScanPlays(*composition)) CommitPlayHistory();
    if (cleanup && composition) {
      const auto kept = LeftoverRequests(*composition, true);
      const auto left = LeftoverRequests(*composition, false);
      Log("leftover requests cleanup kept=" + std::to_string(kept) + " remaining=" + std::to_string(left));
      Publish([&](RuntimeSnapshot& s) { s.leftover_requests = left; });
    }
    for (const auto& play : plays) {
      const auto app = play.app;
      if (composition) {
        RunPlay(*composition, app, play.setup_program, play.online, play.untested_seen);
        poll = true;
      } else {
        Publish([&](RuntimeSnapshot& s) {
          s.play_refusals[app] = s.reason.empty() ? "The runtime services are unavailable." : s.reason;
          s.play_refusals_for_player.erase(app);
          s.play_refusal_codes.erase(app);
          ++s.plays_handled;
        });
      }
    }
    {
      // A handoff that became ready during this pass waits for this batch's hold on the effective
      // UID (and its launch check expires): long work goes back to the queue, so the batch ends now.
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.handoff_ready) {
        trophy_load_requests_.insert(trophy_load_requests_.begin(), trophy_loads.begin(), trophy_loads.end());
        remove_requests_.insert(remove_requests_.begin(), removals.begin(), removals.end());
        kept_delete_requests_.insert(kept_delete_requests_.begin(), kept_deletes.begin(), kept_deletes.end());
        maintenance_requests_.insert(maintenance_requests_.begin(), maintenance.begin(), maintenance.end());
        home_handoff_requests_.insert(home_handoff_requests_.begin(), home_handoffs.begin(), home_handoffs.end());
        relocation_requests_.insert(relocation_requests_.begin(), relocations.begin(), relocations.end());
        if (share_runtime) share_runtime_requested_ = true;
        share_runtime = false;
        trophy_loads.clear();
        removals.clear();
        kept_deletes.clear();
        maintenance.clear();
        home_handoffs.clear();
        relocations.clear();
      }
    }
    for (const auto app : trophy_loads) {
      std::uint64_t active_steam_id = 0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) break;
        active_steam_id = steam_id_;
      }
      std::filesystem::path prefix;
      std::string language = "english";
      if (composition) {
        for (const auto& rec : composition->repository.Snapshot()) {
          if (rec.runtime_number == app && rec.install_id.rfind("steam-", 0) == 0) {
            prefix = HostPath(rec.data_root) / "library" / "prefixes" / "game";
            if (!rec.install_path.empty()) {
              if (const auto installed = installs::ReadInstallRecord(
                      (HostPath(rec.install_path) / installs::kInstallRecordName).string());
                  installed && !installed->language.empty()) {
                language = installed->language;
              }
            }
            break;
          }
        }
      }
      bool fetched_online = false;
      std::vector<rt::SteamTrophyEntry> list;
      if (config_.fetch_text) {
        std::string ferr;
        const auto url = rt::AchievementSchemaUrl(app, language);
        if (const auto body = config_.fetch_text(url, 2u * 1024u * 1024u, cancel_downloads_, &ferr)) {
          if (const auto parsed = rt::ParseAchievementSchemaJson(app, *body)) {
            fetched_online = true;
            if (!parsed->empty()) {
              if (!prefix.empty()) (void)rt::WriteAchievementMeta(prefix, *parsed);
              std::map<std::string, std::int64_t> unlocks;
              if (active_steam_id != 0) {
                std::string perr;
                const std::string prof_url = "https://steamcommunity.com/profiles/" + std::to_string(active_steam_id) +
                                             "/stats/appid/" + std::to_string(app) + "/achievements";
                if (const auto html = config_.fetch_text(prof_url, 2u * 1024u * 1024u, cancel_downloads_, &perr)) {
                  unlocks = rt::ParseSteamCommunityUnlocksHtml(*html);
                }
              }
              if (!prefix.empty()) {
                for (const auto& [api, ts] : rt::ReadOfflineGbeUnlocks(prefix, app)) {
                  if (ts > 0 && unlocks.find(api) == unlocks.end()) unlocks[api] = ts;
                }
              }
              list = rt::BuildSteamTrophySet(*parsed, unlocks);
            }
          }
        }
      }
      if (!fetched_online && !prefix.empty()) {
        list = rt::LoadCachedTrophiesForPrefix(prefix, app);
      }
      const bool ok = fetched_online || !list.empty();
      Publish([app, ok, result = std::move(list)](RuntimeSnapshot& s) mutable {
        if (ok) {
          s.trophies[app] = std::move(result);
          s.trophies_failed.erase(app);
        } else {
          s.trophies_failed.insert(app);
        }
        ++s.trophies_serial;
      });
    }
    for (const auto& request : removals) {
      const auto app = request.app;
      const auto delete_saves = request.delete_saves;
      if (request.leftover) {
        const auto& title = request.leftover->title.title_id;
        Publish([&](RuntimeSnapshot& s) {
          std::erase(s.queued_leftover_deletes, title);
          s.deleting_leftover_title = title;
          s.leftover_delete_failures.erase(title);
        });
        const auto refusal = composition ? RunDeleteLeftover(*composition, *request.leftover)
                                         : "The runtime services are unavailable.";
        if (composition) {
          PublishLeftoverTitles(*composition);
          KeepUnrecordedBottles(*composition);
        }
        ClearWork();
        Publish([&](RuntimeSnapshot& s) {
          s.deleting_leftover_title.reset();
          s.deleting_leftover_step.clear();
          if (!refusal.empty()) s.leftover_delete_failures[title] = refusal;
          ++s.leftover_deletes_handled;
        });
        runtime_sweep_due_ = true;
        continue;
      }
      std::string refusal;
      if (!composition) {
        const auto current = Snapshot();
        refusal = current.reason.empty() ? "The runtime services are unavailable." : current.reason;
      } else {
        Publish([&](RuntimeSnapshot& s) { s.removing_app = app; s.removal_failures.erase(app); });
        refusal = RunRemove(*composition, app, delete_saves);
        PublishKeptBottles(*composition);
        PublishLeftoverTitles(*composition);
      }
      Log("remove result app=" + std::to_string(app) + " " + (refusal.empty() ? "removed" : refusal));
      runtime_sweep_due_ = true;
      if (refusal.empty() && std::erase_if(prepared_history_, [app](const PreparedGame& entry) { return entry.runtime_number == app; })) {
        SavePreparedHistory();
        PublishPrepared(composition.get());
      }
      ClearWork();
      Publish([&](RuntimeSnapshot& s) {
        s.removing_app.reset();
        if (refusal.empty()) s.removal_failures.erase(app);
        else s.removal_failures[app] = refusal;
        ++s.removals_handled;
      });
    }
    if (remove_playden) {
      Publish([](RuntimeSnapshot& s) { s.removing_playden = true; s.playden_removal.reset(); });
      PlaydenRemovalOutcome outcome;
      if (composition) outcome = RunRemovePlayden(*composition, *remove_playden);
      else outcome.message = Snapshot().reason.empty() ? "The runtime services are unavailable." : Snapshot().reason;
      ClearWork();
      Publish([&](RuntimeSnapshot& s) {
        s.removing_playden = false;
        s.playden_removal = outcome;
        ++s.playden_removals_handled;
      });
    }
    for (const auto app : kept_deletes) {
      Publish([&](RuntimeSnapshot& s) {
        std::erase(s.queued_kept_deletes, app);
        s.deleting_kept = app;
      });
      const auto refusal = composition ? DeleteKept(*composition, app) : std::string("The runtime services are unavailable.");
      Log("kept bottle delete app=" + std::to_string(app) + " " + (refusal.empty() ? "deleted" : refusal));
      if (composition) PublishKeptBottles(*composition);
      Publish([&](RuntimeSnapshot& s) {
        s.deleting_kept.reset();
        if (refusal.empty()) {
          s.kept_delete_failures.erase(app);
        } else {
          s.removal_failures[app] = refusal;
          s.kept_delete_failures[app] = refusal;
        }
      });
    }
    for (const auto& [app, action] : maintenance) {
      bool ok = false;
      RedistWorkScope redist(redist_work_, true);  // the player asked for it
      const auto message = composition ? RunMaintenance(*composition, app, action, &ok)
                                       : std::string("The runtime services are unavailable.");
      Log("maintenance app=" + std::to_string(app) + " action=" + std::to_string(static_cast<int>(action)) +
          " ok=" + std::to_string(ok) + " " + message);
      ClearWork();
      Publish([&](RuntimeSnapshot& s) {
        s.maintenance[app] = {action, false, ok, message};
        ++s.maintenance_handled;
      });
      runtime_sweep_due_ = true;
    }
    if (share_runtime) {
      bool ok = false;
      const auto message = composition ? ShareRuntimes(*composition, &ok)
                                       : std::string("The runtime services are unavailable.");
      Log("runtime share ok=" + std::to_string(ok) + " " + message);
      ClearWork();
      Publish([&](RuntimeSnapshot& s) {
        s.sharing_runtime = false;
        s.runtime_share_ok = ok;
        s.runtime_share_message = message;
        ++s.runtime_shares_handled;
      });
    }
    for (const auto app : home_handoffs) {
      if (composition) HomeHandoff(*composition, app);
      Publish([](RuntimeSnapshot& s) { ++s.home_handoffs_handled; });
    }
    for (const auto& pending : relocations) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending->abandoned) continue;
        pending->started = true;
      }
      published_.notify_all();
      RuntimeRelocationResult result;
      if (!composition) {
        result.outcome = RuntimeRelocationResult::Outcome::kBusy;
        const auto current = Snapshot();
        result.message = current.reason.empty() ? "The runtime services are unavailable." : current.reason;
      } else {
        result = RunRelocate(*composition, pending->request);
      }
      ClearWork();
      Log("relocate result app=" + std::to_string(pending->request.runtime_number) + " outcome=" +
          std::to_string(static_cast<int>(result.outcome)) + (result.prepare_again ? " prepare-again" : "") +
          (result.message.empty() ? std::string() : " " + result.message));
      {
        std::lock_guard<std::mutex> lock(mutex_);
        pending->result = std::move(result);
      }
      published_.notify_all();
    }
    if (poll && composition) {
      const bool again = PollLaunch(*composition);
      std::lock_guard<std::mutex> lock(mutex_);
      launch_poll_ = again;
    }
    // What the player asked for goes first: one game of the drive update, only when nothing else waits.
    if (composition) {
      bool step = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        step = drive_updates_pending_ && !stopping_ && !launch_poll_ && !snapshot_.handoff_ready && !PreparesHeldLocked() &&
               prepare_requests_.empty() && play_requests_.empty() && maintenance_requests_.empty() &&
               remove_requests_.empty() && relocation_requests_.empty() &&
               std::chrono::steady_clock::now() >= drive_update_not_before_;
      }
      if (step) RunDriveUpdateStep(*composition);
    }
    // After the work that may leave a game's emulator waiting (the drive update, a program run that ended): with the
    // account known, those games get their Steam files. Not while a handoff is pending, like maintenance.
    {
      bool catch_up = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        catch_up = steam_catch_up_due_ && steam_id_ != 0 && !snapshot_.handoff_ready && !stopping_;
        if (catch_up) steam_catch_up_due_ = false;
      }
      // Without the services (no state root, records unreadable) nothing waits: the flag goes all the same.
      if (catch_up && composition) CatchUpSteamworks(*composition);
    }
    if (registration_check && composition) CheckWaitingRegistrations(*composition);
    // One preparation per pass, taken from the front of the queue only as it starts, so PrepareNext
    // reorders everything not started yet. A handoff that became ready during this pass reads install
    // records on the application thread, and a quit to Home holds the queue: the queue waits for both.
    std::optional<RuntimePrepareRequest> next;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      // A preparation that came after this batch read the Steam session waits for the next batch.
      if (!prepare_requests_.empty() && !snapshot_.handoff_ready && !PreparesHeldLocked() && !stopping_ &&
          (batch_online_session_loaded_ || !composition || !config_.online_session) &&
          (remove_requests_.empty() ||
           prepare_order_.at(prepare_requests_.front().runtime_number) < remove_requests_.front().order)) {
        next = std::move(prepare_requests_.front());
        prepare_requests_.erase(prepare_requests_.begin());
        prepare_order_.erase(next->runtime_number);
        auto& queued = snapshot_.queued_prepares;
        queued.erase(std::remove(queued.begin(), queued.end(), next->runtime_number), queued.end());
        if (composition) {
          snapshot_.preparing_app = next->runtime_number;
          snapshot_.refusals.erase(next->runtime_number);
        }
        ++snapshot_.revision;
      }
    }
    if (next) {
      published_.notify_all();
      const auto& request = *next;
      std::string refusal;
      bool awaiting = false;
      if (!composition) {
        const auto current = Snapshot();
        refusal = current.reason.empty() ? "The runtime services are unavailable." : current.reason;
      } else {
        RedistWorkScope redist(redist_work_, true);  // Prepare, Update and Recreate: the player asked for them
        refusal = RunPrepare(*composition, request, &awaiting);
        // A resumed publication of a moved game may have been the last the 0.6 move waited for.
        FinishGamesMove(*composition);
        // The first start of a publisher game is from Home, outside Play: it needs the credential too.
        if (refusal.empty() && awaiting)
          for (const auto& record : composition->repository.Snapshot())
            if (record.runtime_number == request.runtime_number) PlacePublisherCredentialForHome(*composition, record);
        // A game prepared again gets back the saves it kept when it was uninstalled,
        // before it can first be started (from Home, while it waits for registration).
        if (refusal.empty()) refusal = RestoreKeptSaves(*composition, request.runtime_number);
        // Settings saved while the game was being prepared (after its profile was written) reach
        // the title as soon as it is ready; the check at startup ran before that.
        if (refusal.empty() && !awaiting)
          for (const auto& record : composition->repository.Snapshot()) {
            if (record.runtime_number != request.runtime_number) continue;
            bool published = false;
            const auto refused = RepublishSettings(*composition, record, &published);
            if (published || !refused.empty())
              Log("prepared settings app=" + std::to_string(record.runtime_number) + " " + (refused.empty() ? "applied" : refused));
          }
      }
      runtime_sweep_due_ = true;
      Log("prepare result app=" + std::to_string(request.runtime_number) + " " +
          (!refusal.empty() ? refusal : awaiting ? "awaiting registration" : "ready"));
      // Only a preparation that ends Ready is listed as done; one still waiting for the PS5 is listed
      // once a later check finds the title registered.
      if (composition && refusal.empty() && !awaiting) {
        prepared_history_.push_back({request.runtime_number, config_.unix_time()});
        SavePreparedHistory();
      }
      if (composition) {
        const auto leftovers = LeftoverRequests(*composition, false);
        Publish([&](RuntimeSnapshot& s) { s.leftover_requests = leftovers; });
      }
      ClearWork();
      // Listed as done as it leaves preparing_app (PublishPrepared leaves out the game being prepared).
      auto prepared = composition ? ListPrepared(composition.get()) : std::vector<PreparedGame>{};
      Publish([&](RuntimeSnapshot& s) {
        s.preparing_app.reset();
        ++s.prepares_handled;
        if (refusal.empty()) s.refusals.erase(request.runtime_number);
        else s.refusals[request.runtime_number] = refusal;
        if (composition) s.prepared = std::move(prepared);
      });
    }
    // Once the batch's work is done, never while a title is being staged: a shared runtime folder no title names goes.
    if (composition && std::exchange(runtime_sweep_due_, false)) SweepRuntimes(*composition);
    ScheduleRegistrationCheck(composition.get());
  }
  // Playden quits for a start from Home: what that start will lack is said before the app goes.
  if (const auto report_app = [this] {
        std::lock_guard<std::mutex> lock(mutex_);
        return report_home_start_;
      }();
      composition && report_app != 0) {
    const auto report_hold = hold();
    ReportHomeStarts(*composition, report_app);
  }
  {
    std::lock_guard<std::mutex> lock(launch_mutex_);
    launch_ = nullptr;
    launch_composition_ = nullptr;
  }
  ShareNumbers(nullptr);
  composition.reset();
  Publish([&](RuntimeSnapshot& s) {
    s.status = reload ? RuntimeHostStatus::kStarting : RuntimeHostStatus::kStopped;
    // Refused for want of a kit: the services starting again with one answer anew.
    if (reload) {
      s.refusals.clear();
      s.play_refusals.clear();
      s.play_refusals_for_player.clear();
      s.play_refusal_codes.clear();
    }
  });
  return reload;
}

}  // namespace playden::homebrew
