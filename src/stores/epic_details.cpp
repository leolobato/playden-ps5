// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic_details.h"

#include "epic/api.h"
#include "epic/language_tags.h"
#include "epic/manifest.h"
#include "epic/plan_file.h"
#include "epic/path_rules.h"
#include "epic/update_diff.h"

#include <sys/stat.h>

#include <cerrno>
#include <cstdio>

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

namespace playden::stores {
namespace {

bool NormalizeRelativeLaunchExe(std::string_view raw, std::string* normalized) {
  while (!raw.empty() && (raw.front() == '/' || raw.front() == '\\')) raw.remove_prefix(1);
  if (raw.empty() || raw.size() > 512) return false;
  if (raw.size() >= 2 && raw[1] == ':') return false;  // Windows drive-letter path

  std::string out;
  out.reserve(raw.size());
  std::size_t seg_start = 0;
  for (std::size_t i = 0; i <= raw.size(); ++i) {
    const bool sep = i == raw.size() || raw[i] == '/' || raw[i] == '\\';
    if (!sep) {
      const unsigned char c = static_cast<unsigned char>(raw[i]);
      if (c < 0x20) return false;
      continue;
    }
    const std::string_view seg = raw.substr(seg_start, i - seg_start);
    seg_start = i + 1;
    if (seg.empty() || seg == ".") continue;
    if (seg == "..") return false;
    if (!out.empty()) out.push_back('/');
    out.append(seg);
  }
  if (out.empty()) return false;
  *normalized = std::move(out);
  return true;
}

// The builds an update installs, as the measure cache keys them: the base game's, then each DLC's.
std::string BuildKey(const std::string& build_version, const std::string& sha1,
                     const std::vector<epic::DlcBuildId>& dlc) {
  std::string key = build_version + "\n" + sha1;
  for (const auto& d : dlc) key += "\n" + d.catalog_item_id + "\t" + d.build_version + "\t" + d.manifest_sha1;
  return key;
}

std::string JoinArguments(std::string_view a, std::string_view b) {
  while (!a.empty() && a.front() == ' ') a.remove_prefix(1);
  while (!a.empty() && a.back() == ' ') a.remove_suffix(1);
  while (!b.empty() && b.front() == ' ') b.remove_prefix(1);
  while (!b.empty() && b.back() == ' ') b.remove_suffix(1);
  if (a.empty()) return std::string(b);
  if (b.empty()) return std::string(a);
  std::string joined;
  joined.reserve(a.size() + 1 + b.size());
  joined.append(a);
  joined.push_back(' ');
  joined.append(b);
  return joined;
}

}  // namespace

EpicDetailsSource::EpicDetailsSource(epic::Session& session, std::function<epic::Transport()> make_transport,
                                     std::string user_root, LogSink log)
    : session_(session),
      make_transport_(std::move(make_transport)),
      catalog_cache_(std::move(user_root)),
      log_(std::move(log)) {
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) == 0) {
    pthread_attr_setstacksize(&attr, kWorkerStackBytes);
    auto* self = this;
    started_ = pthread_create(
                   &worker_, &attr,
                   +[](void* arg) -> void* {
                     static_cast<EpicDetailsSource*>(arg)->Run();
                     return nullptr;
                   },
                   self) == 0;
    pthread_attr_destroy(&attr);
  }
}

EpicDetailsSource::~EpicDetailsSource() { Shutdown(); }

void EpicDetailsSource::SetInstalled(InstalledLookup installed) { installed_ = std::move(installed); }

void EpicDetailsSource::SetInstallRoot(RootLookup root) { install_root_ = std::move(root); }

void EpicDetailsSource::SetContentLanguage(std::function<std::string()> language) {
  content_language_ = std::move(language);
}

void EpicDetailsSource::Log(const std::string& line) const {
  if (log_) log_(line);
}

void EpicDetailsSource::Request(const GameId& id, std::uint64_t generation) {
  Queue(id, generation, false, false);
}

void EpicDetailsSource::RequestFirst(const GameId& id, std::uint64_t generation) {
  Queue(id, generation, true, false);
}

void EpicDetailsSource::Refresh(const GameId& id, std::uint64_t generation, bool first) {
  Queue(id, generation, first, true);
}

void EpicDetailsSource::ResetLocked(std::uint64_t generation) {
  generation_ = generation;
  if (active_cancel_) active_cancel_->store(true);
  pending_.clear();
  requested_.clear();
  events_.clear();
  check_ = {};
  check_pending_.clear();
  check_waiting_.clear();
  ++check_serial_;
  measure_pending_.clear();
  measure_requested_.clear();
  measured_.clear();
}

void EpicDetailsSource::Invalidate(std::uint64_t generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (generation < generation_) return;
  ResetLocked(generation);
  wake_.notify_all();
}

