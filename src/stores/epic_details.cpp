// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic_details.h"

#include "epic/api.h"
#include "epic/manifest.h"
#include "epic/path_rules.h"

#include <algorithm>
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
  wake_.notify_one();
}

std::vector<GameDetails> EpicDetailsSource::Pump(std::size_t maximum) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<GameDetails> out;
  const std::size_t count = std::min(maximum, events_.size());
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    out.push_back(std::move(events_.front()));
    events_.pop_front();
  }
  return out;
}

void EpicDetailsSource::PushLocked(GameDetails details) {
  if (events_.size() >= kMaximumEvents) events_.pop_front();
  events_.push_back(std::move(details));
}

void EpicDetailsSource::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (joined_) return;
    stopping_ = true;
    if (active_cancel_) active_cancel_->store(true);
    pending_.clear();
    events_.clear();
  }
  wake_.notify_all();
  if (started_) pthread_join(worker_, nullptr);
  std::lock_guard<std::mutex> lock(mutex_);
  joined_ = true;
}

void EpicDetailsSource::Run() {
  for (;;) {
    GameId id;
    std::uint64_t generation = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
      if (stopping_) return;
      if (pending_.empty()) continue;
      id = pending_.front();
      pending_.pop_front();
      generation = generation_;
      cancel = std::make_shared<std::atomic<bool>>(false);
      active_cancel_ = cancel;
    }

    if (!transport_made_) {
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

    GameDetails details = Fetch(id, generation, *cancel);
    std::lock_guard<std::mutex> lock(mutex_);
    active_cancel_.reset();
    if (!stopping_ && generation == generation_ && !cancel->load()) {
      if (details.failed) requested_.erase(id);
      PushLocked(std::move(details));
    }
  }
}

bool EpicDetailsSource::EnsureOwnedAssets(std::string_view access_token, std::uint64_t session_gen,
                                          const std::atomic<bool>& cancel, epic::ApiStatus* out_status) {
  if (assets_session_gen_ == session_gen && !assets_by_catalog_.empty()) {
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

GameDetails EpicDetailsSource::Fetch(const GameId& id, std::uint64_t generation, const std::atomic<bool>& cancel) {
  GameDetails out;
  out.id = id;
  out.account_generation = generation;

  auto token = session_.Token(cancel);
  if (token.status != epic::AccessToken::Status::kOk) {
    out.failed = true;
    Log("details result=no_token");
    return out;
  }

  epic::ApiStatus assets_status = epic::ApiStatus::kNetwork;
  if (!EnsureOwnedAssets(token.token, token.generation, cancel, &assets_status) &&
      assets_status == epic::ApiStatus::kUnauthorized) {
    session_.InvalidateAccessToken(token.generation, token.token);
    token = session_.Token(cancel);
    if (token.status == epic::AccessToken::Status::kOk) {
      EnsureOwnedAssets(token.token, token.generation, cancel, &assets_status);
    }
  }
  if (assets_status != epic::ApiStatus::kOk) {
    out.failed = true;
    Log("details result=assets_failed");
    return out;
  }

  const auto found_asset = assets_by_catalog_.find(id.value);
  if (found_asset == assets_by_catalog_.end()) {
    out.available = true;
    out.windows_installable = false;
    out.reason = kNoWindowsReason;
    Log("details result=no_windows");
    return out;
  }
  const auto& asset = found_asset->second;

  std::optional<epic::CatalogItem> catalog;
  if (auto cached = catalog_cache_.Load(asset.namespace_id, asset.catalog_item_id)) {
    catalog = std::move(cached->item);
  } else {
    auto cfg = session_.config();
    auto fetched = epic::FetchCatalogItem(transport_, cfg, asset.namespace_id, asset.catalog_item_id, token.token, "US",
                                          "en-US", cancel);
    cfg.Wipe();
    if (fetched.status == epic::ApiStatus::kOk) {
      if (fetched.item.namespace_id.empty()) fetched.item.namespace_id = asset.namespace_id;
      catalog_cache_.Save(epic::CachedCatalogItem{0, fetched.item});
      catalog = std::move(fetched.item);
    } else if (fetched.status == epic::ApiStatus::kNotFound) {
      out.available = true;
      out.windows_installable = false;
      out.reason = kNoWindowsReason;
      Log("details result=catalog_missing");
      return out;
    } else {
      out.failed = true;
      Log("details result=catalog_failed");
      return out;
    }
  }

  if (!catalog->third_party_store.empty()) {
    out.available = true;
    out.windows_installable = false;
    out.reason = kPartnerLauncherReason;
    Log("details result=partner_launcher");
    return out;
  }
  if (catalog->requires_ownership_token) {
    out.available = true;
    out.windows_installable = false;
    out.reason = kOwnershipTokenUnsupportedReason;
    Log("details result=ownership_token_unsupported");
    return out;
  }

  auto cfg = session_.config();
  auto loc = epic::FetchManifestLocation(transport_, cfg, asset.namespace_id, asset.catalog_item_id, asset.app_name,
                                         token.token, cancel);
  if (loc.status == epic::ApiStatus::kNotFound) {
    cfg.Wipe();
    out.available = true;
    out.windows_installable = false;
    out.reason = kNoWindowsReason;
    Log("details result=manifest_missing");
    return out;
  }
  if (loc.status != epic::ApiStatus::kOk) {
    cfg.Wipe();
    out.failed = true;
    Log("details result=manifest_loc_failed");
    return out;
  }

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
  if (parsed != epic::ManifestStatus::kOk) {
    out.failed = true;
    Log("details result=manifest_parse_failed");
    return out;
  }

  std::string launch_exe;
  if (!NormalizeRelativeLaunchExe(manifest.meta.launch_exe, &launch_exe)) {
    out.available = true;
    out.windows_installable = false;
    out.reason = kNoWindowsReason;
    Log("details result=no_launch_exe");
    return out;
  }

  const auto sizes = epic::MeasureManifestSelection(manifest);
  out.available = true;
  out.windows_installable = true;
  out.download_bytes = sizes.download_bytes;
  out.install_bytes = sizes.install_bytes;
  out.install_dir = catalog->folder_name;
  LaunchOption launch;
  launch.executable = std::move(launch_exe);
  launch.arguments = JoinArguments(manifest.meta.launch_command, catalog->additional_command_line);
  out.launches.push_back(std::move(launch));
  Log("details result=ok");
  return out;
}

}  // namespace playden::stores
