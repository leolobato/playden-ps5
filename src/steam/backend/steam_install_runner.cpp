#include "steam/backend/steam_install_runner.h"

#include "runtime/game_probe.h"
#include "runtime/steamworks.h"
#include "steam/backend/app_info.h"
#include "steam/backend/cloud_mapping.h"
#include "steam/backend/workshop_items.h"

#include <algorithm>
#include <chrono>
#include <set>
#include <charconv>
#include <string_view>

namespace playden::steam {

void LogInstallTrace(const InstallLogFn& log, std::uint32_t app, const char* marker) {
  if (!log) return;
  if (std::string(marker) == "journal-reset") log(app, "journal", "reset", "");
  else if (std::string(marker) == "journal-legacy") log(app, "journal", "legacy", "");
  else log(app, "trace", marker, "");
}

std::string FormatInstallServerList(const std::vector<ContentServer>& servers, const char* preference) {
  const std::string pref = preference ? preference : "auto";
  std::string detail = "n=" + std::to_string(servers.size()) + " https=" +
      std::to_string(std::count_if(servers.begin(), servers.end(), [](const ContentServer& server) { return server.https; })) +
      " pref=" + (pref == "chosen" || pref == "missing" || pref == "fastest" ? pref : "auto") + " first=" +
      (servers.empty() ? "none" : CdnServerLabel(servers.front().host) + "@0") + " order=";
  for (std::size_t i = 0; i < std::min<std::size_t>(servers.size(), 8); ++i) {
    if (i) detail += ',';
    detail += CdnServerLabel(servers[i].host) + ':' + std::to_string(std::clamp(servers[i].priority, 0, 9));
  }
  return detail;
}

std::vector<std::string> FormatInstallServerStats(const std::vector<InstallServerStats>& servers) {
  std::vector<std::string> lines;
  std::string detail;
  for (std::size_t i = 0; i < std::min<std::size_t>(servers.size(), 9); ++i) {
    const auto& server = servers[i];
    if (!server.requests) continue;
    const auto& label = server.label;
    const bool known = label == "akamai" || label == "fastly" || label == "google" || label == "alibaba" ||
                       label == "edgenext" || label == "valve" || label == "cache" || label == "other";
    const auto token = std::string(known ? label : "cache") + '@' + std::to_string(std::min<std::size_t>(server.index, 8)) +
        ":req=" + std::to_string(server.requests) + ",fail=" + std::to_string(server.failures) +
        ",mb=" + std::to_string(server.bytes / 1000000) + ",ms=" + std::to_string(server.fetch_ms);
    // Leave room for timestamp, app, step and result in the native 640-byte log buffer.
    if (!detail.empty() && detail.size() + 1 + token.size() > 360) { lines.push_back(std::move(detail)); detail.clear(); }
    if (!detail.empty()) detail += ' ';
    detail += token;
  }
  if (!detail.empty()) lines.push_back(std::move(detail));
  if (lines.empty()) lines.push_back("n=0");
  return lines;
}

std::string FormatInstallStats(const char* phase, const InstallStats& stats) {
  std::string detail;
  const auto add = [&](const char* key, std::uint64_t value) {
    if (!detail.empty()) detail += ' ';
    detail += key; detail += '='; detail += std::to_string(value);
  };
  add("files_total", stats.files_total); add("download_total", stats.download_total);
  if (std::string(phase) == "shape") {
    add("chunks_pending", stats.chunks_pending); add("files_pending", stats.files_pending);
    add("bytes_pending", stats.bytes_pending);
    add("slots", stats.slots); add("ahead", stats.ahead_files);
    return detail;
  }
  add("dl_ms", stats.download_ms); add("cb", stats.compressed_bytes); add("ob", stats.original_bytes);
  add("ch", stats.chunks_done); add("sk", stats.chunks_skipped);
  add("fc", stats.files_created); add("dc", stats.folders_created);
  add("fetch", stats.fetch_ms); add("proc", stats.process_ms); add("create", stats.create_ms);
  add("write", stats.write_ms); add("jrnl", stats.journal_ms); add("back", stats.backoff_ms);
  add("req", stats.requests); add("conn", stats.new_connections);
  add("res", stats.resolve_ms); add("tcp", stats.connect_ms); add("tls", stats.tls_ms); add("ttfb", stats.first_byte_ms);
  add("retry", stats.chunk_retries); add("bad", stats.corrupt_retries);
  add("slots", stats.slots); add("reuse", stats.reuse);
  add("waiting", stats.peak_waiting); add("active", stats.peak_active);
  add("access", stats.access_ms); add("servers", stats.servers_ms); add("manifest", stats.manifests_ms); add("prep", stats.prepare_ms);
  add("http_ms", stats.total_ms); add("http_b", stats.bytes); add("fail", stats.failures);
  return detail;
}

std::optional<std::string> FastestServerCache::Get(std::uint64_t account) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (host_.empty()) return std::nullopt;
  if (account != account_ || Time() - at_ >= std::chrono::minutes(kMinutes)) {
    host_.clear();
    return std::nullopt;
  }
  return host_;
}

void FastestServerCache::Remember(std::uint64_t account, const std::string& host) {
  std::lock_guard<std::mutex> lock(mutex_);
  account_ = account;
  host_ = host;
  at_ = Time();
}

void FastestServerCache::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  host_.clear();
}

std::string SteamInstallRunner::Remove(const std::string& root) {
  std::string failure;
  const bool ok = RemoveManagedInstall(root, &failure);
  const auto slash = root.rfind('/');
  const auto name = root.substr(slash == std::string::npos ? 0 : slash + 1);
  std::uint32_t app = 0;
  const auto parsed = std::from_chars(name.data(), name.data() + name.size(), app);
  if (log_ && app != 0 && parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size())
    log_(app, "install-removal", "done", ok ? "ok=1" : ("ok=0 " + failure).c_str());
  return ok ? std::string() : failure;
}

