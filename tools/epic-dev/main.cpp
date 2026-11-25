// SPDX-License-Identifier: GPL-3.0-or-later
// playden-epic-dev: Epic Games Store host probe using Playden's own C++ client (Phase 0). Not shipped.
//
//   playden-epic-dev public-check                         anonymous client_credentials, deviceAuthorization start,
//                                                         and public EOS Overlay manifest + verified chunk
//   playden-epic-dev --data <folder> begin-sign-in        starts device-code sign-in, saves pending device code (0600),
//                                                         and prints the activation URL and short code for the player
//   playden-epic-dev --data <folder> complete-sign-in     polls until approved (or terms required), trades for a
//                                                         launcher session, kills Switch session, saves <folder>/epic/session
//   playden-epic-dev --data <folder> restore              loads and refreshes the saved session
//   playden-epic-dev --data <folder> probe-rotation       refreshes once, saves rotated token, probes whether the
//                                                         previous refresh token still works, and verifies health
//   playden-epic-dev --data <folder> exchange             requests a single-use launch exchange code (wipes it)
//   playden-epic-dev --data <folder> owned                lists Windows Live assets + catalog + manifest sizes,
//                                                         prerequisites, install tags and DLC links
//   playden-epic-dev --data <folder> verify-chunk <ns> <catalog_id> <app_name>
//                                                         downloads and SHA-1-verifies one chunk of an owned build
//   playden-epic-dev --data <folder> sign-out             kills session and deletes <folder>/epic/session
//
// Output never prints access tokens, refresh tokens, device codes, exchange codes, account IDs, usernames or signed
// CDN URLs.

#include "epic/api.h"
#include "epic/auth.h"
#include "epic/chunk.h"
#include "epic/client_config.h"
#include "epic/hash.h"
#include "epic/http.h"
#include "epic/manifest.h"
#include "epic/session_store.h"
#include "platform/secret.h"

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sys/stat.h>
#include <thread>

#ifndef PLAYDEN_EPIC_DEV_CA_BUNDLE
#define PLAYDEN_EPIC_DEV_CA_BUNDLE ""
#endif