void EpicDetailsSource::Queue(const GameId& id, std::uint64_t generation, bool first, bool again) {
  if (id.store != Store::kEpic || !id.valid() || generation == 0) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || !started_ || generation < generation_) return;
  if (generation > generation_) ResetLocked(generation);
  if (again) requested_.erase(id);
  if (requested_.count(id)) {
    if (first) {
      const auto it = std::find(pending_.begin(), pending_.end(), id);
      if (it != pending_.end() && it != pending_.begin()) {
        pending_.erase(it);
        pending_.push_front(id);
      }
    }
    return;
  }
  if (pending_.size() >= kMaximumPending) {
    if (!first) return;
    requested_.erase(pending_.back());
    pending_.pop_back();
  }
  requested_.insert(id);
  if (first) pending_.push_front(id);
  else pending_.push_back(id);
  wake_.notify_all();
}

bool EpicDetailsSource::CheckRoomLocked() const {
  const auto waiting = std::count_if(events_.begin(), events_.end(), [](const Event& event) { return event.check != 0; });
  return static_cast<std::size_t>(waiting) < kMaximumEvents;
}

void EpicDetailsSource::PushLocked(GameDetails details, std::uint64_t check) {
  // kMaximumEvents pages' answers waiting: the oldest goes (its page asks again). A check's answers are never dropped
  // and never push a page's out: the worker takes no more of the check while kMaximumEvents of them wait.
  if (check == 0) {
    const auto pages = std::count_if(events_.begin(), events_.end(), [](const Event& event) { return event.check == 0; });
    if (static_cast<std::size_t>(pages) >= kMaximumEvents) {
      const auto page =
          std::find_if(events_.begin(), events_.end(), [](const Event& event) { return event.check == 0; });
      requested_.erase(page->details.id);
      events_.erase(page);
    }
  }
  events_.push_back({std::move(details), check});
}

std::vector<GameDetails> EpicDetailsSource::Pump(std::size_t maximum) {
  std::vector<GameDetails> out;
  bool taken = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    while (!events_.empty() && out.size() < maximum) {
      auto& event = events_.front();
      if (event.details.account_generation == generation_) {
        // The check counts a game once its answer is handed out, so its progress never runs ahead of the answers.
        if (event.check != 0 && event.check == check_serial_ && check_waiting_.erase(event.details.id)) {
          ++check_.answered;
          if (event.details.failed) ++check_.failed;
        }
        out.push_back(std::move(event.details));
      }
      events_.pop_front();
      taken = true;
    }
  }
  // Room for the check's next answers.
  if (taken) wake_.notify_all();
  return out;
}

bool EpicDetailsSource::CheckInstalled(const std::vector<GameId>& ids, std::uint64_t generation) {
  if (generation == 0) return false;
  std::deque<GameId> games;
  std::set<GameId> seen;
  for (const auto& id : ids)
    if (id.store == Store::kEpic && id.valid() && seen.insert(id).second) games.push_back(id);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !started_ || generation < generation_) return false;
    if (generation != generation_) ResetLocked(generation);
    if (check_.total && !check_.done()) return false;
    if (games.empty()) return false;
    check_ = {};
    check_waiting_.clear();
    ++check_serial_;
    check_.account_generation = generation;
    check_.total = games.size();
    check_pending_ = std::move(games);
    assets_stale_.store(true);
  }
  wake_.notify_all();
  return true;
}

steam::InstalledCheck EpicDetailsSource::CheckProgress() {
  std::lock_guard<std::mutex> lock(mutex_);
  return check_;
}

bool EpicDetailsSource::Measure(const steam::SizeRequest& request, std::uint64_t generation) {
  if (!request.update || request.id.store != Store::kEpic || !request.id.valid() || generation == 0) return false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !started_ || generation < generation_) return false;
    if (generation != generation_) ResetLocked(generation);
    if (measure_requested_.count(request)) return true;
    if (measure_pending_.size() >= kMaximumPending) return false;
    measure_requested_.insert(request);
    measure_pending_.push_back(request);
  }
  wake_.notify_all();
  return true;
}

std::vector<steam::MeasuredSize> EpicDetailsSource::PumpMeasured() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<steam::MeasuredSize> result;
  for (auto& size : measured_)
    if (size.account_generation == generation_) result.push_back(std::move(size));
  measured_.clear();
  return result;
}

void EpicDetailsSource::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (joined_) return;
    stopping_ = true;
    if (active_cancel_) active_cancel_->store(true);
    pending_.clear();
    check_pending_.clear();
    measure_pending_.clear();
    events_.clear();
  }
  wake_.notify_all();
  if (started_) pthread_join(worker_, nullptr);
  std::lock_guard<std::mutex> lock(mutex_);
  joined_ = true;
}

void EpicDetailsSource::EnsureTransport() {
  if (transport_made_) return;
  transport_ = make_transport_ ? make_transport_() : epic::Transport{};
  if (!transport_) {
    transport_ = [](const steam::HttpRequest&, const std::atomic<bool>&) {
      steam::HttpResponse r;
      r.error = steam::HttpError::kInitializationFailed;
      return r;
    };
  }
  transport_made_ = true;
}

