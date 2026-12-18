// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/ea_install.h"

#include "ea/install_manifest.h"
#include "installs/install_record.h"
#include "platform/directory_walk.h"
#include "runtime/publisher_stage.h"
#include "steam/backend/depot_installer.h"
#include "steam/install_volumes.h"
#include "steam/secret.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

namespace playden::stores {
namespace {

using Error = ea::EaInstaller::Outcome::Error;
using LinkStatus = ea::EaInstaller::Link::Status;
using installs::InstallStep;

constexpr const char* kCantDownload = "This game can't be downloaded.";
constexpr std::size_t kMaxOfferFileBytes = 16 * 1024;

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
    case Error::kNoBuild: return "EA has no Windows version of this game to install.";
    case Error::kNotOwned: return "EA says this account doesn't own this game.";
    case Error::kProtocol:
    case Error::kNone:
    case Error::kCanceled:
    case Error::kSignedOut: break;
  }
  return "EA returned unexpected data.";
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
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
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

std::optional<std::string> ReadSmallFile(const std::string& path, std::size_t limit) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  std::string text;
  char buffer[16384];
  bool ok = true;
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) ok = false;
    if (n <= 0) break;
    if (text.size() + static_cast<std::size_t>(n) > limit) {
      ok = false;
      break;
    }
    text.append(buffer, static_cast<std::size_t>(n));
  }
  ::close(fd);
  if (!ok) return std::nullopt;
  return text;
}

bool SameIgnoringCase(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  return true;
}

