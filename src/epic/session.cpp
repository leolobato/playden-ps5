// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/session.h"

#include "epic/account_key.h"
#include "platform/managed_directory.h"
#include "platform/ps5/title_allow_list.h"
#include "platform/secret.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace playden::epic {
namespace {

namespace fs = std::filesystem;
using platform::DirectoryPolicy;
using platform::ManagedDirectory;
using platform::ZeroizeSecret;

constexpr std::uint32_t kRemoteConfigTimeoutMs = 5'000;

const char* TokenKindName(TokenResult::Kind kind) {
  switch (kind) {
    case TokenResult::Kind::kOk: return "ok";
    case TokenResult::Kind::kRejected: return "rejected";
    case TokenResult::Kind::kCorrectiveAction: return "corrective_action";
    case TokenResult::Kind::kNetwork: return "network";
    case TokenResult::Kind::kProtocol: return "protocol";
  }
  return "unknown";
}

const char* DeviceStartKindName(DeviceStartResult::Kind kind) {
  switch (kind) {
    case DeviceStartResult::Kind::kOk: return "ok";
    case DeviceStartResult::Kind::kRejected: return "rejected";
    case DeviceStartResult::Kind::kNetwork: return "network";
    case DeviceStartResult::Kind::kProtocol: return "protocol";
  }
  return "unknown";
}

const char* DevicePollKindName(DevicePollResult::Kind kind) {
  switch (kind) {
    case DevicePollResult::Kind::kPending: return "pending";
    case DevicePollResult::Kind::kSignedIn: return "signed-in";
    case DevicePollResult::Kind::kCorrectiveAction: return "corrective_action";
    case DevicePollResult::Kind::kExpired: return "expired";
    case DevicePollResult::Kind::kNetwork: return "network";
    case DevicePollResult::Kind::kProtocol: return "protocol";
  }
  return "unknown";
}

std::string Line(const char* step, long status, const char* result) {
  char line[96];
  std::snprintf(line, sizeof line, "%s status=%ld result=%s", step, status, result);
  return line;
}

std::string Line(const char* step, const char* result) {
  char line[96];
  std::snprintf(line, sizeof line, "%s result=%s", step, result);
  return line;
}

std::string SaveFailedLine(const SaveResult& saved) {
  return "session save failed reason=" + (saved.reason.empty() ? std::string("unknown") : saved.reason);
}

std::optional<ManagedDirectory> OpenEpicUserFolder(const std::string& user_root, bool create) {
  const fs::path root(user_root);
  if (user_root.empty() || user_root.find('\0') != std::string::npos || !root.is_absolute() ||
      root.lexically_normal() != root || !root.has_filename()) {
    return std::nullopt;
  }
  auto parent = ManagedDirectory::Open(root, DirectoryPolicy::kApprovedTree);
  if (!parent) return std::nullopt;
  struct stat seen{};
  const bool existed = parent->InspectChild(kSessionFolderName, &seen);
  if (!existed && (errno != ENOENT || !create)) return std::nullopt;
  auto child = parent->OpenChild(kSessionFolderName, DirectoryPolicy::kOpenTree, create, 0777);
  if (!child) return std::nullopt;
  if (!existed && (!child->Sync() || !parent->Sync())) return std::nullopt;
  return child;
}

std::optional<std::string> ReadCachedClientConfig(const std::string& user_root) {
  if (user_root.empty()) return std::nullopt;
  const auto uid = ps5::HoldEffectiveUid();
  auto folder = OpenEpicUserFolder(user_root, false);
  if (!folder) return std::nullopt;
  const int fd = folder->OpenRegularFile(kClientConfigFileName, false);
  if (fd < 0) return std::nullopt;
  struct stat info{};
  bool ok = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::geteuid() &&
            (info.st_mode & 0077) == 0 && info.st_size > 0 &&
            static_cast<std::size_t>(info.st_size) <= kMaxClientConfigBytes;
  std::string text;
  std::vector<std::uint8_t> buf(1024);
  while (ok) {
    const auto n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 || static_cast<std::size_t>(n) > kMaxClientConfigBytes - text.size()) {
      ok = false;
      break;
    }
    if (n == 0) break;
    text.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
  }
  ZeroizeSecret(buf);
  ::close(fd);
  if (!ok) {
    ZeroizeSecret(text);
    return std::nullopt;
  }
  return text;
}

