// SPDX-License-Identifier: GPL-3.0-or-later
// End-to-end tests for EpicInstaller and EpicInstallRunner (host and PLAYDEN_PLATFORM_PS5=1 _native_policy):
// - Multi-chunk, shared-chunk, zlib-compressed, uncompressed, AES-256 encrypted, and 0-byte file assembly
// - Secret-free .playden-epic/plan & clean install.log (zero CDN query tokens or AES keys persisted/logged)
// - Refusal of bad manifest SHA-1, bad chunk SHA-1, and partner-launcher titles before download; ownership-token
//   titles install, and their record says they need the token
// - Resume after cancel AND simulated power loss before journal commit (torn journal line + half-written file)
// - Live buildVersion / manifest SHA-1 change mid-download -> clean re-plan
// - CDN failover (primary 503 -> secondary 200) and CDN 403 expired link refresh mid-download
// - ENOSPC free-space refusal before downloading chunks
// - Sign-out / revoked token waiting state + RetryWaiting, Move across drives, and Uninstall

#include "epic/chunk.h"
#include "epic/chunk_fetch.h"
#include "epic/hash.h"
#include "epic/installer.h"
#include "epic/manifest.h"
#include "epic/plan_file.h"
#include "epic/session.h"
#include "epic/session_store.h"
#include "installs/game_move.h"
#include "installs/install_record.h"
#include "installs/install_service.h"
#include "runtime/epic_launch.h"
#include "stores/epic_install.h"

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace playden;
using namespace playden::epic;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

constexpr char kAccountId[] = "0f8fad5bd9cb469fa16570867728950e";
constexpr char kCatalogId[] = "54ff4322184a4c3086ee6da0a2d20f79";
constexpr char kOvtCatalogId[] = "202e7a517bac4c278cec2ea3cd4dec05";
constexpr char kPartnerCatalogId[] = "33333333333333333333333333333333";
constexpr char kSecretQueryToken[] = "verify_token_SUPER_SECRET_CDN_QUERY_999";
constexpr char kSecretAesHex[] = "4242424242424242424242424242424242424242424242424242424242424242";

std::string MakePatternBytes(std::size_t n, std::uint8_t seed) {
  std::string s(n, '\0');
  std::uint32_t x = 0x12345678u ^ seed;
  for (std::size_t i = 0; i < n; ++i) {
    x = x * 1664525u + 1013904223u;
    s[i] = static_cast<char>((x >> 16) & 0xffu);
  }
  return s;
}

std::string ReadAllBytes(const fs::path& p) {
  FILE* fp = std::fopen(p.c_str(), "rb");
  CHECK(fp != nullptr);
  std::string out;
  char buf[4096];
  for (std::size_t n = 0; (n = std::fread(buf, 1, sizeof(buf), fp)) > 0;) out.append(buf, n);
  std::fclose(fp);
  return out;
}

// Formats a byte sequence as Unreal's 3-digit decimal JSON blob ("001002...").
std::string ToUeBlob(const void* data, std::size_t n) {
  const auto* b = static_cast<const std::uint8_t*>(data);
  std::string out;
  out.reserve(n * 3);
  char tmp[4];
  for (std::size_t i = 0; i < n; ++i) {
    std::snprintf(tmp, sizeof(tmp), "%03u", static_cast<unsigned>(b[i]));
    out.append(tmp, 3);
  }
  return out;
}

std::string U64ToUeBlob(std::uint64_t val, std::size_t byte_count = 4) {
  std::vector<std::uint8_t> le(byte_count, 0);
  for (std::size_t i = 0; i < byte_count && i < 8; ++i) le[i] = static_cast<std::uint8_t>((val >> (8 * i)) & 0xffu);
  return ToUeBlob(le.data(), le.size());
}

struct SyntheticBuild {
  std::string build_version;
  std::string manifest_bytes;
  std::string manifest_sha1;
  std::map<std::string, Bytes> chunks_by_rel_path;
  std::map<std::string, std::string> expected_files;
  std::string secret_guid_hex;
};