// `relative` ('/' separated) below `root` as the drive spells it, each part matched without case (the catalog may
// spell a program otherwise than the build): a regular file, or nothing.
std::optional<std::string> OnDiskPath(const std::string& root, const std::string& relative) {
  if (relative.empty()) return std::nullopt;
  std::string resolved;
  std::size_t start = 0;
  while (start <= relative.size()) {
    const auto slash = relative.find('/', start);
    const auto part = relative.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    if (part.empty() || part == "." || part == "..") return std::nullopt;
    const std::string folder = resolved.empty() ? root : root + "/" + resolved;
    std::string found;
    if (DIR* dir = ::opendir(folder.c_str())) {
      while (const auto* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == part || (found.empty() && SameIgnoringCase(name, part))) found = name;
        if (name == part) break;
      }
      ::closedir(dir);
    }
    if (found.empty()) return std::nullopt;
    resolved += (resolved.empty() ? "" : "/") + found;
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  struct stat st {};
  if (::lstat((root + "/" + resolved).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
  return resolved;
}

bool OfferFieldAllowed(const std::string& text) {
  if (text.size() > 4096) return false;
  for (const char c : text)
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return false;
  return true;
}

// The folders below an install that hold a publisher pack's stage record (runtime/publisher_stage.h), the install's own
// folder included. One folder at a time (platform/directory_walk.h), links never followed, bounded in depth and in
// entries: a walk cut short gives the folders it found.
constexpr int kStagedFolderDepth = 24;
constexpr std::size_t kStagedFolderEntries = 200000;

struct StagedFolders {
  std::vector<std::string> folders;
  std::size_t entries = 0;
  bool truncated = false;
};

// Takes fd. Each folder's listing is closed before its subfolders are walked, so only one descriptor per level stays
// open.
void FindStagedFolders(int fd, const std::string& path, int depth, StagedFolders& found) {
  const int listing_fd = ::dup(fd);
  DIR* listing = listing_fd >= 0 ? ::fdopendir(listing_fd) : nullptr;
  if (!listing) {
    if (listing_fd >= 0) ::close(listing_fd);
    ::close(fd);
    return;
  }
  bool has_record = false;
  std::vector<std::pair<std::string, std::uint64_t>> subfolders;
  while (const auto* entry = ::readdir(listing)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") continue;
    if (++found.entries > kStagedFolderEntries) {
      found.truncated = true;
      break;
    }
    if (name == runtime::kPublisherStageRecordName) {
      has_record = true;
      continue;
    }
    // A listing that doesn't give the type (DT_UNKNOWN) is tried as a folder; a file then fails to open as one.
    if (entry->d_type == DT_DIR || entry->d_type == DT_UNKNOWN)
      subfolders.emplace_back(name, static_cast<std::uint64_t>(entry->d_fileno));
  }
  ::closedir(listing);
  if (has_record) found.folders.push_back(path);
  for (const auto& [name, inode] : subfolders) {
    if (found.entries > kStagedFolderEntries) break;
    // Too deep: that branch is skipped, its siblings are still walked.
    if (depth + 1 > kStagedFolderDepth) {
      found.truncated = true;
      continue;
    }
    // O_NOFOLLOW: a link is refused, never followed.
    const int child = platform::OpenWalkChild(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, inode);
    if (child < 0) continue;
    FindStagedFolders(child, path + "/" + name, depth + 1, found);
  }
  ::close(fd);
}

LinkStatus FromApi(const ea::CallResult& call) {
  switch (call.status) {
    case ea::ApiStatus::kNetwork: return LinkStatus::kNetwork;
    case ea::ApiStatus::kUnauthorized: return LinkStatus::kSignedOut;
    case ea::ApiStatus::kHttp:
      return call.http_status == 429 || call.http_status >= 500 ? LinkStatus::kNetwork : LinkStatus::kProtocol;
    default: return LinkStatus::kProtocol;
  }
}

}  // namespace

std::string FormatEaOffer(const EaGameOffer& offer) {
  return "ea-offer\t1\n" + offer.offer_id + "\n" + offer.program + "\n" + offer.arguments + "\n";
}

std::optional<EaGameOffer> ParseEaOffer(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < text.size()) {
    const auto end = text.find('\n', start);
    if (end == std::string::npos) return std::nullopt;  // a torn last line
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  if (lines.size() != 4 || lines[0] != "ea-offer\t1" || lines[1].empty()) return std::nullopt;
  for (std::size_t i = 1; i < lines.size(); ++i)
    if (!OfferFieldAllowed(lines[i])) return std::nullopt;
  return EaGameOffer{lines[1], lines[2], lines[3]};
}

EaInstallRunner::EaInstallRunner(EaTokenSource tokens, Offers offers, std::function<ea::Transport()> make_transport,
                                 std::function<std::string()> content_language,
                                 std::function<void(const std::string&)> log, FreeBytes free_bytes)
    : tokens_(std::move(tokens)),
      offers_(std::move(offers)),
      make_transport_(std::move(make_transport)),
      content_language_(std::move(content_language)),
      log_(std::move(log)),
      free_bytes_(std::move(free_bytes)) {}

void EaInstallRunner::Log(const std::string& line) const {
  if (log_) log_(line);
}

void EaInstallRunner::Queued(const GameId& id) { network_stops_.Reset(ToKey(id)); }

std::string EaInstallRunner::Remove(const std::string& root) {
  std::string failure;
  const bool removed = steam::RemoveManagedInstall(root, &failure);
  Log(std::string("ea install-removal result=") + (removed ? "ok" : "failed"));
  return removed ? std::string() : (failure.empty() ? "The game's files could not be deleted." : failure);
}

installs::InstallRunner::Result EaInstallRunner::Install(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
    const std::function<void(InstallStep)>& step) {
  Result result;
  if (id.store != Store::kEa || !id.valid() || root.empty() || root.front() != '/' || !make_transport_ || !tokens_) {
    result.failure = kCantDownload;
    return result;
  }
  if (step) step(InstallStep::kDownloading);
  if (!RunOnStack(kPlannerStackBytes, [&] { result = Run(id, root, options, cancel, progress); })) {
    Log("ea install game=" + ToKey(id) + " step=plan result=no_thread");
    result = Result{};
    result.failure = InstallerFailure(Error::kNetwork);
  }
  return result;
}

installs::InstallRunner::Result EaInstallRunner::Update(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
    const std::function<void(InstallStep)>& step, const std::function<bool()>& may_apply) {
  if (!options.language_choice || options.language.empty())
    return InstallRunner::Update(id, root, options, cancel, progress, step, may_apply);
  Result result;
  if (id.store != Store::kEa || !id.valid() || root.empty() || root.front() != '/' || !make_transport_ || !tokens_) {
    result.failure = kCantDownload;
    return result;
  }
  // The game's files change from the first byte: never while it runs.
  if (may_apply && !may_apply()) {
    Log("ea install game=" + ToKey(id) + " step=language result=waiting_for_game");
    result.retry_later = true;
    result.waiting = kWaitingForGame;
    return result;
  }
  Log("ea install game=" + ToKey(id) + " step=language result=started");
  if (step) step(InstallStep::kDownloading);
  if (!RunOnStack(kPlannerStackBytes, [&] {
        if (!cancel.load()) Unstage(id, root);
        result = Run(id, root, options, cancel, progress);
      })) {
    Log("ea install game=" + ToKey(id) + " step=plan result=no_thread");
    result = Result{};
    result.failure = InstallerFailure(Error::kNetwork);
  }
  return result;
}

void EaInstallRunner::Unstage(const GameId& id, const std::string& root) {
  // The EA pack's files come out of every folder it was staged in (the stand-in, its ini, the sign-in's pdea.token)
  // before the old language's files go: a language folder the change empties is then removed with them, instead of
  // keeping a copy of the sign-in that nothing stages or unstages again. The next Play stages the folders that still
  // have programs, as every Play does.
  StagedFolders found;
  const int fd = platform::OpenDirectoryWalk(root);
  if (fd >= 0) FindStagedFolders(fd, root, 0, found);
  std::size_t failed = 0;
  for (const auto& folder : found.folders)
    if (!runtime::RestorePublisherRecord(folder).ok) ++failed;
  Log("ea install game=" + ToKey(id) + " step=unstage folders=" + std::to_string(found.folders.size()) +
      (failed ? " failed=" + std::to_string(failed) : std::string()) + (found.truncated ? " truncated=1" : "") +
      (fd < 0 ? " walk=failed" : ""));
}

ea::EaInstaller::Survey EaInstallRunner::Measure(const GameId& id, const std::string& offer_id,
                                                const std::atomic<bool>& cancel) {
  ea::EaInstaller::Survey out;
  if (id.store != Store::kEa || !id.valid() || !make_transport_ || !tokens_) return out;
  std::vector<std::string> candidates;
  if (!offer_id.empty() && OfferFieldAllowed(offer_id)) candidates.push_back(offer_id);
  if (offers_)
    for (const auto& offer : offers_(id.value))
      if (!offer.offer_id.empty() && OfferFieldAllowed(offer.offer_id) &&
          std::find(candidates.begin(), candidates.end(), offer.offer_id) == candidates.end())
        candidates.push_back(offer.offer_id);
  if (candidates.empty()) {
    out.error = Error::kNotOwned;
    return out;
  }
  const auto trace = std::make_shared<NetworkTrace>();
  std::string chosen;
  ea::EaInstaller::Hooks hooks;
  hooks.make_transport = [this, trace]() -> ea::Transport {
    TraceOptions trace_options;
    trace_options.with_address = false;
    return TracedTransport(make_transport_(), trace, trace_options);
  };
  hooks.link = [&](const std::string& build_id, const std::atomic<bool>& flag) {
    if (!chosen.empty()) return FetchLink(chosen, build_id, flag, trace);
    ea::EaInstaller::Link last;
    for (const auto& candidate : candidates) {
      last = FetchLink(candidate, build_id, flag, trace);
      if (last.status == LinkStatus::kOk) {
        chosen = candidate;
        return last;
      }
      if (last.status != LinkStatus::kNoBuild && last.status != LinkStatus::kNotOwned &&
          last.status != LinkStatus::kProtocol)
        return last;
    }
    return last;
  };
  hooks.pause = tuning_.pause;
  hooks.log = log_;
  if (tuning_.range_bytes) hooks.range_bytes = tuning_.range_bytes;
  ea::EaInstaller installer(std::move(hooks));
  // Every language's sizes are in the answer: the language asked for here doesn't matter.
  return installer.Measure({}, cancel);
}

ea::EaInstaller::Link EaInstallRunner::FetchLink(const std::string& offer_id, const std::string& build_id,
                                                 const std::atomic<bool>& cancel,
                                                 std::shared_ptr<NetworkTrace> trace) {
  ea::EaInstaller::Link link;
  TraceOptions trace_options;
  trace_options.with_address = false;
  ea::Transport transport = TracedTransport(make_transport_(), trace, trace_options);
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto token = tokens_(attempt == 1, cancel);
    if (token.status != EaAccessToken::Status::kOk || token.token.empty()) {
      steam::ZeroizeSecret(token.token);
      link.status = token.status == EaAccessToken::Status::kNetwork ? LinkStatus::kNetwork : LinkStatus::kSignedOut;
      if (token.status == EaAccessToken::Status::kNetwork) trace->NoteRefresh(false);
      return link;
    }
    const auto builds_call = ea::CallServiceLayer(transport, token.token, ea::AvailableBuildsBody(offer_id), cancel);
    if (builds_call.status == ea::ApiStatus::kUnauthorized && attempt == 0) {
      steam::ZeroizeSecret(token.token);
      continue;
    }
    if (builds_call.status != ea::ApiStatus::kOk) {
      steam::ZeroizeSecret(token.token);
      link.status = FromApi(builds_call);
      return link;
    }
    const auto builds = ea::ParseAvailableBuilds(builds_call.body);
    // EA may refuse the token inside a 200 answer (a GraphQL UNAUTHENTICATED error): renewed as for a 401.
    if (builds.status == ea::ApiStatus::kUnauthorized) {
      steam::ZeroizeSecret(token.token);
      if (attempt == 0) continue;
      link.status = LinkStatus::kSignedOut;
      return link;
    }
    const ea::AvailableBuild* chosen = nullptr;
    if (builds.status == ea::ApiStatus::kOk)
      for (const auto& build : builds.builds)
        if (build_id.empty() ? build.download_type == "LIVE" : build.build_id == build_id) {
          chosen = &build;
          break;
        }
    if (!chosen) {
      steam::ZeroizeSecret(token.token);
      link.status = builds.status == ea::ApiStatus::kOk ? LinkStatus::kNoBuild : LinkStatus::kProtocol;
      return link;
    }
    const auto url_call =
        ea::CallServiceLayer(transport, token.token, ea::DownloadUrlBody(offer_id, chosen->build_id), cancel);
    steam::ZeroizeSecret(token.token);
    if (url_call.status == ea::ApiStatus::kUnauthorized && attempt == 0) continue;
    if (url_call.status != ea::ApiStatus::kOk) {
      link.status = FromApi(url_call);
      return link;
    }
    auto url = ea::ParseDownloadUrl(url_call.body);
    if (url.status == ea::ApiStatus::kUnauthorized) {
      steam::ZeroizeSecret(url.url);
      if (attempt == 0) continue;
      link.status = LinkStatus::kSignedOut;
      return link;
    }
    if (url.status != ea::ApiStatus::kOk || url.url.empty()) {
      steam::ZeroizeSecret(url.url);
      link.status = LinkStatus::kProtocol;
      return link;
    }
    link.status = LinkStatus::kOk;
    link.url = std::move(url.url);
    steam::ZeroizeSecret(url.sync_url);
    link.build_id = chosen->build_id;
    link.version = chosen->game_version;
    return link;
  }
  link.status = LinkStatus::kSignedOut;
  return link;
}