bool WriteCachedClientConfig(const std::string& user_root, std::string_view json_text) {
  if (user_root.empty() || json_text.empty() || json_text.size() > kMaxClientConfigBytes) return false;
  const auto uid = ps5::HoldEffectiveUid();
  auto folder = OpenEpicUserFolder(user_root, true);
  if (!folder) return false;
  Bytes bytes(reinterpret_cast<const std::uint8_t*>(json_text.data()),
              reinterpret_cast<const std::uint8_t*>(json_text.data()) + json_text.size());
  const bool ok = Storage(folder->path().string()).OpenTree().WriteDurable(kClientConfigFileName, bytes).ok();
  ZeroizeSecret(bytes);
  return ok;
}

}  // namespace

class Session::Lines {
 public:
  explicit Lines(const Log& log) : log_(log) {}
  ~Lines() {
    if (!log_) return;
    for (const auto& line : lines_) log_(line);
  }
  void Add(std::string line) { lines_.push_back(std::move(line)); }

 private:
  const Log& log_;
  std::vector<std::string> lines_;
};

void Identity::Wipe() {
  ZeroizeSecret(display_name);
  ZeroizeSecret(account_id);
  account_key = 0;
  generation = 0;
}

void AccessToken::Wipe() { ZeroizeSecret(token); }

Session::Session(SessionStore& store, Transport transport)
    : Session(store, std::move(transport), Options{}) {}

Session::Session(SessionStore& store, Transport transport, Options options)
    : store_(store),
      transport_(std::move(transport)),
      user_root_(std::move(options.user_root)),
      fetch_remote_config_(options.fetch_remote_config),
      now_(std::move(options.now_seconds)),
      unix_now_(std::move(options.unix_seconds)),
      log_(std::move(options.log)),
      config_(std::move(options.initial_config)) {
  if (!now_) {
    now_ = [] {
      return static_cast<std::int64_t>(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch())
              .count());
    };
  }
  if (!unix_now_) {
    unix_now_ = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
  }
  if (!transport_) {
    transport_ = [](const steam::HttpRequest&, const std::atomic<bool>&) {
      steam::HttpResponse response;
      response.error = steam::HttpError::kInitializationFailed;
      return response;
    };
  }
}

Session::~Session() {
  std::lock_guard<std::mutex> lock(mutex_);
  WipeLocked();
  config_.Wipe();
}

void Session::WipeLocked() {
  signed_in_ = false;
  ZeroizeSecret(refresh_token_);
  refresh_expires_at_ = 0;
  ZeroizeSecret(access_token_);
  expires_at_ = 0;
  identity_.Wipe();
}

ClientConfig Session::CurrentConfig() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_;
}

ClientConfig Session::config() const { return CurrentConfig(); }

void Session::EnsureClientConfigLoaded(const std::atomic<bool>& cancel, Lines& lines) {
  bool need_disk = false;
  bool need_remote = false;
  std::string remote_url;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_loaded_from_disk_) {
      config_loaded_from_disk_ = true;
      need_disk = !user_root_.empty();
    }
    if (fetch_remote_config_ && !config_fetched_remote_) {
      config_fetched_remote_ = true;
      remote_url = config_.remote_config_url;
      need_remote = !remote_url.empty();
    }
  }

  if (need_disk) {
    if (auto cached = ReadCachedClientConfig(user_root_)) {
      ClientConfig merged = CurrentConfig();
      if (MergeClientConfigOverride(*cached, &merged)) {
        std::lock_guard<std::mutex> lock(mutex_);
        config_.Wipe();
        config_ = std::move(merged);
        lines.Add(Line("client-config", "cached"));
      } else {
        merged.Wipe();
      }
      ZeroizeSecret(*cached);
    }
  }

  if (need_remote && !cancel.load()) {
    steam::HttpRequest req;
    req.method = steam::HttpMethod::kGet;
    req.url = remote_url;
    req.timeout_ms = kRemoteConfigTimeoutMs;
    req.connect_timeout_ms = kRemoteConfigTimeoutMs;
    req.max_response_bytes = kMaxClientConfigBytes;
    const auto resp = transport_(req, cancel);
    if (resp.ok() && resp.status_code == 200 && !resp.body.empty()) {
      std::string body(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
      ClientConfig merged = CurrentConfig();
      if (MergeClientConfigOverride(body, &merged)) {
        {
          std::lock_guard<std::mutex> lock(mutex_);
          config_.Wipe();
          config_ = std::move(merged);
        }
        WriteCachedClientConfig(user_root_, body);
        lines.Add(Line("client-config", resp.status_code, "ok"));
      } else {
        merged.Wipe();
        lines.Add(Line("client-config", resp.status_code, "invalid"));
      }
      ZeroizeSecret(body);
    } else if (resp.status_code == 404) {
      lines.Add(Line("client-config", 404, "default"));
    } else {
      lines.Add(Line("client-config", resp.status_code, "skipped"));
    }
  }
}

