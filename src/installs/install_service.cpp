#include "installs/install_service.h"
#include "platform/usb_mount.h"
#include "steam/install_volumes.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <set>
#include <string_view>

namespace playden::installs {
using steam::DownloadEstimate;
using steam::kInstallSpaceMargin;
using steam::PendingInstallBytes;
using steam::QueryVolumeSpace;
using steam::VolumeSpaceSupported;

namespace {
bool ValidVolumeId(std::string_view id);
}  // namespace

std::vector<InstallRequest> ParseInstallRequests(const std::string& text) {
  std::vector<InstallRequest> requests;
  std::string_view remaining(text);
  while (!remaining.empty() && requests.size() < 64) {
    const auto newline = remaining.find('\n');
    auto line = remaining.substr(0, newline);
    remaining = newline == std::string_view::npos ? std::string_view{} : remaining.substr(newline + 1);
    bool malformed = false;
    // The next word; a quoted one runs to its closing quote and must be followed by a space or the end.
    const auto token = [&line, &malformed]() {
      const auto first = line.find_first_not_of(" \t\r\v\f");
      if (first == std::string_view::npos) { line = {}; return std::string_view{}; }
      line.remove_prefix(first);
      if (line.front() == '"') {
        const auto close = line.find('"', 1);
        if (close == std::string_view::npos || close == 1) { malformed = true; line = {}; return std::string_view{}; }
        const auto word = line.substr(1, close - 1);
        line.remove_prefix(close + 1);
        if (!line.empty() && line.find_first_of(" \t\r\v\f") != 0) malformed = true;
        return word;
      }
      const auto end = line.find_first_of(" \t\r\v\f");
      const auto word = line.substr(0, end);
      line = end == std::string_view::npos ? std::string_view{} : line.substr(end);
      return word;
    };
    auto id = token();
    if (id.empty()) continue;
    InstallRequest request;
    if (id == "import") {
      request.action = InstallRequest::Action::kImport;
      request.volume = std::string(token());
      request.folder = std::string(token());
      request.program = std::string(token());
      if (malformed || request.volume.empty() || request.folder.empty() || request.program.empty() || !token().empty() ||
          malformed)
        continue;
      requests.push_back(std::move(request));
      continue;
    }
    if (id == "copy") {
      // copy local-<uuid> [volume]
      request.action = InstallRequest::Action::kCopy;
      const auto game = ParseKey(token());
      request.volume = std::string(token());
      if (malformed || !game || game->store != Store::kLocal || !token().empty() || malformed) continue;
      request.game = *game;
      requests.push_back(std::move(request));
      continue;
    }
    if (id == "move") {
      // move local-<uuid>: a drop-folder game into Playden's games folder on the console storage;
      // move <app id> <volume>: an installed game to another drive
      request.action = InstallRequest::Action::kMove;
      const auto game = ParseKey(token());
      request.volume = std::string(token());
      if (malformed || !game || !token().empty() || malformed) continue;
      if (game->store == Store::kLocal ? !request.volume.empty() : !ValidVolumeId(request.volume)) continue;
      request.game = *game;
      requests.push_back(std::move(request));
      continue;
    }
    if (id == "uninstall" || id == "cancel") {
      request.action = id == "uninstall" ? InstallRequest::Action::kUninstall : InstallRequest::Action::kCancel;
      id = token();
    }
    if (malformed || id.empty() || !token().empty() || malformed) continue;
    if (id.rfind("gog-", 0) == 0 || id.rfind("epic-", 0) == 0 || id.rfind("ea-", 0) == 0) {
      // A GOG, Epic or EA game by its key: install, uninstall or cancel, as a Steam game.
      const auto game = ParseKey(id);
      if (!game || (game->store != Store::kGog && game->store != Store::kEpic && game->store != Store::kEa)) continue;
      request.game = *game;
      requests.push_back(std::move(request));
      continue;
    }
    if (id.rfind("local-", 0) == 0) {
      // Imported games have no download to cancel.
      const auto game = ParseKey(id);
      if (!game || game->store != Store::kLocal || request.action == InstallRequest::Action::kCancel) continue;
      request.game = *game;
      requests.push_back(std::move(request));
      continue;
    }
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), request.app);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() || request.app == 0) continue;
    request.game = GameId::Steam(request.app);
    requests.push_back(std::move(request));
  }
  return requests;
}

namespace {
// Every install Completed would list, newest first, without the `kMaxCompleted` cap.
std::vector<CompletedDownload> AllCompletedDownloads(const std::vector<InstalledGame>& installed,
                                                     const std::vector<std::pair<GameId, std::int64_t>>& dismissed,
                                                     std::int64_t now) {
  std::vector<CompletedDownload> completed;
  for (const auto& game : installed) {
    if (game.finished_at <= 0 || game.finished_at > now || now - game.finished_at > kCompletedDays * 24 * 60 * 60) continue;
    if (std::find(dismissed.begin(), dismissed.end(), std::make_pair(game.id, game.finished_at)) != dismissed.end()) continue;
    completed.push_back({game.id, game.install_bytes, game.volume_id, game.finished_at, game.update_bytes, game.updated});
  }
  std::stable_sort(completed.begin(), completed.end(), [](const CompletedDownload& left, const CompletedDownload& right) {
    return left.finished_at > right.finished_at;
  });
  return completed;
}
}  // namespace

std::vector<CompletedDownload> CompletedDownloads(const std::vector<InstalledGame>& installed,
                                                  const std::vector<std::pair<GameId, std::int64_t>>& dismissed,
                                                  std::int64_t now) {
  auto completed = AllCompletedDownloads(installed, dismissed, now);
  if (completed.size() > kMaxCompleted) completed.resize(kMaxCompleted);
  return completed;
}