void EpicDetailsSource::Run() {
  for (;;) {
    enum class Job { kPage, kCheck, kMeasure };
    Job job = Job::kPage;
    GameId id;
    steam::SizeRequest size;
    std::uint64_t generation = 0, check = 0;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [this] {
        return stopping_ || !pending_.empty() || (!check_pending_.empty() && CheckRoomLocked()) ||
               !measure_pending_.empty();
      });
      if (stopping_) return;
      // Pages first, then the installed check, then updates' sizes.
      if (!pending_.empty()) {
        id = pending_.front();
        pending_.pop_front();
      } else if (!check_pending_.empty() && CheckRoomLocked()) {
        job = Job::kCheck;
        id = check_pending_.front();
        check_pending_.pop_front();
        ++check_.asked;
        check_waiting_.insert(id);
        requested_.insert(id);
        check = check_serial_;
      } else {
        job = Job::kMeasure;
        size = measure_pending_.front();
        measure_pending_.pop_front();
      }
      generation = generation_;
      active_cancel_ = cancel;
    }
    EnsureTransport();
    if (job == Job::kMeasure) {
      auto measured = MeasureUpdate(size, generation, *cancel);
      std::lock_guard<std::mutex> lock(mutex_);
      if (active_cancel_ == cancel) active_cancel_.reset();
      if (stopping_) return;
      if (cancel->load() || generation != generation_) continue;
      measure_requested_.erase(size);
      measured_.push_back(std::move(measured));
      continue;
    }
    GameDetails details = Fetch(id, generation, *cancel);
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_cancel_ == cancel) active_cancel_.reset();
    if (stopping_) return;
    // Invalidate, or a newer sign-in, came meanwhile: the answer is dropped.
    if (cancel->load() || generation != generation_) continue;
    if (details.failed) requested_.erase(id);
    PushLocked(std::move(details), check);
  }
}

bool EpicDetailsSource::EnsureOwnedAssets(std::string_view access_token, std::uint64_t session_gen,
                                          const std::atomic<bool>& cancel, epic::ApiStatus* out_status) {
  if (assets_session_gen_ == session_gen && !assets_by_catalog_.empty() && !assets_stale_.exchange(false)) {
    *out_status = epic::ApiStatus::kOk;
    return true;
  }
  auto cfg = session_.config();
  const auto assets = epic::FetchWindowsAssets(transport_, cfg, access_token, cancel);
  if (assets.status != epic::ApiStatus::kOk) {
    cfg.Wipe();
    *out_status = assets.status;
    return false;
  }
  const auto records = epic::FetchLibraryRecords(transport_, cfg, access_token, cancel);
  cfg.Wipe();
  if (records.status != epic::ApiStatus::kOk) {
    *out_status = records.status;
    return false;
  }
  const auto selected = epic::SelectLibraryAssets(assets.assets, records.records);
  assets_by_catalog_.clear();
  for (const auto& entry : selected.candidates) {
    assets_by_catalog_[entry.asset.catalog_item_id] = entry.asset;
  }
  assets_session_gen_ = session_gen;
  *out_status = epic::ApiStatus::kOk;
  return true;
}

bool EpicDetailsSource::Ready(const std::atomic<bool>& cancel, epic::AccessToken* token, epic::ApiStatus* status) {
  *token = session_.Token(cancel);
  if (token->status != epic::AccessToken::Status::kOk) {
    *status = token->status == epic::AccessToken::Status::kNetwork ? epic::ApiStatus::kNetwork
                                                                    : epic::ApiStatus::kUnauthorized;
    return false;
  }
  *status = epic::ApiStatus::kNetwork;
  if (!EnsureOwnedAssets(token->token, token->generation, cancel, status) &&
      *status == epic::ApiStatus::kUnauthorized) {
    session_.InvalidateAccessToken(token->generation, token->token);
    token->Wipe();
    *token = session_.Token(cancel);
    if (token->status == epic::AccessToken::Status::kOk) EnsureOwnedAssets(token->token, token->generation, cancel, status);
  }
  return *status == epic::ApiStatus::kOk;
}