RestoreOutcome Session::Restore(const std::atomic<bool>& cancel,
                                const std::function<void(std::uint64_t)>& on_saved_account) {
  auto outcome = RestoreSession(cancel, on_saved_account);
  Settle();
  return outcome;
}

void Session::Settle() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    settled_ = true;
  }
  refreshed_.notify_all();
}

bool Session::WaitSettled(const std::atomic<bool>& cancel, std::chrono::milliseconds timeout) {
  const auto until = std::chrono::steady_clock::now() + timeout;
  std::unique_lock<std::mutex> lock(mutex_);
  while (!settled_) {
    if (cancel.load()) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until) return false;
    // Wakes for a settle, and at least every 100 ms to see the cancel flag.
    refreshed_.wait_for(lock, std::min<std::chrono::steady_clock::duration>(until - now, std::chrono::milliseconds(100)));
  }
  return true;
}

RestoreOutcome Session::RestoreSession(const std::atomic<bool>& cancel,
                                       const std::function<void(std::uint64_t)>& on_saved_account) {
  Lines lines(log_);
  RestoreOutcome outcome;
  std::uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    generation = generation_;
  }
  auto loaded = store_.Load();
  if (loaded.healed_mode != 0) {
    char modes[48];
    std::snprintf(modes, sizeof modes, " mode=%04o -> 0600", loaded.healed_mode);
    lines.Add(std::string("self-heal path=epic/session") + modes);
  }
  switch (loaded.status) {
    case LoadStatus::kNone:
      lines.Add(Line("restore", "none"));
      outcome.kind = RestoreOutcome::Kind::kNone;
      outcome.generation = generation;
      return outcome;
    case LoadStatus::kCorrupt:
    case LoadStatus::kUnavailable:
      lines.Add(std::string("restore result=storage reason=") +
                (loaded.reason.empty() ? std::string("unknown") : loaded.reason));
      outcome.kind = RestoreOutcome::Kind::kStorage;
      outcome.storage_full = loaded.storage_full;
      outcome.generation = generation;
      return outcome;
    case LoadStatus::kOk: break;
  }

  const std::uint64_t key = AccountKey(loaded.session.account_id);
  if (key == 0) {
    lines.Add("restore result=storage reason=account_key");
    outcome.kind = RestoreOutcome::Kind::kStorage;
    outcome.generation = generation;
    return outcome;
  }
  if (on_saved_account) on_saved_account(key);

  TokenResult refreshed;
  {
    std::lock_guard<std::mutex> io(io_mutex_);
    EnsureClientConfigLoaded(cancel, lines);
    const auto cfg = CurrentConfig();
    refreshed = RefreshLauncherSession(transport_, cfg, loaded.session.refresh_token, cancel);
  }
  lines.Add(Line("refresh", refreshed.status, TokenKindName(refreshed.kind)));

  std::lock_guard<std::mutex> lock(mutex_);
  outcome.generation = generation_;
  if (generation != generation_ || cancel.load()) {
    if (generation == generation_ && refreshed.kind == TokenResult::Kind::kOk) {
      StoredSession rotated = loaded.session;
      ZeroizeSecret(rotated.refresh_token);
      rotated.refresh_token = refreshed.tokens.refresh_token;
      rotated.refresh_expires_at = unix_now_() + refreshed.tokens.refresh_expires;
      if (!refreshed.tokens.display_name.empty()) rotated.display_name = refreshed.tokens.display_name;
      const auto saved = store_.Save(rotated);
      if (!saved.ok) lines.Add(SaveFailedLine(saved));
    }
    refreshed.tokens.Wipe();
    lines.Add(Line("restore", "dropped"));
    outcome.kind = RestoreOutcome::Kind::kCanceled;
    return outcome;
  }

  switch (refreshed.kind) {
    case TokenResult::Kind::kRejected:
    case TokenResult::Kind::kCorrectiveAction: {
      if (signed_in_) {
        ++generation_;
        WipeLocked();
        outcome.generation = generation_;
      }
      const auto cleared = store_.Clear();
      if (!cleared.ok) lines.Add("session clear failed reason=" + cleared.reason);
      lines.Add(Line("restore", "expired"));
      outcome.kind = RestoreOutcome::Kind::kExpired;
      outcome.corrective_action = refreshed.kind == TokenResult::Kind::kCorrectiveAction;
      outcome.account_key = key;
      return outcome;
    }
    case TokenResult::Kind::kNetwork:
    case TokenResult::Kind::kProtocol:
      WipeLocked();
      refresh_token_ = loaded.session.refresh_token;
      refresh_expires_at_ = loaded.session.refresh_expires_at;
      disk_generation_ = std::max<std::uint64_t>(1, loaded.session.generation);
      identity_.display_name = loaded.session.display_name;
      identity_.account_id = loaded.session.account_id;
      identity_.account_key = key;
      signed_in_ = true;
      outcome.generation = ++generation_;
      lines.Add(Line("restore", "offline"));
      outcome.kind = RestoreOutcome::Kind::kOffline;
      return outcome;
    case TokenResult::Kind::kOk: break;
  }

  const std::string display =
      refreshed.tokens.display_name.empty() ? loaded.session.display_name : refreshed.tokens.display_name;
  const std::uint64_t disk_gen = std::max<std::uint64_t>(1, loaded.session.generation);
  StoredSession rotated;
  rotated.refresh_token = refreshed.tokens.refresh_token;
  rotated.refresh_expires_at = unix_now_() + refreshed.tokens.refresh_expires;
  rotated.account_id = loaded.session.account_id;
  rotated.display_name = display;
  rotated.generation = disk_gen;
  rotated.kept = store_.persist();
  const auto saved = store_.Save(rotated);
  if (!saved.ok) {
    lines.Add(SaveFailedLine(saved));
    outcome.storage_full = saved.storage_full;
  }

  WipeLocked();
  refresh_token_ = refreshed.tokens.refresh_token;
  refresh_expires_at_ = rotated.refresh_expires_at;
  disk_generation_ = disk_gen;
  access_token_ = refreshed.tokens.access_token;
  expires_at_ = now_() + refreshed.tokens.expires_in;
  identity_.display_name = display;
  identity_.account_id = loaded.session.account_id;
  identity_.account_key = key;
  signed_in_ = true;
  refreshed.tokens.Wipe();
  outcome.generation = ++generation_;
  lines.Add(Line("restore", "signed-in"));
  outcome.kind = RestoreOutcome::Kind::kSignedIn;
  return outcome;
}