namespace {
std::int64_t RateNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

constexpr const char* kRecord = kInstallRecordName;
constexpr const char* kJournal = ".playden-download";
constexpr const char* kRegistry = ".playden-games";
constexpr const char* kMoveJournal = ".playden-copy";  // stores::local::kCopyJournalDir
constexpr const char* kDefaultVolume = ".playden-default-volume";
constexpr const char* kDismissed = ".playden-downloads-dismissed";
constexpr const char* kVolumeUnavailable = "The game's storage is not available.";
constexpr const char* kQueueFull = "The Queue is full. Try again later.";
constexpr const char* kInterrupted = "Interrupted. Resume to continue.";
constexpr const char* kOldVolumeUnavailable = "The game's old drive is not connected. Connect it, then Resume to delete the old folder.";
constexpr const char* kRegistryNotSaved = "Playden couldn't save the move on console storage. It tries again shortly.";

// An update on disk that is putting its files in place: the game can't run until it finishes.
bool UpdateLocked(const std::string& root) {
  const auto state = ReadUpdateState(root);
  return state && state->phase != UpdatePhase::kStaging;
}
// What Downloads says while a job waits to try again, when its runner says nothing.
constexpr const char* kWaiting = "Waiting. It tries again by itself.";

bool Exists(const std::string& path) {
  struct stat info {};
  return stat(path.c_str(), &info) == 0;
}

// The install record is written when an install finishes, so its time is the finish time.
std::int64_t RecordTime(const std::string& path) {
  struct stat info {};
  return stat(path.c_str(), &info) == 0 ? static_cast<std::int64_t>(info.st_mtime) : 0;
}

std::int64_t WallNow() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::uint64_t RecordedBytes(const std::string& record_path) {
  FILE* file = std::fopen(record_path.c_str(), "r");
  if (!file) return 0;
  char text[4096] = {};
  const auto read = std::fread(text, 1, sizeof(text) - 1, file);
  std::fclose(file);
  const std::string_view view(text, read);
  const auto key = view.find("\"install_bytes\":");
  if (key == std::string_view::npos) return 0;
  const char* begin = view.data() + key + std::strlen("\"install_bytes\":");
  std::uint64_t value = 0;
  std::from_chars(begin, view.data() + view.size(), value);
  return value;
}

// Volume ids are short identifiers written into the registry; anything else is refused.
bool ValidVolumeId(std::string_view id) {
  if (id.empty() || id.size() > 32) return false;
  for (const char value : id)
    if (!((value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') || value == '-' || value == '_')) return false;
  return true;
}

// An install option value kept in the registry: short, printable ASCII without spaces, tabs or "=".
bool ValidOptionValue(std::string_view value) {
  if (value.size() > 64) return false;
  for (const char c : value)
    if (c <= ' ' || c > '~' || c == '=') return false;
  return true;
}

// Past this a job's excluded DLC would not fit a registry line (Scan), and the game would be lost with its line.
constexpr std::size_t kMaxRegisteredDlc = 1000;
// A Workshop job's items turned off: the cap the bottle's saved choice keeps (steam::kWorkshopMaxItems, which
// WriteWorkshopOff refuses past). IDs of up to 20 digits with a comma fit the 32 KiB line Scan reads. A Workshop job
// carries no DLC. A longer choice is refused (Update), never cut: the IDs cut would download.
constexpr std::size_t kMaxRegisteredWorkshopOff = 1000;
constexpr const char* kTooManyWorkshopOff = "Playden can keep at most 1,000 Workshop items turned off.";

// A job's options as the registry keeps them. Excluded DLC are sorted and unique, and only valid IDs of the game's own
// store other than the game itself stay: a DLC is always in its game's store.
InstallOptions Registrable(InstallOptions options, const GameId& game) {
  if (!ValidOptionValue(options.language)) options.language.clear();
  if (!ValidOptionValue(options.branch)) options.branch.clear();
  auto& excluded = options.excluded_dlc;
  excluded.erase(std::remove_if(excluded.begin(), excluded.end(),
                                [&game](const GameId& dlc) { return !dlc.valid() || dlc.store != game.store || dlc == game; }),
                 excluded.end());
  std::sort(excluded.begin(), excluded.end());
  excluded.erase(std::unique(excluded.begin(), excluded.end()), excluded.end());
  if (excluded.size() > kMaxRegisteredDlc) excluded.resize(kMaxRegisteredDlc);
  // Workshop items: Steam games only, and nothing about DLC.
  if (options.workshop && !game.steam_app()) options.workshop = false;
  if (!options.workshop) options.workshop_all = false;
  if (!options.workshop || options.workshop_all) options.workshop_off.reset();
  if (options.workshop) {
    options.excluded_dlc.clear();
    options.dlc_choice = false;
  }
  // A language change: Epic (#1484) and EA games only, with the language it changes to.
  if ((game.store != Store::kEpic && game.store != Store::kEa) || options.language.empty() || options.workshop)
    options.language_choice = false;
  // Steam's CEG DRM: Steam games only, not with a Workshop items job (which leaves the game's files alone).
  if (options.workshop || !game.steam_app()) options.restore_drm_programs = false;
  if (auto& off = options.workshop_off) {
    off->erase(std::remove(off->begin(), off->end(), 0u), off->end());
    std::sort(off->begin(), off->end());
    off->erase(std::unique(off->begin(), off->end()), off->end());
    // Only a damaged registry line gets here (Update refuses one): the choice saved in the bottle holds instead.
    if (off->size() > kMaxRegisteredWorkshopOff) options.workshop_off.reset();
  }
  return options;
}

struct RegistryEntry {
  GameId id;
  std::string volume_id;
  std::uint64_t install_bytes = 0;
  bool queued = false;  // written for a job in Downloads: "<id>\t<volume>\t0"
  bool paused = false;  // "<id>\t<volume>\t0\tpaused": the player paused it, or it failed
  bool removing = false;  // "<id>\t<volume>\t<install bytes>\tremoving": uninstalled, folder not deleted yet
  bool update = false;    // "<id>\t<volume>\t<install bytes>\tupdate": installed, with an update job
  // "<id>\t<volume>\t<install bytes>\tmove=<to>\tfrom=<from>": installed on <volume>, with a move job from
  // <from> to <to>; once <volume> is <to>, only the old folder is left to delete.
  std::string move_to;
  std::string move_from;
  InstallOptions options;  // a job's "lang=<code>", "branch=<name>", "nodlc=<app>,<app>", "dlcset", "workshop", "wsoff=" and "wsall" fields
  std::optional<std::uint64_t> estimated_bytes;  // a job's "est=<bytes>": what it reserves on its drive
  std::int64_t finished_at = 0;  // "finished=<unix seconds>": a moved game's install time, older than its record
  std::string also_on;  // not stored: another USB drive holding the same folder (FollowUsbDrives)
};

// One line per game: "<key>" (legacy, primary volume) or "<key>\t<volume id>\t<install bytes>",
// followed by "\tpaused" for a job that should wait for Resume after a restart, or "\tremoving" for
// an uninstall whose folder is not deleted yet, or "\tupdate" for an installed game with an update job
// (then "\tpaused" is the update's), or "\tmove=<volume>\tfrom=<volume>" for one with a move job, then a job's install options as "\tlang=<code>",
// "\tbranch=<name>" and "\tnodlc=<key>,<key>" (none: the defaults; each DLC's ToKey: a Steam app ID, "gog-<id>"), "\tdlcset" for an update that changes the game's DLC
// (InstallOptions::dlc_choice; an older Playden skips it and updates with the record's DLC), "\tlangset" for an update that
// installs an Epic or EA game in its "lang=" language (InstallOptions::language_choice; an older Playden skips it and updates in
// the record's language), "\tworkshop" for an update of the game's
// Workshop items only, with "\twsoff=<id>,<id>" (possibly empty) when it carries the player's choice (InstallOptions::workshop,
// workshop_off; an older Playden skips both and updates the game), or "\twsall" for one with every item on (InstallOptions::
// workshop_all; an older Playden keeps the saved choice), "\tdrmexe" for an update that downloads the DRM programs again
// (InstallOptions::restore_drm_programs; an older Playden runs a plain update), its estimate as "\test=<bytes>", and "\tfinished=<unix seconds>" for a moved game's install time. Fields
// after the install bytes may come in any order, and
// unknown ones are skipped. The key is ToKey: a Steam game's app ID, "gog-<id>" for a GOG game, "local-<uuid>" for an
// imported game.
std::optional<RegistryEntry> ParseRegistryLine(std::string_view line) {
  RegistryEntry entry;
  const auto first_tab = line.find('\t');
  const auto id = ParseKey(line.substr(0, first_tab));
  if (!id) return std::nullopt;
  entry.id = *id;
  if (first_tab == std::string_view::npos) return entry;
  const auto rest = line.substr(first_tab + 1);
  const auto second_tab = rest.find('\t');
  const auto volume = rest.substr(0, second_tab);
  if (!ValidVolumeId(volume)) return std::nullopt;
  entry.volume_id = std::string(volume);
  if (second_tab != std::string_view::npos) {
    auto fields = rest.substr(second_tab + 1);
    const auto third_tab = fields.find('\t');
    const auto bytes = fields.substr(0, third_tab);
    std::from_chars(bytes.data(), bytes.data() + bytes.size(), entry.install_bytes);
    entry.queued = entry.install_bytes == 0;
    fields = third_tab == std::string_view::npos ? std::string_view{} : fields.substr(third_tab + 1);
    while (!fields.empty()) {
      const auto tab = fields.find('\t');
      const auto field = fields.substr(0, tab);
      fields = tab == std::string_view::npos ? std::string_view{} : fields.substr(tab + 1);
      constexpr std::string_view kLanguage = "lang=", kBranch = "branch=", kMove = "move=", kFrom = "from=",
                                 kFinished = "finished=", kNoDlc = "nodlc=", kEstimate = "est=", kWorkshopOff = "wsoff=";
      if (field == "paused") entry.paused = true;
      else if (field.substr(0, kMove.size()) == kMove && ValidVolumeId(field.substr(kMove.size())))
        entry.move_to = std::string(field.substr(kMove.size()));
      else if (field.substr(0, kFrom.size()) == kFrom && ValidVolumeId(field.substr(kFrom.size())))
        entry.move_from = std::string(field.substr(kFrom.size()));
      else if (field == "removing") entry.removing = true;
      else if (field == "update") entry.update = true;
      else if (field == "dlcset") entry.options.dlc_choice = true;
      else if (field == "langset") entry.options.language_choice = true;
      else if (field == "workshop") entry.options.workshop = true;
      else if (field == "wsall") entry.options.workshop_all = true;
      else if (field == "drmexe") entry.options.restore_drm_programs = true;
      else if (field.substr(0, kWorkshopOff.size()) == kWorkshopOff) {
        auto& off = entry.options.workshop_off.emplace();
        for (auto list = field.substr(kWorkshopOff.size()); !list.empty();) {
          const auto comma = list.find(',');
          const auto text = list.substr(0, comma);
          list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
          // An entry that isn't a canonical item ID is skipped, and the rest of the line stays.
          std::uint64_t item = 0;
          const auto parsed = std::from_chars(text.data(), text.data() + text.size(), item);
          if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && item != 0 && text[0] != '0')
            off.push_back(item);
        }
      }
      else if (field.substr(0, kLanguage.size()) == kLanguage) entry.options.language = std::string(field.substr(kLanguage.size()));
      else if (field.substr(0, kBranch.size()) == kBranch) entry.options.branch = std::string(field.substr(kBranch.size()));
      else if (field.substr(0, kEstimate.size()) == kEstimate) {
        const auto text = field.substr(kEstimate.size());
        std::uint64_t bytes = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), bytes);
        if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()) entry.estimated_bytes = bytes;
      }
      else if (field.substr(0, kNoDlc.size()) == kNoDlc) {
        for (auto list = field.substr(kNoDlc.size()); !list.empty();) {
          const auto comma = list.find(',');
          const auto text = list.substr(0, comma);
          list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
          // An entry that isn't a canonical key is skipped, and the rest of the line stays.
          if (const auto dlc = ParseKey(text)) entry.options.excluded_dlc.push_back(*dlc);
        }
      }
      else if (field.substr(0, kFinished.size()) == kFinished) {
        const auto value = field.substr(kFinished.size());
        std::int64_t time = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), time);
        if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() && time > 0) entry.finished_at = time;
      }
    }
    entry.options = Registrable(std::move(entry.options), entry.id);
  }
  return entry;
}

}  // namespace

InstallService::InstallService(InstallRunner& steam, std::string games_root)
    : InstallService(Runners{{Store::kSteam, &steam}},
                     std::vector<InstallVolume>{{kPrimaryVolumeId, "Console storage", std::move(games_root), true}}) {}

InstallService::InstallService(InstallRunner& steam, std::vector<InstallVolume> volumes)
    : InstallService(Runners{{Store::kSteam, &steam}}, std::move(volumes)) {}

InstallService::InstallService(Runners runners, std::vector<InstallVolume> volumes)
    : runners_(std::move(runners)), volumes_(std::move(volumes)) {
  if (volumes_.empty()) volumes_.push_back({kPrimaryVolumeId, "Console storage", "games", true});
  volumes_.front().available = true;
  default_volume_id_ = volumes_.front().id;
  Scan();
  worker_ = std::thread([this] { Run(); });
}

InstallService::~InstallService() { Shutdown(); }

InstallRunner* InstallService::RunnerFor(Store store) const {
  const auto found = runners_.find(store);
  return found == runners_.end() ? nullptr : found->second;
}

void InstallService::ClearWait(Job& job) {
  if (job.waiting) job.view.failure.clear();
  job.waiting = false;
  job.not_before = {};
  job.retry_delay = std::chrono::milliseconds{0};
}

void InstallService::RetryWaiting(Store store) {
  std::lock_guard<std::mutex> lock(mutex_);
  bool woken = false;
  for (auto& job : jobs_)
    if (job.waiting && job.view.id.store == store && job.view.state == InstallJobState::kQueued) {
      // What Downloads says while it waits stays until the job runs.
      job.not_before = {};
      job.retry_delay = std::chrono::milliseconds{0};
      woken = true;
    }
  if (woken) wake_.notify_all();
}

void InstallService::SetRetryDelays(std::chrono::milliseconds first, std::chrono::milliseconds most) {
  std::lock_guard<std::mutex> lock(mutex_);
  first_retry_ = first;
  most_retry_ = std::max(first, most);
}

const InstallVolume* InstallService::FindVolume(const std::string& id) const {
  for (const auto& volume : volumes_)
    if (volume.id == id) return &volume;
  return nullptr;
}

std::string InstallService::RootOn(const std::string& volume_id, GameId id) const {
  const auto* volume = FindVolume(volume_id);
  return volume && id.valid() ? volume->games_root + "/" + ToKey(id) : std::string();
}

std::string InstallService::LockedRootFor(GameId id) const {
  for (const auto& job : jobs_)
    if (job.view.id == id) return RootOn(job.view.volume_id, id);
  for (const auto& game : installed_)
    if (game.id == id) return RootOn(game.volume_id, id);
  return RootOn(default_volume_id_, id);
}

std::string InstallService::RootFor(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  return LockedRootFor(id);
}

