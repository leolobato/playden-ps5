// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic_install.h"

#include "installs/install_record.h"
#include "stores/epic_update.h"
#include "runtime/epic_launch.h"
#include "steam/backend/depot_installer.h"
#include "steam/install_volumes.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <limits>
#include <utility>
#include <vector>

namespace playden::stores {
namespace {

using Error = epic::EpicInstaller::Outcome::Error;
using installs::InstallStep;

constexpr const char* kCantDownload = "This game can't be downloaded.";
constexpr const char* kCantUpdate = "This game can't be updated.";

bool RunOnStack(std::size_t stack, const std::function<void()>& work) {
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) return false;
  bool ok = pthread_attr_setstacksize(&attr, stack) == 0;
  pthread_t thread{};
  ok = ok && pthread_create(
                 &thread, &attr,
                 +[](void* arg) -> void* {
                   (*static_cast<const std::function<void()>*>(arg))();
                   return nullptr;
                 },
                 const_cast<std::function<void()>*>(&work)) == 0;
  pthread_attr_destroy(&attr);
  if (ok) pthread_join(thread, nullptr);
  return ok;
}

const char* InstallerFailure(Error error) {
  switch (error) {
    case Error::kNetwork: return "Network problem. Resume to try again.";
    case Error::kCorrupt: return "Downloaded content failed verification. Resume to try again.";
    case Error::kNoSpace: return "Not enough free space.";
    case Error::kStorage: return "Could not write the game files.";
    case Error::kProtocol: return "Epic returned unexpected data.";
    case Error::kNoBuild: return "Epic has no Windows version of this game to install.";
    case Error::kNotOwned: return "Epic says this account doesn't own this game.";
    case Error::kPartnerLauncher: return EpicInstallRunner::kPartnerLauncherUnsupported;
    case Error::kChunkUnavailable: return EpicInstallRunner::kChunkUnavailable;
    case Error::kDlcUnavailable: return EpicInstallRunner::kDlcUnavailable;
    case Error::kNone:
    case Error::kCanceled:
    case Error::kSignedOut: break;
  }
  return "Epic returned unexpected data.";
}

const char* ErrorName(Error error) {
  switch (error) {
    case Error::kNone: return "none";
    case Error::kCanceled: return "canceled";
    case Error::kSignedOut: return "signed_out";
    case Error::kNetwork: return "network";
    case Error::kCorrupt: return "corrupt";
    case Error::kNoSpace: return "no_space";
    case Error::kStorage: return "storage";
    case Error::kProtocol: return "protocol";
    case Error::kNoBuild: return "no_build";
    case Error::kNotOwned: return "not_owned";
    case Error::kPartnerLauncher: return "partner_launcher";
    case Error::kChunkUnavailable: return "chunk_unavailable";
    case Error::kDlcUnavailable: return "dlc_unavailable";
  }
  return "protocol";
}

// Why a download or staging stopped, with the counts its success line carries.
std::string StoppedDetail(const epic::EpicInstaller::Outcome& outcome) {
  return std::string(" error=") + ErrorName(outcome.error) +
         " corrupt_retries=" + std::to_string(outcome.stats.corrupt_retries) +
         " stalls=" + std::to_string(outcome.stats.stalls) + " links=" + std::to_string(outcome.stats.link_fetches) +
         " redone=" + std::to_string(outcome.stats.redone_files);
}

void SyncFolder(const std::string& folder) {
  const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd >= 0) {
    (void)::fsync(fd);
    ::close(fd);
  }
}