std::uint64_t Session::BeginSignIn() {
  std::lock_guard<std::mutex> lock(mutex_);
  epoch_ = ++next_epoch_;
  return epoch_;
}

void Session::EndSignIn(std::uint64_t epoch) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (epoch != 0 && epoch == epoch_) epoch_ = 0;
}

DeviceStartOutcome Session::StartDeviceSignIn(std::uint64_t epoch, const std::atomic<bool>& cancel) {
  Lines lines(log_);
  DeviceStartOutcome outcome;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (epoch == 0 || epoch != epoch_) {
      lines.Add(Line("device-start", "stale"));
      outcome.kind = DeviceStartOutcome::Kind::kStale;
      return outcome;
    }
  }

  DeviceStartResult started;
  {
    std::lock_guard<std::mutex> io(io_mutex_);
    EnsureClientConfigLoaded(cancel, lines);
    const auto cfg = CurrentConfig();
    started = StartDeviceAuthorization(transport_, cfg, cancel);
  }
  lines.Add(Line("device-start", started.status, DeviceStartKindName(started.kind)));

  std::lock_guard<std::mutex> lock(mutex_);
  if (epoch == 0 || epoch != epoch_ || cancel.load()) {
    started.authorization.Wipe();
    lines.Add(Line("device-start", "dropped"));
    outcome.kind = DeviceStartOutcome::Kind::kStale;
    return outcome;
  }
  if (started.kind != DeviceStartResult::Kind::kOk) {
    started.authorization.Wipe();
    outcome.kind = DeviceStartOutcome::Kind::kFailed;
    return outcome;
  }
  outcome.kind = DeviceStartOutcome::Kind::kOk;
  outcome.authorization = std::move(started.authorization);
  return outcome;
}