GameDetails EpicDetailsSource::Fetch(const GameId& id, std::uint64_t generation, const std::atomic<bool>& cancel) {
  GameDetails out;
  out.id = id;
  out.account_generation = generation;
  // An installed game: whether Epic's live build is still the one it holds.
  const auto record = installed_ ? installed_(id) : std::nullopt;
  const auto no_update = [&] {
    if (record) Log("details update result=none");
  };
  const auto not_installable = [&](const char* reason, const char* kind) {
    out.available = true;
    out.windows_installable = false;
    out.reason = reason;
    Log(std::string("details result=") + kind);
    no_update();
    return out;
  };

  epic::AccessToken token;
  epic::ApiStatus assets_status = epic::ApiStatus::kNetwork;
  if (!Ready(cancel, &token, &assets_status)) {
    const bool no_token = token.status != epic::AccessToken::Status::kOk;
    token.Wipe();
    out.failed = true;
    Log(no_token ? "details result=no_token" : "details result=assets_failed");
    return out;
  }

  const auto found_asset = assets_by_catalog_.find(id.value);
  if (found_asset == assets_by_catalog_.end()) {
    token.Wipe();
    return not_installable(kNoWindowsReason, "no_windows");
  }
  const auto asset = found_asset->second;

  std::optional<epic::CatalogItem> catalog;
  // An item saved before the cache kept program names is read again: the page's sizes depend on them.
  // The cache doesn't wait for the effective UID: during a runtime batch (a preparation, a delete, its startup, minutes
  // long) the page asks Epic instead of staying on "Checking Epic…" until the batch ends (#1439).
  bool cache_busy = false;
  auto cached = catalog_cache_.LoadIfFree(asset.namespace_id, asset.catalog_item_id, &cache_busy);
  if (cache_busy) Log("details catalog cache=busy");
  if (cached && cached->process_names_known) {
    catalog = std::move(cached->item);
  } else {
    auto cfg = session_.config();
    auto fetched = epic::FetchCatalogItem(transport_, cfg, asset.namespace_id, asset.catalog_item_id, token.token, "US",
                                          "en-US", cancel);
    cfg.Wipe();
    if (fetched.status == epic::ApiStatus::kOk) {
      if (fetched.item.namespace_id.empty()) fetched.item.namespace_id = asset.namespace_id;
      // Not saved after a busy read: the saved item may be the library's fresh one, which this would age (a later page
      // or the library saves it). Busy now: not saved this time either.
      bool save_busy = false;
      if (!cache_busy) catalog_cache_.SaveIfFree(epic::CachedCatalogItem{0, fetched.item}, &save_busy);
      catalog = std::move(fetched.item);
    } else if (fetched.status == epic::ApiStatus::kNotFound) {
      token.Wipe();
      return not_installable(kNoWindowsReason, "catalog_missing");
    } else if (cache_busy && (cached = catalog_cache_.Load(asset.namespace_id, asset.catalog_item_id))) {
      // Epic didn't answer during a batch: the saved item, once the batch is over, rather than no answer at all.
      catalog = std::move(cached->item);
    } else if (cached) {
      catalog = std::move(cached->item);  // Epic didn't answer: the older saved item still does
    } else {
      token.Wipe();
      out.failed = true;
      Log("details result=catalog_failed");
      return out;
    }
  }

  if (!catalog->third_party_store.empty()) {
    token.Wipe();
    return not_installable(kPartnerLauncherReason, "partner_launcher");
  }

  auto cfg = session_.config();
  auto loc = epic::FetchManifestLocation(transport_, cfg, asset.namespace_id, asset.catalog_item_id, asset.app_name,
                                         token.token, cancel);
  token.Wipe();
  if (loc.status == epic::ApiStatus::kNotFound) {
    cfg.Wipe();
    return not_installable(kNoWindowsReason, "manifest_missing");
  }
  if (loc.status != epic::ApiStatus::kOk) {
    cfg.Wipe();
    out.failed = true;
    Log("details result=manifest_loc_failed");
    return out;
  }
  latest_builds_[id.value] = loc.location.build_version + "\n" + loc.location.sha1;

  auto raw = epic::DownloadVerifiedManifest(transport_, cfg, loc.location, cancel);
  cfg.Wipe();
  if (raw.status != epic::ApiStatus::kOk) {
    loc.location.WipeSecrets();
    out.failed = true;
    Log("details result=manifest_download_failed");
    return out;
  }

  epic::Manifest manifest;
  const auto parsed = epic::ParseManifest(raw.bytes.data(), raw.bytes.size(), loc.location.secrets, &manifest);
  loc.location.WipeSecrets();
  raw.bytes = {};
  if (parsed != epic::ManifestStatus::kOk) {
    out.failed = true;
    Log("details result=manifest_parse_failed");
    return out;
  }

  std::string launch_exe;
  if (!NormalizeRelativeLaunchExe(manifest.meta.launch_exe, &launch_exe)) {
    return not_installable(kNoWindowsReason, "no_launch_exe");
  }

  // The game runs as programs this build doesn't have: the build is the game's own installer or launcher (League of
  // Legends: Riot's installer), which fetches the game later. Its size isn't the game's, so none is given.
  const bool installer_only =
      !catalog->process_names.empty() && !epic::ManifestHasProgram(manifest, catalog->process_names);
  // The files a language takes (#1484): an installed game's own selection (its record's language, or every file),
  // otherwise Settings › Game language's. Each language the build can be installed in gets its own sizes, for the
  // install sheet's Language row.
  std::string language;
  if (record && record->epic) language = record->epic->by_language ? record->language : std::string();
  else if (content_language_) language = content_language_();
  const auto measure = [&manifest](const std::string& in) {
    const auto chosen = epic::SelectLanguage(manifest, in);
    return epic::MeasureManifestSelection(manifest, chosen.by_language ? &chosen.tags : nullptr);
  };
  const auto sizes = measure(language);
  if (auto languages = epic::ManifestLanguages(manifest); languages.size() >= 2) {
    AppVersion version;
    version.name = "public";
    if (!installer_only) {
      version.download_bytes = sizes.download_bytes;
      version.install_bytes = sizes.install_bytes;
      for (const auto& code : languages) {
        const auto each = measure(code);
        version.languages.push_back({code, each.download_bytes, each.install_bytes});
      }
    }
    out.versions.push_back(std::move(version));
    out.languages = std::move(languages);
  }
  const std::string launch_command = manifest.meta.launch_command;
  manifest = epic::Manifest{};
  out.available = true;
  out.windows_installable = true;
  out.install_dir = catalog->folder_name;
  LaunchOption launch;
  launch.executable = std::move(launch_exe);
  launch.arguments = JoinArguments(launch_command, catalog->additional_command_line);
  out.launches.push_back(std::move(launch));
  Log(installer_only ? "details result=ok sizes=installer_only" : "details result=ok");

  // The owned DLC an install takes (#1483): an installed game's record names the DLC it holds and left out.
  std::vector<std::string> record_excluded, record_selected;
  if (record && record->epic) {
    record_excluded = record->epic->excluded_dlc;
    record_selected = record->epic->selected_dlc;
  }
  std::vector<LiveDlc> dlc;
  const bool dlc_known = FetchLiveDlc(*catalog, {}, record_selected, /*keep_manifests=*/false, cancel, &dlc);
  if (!dlc_known && record) {
    // An installed game's answer would say its DLC are gone or current: no answer, so the update list keeps what it had
    // and the check counts as failed (asked again).
    latest_builds_.erase(id.value);
    out = GameDetails{};
    out.id = id;
    out.account_generation = generation;
    out.failed = true;
    Log("details result=dlc_failed");
    return out;
  }
  if (!dlc_known) {
    dlc.clear();
    Log("details dlc result=failed");
  } else if (!catalog->dlc_catalog_ids.empty() || !dlc.empty()) {
    // How many DLC the catalog lists, and how many owned ones (listed or not) Epic has a build of.
    char line[96];
    std::snprintf(line, sizeof(line), "details dlc listed=%zu live=%zu", catalog->dlc_catalog_ids.size(), dlc.size());
    Log(line);
  }
  std::uint64_t download_bytes = sizes.download_bytes, install_bytes = sizes.install_bytes;
  const auto in = [](const std::vector<std::string>& list, const std::string& id) {
    return std::find(list.begin(), list.end(), id) != list.end();
  };
  std::vector<epic::DlcBuildId> update_dlc;  // what an update installs: the owned DLC the record doesn't leave out
  for (const auto& d : dlc) {
    DlcChoice choice;
    choice.id = GameId::Epic(d.asset.catalog_item_id);
    choice.name = d.title;
    choice.download_bytes = d.download_bytes;
    choice.install_bytes = d.install_bytes;
    out.dlc.push_back(std::move(choice));
    if (in(record_excluded, d.asset.catalog_item_id)) continue;
    download_bytes += d.download_bytes;
    install_bytes += d.install_bytes;
    update_dlc.push_back({d.asset.catalog_item_id, d.build_version, d.manifest_sha1});
  }
  // A DLC the install holds that this account doesn't have a build of (another account installed it): listed too, so
  // Manage DLC can turn it off. Nothing to download; an update while it's on stops (EpicInstaller kDlcUnavailable).
  for (const auto& held : record_selected) {
    const auto dlc_id = GameId::Epic(held);
    if (!dlc_id.valid() || dlc_id == id ||
        std::any_of(out.dlc.begin(), out.dlc.end(), [&](const DlcChoice& c) { return c.id == dlc_id; }))
      continue;
    DlcChoice choice;
    choice.id = dlc_id;
    bool busy = false;
    if (auto cached = catalog_cache_.LoadIfFree(asset.namespace_id, held, &busy)) choice.name = cached->item.title;
    out.dlc.push_back(std::move(choice));
  }
  if (dlc_known) latest_builds_[id.value] = BuildKey(loc.location.build_version, loc.location.sha1, update_dlc);
  if (!installer_only) {
    out.download_bytes = download_bytes;
    out.install_bytes = install_bytes;
    // The Language row's sizes take the same DLC as the total: a DLC's files don't depend on the language.
    for (auto& version : out.versions) {
      version.download_bytes += download_bytes - sizes.download_bytes;
      version.install_bytes += install_bytes - sizes.install_bytes;
      for (auto& each : version.languages) {
        each.download_bytes += download_bytes - sizes.download_bytes;
        each.install_bytes += install_bytes - sizes.install_bytes;
      }
    }
  }
  if (record) {
    // Builds are opaque: another build version or another manifest is an update, the base game's or a DLC's.
    const char* update = "none";
    if (record->epic) {
      update = "current";
      bool newer =
          loc.location.build_version != record->epic->build_version || loc.location.sha1 != record->epic->manifest_sha1;
      for (const auto& d : dlc) {
        if (in(record_excluded, d.asset.catalog_item_id)) continue;
        const auto& builds = record->epic->dlc_builds;
        const auto held = std::find_if(builds.begin(), builds.end(), [&](const installs::EpicDlcBuild& b) {
          return b.catalog_item_id == d.asset.catalog_item_id;
        });
        if (held == builds.end()) {
          // Not held and not left out: bought since, or never installed (an install from before DLC were).
          if (d.install_bytes != 0) out.update.new_dlc = true;
        } else if (held->build_version != d.build_version || held->manifest_sha1 != d.manifest_sha1) {
          newer = true;
        }
      }
      if (newer || out.update.new_dlc) {
        out.update.newer = newer;
        out.update.target = epic::UpdateTarget(loc.location.build_version, loc.location.sha1, update_dlc);
        update = newer ? "newer" : "new_dlc";
      }
    }
    Log(std::string("details update result=") + update);
  }
  loc.location.WipeSecrets();
  return out;
}