namespace {
using namespace playden;

int Usage() {
  std::fputs(
      "usage: playden-epic-dev [--ca <file>] [--data <folder>] <command> [arguments]\n"
      "  public-check\n"
      "  begin-sign-in | complete-sign-in | restore | probe-rotation | exchange | owned\n"
      "  verify-chunk <namespace> <catalog_id> <app_name> | sign-out\n",
      stderr);
  return 2;
}

bool Absolute(const std::string& path) { return !path.empty() && path[0] == '/'; }

std::int64_t UnixNow() { return static_cast<std::int64_t>(std::time(nullptr)); }

std::string PendingPath(const std::string& data) { return data + "/epic/.pending-device"; }

bool WritePendingDevice(const std::string& data, const epic::DeviceAuthorization& auth) {
  std::filesystem::create_directories(data + "/epic");
  const std::string path = PendingPath(data);
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  ::chmod(path.c_str(), 0600);
  const std::int64_t expires_at = UnixNow() + auth.expires_in;
  std::fprintf(f, "%s\n%" PRId64 "\n%u\n", auth.device_code.c_str(), expires_at, auth.interval);
  std::fclose(f);
  return true;
}

bool ReadPendingDevice(const std::string& data, std::string* device_code, std::int64_t* expires_at,
                       std::uint32_t* interval) {
  const std::string path = PendingPath(data);
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<std::uint8_t> buf(1024, 0);
  const std::size_t n = std::fread(buf.data(), 1, buf.size() - 1, f);
  std::fclose(f);
  std::string text(reinterpret_cast<const char*>(buf.data()), n);
  platform::ZeroizeSecret(buf);
  const auto p1 = text.find('\n');
  if (p1 == std::string::npos) return false;
  const auto p2 = text.find('\n', p1 + 1);
  if (p2 == std::string::npos) return false;
  *device_code = text.substr(0, p1);
  *expires_at = std::strtoll(text.substr(p1 + 1, p2 - p1 - 1).c_str(), nullptr, 10);
  *interval = static_cast<std::uint32_t>(std::strtoul(text.substr(p2 + 1).c_str(), nullptr, 10));
  platform::ZeroizeSecret(text);
  return !device_code->empty() && *expires_at > 0 && *interval >= 2;
}

int VerifyOneChunk(epic::Transport& transport, const epic::ClientConfig& config,
                   const epic::ManifestLocation& loc, const epic::Manifest& manifest) {
  if (manifest.chunks.empty()) {
    std::puts("chunk: manifest has 0 chunks");
    return 0;
  }
  const auto& chunk_info = manifest.chunks.front();
  const std::string rel = manifest.ChunkPath(chunk_info);
  const std::atomic<bool> cancel{false};

  for (const auto& base : loc.base_urls) {
    steam::HttpRequest req;
    req.method = steam::HttpMethod::kGet;
    const auto q = base.find('?');
    req.url = q == std::string::npos ? (base + "/" + rel) : (base.substr(0, q) + "/" + rel + base.substr(q));
    req.timeout_ms = 30'000;
    req.connect_timeout_ms = 10'000;
    req.max_response_bytes = 16 * 1024 * 1024;
    req.headers.emplace_back("User-Agent", config.UserAgent());
    auto resp = transport(req, cancel);
    if (!resp.ok() || resp.status_code != 200) continue;

    epic::DecodedChunk decoded;
    std::string reason;
    const auto status =
        epic::DecodeChunk(resp.body.data(), resp.body.size(), loc.secrets, &chunk_info.sha1, &decoded, &reason);
    if (status != epic::ChunkStatus::kOk) {
      std::printf("chunk: decode failed (%s)\n", reason.c_str());
      return 1;
    }
    std::printf("chunk: verified ok compressed=%zu uncompressed=%zu\n", resp.body.size(), decoded.data.size());
    return 0;
  }
  std::puts("chunk: failed to download from any CDN base");
  return 1;
}

int PublicCheck(const std::string& ca) {
  const std::atomic<bool> cancel{false};
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();

  auto dev = epic::StartDeviceAuthorization(transport, config, cancel);
  if (dev.kind != epic::DeviceStartResult::Kind::kOk) {
    std::printf("device_auth_start: failed status=%ld\n", dev.status);
    return 1;
  }
  std::printf("device_auth_start: ok expires_in=%u interval=%u uri=%s\n", dev.authorization.expires_in,
              dev.authorization.interval, dev.authorization.verification_uri.c_str());
  dev.authorization.Wipe();

  auto client_tok = epic::RequestLauncherClientToken(transport, config, cancel);
  if (client_tok.kind != epic::ClientTokenResult::Kind::kOk) {
    std::printf("launcher_client_token: failed status=%ld\n", client_tok.status);
    return 1;
  }
  std::printf("launcher_client_token: ok expires_in=%u\n", client_tok.expires_in);

  auto loc = epic::FetchManifestLocation(transport, config, epic::kEosOverlayNamespace, epic::kEosOverlayCatalogItemId,
                                         epic::kEosOverlayAppName, client_tok.access_token, cancel);
  client_tok.Wipe();
  if (loc.status != epic::ApiStatus::kOk) {
    std::printf("overlay_manifest_api: failed status=%ld\n", loc.http_status);
    return 1;
  }
  std::printf("overlay_manifest_api: ok cdns=%zu build=%s\n", loc.location.base_urls.size(),
              loc.location.build_version.c_str());

  auto dl = epic::DownloadVerifiedManifest(transport, config, loc.location, cancel);
  if (dl.status != epic::ApiStatus::kOk) {
    std::printf("overlay_manifest_cdn: failed status=%ld\n", dl.http_status);
    return 1;
  }
  epic::Manifest manifest;
  std::string reason;
  if (epic::ParseManifest(dl.bytes.data(), dl.bytes.size(), loc.location.secrets, &manifest, &reason) !=
      epic::ManifestStatus::kOk) {
    std::printf("overlay_manifest_parse: failed (%s)\n", reason.c_str());
    return 1;
  }
  std::printf("overlay_manifest_parse: ok version=%u feature_level=%u chunks=%zu files=%zu download=%" PRIu64
              " install=%" PRIu64 "\n",
              manifest.version, manifest.meta.feature_level, manifest.chunks.size(), manifest.files.size(),
              manifest.TotalDownloadBytes(), manifest.TotalInstallBytes());

  return VerifyOneChunk(transport, config, loc.location, manifest);
}

int BeginSignIn(const std::string& data, const std::string& ca) {
  const std::atomic<bool> cancel{false};
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  auto dev = epic::StartDeviceAuthorization(transport, config, cancel);
  if (dev.kind != epic::DeviceStartResult::Kind::kOk) {
    std::printf("begin-sign-in: failed status=%ld\n", dev.status);
    return 1;
  }
  if (!WritePendingDevice(data, dev.authorization)) {
    dev.authorization.Wipe();
    std::puts("begin-sign-in: cannot write pending device state");
    return 1;
  }
  std::printf("verification_uri: %s\nuser_code: %s\nverification_uri_complete: %s\nexpires_in: %u\ninterval: %u\n",
              dev.authorization.verification_uri.c_str(), dev.authorization.user_code.c_str(),
              dev.authorization.verification_uri_complete.c_str(), dev.authorization.expires_in,
              dev.authorization.interval);
  dev.authorization.Wipe();
  return 0;
}

epic::StoredSession MakeStored(const epic::Tokens& tokens, std::uint64_t generation) {
  epic::StoredSession s;
  s.refresh_token = tokens.refresh_token;
  s.refresh_expires_at = UnixNow() + tokens.refresh_expires;
  s.account_id = tokens.account_id;
  s.display_name = tokens.display_name;
  s.generation = generation;
  s.kept = true;
  return s;
}

int CompleteSignIn(const std::string& data, const std::string& ca) {
  std::string device_code;
  std::int64_t expires_at = 0;
  std::uint32_t interval = 10;
  if (!ReadPendingDevice(data, &device_code, &expires_at, &interval)) {
    std::puts("complete-sign-in: no pending device code (run begin-sign-in first)");
    return 1;
  }

  const std::atomic<bool> cancel{false};
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  std::uint32_t wait_s = interval;

  while (UnixNow() < expires_at) {
    auto poll = epic::PollDeviceAuthorization(transport, config, device_code, cancel);
    switch (poll.kind) {
      case epic::DevicePollResult::Kind::kPending:
        std::this_thread::sleep_for(std::chrono::seconds(wait_s));
        wait_s = interval;
        continue;
      case epic::DevicePollResult::Kind::kNetwork:
        wait_s = wait_s < 30 ? wait_s * 2 : 30;
        std::this_thread::sleep_for(std::chrono::seconds(wait_s));
        continue;
      case epic::DevicePollResult::Kind::kCorrectiveAction:
        platform::ZeroizeSecret(device_code);
        std::printf("corrective-action: accept updated terms at %s\n", poll.continuation_url.c_str());
        return 3;
      case epic::DevicePollResult::Kind::kExpired:
      case epic::DevicePollResult::Kind::kProtocol:
        platform::ZeroizeSecret(device_code);
        std::filesystem::remove(PendingPath(data));
        std::printf("complete-sign-in: %s status=%ld\n",
                    poll.kind == epic::DevicePollResult::Kind::kExpired ? "expired/rejected" : "protocol_error",
                    poll.status);
        return 1;
      case epic::DevicePollResult::Kind::kSignedIn: {
        platform::ZeroizeSecret(device_code);
        std::filesystem::remove(PendingPath(data));
        epic::SessionStore store({data, true, {}});
        std::uint64_t gen = 1;
        if (const auto prev = store.Load(); prev.status == epic::LoadStatus::kOk) gen = prev.session.generation + 1;
        auto stored = MakeStored(poll.tokens, gen);
        const auto saved = store.Save(stored);
        stored.Wipe();
        std::printf("sign-in: signed in saved=%s access_expires_in=%u refresh_expires_in=%u (%.1f days)\n",
                    saved.ok ? "yes" : "no", poll.tokens.expires_in, poll.tokens.refresh_expires,
                    static_cast<double>(poll.tokens.refresh_expires) / 86400.0);
        poll.tokens.Wipe();
        return saved.ok ? 0 : 1;
      }
    }
  }
  platform::ZeroizeSecret(device_code);
  std::filesystem::remove(PendingPath(data));
  std::puts("complete-sign-in: timed out waiting for approval");
  return 1;
}

bool RefreshAndSave(epic::SessionStore& store, epic::Transport& transport, const epic::ClientConfig& config,
                    epic::Tokens* tokens_out) {
  const std::atomic<bool> cancel{false};
  auto loaded = store.ReloadBeforeRefresh();
  if (loaded.status != epic::LoadStatus::kOk) {
    std::printf("session: not signed in (%s)\n", loaded.reason.empty() ? "none" : loaded.reason.c_str());
    return false;
  }
  auto refreshed = epic::RefreshLauncherSession(transport, config, loaded.session.refresh_token, cancel);
  if (refreshed.kind != epic::TokenResult::Kind::kOk) {
    if (refreshed.kind == epic::TokenResult::Kind::kCorrectiveAction) {
      std::printf("session: corrective action required at %s\n", refreshed.continuation_url.c_str());
    } else {
      std::printf("session: refresh failed status=%ld error=%s\n", refreshed.status, refreshed.error_code.c_str());
    }
    loaded.session.Wipe();
    return false;
  }
  auto next = MakeStored(refreshed.tokens, loaded.session.generation);
  loaded.session.Wipe();
  const auto saved = store.Save(next);
  next.Wipe();
  if (!saved.ok) {
    refreshed.tokens.Wipe();
    std::printf("session: save failed (%s)\n", saved.reason.c_str());
    return false;
  }
  *tokens_out = refreshed.tokens;
  refreshed.tokens.Wipe();
  return true;
}

int Restore(const std::string& data, const std::string& ca) {
  epic::SessionStore store({data, true, {}});
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  epic::Tokens tokens;
  if (!RefreshAndSave(store, transport, config, &tokens)) return 1;
  std::printf("restore: signed-in access_expires_in=%u refresh_expires_in=%u (%.1f days)\n", tokens.expires_in,
              tokens.refresh_expires, static_cast<double>(tokens.refresh_expires) / 86400.0);
  tokens.Wipe();
  return 0;
}

int ProbeRotation(const std::string& data, const std::string& ca) {
  const std::atomic<bool> cancel{false};
  epic::SessionStore store({data, true, {}});
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();

  auto initial = store.ReloadBeforeRefresh();
  if (initial.status != epic::LoadStatus::kOk) {
    std::puts("probe-rotation: not signed in");
    return 1;
  }
  std::string old_rt = initial.session.refresh_token;
  const std::uint64_t gen = initial.session.generation;
  initial.session.Wipe();

  auto r1 = epic::RefreshLauncherSession(transport, config, old_rt, cancel);
  if (r1.kind != epic::TokenResult::Kind::kOk) {
    platform::ZeroizeSecret(old_rt);
    std::printf("probe-rotation: first refresh failed status=%ld\n", r1.status);
    return 1;
  }
  const bool token_changed = (r1.tokens.refresh_token != old_rt);
  {
    auto s1 = MakeStored(r1.tokens, gen);
    if (!store.Save(s1).ok) {
      s1.Wipe();
      r1.tokens.Wipe();
      platform::ZeroizeSecret(old_rt);
      std::puts("probe-rotation: failed saving first rotated session");
      return 1;
    }
    s1.Wipe();
  }
  std::printf("refresh_1: ok refresh_expires_in=%u (%.1f days) rotated_value_changed=%s\n",
              r1.tokens.refresh_expires, static_cast<double>(r1.tokens.refresh_expires) / 86400.0,
              token_changed ? "yes" : "no");

  // Probe whether the old refresh token still works after r1 rotated it.
  auto r_old = epic::RefreshLauncherSession(transport, config, old_rt, cancel);
  platform::ZeroizeSecret(old_rt);
  if (r_old.kind == epic::TokenResult::Kind::kOk) {
    std::puts("old_refresh_token_probe: ACCEPTED (old refresh token remained usable)");
    auto s_old = MakeStored(r_old.tokens, gen);
    store.Save(s_old);
    s_old.Wipe();
    r_old.tokens.Wipe();
  } else {
    std::printf("old_refresh_token_probe: REJECTED status=%ld error=%s (single-use rotation confirmed)\n",
                r_old.status, r_old.error_code.empty() ? "-" : r_old.error_code.c_str());
  }

  // Confirm our current session is still healthy after probing old_rt.
  bool net_err = false;
  const bool access_alive = epic::VerifyAccessToken(transport, config, r1.tokens.access_token, cancel, &net_err);
  r1.tokens.Wipe();

  epic::Tokens r2_tokens;
  const bool refresh_alive = RefreshAndSave(store, transport, config, &r2_tokens);
  r2_tokens.Wipe();
  std::printf("post_probe_health: access_verify=%s next_refresh=%s\n", access_alive ? "ok" : "failed",
              refresh_alive ? "ok" : "failed");
  return refresh_alive ? 0 : 1;
}

int Exchange(const std::string& data, const std::string& ca) {
  const std::atomic<bool> cancel{false};
  epic::SessionStore store({data, true, {}});
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  epic::Tokens tokens;
  if (!RefreshAndSave(store, transport, config, &tokens)) return 1;

  auto ex = epic::RequestExchangeCode(transport, config, tokens.access_token, cancel);
  tokens.Wipe();
  if (ex.kind != epic::ExchangeCodeResult::Kind::kOk) {
    std::printf("exchange: failed status=%ld\n", ex.status);
    return 1;
  }
  const std::size_t len = ex.code.size();
  ex.Wipe();
  std::printf("exchange: ok code_bytes=%zu expires_in=%u\n", len, ex.expires_in);
  return 0;
}

int Owned(const std::string& data, const std::string& ca) {
  const std::atomic<bool> cancel{false};
  epic::SessionStore store({data, true, {}});
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  epic::Tokens tokens;
  if (!RefreshAndSave(store, transport, config, &tokens)) return 1;

  const auto assets = epic::FetchWindowsAssets(transport, config, tokens.access_token, cancel);
  const auto lib = epic::FetchLibraryRecords(transport, config, tokens.access_token, cancel);
  if (assets.status != epic::ApiStatus::kOk) {
    tokens.Wipe();
    std::printf("owned: assets failed status=%ld\n", assets.http_status);
    return 1;
  }
  std::printf("owned: windows_assets=%zu library_records=%zu\n", assets.assets.size(),
              lib.status == epic::ApiStatus::kOk ? lib.records.size() : 0u);

  for (const auto& a : assets.assets) {
    if (a.namespace_id == "ue") continue;
    const auto cat =
        epic::FetchCatalogItem(transport, config, a.namespace_id, a.catalog_item_id, tokens.access_token, "US", "en-US", cancel);
    if (cat.status != epic::ApiStatus::kOk) {
      std::printf("  [catalog=%d] cid=%s ns=%s app=%s\n", static_cast<int>(cat.status), a.catalog_item_id.c_str(),
                  a.namespace_id.c_str(), a.app_name.c_str());
      continue;
    }
    const auto& item = cat.item;
    const bool hidden = item.is_dlc() || item.has_category("mods") || item.has_category("digitalextras") ||
                        !item.third_party_store.empty();
    std::uint64_t dl_bytes = 0, inst_bytes = 0;
    std::string exe = "-";
    std::string prereq = "-";  // the manifest's prerequisite installer (Phase 3 T1)
    std::map<std::string, std::uint64_t> tag_bytes;  // install tag -> bytes of the files carrying it (Phase 5)
    if (!hidden && !item.requires_ownership_token) {
      auto loc = epic::FetchManifestLocation(transport, config, a.namespace_id, a.catalog_item_id, a.app_name,
                                             tokens.access_token, cancel);
      if (loc.status == epic::ApiStatus::kOk) {
        auto raw = epic::DownloadVerifiedManifest(transport, config, loc.location, cancel);
        epic::Manifest m;
        if (raw.status == epic::ApiStatus::kOk &&
            epic::ParseManifest(raw.bytes.data(), raw.bytes.size(), loc.location.secrets, &m) ==
                epic::ManifestStatus::kOk) {
          dl_bytes = m.TotalDownloadBytes();
          inst_bytes = m.TotalInstallBytes();
          exe = m.meta.launch_exe.empty() ? "(none)" : m.meta.launch_exe;
          if (!m.meta.prereq_path.empty()) prereq = m.meta.prereq_path + " " + m.meta.prereq_args;
          for (const auto& file : m.files)
            for (const auto& tag : file.install_tags) tag_bytes[tag] += file.file_size;
        }
      }
    }
    std::printf("  %s cid=%s ns=%s app=%s offline=%d ovt=%d 3p=%s dl=%.1fMB inst=%.1fMB exe=%s | %s\n",
                hidden ? "[skip]" : "[game]", a.catalog_item_id.c_str(), a.namespace_id.c_str(), a.app_name.c_str(),
                item.can_run_offline ? 1 : 0, item.requires_ownership_token ? 1 : 0,
                item.third_party_store.empty() ? "-" : item.third_party_store.c_str(),
                static_cast<double>(dl_bytes) / (1024.0 * 1024.0), static_cast<double>(inst_bytes) / (1024.0 * 1024.0),
                exe.c_str(), item.title.c_str());
    if (prereq != "-") std::printf("      prereq=%s\n", prereq.c_str());
    for (const auto& [tag, bytes] : tag_bytes)
      std::printf("      tag=%s bytes=%.1fMB\n", tag.c_str(), static_cast<double>(bytes) / (1024.0 * 1024.0));
    if (!item.dlc_catalog_ids.empty()) std::printf("      dlc_items=%zu\n", item.dlc_catalog_ids.size());
    if (item.is_dlc()) std::printf("      dlc_of=%s\n", item.main_game_catalog_id.c_str());
  }
  tokens.Wipe();
  return 0;
}

int VerifyOwnedChunk(const std::string& data, const std::string& ca, const char* ns, const char* cid, const char* app) {
  const std::atomic<bool> cancel{false};
  epic::SessionStore store({data, true, {}});
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  epic::Tokens tokens;
  if (!RefreshAndSave(store, transport, config, &tokens)) return 1;

  auto loc = epic::FetchManifestLocation(transport, config, ns, cid, app, tokens.access_token, cancel);
  tokens.Wipe();
  if (loc.status != epic::ApiStatus::kOk) {
    std::printf("verify-chunk: manifest location failed status=%ld\n", loc.http_status);
    return 1;
  }
  auto raw = epic::DownloadVerifiedManifest(transport, config, loc.location, cancel);
  if (raw.status != epic::ApiStatus::kOk) {
    std::printf("verify-chunk: manifest download failed status=%ld\n", raw.http_status);
    return 1;
  }
  epic::Manifest m;
  std::string reason;
  if (epic::ParseManifest(raw.bytes.data(), raw.bytes.size(), loc.location.secrets, &m, &reason) !=
      epic::ManifestStatus::kOk) {
    std::printf("verify-chunk: manifest parse failed (%s)\n", reason.c_str());
    return 1;
  }
  std::printf("manifest: version=%u feature_level=%u chunks=%zu files=%zu exe=%s\n", m.version, m.meta.feature_level,
              m.chunks.size(), m.files.size(), m.meta.launch_exe.c_str());
  return VerifyOneChunk(transport, config, loc.location, m);
}

int SignOut(const std::string& data, const std::string& ca) {
  const std::atomic<bool> cancel{false};
  epic::SessionStore store({data, true, {}});
  auto transport = epic::ClientTransport(ca);
  const auto config = epic::ClientConfig::Default();
  epic::Tokens tokens;
  if (RefreshAndSave(store, transport, config, &tokens)) {
    epic::KillSession(transport, config, tokens.access_token, cancel);
    tokens.Wipe();
  }
  std::filesystem::remove(PendingPath(data));
  const auto cleared = store.Clear();
  std::printf("sign-out: %s\n", cleared.ok ? "done" : "failed");
  return cleared.ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::string ca = PLAYDEN_EPIC_DEV_CA_BUNDLE;
  std::string data;
  int at = 1;
  for (; at < argc; ++at) {
    if (std::strcmp(argv[at], "--ca") == 0 && at + 1 < argc) {
      ca = argv[++at];
    } else if (std::strcmp(argv[at], "--data") == 0 && at + 1 < argc) {
      data = argv[++at];
    } else {
      break;
    }
  }
  if (at >= argc) return Usage();
  const std::string cmd = argv[at++];
  const int rest = argc - at;

  if (ca.empty()) {
    std::fputs("No CA bundle: pass --ca <file>.\n", stderr);
    return 2;
  }
  if (cmd == "public-check" && rest == 0) return PublicCheck(ca);

  if (!Absolute(data)) {
    std::fputs("This command needs --data <absolute folder> (no symlinks).\n", stderr);
    return 2;
  }
  if (cmd == "begin-sign-in" && rest == 0) return BeginSignIn(data, ca);
  if (cmd == "complete-sign-in" && rest == 0) return CompleteSignIn(data, ca);
  if (cmd == "restore" && rest == 0) return Restore(data, ca);
  if (cmd == "probe-rotation" && rest == 0) return ProbeRotation(data, ca);
  if (cmd == "exchange" && rest == 0) return Exchange(data, ca);
  if (cmd == "owned" && rest == 0) return Owned(data, ca);
  if (cmd == "verify-chunk" && rest == 3) return VerifyOwnedChunk(data, ca, argv[at], argv[at + 1], argv[at + 2]);
  if (cmd == "sign-out" && rest == 0) return SignOut(data, ca);
  return Usage();
}