DevicePollOutcome Session::PollDeviceSignIn(std::string_view device_code, std::uint64_t epoch,
                                            const std::atomic<bool>& cancel) {
  Lines lines(log_);
  DevicePollOutcome outcome;
  std::uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    outcome.generation = generation_;
    if (epoch == 0 || epoch != epoch_) {
      lines.Add(Line("device-poll", "stale"));
      outcome.kind = DevicePollOutcome::Kind::kStale;
      return outcome;
    }
    generation = generation_;
  }

  DevicePollResult polled;
  ClientConfig cfg;
  {
    std::lock_guard<std::mutex> io(io_mutex_);
    cfg = CurrentConfig();
    polled = PollDeviceAuthorization(transport_, cfg, device_code, cancel);
  }
  if (polled.kind != DevicePollResult::Kind::kPending) {
    lines.Add(Line("device-poll", polled.status, DevicePollKindName(polled.kind)));
  }

  switch (polled.kind) {
    case DevicePollResult::Kind::kPending:
      outcome.kind = DevicePollOutcome::Kind::kPending;
      return outcome;
    case DevicePollResult::Kind::kCorrectiveAction:
      outcome.kind = DevicePollOutcome::Kind::kCorrectiveAction;
      outcome.continuation_url = std::move(polled.continuation_url);
      return outcome;
    case DevicePollResult::Kind::kExpired:
      outcome.kind = DevicePollOutcome::Kind::kExpired;
      return outcome;
    case DevicePollResult::Kind::kNetwork:
    case DevicePollResult::Kind::kProtocol:
      outcome.kind = DevicePollOutcome::Kind::kNetwork;
      return outcome;
    case DevicePollResult::Kind::kSignedIn: break;
  }

  const std::uint64_t key = AccountKey(polled.tokens.account_id);
  {
    std::unique_lock<std::mutex> lock(mutex_);
    outcome.generation = generation_;
    if (epoch != epoch_ || generation != generation_ || key == 0) {
      std::string orphan_token = polled.tokens.access_token;
      polled.tokens.Wipe();
      lines.Add(Line("device-poll", key == 0 ? "account_key" : "dropped"));
      outcome.kind = key == 0 ? DevicePollOutcome::Kind::kNetwork : DevicePollOutcome::Kind::kStale;
      lock.unlock();
      if (!orphan_token.empty()) {
        const std::atomic<bool> no_cancel{false};
        std::lock_guard<std::mutex> io(io_mutex_);
        KillSession(transport_, cfg, orphan_token, no_cancel);
        ZeroizeSecret(orphan_token);
      }
      cfg.Wipe();
      return outcome;
    }

    std::uint64_t next_disk_gen = std::max<std::uint64_t>(1, disk_generation_ + 1);
    if (const auto existing = store_.ReloadBeforeRefresh(); existing.status == LoadStatus::kOk) {
      next_disk_gen = std::max(next_disk_gen, existing.session.generation + 1);
    }

    StoredSession stored;
    stored.refresh_token = polled.tokens.refresh_token;
    stored.refresh_expires_at = unix_now_() + polled.tokens.refresh_expires;
    stored.account_id = polled.tokens.account_id;
    stored.display_name = polled.tokens.display_name;
    stored.generation = next_disk_gen;
    stored.kept = store_.persist();
    const auto saved = store_.Save(stored);
    if (!saved.ok) {
      lines.Add(SaveFailedLine(saved));
      outcome.storage_full = saved.storage_full;
    }

    WipeLocked();
    refresh_token_ = polled.tokens.refresh_token;
    refresh_expires_at_ = stored.refresh_expires_at;
    disk_generation_ = next_disk_gen;
    access_token_ = polled.tokens.access_token;
    expires_at_ = now_() + polled.tokens.expires_in;
    identity_.display_name = polled.tokens.display_name;
    identity_.account_id = polled.tokens.account_id;
    identity_.account_key = key;
    signed_in_ = true;
    settled_ = true;
    epoch_ = 0;
    outcome.generation = ++generation_;
    outcome.display_name = polled.tokens.display_name;
    polled.tokens.Wipe();
    refreshed_.notify_all();
    outcome.kind = DevicePollOutcome::Kind::kSignedIn;
  }
  cfg.Wipe();
  return outcome;
}