namespace {
// The console can mount USB drives the other way round, or on another port, so a line's USB volume is only the
// mount the game had: its folder says where it is now. Returns whether a line changed. Only an available USB
// volume counts, and a game on console storage or an M.2 drive never follows. Two drives holding the same folder
// can't be told apart: the recorded one stays, and a game that isn't there stays where it is too.
bool FollowUsbDrives(std::vector<RegistryEntry>& entries, const std::vector<InstallVolume>& volumes) {
  std::vector<const InstallVolume*> usb;
  for (const auto& volume : volumes)
    if (platform::IsUsbVolumeId(volume.id) && volume.available) usb.push_back(&volume);
  if (usb.empty()) return false;
  const auto holders = [&usb](GameId id, const char* inside, const std::string& except = {}) {
    std::vector<std::string> found;
    for (const auto* volume : usb) {
      if (volume->id == except) continue;
      auto path = volume->games_root + "/" + ToKey(id);
      if (inside) path += std::string("/") + inside;
      if (Exists(path)) found.push_back(volume->id);
    }
    return found;
  };
  const auto contains = [](const std::vector<std::string>& list, const std::string& id) {
    return std::find(list.begin(), list.end(), id) != list.end();
  };
  bool changed = false;
  for (auto& entry : entries) {
    if (!entry.move_to.empty()) {
      const auto to = entry.move_to;
      const auto from = entry.move_from.empty() ? entry.volume_id : entry.move_from;
      if (!platform::IsUsbVolumeId(to) && !platform::IsUsbVolumeId(from)) continue;
      auto new_to = to, new_from = from;
      // The copy holds the journal until the old folder is gone: that drive is the destination.
      const auto journals = platform::IsUsbVolumeId(to) ? holders(entry.id, kMoveJournal) : std::vector<std::string>{};
      const bool journal_known = journals.size() == 1;
      if (journal_known) new_to = journals.front();
      // No journal, and the game was already on its destination: the move ended, only its line is left.
      if (journals.empty() && entry.volume_id == to && platform::IsUsbVolumeId(to) && !contains(holders(entry.id, kRecord), to)) {
        const auto records = holders(entry.id, kRecord);
        if (records.size() == 1) {
          entry.volume_id = records.front();
          entry.move_to.clear();
          entry.move_from.clear();
          changed = true;
        }
        continue;
      }
      // Past the switch with no journal, the old folder is simply gone: nothing to find.
      if (platform::IsUsbVolumeId(from) && (journal_known || entry.volume_id != to)) {
        const auto left = holders(entry.id, nullptr, journal_known ? new_to : std::string());
        if (!contains(left, from) || new_to == from) {
          if (left.size() == 1) {
            new_from = left.front();
            // Nothing copied yet, and the game is now on the drive it was going to.
            if (!journal_known && new_from == to) new_to = from;
          } else if (new_to == from) {
            new_from = to;  // the old folder's drive isn't connected
          }
        }
      }
      if (new_to == to && new_from == from) continue;
      entry.volume_id = entry.volume_id == to ? new_to : new_from;
      entry.move_to = new_to;
      entry.move_from = new_from;
      changed = true;
      continue;
    }
    if (!platform::IsUsbVolumeId(entry.volume_id)) continue;
    const auto present = [&](const std::string& except) {
      auto found = holders(entry.id, kRecord, except);
      for (auto& other : holders(entry.id, kJournal, except))
        if (!contains(found, other)) found.push_back(std::move(other));
      if (entry.removing)
        for (auto& other : holders(entry.id, nullptr, except))
          if (!contains(found, other)) found.push_back(std::move(other));
      return found;
    };
    const auto everywhere = present({});
    if (contains(everywhere, entry.volume_id)) {
      if (const auto others = present(entry.volume_id); !others.empty()) entry.also_on = others.front();
    } else if (everywhere.size() == 1) {
      entry.volume_id = everywhere.front();
      changed = true;
    }
  }
  return changed;
}
}  // namespace

// The primary volume keeps a registry of app IDs Playden manages and the volume of each;
// directory listing is avoided because the console's readdir did not return entries reliably.
void InstallService::Scan() {
  const auto& primary = volumes_.front().games_root;
  std::vector<RegistryEntry> entries;
  std::size_t skipped = 0;
  FILE* registry = std::fopen((primary + "/" + kRegistry).c_str(), "r");
  const int open_error = registry ? 0 : errno;
  if (registry) {
    // A job's excluded DLC makes for long lines: kMaxRegisteredDlc entries fit, GOG and Epic keys too ("gog-" and up
    // to 20 digits, or "epic-" and 32 hex digits, with a comma: up to 38 bytes each). Not on the stack: it is small on
    // the console. Builds before GOG DLC read 16 KiB and parse "nodlc=" as Steam app IDs: they skip a "gog-<id>" or
    // "epic-<id>" entry (that update then keeps the record's DLC), and builds before Epic read 32 KiB, dropping an Epic
    // game's line with more than about 850 excluded DLC.
    std::vector<char> buffer(64 * 1024);
    char* const line = buffer.data();
    while (std::fgets(line, static_cast<int>(buffer.size()), registry) && entries.size() < kMaxRegistryEntries) {
      const auto length = std::strcspn(line, "\r\n");
      // A line longer than the buffer isn't one Playden wrote: it and its remainder are skipped.
      if (line[length] == '\0' && length == buffer.size() - 1) {
        int rest = 0;
        while ((rest = std::fgetc(registry)) != EOF && rest != '\n') {}
        ++skipped;
        continue;
      }
      auto entry = ParseRegistryLine(std::string_view(line, length));
      if (!entry) {
        ++skipped;
        continue;
      }
      if (entry->volume_id.empty()) entry->volume_id = volumes_.front().id;
      if (std::none_of(entries.begin(), entries.end(), [&](const RegistryEntry& other) { return other.id == entry->id; }))
        entries.push_back(std::move(*entry));
    }
    std::fclose(registry);
  }
  // An empty or zero-filled registry (a crash before it reached the disk) names no game: the log says so, as
  // nothing else does.
  scan_summary_ = registry ? "registry games=" + std::to_string(entries.size()) + " skipped=" + std::to_string(skipped)
                           : "registry " + std::string(open_error == ENOENT ? "missing" : "unreadable errno=" +
                                                                                     std::to_string(open_error));
  const bool followed = FollowUsbDrives(entries, volumes_);
  if (FILE* file = std::fopen((primary + "/" + kDefaultVolume).c_str(), "r")) {
    char line[64] = {};
    if (std::fgets(line, sizeof(line), file)) {
      const std::string id(line, std::strcspn(line, "\r\n"));
      if (const auto* volume = FindVolume(id); volume && volume->available) default_volume_id_ = id;
    }
    std::fclose(file);
  }
  // A move comes back with its game: queued, or paused when the player paused it or it failed. One whose
  // title may already name the copy (its switch marker), or that only has the old folder left to delete,
  // must finish: it runs by itself and can't be canceled.
  const auto restore_move = [this](const RegistryEntry& entry) {
    if (entry.move_to.empty() || entry.move_to == entry.move_from || jobs_.size() >= kMaxJobs) return;
    Job job;
    job.view.id = entry.id;
    job.view.kind = InstallJobKind::kMove;
    job.view.volume_id = entry.move_to;
    job.view.from_volume_id = entry.move_from.empty() ? entry.volume_id : entry.move_from;
    // A line that doesn't say where the game came from, once it is at its destination, has no old folder to
    // delete: the folder it names is the game's.
    if (job.view.from_volume_id == job.view.volume_id) return;
    // A destination that isn't there can't show whether the title already names the copy: the move stays
    // locked until the drive is back and the job has run again, or until the caller has checked the title
    // (ReleaseUnreachableMove).
    const auto* to = FindVolume(entry.move_to);
    job.view.locked = entry.volume_id == entry.move_to || !to || !to->available ||
                      Exists(RootOn(entry.move_to, entry.id) + "/" + kMoveSwitchName);
    if (job.view.locked || !entry.paused) {
      job.view.state = InstallJobState::kQueued;
    } else {
      job.view.state = InstallJobState::kPaused;
      job.view.failure = kInterrupted;
    }
    jobs_.push_back(job);
  };
  for (auto& entry : entries) {
    const auto* volume = FindVolume(entry.volume_id);
    // A move that deleted the old folder before the registry named the copy: the game plays from the copy
    // (complete, with its title following it or its journal gone), and the move only finishes.
    if (!entry.move_to.empty() && entry.move_to != entry.volume_id && volume && volume->available &&
        !Exists(RootOn(entry.volume_id, entry.id) + "/" + kRecord)) {
      const auto* to = FindVolume(entry.move_to);
      const auto copy = RootOn(entry.move_to, entry.id);
      if (to && to->available && Exists(copy + "/" + kRecord) &&
          (Exists(copy + "/" + kMoveSwitchName) || !Exists(copy + "/" + kMoveJournal))) {
        if (entry.move_from.empty()) entry.move_from = entry.volume_id;
        entry.volume_id = entry.move_to;
        volume = to;
      }
    }
    if (entry.removing) {
      // An uninstall Playden stopped before the folder was gone carries on; one on an absent
      // drive waits for the drive.
      InstalledGame game{entry.id, entry.install_bytes, RootOn(entry.volume_id, entry.id), entry.volume_id,
                         volume && volume->available};
      uninstalling_.push_back(game);
      if (game.available) removals_.push_back({entry.id.store, game.root, std::nullopt, game});
      continue;
    }
    if (!volume || !volume->available) {
      // Keep games on an absent drive listed so they come back when it does.
      installed_.push_back({entry.id, entry.install_bytes, RootOn(entry.volume_id, entry.id), entry.volume_id, false,
                            entry.finished_at});
      installed_.back().finished_kept = entry.finished_at > 0;
      restore_move(entry);
      continue;
    }
    const auto root = RootOn(entry.volume_id, entry.id);
    // An update in progress is read first: its game stays installed, and its job comes back.
    const auto update = Exists(root + "/" + kRecord) ? ReadUpdateState(root) : std::nullopt;
    if (Exists(root + "/" + kRecord)) {
      // A moved game's install time is the registry's: its record is the copy's.
      installed_.push_back({entry.id, RecordedBytes(root + "/" + kRecord), root, entry.volume_id, true,
                            entry.finished_at > 0 ? entry.finished_at : RecordTime(root + "/" + kRecord),
                            ReadInstallRecord(root + "/" + kRecord)});
      installed_.back().finished_kept = entry.finished_at > 0;
      installed_.back().also_on = entry.also_on;
      if (!entry.move_to.empty()) {
        restore_move(entry);
      } else if ((update || entry.update) && jobs_.size() < kMaxJobs) {
        Job job;
        job.view.id = entry.id;
        job.view.kind = InstallJobKind::kUpdate;
        job.view.volume_id = entry.volume_id;
        job.estimated_bytes = job.view.estimated_bytes = entry.estimated_bytes;
        // The registry keeps what the player chose; what it doesn't say, the update on disk was for.
        job.options = entry.options;
        if (update) {
          if (job.options.language.empty()) job.options.language = update->language;
          if (job.options.branch.empty()) job.options.branch = update->branch;
        }
        job.options = Registrable(job.options, job.view.id);
        job.view.dlc_change = job.options.dlc_choice;
        job.view.program_restore = job.options.restore_drm_programs;
        job.view.workshop_change = job.options.workshop;
        job.view.locked = update && update->phase != UpdatePhase::kStaging;
        if (job.view.locked || (entry.update && !entry.paused)) {
          // One putting its files in place finishes by itself: the game can't run until it does.
          job.view.state = InstallJobState::kQueued;
        } else {
          job.view.state = InstallJobState::kPaused;
          job.view.failure = kInterrupted;
        }
        jobs_.push_back(job);
      }
    } else if ((Exists(root + "/" + kJournal) || entry.queued) && jobs_.size() < kMaxJobs) {
      // A job that failed or waited before writing anything (no journal yet) stays in
      // Downloads too, so a failure while Steam connects doesn't lose the queued game. A job that
      // was queued or downloading when Playden stopped (a game started, or Playden restarted)
      // carries on by itself; one the player paused, or that failed, waits for Resume.
      Job job;
      job.view.id = entry.id;
      if (entry.queued && !entry.paused) {
        job.view.state = InstallJobState::kQueued;
      } else {
        job.view.state = InstallJobState::kPaused;
        job.view.failure = kInterrupted;
      }
      job.view.volume_id = entry.volume_id;
      job.estimated_bytes = job.view.estimated_bytes = entry.estimated_bytes;
      job.options = entry.options;
      jobs_.push_back(job);
    } else if (entry.install_bytes > 0) {
      // The drive is there but the game's folder isn't (moved aside or renamed): keep the game
      // listed as unavailable, so it comes back with its folder instead of being forgotten at
      // the next save.
      installed_.push_back({entry.id, entry.install_bytes, root, entry.volume_id, false});
      restore_move(entry);
    }
  }
  std::sort(installed_.begin(), installed_.end(),
            [](const InstalledGame& left, const InstalledGame& right) { return left.id < right.id; });
  // "<key>\t<finish time>" per finished download the player took off Completed.
  if (FILE* file = std::fopen((primary + "/" + kDismissed).c_str(), "r")) {
    char line[128];
    while (std::fgets(line, sizeof(line), file) && dismissed_.size() < kMaxRegistryEntries) {
      const std::string_view text(line, std::strcspn(line, "\r\n"));
      const auto tab = text.find('\t');
      if (tab == std::string_view::npos) continue;
      const auto id = ParseKey(text.substr(0, tab));
      const auto time = text.substr(tab + 1);
      long long finished = 0;
      const auto parsed = std::from_chars(time.data(), time.data() + time.size(), finished);
      if (id && parsed.ec == std::errc{} && parsed.ptr == time.data() + time.size() && finished > 0)
        dismissed_.emplace_back(*id, static_cast<std::int64_t>(finished));
    }
    std::fclose(file);
  }
  // Saved now: anything that acts on these folders reads the volumes from here on.
  if (followed) SaveRegistry();
  ++revision_;
}