SyntheticBuild MakeSyntheticBuild(const std::string& version, std::uint8_t seed_offset) {
  SyntheticBuild b;
  b.build_version = version;

  // Chunk 1 (zlib compressed): shared between Bin/Game.exe (first 5000 B) and Data/shared.bin (last 3000 B)!
  const std::string c1_plain = MakePatternBytes(8000, static_cast<std::uint8_t>(1 + seed_offset));
  // Chunk 2 (AES-256-GCM encrypted + zlib): second half of Bin/Game.exe (4000 B)!
  const std::string c2_plain = MakePatternBytes(4000, static_cast<std::uint8_t>(2 + seed_offset));
  // Chunk 3 (uncompressed): Redist/vc_prereq.exe (1200 B)! The manifest gives its file size 4 bytes short, as Epic's
  // manifests sometimes do (#1431: 51 of League of Legends' 73 chunks).
  const std::string c3_plain = MakePatternBytes(1200, static_cast<std::uint8_t>(3 + seed_offset));

  const Guid g1{0x11111111u + seed_offset, 0x22222222u, 0x33333333u, 0x44444444u};
  const Guid g2{0x55555555u + seed_offset, 0x66666666u, 0x77777777u, 0x88888888u};
  const Guid g3{0x99999999u + seed_offset, 0xaaaaaaaau, 0xbbbbbbbbu, 0xccccccccu};
  const Guid sec_guid{0xdeadbeefu, 0x11223344u, 0x55667788u, 0x99aabbccu};
  b.secret_guid_hex = sec_guid.ToUpperHex();

  Bytes aes_key(32, 0x42);
  Bytes c1_raw, c2_raw, c3_raw;
  CHECK(EncodeTestChunk(g1, c1_plain.data(), c1_plain.size(), 101ull, /*compress=*/true, nullptr, nullptr, &c1_raw));
  CHECK(EncodeTestChunk(g2, c2_plain.data(), c2_plain.size(), 102ull, /*compress=*/true, &sec_guid, &aes_key, &c2_raw));
  CHECK(EncodeTestChunk(g3, c3_plain.data(), c3_plain.size(), 103ull, /*compress=*/false, nullptr, nullptr, &c3_raw));

  const auto make_chunk_info = [](const Guid& g, std::uint64_t rolling_hash, const std::string& plain,
                                  const Bytes& raw) {
    ChunkInfo ci;
    ci.guid = g;
    ci.rolling_hash = rolling_hash;
    ci.sha1 = Sha1Of(plain.data(), plain.size());
    ci.group_number = JsonChunkGroupNumber(g);
    ci.window_size = static_cast<std::uint32_t>(plain.size());
    ci.file_size = raw.size();
    return ci;
  };
  const ChunkInfo ci1 = make_chunk_info(g1, 101ull, c1_plain, c1_raw);
  const ChunkInfo ci2 = make_chunk_info(g2, 102ull, c2_plain, c2_raw);
  const ChunkInfo ci3 = make_chunk_info(g3, 103ull, c3_plain, c3_raw);

  // Feature level 13 ("013000000000") -> ChunksV3/<group>/<hash>_<guid>.chunk
  b.chunks_by_rel_path[ChunkRelativePath(ci1, 13)] = c1_raw;
  b.chunks_by_rel_path[ChunkRelativePath(ci2, 13)] = c2_raw;
  b.chunks_by_rel_path[ChunkRelativePath(ci3, 13)] = c3_raw;

  const std::string game_exe = c1_plain.substr(0, 5000) + c2_plain;
  const std::string shared_bin = c1_plain.substr(5000, 3000);
  const std::string empty_txt;
  b.expected_files["Bin/Game.exe"] = game_exe;
  b.expected_files["Data/shared.bin"] = shared_bin;
  b.expected_files["Data/empty.txt"] = empty_txt;
  b.expected_files["Redist/vc_prereq.exe"] = c3_plain;
  // Tagged files are installed too when no install tags are chosen.
  b.expected_files["Optional/dlc_pack.dat"] = c3_plain;

  const Sha1Digest exe_sha = Sha1Of(game_exe.data(), game_exe.size());
  const Sha1Digest shared_sha = Sha1Of(shared_bin.data(), shared_bin.size());
  const Sha1Digest empty_sha = Sha1Of(nullptr, 0);
  const Sha1Digest prereq_sha = Sha1Of(c3_plain.data(), c3_plain.size());

  const auto group_blob = [](std::uint8_t grp) {
    char t[4];
    std::snprintf(t, sizeof(t), "%03u", static_cast<unsigned>(grp));
    return std::string(t, 3);
  };

  // Note: for encrypted chunk g2, legacy JSON manifests carry secret keys via ManifestLocation::secrets (chunk v4 header
  // carries secret_guid inside the chunk itself, and ChunkFetchSpec passes secret_guid_hex when non-empty). Let's also
  // test DecodeChunk's embedded v4 secret_guid!
  b.manifest_bytes =
      "{\n"
      "  \"ManifestFileVersion\": \"013000000000\",\n"
      "  \"bIsFileData\": false,\n"
      "  \"AppID\": \"000000000000\",\n"
      "  \"AppNameString\": \"HorizonChaseTurbo\",\n"
      "  \"BuildVersionString\": \"" +
      version +
      "\",\n"
      "  \"LaunchExeString\": \"bin\\\\game.exe\",\n"
      "  \"LaunchCommand\": \"-epic\",\n"
      "  \"PrereqName\": \"VC Redist\",\n"
      "  \"PrereqPath\": \"redist\\\\vc_prereq.exe\",\n"
      "  \"PrereqArgs\": \"/quiet\",\n"
      "  \"FileManifestList\": [\n"
      "    {\"Filename\": \"Bin/Game.exe\", \"FileHash\": \"" +
      ToUeBlob(exe_sha.data(), 20) +
      "\", \"bIsUnixExecutable\": true, \"FileChunkParts\": ["
      "{\"Guid\": \"" +
      g1.ToUpperHex() + "\", \"Offset\": \"" + U64ToUeBlob(0) + "\", \"Size\": \"" + U64ToUeBlob(5000) +
      "\"}, {\"Guid\": \"" + g2.ToUpperHex() + "\", \"Offset\": \"" + U64ToUeBlob(0) + "\", \"Size\": \"" +
      U64ToUeBlob(4000) +
      "\"}]},\n"
      "    {\"Filename\": \"Data/shared.bin\", \"FileHash\": \"" +
      ToUeBlob(shared_sha.data(), 20) + "\", \"FileChunkParts\": [{\"Guid\": \"" + g1.ToUpperHex() +
      "\", \"Offset\": \"" + U64ToUeBlob(5000) + "\", \"Size\": \"" + U64ToUeBlob(3000) +
      "\"}]},\n"
      "    {\"Filename\": \"Data/empty.txt\", \"FileHash\": \"" +
      ToUeBlob(empty_sha.data(), 20) +
      "\", \"FileChunkParts\": []},\n"
      "    {\"Filename\": \"Redist/vc_prereq.exe\", \"FileHash\": \"" +
      ToUeBlob(prereq_sha.data(), 20) + "\", \"FileChunkParts\": [{\"Guid\": \"" + g3.ToUpperHex() +
      "\", \"Offset\": \"" + U64ToUeBlob(0) + "\", \"Size\": \"" + U64ToUeBlob(1200) +
      "\"}]},\n"
      "    {\"Filename\": \"Optional/dlc_pack.dat\", \"FileHash\": \"" +
      ToUeBlob(prereq_sha.data(), 20) + "\", \"InstallTags\": [\"opt_dlc\"], \"FileChunkParts\": [{\"Guid\": \"" +
      g3.ToUpperHex() + "\", \"Offset\": \"" + U64ToUeBlob(0) + "\", \"Size\": \"" + U64ToUeBlob(1200) +
      "\"}]}\n"
      "  ],\n"
      "  \"ChunkHashList\": {\"" +
      g1.ToUpperHex() + "\": \"" + U64ToUeBlob(101, 8) + "\", \"" + g2.ToUpperHex() + "\": \"" + U64ToUeBlob(102, 8) +
      "\", \"" + g3.ToUpperHex() + "\": \"" + U64ToUeBlob(103, 8) +
      "\"},\n"
      "  \"ChunkShaList\": {\"" +
      g1.ToUpperHex() + "\": \"" + HexLower(ci1.sha1.data(), 20) + "\", \"" + g2.ToUpperHex() + "\": \"" +
      HexLower(ci2.sha1.data(), 20) + "\", \"" + g3.ToUpperHex() + "\": \"" + HexLower(ci3.sha1.data(), 20) +
      "\"},\n"
      "  \"DataGroupList\": {\"" +
      g1.ToUpperHex() + "\": \"" + group_blob(ci1.group_number) + "\", \"" + g2.ToUpperHex() + "\": \"" +
      group_blob(ci2.group_number) + "\", \"" + g3.ToUpperHex() + "\": \"" + group_blob(ci3.group_number) +
      "\"},\n"
      "  \"ChunkFilesizeList\": {\"" +
      g1.ToUpperHex() + "\": \"" + U64ToUeBlob(c1_raw.size(), 8) + "\", \"" + g2.ToUpperHex() + "\": \"" +
      U64ToUeBlob(c2_raw.size(), 8) + "\", \"" + g3.ToUpperHex() + "\": \"" + U64ToUeBlob(c3_raw.size() - 4, 8) +
      "\"},\n"
      "  \"ChunkWindowSizeList\": {\"" +
      g1.ToUpperHex() + "\": \"" + U64ToUeBlob(8000, 4) + "\", \"" + g2.ToUpperHex() + "\": \"" +
      U64ToUeBlob(4000, 4) + "\", \"" + g3.ToUpperHex() + "\": \"" + U64ToUeBlob(1200, 4) +
      "\"}\n"
      "}\n";
  b.manifest_sha1 = Sha1HexOf(b.manifest_bytes.data(), b.manifest_bytes.size());
  return b;
}