AccessToken Session::Token(const std::atomic<bool>& cancel) {
  using Status = AccessToken::Status;
  Lines lines(log_);
  AccessToken result;
  bool revoked = false;
  std::uint64_t revoked_generation = 0;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      result.generation = generation_;
      if (cancel.load()) {
        result.status = Status::kCanceled;
        break;
      }
      if (!signed_in_) {
        result.status = Status::kSignedOut;
        break;
      }
      if (!access_token_.empty() && expires_at_ - now_() >= static_cast<std::int64_t>(kRefreshMarginSeconds)) {
        result.status = Status::kOk;
        result.token = access_token_;
        break;
      }
      if (refreshing_) {
        const std::uint64_t round = refresh_round_;
        const std::uint64_t generation = generation_;
        while (refreshing_ && round == refresh_round_ && generation == generation_ && !cancel.load()) {
          refreshed_.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (round != refresh_round_ && generation == generation_ && last_refresh_applied_) {
          if (last_refresh_ == Status::kNetwork) {
            result.status = Status::kNetwork;
            break;
          }
          if (last_refresh_ == Status::kOk && !access_token_.empty()) {
            result.status = Status::kOk;
            result.token = access_token_;
            break;
          }
        }
        continue;
      }

      refreshing_ = true;
      const std::uint64_t generation = generation_;
      std::string account_id = identity_.account_id;
      std::string mem_refresh = refresh_token_;
      std::uint64_t disk_gen = disk_generation_;
      lock.unlock();

      // Re-read the shared session file before refreshing in case a cold PS5 game title rotated the refresh token.
      std::string candidate_refresh = mem_refresh;
      if (auto reloaded = store_.ReloadBeforeRefresh();
          reloaded.status == LoadStatus::kOk && reloaded.session.account_id == account_id &&
          !reloaded.session.refresh_token.empty()) {
        ZeroizeSecret(candidate_refresh);
        candidate_refresh = reloaded.session.refresh_token;
        disk_gen = std::max(disk_gen, reloaded.session.generation);
      }

      TokenResult refreshed;
      {
        std::lock_guard<std::mutex> io(io_mutex_);
        EnsureClientConfigLoaded(cancel, lines);
        const auto cfg = CurrentConfig();
        refreshed = RefreshLauncherSession(transport_, cfg, candidate_refresh, cancel);
        // Race recovery: if a title rotated the shared session file while our request ran, re-read once and retry.
        if (refreshed.kind == TokenResult::Kind::kRejected && !cancel.load()) {
          if (auto after = store_.ReloadBeforeRefresh();
              after.status == LoadStatus::kOk && after.session.account_id == account_id &&
              !after.session.refresh_token.empty() && after.session.refresh_token != candidate_refresh) {
            lines.Add(Line("refresh", refreshed.status, "retry_reloaded"));
            disk_gen = std::max(disk_gen, after.session.generation);
            refreshed = RefreshLauncherSession(transport_, cfg, after.session.refresh_token, cancel);
          }
        }
      }
      ZeroizeSecret(candidate_refresh);
      ZeroizeSecret(mem_refresh);
      ZeroizeSecret(account_id);
      lines.Add(Line("refresh", refreshed.status, TokenKindName(refreshed.kind)));

      lock.lock();
      refreshing_ = false;
      ++refresh_round_;
      last_refresh_applied_ = false;
      refreshed_.notify_all();

      if (generation != generation_) {
        refreshed.tokens.Wipe();
        lines.Add(Line("refresh", "dropped"));
        result.status = Status::kSignedOut;
        break;
      }
      if (refreshed.kind == TokenResult::Kind::kOk) {
        if (!refreshed.tokens.display_name.empty()) identity_.display_name = refreshed.tokens.display_name;
        disk_generation_ = std::max<std::uint64_t>(1, disk_gen);
        StoredSession stored;
        stored.refresh_token = refreshed.tokens.refresh_token;
        stored.refresh_expires_at = unix_now_() + refreshed.tokens.refresh_expires;
        stored.account_id = identity_.account_id;
        stored.display_name = identity_.display_name;
        stored.generation = disk_generation_;
        stored.kept = store_.persist();
        const auto saved = store_.Save(stored);
        if (!saved.ok) lines.Add(SaveFailedLine(saved));
        ZeroizeSecret(refresh_token_);
        ZeroizeSecret(access_token_);
        refresh_token_ = refreshed.tokens.refresh_token;
        refresh_expires_at_ = stored.refresh_expires_at;
        access_token_ = refreshed.tokens.access_token;
        expires_at_ = now_() + refreshed.tokens.expires_in;
        refreshed.tokens.Wipe();
        last_refresh_ = Status::kOk;
        last_refresh_applied_ = true;
        result.status = Status::kOk;
        result.token = access_token_;
        break;
      }
      if (refreshed.kind == TokenResult::Kind::kRejected ||
          refreshed.kind == TokenResult::Kind::kCorrectiveAction) {
        const auto cleared = store_.Clear();
        if (!cleared.ok) lines.Add("session clear failed reason=" + cleared.reason);
        revoked_generation = generation_;
        ++generation_;
        WipeLocked();
        last_refresh_ = Status::kRevoked;
        last_refresh_applied_ = true;
        revoked = true;
        refreshed_.notify_all();
        result.generation = generation_;
        result.status = Status::kRevoked;
        break;
      }

      refreshed.tokens.Wipe();
      if (cancel.load()) {
        result.status = Status::kCanceled;
        break;
      }
      last_refresh_ = Status::kNetwork;
      last_refresh_applied_ = true;
      result.status = Status::kNetwork;
      break;
    }
  }
  if (revoked) {
    std::lock_guard<std::mutex> listener(listener_mutex_);
    if (revoked_) revoked_(revoked_generation);
  }
  return result;
}