bool InstallService::SaveRegistry() {
  if (!default_volume_saved_) SaveDefaultVolume();
  const auto& primary = volumes_.front().games_root;
  mkdir(primary.c_str(), 0777);
  const auto path = primary + "/" + kRegistry;
  const auto temporary = path + ".tmp";
  FILE* registry = std::fopen(temporary.c_str(), "w");
  if (!registry) return false;
  const auto job_fields = [](const Job& job) {
    const bool waits = job.view.state == InstallJobState::kPaused || job.view.state == InstallJobState::kFailed;
    std::string fields = waits ? "\tpaused" : "";
    if (!job.options.language.empty()) fields += "\tlang=" + job.options.language;
    if (!job.options.branch.empty()) fields += "\tbranch=" + job.options.branch;
    for (std::size_t index = 0; index < job.options.excluded_dlc.size(); ++index)
      fields += (index ? "," : "\tnodlc=") + ToKey(job.options.excluded_dlc[index]);
    // Also with nothing left out: turning every DLC on is a choice too.
    if (job.view.kind == InstallJobKind::kUpdate && job.options.dlc_choice) fields += "\tdlcset";
    if (job.view.kind == InstallJobKind::kUpdate && job.options.restore_drm_programs) fields += "\tdrmexe";
    if (job.view.kind == InstallJobKind::kUpdate && job.options.language_choice) fields += "\tlangset";
    if (job.view.kind == InstallJobKind::kUpdate && job.options.workshop) {
      fields += "\tworkshop";
      if (job.options.workshop_all) fields += "\twsall";
      if (const auto& off = job.options.workshop_off) {
        fields += "\twsoff=";
        for (std::size_t index = 0; index < off->size(); ++index) fields += (index ? "," : "") + std::to_string((*off)[index]);
      }
    }
    if (job.view.kind != InstallJobKind::kMove && job.estimated_bytes) fields += "\test=" + std::to_string(*job.estimated_bytes);
    return fields;
  };
  // An update job rides on its game's line, which stays an installed game's line for older versions.
  for (const auto& game : installed_) {
    std::string fields;
    for (const auto& job : jobs_) {
      if (job.view.id != game.id || job.dropped) continue;
      if (job.view.kind == InstallJobKind::kUpdate) fields = "\tupdate" + job_fields(job);
      if (job.view.kind == InstallJobKind::kMove)
        fields = "\tmove=" + job.view.volume_id + "\tfrom=" + job.view.from_volume_id + job_fields(job);
    }
    if (game.finished_kept && game.finished_at > 0) fields += "\tfinished=" + std::to_string(game.finished_at);
    std::fprintf(registry, "%s\t%s\t%llu%s\n", ToKey(game.id).c_str(), game.volume_id.c_str(),
                 static_cast<unsigned long long>(game.install_bytes), fields.c_str());
  }
  for (const auto& job : jobs_) {
    if (job.view.kind != InstallJobKind::kInstall || job.dropped) continue;
    std::fprintf(registry, "%s\t%s\t0%s\n", ToKey(job.view.id).c_str(), job.view.volume_id.c_str(),
                 job_fields(job).c_str());
  }
  for (const auto& game : uninstalling_)
    std::fprintf(registry, "%s\t%s\t%llu\tremoving\n", ToKey(game.id).c_str(), game.volume_id.c_str(),
                 static_cast<unsigned long long>(game.install_bytes));
  bool saved = std::fflush(registry) == 0 && !std::ferror(registry) && ::fsync(::fileno(registry)) == 0;
  saved = std::fclose(registry) == 0 && saved;
  saved = saved && std::rename(temporary.c_str(), path.c_str()) == 0;
  if (!saved) {
    std::remove(temporary.c_str());
    return false;
  }
  const int folder = ::open(primary.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  saved = folder >= 0 && ::fsync(folder) == 0;
  if (folder >= 0) ::close(folder);
  return saved;
}

void InstallService::SaveDefaultVolume() {
  const auto& primary = volumes_.front().games_root;
  mkdir(primary.c_str(), 0777);
  const auto path = primary + "/" + kDefaultVolume;
  const auto temporary = path + ".tmp";
  FILE* file = std::fopen(temporary.c_str(), "w");
  // A full disk refuses the write; the choice still holds for this session and is saved again
  // with the registry.
  bool saved = file && std::fprintf(file, "%s\n", default_volume_id_.c_str()) > 0;
  if (file) saved = std::fclose(file) == 0 && saved;
  saved = saved && std::rename(temporary.c_str(), path.c_str()) == 0;
  if (!saved) std::remove(temporary.c_str());
  default_volume_saved_ = saved;
}

void InstallService::SaveDismissed() {
  // Only dismissals that still hide an install are kept.
  dismissed_.erase(std::remove_if(dismissed_.begin(), dismissed_.end(), [this](const std::pair<GameId, std::int64_t>& entry) {
    return std::none_of(installed_.begin(), installed_.end(), [&entry](const InstalledGame& game) {
      return game.id == entry.first && game.finished_at == entry.second;
    });
  }), dismissed_.end());
  const auto& primary = volumes_.front().games_root;
  mkdir(primary.c_str(), 0777);
  const auto path = primary + "/" + kDismissed;
  const auto temporary = path + ".tmp";
  FILE* file = std::fopen(temporary.c_str(), "w");
  if (!file) return;
  for (const auto& [id, finished] : dismissed_)
    std::fprintf(file, "%s\t%lld\n", ToKey(id).c_str(), static_cast<long long>(finished));
  if (std::fclose(file) == 0) std::rename(temporary.c_str(), path.c_str());
}

void InstallService::Dismiss(GameId id) {
  for (const auto& game : installed_) {
    if (game.id != id || game.finished_at <= 0) continue;
    const std::pair<GameId, std::int64_t> entry{id, game.finished_at};
    if (std::find(dismissed_.begin(), dismissed_.end(), entry) == dismissed_.end()) dismissed_.push_back(entry);
  }
}

void InstallService::DismissCompleted(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  Dismiss(id);
  SaveDismissed();
  ++revision_;
}

void InstallService::ClearCompleted() {
  std::lock_guard<std::mutex> lock(mutex_);
  // Every finished download, not only the `kMaxCompleted` the list shows: the older ones would
  // move up into the list.
  for (const auto& completed : AllCompletedDownloads(installed_, dismissed_, WallNow())) Dismiss(completed.id);
  SaveDismissed();
  ++revision_;
}

InstallService::Job* InstallService::Find(GameId id) {
  for (auto& job : jobs_)
    if (job.view.id == id) return &job;
  return nullptr;
}

void InstallService::Publish() {
  ++revision_;
  SaveRegistry();
}

void InstallService::Install(GameId id, std::optional<std::uint64_t> estimated_bytes, const std::string& volume_id,
                             const InstallOptions& options) {
  std::lock_guard<std::mutex> lock(mutex_);
  // Only a store with a runner installs.
  if (stopping_ || !id.valid() || !RunnerFor(id.store) || Find(id) || jobs_.size() >= kMaxJobs) return;
  if (std::any_of(installed_.begin(), installed_.end(), [id](const InstalledGame& game) { return game.id == id; })) return;
  // A game whose files are still being deleted can be installed again once they are gone.
  if (std::any_of(uninstalling_.begin(), uninstalling_.end(), [id](const InstalledGame& game) { return game.id == id; })) return;
  Job job;
  job.view.id = id;
  const auto& target = volume_id.empty() ? default_volume_id_ : volume_id;
  job.options = Registrable(options, id);
  Admit(job, target, estimated_bytes);
  jobs_.push_back(job);
  RunnerFor(id.store)->Queued(id);
  Publish();
  wake_.notify_all();
}

std::string InstallService::Update(GameId id, const InstallOptions& options, std::optional<std::uint64_t> estimated_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || !id.valid() || !RunnerFor(id.store)) return "Playden can't update this game now.";
  if (Find(id)) return "The game is already in the Queue.";
  const auto game = std::find_if(installed_.begin(), installed_.end(), [id](const InstalledGame& entry) { return entry.id == id; });
  if (game == installed_.end()) return "The game is not installed.";
  if (!game->available) return kVolumeUnavailable;
  if (jobs_.size() >= kMaxJobs) return kQueueFull;
  if (options.workshop && !id.steam_app()) return "Only Steam games have Workshop items.";
  if (options.workshop && options.workshop_off) {
    std::set<std::uint64_t> off(options.workshop_off->begin(), options.workshop_off->end());
    off.erase(0);
    if (off.size() > kMaxRegisteredWorkshopOff) return kTooManyWorkshopOff;
  }
  Job job;
  job.view.id = id;
  job.view.kind = InstallJobKind::kUpdate;
  // What the install record says, for what the player didn't choose.
  job.options = options;
  if (game->record) {
    if (job.options.language.empty()) job.options.language = game->record->language;
    if (job.options.branch.empty()) job.options.branch = game->record->branch;
  }
  job.options = Registrable(job.options, id);
  job.view.dlc_change = job.options.dlc_choice;
  job.view.program_restore = job.options.restore_drm_programs;
  job.view.workshop_change = job.options.workshop;
  // Workshop items go to the game's bottle, not its drive: nothing is reserved there. A plain update's estimate (its
  // changed files) is reserved but never refuses it up front: the player may start it anyway, and its download checks
  // the room it needs. A DLC or language change is refused as an install is.
  Admit(job, game->volume_id, job.options.workshop ? std::nullopt : estimated_bytes,
        job.options.dlc_choice || job.options.language_choice);
  jobs_.push_back(job);
  RunnerFor(id.store)->Queued(id);
  Publish();
  wake_.notify_all();
  return {};
}

