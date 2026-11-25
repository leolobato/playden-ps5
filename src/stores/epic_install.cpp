// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic_install.h"

#include "installs/install_record.h"
#include "runtime/epic_launch.h"
#include "steam/backend/depot_installer.h"
#include "steam/install_volumes.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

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
    case Error::kOwnershipTokenUnsupported: return EpicInstallRunner::kOwnershipTokenUnsupported;
    case Error::kChunkUnavailable: return EpicInstallRunner::kChunkUnavailable;
    case Error::kNone:
    case Error::kCanceled:
    case Error::kSignedOut: break;
  }
  return "Epic returned unexpected data.";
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

}  // namespace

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

epic::EpicInstaller EpicInstallRunner::MakeInstaller() {
  epic::EpicInstaller::Hooks hooks;
  hooks.make_transport = make_transport_;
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

installs::InstallRunner::Result EpicInstallRunner::Run(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress) {
  Result result;
  const std::string game = "epic install game=" + ToKey(id);
  if (!SessionReady(cancel, game, &result)) return result;

  std::string steam_language = options.language;
  if (steam_language.empty() && content_language_) steam_language = content_language_();
  if (steam_language.empty()) steam_language = "english";

  epic::EpicInstaller::Target target;
  target.catalog_item_id = id.value;
  target.root = root;
  target.allow_ownership_token = tuning_.allow_ownership_token;

  auto installer = MakeInstaller();
  const auto outcome = installer.Run(
      target, cancel,
      progress ? std::function<void(const epic::EpicInstaller::Progress&)>(
                     [&progress](const epic::EpicInstaller::Progress& p) { progress(p.done, p.total, p.held); })
               : std::function<void(const epic::EpicInstaller::Progress&)>{});
  if (Stopped(outcome.error, cancel, &result)) {
    Log(game + " step=download result=stopped");
    return result;
  }
  return Finish(id, root, steam_language, outcome);
}

installs::InstallRunner::Result EpicInstallRunner::Finish(const GameId& id, const std::string& root,
                                                          const std::string& steam_language,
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

  installs::EpicRecord epic_rec;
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

  const std::string record_json =
      installs::FormatEpicInstallRecord(id, outcome.install_bytes, outcome.files, steam_language, epic_rec, launches);
  if (!WriteSynced(root, root + "/" + installs::kInstallRecordName, record_json)) {
    Log(game + " step=record result=failed");
    result.failure = InstallerFailure(Error::kStorage);
    return result;
  }
  if (!RemoveDownloadFolder(root)) {
    Log(game + " step=cleanup result=warn");
  }
  Log(game + " step=record result=ok files=" + std::to_string(outcome.files) +
      " bytes=" + std::to_string(outcome.install_bytes));
  result.ok = true;
  result.install_bytes = outcome.install_bytes;
  return result;
}

std::string EpicInstallRunner::Remove(const std::string& root) {
  std::string failure;
  const bool removed = steam::RemoveManagedInstall(root, &failure);
  Log(std::string("epic install-removal result=") + (removed ? "ok" : "failed"));
  return removed ? std::string() : (failure.empty() ? "The game's files could not be deleted." : failure);
}

}  // namespace playden::stores