steam::HttpResponse MakeResp(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

steam::HttpResponse MakeBytesResp(long status, const Bytes& body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body = body;
  return r;
}

// What the HTTP client answers: a body past the request's max_response_bytes is dropped as too large (curl 23).
steam::HttpResponse CappedResp(const steam::HttpRequest& req, long status, const Bytes& body) {
  if (req.max_response_bytes != 0 && body.size() > req.max_response_bytes) {
    steam::HttpResponse r;
    r.error = steam::HttpError::kResponseTooLarge;
    r.transport_code = 23;
    return r;
  }
  return MakeBytesResp(status, body);
}

struct StubState {
  std::mutex mu;
  SyntheticBuild active_build;
  bool primary_cdn_down = false;
  int expire_next_cdn_gets = 0;
  long chunk_status = 0;  // non-zero: every chunk GET is answered with this status (404 missing, 503 down)
  int status_chunk_gets = 0;
  bool corrupt_manifest = false;
  bool corrupt_all_chunks = false;
  bool network_down = false;
  int chunk_gets = 0;
  int location_gets = 0;
  int cancel_after_chunk_gets = 0;
  std::atomic<bool>* cancel_to_trigger = nullptr;
};

std::string ManifestLocationJson(const SyntheticBuild& b, int token_epoch) {
  const std::string sidecar_str = R"({\"deploymentId\":\"dep_hct_live\"})";
  return R"({"elements":[{"appName":"HorizonChaseTurbo","labelName":"Live-Windows","buildVersion":")" +
         b.build_version + R"(","hash":")" + b.manifest_sha1 +
         R"(","manifests":[{"uri":"https://fastly-download.epicgames.com/Builds/Org/HCT/default.manifest","queryParams":[{"name":"f_token","value":")" +
         std::string(kSecretQueryToken) + "_" + std::to_string(token_epoch) +
         R"("}]},{"uri":"https://cloudflare.epicgamescdn.com/Builds/Org/HCT/default.manifest"}],"secrets":{")" +
         b.secret_guid_hex + R"(":")" + std::string(kSecretAesHex) + R"("},"sidecar":{"config":")" + sidecar_str +
         R"("}}]})";
}

Transport MakeStubTransport(StubState& st) {
  return [&st](const steam::HttpRequest& req, const std::atomic<bool>&) -> steam::HttpResponse {
    std::unique_lock<std::mutex> lk(st.mu);
    if (st.network_down) {
      steam::HttpResponse down;
      down.error = steam::HttpError::kConnectionFailed;
      return down;
    }
    if (req.url.find("/account/api/oauth/token") != std::string::npos) {
      return MakeResp(
          200,
          R"({"access_token":"eg1~stub_tok","expires_in":7200,"refresh_token":"eg1~stub_ref","refresh_expires":28800,"account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"Leo"})");
    }
    if (req.url.find("/launcher/api/public/assets/Windows") != std::string::npos) {
      return MakeResp(
          200, R"([{"appName":"HorizonChaseTurbo","labelName":"Live-Windows","buildVersion":")" +
                   st.active_build.build_version + R"(","catalogItemId":")" + std::string(kCatalogId) +
                   R"(","namespace":"hct_ns"},{"appName":"DeathStranding","labelName":"Live-Windows","buildVersion":"1.0","catalogItemId":")" +
                   std::string(kOvtCatalogId) +
                   R"(","namespace":"ds_ns"},{"appName":"EAPlayGame","labelName":"Live-Windows","buildVersion":"1.0","catalogItemId":")" +
                   std::string(kPartnerCatalogId) + R"(","namespace":"ea_ns"}])");
    }
    if (req.url.find("/catalog/api/shared/namespace/ds_ns/") != std::string::npos) {
      return MakeResp(
          200, R"({"202e7a517bac4c278cec2ea3cd4dec05":{"id":"202e7a517bac4c278cec2ea3cd4dec05","namespace":"ds_ns","title":"Death Stranding","customAttributes":{"OwnershipToken":{"type":"STRING","value":"true"},"CanRunOffline":{"type":"STRING","value":"false"}}}})");
    }
    if (req.url.find("/catalog/api/shared/namespace/ea_ns/") != std::string::npos) {
      return MakeResp(
          200, R"({"33333333333333333333333333333333":{"id":"33333333333333333333333333333333","namespace":"ea_ns","title":"Partner Game","customAttributes":{"ThirdPartyManagedApp":{"type":"STRING","value":"The EA App"}}}})");
    }
    if (req.url.find("/catalog/api/shared/namespace/hct_ns/") != std::string::npos) {
      return MakeResp(
          200, R"({"54ff4322184a4c3086ee6da0a2d20f79":{"id":"54ff4322184a4c3086ee6da0a2d20f79","namespace":"hct_ns","title":"Horizon Chase Turbo","customAttributes":{"FolderName":{"type":"STRING","value":"HorizonChaseTurbo"},"AdditionalCommandLine":{"type":"STRING","value":"-portal"}}}})");
    }
    if (req.url.find("/launcher/api/public/assets/v2/platform/Windows/") != std::string::npos) {
      ++st.location_gets;
      return MakeResp(200, ManifestLocationJson(st.active_build, st.location_gets));
    }
    if (req.url.find("default.manifest") != std::string::npos) {
      if (st.primary_cdn_down && req.url.find("fastly") != std::string::npos) return MakeResp(503, "down");
      std::string body = st.active_build.manifest_bytes;
      if (st.corrupt_manifest) body[0] = 'X';
      return MakeResp(200, body);
    }
    if (req.url.find(".chunk") != std::string::npos) {
      if (st.primary_cdn_down && req.url.find("fastly") != std::string::npos) return MakeResp(503, "down");
      if (st.expire_next_cdn_gets > 0) {
        --st.expire_next_cdn_gets;
        ++st.status_chunk_gets;
        return MakeResp(403, "expired");
      }
      if (st.chunk_status != 0) {
        ++st.status_chunk_gets;
        return MakeResp(st.chunk_status, "status");
      }
      for (const auto& [rel, raw] : st.active_build.chunks_by_rel_path) {
        if (req.url.find(rel) != std::string::npos) {
          ++st.chunk_gets;
          if (st.cancel_after_chunk_gets > 0 && st.chunk_gets >= st.cancel_after_chunk_gets && st.cancel_to_trigger) {
            st.cancel_to_trigger->store(true);
          }
          Bytes out = raw;
          if (st.corrupt_all_chunks && !out.empty()) out.back() ^= 0xffu;
          return CappedResp(req, 200, out);
        }
      }
      return MakeResp(404, "missing chunk");
    }
    return MakeResp(404, "unknown url");
  };
}