bool EpicDetailsSource::FetchLiveDlc(const epic::CatalogItem& catalog, const std::vector<std::string>& excluded,
                                     const std::vector<std::string>& known, bool keep_manifests,
                                     const std::atomic<bool>& cancel, std::vector<LiveDlc>* out, bool* too_big) {
  out->clear();
  if (too_big) *too_big = false;
  std::vector<epic::Asset> assets;
  for (const auto& [id, asset] : assets_by_catalog_) assets.push_back(asset);
  std::string namespace_id = catalog.namespace_id;
  if (const auto base = assets_by_catalog_.find(catalog.id); base != assets_by_catalog_.end())
    namespace_id = base->second.namespace_id;
  const auto candidates = epic::UnlistedDlcCandidates(catalog, namespace_id, assets);
  if (catalog.dlc_catalog_ids.empty() && known.empty() && candidates.empty()) return true;
  auto token = session_.Token(cancel);
  if (token.status != epic::AccessToken::Status::kOk) {
    token.Wipe();
    return false;
  }
  // The DLC the game's list leaves out, by their own catalog items' main game: the cache's (the library keeps every
  // owned item's), or Epic's.
  std::vector<std::string> with_unlisted = known;
  for (const auto& candidate : candidates) {
    if (std::find(with_unlisted.begin(), with_unlisted.end(), candidate.catalog_item_id) != with_unlisted.end()) continue;
    bool busy = false;
    std::optional<epic::CatalogItem> item;
    if (auto cached = catalog_cache_.LoadIfFree(candidate.namespace_id, candidate.catalog_item_id, &busy)) {
      item = std::move(cached->item);
    } else {
      auto cfg = session_.config();
      auto fetched = epic::FetchCatalogItem(transport_, cfg, candidate.namespace_id, candidate.catalog_item_id,
                                            token.token, "US", "en-US", cancel);
      cfg.Wipe();
      if (fetched.status == epic::ApiStatus::kNotFound) continue;
      if (fetched.status != epic::ApiStatus::kOk) {
        token.Wipe();
        return false;
      }
      if (fetched.item.namespace_id.empty()) fetched.item.namespace_id = candidate.namespace_id;
      bool save_busy = false;
      if (!busy) catalog_cache_.SaveIfFree(epic::CachedCatalogItem{0, fetched.item}, &save_busy);
      item = std::move(fetched.item);
    }
    if (epic::IsDlcOf(*item, catalog)) with_unlisted.push_back(candidate.catalog_item_id);
  }
  if (!candidates.empty()) {
    // Owned items in the game's namespace its list doesn't name, and how many of them name it as their main game.
    char line[96];
    std::snprintf(line, sizeof(line), "details dlc unlisted_asked=%zu unlisted_dlc=%zu", candidates.size(),
                  with_unlisted.size() - known.size());
    Log(line);
  }
  const auto owned = epic::OwnedDlcAssets(catalog, assets, excluded, with_unlisted);
  if (owned.empty()) {
    token.Wipe();
    return true;
  }
  std::size_t kept_bytes = 0;
  for (const auto& asset : owned) {
    if (cancel.load()) {
      token.Wipe();
      return false;
    }
    auto cfg = session_.config();
    auto loc = epic::FetchManifestLocation(transport_, cfg, asset.namespace_id, asset.catalog_item_id, asset.app_name,
                                           token.token, cancel);
    if (loc.status == epic::ApiStatus::kNotFound) {  // owned, but no live build to install
      cfg.Wipe();
      continue;
    }
    if (loc.status != epic::ApiStatus::kOk) {
      cfg.Wipe();
      token.Wipe();
      return false;
    }
    auto raw = epic::DownloadVerifiedManifest(transport_, cfg, loc.location, cancel);
    if (raw.status != epic::ApiStatus::kOk) {
      loc.location.WipeSecrets();
      cfg.Wipe();
      token.Wipe();
      return false;
    }
    // Kept for a measure, the DLC manifests stay in memory beside the base game's: past a bound, no measure (the
    // update shows without a size) rather than the 128 MiB console heap running out.
    if (keep_manifests && (kept_bytes += raw.bytes.size()) > kMaxKeptDlcManifestBytes) {
      loc.location.WipeSecrets();
      cfg.Wipe();
      token.Wipe();
      if (too_big) *too_big = true;
      return false;
    }
    auto manifest = std::make_unique<epic::Manifest>();
    const auto parsed = epic::ParseManifest(raw.bytes.data(), raw.bytes.size(), loc.location.secrets, manifest.get());
    raw.bytes = {};
    if (parsed != epic::ManifestStatus::kOk) {
      loc.location.WipeSecrets();
      cfg.Wipe();
      token.Wipe();
      return false;
    }
    LiveDlc dlc;
    dlc.asset = asset;
    dlc.build_version = loc.location.build_version;
    dlc.manifest_sha1 = loc.location.sha1;
    if (!epic::IsValidPlanSource({asset.catalog_item_id, asset.app_name, asset.namespace_id, dlc.build_version,
                                  dlc.manifest_sha1})) {  // a build an install couldn't record
      loc.location.WipeSecrets();
      cfg.Wipe();
      token.Wipe();
      return false;
    }
    loc.location.WipeSecrets();
    const auto sizes = epic::MeasureManifestSelection(*manifest);
    dlc.download_bytes = sizes.download_bytes;
    dlc.install_bytes = sizes.install_bytes;
    if (keep_manifests) dlc.manifest = std::move(manifest);
    // Its title: the catalog cache's, or Epic's; none when neither describes it (not a reason to fail).
    bool busy = false;
    if (auto cached = catalog_cache_.LoadIfFree(asset.namespace_id, asset.catalog_item_id, &busy)) {
      dlc.title = cached->item.title;
    } else {
      auto item = epic::FetchCatalogItem(transport_, cfg, asset.namespace_id, asset.catalog_item_id, token.token, "US",
                                         "en-US", cancel);
      if (item.status == epic::ApiStatus::kOk) {
        dlc.title = item.item.title;
        if (item.item.namespace_id.empty()) item.item.namespace_id = asset.namespace_id;
        bool save_busy = false;
        if (!busy) catalog_cache_.SaveIfFree(epic::CachedCatalogItem{0, item.item}, &save_busy);
      }
    }
    cfg.Wipe();
    out->push_back(std::move(dlc));
  }
  token.Wipe();
  return true;
}