void Session::InvalidateAccessToken(std::uint64_t generation, std::string_view token) {
  Lines lines(log_);
  std::lock_guard<std::mutex> lock(mutex_);
  if (!signed_in_ || generation != generation_ || access_token_.empty() || access_token_ != token) return;
  ZeroizeSecret(access_token_);
  expires_at_ = 0;
  lines.Add(Line("access token", "refused"));
}

ExchangeCodeResult Session::RequestLaunchExchangeCode(const std::atomic<bool>& cancel) {
  Lines lines(log_);
  ExchangeCodeResult out;
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto tok = Token(cancel);
    if (tok.status != AccessToken::Status::kOk) {
      out.kind = tok.status == AccessToken::Status::kRevoked || tok.status == AccessToken::Status::kSignedOut
                     ? ExchangeCodeResult::Kind::kRejected
                     : ExchangeCodeResult::Kind::kNetwork;
      return out;
    }
    {
      std::lock_guard<std::mutex> io(io_mutex_);
      const auto cfg = CurrentConfig();
      out = RequestExchangeCode(transport_, cfg, tok.token, cancel);
    }
    if (out.kind != ExchangeCodeResult::Kind::kRejected || attempt > 0) break;
    lines.Add(Line("exchange-code", out.status, "retry_refresh"));
    InvalidateAccessToken(tok.generation, tok.token);
  }
  lines.Add(Line("exchange-code", out.status, out.kind == ExchangeCodeResult::Kind::kOk ? "ok" : "failed"));
  return out;
}

SaveResult Session::SignOut() {
  Lines lines(log_);
  std::lock_guard<std::mutex> lock(mutex_);
  ++generation_;
  epoch_ = 0;
  WipeLocked();
  settled_ = true;
  refreshed_.notify_all();
  auto cleared = store_.Clear();
  lines.Add(cleared.ok ? Line("sign-out", "ok") : "sign-out result=failed reason=" + cleared.reason);
  return cleared;
}

Identity Session::identity() const {
  std::lock_guard<std::mutex> lock(mutex_);
  Identity copy = identity_;
  copy.generation = generation_;
  return copy;
}

std::uint64_t Session::generation() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return generation_;
}

bool Session::signed_in() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return signed_in_;
}

void Session::SetRevokedListener(std::function<void(std::uint64_t)> listener) {
  std::lock_guard<std::mutex> lock(listener_mutex_);
  revoked_ = std::move(listener);
}

}  // namespace playden::epic