std::string InstallService::SyncWorkshop(GameId id, std::optional<std::vector<std::uint64_t>> off, bool all) {
  InstallOptions options;
  options.workshop = true;
  options.workshop_all = all;
  if (!all) options.workshop_off = std::move(off);
  return Update(id, options);
}

// Held for its game: only the gate is asked next time, at Steam nothing. While the game runs it is asked again soon,
// so a game closed from Home lets the update go in place at once; while the console doesn't say (each question may
// take the gate's whole wait), the wait doubles as for Steam.
std::chrono::milliseconds InstallService::WaitForGame(const Job& job) const {
  if (!job.game_unknown) return first_retry_;
  return job.retry_delay.count() == 0 ? first_retry_ : std::min(job.retry_delay * 2, most_retry_);
}

void InstallService::SetApplyGate(std::function<ApplyAnswer(GameId)> may_apply) {
  std::lock_guard<std::mutex> lock(mutex_);
  apply_gate_ = std::move(may_apply);
}

ApplyAnswer InstallService::AskApplyGate(GameId id) {
  std::function<ApplyAnswer(GameId)> gate;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    gate = apply_gate_;
  }
  return gate ? gate(id) : ApplyAnswer::kApply;
}

// Locks the game before asking, so a launch that marks the game as starting and then checks Locked can't
// slip in between; a refusal gives the lock back unless the update stopped part way through applying.
ApplyAnswer InstallService::MayApply(GameId id) {
  bool was_locked = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* job = Find(id);
    if (!job) return ApplyAnswer::kUnknown;
    was_locked = job->view.locked;
    if (!job->view.locked) {
      job->view.locked = true;
      ++revision_;
    }
  }
  const auto answer = AskApplyGate(id);
  if (answer == ApplyAnswer::kApply) return answer;
  std::lock_guard<std::mutex> lock(mutex_);
  if (auto* job = Find(id); job && !was_locked) {
    job->view.locked = false;
    ++revision_;
  }
  return answer;
}

bool InstallService::Locked(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto* job = Find(id);
  if (job && job->view.kind == InstallJobKind::kMove) return job->view.locked || job->view.state == InstallJobState::kRunning;
  return job && job->view.kind == InstallJobKind::kUpdate && job->view.locked;
}

std::optional<std::uint64_t> InstallService::FreeBytes(const std::string& path) const {
  if (space_query_) return space_query_(path);
  const auto space = QueryVolumeSpace(path);
  return space ? std::optional<std::uint64_t>(space->free_bytes) : std::nullopt;
}

void InstallService::SetMoveRunner(MoveRunner* runner) {
  std::lock_guard<std::mutex> lock(mutex_);
  mover_ = runner;
  wake_.notify_all();
}

std::string InstallService::Move(GameId id, const std::string& volume_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || !mover_) return "Playden can't move games now.";
  const auto game = std::find_if(installed_.begin(), installed_.end(), [id](const InstalledGame& entry) { return entry.id == id; });
  if (game == installed_.end()) return "The game is not installed.";
  if (std::any_of(uninstalling_.begin(), uninstalling_.end(), [id](const InstalledGame& entry) { return entry.id == id; }))
    return "The game is being uninstalled.";
  if (Find(id)) return "The game is already in the Queue.";
  if (!game->available) return kVolumeUnavailable;
  const auto* volume = FindVolume(volume_id);
  if (!volume || !volume->available) return "The storage is disconnected.";
  if (game->volume_id == volume_id) return "The game is already on " + volume->label + ".";
  if (jobs_.size() >= kMaxJobs) return kQueueFull;
  // The whole game, less what other jobs still need there: the old folder stays until the copy is checked.
  const auto free = FreeBytes(volume->games_root);
  if (free) {
    auto available = *free;
    for (const auto& pending : jobs_) {
      if (pending.view.volume_id != volume_id || pending.cancel_requested || pending.dropped ||
          pending.view.state == InstallJobState::kFailed)
        continue;
      available -= std::min(available, PendingInstallBytes(pending.estimated_bytes, pending.view.held_bytes));
    }
    if (available < kInstallSpaceMargin || game->install_bytes > available - kInstallSpaceMargin)
      return "Not enough free space on " + volume->label + " for this game.";
  } else if (space_query_ || VolumeSpaceSupported()) {
    return "Free space is unavailable. Check the storage and try again.";
  }
  Job job;
  job.view.id = id;
  job.view.kind = InstallJobKind::kMove;
  job.view.volume_id = volume_id;
  job.view.from_volume_id = game->volume_id;
  job.view.total_bytes = game->install_bytes;
  job.estimated_bytes = job.view.estimated_bytes = game->install_bytes;
  jobs_.push_back(job);
  Publish();
  wake_.notify_all();
  return {};
}

// Sets the job's volume and estimate; a volume that is absent or short of space fails the job. With
// `refuse_short` false the estimate is reserved without refusing the job when it doesn't fit.
bool InstallService::Admit(Job& job, const std::string& target, std::optional<std::uint64_t> estimated_bytes,
                           bool refuse_short) {
  job.view.volume_id = target;
  job.estimated_bytes = job.view.estimated_bytes = estimated_bytes;
  const auto* volume = FindVolume(target);
  const auto space = volume && volume->available ? FreeBytes(volume->games_root) : std::nullopt;
  if (!volume || !volume->available) {
    job.view.state = InstallJobState::kFailed;
    job.view.failure = "The storage is disconnected.";
  } else if (!space) {
    if (space_query_ || VolumeSpaceSupported()) {
      job.view.state = InstallJobState::kFailed;
      job.view.failure = "Free space is unavailable. Check the storage and try again.";
    }
  } else {
    auto available = *space;
    // Free space already counts what other downloads have written; reserve only the rest.
    for (const auto& pending : jobs_) {
      if (pending.view.volume_id != target || pending.cancel_requested || pending.dropped ||
          pending.view.state == InstallJobState::kFailed) continue;
      const auto reserved = PendingInstallBytes(pending.estimated_bytes, pending.view.held_bytes);
      available -= std::min(available, reserved);
    }
    // Without `refuse_short` only a drive that is full already refuses: other jobs' reservations don't, so a batch of
    // updates started anyway is queued whole and each download checks its own room.
    const bool short_of_space =
        refuse_short ? available < kInstallSpaceMargin || estimated_bytes.value_or(0) > available - kInstallSpaceMargin
                     : *space < kInstallSpaceMargin;
    if (short_of_space) {
      job.view.state = InstallJobState::kFailed;
      job.view.failure = "Not enough free space after reserving space for other downloads.";
    }
  }
  return job.view.state != InstallJobState::kFailed;
}

void InstallService::Pause(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto* job = Find(id);
  if (!job || job->view.locked || job->dropped) return;
  if (active_ == id) active_cancel_.store(true);
  job->view.state = InstallJobState::kPaused;
  job->rate.Reset(); job->view.bytes_per_second.reset(); job->view.eta_seconds.reset(); job->view.server_name.clear();
  job->view.failure.clear();
  job->waiting = false;
  Publish();
  wake_.notify_all();
}

void InstallService::Resume(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto* job = Find(id);
  if (!job || job->dropped || job->view.state == InstallJobState::kRunning) return;
  // The player asks for it now: a job that waited to try again tries at once.
  ClearWait(*job);
  job->view.state = InstallJobState::kQueued;
  job->view.failure.clear();
  Publish();
  wake_.notify_all();
}

void InstallService::DownloadNow(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = std::find_if(jobs_.begin(), jobs_.end(), [id](const Job& job) { return job.view.id == id; });
  if (found == jobs_.end() || found->view.state == InstallJobState::kRunning || found->cancel_requested || found->dropped)
    return;
  Job job = *found;
  jobs_.erase(found);
  ClearWait(job);
  job.view.state = InstallJobState::kQueued;
  job.view.failure.clear();
  jobs_.push_front(job);
  // The running download stops and goes back in the queue right behind it, so it resumes next.
  if (active_ && *active_ != id) {
    const auto running = std::find_if(jobs_.begin(), jobs_.end(), [this](const Job& job) { return job.view.id == *active_; });
    // An update putting its files in place finishes first.
    if (running != jobs_.end() && !running->cancel_requested && !running->dropped && !running->view.locked) {
      Job stopped = *running;
      jobs_.erase(running);
      stopped.view.state = InstallJobState::kQueued;
      stopped.view.failure.clear();
      jobs_.insert(jobs_.begin() + 1, stopped);
      active_cancel_.store(true);
    }
  }
  Publish();
  wake_.notify_all();
}

void InstallService::MoveQueued(GameId id, bool up) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto movable = [this](const Job& job) {
    return job.view.state == InstallJobState::kQueued && !job.cancel_requested && active_ != job.view.id;
  };
  const auto found = std::find_if(jobs_.begin(), jobs_.end(), [id](const Job& job) { return job.view.id == id; });
  if (found == jobs_.end() || !movable(*found)) return;
  auto other = found;
  while (up ? other != jobs_.begin() : other + 1 != jobs_.end()) {
    if (up) --other; else ++other;
    if (!movable(*other)) continue;
    std::iter_swap(found, other);
    Publish();
    wake_.notify_all();
    return;
  }
}

void InstallService::ReleaseUnreachableMove(GameId id, const std::string& title_folder) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto* job = Find(id);
  if (!job || job->dropped || job->view.kind != InstallJobKind::kMove || !job->view.locked ||
      job->view.state != InstallJobState::kFailed)
    return;
  const auto* to = FindVolume(job->view.volume_id);
  if (to && to->available) return;
  // Still listed where it came from, its folder there: only then does the game play from it.
  const auto game = std::find_if(installed_.begin(), installed_.end(), [id](const InstalledGame& entry) { return entry.id == id; });
  if (game == installed_.end() || game->volume_id != job->view.from_volume_id || !game->available) return;
  if (!title_folder.empty() && title_folder != game->root) return;
  job->view.locked = false;
  Publish();
}