steam::MeasuredSize EpicDetailsSource::MeasureUpdate(const steam::SizeRequest& request, std::uint64_t generation,
                                                     const std::atomic<bool>& cancel) {
  steam::MeasuredSize result;
  result.request = request;
  result.account_generation = generation;
  std::uint64_t changed = 0, removed = 0;
  const auto answer = [&](const char* kind, const char* why, bool cached = false) {
    char line[160];
    std::snprintf(line, sizeof(line), "details size result=%s changed=%llu removed=%llu%s%s%s", kind,
                  static_cast<unsigned long long>(changed), static_cast<unsigned long long>(removed),
                  why ? " why=" : "", why ? why : "", cached ? " cached=1" : "");
    Log(line);
    return result;
  };
  const auto record = installed_ ? installed_(request.id) : std::nullopt;
  if (!record || !record->epic) return answer("skipped", "no_record");
  const auto root = install_root_ ? install_root_(request.id) : std::nullopt;
  if (!root || root->empty() || root->front() != '/') return answer("skipped", "no_root");
  {
    // An update under way: its own staging says what changes, and the installed plan may be on its way out.
    const auto state = *root + "/" + installs::kUpdateDirName + "/" + installs::kUpdateStateName;
    struct stat info {};
    if (::lstat(state.c_str(), &info) == 0 || errno != ENOENT) return answer("skipped", "updating");
  }

  // Measured before: the folder, the installed build and the one Epic last named for the game decide.
  if (measured_generation_ != generation) {
    measured_updates_.clear();
    measured_generation_ = generation;
  }
  std::vector<epic::DlcBuildId> held;
  for (const auto& b : record->epic->dlc_builds) held.push_back({b.catalog_item_id, b.build_version, b.manifest_sha1});
  const auto installed_build = BuildKey(record->epic->build_version, record->epic->manifest_sha1, held);
  // The installed selection too: a language change keeps the builds but not the files (#1484).
  const std::string installed_language = record->epic->by_language ? record->language : std::string("*");
  const auto key = [&](const std::string& latest) {
    return *root + "\n" + installed_build + "\n" + installed_language + "\n\n" + latest;
  };
  const auto remember = [&](const std::string& latest) {
    measured_updates_[key(latest)] = {result.download_bytes, result.staged_bytes, result.install_bytes, result.target,
                                      changed, removed};
  };
  if (const auto latest = latest_builds_.find(request.id.value); latest != latest_builds_.end()) {
    if (const auto known = measured_updates_.find(key(latest->second)); known != measured_updates_.end()) {
      result.measured = true;
      result.download_bytes = known->second.download_bytes;
      result.staged_bytes = known->second.staged_bytes;
      result.install_bytes = known->second.install_bytes;
      result.target = known->second.target;
      changed = known->second.changed;
      removed = known->second.removed;
      return answer("measured", nullptr, true);
    }
  }

  epic::AccessToken token;
  epic::ApiStatus status = epic::ApiStatus::kNetwork;
  if (!Ready(cancel, &token, &status)) {
    token.Wipe();
    result.failed = true;
    return answer("failed", status == epic::ApiStatus::kNetwork ? "network" : "signed_out");
  }
  const auto found_asset = assets_by_catalog_.find(request.id.value);
  if (found_asset == assets_by_catalog_.end()) {
    token.Wipe();
    return answer("skipped", "not_owned");
  }
  const auto asset = found_asset->second;
  // The DLC the update installs need the game's DLC list: the catalog cache's item, or Epic's.
  std::optional<epic::CatalogItem> catalog;
  {
    bool busy = false;
    if (auto cached = catalog_cache_.LoadIfFree(asset.namespace_id, asset.catalog_item_id, &busy)) {
      catalog = std::move(cached->item);
    } else {
      auto cfg = session_.config();
      auto fetched = epic::FetchCatalogItem(transport_, cfg, asset.namespace_id, asset.catalog_item_id, token.token,
                                            "US", "en-US", cancel);
      cfg.Wipe();
      if (fetched.status != epic::ApiStatus::kOk) {
        token.Wipe();
        result.failed = true;
        return answer("failed", cancel.load() ? "canceled" : "network");
      }
      catalog = std::move(fetched.item);
    }
  }
  auto cfg = session_.config();
  auto loc = epic::FetchManifestLocation(transport_, cfg, asset.namespace_id, asset.catalog_item_id, asset.app_name,
                                         token.token, cancel);
  token.Wipe();
  if (loc.status != epic::ApiStatus::kOk) {
    cfg.Wipe();
    if (loc.status == epic::ApiStatus::kNotFound) return answer("skipped", "no_build");
    result.failed = true;
    return answer("failed", cancel.load() ? "canceled" : "network");
  }
  std::vector<LiveDlc> dlc;
  bool too_big = false;
  if (!FetchLiveDlc(*catalog, record->epic->excluded_dlc, record->epic->selected_dlc, /*keep_manifests=*/true, cancel,
                    &dlc, &too_big)) {
    cfg.Wipe();
    loc.location.WipeSecrets();
    if (too_big) return answer("skipped", "dlc_manifests_too_big");
    result.failed = true;
    return answer("failed", cancel.load() ? "canceled" : "network");
  }
  std::vector<epic::DlcBuildId> update_dlc;
  for (const auto& d : dlc) update_dlc.push_back({d.asset.catalog_item_id, d.build_version, d.manifest_sha1});
  const auto latest = BuildKey(loc.location.build_version, loc.location.sha1, update_dlc);
  latest_builds_[request.id.value] = latest;
  result.target = epic::UpdateTarget(loc.location.build_version, loc.location.sha1, update_dlc);
  if (latest == installed_build) {
    // The installed builds are the live ones: nothing to download.
    cfg.Wipe();
    loc.location.WipeSecrets();
    result.measured = true;
    result.install_bytes = record->install_bytes;
    remember(latest);
    return answer("measured", "current");
  }
  auto raw = epic::DownloadVerifiedManifest(transport_, cfg, loc.location, cancel);
  cfg.Wipe();
  if (raw.status != epic::ApiStatus::kOk) {
    loc.location.WipeSecrets();
    result.failed = true;
    return answer("failed", cancel.load() ? "canceled" : "network");
  }
  epic::Manifest manifest;
  const auto parsed = epic::ParseManifest(raw.bytes.data(), raw.bytes.size(), loc.location.secrets, &manifest);
  loc.location.WipeSecrets();
  raw.bytes = {};
  if (parsed != epic::ManifestStatus::kOk) return answer("skipped", "damaged");
  std::vector<const epic::Manifest*> manifests{&manifest};
  for (const auto& d : dlc) manifests.push_back(d.manifest.get());
  // Without a readable installed plan this is an estimate (every file counted): hashing a whole game here would hold
  // every Epic page for minutes. Staging, on the install worker, hashes.
  const epic::InstalledFiles installed(*root, /*hash_without_plan=*/false);
  // In the record's language, as the update's staging selects the new build's files (#1484); a DLC's files all count.
  const auto selection =
      epic::SelectLanguage(manifest, record->epic->by_language ? record->language : std::string());
  const auto measure =
      epic::MeasureUpdate(manifests, installed, cancel, selection.by_language ? &selection.tags : nullptr);
  if (measure.canceled || cancel.load()) {
    result.failed = true;
    return answer("failed", "canceled");
  }
  changed = measure.changed;
  removed = measure.removed;
  result.measured = true;
  result.download_bytes = measure.download_bytes;
  result.staged_bytes = measure.staged_bytes;
  result.install_bytes = measure.install_bytes;
  remember(latest);
  return answer("measured", nullptr);
}

}  // namespace playden::stores