bool WriteSynced(const std::string& folder, const std::string& path, const std::string& text) {
  const std::string tmp = path + ".tmp";
  struct stat st {};
  if (::lstat(tmp.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) return false;
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (fd < 0) return false;
  std::size_t off = 0;
  bool ok = true;
  while (off < text.size()) {
    const ssize_t n = ::write(fd, text.data() + off, text.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (n == 0) {
      ok = false;
      break;
    }
    off += static_cast<std::size_t>(n);
  }
  ok = ok && ::fsync(fd) == 0;
  ok = ::close(fd) == 0 && ok;
  ok = ok && std::rename(tmp.c_str(), path.c_str()) == 0;
  if (!ok) {
    (void)::unlink(tmp.c_str());
    return false;
  }
  SyncFolder(folder);
  return true;
}

std::vector<std::string> TopNames(const std::string& dir) {
  std::vector<std::string> names;
  DIR* d = ::opendir(dir.c_str());
  if (!d) return names;
  while (const auto* e = ::readdir(d)) {
    const std::string name = e->d_name;
    if (name != "." && name != "..") names.push_back(name);
  }
  ::closedir(d);
  return names;
}

bool RemoveDownloadFolder(const std::string& root) {
  const std::string folder = root + "/" + epic::kDownloadDirName;
  struct stat st {};
  if (::lstat(folder.c_str(), &st) != 0) return errno == ENOENT;
  if (!S_ISDIR(st.st_mode)) return false;
  for (const auto& name : TopNames(folder)) {
    const std::string path = folder + "/" + name;
    if (std::remove(path.c_str()) != 0 && errno != ENOENT) return false;
  }
  return ::rmdir(folder.c_str()) == 0 || errno == ENOENT;
}

bool IsRealFolder(const std::string& path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool IsRegularFile(const std::string& path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// The install record of a finished download: the build, its size, file count, launch, file selection and DLC from
// `outcome`, the DLC left out (`excluded`), and its language (the one the files were chosen in, else the one given).
std::string RecordText(const GameId& id, const epic::EpicInstaller::Outcome& outcome, const std::string& language,
                       const std::vector<std::string>& excluded) {
  installs::EpicRecord epic_rec;
  for (const auto& dlc : outcome.dlc) {
    epic_rec.selected_dlc.push_back(dlc.catalog_item_id);
    epic_rec.dlc_builds.push_back({dlc.catalog_item_id, dlc.build_version, dlc.manifest_sha1});
  }
  epic_rec.excluded_dlc = excluded;
  // The files the plan chose: by its language, or every file.
  epic_rec.by_language = outcome.by_language;
  epic_rec.install_tags = outcome.install_tags;
  epic_rec.build_version = outcome.build_version;
  epic_rec.manifest_sha1 = outcome.manifest_sha1;
  epic_rec.namespace_id = outcome.namespace_id;
  epic_rec.catalog_item_id = outcome.catalog_item_id;
  epic_rec.app_name = outcome.app_name;
  epic_rec.deployment_id = outcome.deployment_id;
  epic_rec.installed_account_id = outcome.installed_account_id;
  epic_rec.can_run_offline = outcome.can_run_offline;
  epic_rec.ownership_token = outcome.ownership_token;
  epic_rec.prereq_name = outcome.prereq_name;
  epic_rec.prereq_path = outcome.prereq_path;
  epic_rec.prereq_args = outcome.prereq_args;

  std::vector<installs::RecordedLaunch> launches;
  if (!outcome.launch_exe.empty()) {
    installs::RecordedLaunch primary;
    primary.executable = outcome.launch_exe;
    primary.working_directory = outcome.launch_working_dir;
    primary.arguments = outcome.launch_arguments;
    launches.push_back(std::move(primary));
  }
  return installs::FormatEpicInstallRecord(id, outcome.install_bytes, outcome.files,
                                           outcome.by_language ? outcome.language : language, epic_rec, launches);
}

}  // namespace

std::vector<std::string> EpicExcludedDlc(const installs::InstallOptions& options, bool update,
                                         const installs::EpicRecord* record) {
  std::vector<std::string> excluded;
  for (const auto& dlc : options.excluded_dlc)
    if (dlc.store == Store::kEpic && dlc.valid()) excluded.push_back(dlc.value);
  if (update && !options.dlc_choice && record)
    excluded.insert(excluded.end(), record->excluded_dlc.begin(), record->excluded_dlc.end());
  if (record) {
    const auto& base = record->catalog_item_id;
    excluded.erase(std::remove(excluded.begin(), excluded.end(), base), excluded.end());
  }
  std::sort(excluded.begin(), excluded.end());
  excluded.erase(std::unique(excluded.begin(), excluded.end()), excluded.end());
  return excluded;
}

EpicInstallRunner::EpicInstallRunner(epic::Session& session, std::function<epic::Transport()> make_transport,
                                     std::function<std::string()> content_language, std::string launcher_exe_path,
                                     std::function<void(const std::string&)> log, FreeBytes free_bytes)
    : session_(session),
      make_transport_(std::move(make_transport)),
      content_language_(std::move(content_language)),
      launcher_exe_path_(std::move(launcher_exe_path)),
      expected_launcher_sha256_(runtime::kEpicLaunchSha256),
      log_(std::move(log)),
      free_bytes_(std::move(free_bytes)) {}

void EpicInstallRunner::Log(const std::string& line) const {
  if (log_) log_(line);
}

std::uint64_t EpicInstallRunner::Free(const std::string& path) const {
  if (free_bytes_) return free_bytes_(path).value_or(0);
  if (const auto space = steam::QueryVolumeSpace(path)) return space->free_bytes;
  return steam::VolumeSpaceSupported() ? 0 : std::numeric_limits<std::uint64_t>::max();
}

std::string EpicInstallRunner::DownloadServerName() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  if (endpoint_ == "epic" || endpoint_ == "fastly" || endpoint_ == "akamai" || endpoint_ == "cloudflare") {
    return "Epic · " + endpoint_;
  }
  return "Epic";
}

installs::InstallRunner::Result EpicInstallRunner::Install(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
    const std::function<void(InstallStep)>& step) {
  Result result;
  if (id.store != Store::kEpic || !id.valid() || root.empty() || root.front() != '/') {
    result.failure = kCantDownload;
    return result;
  }
  if (step) step(InstallStep::kDownloading);
  {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    endpoint_.clear();
  }
  if (!RunOnStack(epic::kPlannerStackBytes, [&] { result = Run(id, root, options, cancel, progress); })) {
    Log("epic install game=" + ToKey(id) + " step=plan result=no_thread");
    result = Result{};
    result.failure = InstallerFailure(Error::kNetwork);
  }
  return result;
}

bool EpicInstallRunner::SessionReady(const std::atomic<bool>& cancel, const std::string& game, Result* result) {
  // A download queued before Playden started runs while the saved session is still being restored: wait for that
  // (bounded) so it isn't taken for a sign-out. After the wait, Token decides as before.
  if (!session_.WaitSettled(cancel, settle_timeout_) && cancel.load()) {
    result->canceled = true;
    return false;
  }
  auto token = session_.Token(cancel);
  const auto status = token.status;
  token.Wipe();
  using Status = epic::AccessToken::Status;
  if (status == Status::kOk) return true;
  if (status == Status::kCanceled || cancel.load()) {
    result->canceled = true;
    return false;
  }
  const bool network = status == Status::kNetwork;
  Log(game + " step=plan result=" + (network ? "network" : "signed_out"));
  result->retry_later = true;
  result->waiting = network ? kWaitingForEpic : kWaitingForSignIn;
  return false;
}

epic::EpicInstaller EpicInstallRunner::MakeInstaller(std::shared_ptr<NetworkTrace> trace) {
  epic::EpicInstaller::Hooks hooks;
  // Each transport notes its last failure for the run's log line: a stop for the network says what failed (#1476).
  hooks.make_transport = [make = make_transport_, trace]() -> epic::Transport {
    TraceOptions options;
    options.is_chunk = [](const steam::HttpRequest& request) { return request.url.find(".chunk") != std::string::npos; };
    return TracedTransport(make ? make() : epic::Transport{}, trace, std::move(options));
  };
  hooks.config = [this] { return session_.config(); };
  hooks.token = [this](const std::atomic<bool>& flag) { return session_.Token(flag); };
  hooks.account_id = [this] { return session_.identity().account_id; };
  hooks.invalidate = [this](std::uint64_t generation, std::string_view tok) {
    session_.InvalidateAccessToken(generation, tok);
  };
  hooks.free_bytes = [this](const std::string& path) { return Free(path); };
  hooks.pause = tuning_.pause;
  hooks.log = log_;
  hooks.endpoint = [this](const char* ep) {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    if (endpoint_ != ep) endpoint_ = ep;
  };
  hooks.parallel = tuning_.parallel;
  return epic::EpicInstaller(std::move(hooks));
}

bool EpicInstallRunner::Stopped(Error error, const std::atomic<bool>& cancel, Result* result) {
  switch (error) {
    case Error::kNone: return false;
    case Error::kCanceled:
      result->canceled = true;
      return true;
    case Error::kSignedOut:
      if (cancel.load()) {
        result->canceled = true;
        return true;
      }
      result->retry_later = true;
      result->waiting = kWaitingForSignIn;
      return true;
    case Error::kNetwork:
      if (cancel.load()) {
        result->canceled = true;
        return true;
      }
      result->retry_later = true;
      result->waiting = kWaitingForEpic;
      return true;
    default:
      result->failure = InstallerFailure(error);
      return true;
  }
}

void EpicInstallRunner::Queued(const GameId& id) { network_stops_.Reset(ToKey(id)); }

void EpicInstallRunner::CountNetworkStop(const std::string& key, const std::string& game, NetworkTrace& trace,
                                         Result* result) {
  network_stops_.Count(key, game, trace, {kWaitingForEpic, kCantFindEpic, kCantReachEpic},
                       [this](const std::string& line) { Log(line); }, result);
}

installs::InstallRunner::Result EpicInstallRunner::Run(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress) {
  Result result;
  const std::string game = "epic install game=" + ToKey(id);
  const auto trace = std::make_shared<NetworkTrace>();
  // A resumed download shows what it kept at once, while the session may still be restoring (#1469).
  if (progress) {
    epic::EpicInstaller::Target saved;
    saved.catalog_item_id = id.value;
    saved.root = root;
    if (const auto p = epic::EpicInstaller::SavedProgress(saved)) progress(p->done, p->total, p->held);
  }
  if (!SessionReady(cancel, game, &result)) {
    // A token refresh that can't reach Epic counts too.
    CountNetworkStop(ToKey(id), game, *trace, &result);
    return result;
  }

  std::string steam_language = options.language;
  // An install that follows Settings and is resumed keeps the language its plan was made in: Settings changed since
  // would otherwise make the download start over in the new one.
  if (steam_language.empty()) {
    epic::EpicInstaller::Target saved;
    saved.catalog_item_id = id.value;
    saved.root = root;
    if (const auto planned = epic::EpicInstaller::SavedLanguage(saved); planned && !planned->empty() && *planned != "\n")
      steam_language = *planned;
  }
  if (steam_language.empty() && content_language_) steam_language = content_language_();
  if (steam_language.empty()) steam_language = "english";

  epic::EpicInstaller::Target target;
  target.catalog_item_id = id.value;
  target.root = root;
  // Only that language's files when the build's install tags name languages (#1484).
  target.language = steam_language;
  target.excluded_dlc = EpicExcludedDlc(options, /*update=*/false, nullptr);
  target.excluded_dlc.erase(std::remove(target.excluded_dlc.begin(), target.excluded_dlc.end(), id.value),
                            target.excluded_dlc.end());

  auto installer = MakeInstaller(trace);
  const auto outcome = installer.Run(
      target, cancel,
      progress ? std::function<void(const epic::EpicInstaller::Progress&)>(
                     [&progress](const epic::EpicInstaller::Progress& p) { progress(p.done, p.total, p.held); })
               : std::function<void(const epic::EpicInstaller::Progress&)>{});
  if (Stopped(outcome.error, cancel, &result)) {
    Log(game + " step=download result=stopped" + StoppedDetail(outcome) +
        (outcome.error == Error::kNetwork ? trace->LastFailure() : std::string()));
    CountNetworkStop(ToKey(id), game, *trace, &result);
    return result;
  }
  CountNetworkStop(ToKey(id), game, *trace, &result);
  return Finish(id, root, steam_language, target.excluded_dlc, outcome);
}

installs::InstallRunner::Result EpicInstallRunner::Finish(const GameId& id, const std::string& root,
                                                          const std::string& steam_language,
                                                          const std::vector<std::string>& excluded,
                                                          const epic::EpicInstaller::Outcome& outcome) {
  Result result;
  const std::string game = "epic install game=" + ToKey(id);

  if (!launcher_exe_path_.empty()) {
    std::string stage_reason;
    if (!runtime::StageEpicLauncher(launcher_exe_path_, root, &stage_reason, expected_launcher_sha256_)) {
      Log(game + " step=launcher result=failed");
      result.failure = "Could not prepare Epic's launcher helper: " + stage_reason + ".";
      return result;
    }
  }

  const std::string record_json = RecordText(id, outcome, steam_language, excluded);
  if (!WriteSynced(root, root + "/" + installs::kInstallRecordName, record_json)) {
    Log(game + " step=record result=failed");
    result.failure = InstallerFailure(Error::kStorage);
    return result;
  }
  if (!RemoveDownloadFolder(root)) {
    Log(game + " step=cleanup result=warn");
  }
  Log(game + " step=record result=ok files=" + std::to_string(outcome.files) +
      " bytes=" + std::to_string(outcome.install_bytes) + " dlc=" + std::to_string(outcome.dlc.size()));
  result.ok = true;
  result.install_bytes = outcome.install_bytes;
  return result;
}

installs::InstallRunner::Result EpicInstallRunner::Update(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
    const std::function<void(InstallStep)>& step, const std::function<bool()>& may_apply) {
  Result result;
  if (id.store != Store::kEpic || !id.valid() || root.empty() || root.front() != '/') {
    result.failure = kCantUpdate;
    return result;
  }
  {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    endpoint_.clear();
  }
  if (!RunOnStack(epic::kPlannerStackBytes, [&] { result = RunUpdate(id, root, options, cancel, progress, step, may_apply); })) {
    Log("epic update game=" + ToKey(id) + " step=plan result=no_thread");
    result = Result{};
    result.failure = InstallerFailure(Error::kNetwork);
  }
  return result;
}

installs::InstallRunner::Result EpicInstallRunner::RunUpdate(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
    const std::function<void(InstallStep)>& step, const std::function<bool()>& may_apply) {
  Result result;
  const std::string game = "epic update game=" + ToKey(id);
  const auto trace = std::make_shared<NetworkTrace>();
  const auto waiting_for_game = [&] {
    Log(game + " step=apply result=game_running");
    Result waiting;
    waiting.retry_later = true;
    waiting.waiting = kWaitingForGame;
    return waiting;
  };
  // The game's folder is gone (its drive unplugged): nothing is made where it was, and the game stays as it is.
  if (!IsRealFolder(root)) {
    Log(game + " step=plan result=no_folder");
    result.failure = InstallerFailure(Error::kStorage);
    return result;
  }

  // (a) Putting its files in place already: it finishes without a session or the network, once the game is closed.
  const auto state = installs::ReadUpdateState(root);
  if (state && state->phase != installs::UpdatePhase::kStaging) {
    if (may_apply && !may_apply()) return waiting_for_game();
    if (step) step(InstallStep::kApplying);
    return Apply(id, root, cancel);
  }

  // (b) Staging: the installed build's record, a session, then the changed files beside the game.
  const auto record = installs::ReadInstallRecord(root + "/" + installs::kInstallRecordName);
  if (!record || !record->epic) {
    Log(game + " step=plan result=no_record");
    result.failure = kCantUpdate;
    return result;
  }
  std::string language = record->language;
  if (language.empty()) language = "english";
  // The files are chosen in the record's language when its install was (#1484); a record of every file stays so. A
  // language change installs the new language's files and removes the old one's.
  std::string selection_language = record->epic->by_language ? language : std::string();
  const auto update_state = installs::ReadUpdateState(root);
  // A language change; or one whose registry line was lost, which comes back in its staging state's language.
  const bool language_choice =
      !options.language.empty() &&
      (options.language_choice || (update_state && update_state->phase == installs::UpdatePhase::kStaging &&
                                   update_state->language == options.language && options.language != language));
  if (language_choice) {
    language = options.language;
    selection_language = language;
  }
  // A staging of another selection (another language's, or of every file) isn't this one's: its file list goes, so
  // the staging below plans again, and the installer drops what that one staged (a plan of another language).
  {
    epic::EpicInstaller::Target staged;
    staged.catalog_item_id = id.value;
    staged.root = root;
    staged.update = true;
    const auto staged_language = epic::EpicInstaller::SavedLanguage(staged);
    if (update_state && update_state->phase == installs::UpdatePhase::kStaging &&
        staged_language.value_or(std::string()) != selection_language) {
      const std::string files = root + "/" + installs::kUpdateDirName + "/" + epic::kUpdateFilesName;
      if (std::remove(files.c_str()) != 0 && errno != ENOENT) {
        Log(game + " step=plan result=storage");
        result.failure = InstallerFailure(Error::kStorage);
        return result;
      }
      // A staging an older Playden made (no language saved with its plan) is of every file: one is saved, so the
      // installer plans again.
      if (!staged_language) {
        const std::string sidecar = root + "/" + installs::kUpdateDirName + "/epic/plan.language";
        (void)WriteSynced(root + "/" + installs::kUpdateDirName + "/epic", sidecar, "language \n");
      }
      Log(game + " step=plan result=language_changed");
    }
  }

  const std::string work = root + "/" + installs::kUpdateDirName;
  const std::string state_path = work + "/" + installs::kUpdateStateName;
  const std::string record_path = work + "/" + kEpicUpdateRecordName;
  const auto excluded = EpicExcludedDlc(options, /*update=*/true, &*record->epic);
  // A staging finished for another DLC choice is not put in place: planned again (with a session) for this one.
  // Only in the game's own work folder (no link to another).
  if (const auto staged = IsRealFolder(work) ? installs::ReadInstallRecord(record_path) : std::nullopt;
      staged && staged->epic && staged->epic->excluded_dlc != excluded) {
    Log(game + " step=plan result=dlc_changed");
    if (std::remove(record_path.c_str()) == 0) {
      SyncFolder(work);
    } else if (errno != ENOENT) {
      result.failure = InstallerFailure(Error::kStorage);
      return result;
    }
  }
  installs::UpdateState staging_state;
  staging_state.phase = installs::UpdatePhase::kStaging;
  staging_state.language = language;
  // Everything staged already (the game was running when it finished): putting it in place needs no session.
  if (EpicUpdateStaged(root)) {
    Log(game + " step=stage result=ready");
  } else {
    // A resumed staging shows what it kept at once, while the session may still be restoring (#1469).
    if (progress) {
      epic::EpicInstaller::Target saved;
      saved.catalog_item_id = id.value;
      saved.root = root;
      saved.update = true;
      if (const auto p = epic::EpicInstaller::SavedProgress(saved)) progress(p->done, p->total, p->held);
    }
    if (!SessionReady(cancel, game, &result)) {
      // A token refresh that can't reach Epic counts too.
      CountNetworkStop(ToKey(id), game, *trace, &result);
      return result;
    }
    if ((::mkdir(work.c_str(), 0777) != 0 && errno != EEXIST) || !IsRealFolder(work)) {
      Log(game + " step=plan result=storage");
      result.failure = InstallerFailure(Error::kStorage);
      return result;
    }
    // Written again when it names another language: a language change over an earlier staging.
    const auto saved_state = installs::ReadUpdateState(root);
    if ((!saved_state || saved_state->language != language) &&
        !WriteSynced(work, state_path, installs::FormatUpdateState(saved_state ? [&] {
                       auto changed = *saved_state;
                       changed.language = language;
                       return changed;
                     }() : staging_state))) {
      Log(game + " step=plan result=storage");
      result.failure = InstallerFailure(Error::kStorage);
      return result;
    }
    // The record says a staging finished: gone before this one, written again only once it has.
    if (std::remove(record_path.c_str()) == 0) {
      SyncFolder(work);
    } else if (errno != ENOENT) {
      Log(game + " step=plan result=storage");
      result.failure = InstallerFailure(Error::kStorage);
      return result;
    }
    // Without an installed plan that reads, the first staging hashes the game's files before anything downloads.
    const bool checking = !IsRegularFile(work + "/" + epic::kUpdateStagedName) &&
                          !epic::ReadPlanHeader(root + "/" + epic::kPlanPath).has_value();
    std::atomic<bool> downloading{!checking};
    if (step) step(checking ? InstallStep::kCheckingFiles : InstallStep::kDownloading);

    epic::EpicInstaller::Target target;
    target.catalog_item_id = id.value;
    target.root = root;
    target.update = true;
    target.language = selection_language;
    target.excluded_dlc = excluded;
    target.known_dlc = record->epic->selected_dlc;
    auto installer = MakeInstaller(trace);
    const auto outcome = installer.Run(target, cancel, [&](const epic::EpicInstaller::Progress& p) {
      if (!downloading.exchange(true) && step) step(InstallStep::kDownloading);
      if (progress) progress(p.done, p.total, p.held);
    });
    {
      char line[224];
      std::snprintf(line, sizeof(line),
                    " step=stage result=%s files=%zu changed=%llu removed=%llu hashed=%llu bytes=%llu",
                    outcome.error == Error::kNone ? "ok" : "stopped", outcome.files,
                    static_cast<unsigned long long>(outcome.staged_files),
                    static_cast<unsigned long long>(outcome.removed_files),
                    static_cast<unsigned long long>(outcome.hashed_files),
                    static_cast<unsigned long long>(outcome.download_bytes));
      Log(game + line + (outcome.error == Error::kNone ? std::string() : StoppedDetail(outcome)) +
          (outcome.error == Error::kNetwork ? trace->LastFailure() : std::string()));
    }
    const bool stopped = Stopped(outcome.error, cancel, &result);
    CountNetworkStop(ToKey(id), game, *trace, &result);
    if (stopped) return result;

    // (c) The new record, before the phase leaves staging: an apply that is interrupted finishes from it.
    const bool written = WriteSynced(work, record_path, RecordText(id, outcome, language, excluded));
    Log(game + " step=record result=" + (written ? "ok" : "failed") + " files=" + std::to_string(outcome.files) +
        " bytes=" + std::to_string(outcome.install_bytes) + " dlc=" + std::to_string(outcome.dlc.size()));
    if (!written) {
      result.failure = InstallerFailure(Error::kStorage);
      return result;
    }
  }

  // Every folder the new build needs can be made: once replacing starts the update can only finish, and something the
  // game wrote where a folder goes would stop it there with the game locked.
  if (!EpicUpdateFoldersClear(root)) {
    Log(game + " step=apply result=blocked");
    result.failure = InstallerFailure(Error::kStorage);
    return result;
  }
  // (d) From here the game's files change: not while it runs.
  if (may_apply && !may_apply()) return waiting_for_game();
  // (e) Replacing, then the files in place.
  auto replacing = staging_state;
  if (const auto saved = installs::ReadUpdateState(root)) replacing = *saved;
  replacing.phase = installs::UpdatePhase::kReplacing;
  if (!WriteSynced(work, state_path, installs::FormatUpdateState(replacing))) {
    Log(game + " step=apply result=storage");
    result.failure = InstallerFailure(Error::kStorage);
    return result;
  }
  if (step) step(InstallStep::kApplying);
  return Apply(id, root, cancel);
}

installs::InstallRunner::Result EpicInstallRunner::Apply(const GameId& id, const std::string& root,
                                                         const std::atomic<bool>& cancel) {
  Result result;
  const std::string game = "epic update game=" + ToKey(id);
  const auto applied = ApplyEpicUpdate(root, cancel);
  const char* outcome = applied.error == Error::kNone       ? "ok"
                        : applied.error == Error::kCanceled ? "canceled"
                        : applied.error == Error::kProtocol ? "protocol"
                                                            : "storage";
  Log(game + " step=apply result=" + outcome + " replaced=" + std::to_string(applied.replaced) +
      " deleted=" + std::to_string(applied.deleted) + " skipped=" + std::to_string(applied.skipped));
  switch (applied.error) {
    case Error::kNone:
      Log(game + " step=finish result=ok bytes=" + std::to_string(applied.install_bytes));
      result.ok = true;
      result.install_bytes = applied.install_bytes;
      return result;
    case Error::kCanceled:
      result.canceled = true;
      return result;
    case Error::kProtocol:
      result.failure = kCantUpdate;
      return result;
    default:
      result.failure = InstallerFailure(Error::kStorage);
      return result;
  }
}

std::string EpicInstallRunner::DiscardUpdate(const std::string& root) {
  std::string failure;
  const bool discarded = DiscardEpicUpdate(root, &failure);
  Log(std::string("epic update-discard result=") + (discarded ? "ok" : "failed"));
  return discarded ? std::string() : (failure.empty() ? "The update's files could not be deleted." : failure);
}

std::string EpicInstallRunner::Remove(const std::string& root) {
  std::string failure;
  const bool removed = steam::RemoveManagedInstall(root, &failure);
  Log(std::string("epic install-removal result=") + (removed ? "ok" : "failed"));
  return removed ? std::string() : (failure.empty() ? "The game's files could not be deleted." : failure);
}

}  // namespace playden::stores