// The app ID a game folder is named after; 0 for another name.
std::uint32_t FolderApp(const std::string& root) {
  const auto slash = root.rfind('/');
  const auto name = root.substr(slash == std::string::npos ? 0 : slash + 1);
  std::uint32_t app = 0;
  const auto parsed = std::from_chars(name.data(), name.data() + name.size(), app);
  return parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size() ? app : 0;
}

std::string SteamInstallRunner::DiscardUpdate(const std::string& root) {
  std::string failure;
  const bool ok = DiscardManagedUpdate(root, &failure);
  if (log_ && FolderApp(root) != 0) log_(FolderApp(root), "update-discard", "done", ok ? "ok=1" : ("ok=0 " + failure).c_str());
  return ok ? std::string() : failure;
}

std::optional<InstallRunner::Result> SteamInstallRunner::FinishUpdate(const std::string& root, const std::atomic<bool>& cancel,
                                                                      const std::function<void(InstallStep)>& step) {
  const auto state = installs::ReadUpdateState(root);
  if (!state || state->phase == installs::UpdatePhase::kStaging) return std::nullopt;
  const auto app = FolderApp(root);
  current_app_.store(app);
  if (step) step(InstallStep::kApplying);
  const auto outcome = DepotInstaller::FinishUpdate(root, cancel, [this, app](const char* marker) {
    LogInstallTrace(log_, app, marker);
  });
  if (log_) log_(app, "update-finish", InstallErrorName(outcome.error), outcome.detail.c_str());
  Result result;
  result.ok = outcome.error == InstallError::kNone;
  result.canceled = outcome.error == InstallError::kCanceled;
  result.failure = InstallFailureText(outcome.error);
  result.install_bytes = outcome.progress.install_total;
  return result;
}

const char* InstallFailureText(InstallError error) {
  switch (error) {
    case InstallError::kNone: return "";
    case InstallError::kCanceled: return "";
    case InstallError::kNoSession: return "Sign in to Steam to install.";
    case InstallError::kRejected: return "Steam refused access to this game's content.";
    case InstallError::kNetwork: return "Network problem. Resume to try again.";
    case InstallError::kCorrupt: return "Downloaded content failed verification. Resume to try again.";
    case InstallError::kNoSpace: return "Not enough free space.";
    case InstallError::kStorage: return "Could not write the game files.";
    case InstallError::kProtocol: return "Steam returned unexpected data.";
    case InstallError::kGameRunning: return InstallRunner::kWaitingForGame;
  }
  return "Install failed.";
}

namespace {

// Comma-separated items after a key, split so each line fits the native log buffer with room for the
// timestamp, app and step.
std::vector<std::string> FamilyLines(const char* key, const std::vector<std::string>& items) {
  std::vector<std::string> lines;
  std::string line = key;
  bool first = true;
  for (const auto& item : items) {
    if (!first && line.size() + 1 + item.size() > 360) {
      lines.push_back(std::move(line));
      line = key;
      first = true;
    }
    line += (first ? "" : ",") + item;
    first = false;
  }
  if (first) line += "none";
  lines.push_back(std::move(line));
  return lines;
}

std::string IdText(const std::vector<std::uint32_t>& ids) {
  std::string text;
  for (const auto id : ids) text += (text.empty() ? "" : ",") + std::to_string(id);
  return text.empty() ? "none" : text;
}

}  // namespace

bool UpdateNeedsUnfetchedDlc(const installs::InstalledRecord& record, std::uint32_t app,
                             const std::set<std::uint32_t>& unfetched) {
  return std::any_of(record.depots.begin(), record.depots.end(), [&](const installs::RecordedDepot& depot) {
    const auto source = depot.source == 0 ? app : depot.source;
    return source != app && unfetched.count(source) > 0;
  });
}

std::set<std::uint32_t> ExcludedDlcFor(const InstallOptions& options, bool update,
                                       const std::optional<installs::InstalledRecord>& record) {
  std::set<std::uint32_t> excluded;
  // Steam DLC only: the install service keeps a job's to its game's store.
  for (const auto& dlc : options.excluded_dlc)
    if (const auto app = dlc.steam_app()) excluded.insert(*app);
  if (update && !options.dlc_choice && record) excluded.insert(record->excluded_dlc.begin(), record->excluded_dlc.end());
  return excluded;
}

std::vector<std::uint32_t> FreeDlcCandidates(const AppInfo& app, const std::vector<AppInfo>& dlc_apps,
                                             const std::set<std::uint32_t>& owned_apps,
                                             const std::set<std::uint32_t>& refused, std::size_t limit) {
  const auto windows = [](const DepotInfo& depot) {
    return !depot.shared_install && OsListMatchesWindows(depot.os_list) && RealmIsGlobal(depot.realm);
  };
  std::vector<std::uint32_t> candidates;
  for (const auto dlc : app.dlc_app_ids) {
    if (candidates.size() >= limit) break;
    if (dlc == app.app_id || owned_apps.count(dlc) || refused.count(dlc) ||
        std::find(candidates.begin(), candidates.end(), dlc) != candidates.end())
      continue;
    bool content = std::any_of(app.depots.begin(), app.depots.end(), [&](const DepotInfo& depot) {
      return depot.dlc_app_id == dlc && windows(depot);
    });
    for (const auto& info : dlc_apps)
      if (info.app_id == dlc) content = content || std::any_of(info.depots.begin(), info.depots.end(), windows);
    if (content) candidates.push_back(dlc);
  }
  return candidates;
}