void AssertNoSecretsInText(const std::string& text) {
  CHECK(text.find(kSecretQueryToken) == std::string::npos);
  CHECK(text.find(kSecretAesHex) == std::string::npos);
  CHECK(text.find("eg1~") == std::string::npos);
  CHECK(text.find("f_token") == std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 3);
  const fs::path bundled_exe(argv[1]);
  const fs::path scratch(argv[2]);
  fs::remove_all(scratch);
  fs::create_directories(scratch);

  const fs::path user_root = scratch / "user";
  const fs::path vol_internal = scratch / "internal";
  const fs::path vol_usb = scratch / "usb0";
  fs::create_directories(user_root);
  fs::create_directories(vol_internal);
  fs::create_directories(vol_usb);

  StubState stub;
  stub.active_build = MakeSyntheticBuild("1.9.1", 0);

  epic::SessionStore session_store({user_root.string(), true, {}});
  epic::StoredSession seed_session;
  seed_session.account_id = kAccountId;
  seed_session.display_name = "Leo";
  seed_session.refresh_token = "eg1~seed_refresh";
  seed_session.refresh_expires_at = 1'900'000'000;
  seed_session.generation = 1;
  seed_session.kept = true;
  CHECK(session_store.Save(seed_session).ok);

  epic::Session::Options sess_opts;
  sess_opts.user_root = user_root.string();
  sess_opts.fetch_remote_config = false;
  epic::Session session(session_store, MakeStubTransport(stub), std::move(sess_opts));
  std::atomic<bool> no_cancel{false};
  CHECK(session.Restore(no_cancel).kind == RestoreOutcome::Kind::kSignedIn);

  std::mutex log_mu;
  std::string install_logs;
  const auto append_log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lk(log_mu);
    install_logs += line + "\n";
  };

  std::optional<std::uint64_t> fake_free_bytes = 10ull * 1024 * 1024 * 1024;
  stores::EpicInstallRunner runner(
      session, [&] { return MakeStubTransport(stub); }, [] { return std::string("brazilian"); }, bundled_exe.string(),
      append_log, [&](const std::string&) { return fake_free_bytes; });
  stores::EpicInstallRunner::Tuning tuning;
  tuning.parallel = 2;
  tuning.pause = [](std::uint32_t, const std::atomic<bool>&) {};
  runner.SetTuning(tuning);

  // 1. An ownership-token game installs, and its record says it needs the token (and Epic online) at each start.
  {
    const auto ovt_res =
        runner.Install(GameId::Epic(kOvtCatalogId), (vol_internal / "ovt").string(), {}, no_cancel, {}, {});
    CHECK(ovt_res.ok);
    const auto ovt_rec =
        installs::ReadInstallRecord((vol_internal / "ovt" / installs::kInstallRecordName).string());
    CHECK(ovt_rec && ovt_rec->epic);
    CHECK(ovt_rec->epic->ownership_token && !ovt_rec->epic->can_run_offline);
    CHECK(ovt_rec->epic->catalog_item_id == kOvtCatalogId && ovt_rec->epic->namespace_id == "ds_ns");
    fs::remove_all(vol_internal / "ovt");
  }

  // Partner-launcher games are refused BEFORE downloading any chunk!
  {
    stub.chunk_gets = 0;

    const auto partner_res =
        runner.Install(GameId::Epic(kPartnerCatalogId), (vol_internal / "ea").string(), {}, no_cancel, {}, {});
    CHECK(!partner_res.ok && partner_res.failure == stores::EpicInstallRunner::kPartnerLauncherUnsupported);
    CHECK(stub.chunk_gets == 0);
  }

  // 2. ENOSPC refused before downloading chunks!
  {
    fake_free_bytes = 10 * 1024 * 1024;  // < 64 MiB margin
    stub.chunk_gets = 0;
    const auto res = runner.Install(GameId::Epic(kCatalogId), (vol_internal / "nospace").string(), {}, no_cancel, {}, {});
    CHECK(!res.ok && res.failure == "Not enough free space.");
    CHECK(stub.chunk_gets == 0);
    CHECK(runner.Remove((vol_internal / "nospace").string()).empty());
    fake_free_bytes = 10ull * 1024 * 1024 * 1024;
  }

  // 3. Corrupt manifest SHA-1 and corrupt chunk SHA-1 refused cleanly!
  {
    stub.corrupt_manifest = true;
    const auto m_res =
        runner.Install(GameId::Epic(kCatalogId), (vol_internal / "badman").string(), {}, no_cancel, {}, {});
    CHECK(!m_res.ok && m_res.failure.find("failed verification") != std::string::npos);
    stub.corrupt_manifest = false;
    CHECK(runner.Remove((vol_internal / "badman").string()).empty());

    stub.corrupt_all_chunks = true;
    {
      std::lock_guard<std::mutex> lk(log_mu);
      install_logs.clear();
    }
    const auto c_res =
        runner.Install(GameId::Epic(kCatalogId), (vol_internal / "badchunk").string(), {}, no_cancel, {}, {});
    CHECK(!c_res.ok && c_res.failure.find("failed verification") != std::string::npos);
    stub.corrupt_all_chunks = false;
    {
      // The log says which chunk failed, which check its answers failed, and why the download stopped.
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(install_logs.find("result=chunk_corrupt chunk=ChunksV") != std::string::npos);
      CHECK(install_logs.find(" attempts=" + std::to_string(epic::kChunkAttempts) + " corrupt=" +
                              std::to_string(epic::kChunkAttempts)) != std::string::npos);
      CHECK(install_logs.find("check=decode chunk") != std::string::npos);
      CHECK(install_logs.find("step=download result=stopped error=corrupt corrupt_retries=") != std::string::npos);
      CHECK(install_logs.find("?") == std::string::npos);  // the chunk's path only, never a CDN query
      AssertNoSecretsInText(install_logs);
    }
    CHECK(runner.Remove((vol_internal / "badchunk").string()).empty());
  }

  // 3a. A chunk is "missing" only after every CDN Epic listed was asked: with more CDNs than attempts, the last one
  //     still gets its turn.
  {
    std::vector<std::string> bases;
    for (int i = 0; i <= epic::kChunkAttempts; ++i) bases.push_back("https://cdn" + std::to_string(i) + ".test/Builds");
    std::vector<std::string> asked;
    Transport only_404 = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
      asked.push_back(req.url);
      return MakeResp(404, "missing");
    };
    epic::ChunkFetchSpec spec;
    spec.rel_path = "ChunksV4/00/0000000000000000_00000000000000000000000000000000.chunk";
    spec.compressed_size = 64;
    spec.window_size = 1024;
    const auto result = epic::FetchAndDecodeChunk(only_404, bases, spec, {}, [](std::uint32_t, const std::atomic<bool>&) {},
                                                  no_cancel);
    CHECK(result.kind == epic::ChunkFetchResult::Kind::kMissing);
    CHECK(asked.size() == bases.size());
    CHECK(!asked.empty() && asked.back().rfind(bases.back(), 0) == 0);
  }

  // 3a'. A CDN answer of the wrong length is corrupt, and the result says by how much (for the job's log).
  {
    std::vector<std::string> bases{"https://cdn0.test/Builds", "https://cdn1.test/Builds"};
    Transport short_body = [&](const steam::HttpRequest&, const std::atomic<bool>&) { return MakeResp(200, "short"); };
    epic::ChunkFetchSpec spec;
    spec.rel_path = "ChunksV4/00/0000000000000000_00000000000000000000000000000000.chunk";
    spec.compressed_size = 64;
    spec.window_size = 1024;
    const auto result = epic::FetchAndDecodeChunk(short_body, bases, spec, {},
                                                  [](std::uint32_t, const std::atomic<bool>&) {}, no_cancel);
    CHECK(result.kind == epic::ChunkFetchResult::Kind::kCorrupt);
    CHECK(result.corrupt_attempts == epic::kChunkAttempts);
    CHECK(result.corrupt_check == "size got=5 header=0 manifest=64" && result.corrupt_endpoint == "other");
  }

  // 3a''. A corrupt answer followed by 404s from the other CDNs is still corrupt, and keeps the check it failed.
  {
    std::vector<std::string> bases{"https://cdn0.test/Builds", "https://cdn1.test/Builds"};
    int calls = 0;
    Transport mixed = [&](const steam::HttpRequest&, const std::atomic<bool>&) {
      return calls++ == 0 ? MakeResp(200, "short") : MakeResp(404, "missing");
    };
    epic::ChunkFetchSpec spec;
    spec.rel_path = "ChunksV4/00/0000000000000000_00000000000000000000000000000000.chunk";
    spec.compressed_size = 64;
    spec.window_size = 1024;
    const auto result = epic::FetchAndDecodeChunk(mixed, bases, spec, {},
                                                  [](std::uint32_t, const std::atomic<bool>&) {}, no_cancel);
    CHECK(result.kind == epic::ChunkFetchResult::Kind::kCorrupt);
    CHECK(result.corrupt_check == "size got=5 header=0 manifest=64" && result.last_failure == "status=404");
  }

  // 3a+. The manifest's file size is a hint, not the chunk's length (#1431): Epic's manifests can be short of the file
  //      on the CDN, so a chunk over it still downloads, up to its window plus room for a header. Past that bound, or
  //      when the body isn't the length its own header declares, the answer is corrupt.
  {
    const std::vector<std::string> bases{"https://cdn0.test/Builds"};
    const Guid guid{0x01020304u, 0x05060708u, 0x090a0b0cu, 0x0d0e0f10u};
    const std::string plain = MakePatternBytes(4096, 7);
    Bytes raw;
    CHECK(EncodeTestChunk(guid, plain.data(), plain.size(), 77ull, /*compress=*/false, nullptr, nullptr, &raw));
    epic::ChunkFetchSpec spec;
    spec.guid = guid;
    spec.expected_sha1 = Sha1Of(plain.data(), plain.size());
    spec.rel_path = "ChunksV4/00/000000000000004D_01020304050607080900A0B0C0D0E0F1.chunk";
    spec.window_size = static_cast<std::uint32_t>(plain.size());
    const auto no_pause = [](std::uint32_t, const std::atomic<bool>&) {};
    const auto fetch_with = [&](const Bytes& body, std::uint64_t manifest_size) {
      spec.compressed_size = manifest_size;
      Transport t = [&](const steam::HttpRequest& req, const std::atomic<bool>&) { return CappedResp(req, 200, body); };
      return epic::FetchAndDecodeChunk(t, bases, spec, {}, no_pause, no_cancel);
    };

    // 4 bytes over the manifest (League of Legends), and a manifest size far below the file.
    for (const std::uint64_t manifest_size : {std::uint64_t{raw.size() - 4}, std::uint64_t{900}}) {
      const auto ok = fetch_with(raw, manifest_size);
      CHECK(ok.kind == epic::ChunkFetchResult::Kind::kOk && ok.corrupt_attempts == 0);
      CHECK(std::string(ok.plain.begin(), ok.plain.end()) == plain);
    }

    // The bound: the larger of the window and the manifest's size, plus room for a header and zlib overhead.
    spec.compressed_size = 900;
    CHECK(epic::ChunkResponseCap(spec) == plain.size() + epic::kChunkFileSlackBytes);
    spec.compressed_size = plain.size() * 2;
    CHECK(epic::ChunkResponseCap(spec) == plain.size() * 2 + epic::kChunkFileSlackBytes);
    spec.compressed_size = epic::kMaxCompressedChunkBytes * 2;
    CHECK(epic::ChunkResponseCap(spec) == epic::kMaxCompressedChunkBytes);

    // Past the bound the client drops the answer as too large.
    Bytes huge = raw;
    huge.resize(raw.size() + epic::kChunkFileSlackBytes + 1, 0);
    const auto too_large = fetch_with(huge, raw.size());
    CHECK(too_large.kind == epic::ChunkFetchResult::Kind::kCorrupt);
    CHECK(too_large.corrupt_check == "size got>" + std::to_string(raw.size() + epic::kChunkFileSlackBytes));
    CHECK(too_large.last_failure == "response_too_large curl=23");

    // A compressed chunk the manifest under-states downloads too.
    {
      const std::string text(8192, 'a');
      Bytes zipped;
      CHECK(EncodeTestChunk(guid, text.data(), text.size(), 77ull, /*compress=*/true, nullptr, nullptr, &zipped));
      const auto saved = spec;
      spec.expected_sha1 = Sha1Of(text.data(), text.size());
      spec.window_size = static_cast<std::uint32_t>(text.size());
      const auto ok = fetch_with(zipped, zipped.size() - 4);
      CHECK(ok.kind == epic::ChunkFetchResult::Kind::kOk && std::string(ok.plain.begin(), ok.plain.end()) == text);
      spec = saved;
    }

    // Another chunk from one CDN is corrupt (checked before decoding, so a key it names can't stop the job), and the
    // next CDN's right chunk is used.
    {
      const Guid other{0x0a0b0c0du, 1u, 2u, 3u};
      const Guid sec{0xdeadbeefu, 1u, 2u, 3u};
      const Bytes key(32, 0x24);
      Bytes wrong;
      CHECK(EncodeTestChunk(other, plain.data(), 100, 78ull, /*compress=*/true, &sec, &key, &wrong));
      spec.compressed_size = raw.size();
      const std::vector<std::string> two{"https://cdn0.test/Builds", "https://cdn1.test/Builds"};
      Transport mixed_up = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
        return CappedResp(req, 200, req.url.find("cdn0") != std::string::npos ? wrong : raw);
      };
      const auto ok = epic::FetchAndDecodeChunk(mixed_up, two, spec, {}, no_pause, no_cancel);
      CHECK(ok.kind == epic::ChunkFetchResult::Kind::kOk && ok.corrupt_attempts == 1);
      CHECK(ok.corrupt_check == "guid" && std::string(ok.plain.begin(), ok.plain.end()) == plain);
    }

    // Bytes after the data the header declares, and a body cut short, are corrupt.
    Bytes trailing = raw;
    trailing.push_back(0);
    const auto extra = fetch_with(trailing, raw.size());
    CHECK(extra.kind == epic::ChunkFetchResult::Kind::kCorrupt);
    CHECK(extra.corrupt_check == "size got=" + std::to_string(raw.size() + 1) + " header=" +
                                     std::to_string(raw.size()) + " manifest=" + std::to_string(raw.size()));
    const Bytes truncated(raw.begin(), raw.end() - 4);
    const auto cut = fetch_with(truncated, raw.size() - 4);
    CHECK(cut.kind == epic::ChunkFetchResult::Kind::kCorrupt);
    CHECK(cut.corrupt_check == "size got=" + std::to_string(raw.size() - 4) + " header=" +
                                   std::to_string(raw.size()) + " manifest=" + std::to_string(raw.size() - 4));
  }

  // 3b. A chunk Epic doesn't have stops the job with a clear error instead of waiting for Epic without end: 404 on
  //     every CDN fails at once (no link refresh helps); a 403 that outlives the link refreshes fails too; a 503 is
  //     Epic being down, so the job waits and tries again by itself.
  {
    std::mutex logs_mu;
    std::string logs;
    stores::EpicInstallRunner chunk_runner(
        session, [&] { return MakeStubTransport(stub); }, [] { return std::string("english"); }, bundled_exe.string(),
        [&](const std::string& line) {
          std::lock_guard<std::mutex> lk(logs_mu);
          logs += line + "\n";
        },
        [&](const std::string&) { return fake_free_bytes; });
    chunk_runner.SetTuning(tuning);

    stub.chunk_status = 404;
    stub.status_chunk_gets = 0;
    const int locations_before = stub.location_gets;
    const auto missing =
        chunk_runner.Install(GameId::Epic(kCatalogId), (vol_internal / "missing").string(), {}, no_cancel, {}, {});
    CHECK(!missing.ok && !missing.retry_later && missing.failure == stores::EpicInstallRunner::kChunkUnavailable);
    // Each worker's chunk asked kChunkAttempts times across the CDNs, never refreshed links for a 404.
    CHECK(stub.status_chunk_gets > 0 && stub.status_chunk_gets <= tuning.parallel * epic::kChunkAttempts);
    CHECK(stub.location_gets - locations_before <= 1);
    {
      std::lock_guard<std::mutex> lk(logs_mu);
      CHECK(logs.find("result=chunk_unavailable kind=missing status=404 chunk=ChunksV") != std::string::npos);
      CHECK(logs.find("?") == std::string::npos);  // the chunk's path only, never a CDN query
    }
    stub.chunk_status = 0;
    CHECK(chunk_runner.Remove((vol_internal / "missing").string()).empty());

    stub.expire_next_cdn_gets = 1'000'000;  // refused whatever the links
    const auto refused =
        chunk_runner.Install(GameId::Epic(kCatalogId), (vol_internal / "refused").string(), {}, no_cancel, {}, {});
    CHECK(!refused.ok && !refused.retry_later && refused.failure == stores::EpicInstallRunner::kChunkUnavailable);
    stub.expire_next_cdn_gets = 0;
    CHECK(chunk_runner.Remove((vol_internal / "refused").string()).empty());

    stub.chunk_status = 503;
    const auto down =
        chunk_runner.Install(GameId::Epic(kCatalogId), (vol_internal / "down").string(), {}, no_cancel, {}, {});
    CHECK(!down.ok && down.retry_later && down.waiting == stores::EpicInstallRunner::kWaitingForEpic);
    stub.chunk_status = 0;
    CHECK(chunk_runner.Remove((vol_internal / "down").string()).empty());
  }

  // 4. Cancel mid-download + simulated power loss (torn journal line + unjournaled half-written file) + CDN failover
  //    + CDN 403 link-expiry refresh -> resume completes cleanly without re-fetching exclusively verified chunks!
  const fs::path game_dir = vol_internal / ("epic-" + std::string(kCatalogId));
  {
    stores::EpicInstallRunner::Tuning serial = tuning;
    serial.parallel = 1;
    runner.SetTuning(serial);

    std::atomic<bool> cancel_mid{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.chunk_gets = 0;
      stub.cancel_after_chunk_gets = 1;
      stub.cancel_to_trigger = &cancel_mid;
    }
    const auto stopped = runner.Install(GameId::Epic(kCatalogId), game_dir.string(), {}, cancel_mid, {}, {});
    CHECK(stopped.canceled);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel_after_chunk_gets = 0;
      stub.cancel_to_trigger = nullptr;
    }

    // Verify plan & journal exist, .playden-install.json does NOT exist yet, and plan holds ZERO secrets.
    CHECK(fs::exists(game_dir / ".playden-epic/plan"));
    CHECK(fs::exists(game_dir / ".playden-download/epic-journal"));
    CHECK(!fs::exists(game_dir / ".playden-install.json"));
    AssertNoSecretsInText(ReadAllBytes(game_dir / ".playden-epic/plan"));

    // Simulate power loss mid-journal-append AND leave garbage in an unfinished file!
    {
      FILE* jfp = std::fopen((game_dir / ".playden-download/epic-journal").c_str(), "ab");
      CHECK(jfp != nullptr);
      std::fwrite("f\t99\t123", 1, 8, jfp);  // torn line without '\n'!
      std::fclose(jfp);
      fs::create_directories(game_dir / "Redist");
      FILE* dfp = std::fopen((game_dir / "Redist/vc_prereq.exe").c_str(), "wb");
      CHECK(dfp != nullptr);
      std::fwrite("GARBAGE_HALF_WRITTEN_BEFORE_POWER_LOSS", 1, 38, dfp);
      std::fclose(dfp);
    }

    // Also turn primary Fastly CDN down AND expire the first 2 CDN chunk GETs with HTTP 403!
    int prev_loc_gets = 0;
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.primary_cdn_down = true;
      stub.expire_next_cdn_gets = 2;
      prev_loc_gets = stub.location_gets;
    }
    runner.SetTuning(tuning);

    // Exactly enough free space for the rest: bytes a partly written file already takes are rewritten in place, so
    // they don't count against the drive (the garbage prerequisite above holds 38 of its bytes).
    {
      std::uint64_t need = 0;
      for (const auto& [rel, expected_bytes] : stub.active_build.expected_files) {
        std::error_code ec;
        const auto on_disk = fs::is_regular_file(game_dir / rel, ec) ? fs::file_size(game_dir / rel, ec) : 0;
        need += expected_bytes.size() - std::min<std::uint64_t>(on_disk, expected_bytes.size());
      }
      fake_free_bytes = need + epic::kEpicSpaceMargin;
    }

    const auto resumed = runner.Install(GameId::Epic(kCatalogId), game_dir.string(), {}, no_cancel, {}, {});
    fake_free_bytes = 10ull * 1024 * 1024 * 1024;
    CHECK(resumed.ok);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      CHECK(stub.location_gets > prev_loc_gets);  // refreshed ManifestLocation on 403!
      stub.primary_cdn_down = false;
    }
    CHECK(runner.DownloadServerName() == "Epic · cloudflare");

    // Check every expected file's exact bytes (the tagged file included), staged epic-launch.exe, and record!
    for (const auto& [rel, expected_bytes] : stub.active_build.expected_files) {
      CHECK(ReadAllBytes(game_dir / rel) == expected_bytes);
    }
    CHECK(fs::is_regular_file(game_dir / ".playden-epic/epic-launch.exe"));
    CHECK(!fs::exists(game_dir / ".playden-download"));

    const auto rec = installs::ReadInstallRecord((game_dir / ".playden-install.json").string());
    CHECK(rec.has_value() && rec->epic.has_value());
    CHECK(rec->language == "brazilian");
    CHECK(rec->epic->build_version == "1.9.1");
    CHECK(rec->epic->manifest_sha1 == stub.active_build.manifest_sha1);
    CHECK(rec->epic->catalog_item_id == kCatalogId);
    CHECK(rec->epic->deployment_id == "dep_hct_live");
    CHECK(rec->epic->installed_account_id == kAccountId);
    CHECK(rec->epic->prereq_path == "Redist/vc_prereq.exe");
    CHECK(rec->launches.size() == 1);
    CHECK(rec->launches[0].executable == "Bin/Game.exe");
    CHECK(rec->launches[0].working_directory == "Bin");
    CHECK(rec->launches[0].arguments == "-epic -portal");
  }

  // 5. Live buildVersion change mid-download -> detects build change on resume, cleans old partial files, installs new!
  {
    const fs::path mid_dir = vol_internal / "build-change";
    stores::EpicInstallRunner::Tuning serial = tuning;
    serial.parallel = 1;
    runner.SetTuning(serial);

    std::atomic<bool> cancel_mid{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.chunk_gets = 0;
      stub.cancel_after_chunk_gets = 1;
      stub.cancel_to_trigger = &cancel_mid;
    }
    CHECK(runner.Install(GameId::Epic(kCatalogId), mid_dir.string(), {}, cancel_mid, {}, {}).canceled);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel_after_chunk_gets = 0;
      stub.cancel_to_trigger = nullptr;
      stub.active_build = MakeSyntheticBuild("2.0.0", 77);
    }
    runner.SetTuning(tuning);
    const auto finished = runner.Install(GameId::Epic(kCatalogId), mid_dir.string(), {}, no_cancel, {}, {});
    CHECK(finished.ok);
    for (const auto& [rel, expected_bytes] : stub.active_build.expected_files) {
      CHECK(ReadAllBytes(mid_dir / rel) == expected_bytes);
    }
    const auto rec = installs::ReadInstallRecord((mid_dir / ".playden-install.json").string());
    CHECK(rec && rec->epic && rec->epic->build_version == "2.0.0");
    CHECK(runner.Remove(mid_dir.string()).empty());
    CHECK(!fs::exists(mid_dir));
  }

  // 5b. The same, from a partial install an older Playden planned (a plan this one can't read): its build is unknown,
  //     so the files it placed go before the new build installs, and none of them stays behind untracked.
  {
    const fs::path old_dir = vol_internal / "old-plan";
    std::atomic<bool> cancel_mid{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.chunk_gets = 0;
      stub.cancel_after_chunk_gets = 1;
      stub.cancel_to_trigger = &cancel_mid;
    }
    stores::EpicInstallRunner::Tuning serial = tuning;
    serial.parallel = 1;
    runner.SetTuning(serial);
    CHECK(runner.Install(GameId::Epic(kCatalogId), old_dir.string(), {}, cancel_mid, {}, {}).canceled);
    runner.SetTuning(tuning);
    const auto layout = epic::InstallLayout(old_dir.string());
    {
      std::string plan_text;
      for (const auto byte : ReadAllBytes(layout.plan)) plan_text.push_back(static_cast<char>(byte));
      const auto at = plan_text.find("epic-plan\tv2\t");
      CHECK(at == 0);
      plan_text.replace(at, 13, "epic-plan\tv1\t");
      std::FILE* plan = std::fopen(layout.plan.c_str(), "wb");
      CHECK(plan != nullptr);
      std::fwrite(plan_text.data(), 1, plan_text.size(), plan);
      std::fclose(plan);
      std::FILE* list = std::fopen(layout.file_list.c_str(), "ab");
      CHECK(list != nullptr);
      std::fputs("d\tOnly\nf\tOnly/Old.bin\n", list);
      std::fclose(list);
      fs::create_directories(old_dir / "Only");
      std::FILE* old_file = std::fopen((old_dir / "Only/Old.bin").c_str(), "wb");
      CHECK(old_file != nullptr);
      std::fputs("the old build's", old_file);
      std::fclose(old_file);
    }
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel_after_chunk_gets = 0;
      stub.cancel_to_trigger = nullptr;
      stub.active_build = MakeSyntheticBuild("3.0.0", 78);
    }
    CHECK(runner.Install(GameId::Epic(kCatalogId), old_dir.string(), {}, no_cancel, {}, {}).ok);
    for (const auto& [rel, expected_bytes] : stub.active_build.expected_files) {
      CHECK(ReadAllBytes(old_dir / rel) == expected_bytes);
    }
    CHECK(!fs::exists(old_dir / "Only/Old.bin") && !fs::exists(old_dir / "Only"));
    CHECK(runner.Remove(old_dir.string()).empty());
  }

  // 5c. That clean-up removes only what the list names whole and inside the game's folder: a torn last line (a shorter
  //     path) and a file under a linked folder stay; and a damaged plan whose header names another game removes nothing.
  {
    const auto partial = [&](const fs::path& dir) {
      std::atomic<bool> cancel_mid{false};
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.chunk_gets = 0;
        stub.cancel_after_chunk_gets = 1;
        stub.cancel_to_trigger = &cancel_mid;
      }
      stores::EpicInstallRunner::Tuning serial = tuning;
      serial.parallel = 1;
      runner.SetTuning(serial);
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, cancel_mid, {}, {}).canceled);
      runner.SetTuning(tuning);
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel_after_chunk_gets = 0;
      stub.cancel_to_trigger = nullptr;
    };
    const auto rewrite_plan = [](const std::string& path, const std::function<void(std::string*)>& edit) {
      std::string text;
      for (const auto byte : ReadAllBytes(path)) text.push_back(static_cast<char>(byte));
      edit(&text);
      std::FILE* plan = std::fopen(path.c_str(), "wb");
      CHECK(plan != nullptr);
      std::fwrite(text.data(), 1, text.size(), plan);
      std::fclose(plan);
    };
    const auto append = [](const std::string& path, const char* text) {
      std::FILE* list = std::fopen(path.c_str(), "ab");
      CHECK(list != nullptr);
      std::fputs(text, list);
      std::fclose(list);
    };
    const auto write = [](const fs::path& path, const char* text) {
      fs::create_directories(path.parent_path());
      std::FILE* file = std::fopen(path.c_str(), "wb");
      CHECK(file != nullptr);
      std::fputs(text, file);
      std::fclose(file);
    };

    const fs::path torn_dir = vol_internal / "old-plan-torn";
    const fs::path other_game = vol_internal / "another-game";
    partial(torn_dir);
    {
      const auto layout = epic::InstallLayout(torn_dir.string());
      rewrite_plan(layout.plan, [](std::string* text) { text->replace(0, 13, "epic-plan\tv1\t"); });
      append(layout.file_list, "d\tLinked\nf\tLinked/victim.bin\nf\tKept/Short.bin");  // cut short of .part
      write(other_game / "victim.bin", "another game's");
      fs::create_directory_symlink(other_game, torn_dir / "Linked");
      write(torn_dir / "Kept/Short.bin", "a player's");
    }
    CHECK(runner.Install(GameId::Epic(kCatalogId), torn_dir.string(), {}, no_cancel, {}, {}).ok);
    CHECK(fs::exists(other_game / "victim.bin"));
    CHECK(fs::exists(torn_dir / "Kept/Short.bin"));
    fs::remove(torn_dir / "Linked");
    CHECK(runner.Remove(torn_dir.string()).empty());

    const fs::path named_dir = vol_internal / "old-plan-other-game";
    partial(named_dir);
    {
      const auto layout = epic::InstallLayout(named_dir.string());
      rewrite_plan(layout.plan, [](std::string* text) {
        const auto at = text->find(kCatalogId);
        CHECK(at != std::string::npos && at < text->find('\n'));
        text->replace(at, std::strlen(kCatalogId), std::string(std::strlen(kCatalogId), 'f'));
        *text += "damaged\n";
      });
      append(layout.file_list, "f\tMine.bin\n");
      write(named_dir / "Mine.bin", "not this game's to remove");
    }
    CHECK(runner.Install(GameId::Epic(kCatalogId), named_dir.string(), {}, no_cancel, {}, {}).ok);
    CHECK(fs::exists(named_dir / "Mine.bin"));
    CHECK(runner.Remove(named_dir.string()).empty());
  }

  // 6. InstallService integration: sign-out waiting -> RetryWaiting, Move to USB volume, and Uninstall!
  {
    fs::create_directories(vol_internal / "service-games");
    fs::create_directories(vol_usb / "playden/games");
    installs::GameMover mover({});
    installs::InstallService service(
        {{Store::kEpic, &runner}},
        std::vector<installs::InstallVolume>{
            {installs::InstallService::kPrimaryVolumeId, "Console storage", (vol_internal / "service-games").string(),
             true},
            {"usb0", "USB drive", (vol_usb / "playden/games").string(), true},
        });
    service.SetSpaceQuery([&](const std::string&) { return fake_free_bytes; });
    service.SetRetryDelays(std::chrono::minutes(10), std::chrono::minutes(10));
    service.SetMoveRunner(&mover);

    // Sign out first -> job waits with kWaitingForSignIn!
    CHECK(session.SignOut().ok);
    service.Install(GameId::Epic(kCatalogId), std::nullopt, installs::InstallService::kPrimaryVolumeId);

    const auto wait_until = [&](const std::function<bool()>& pred) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
      while (!pred()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    };

    wait_until([&]() -> bool {
      const auto snap = service.Snapshot();
      return !snap.jobs.empty() && snap.jobs[0].state == installs::InstallJobState::kQueued &&
             snap.jobs[0].failure == stores::EpicInstallRunner::kWaitingForSignIn;
    });

    // Sign back in and RetryWaiting(Store::kEpic) -> install completes!
    CHECK(session_store.Save(seed_session).ok);
    CHECK(session.Restore(no_cancel).kind == RestoreOutcome::Kind::kSignedIn);
    service.RetryWaiting(Store::kEpic);

    wait_until([&]() -> bool {
      const auto snap = service.Snapshot();
      for (const auto& g : snap.installed) {
        if (g.id == GameId::Epic(kCatalogId) && g.available) return true;
      }
      return false;
    });

    // Move from internal storage to USB drive!
    CHECK(service.Move(GameId::Epic(kCatalogId), "usb0").empty());
    wait_until([&]() -> bool {
      const auto snap = service.Snapshot();
      if (!snap.jobs.empty()) return false;
      for (const auto& g : snap.installed) {
        if (g.id == GameId::Epic(kCatalogId) && g.volume_id == "usb0" && g.available) return true;
      }
      return false;
    });
    const fs::path usb_game_dir = vol_usb / "playden/games" / ("epic-" + std::string(kCatalogId));
    CHECK(fs::is_regular_file(usb_game_dir / "Bin/Game.exe"));
    CHECK(fs::is_regular_file(usb_game_dir / ".playden-epic/epic-launch.exe"));

    // Uninstall from USB drive -> folder completely removed!
    service.Uninstall(GameId::Epic(kCatalogId));
    wait_until([&]() -> bool {
      const auto snap = service.Snapshot();
      return snap.installed.empty() && snap.jobs.empty() && snap.uninstalling.empty();
    });
    CHECK(!fs::exists(usb_game_dir));
  }

  // 7. A download that starts while the saved sign-in is still being restored waits for it instead of being taken
  //    for a sign-out; one that never gets a session still waits for sign-in after the settle timeout.
  {
    epic::Session::Options late_opts;
    late_opts.user_root = user_root.string();
    late_opts.fetch_remote_config = false;
    epic::Session late_session(session_store, MakeStubTransport(stub), std::move(late_opts));
    stores::EpicInstallRunner late_runner(
        late_session, [&] { return MakeStubTransport(stub); }, [] { return std::string("english"); },
        bundled_exe.string(), append_log, [&](const std::string&) { return fake_free_bytes; });
    late_runner.SetTuning(tuning);

    late_runner.SetSettleTimeout(std::chrono::milliseconds(50));
    const auto unsettled =
        late_runner.Install(GameId::Epic(kCatalogId), (vol_internal / "late-none").string(), {}, no_cancel, {}, {});
    CHECK(!unsettled.ok && unsettled.retry_later &&
          unsettled.waiting == stores::EpicInstallRunner::kWaitingForSignIn);

    late_runner.SetSettleTimeout(std::chrono::seconds(30));
    stores::EpicInstallRunner::Result late_res;
    std::thread installer_thread([&] {
      late_res =
          late_runner.Install(GameId::Epic(kCatalogId), (vol_internal / "late").string(), {}, no_cancel, {}, {});
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(session_store.Save(seed_session).ok);
    CHECK(late_session.Restore(no_cancel).kind == RestoreOutcome::Kind::kSignedIn);
    installer_thread.join();
    CHECK(late_res.ok);
    CHECK(fs::is_regular_file(vol_internal / "late" / "Bin/Game.exe"));
  }

  {
    std::lock_guard<std::mutex> lk(log_mu);
    AssertNoSecretsInText(install_logs);
  }

  std::puts("epic_installer: ok");
  return 0;
}