void InstallService::Cancel(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto* job = Find(id);
  // An update that is putting its files in place can't stop half way.
  if (!job || job->view.locked || job->dropped) return;
  if (job->view.kind == InstallJobKind::kMove) {
    // The game stays where it plays from: a move that has only the old folder left to delete is forgotten
    // (the switch marker locks one whose title may name the copy); otherwise its partial copy goes.
    const auto game = std::find_if(installed_.begin(), installed_.end(), [id](const InstalledGame& entry) { return entry.id == id; });
    const bool moved = game != installed_.end() && game->volume_id == job->view.volume_id;
    job->cancel_requested = !moved;
    if (active_ == id) {
      active_cancel_.store(true);
    } else {
      const auto* volume = FindVolume(job->view.volume_id);
      const auto root = !moved && volume && volume->available ? RootOn(job->view.volume_id, id) : std::string();
      auto from = RootOn(job->view.from_volume_id, id);
      jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [id](const Job& entry) { return entry.view.id == id; }),
                  jobs_.end());
      if (!root.empty()) QueueRemoval({id.store, root, std::nullopt, std::nullopt, false, true, std::move(from)});
    }
    Publish();
    wake_.notify_all();
    return;
  }
  job->cancel_requested = true;
  if (active_ == id) {
    active_cancel_.store(true);
  } else {
    const bool update = job->view.kind == InstallJobKind::kUpdate;
    // A Workshop job keeps nothing in the game's folder; what it downloaded the next one clears.
    const bool workshop = update && job->options.workshop;
    const auto* volume = FindVolume(job->view.volume_id);
    const auto root = volume && volume->available ? RootOn(job->view.volume_id, id) : std::string();
    jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [id](const Job& entry) { return entry.view.id == id; }),
                jobs_.end());
    // A canceled update deletes only its downloads.
    if (!root.empty() && !workshop) QueueRemoval({id.store, root, std::nullopt, std::nullopt, update});
  }
  Publish();
  wake_.notify_all();
}

void InstallService::Uninstall(GameId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = std::find_if(installed_.begin(), installed_.end(), [id](const InstalledGame& game) { return game.id == id; });
  if (found == installed_.end()) return;
  // Nothing can be deleted on an absent drive. A game whose folder is missing from a present
  // drive is only forgotten: whatever its path names now isn't this install, so nothing is removed.
  const auto* volume = FindVolume(found->volume_id);
  if (!found->available && (!volume || !volume->available)) return;
  // A moving game finishes or cancels its move first.
  if (const auto* job = Find(id); job && job->view.kind == InstallJobKind::kMove) return;
  const auto game = *found;
  installed_.erase(found);
  // Its update goes with it: a running one stops and is forgotten, and the uninstall deletes its files too.
  if (auto* update = Find(id)) {
    if (active_ == id) {
      update->dropped = true;
      active_cancel_.store(true);
    } else {
      jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [id](const Job& entry) { return entry.view.id == id; }),
                  jobs_.end());
    }
  }
  // Its runner still hears of a game whose folder is missing, to forget what it keeps of the game.
  if (game.available) QueueRemoval({id.store, RootOn(game.volume_id, id), std::nullopt, game});
  else QueueRemoval({id.store, {}, id, std::nullopt});
  Publish();
  wake_.notify_all();
}

bool InstallService::Adopt(GameId id, const std::string& volume_id, std::uint64_t install_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  return AdoptLocked(id, volume_id, install_bytes, true);
}

std::size_t InstallService::Recover(const std::vector<std::pair<GameId, std::string>>& titles) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t listed = 0;
  bool queued = false;
  for (const auto& title : titles) {
    const GameId id = title.first;
    const std::string& install_path = title.second;
    if (!id.valid() || install_path.empty() ||
        std::any_of(installed_.begin(), installed_.end(), [id](const InstalledGame& game) { return game.id == id; }))
      continue;
    // Only the folder Playden would list the game from: `<games root>/<key>` on a volume, never a folder the title
    // names somewhere else (a game imported in place).
    const auto volume = std::find_if(volumes_.begin(), volumes_.end(), [&](const InstallVolume& candidate) {
      return candidate.available && RootOn(candidate.id, id) == install_path;
    });
    if (volume == volumes_.end()) continue;
    const auto record = install_path + "/" + kRecord;
    if (!AdoptLocked(id, volume->id, Exists(record) ? RecordedBytes(record) : 0, false)) continue;
    ++listed;
    // An update on disk comes back as Scan brings it back: one putting its files in place finishes by itself, and the
    // game can't run until it does; one still downloading waits for Resume.
    const auto update = ReadUpdateState(install_path);
    if (update && jobs_.size() < kMaxJobs) {
      Job job;
      job.view.id = id;
      job.view.kind = InstallJobKind::kUpdate;
      job.view.volume_id = volume->id;
      job.options.language = update->language;
      job.options.branch = update->branch;
      job.options = Registrable(job.options, id);
      job.view.dlc_change = job.options.dlc_choice;
      job.view.program_restore = job.options.restore_drm_programs;
      job.view.locked = update->phase != UpdatePhase::kStaging;
      if (job.view.locked) {
        job.view.state = InstallJobState::kQueued;
        queued = true;
      } else {
        job.view.state = InstallJobState::kPaused;
        job.view.failure = kInterrupted;
      }
      jobs_.push_back(std::move(job));
    }
    if (log_) log_("registry recovered game=" + ToKey(id) + " volume=" + volume->id + (update ? " update=1" : ""));
  }
  // One save for them all: each is a synced write.
  if (listed) Publish();
  if (queued) wake_.notify_all();
  return listed;
}

std::vector<GameId> InstallService::Gone(const std::vector<std::pair<GameId, std::string>>& titles) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<GameId> gone;
  for (const auto& [id, install_path] : titles) {
    // A game listed as installed counts only while its folder is missing on a drive that is connected: the registry
    // keeps such a game listed as unavailable, so it comes back if the folder does. Not on USB, whose volume names a
    // port: another disk there doesn't have the game's folder, and the game's own disk may come back.
    if (!id.valid() || install_path.empty() || Find(id) ||
        std::any_of(installed_.begin(), installed_.end(), [id](const InstalledGame& game) {
          return game.id == id && (game.available || platform::IsUsbVolumeId(game.volume_id));
        }) ||
        std::any_of(uninstalling_.begin(), uninstalling_.end(), [id](const InstalledGame& game) { return game.id == id; }))
      continue;
    const bool on_volume = std::any_of(volumes_.begin(), volumes_.end(), [&](const InstallVolume& candidate) {
      return candidate.available && RootOn(candidate.id, id) == install_path;
    });
    if (!on_volume) continue;
    // Only a folder that is certainly not there: one left with files but no install record, or an error other than
    // "no such file", leaves the game alone.
    struct stat info {};
    if (lstat(install_path.c_str(), &info) == 0 || errno != ENOENT) continue;
    if (std::find(gone.begin(), gone.end(), id) == gone.end()) gone.push_back(id);
  }
  return gone;
}

void InstallService::SetLog(std::function<void(const std::string&)> log) {
  std::lock_guard<std::mutex> lock(mutex_);
  log_ = std::move(log);
  if (log_) log_(scan_summary_);
}

bool InstallService::AdoptLocked(GameId id, const std::string& volume_id, std::uint64_t install_bytes, bool publish) {
  if (std::any_of(installed_.begin(), installed_.end(), [id](const InstalledGame& game) { return game.id == id; }))
    return true;
  const auto* volume = FindVolume(volume_id);
  if (stopping_ || !id.valid() || !RunnerFor(id.store) || Find(id) || !volume || !volume->available) return false;
  if (std::any_of(uninstalling_.begin(), uninstalling_.end(), [id](const InstalledGame& game) { return game.id == id; }))
    return false;
  const auto root = RootOn(volume_id, id);
  if (!Exists(root + "/" + kRecord)) return false;
  installed_.push_back({id, install_bytes, root, volume_id, true, RecordTime(root + "/" + kRecord),
                        ReadInstallRecord(root + "/" + kRecord)});
  std::sort(installed_.begin(), installed_.end(),
            [](const InstalledGame& left, const InstalledGame& right) { return left.id < right.id; });
  if (publish) Publish();
  return true;
}

// Callers hold the lock. An uninstall does not wait for the running download, which can take
// hours: the download steps back into the queue, keeping its place, and carries on afterwards.
// Other removals (a canceled download's folder, a game to forget) wait for it.
void InstallService::QueueRemoval(Removal removal) {
  const bool uninstall = removal.game.has_value();
  if (uninstall) uninstalling_.push_back(*removal.game);
  removals_.push_back(std::move(removal));
  if (!uninstall || !active_) return;
  if (auto* running = Find(*active_); running && running->view.state == InstallJobState::kRunning &&
                                      !running->cancel_requested && !running->dropped) {
    running->view.state = InstallJobState::kQueued;
    running->rate.Reset(); running->view.bytes_per_second.reset(); running->view.eta_seconds.reset();
    running->view.server_name.clear();
    active_cancel_.store(true);
  }
}

std::vector<RemovalFailure> InstallService::TakeRemovalFailures() {
  std::lock_guard<std::mutex> lock(mutex_);
  return std::exchange(removal_failures_, {});
}

void InstallService::SetDefaultVolume(const std::string& volume_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto* volume = FindVolume(volume_id);
  if (!volume || !volume->available || volume_id == default_volume_id_) return;
  default_volume_id_ = volume_id;
  SaveDefaultVolume();
  ++revision_;
}

InstallSnapshot InstallService::Snapshot() {
  std::lock_guard<std::mutex> lock(mutex_);
  InstallSnapshot snapshot;
  const auto now = RateNowMs();
  for (auto& job : jobs_) {
    DownloadEstimate estimate;
    if (job.view.state == InstallJobState::kRunning)
      estimate = job.rate.Shown(now, job.view.done_bytes, job.view.total_bytes);
    if (job.view.bytes_per_second != estimate.bytes_per_second || job.view.eta_seconds != estimate.eta_seconds) {
      job.view.bytes_per_second = estimate.bytes_per_second; job.view.eta_seconds = estimate.eta_seconds;
      ++revision_; // Time-only telemetry changes do not write the install registry.
    }
  }
  snapshot.revision = revision_;
  for (const auto& job : jobs_)
    if (!job.dropped) snapshot.jobs.push_back(job.view);
  snapshot.installed = installed_;
  for (const auto& game : uninstalling_) snapshot.uninstalling.push_back(game.id);
  snapshot.completed = CompletedDownloads(installed_, dismissed_, WallNow());
  snapshot.volumes = volumes_;
  snapshot.default_volume_id = default_volume_id_;
  snapshot.default_volume_saved = default_volume_saved_;
  return snapshot;
}

void InstallService::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ && !worker_.joinable()) return;
    stopping_ = true;
    active_cancel_.store(true);
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
}