installs::InstallRunner::Result EaInstallRunner::Run(
    const GameId& id, const std::string& root, const installs::InstallOptions& options, const std::atomic<bool>& cancel,
    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress) {
  Result result;
  const std::string key = ToKey(id);
  const std::string game = "ea install game=" + key;
  const auto trace = std::make_shared<NetworkTrace>();
  const auto count_stop = [&] {
    network_stops_.Count(key, game, *trace, {kWaitingForEa, kCantFindEa, kCantReachEa},
                         [this](const std::string& line) { Log(line); }, &result);
  };
  // A resumed download shows what it kept at once.
  if (progress)
    if (const auto saved = ea::EaInstaller::SavedProgress(root)) progress(saved->done, saved->total, saved->held);

  // The offers to try: the one this download started with, then the library's.
  std::vector<EaGameOffer> candidates;
  if (const auto text = ReadSmallFile(root + "/" + kEaOfferPath, kMaxOfferFileBytes))
    if (auto saved = ParseEaOffer(*text)) candidates.push_back(std::move(*saved));
  if (offers_)
    for (auto& offer : offers_(id.value)) {
      bool known = false;
      for (const auto& candidate : candidates) known = known || candidate.offer_id == offer.offer_id;
      if (!known && !offer.offer_id.empty() && OfferFieldAllowed(offer.offer_id) &&
          OfferFieldAllowed(offer.program) && OfferFieldAllowed(offer.arguments))
        candidates.push_back(std::move(offer));
    }
  if (candidates.empty()) {
    Log(game + " step=offer result=not_listed");
    result.retry_later = true;
    result.waiting = kWaitingForLibrary;
    return result;
  }

  std::string language = options.language;
  // A resumed download keeps the language its plan was made in: Settings changed since would plan it again.
  if (language.empty())
    if (const auto planned = ea::EaInstaller::SavedLanguage(root); planned && !planned->empty()) language = *planned;
  if (language.empty() && content_language_) language = content_language_();
  if (language.empty()) language = "english";

  // The installer asks for the live build's address first: each offer in turn until one has a live build, which is
  // then saved (so a restart carries on with it). Later refreshes ask that offer for the plan's build.
  std::mutex chosen_mutex;
  std::optional<EaGameOffer> chosen;
  ea::EaInstaller::Hooks hooks;
  hooks.make_transport = [this, trace]() -> ea::Transport {
    TraceOptions trace_options;
    trace_options.with_address = false;
    return TracedTransport(make_transport_(), trace, trace_options);
  };
  hooks.link = [&](const std::string& build_id, const std::atomic<bool>& flag) {
    std::lock_guard<std::mutex> lock(chosen_mutex);
    if (chosen) return FetchLink(chosen->offer_id, build_id, flag, trace);
    ea::EaInstaller::Link last;
    for (const auto& candidate : candidates) {
      last = FetchLink(candidate.offer_id, build_id, flag, trace);
      if (last.status == LinkStatus::kOk) {
        chosen = candidate;
        if (!WriteSynced(root + "/.playden-ea", root + "/" + kEaOfferPath, FormatEaOffer(candidate)))
          Log(game + " step=offer result=not_saved");
        return last;
      }
      // Another offer may have the build; a sign-in or network stop ends the search.
      if (last.status != LinkStatus::kNoBuild && last.status != LinkStatus::kNotOwned &&
          last.status != LinkStatus::kProtocol)
        return last;
    }
    return last;
  };
  hooks.free_bytes = [this](const std::string& path) -> std::optional<std::uint64_t> {
    if (free_bytes_) return free_bytes_(path);
    if (const auto space = steam::QueryVolumeSpace(path)) return space->free_bytes;
    if (!steam::VolumeSpaceSupported()) return std::numeric_limits<std::uint64_t>::max();
    return std::nullopt;
  };
  hooks.pause = tuning_.pause;
  hooks.log = log_;
  hooks.parallel = tuning_.parallel;
  if (tuning_.range_bytes) hooks.range_bytes = tuning_.range_bytes;
  if (tuning_.resume_every_bytes) hooks.resume_every_bytes = tuning_.resume_every_bytes;

  ea::EaInstaller installer(std::move(hooks));
  const auto outcome = installer.Run({root, language}, cancel, [&](const ea::EaInstaller::Progress& p) {
    // Bytes written this run: the run got somewhere, whatever stops it later.
    if (p.done > p.held) trace->progressed.store(1);
    if (progress) progress(p.done, p.total, p.held);
  });

  switch (outcome.error) {
    case Error::kNone: break;
    case Error::kCanceled: result.canceled = true; break;
    case Error::kSignedOut:
      if (cancel.load()) {
        result.canceled = true;
      } else {
        result.retry_later = true;
        result.waiting = kWaitingForSignIn;
      }
      break;
    case Error::kNetwork:
      if (cancel.load()) {
        result.canceled = true;
      } else {
        result.retry_later = true;
        result.waiting = kWaitingForEa;
      }
      break;
    default: result.failure = InstallerFailure(outcome.error); break;
  }
  if (outcome.error != Error::kNone) {
    Log(game + " step=download result=stopped error=" + ea::EaInstallErrorName(outcome.error) +
        " retries=" + std::to_string(outcome.stats.retries) + " links=" + std::to_string(outcome.stats.link_fetches) +
        (outcome.error == Error::kNetwork ? trace->LastFailure() : std::string()));
    count_stop();
    return result;
  }
  count_stop();
  std::optional<EaGameOffer> installed;
  {
    std::lock_guard<std::mutex> lock(chosen_mutex);
    installed = chosen;
  }
  return Finish(id, root, installed ? *installed : candidates.front(), outcome);
}