std::vector<std::uint32_t> FreeDlcRefusals(const std::vector<std::uint32_t>& claimed, const FreeLicenseResult& claim,
                                           const std::set<std::uint32_t>& owned_apps) {
  if (!claim.ok() || claim.eresult != cm::kEResultOk || (claim.granted_apps.empty() && !claim.granted_packages.empty()))
    return {};
  std::vector<std::uint32_t> refused;
  for (const auto dlc : claimed)
    if (std::find(claim.granted_apps.begin(), claim.granted_apps.end(), dlc) == claim.granted_apps.end() &&
        !owned_apps.count(dlc))
      refused.push_back(dlc);
  return refused;
}

std::string FreeDlcMemoryName(std::uint64_t steam_id) {
  return "steam-free-dlc-" + std::to_string(static_cast<std::uint32_t>(steam_id)) + ".txt";
}

std::set<std::uint32_t> ParseFreeDlcMemory(std::string_view text) {
  std::set<std::uint32_t> refused;
  while (!text.empty()) {
    const auto end = text.find('\n');
    auto line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const auto tab = line.find('\t');
    if (tab == std::string_view::npos || line.substr(tab + 1) != "refused") continue;
    std::uint32_t app = 0;
    const auto parsed = std::from_chars(line.data(), line.data() + tab, app);
    if (parsed.ec == std::errc{} && parsed.ptr == line.data() + tab && app != 0) refused.insert(app);
  }
  return refused;
}

std::string FormatFreeDlcMemory(const std::set<std::uint32_t>& refused) {
  std::string text;
  for (const auto app : refused) text += std::to_string(app) + "\trefused\n";
  return text;
}