void InstallService::Run() {
  for (;;) {
    std::optional<GameId> next;
    InstallRunner* runner = nullptr;
    std::string next_root;
    std::string next_games_root;
    InstallOptions next_options;
    bool next_update = false;
    bool next_move = false, next_finishing = false;
    std::string next_from_root, next_volume;
    std::optional<Removal> removal;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      // The first queued job whose wait is over runs; jobs waiting to try again are skipped, and the
      // worker sleeps until the earliest of them or a request (Install, Pause, Resume, Cancel,
      // Shutdown) wakes it.
      for (;;) {
        if (stopping_) return;
        if (!removals_.empty()) break;
        const auto now = std::chrono::steady_clock::now();
        std::optional<std::chrono::steady_clock::time_point> earliest;
        bool ready = false;
        for (const auto& job : jobs_) {
          if (job.view.state != InstallJobState::kQueued) continue;
          if (job.view.kind == InstallJobKind::kMove && !mover_) continue;  // moves wait for their runner
          if (job.not_before <= now) { ready = true; break; }
          if (!earliest || job.not_before < *earliest) earliest = job.not_before;
        }
        if (ready) break;
        if (earliest) wake_.wait_until(lock, *earliest);
        else wake_.wait(lock);
      }
      if (!removals_.empty()) {
        removal = removals_.front();
        removals_.pop_front();
      } else {
        const auto now = std::chrono::steady_clock::now();
        for (auto& job : jobs_) {
          if (job.view.state != InstallJobState::kQueued || job.not_before > now) continue;
          const auto* volume = FindVolume(job.view.volume_id);
          if (job.view.kind == InstallJobKind::kMove) {
            if (!mover_) continue;
            const auto* from = FindVolume(job.view.from_volume_id);
            const auto game = std::find_if(installed_.begin(), installed_.end(),
                                           [&](const InstalledGame& entry) { return entry.id == job.view.id; });
            const bool finishing = game != installed_.end() && game->volume_id == job.view.volume_id;
            if (!volume || !volume->available || !from || !from->available) {
              job.view.state = InstallJobState::kFailed;
              job.view.failure = kVolumeUnavailable;
              // The game plays from its copy already: only the old folder waits for its drive, and Play doesn't.
              if (finishing) {
                job.view.locked = false;
                if (volume && volume->available) job.view.failure = kOldVolumeUnavailable;
              }
              Publish();
              continue;
            }
            job.view.state = InstallJobState::kRunning;
            if (job.waiting) { job.waiting = false; job.view.failure.clear(); }
            job.rate.Reset();
            job.view.bytes_per_second.reset(); job.view.eta_seconds.reset(); job.view.server_name.clear();
            job.view.step = InstallStep::kStarting;
            job.view.step_since = std::chrono::steady_clock::now();
            next = job.view.id;
            next_move = true;
            next_finishing = finishing;
            next_root = RootOn(job.view.volume_id, job.view.id);
            next_from_root = RootOn(job.view.from_volume_id, job.view.id);
            next_games_root = volume->games_root;
            next_volume = job.view.volume_id;
            active_ = next;
            active_cancel_.store(false);
            Publish();
            break;
          }
          runner = RunnerFor(job.view.id.store);
          if (!runner) {
            // A store without a runner can't install; its job in the registry waits as failed.
            job.view.state = InstallJobState::kFailed;
            job.view.failure = "This game can't be downloaded.";
            Publish();
            continue;
          }
          if (!volume || !volume->available) {
            job.view.state = InstallJobState::kFailed;
            job.view.failure = kVolumeUnavailable;
            Publish();
            continue;
          }
          job.view.state = InstallJobState::kRunning;
          // Trying again: what it said while it waited no longer applies.
          if (job.waiting) { job.waiting = false; job.view.failure.clear(); }
          job.rate.Reset();
          job.view.bytes_per_second.reset(); job.view.eta_seconds.reset(); job.view.server_name.clear();
          job.view.step = InstallStep::kStarting;
          job.view.step_since = std::chrono::steady_clock::now();
          job.view.checked_bytes = job.view.check_bytes = 0;
          next = job.view.id;
          next_root = RootOn(job.view.volume_id, job.view.id);
          next_games_root = volume->games_root;
          next_options = job.options;
          next_update = job.view.kind == InstallJobKind::kUpdate;
          active_ = next;
          active_cancel_.store(false);
          Publish();
          break;
        }
      }
    }
    if (removal) {
      std::string failure;
      MoveRunner* mover = nullptr;
      if (removal->move) {
        std::lock_guard<std::mutex> lock(mutex_);
        mover = mover_;
      }
      if (removal->move) {
        if (mover) mover->Discard(removal->from, removal->root);
      } else if (auto* remover = RunnerFor(removal->store)) {
        if (removal->forget) remover->Forget(*removal->forget);
        else if (removal->update) remover->DiscardUpdate(removal->root);
        else failure = remover->Remove(removal->root);
      } else if (removal->game) {
        failure = "Playden can't delete this game's files.";
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (const auto& game = removal->game) {
        uninstalling_.erase(std::remove_if(uninstalling_.begin(), uninstalling_.end(),
                                           [&](const InstalledGame& entry) { return entry.id == game->id; }),
                            uninstalling_.end());
        if (!failure.empty()) {
          // The folder keeps its install record until everything else is gone, so the game is
          // listed again and uninstalling it again tries again.
          if (!Find(game->id)) {
            installed_.push_back(*game);
            std::sort(installed_.begin(), installed_.end(),
                      [](const InstalledGame& left, const InstalledGame& right) { return left.id < right.id; });
          }
          removal_failures_.push_back({game->id, failure});
        }
      }
      Publish();
      continue;
    }
    if (!next) continue;
    if (next_move) {
      RunMove(*next, next_from_root, next_root, next_volume, next_finishing);
      continue;
    }

    // An update that waited for its game to close asks the gate first; the game still running, it waits
    // again without asking Steam anything.
    bool still_waiting = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (const auto* job = Find(*next); job && job->waiting_for_game) still_waiting = true;
    }
    if (const auto answer = still_waiting ? AskApplyGate(*next) : ApplyAnswer::kApply; answer != ApplyAnswer::kApply) {
      std::lock_guard<std::mutex> lock(mutex_);
      active_.reset();
      if (auto* job = Find(*next); job && job->view.state == InstallJobState::kRunning) {
        job->view.state = InstallJobState::kQueued;
        job->view.failure = InstallRunner::kWaitingForGame;
        job->waiting = true;
        job->game_unknown = answer == ApplyAnswer::kUnknown;
        job->retry_delay = WaitForGame(*job);
        job->not_before = std::chrono::steady_clock::now() + job->retry_delay;
      }
      Publish();
      continue;
    }

    // The volume's folder may have been made over FTP and not be writable by the app user.
    if (folder_check_) {
      const std::string unwritable = folder_check_(next_games_root);
      if (!unwritable.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        active_.reset();
        if (auto* job = Find(*next); job && job->view.state == InstallJobState::kRunning) {
          ClearWait(*job);
          job->view.state = InstallJobState::kFailed;
          job->view.failure = unwritable;
        }
        Publish();
        continue;
      }
    }

    // The least the run has reported: what earlier runs kept (a resumed download shows it before reaching the store),
    // or less once a new build drops it.
    std::optional<std::uint64_t> least_done;
    const auto progress = [this, runner, id = *next, &least_done](std::uint64_t done, std::uint64_t total,
                                                                  std::uint64_t held) {
      // On this worker, inside runner->Install.
      auto server = runner->DownloadServerName();
      std::lock_guard<std::mutex> lock(mutex_);
      if (auto* job = Find(id)) {
        if (job->view.step == InstallStep::kCheckingFiles) {
          job->view.checked_bytes = done;
          job->view.check_bytes = total;
          ++revision_;
          return;
        }
        // Under way, once it downloads more than it had: a later wait starts short again. A run that only shows what
        // it kept, or reports a step, and then can't reach the store waits longer each time (#1476).
        if (!least_done || done < *least_done) least_done = done;
        else if (done > *least_done) job->retry_delay = std::chrono::milliseconds{0};
        if (job->view.state == InstallJobState::kRunning) job->rate.Record(done, RateNowMs());
        job->view.done_bytes = done;
        job->view.total_bytes = total;
        job->view.held_bytes = held;
        if (job->view.state == InstallJobState::kRunning) job->view.server_name = std::move(server);
        ++revision_;  // progress only; the registry is unchanged
      }
    };
    const auto step = [this, id = *next](InstallStep step) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (auto* job = Find(id); job && job->view.step != step) {
        job->view.step = step;
        job->view.step_since = std::chrono::steady_clock::now();
        ++revision_;
      }
      // Reported before the update touches the game's files.
      if (auto* job = Find(id); job && step == InstallStep::kApplying &&
                                job->view.kind == InstallJobKind::kUpdate && !job->view.locked) {
        job->view.locked = true;
        ++revision_;
      }
      // A Workshop job holds the game only while an item folder changes (MayApply locked it for that): the step
      // it reports after the change lets the game run again.
      if (auto* job = Find(id); job && step != InstallStep::kApplying && job->view.kind == InstallJobKind::kUpdate &&
                                job->options.workshop && job->view.locked) {
        job->view.locked = false;
        ++revision_;
      }
    };
    bool held_for_game = false, game_unknown = false;
    const std::function<bool()> may_apply = [this, id = *next, &held_for_game, &game_unknown] {
      const auto answer = MayApply(id);
      held_for_game = answer != ApplyAnswer::kApply;
      game_unknown = answer == ApplyAnswer::kUnknown;
      return !held_for_game;
    };
    const auto result = next_update ? runner->Update(*next, next_root, next_options, active_cancel_, progress, step, may_apply)
                                    : runner->Install(*next, next_root, next_options, active_cancel_, progress, step);

    bool remove_files = false, discard_update = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      active_.reset();
      auto* job = Find(*next);
      const auto erase_job = [&] {
        jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [&](const Job& entry) { return entry.view.id == *next; }),
                    jobs_.end());
        job = nullptr;
      };
      // Whether the update on disk is putting its files in place, read while the job is not running.
      const bool locked_on_disk = next_update && UpdateLocked(next_root);
      const bool workshop = next_update && next_options.workshop;
      if (job && job->dropped) {
        // Uninstalled meanwhile: the uninstall deletes the files.
        erase_job();
      } else if (job && workshop && (result.ok || job->cancel_requested)) {
        // Workshop items only: the game's install, its record and its install time stay as they were, and it isn't
        // listed as updated. A cancel keeps the items already in place; the next job clears what this one left.
        erase_job();
      } else if (job && result.ok && next_update) {
        const auto downloaded = job->view.done_bytes;
        erase_job();
        for (auto& game : installed_) {
          if (game.id != *next) continue;
          game.install_bytes = result.install_bytes;
          game.finished_at = WallNow();
          game.finished_kept = false;
          game.update_bytes = downloaded;
          game.updated = true;
          game.record = ReadInstallRecord(next_root + "/" + kRecord);
        }
      } else if (job && job->cancel_requested && next_update && !locked_on_disk) {
        // The game stays as it was; only the update's downloads go.
        erase_job();
        discard_update = true;
      } else if (job && job->cancel_requested && next_update) {
        // Canceled too late: the update is putting its files in place and finishes first.
        job->cancel_requested = false;
        ClearWait(*job);
        job->view.state = InstallJobState::kQueued;
      } else if (job && result.ok) {
        // Installed, even when a cancel arrived meanwhile: it came too late (a copy may already have
        // deleted its source), so the game stays and can be uninstalled.
        const auto volume_id = job->view.volume_id;
        jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [&](const Job& entry) { return entry.view.id == *next; }),
                    jobs_.end());
        installed_.push_back({*next, result.install_bytes, next_root, volume_id, true, WallNow(),
                              ReadInstallRecord(next_root + "/" + kRecord)});
      } else if (job && job->cancel_requested) {
        jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [&](const Job& entry) { return entry.view.id == *next; }),
                    jobs_.end());
        remove_files = true;
      } else if (job && job->view.state == InstallJobState::kRunning && result.canceled && stopping_) {
        // Playden is closing: the download stays queued, so the next start carries on with it.
        job->view.state = InstallJobState::kQueued;
      } else if (job && job->view.state == InstallJobState::kRunning && !result.ok && !result.canceled && result.retry_later) {
        // A running game that held the update back is asked about before the next try.
        job->waiting_for_game = held_for_game;
        job->game_unknown = game_unknown;
        // Not yet (no sign-in, or the store is out of reach, as it often is for a moment after Playden
        // starts): the job keeps its place and tries again after a wait that doubles each time, while
        // the worker goes on with the other jobs.
        job->view.state = InstallJobState::kQueued;
        job->view.failure = result.waiting.empty() ? kWaiting : result.waiting;
        job->waiting = true;
        job->retry_delay = held_for_game ? WaitForGame(*job)
                         : job->retry_delay.count() == 0 ? first_retry_ : std::min(job->retry_delay * 2, most_retry_);
        job->not_before = std::chrono::steady_clock::now() + job->retry_delay;
        job->rate.Reset(); job->view.bytes_per_second.reset(); job->view.eta_seconds.reset(); job->view.server_name.clear();
      } else if (job && job->view.state == InstallJobState::kRunning) {
        // A Pause or Resume that arrived while the run was stopping already chose the state.
        ClearWait(*job);
        job->view.state = result.canceled ? InstallJobState::kPaused : InstallJobState::kFailed;
        job->view.failure = result.canceled ? std::string() : result.failure;
        // A pause can't leave the game half updated: putting the files in place carries on.
        if (locked_on_disk && result.canceled) job->view.state = InstallJobState::kQueued;
      }
      if (job && next_update) job->view.locked = locked_on_disk;
      if (job && !held_for_game) job->waiting_for_game = false;
      Publish();
    }
    if (remove_files) runner->Remove(next_root);
    if (discard_update) runner->DiscardUpdate(next_root);
  }
}