installs::InstallRunner::Result EaInstallRunner::Finish(const GameId& id, const std::string& root,
                                                        const EaGameOffer& offer,
                                                        const ea::EaInstaller::Outcome& outcome) {
  Result result;
  const std::string game = "ea install game=" + ToKey(id);
  // The installed build's own manifest: its content IDs, and its program when the catalog names none.
  ea::InstallManifest manifest;
  bool have_manifest = false;
  if (const auto path = ea::InstallManifestPath(root))
    if (const auto xml = ReadSmallFile(*path, ea::kMaxInstallManifestBytes))
      have_manifest = ea::ParseInstallManifest(*xml, &manifest);

  installs::EaRecord record;
  record.offer_id = offer.offer_id;
  record.build_id = outcome.build_id;
  record.version = outcome.version;
  record.locale = outcome.locale;
  if (have_manifest) record.content_ids = manifest.content_ids;

  std::vector<installs::RecordedLaunch> launches;
  std::optional<std::string> program = OnDiskPath(root, offer.program);
  if (!program && have_manifest) program = OnDiskPath(root, ea::LaunchPath(manifest));
  if (program) {
    installs::RecordedLaunch launch;
    launch.executable = *program;
    launch.arguments = offer.program.empty() ? std::string() : offer.arguments;
    // Started from its own folder, as Windows starts a program.
    const auto slash = program->rfind('/');
    if (slash != std::string::npos) launch.working_directory = program->substr(0, slash);
    launches.push_back(std::move(launch));
  }

  const std::string text = installs::FormatEaInstallRecord(id, outcome.install_bytes, outcome.files,
                                                           outcome.language, record, launches);
  // An update or a language change replaces the record a prepared game was set up from (its launch, and the language
  // the EA pack tells it): the marker sets it up again before it next starts, from Home too, as for Epic and GOG.
  struct stat before{};
  const bool replaced = lstat((root + "/" + installs::kInstallRecordName).c_str(), &before) == 0;
  if (!WriteSynced(root, root + "/" + installs::kInstallRecordName, text) ||
      (replaced && !WriteSynced(root, root + "/" + installs::kFilesChangedName, "v1\n"))) {
    Log(game + " step=record result=failed");
    result.failure = InstallerFailure(Error::kStorage);
    return result;
  }
  Log(game + " step=record result=ok files=" + std::to_string(outcome.files) +
      " bytes=" + std::to_string(outcome.install_bytes) + " locale=" + (outcome.locale.empty() ? "none" : outcome.locale) +
      " program=" + (program ? (offer.program.empty() ? "manifest" : "catalog") : "none") +
      " manifest=" + (have_manifest ? "ok" : "none"));
  result.ok = true;
  result.install_bytes = outcome.install_bytes;
  return result;
}

}  // namespace playden::stores