std::set<std::uint32_t> LoadFreeDlcMemory(const Storage& storage, std::uint64_t steam_id) {
  const auto read = storage.Read(FreeDlcMemoryName(steam_id), kFreeDlcMemoryMaxBytes);
  if (!read.ok()) return {};
  const auto& bytes = read.value();
  return ParseFreeDlcMemory(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

std::set<std::uint32_t> FreeDlcMemory::Load(std::uint64_t steam_id) const {
  // This session's refusals first: one written meanwhile is then in the file or in this copy, never in neither.
  std::set<std::uint32_t> refused;
  {
    std::lock_guard<std::mutex> lock(lock_);
    if (const auto known = known_.find(steam_id); known != known_.end()) refused = known->second;
  }
  const auto stored = LoadFreeDlcMemory(storage_, steam_id);
  refused.insert(stored.begin(), stored.end());
  return refused;
}

FreeDlcMemory::Saved FreeDlcMemory::Remember(std::uint64_t steam_id, const std::set<std::uint32_t>& refused) {
  {
    std::lock_guard<std::mutex> lock(lock_);
    pending_[steam_id].insert(refused.begin(), refused.end());
    known_[steam_id].insert(refused.begin(), refused.end());
  }
  return Write(steam_id);
}

FreeDlcMemory::Saved FreeDlcMemory::Flush() {
  std::vector<std::uint64_t> accounts;
  {
    std::lock_guard<std::mutex> lock(lock_);
    for (const auto& [account, refused] : pending_) accounts.push_back(account);
  }
  if (accounts.empty()) return Saved::kNothing;
  auto saved = Saved::kWritten;
  for (const auto account : accounts)
    if (const auto written = Write(account); written != Saved::kWritten && saved != Saved::kFailed) saved = written;
  return saved;
}

FreeDlcMemory::Saved FreeDlcMemory::Write(std::uint64_t steam_id) {
  // Another write in progress (none should be: both callers are the install worker) leaves these for the next one.
  std::unique_lock<std::mutex> writing(write_lock_, std::try_to_lock);
  if (!writing.owns_lock()) return Saved::kDeferred;
  std::set<std::uint32_t> waiting;
  {
    std::lock_guard<std::mutex> lock(lock_);
    const auto pending = pending_.find(steam_id);
    if (pending == pending_.end()) return Saved::kWritten;
    waiting = pending->second;
  }
  // The file is read and written outside lock_, so Load doesn't wait for the disk. A file that is there but can't be
  // read isn't replaced: its refusals would be lost. Missing is fine (the first refusal).
  const auto read = storage_.Read(FreeDlcMemoryName(steam_id), kFreeDlcMemoryMaxBytes);
  if (!read.ok() && read.error() != StorageError::kNotFound) return Saved::kFailed;
  auto all = read.ok() ? ParseFreeDlcMemory(std::string_view(reinterpret_cast<const char*>(read.value().data()),
                                                             read.value().size()))
                       : std::set<std::uint32_t>{};
  all.insert(waiting.begin(), waiting.end());
  const auto text = FormatFreeDlcMemory(all);
  bool busy = false;
  const auto written = storage_.WriteAtomicOpenIfFree(FreeDlcMemoryName(steam_id), Bytes(text.begin(), text.end()), &busy);
  if (busy) return Saved::kDeferred;
  // A failed write keeps them in memory too: not asked for again while Playden runs, and tried again later.
  if (!written.ok()) return Saved::kFailed;
  std::lock_guard<std::mutex> lock(lock_);
  if (const auto pending = pending_.find(steam_id); pending != pending_.end()) {
    for (const auto app : waiting) pending->second.erase(app);
    if (pending->second.empty()) pending_.erase(pending);
  }
  return Saved::kWritten;
}

const char* FreeDlcSavedName(FreeDlcMemory::Saved saved) {
  switch (saved) {
    case FreeDlcMemory::Saved::kWritten: return "saved";
    case FreeDlcMemory::Saved::kDeferred: return "deferred";
    case FreeDlcMemory::Saved::kFailed: return "write-failed";
    case FreeDlcMemory::Saved::kNothing: return "none";
  }
  return "none";
}

namespace {
long long MsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}
}  // namespace

void SteamInstallRunner::FlushFreeDlcMemory(std::uint32_t id) {
  if (!free_dlc_memory_) return;
  const auto start = std::chrono::steady_clock::now();
  const auto saved = free_dlc_memory_->Flush();
  if (saved != FreeDlcMemory::Saved::kNothing && log_)
    log_(id, "dlc", "memory", ("flush=" + std::string(FreeDlcSavedName(saved)) + " ms=" + std::to_string(MsSince(start))).c_str());
}

InstallRunner::Result SteamInstallRunner::InstallApp(const StoredSession& session, std::uint32_t id, const std::string& root,
                                                  const InstallOptions& options, const std::atomic<bool>& cancel,
                                                  const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                                                  const std::function<void(InstallStep)>& step) {
  auto result = Run(session, id, root, options, cancel, progress, step, false, {});
  FlushFreeDlcMemory(id);
  return result;
}

InstallRunner::Result SteamInstallRunner::UpdateApp(const StoredSession& session, std::uint32_t id, const std::string& root,
                                                 const InstallOptions& options, const std::atomic<bool>& cancel,
                                                 const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                                                 const std::function<void(InstallStep)>& step,
                                                 const std::function<bool()>& may_apply) {
  if (options.workshop) return SyncWorkshop(session, id, options, cancel, progress, step, may_apply);
  auto result = Run(session, id, root, options, cancel, progress, step, true, may_apply);
  FlushFreeDlcMemory(id);
  return result;
}

InstallRunner::Result SteamInstallRunner::SyncWorkshop(const StoredSession& session, std::uint32_t id,
                                                    const InstallOptions& options, const std::atomic<bool>& cancel,
                                                    const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                                                    const std::function<void(InstallStep)>& step,
                                                    const std::function<bool()>& may_apply) {
  Result result;
  current_app_.store(id);
  server_name_.clear();
  const auto log = [this, id](const char* category, const std::string& detail) {
    if (log_) log_(id, "workshop", category, detail.c_str());
  };
  // Before Steam is asked anything: without a bottle there is nowhere to put the items.
  const auto prefix = workshop_bottle_ ? workshop_bottle_(id) : std::nullopt;
  if (!prefix || prefix->empty()) {
    log("no-bottle", "");
    result.failure = kWorkshopNoBottle;
    return result;
  }
  // The game's appinfo names the depot its items download from.
  const auto info = cm_.FetchAppInfo(session, {id}, cancel);
  if (cancel.load()) {
    result.canceled = true;
    return result;
  }
  if (!info.ok()) {
    log("app_info", CmErrorName(info.error));
    result.failure = "Could not reach Steam. Resume to try again.";
    result.retry_later = info.error == CmError::kNetwork || info.error == CmError::kTimeout;
    return result;
  }
  const auto buffer = info.buffers.find(id);
  if (buffer == info.buffers.end()) {
    log("app_info", "missing");
    result.failure = "Steam has no install details for this game.";
    return result;
  }
  const auto depot = WorkshopDepotId(id, buffer->second);
  WorkshopJobRequest request;
  request.app_id = id;
  request.prefix = *prefix;
  if (options.workshop_off) request.off = std::set<std::uint64_t>(options.workshop_off->begin(), options.workshop_off->end());
  request.all_on = options.workshop_all;
  request.subscriptions = [this, &session, id, log](const std::atomic<bool>& stop) {
    return FetchWorkshopSubscriptions(cm_, session, id, stop, [&log](const std::string& line) { log("subscriptions", line); });
  };
  request.download = MakeWorkshopDownloader(cm_, cdn_, session, id, depot);
  request.may_apply = may_apply;
  // The game was held only for that change; the job goes on downloading.
  request.applied = [&step] { if (step) step(InstallStep::kDownloading); };
  request.progress = [&progress](std::uint64_t done, std::uint64_t total) { if (progress) progress(done, total, 0); };
  request.log = [&log](const std::string& line) { log("sync", line); };
  if (step) step(InstallStep::kDownloading);
  const auto outcome = RunWorkshopJob(request, cancel);
  log("job", std::string("ok=") + (outcome.ok ? "1" : "0") + " canceled=" + (outcome.canceled ? "1" : "0") +
                 " retry=" + (outcome.retry_later ? "1" : "0") + " depot_is_app=" + (depot == id ? "1" : "0"));
  result.ok = outcome.ok;
  result.canceled = outcome.canceled;
  result.retry_later = outcome.retry_later;
  result.failure = outcome.failure;
  if (outcome.game_running) result.waiting = kWaitingForGame;
  return result;
}

InstallRunner::Result SteamInstallRunner::Run(const StoredSession& session, std::uint32_t id, const std::string& root,
                                           const InstallOptions& options, const std::atomic<bool>& cancel,
                                           const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                                           const std::function<void(InstallStep)>& step, bool update,
                                           const std::function<bool()>& may_apply) {
  Result result;
  current_app_.store(id);
  server_name_.clear();
  installer_.SetTuning(tuning_ ? tuning_() : DownloadTuning{});
  const auto account = session.steam_id;
  installer_.SetFastestCache([this, account] { return fastest_.Get(account); },
                             [this, account](const std::string& host) { fastest_.Remember(account, host); });
  auto log = [this, id](const char* step, const char* category, const char* detail) {
    if (log_) log_(id, step, category, detail);
  };
  const auto info = cm_.FetchAppInfo(session, {id}, cancel);
  if (cancel.load()) {
    result.canceled = true;
    return result;
  }
  if (!info.ok()) {
    log("app_info", CmErrorName(info.error), "");
    result.failure = "Could not reach Steam. Resume to try again.";
    result.retry_later = info.error == CmError::kNetwork || info.error == CmError::kTimeout;
    return result;
  }
  const auto buffer = info.buffers.find(id);
  const auto app = buffer == info.buffers.end() ? std::nullopt : ParseAppInfo(id, buffer->second);
  if (!app) {
    log("app_info", "missing", buffer == info.buffers.end() ? "no buffer" : "unparsable");
    result.failure = "Steam has no install details for this game.";
    return result;
  }
  // The appinfo of the game's DLC, for the depots a DLC app lists itself, and of the apps it borrows depots from, which
  // hold their manifests. Steam leaves out the ones it doesn't describe; a batch that fails only leaves its DLC's own
  // depots out of an install. An update that has such depots installed waits for Steam instead: without them it would
  // delete them.
  std::vector<AppInfo> dlc_apps;
  std::set<std::uint32_t> unfetched;
  CmError dlc_error = CmError::kNone;
  const auto sources = BorrowedDepotSources(*app);
  const auto borrowed_from = [&sources](std::uint32_t other) {
    return std::find(sources.begin(), sources.end(), other) != sources.end();
  };
  {
    const std::vector<std::uint32_t> dlc_ids = RelatedApps(*app);
    if (!sources.empty()) log("borrowed_app_info", "fetch", ("apps=" + IdText(sources)).c_str());
    for (std::size_t start = 0; start < dlc_ids.size(); start += kMaxAppInfoBatch) {
      const std::vector<std::uint32_t> batch(
          dlc_ids.begin() + static_cast<std::ptrdiff_t>(start),
          dlc_ids.begin() + static_cast<std::ptrdiff_t>(std::min(start + kMaxAppInfoBatch, dlc_ids.size())));
      const auto dlc_info = cm_.FetchAppInfo(session, batch, cancel);
      if (cancel.load()) {
        result.canceled = true;
        return result;
      }
      if (!dlc_info.ok()) {
        log("dlc_app_info", CmErrorName(dlc_info.error), ("apps=" + std::to_string(batch.size())).c_str());
        unfetched.insert(batch.begin(), batch.end());
        dlc_error = dlc_info.error;
        continue;
      }
      for (const auto dlc : batch) {
        const auto found = dlc_info.buffers.find(dlc);
        auto parsed = found == dlc_info.buffers.end() ? std::nullopt : ParseAppInfo(dlc, found->second);
        if (!parsed) {
          // Without the appinfo of the app it borrows from, an update would select only the game's own depots and
          // delete the borrowed ones.
          if (borrowed_from(dlc)) {
            unfetched.insert(dlc);
            log("borrowed_app_info", "missing", ("app=" + std::to_string(dlc)).c_str());
          }
          continue;
        }
        PrepareRelatedApp(*app, &*parsed);
        dlc_apps.push_back(std::move(*parsed));
      }
    }
  }
  if (update && !unfetched.empty())
    if (const auto record = installs::ReadInstallRecord(root + "/" + DepotInstaller::kInstallRecord);
        record && UpdateNeedsUnfetchedDlc(*record, id, unfetched)) {
      log("dlc_app_info", "update-blocked", "");
      result.failure = "Could not reach Steam. Resume to try again.";
      result.retry_later = dlc_error == CmError::kNetwork || dlc_error == CmError::kTimeout;
      return result;
    }
  // What the player turned off: this install's choice, and for an update what its install left out (unless the update
  // changes the DLC: then the choice is all of it).
  const auto excluded = ExcludedDlcFor(options, update,
                                       update ? installs::ReadInstallRecord(root + "/" + DepotInstaller::kInstallRecord)
                                              : std::nullopt);
  // A DLC change that turns on a DLC whose appinfo Steam didn't send would leave its depots out: it waits for Steam.
  if (update && options.dlc_choice && std::any_of(unfetched.begin(), unfetched.end(), [&](std::uint32_t dlc) {
        return !borrowed_from(dlc) && !excluded.count(dlc);
      })) {
    log("dlc_app_info", "dlc-change-blocked", "");
    result.failure = "Could not reach Steam. Resume to try again.";
    result.retry_later = dlc_error == CmError::kNetwork || dlc_error == CmError::kTimeout;
    return result;
  }
  InstallTarget target;
  target.app_id = id;
  target.excluded_dlc.assign(excluded.begin(), excluded.end());
  target.install_root = root;
  // The scripts the game's and its DLC's appinfo name; the installer keeps those the install holds.
  if (!app->install_script.empty()) target.named_install_scripts.push_back(app->install_script);
  for (const auto& dlc : dlc_apps)
    if (!dlc.install_script.empty()) target.named_install_scripts.push_back(dlc.install_script);
  // Like the reference, only depots this account's licenses grant are installed. Accounts with
  // thousands of licenses take a minute here (issue #47), so the player sees this step.
  if (step) step(InstallStep::kCheckingLicenses);
  // How long each part of this step takes, for the licences timing line below: it should never wait for the disk.
  const auto licenses_start = std::chrono::steady_clock::now();
  long long claim_ms = 0, entitlements_ms = 0, memory_ms = 0;
  // Refusals an earlier install couldn't write yet.
  FlushFreeDlcMemory(id);
  // Free DLC with Windows content the account doesn't own yet: asked for once, before the licenses
  // are read, so a grant is part of this install. Which DLC the account owns comes from the library's
  // last license read; the licenses read below settle what Steam refused.
  std::vector<std::uint32_t> claimed;
  std::optional<FreeLicenseResult> claim;
  std::set<std::uint32_t> refused_before;
  if (!app->dlc_app_ids.empty()) {
    const auto grant = licensed_ ? licensed_->Get(session.steam_id) : std::nullopt;
    if (free_dlc_memory_) refused_before = free_dlc_memory_->Load(account);
    if (!grant) {
      log("dlc", "claim", "skipped=no-licenses");
    } else {
      // Free DLC that is turned off isn't claimed: a claim stays on the account.
      auto not_asked = refused_before;
      not_asked.insert(excluded.begin(), excluded.end());
      claimed = FreeDlcCandidates(*app, dlc_apps, grant->apps, not_asked);
    }
  }
  if (!claimed.empty()) {
    log("dlc", "claim", ("requested=" + IdText(claimed)).c_str());
    const auto claim_start = std::chrono::steady_clock::now();
    claim = cm_.RequestFreeLicenses(session, claimed, kFreeDlcLicenseWaitMs, cancel);
    claim_ms = MsSince(claim_start);
    if (cancel.load()) {
      result.canceled = true;
      return result;
    }
    if (!claim->ok()) {
      // Not remembered: Steam may grant them another time.
      log("dlc", "claim", (std::string("error=") + CmErrorName(claim->error) + " eresult=" + std::to_string(claim->eresult)).c_str());
    } else {
      log("dlc", "claim", ("granted=" + IdText(claim->granted_apps) + " packages=" + IdText(claim->granted_packages)).c_str());
      if (!claim->granted_apps.empty() || !claim->granted_packages.empty())
        log("licences", claim->licenses_updated ? "waited" : "timeout", ("ms=" + std::to_string(claim->waited_ms)).c_str());
    }
  }
  const auto entitlements_start = std::chrono::steady_clock::now();
  const auto entitlements = cm_.FetchAcquisitionDates(session, cancel);
  entitlements_ms = MsSince(entitlements_start);
  if (cancel.load()) {
    result.canceled = true;
    return result;
  }
  if (!entitlements.ok()) {
    log("entitlements", CmErrorName(entitlements.error), "");
    result.failure = "Could not read this account's licenses. Resume to try again.";
    result.retry_later = entitlements.error == CmError::kNetwork || entitlements.error == CmError::kTimeout;
    return result;
  }
  // Logged at 0 too: a refusal below then shows whether Steam described every package. "none" is no error, which
  // tools/download_speed_report.py doesn't count as a failed install.
  log("entitlements", entitlements.skipped_packages ? "partial" : CmErrorName(CmError::kNone),
      ("skipped_packages=" + std::to_string(entitlements.skipped_packages)).c_str());
  // A game a Steam family member shares: which borrowed packages carry it. steam-cm.log names each
  // package's owner (family step=license).
  const bool family_shared = entitlements.shared_apps.count(id) > 0;
  if (family_shared) {
    std::vector<std::string> packages;
    for (const auto& [package, apps] : entitlements.package_apps)
      if (std::find(apps.begin(), apps.end(), id) != apps.end()) packages.push_back(std::to_string(package));
    for (const auto& line : FamilyLines("packages=", packages)) log("family", "shared", line.c_str());
  }
  // A DLC Steam answered for without granting it, that the licenses read now don't hold either, is not
  // free for this account: it is not asked for again. A grant of packages without app IDs can't be
  // told apart, so nothing is remembered then.
  if (claim) {
    const auto refused = FreeDlcRefusals(claimed, *claim, entitlements.owned_apps);
    if (!refused.empty()) {
      log("dlc", "claim", ("refused=" + IdText(refused)).c_str());
      // Never waits for the effective UID: while a game's preparation holds it, the refusals stay in memory (the
      // install sheet and later installs see them) and are written when it is free.
      if (free_dlc_memory_) {
        const auto memory_start = std::chrono::steady_clock::now();
        const auto saved = free_dlc_memory_->Remember(account, {refused.begin(), refused.end()});
        memory_ms = MsSince(memory_start);
        log("dlc", "memory", (std::string(FreeDlcSavedName(saved)) + " ms=" + std::to_string(memory_ms)).c_str());
      }
    }
  }
  const auto select_start = std::chrono::steady_clock::now();
  std::set<std::uint32_t> owned_apps = entitlements.owned_apps;
  owned_apps.insert(id);
  // The install sheet's choice, else the Settings download language.
  const std::string language =
      !options.language.empty() ? options.language : language_ ? language_() : std::string(kDefaultContentLanguage);
  DepotSelection selection;
  selection.language = language;
  if (!options.branch.empty()) selection.branch = options.branch;
  selection.excluded_dlc = excluded;
  SelectionResult selected;
  const bool any = SelectDepots(*app, dlc_apps, owned_apps, entitlements.owned_depots, selection, &selected);
  // Every depot left out and why, as depot:reason.
  if (!selected.rejected.empty()) {
    std::vector<std::string> rejected;
    for (const auto& depot : selected.rejected) rejected.push_back(std::to_string(depot.id) + ":" + depot.reason);
    for (const auto& line : FamilyLines("", rejected)) log("depots", "rejected", line.c_str());
  }
  // Each depot the game takes from another app: where its manifest came from and what became of it.
  for (const auto& report : DescribeBorrowedDepots(*app, dlc_apps, selected, entitlements.owned_depots, selection.branch))
    log("borrowed", report.outcome.c_str(), report.detail.c_str());
  log("licences", "timing",
      ("claim_ms=" + std::to_string(claim_ms) + " entitlements_ms=" + std::to_string(entitlements_ms) +
       " memory_ms=" + std::to_string(memory_ms) + " select_ms=" + std::to_string(MsSince(select_start)) +
       " total_ms=" + std::to_string(MsSince(licenses_start)))
          .c_str());
  auto missing = MissingBaseDepots(*app, entitlements.owned_depots, selected.depots);
  if (!missing.empty()) {
    // A game's soundtrack, sold separately, can be listed like its content. Only the app with the depot's ID tells
    // them apart, so it is read when an install would otherwise be refused.
    std::vector<AppInfo> depot_apps;
    for (std::size_t start = 0; start < missing.size(); start += kMaxAppInfoBatch) {
      const std::vector<std::uint32_t> batch(
          missing.begin() + static_cast<std::ptrdiff_t>(start),
          missing.begin() + static_cast<std::ptrdiff_t>(std::min(start + kMaxAppInfoBatch, missing.size())));
      const auto fetched = cm_.FetchAppInfo(session, batch, cancel);
      if (cancel.load()) {
        result.canceled = true;
        return result;
      }
      // Left in `hashed`: Steam has the appinfo, but its download failed. Any other app without a buffer doesn't exist
      // or isn't shown to this account, and its depot stays missing.
      const bool dropped = !fetched.hashed.empty();
      if (!fetched.ok() || dropped) {
        log("depot_app_info", fetched.ok() ? "http" : CmErrorName(fetched.error), ("apps=" + IdText(batch)).c_str());
        result.failure = "Could not reach Steam. Resume to try again.";
        result.retry_later = dropped || fetched.error == CmError::kNetwork || fetched.error == CmError::kTimeout;
        return result;
      }
      for (const auto& [depot_app, text] : fetched.buffers)
        if (auto parsed = ParseAppInfo(depot_app, text)) depot_apps.push_back(std::move(*parsed));
    }
    if (const auto soundtracks = SoundtrackDepots(*app, depot_apps); !soundtracks.empty()) {
      log("depots", "soundtrack", ("unowned=" + IdText({soundtracks.begin(), soundtracks.end()})).c_str());
      missing = MissingBaseDepots(*app, entitlements.owned_depots, selected.depots, soundtracks);
    }
  }
  if (!any) {
    log("depots", "none", selected.reason.c_str());
    // Only DLC selected: when the licenses leave the game's content out, that is what the player is told.
    result.failure = !missing.empty() ? "Steam didn't grant access to part of this game."
                     : selected.depots.empty() ? "No Windows content to install."
                                               : "This version has no content of the game itself.";
    return result;
  }
  target.depots = std::move(selected.depots);
  // The language the game's depots resolve to, which the Steamworks emulator then reports.
  const std::string effective_language = selected.effective_language;
  target.branch = selection.branch;
  target.language = effective_language;
  if (!missing.empty()) {
    std::string ids;
    for (const auto depot : missing) ids += (ids.empty() ? "" : " ") + std::to_string(depot);
    log("depots", "partial", ("unowned=" + ids).c_str());
    // Which licenses carry the game and what they grant, against the app's depots.
    std::string packages;
    for (const auto& [package, apps] : entitlements.package_apps) {
      if (std::find(apps.begin(), apps.end(), id) == apps.end()) continue;
      packages += " " + std::to_string(package) + ":";
      const auto depots = entitlements.package_depots.find(package);
      if (depots != entitlements.package_depots.end())
        for (const auto depot : depots->second) packages += std::to_string(depot) + ",";
    }
    log("depots", "licenses", packages.c_str());
    std::string listed;
    for (const auto& depot : app->depots)
      listed += " " + std::to_string(depot.id) + ":" + std::to_string(depot.size) + ":" + depot.os_list + ":" +
                (depot.depot_from_app ? "from" + std::to_string(*depot.depot_from_app) : "") +
                (depot.shared_install ? "shared" : "") + (depot.is_dlc ? "dlc" : "") + ":" +
                (entitlements.owned_depots.count(depot.id) ? "owned" : "-") + ":" + depot.name;
    log("depots", "listed", listed.c_str());
    result.failure = "Steam didn't grant access to part of this game.";
    return result;
  }
  // The selection keeps Steam's listing order: it is the depot mounting order.
  std::string selected_ids;
  for (const auto& depot : target.depots) selected_ids += (selected_ids.empty() ? "" : " ") + std::to_string(depot.id);
  log("depots", "selected", selected_ids.c_str());
  log("depots", "language", ("requested=" + language + " effective=" + effective_language).c_str());
  if (family_shared) {
    // Which packages grant each selected depot, as depot:package/package.
    std::vector<std::string> grants;
    for (const auto& depot : target.depots) {
      std::string grant = std::to_string(depot.id) + ":";
      std::size_t found = 0;
      for (const auto& [package, depots] : entitlements.package_depots)
        if (std::find(depots.begin(), depots.end(), depot.id) != depots.end())
          grant += (found++ ? "/" : "") + std::to_string(package);
      grants.push_back(found ? grant : grant + "none");
    }
    for (const auto& line : FamilyLines("depots=", grants)) log("family", "depots", line.c_str());
  }
  // A game sold with a CD key: the account's key, which Steam's client hands to the game's install script on its first
  // start (DOOM 3's base\doomkey). Asked for while the session is at hand; a game Steam has no key for still installs,
  // and the key itself is never logged.
  std::optional<runtime::LegacyKey> legacy_key;
  if (!app->legacy_key_method.empty() && !app->legacy_key_location.empty()) {
    const auto fetched = cm_.FetchLegacyGameKey(session, id, cancel);
    if (fetched.ok()) legacy_key = runtime::LegacyKey{app->legacy_key_method, app->legacy_key_location, fetched.key};
    log("legacy_key", fetched.ok() ? "found" : "missing",
        (std::string("error=") + CmErrorName(fetched.error) + " eresult=" + std::to_string(fetched.eresult)).c_str());
  }
  // What the Steamworks emulator needs later, while the licenses are at hand: installed depots and owned DLC.
  const auto write_facts = [&](const std::string& folder, const std::vector<std::uint32_t>& skipped) {
    std::vector<std::uint32_t> depots, dlc;
    for (const auto& depot : target.depots)
      if (std::find(skipped.begin(), skipped.end(), depot.id) == skipped.end()) depots.push_back(depot.id);
    // Owned DLC, claimed ones included, and any DLC whose content is installed. DLC that is turned off isn't there
    // for the game: it would look for files the install left out.
    for (const auto app_id : app->dlc_app_ids)
      if (app_id != id && entitlements.owned_apps.count(app_id) && !excluded.count(app_id) &&
          std::find(dlc.begin(), dlc.end(), app_id) == dlc.end())
        dlc.push_back(app_id);
    for (const auto& depot : target.depots)
      if (depot.owner_app != 0 && depot.owner_app != id &&
          std::find(dlc.begin(), dlc.end(), depot.owner_app) == dlc.end())
        dlc.push_back(depot.owner_app);
    // The Source SDK Base apps the account owns, which a Source engine game can check before it starts.
    std::vector<std::uint32_t> sdk_apps;
    for (const auto app_id : runtime::kSourceSdkBaseApps)
      if (app_id != id && entitlements.owned_apps.count(app_id)) sdk_apps.push_back(app_id);
    // The game's Cloud save folders in the Windows user folder, which the bottle gets before the game starts.
    const auto saves = cloud::ProfileSaveFolders(app->cloud, id);
    const bool written = runtime::WriteSteamworksFacts(folder, depots, dlc, effective_language, target.excluded_dlc,
                                                       sdk_apps, sdk_apps.empty() ? 0 : account, saves);
    // The key goes in with the facts. One that can't be written leaves the game as it would be without a key.
    if (legacy_key && !runtime::WriteLegacyKey(folder, *legacy_key)) log("legacy_key", "write-failed", "");
    if (!written) log("steamworks_facts", "write-failed", folder.c_str());
    else
      log("steamworks_facts", "written",
          ("depots=" + std::to_string(depots.size()) + " dlc=" + std::to_string(dlc.size()) + " listed=" +
           std::to_string(app->dlc_app_ids.size()) + " saves=" + std::to_string(saves.size()))
              .c_str());
    return written;
  };
  // The facts go in place with the record: a game with a record has them, with the DLC it left out.
  target.update = update;
  // Steam's CEG programs as the depot has them, for Steam to complete again at the next start.
  if (update && options.restore_drm_programs) {
    target.restore = runtime::FindSteamCegExecutables(root);
    std::string names;
    for (const auto& path : target.restore) names += (names.empty() ? "" : ",") + path;
    log("drm_programs", "restore", ("count=" + std::to_string(target.restore.size()) + " paths=" + names).c_str());
    // Asked for the programs and none was found: a plain update would say it restored them.
    if (target.restore.empty()) {
      result.failure = "Playden found no program with Steam's DRM in the game's folder.";
      return result;
    }
  }
  target.before_apply = write_facts;
  if (update) target.may_apply = may_apply;
  if (step) step(InstallStep::kDownloading);
  InstallPhase phase = InstallPhase::kDownloading;
  const auto outcome = installer_.Run(session, target, cancel, [&](const InstallProgress& state) {
    server_name_ = state.server_name;
    if (state.phase != phase) {
      phase = state.phase;
      if (step) step(phase == InstallPhase::kCheckingFiles ? InstallStep::kCheckingFiles
                     : phase == InstallPhase::kApplying  ? InstallStep::kApplying
                                                         : InstallStep::kDownloading);
    }
    if (!progress) return;
    if (phase == InstallPhase::kCheckingFiles) progress(state.checked_bytes, state.check_bytes, 0);
    else if (phase == InstallPhase::kDownloading) progress(state.download_done, state.download_total, state.held_bytes);
  });
  // What Steam answered for each borrowed depot's key and manifest request code.
  for (const auto& depot : target.depots) {
    if (!depot.depot_from_app || *depot.depot_from_app == id) continue;
    const auto answer = std::find_if(outcome.depot_answers.begin(), outcome.depot_answers.end(),
                                     [&depot](const auto& entry) { return entry.first == depot.id; });
    log("borrowed", "access",
        ("depot=" + std::to_string(depot.id) + " " + (answer == outcome.depot_answers.end() ? "not-asked" : answer->second))
            .c_str());
  }
  if (!outcome.skipped_depots.empty()) {
    std::string skipped;
    for (const auto id : outcome.skipped_depots) skipped += (skipped.empty() ? "" : " ") + std::to_string(id);
    log("depots", "skipped", ("borrowed-refused=" + skipped).c_str());
  }
  log("install", InstallErrorName(outcome.error), outcome.detail.c_str());
  result.ok = outcome.error == InstallError::kNone;
  result.canceled = outcome.error == InstallError::kCanceled;
  // A running game holds the update back: it waits, its downloads kept, and tries again.
  result.retry_later = outcome.error == InstallError::kNetwork || outcome.error == InstallError::kGameRunning;
  if (outcome.error == InstallError::kGameRunning) result.waiting = kWaitingForGame;
  result.failure = InstallFailureText(outcome.error);
  result.install_bytes = outcome.progress.install_total;
  return result;
}

}  // namespace playden::steam