// A move canceled while it waited for the game's gate or the folder check, before any copy ran: it goes, and
// so does a copy left by an earlier run (the caller discards it once unlocked). False when there is none.
bool InstallService::DropCanceledMove(GameId id, const std::string& to) {
  const auto* job = Find(id);
  if (!job || !job->cancel_requested || Exists(to + "/" + kMoveSwitchName)) return false;
  jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [id](const Job& entry) { return entry.view.id == id; }), jobs_.end());
  return true;
}

// A move the worker took. Play waits from here (Locked: the job runs), and a game that runs or starts holds
// the move as it holds an update's apply, so its files don't change while they are copied.
void InstallService::RunMove(GameId id, const std::string& from, const std::string& to, const std::string& volume_id,
                             bool finishing) {
  MoveRunner* mover = nullptr;
  std::string games_root;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    mover = mover_;
    if (const auto* volume = FindVolume(volume_id)) games_root = volume->games_root;
    // Never a move onto the game's own folder: Finish would delete it.
    if (from == to) {
      active_.reset();
      if (auto* job = Find(id)) {
        ClearWait(*job);
        job->view.state = InstallJobState::kFailed;
        job->view.failure = "The game is already on this drive.";
        job->view.locked = false;
      }
      Publish();
      return;
    }
  }
  if (!finishing) {
    if (const auto answer = AskApplyGate(id); answer != ApplyAnswer::kApply) {
      std::unique_lock<std::mutex> lock(mutex_);
      active_.reset();
      if (DropCanceledMove(id, to)) {
        Publish();
        lock.unlock();
        mover->Discard(from, to);
        return;
      }
      if (auto* job = Find(id); job && job->view.state == InstallJobState::kRunning) {
        job->view.state = InstallJobState::kQueued;
        job->view.failure = InstallRunner::kWaitingForGame;
        job->waiting = true;
        job->game_unknown = answer == ApplyAnswer::kUnknown;
        job->retry_delay = WaitForGame(*job);
        job->not_before = std::chrono::steady_clock::now() + job->retry_delay;
      }
      Publish();
      return;
    }
    // The destination's folder may have been made over FTP and not be writable by the app user.
    if (const auto unwritable = folder_check_ ? folder_check_(games_root) : std::string(); !unwritable.empty()) {
      std::unique_lock<std::mutex> lock(mutex_);
      active_.reset();
      if (DropCanceledMove(id, to)) {
        Publish();
        lock.unlock();
        mover->Discard(from, to);
        return;
      }
      if (auto* job = Find(id); job && job->view.state == InstallJobState::kRunning) {
        ClearWait(*job);
        job->view.state = InstallJobState::kFailed;
        job->view.failure = unwritable;
      }
      Publish();
      return;
    }
  }
  const auto progress = [this, id](std::uint64_t done, std::uint64_t total, std::uint64_t held) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto* job = Find(id)) {
      job->retry_delay = std::chrono::milliseconds{0};
      if (job->view.state == InstallJobState::kRunning) job->rate.Record(done, RateNowMs());
      job->view.done_bytes = done;
      job->view.total_bytes = total;
      job->view.held_bytes = held;  // what the copy holds is no longer reserved
      ++revision_;
    }
  };
  const auto step = [this, id](InstallStep step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* job = Find(id);
    if (!job || job->view.step == step) return;
    job->view.step = step;
    job->view.step_since = std::chrono::steady_clock::now();
    job->view.checked_files = job->view.check_files = 0;
    // From the switch on the title may name the copy: the move can't stop half way.
    if (step == InstallStep::kSwitching && !job->view.locked) job->view.locked = true;
    ++revision_;
  };
  // A check of tens of thousands of files reports each one: the view changes once a percent, and at the end.
  const auto checked = [this, id](std::uint64_t done, std::uint64_t total) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* job = Find(id);
    if (!job) return;
    const auto percent = [](std::uint64_t value, std::uint64_t of) { return of == 0 ? 0 : value * 100 / of; };
    const bool changed = total != job->view.check_files || done == total ||
                         percent(done, total) != percent(job->view.checked_files, job->view.check_files);
    job->view.checked_files = done;
    job->view.check_files = total;
    if (changed) ++revision_;
  };
  InstallRunner::Result result;
  if (finishing) result.ok = true;
  else result = mover->Copy(id, from, to, volume_id, active_cancel_, progress, step, checked);

  bool discard = false, finish = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* job = Find(id);
    const bool switching = Exists(to + "/" + kMoveSwitchName);
    if (!job) {
      active_.reset();
    } else if (result.ok) {
      // The title follows the copy: the game is listed there from now on, and the move must finish.
      for (auto& game : installed_) {
        if (game.id != id) continue;
        game.volume_id = volume_id;
        game.root = to;
        game.available = true;
        if (!finishing) {
          if (result.install_bytes > 0) game.install_bytes = result.install_bytes;
          game.record = ReadInstallRecord(to + "/" + kRecord);
          // The copied record is newer, but the game was installed when it was: it keeps its time (Home's
          // Recently installed, Completed), and the registry keeps it from now on.
          if (game.finished_at > 0) {
            game.finished_kept = true;
          } else {
            // Its time unknown, the copy's stands for it: Completed doesn't list it for that.
            game.finished_at = RecordTime(to + "/" + kRecord);
            if (game.finished_at > 0) {
              dismissed_.emplace_back(id, game.finished_at);
              SaveDismissed();
            }
          }
        }
      }
      job->view.locked = true;
      job->cancel_requested = false;
      job->view.step = InstallStep::kDeletingOld;
      job->view.step_since = std::chrono::steady_clock::now();
      job->view.done_bytes = job->view.total_bytes;
      // The old folder goes only once the registry on the storage names the copy: a restart would
      // otherwise look for the game in a folder that is gone.
      finish = SaveRegistry();
      if (!finish) {
        active_.reset();
        job->view.state = InstallJobState::kQueued;
        job->view.failure = kRegistryNotSaved;
        job->waiting = true;
        job->retry_delay = job->retry_delay.count() == 0 ? first_retry_ : std::min(job->retry_delay * 2, most_retry_);
        job->not_before = std::chrono::steady_clock::now() + job->retry_delay;
      }
    } else if (job->cancel_requested && !switching) {
      jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [id](const Job& entry) { return entry.view.id == id; }),
                  jobs_.end());
      discard = true;
      active_.reset();
    } else {
      active_.reset();
      job->cancel_requested = false;
      job->view.locked = switching;
      job->rate.Reset(); job->view.bytes_per_second.reset(); job->view.eta_seconds.reset();
      if (job->view.state == InstallJobState::kRunning && result.canceled && (stopping_ || switching)) {
        // Playden is closing, or the title may already name the copy: it carries on by itself.
        job->view.state = InstallJobState::kQueued;
      } else if (job->view.state == InstallJobState::kRunning && !result.ok && !result.canceled && result.retry_later) {
        // The title runs or the runtime is busy: the copy stays and the switch is tried again after a wait.
        job->view.state = InstallJobState::kQueued;
        job->view.failure = result.waiting.empty() ? kWaiting : result.waiting;
        job->waiting = true;
        job->retry_delay = job->retry_delay.count() == 0 ? first_retry_ : std::min(job->retry_delay * 2, most_retry_);
        job->not_before = std::chrono::steady_clock::now() + job->retry_delay;
      } else if (job->view.state == InstallJobState::kRunning) {
        // A Pause or Resume that arrived while the run was stopping already chose the state.
        ClearWait(*job);
        job->view.state = result.canceled ? (switching ? InstallJobState::kQueued : InstallJobState::kPaused)
                                          : InstallJobState::kFailed;
        job->view.failure = result.canceled ? std::string() : result.failure;
      }
    }
    // A move that saved the registry on the storage isn't saved over it again.
    if (finish) ++revision_;
    else Publish();
  }
  if (discard) mover->Discard(from, to);
  if (!finish) return;
  const auto failure = mover->Finish(from, to);
  std::lock_guard<std::mutex> lock(mutex_);
  active_.reset();
  if (failure.empty()) {
    jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [id](const Job& entry) { return entry.view.id == id; }),
                jobs_.end());
  } else if (auto* job = Find(id)) {
    // The game plays from the copy; only the old folder is left. Resume tries again, Cancel leaves it.
    ClearWait(*job);
    job->view.state = InstallJobState::kFailed;
    job->view.failure = failure;
    job->view.locked = false;
  }
  Publish();
}

}  // namespace playden::installs
