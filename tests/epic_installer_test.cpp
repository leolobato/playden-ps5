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
#include <set>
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

// A build whose Content/big.pak is made of seven chunks (#1469): six whole 4000-byte chunks, then the first 1000 bytes of
// a seventh, whose other 3000 bytes are Bin/Game.exe. Uncompressed, so a slice is easy to find on the drive.
struct BigBuild {
  SyntheticBuild build;
  std::vector<std::string> big_chunk_paths;  // the six chunks only big.pak uses
  std::string shared_chunk_path;             // the seventh
  std::vector<Sha1Digest> part_sha1;         // big.pak's seven slices
};

BigBuild MakeBigBuild(const std::string& version) {
  BigBuild out;
  SyntheticBuild& b = out.build;
  b.build_version = version;
  b.secret_guid_hex = Guid{0xdeadbeefu, 0x11223344u, 0x55667788u, 0x99aabbccu}.ToUpperHex();
  struct Chunk {
    Guid guid;
    std::string plain;
    ChunkInfo info;
    Bytes raw;
  };
  std::vector<Chunk> chunks;
  for (std::uint32_t i = 0; i < 7; ++i) {
    Chunk c;
    c.guid = Guid{0xb1000000u + i, 0x01020304u, 0x05060708u, 0x090a0b0cu};
    c.plain = MakePatternBytes(4000, static_cast<std::uint8_t>(40 + i));
    CHECK(EncodeTestChunk(c.guid, c.plain.data(), c.plain.size(), 500ull + i, /*compress=*/false, nullptr, nullptr,
                          &c.raw));
    c.info.guid = c.guid;
    c.info.rolling_hash = 500ull + i;
    c.info.sha1 = Sha1Of(c.plain.data(), c.plain.size());
    c.info.group_number = JsonChunkGroupNumber(c.guid);
    c.info.window_size = 4000;
    c.info.file_size = c.raw.size();
    const std::string rel = ChunkRelativePath(c.info, 13);
    b.chunks_by_rel_path[rel] = c.raw;
    if (i < 6) out.big_chunk_paths.push_back(rel);
    else out.shared_chunk_path = rel;
    chunks.push_back(std::move(c));
  }
  std::string big;
  for (std::size_t i = 0; i < 6; ++i) {
    big += chunks[i].plain;
    out.part_sha1.push_back(chunks[i].info.sha1);
  }
  big += chunks[6].plain.substr(0, 1000);
  out.part_sha1.push_back(Sha1Of(chunks[6].plain.data(), 1000));
  const std::string exe = chunks[6].plain.substr(1000);
  b.expected_files["Content/big.pak"] = big;
  b.expected_files["Bin/Game.exe"] = exe;
  const Sha1Digest big_sha = Sha1Of(big.data(), big.size());
  const Sha1Digest exe_sha = Sha1Of(exe.data(), exe.size());

  const auto part = [](const Guid& g, std::uint64_t offset, std::uint64_t size) {
    return "{\"Guid\": \"" + g.ToUpperHex() + "\", \"Offset\": \"" + U64ToUeBlob(offset) + "\", \"Size\": \"" +
           U64ToUeBlob(size) + "\"}";
  };
  std::string big_parts;
  for (std::size_t i = 0; i < 6; ++i) big_parts += part(chunks[i].guid, 0, 4000) + ", ";
  big_parts += part(chunks[6].guid, 0, 1000);
  const auto list = [&chunks](const std::function<std::string(const Chunk&)>& value) {
    std::string text;
    for (const auto& c : chunks) {
      if (!text.empty()) text += ", ";
      text += "\"" + c.guid.ToUpperHex() + "\": \"" + value(c) + "\"";
    }
    return "{" + text + "}";
  };
  b.manifest_bytes =
      "{\n"
      "  \"ManifestFileVersion\": \"013000000000\",\n"
      "  \"bIsFileData\": false,\n"
      "  \"AppID\": \"000000000000\",\n"
      "  \"AppNameString\": \"HorizonChaseTurbo\",\n"
      "  \"BuildVersionString\": \"" + version + "\",\n"
      "  \"LaunchExeString\": \"bin\\\\game.exe\",\n"
      "  \"LaunchCommand\": \"\",\n"
      "  \"FileManifestList\": [\n"
      "    {\"Filename\": \"Content/big.pak\", \"FileHash\": \"" + ToUeBlob(big_sha.data(), 20) +
      "\", \"FileChunkParts\": [" + big_parts + "]},\n"
      "    {\"Filename\": \"Bin/Game.exe\", \"FileHash\": \"" + ToUeBlob(exe_sha.data(), 20) +
      "\", \"FileChunkParts\": [" + part(chunks[6].guid, 1000, 3000) + "]}\n"
      "  ],\n"
      "  \"ChunkHashList\": " + list([](const Chunk& c) { return U64ToUeBlob(c.info.rolling_hash, 8); }) + ",\n"
      "  \"ChunkShaList\": " + list([](const Chunk& c) { return HexLower(c.info.sha1.data(), 20); }) + ",\n"
      "  \"DataGroupList\": " + list([](const Chunk& c) {
        char t[4];
        std::snprintf(t, sizeof(t), "%03u", static_cast<unsigned>(c.info.group_number));
        return std::string(t, 3);
      }) + ",\n"
      "  \"ChunkFilesizeList\": " + list([](const Chunk& c) { return U64ToUeBlob(c.raw.size(), 8); }) + ",\n"
      "  \"ChunkWindowSizeList\": " + list([](const Chunk&) { return U64ToUeBlob(4000, 4); }) + "\n"
      "}\n";
  b.manifest_sha1 = Sha1HexOf(b.manifest_bytes.data(), b.manifest_bytes.size());
  return out;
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
  std::map<std::string, int> chunk_gets_by_path;
  int location_gets = 0;
  int cancel_after_chunk_gets = 0;
  std::atomic<bool>* cancel_to_trigger = nullptr;
  // The console's DNS stops answering (#1476): every request times out in its lookup, from the start or once this
  // many chunks have been fetched.
  bool lookups_time_out = false;
  int lookups_time_out_after_chunk_gets = 0;
  int timed_out_lookups = 0;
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
    if (st.lookups_time_out) {
      ++st.timed_out_lookups;
      steam::HttpResponse timed_out;
      timed_out.error = steam::HttpError::kTimeout;
      timed_out.transport_code = 28;
      timed_out.lookup_failed = true;
      return timed_out;
    }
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
          ++st.chunk_gets_by_path[rel];
          if (st.cancel_after_chunk_gets > 0 && st.chunk_gets >= st.cancel_after_chunk_gets && st.cancel_to_trigger) {
            st.cancel_to_trigger->store(true);
          }
          if (st.lookups_time_out_after_chunk_gets > 0 && st.chunk_gets >= st.lookups_time_out_after_chunk_gets) {
            st.lookups_time_out = true;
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

// The index of the plan entry at `path` (folders and files count, in the plan's order).
std::size_t PlanEntryIndex(const fs::path& plan, const std::string& path) {
  const std::string text = ReadAllBytes(plan);
  std::size_t index = 0;
  std::size_t at = 0;
  while (at < text.size()) {
    const auto end = text.find('\n', at);
    const std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
    at = end == std::string::npos ? text.size() : end + 1;
    if (line.rfind("D\t", 0) != 0 && line.rfind("F\t", 0) != 0) continue;
    if (line.substr(2, line.find('\t', 2) - 2) == path) return index;
    ++index;
  }
  CHECK(false);
  return 0;
}

// The parts of file `index` the journal's `p` lines name.
std::set<std::size_t> JournalParts(const fs::path& journal, std::size_t index) {
  const std::string text = ReadAllBytes(journal);
  const std::string prefix = "p\t" + std::to_string(index) + "\t";
  std::set<std::size_t> parts;
  std::size_t at = 0;
  while (at < text.size()) {
    const auto end = text.find('\n', at);
    if (end == std::string::npos) break;
    const std::string line = text.substr(at, end - at);
    at = end + 1;
    if (line.rfind(prefix, 0) == 0) parts.insert(std::stoul(line.substr(prefix.size())));
  }
  return parts;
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

  // 0. The download journal (#1469): an `x` line undoes an earlier `f` and `p` lines; a part's last line wins; a torn
  //    last line counts for nothing and is cut off before a run appends.
  {
    const fs::path jdir = scratch / "journal-unit";
    fs::create_directories(jdir);
    std::vector<PlanEntry> entries(3);
    entries[0].directory = true;
    entries[0].path = "Dir";
    for (std::size_t i = 1; i < 3; ++i) {
      entries[i].path = "Dir/f" + std::to_string(i);
      entries[i].size = 100;
      entries[i].sha1 = Sha1Of("x", 1);
      entries[i].parts.resize(4);
    }
    const std::string sha = HexLower(Sha1Of("x", 1).data(), 20);
    const std::string other = HexLower(Sha1Of("y", 1).data(), 20);
    const fs::path journal = jdir / "journal";
    {
      FILE* fp = std::fopen(journal.c_str(), "wb");
      CHECK(fp != nullptr);
      const std::string text = "f\t1\t100\t" + sha + "\n" +      // file 1 verified...
                               "x\t1\n" +                        // ...then written again
                               "p\t1\t0\t" + sha + "\n" +        // a part of the new copy
                               "p\t2\t1\t" + other + "\n" +      // file 2: part 1, then again with another digest
                               "p\t2\t1\t" + sha + "\n" +
                               "p\t2\t9\t" + sha + "\n" +        // no such part
                               "p\t0\t0\t" + sha + "\n" +        // a folder
                               "p\t2\t2\t" + sha.substr(0, 10);  // torn
      std::fwrite(text.data(), 1, text.size(), fp);
      std::fclose(fp);
    }
    const auto read = ReadResumeJournal(journal.string(), entries);
    CHECK(!read.verified[1] && !read.verified[2]);
    CHECK(read.parts.size() == 2);
    CHECK(read.parts[0].first.file == 1 && read.parts[0].first.part == 0);
    CHECK(read.parts[1].first.file == 2 && read.parts[1].first.part == 1 && read.parts[1].second == Sha1Of("x", 1));
    CHECK(TrimTornJournalTail(journal.string()));
    const std::string trimmed = ReadAllBytes(journal);
    CHECK(!trimmed.empty() && trimmed.back() == '\n' && trimmed.find(sha.substr(0, 10) + "\n") == std::string::npos);
    {
      FILE* fp = std::fopen(journal.c_str(), "wb");
      std::fwrite("p\t1\t0", 1, 5, fp);
      std::fclose(fp);
    }
    CHECK(TrimTornJournalTail(journal.string()) && fs::file_size(journal) == 0);
    CHECK(TrimTornJournalTail((jdir / "missing").string()));
    fs::remove_all(jdir);
  }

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

  // 4b. A download stopped in the middle of a file keeps the parts of it already written (#1469): the resume checks
  //     each on the drive, fetches only the rest, and says from the first moment what it kept.
  {
    const SyntheticBuild saved_build = stub.active_build;
    const BigBuild big = MakeBigBuild("3.0.0");
    stub.active_build = big.build;
    stores::EpicInstallRunner::Tuning serial = tuning;
    serial.parallel = 1;
    runner.SetTuning(serial);
    const auto big_gets = [&] {
      std::lock_guard<std::mutex> lk(stub.mu);
      int n = 0;
      for (const auto& rel : big.big_chunk_paths) n += stub.chunk_gets_by_path[rel];
      return n;
    };
    const auto clear_logs = [&] {
      std::lock_guard<std::mutex> lk(log_mu);
      install_logs.clear();
    };
    const auto logs = [&] {
      std::lock_guard<std::mutex> lk(log_mu);
      return install_logs;
    };
    // Starts a download in `dir` and stops it after three chunks; the parts of big.pak its journal names.
    const auto stop_after_three = [&](const fs::path& dir) {
      std::atomic<bool> cancel_mid{false};
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.chunk_gets = 0;
        stub.cancel_after_chunk_gets = 3;
        stub.cancel_to_trigger = &cancel_mid;
      }
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, cancel_mid, {}, {}).canceled);
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.cancel_after_chunk_gets = 0;
        stub.cancel_to_trigger = nullptr;
        stub.chunk_gets_by_path.clear();
      }
      const auto index = PlanEntryIndex(dir / ".playden-epic/plan", "Content/big.pak");
      const auto parts = JournalParts(dir / ".playden-download/epic-journal", index);
      CHECK(!parts.empty() && parts.size() < 7);
      CHECK(!fs::exists(dir / ".playden-install.json"));
      return std::make_pair(index, parts);
    };
    const auto check_files = [&](const fs::path& dir) {
      for (const auto& [rel, expected_bytes] : big.build.expected_files) CHECK(ReadAllBytes(dir / rel) == expected_bytes);
    };
    const auto whole_parts = [](const std::set<std::size_t>& parts) {
      return static_cast<int>(std::count_if(parts.begin(), parts.end(), [](std::size_t p) { return p < 6; }));
    };
    const auto kept_bytes = [](const std::set<std::size_t>& parts) {
      std::uint64_t n = 0;
      for (const auto p : parts) n += p < 6 ? 4000 : 1000;
      return n;
    };

    // Kept: only the chunks not written yet are fetched, and the Queue's first numbers (before Epic is asked for the
    // download's links) already count the kept parts.
    {
      const fs::path dir = vol_internal / "resume-parts";
      const auto [index, parts] = stop_after_three(dir);
      (void)index;
      int locations_before = 0;
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        locations_before = stub.location_gets;
      }
      int locations_at_first = -1;
      std::uint64_t first_done = 0, first_total = 0, first_held = 0;
      const auto progress = [&](std::uint64_t done, std::uint64_t total, std::uint64_t held) {
        if (locations_at_first >= 0) return;
        std::lock_guard<std::mutex> lk(stub.mu);
        locations_at_first = stub.location_gets;
        first_done = done;
        first_total = total;
        first_held = held;
      };
      clear_logs();
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, no_cancel, progress, {}).ok);
      CHECK(locations_at_first == locations_before);
      CHECK(first_total > 0 && first_done > 0 && first_done < first_total);
      CHECK(first_held == kept_bytes(parts));
      CHECK(big_gets() == 6 - whole_parts(parts));
      const std::string want = "step=resume kept=" + std::to_string(kept_bytes(parts)) + " kept_files=0 kept_parts=" +
                               std::to_string(parts.size()) + " dropped=0 dropped_parts=0";
      CHECK(logs().find(want) != std::string::npos);
      check_files(dir);
      CHECK(runner.Remove(dir.string()).empty());
    }

    // A kept part whose bytes changed on the drive is fetched again, and a torn last line counts for nothing.
    {
      const fs::path dir = vol_internal / "resume-damaged";
      const auto [index, parts] = stop_after_three(dir);
      const std::size_t damaged = *parts.begin();
      {
        FILE* fp = std::fopen((dir / "Content/big.pak").c_str(), "r+b");
        CHECK(fp != nullptr);
        CHECK(std::fseek(fp, static_cast<long>(damaged * 4000 + 10), SEEK_SET) == 0);
        std::fputc(0x5a ^ ReadAllBytes(dir / "Content/big.pak")[damaged * 4000 + 10], fp);
        std::fclose(fp);
        FILE* jfp = std::fopen((dir / ".playden-download/epic-journal").c_str(), "ab");
        CHECK(jfp != nullptr);
        const std::string torn = "p\t" + std::to_string(index) + "\t";
        std::fwrite(torn.data(), 1, torn.size(), jfp);
        std::fclose(jfp);
      }
      // Before the session is ready the Queue gets the journal's word (no read-back): the damaged part still counts.
      {
        epic::EpicInstaller::Target saved;
        saved.catalog_item_id = kCatalogId;
        saved.root = dir.string();
        const auto estimate = epic::EpicInstaller::SavedProgress(saved);
        CHECK(estimate && estimate->held == kept_bytes(parts) && estimate->done > 0 && estimate->done < estimate->total);
      }
      clear_logs();
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, no_cancel, {}, {}).ok);
      CHECK(big_gets() == 6 - whole_parts(parts) + (damaged < 6 ? 1 : 0));
      CHECK(logs().find("kept_parts=" + std::to_string(parts.size() - 1)) != std::string::npos);
      CHECK(logs().find("dropped_parts=1") != std::string::npos);
      CHECK(logs().find("result=redo") == std::string::npos);
      check_files(dir);
      CHECK(runner.Remove(dir.string()).empty());
    }

    // Every part written but no `f` line (Playden closed before the file's check): checked, nothing fetched for it.
    {
      const fs::path dir = vol_internal / "resume-all-kept";
      const auto [index, parts] = stop_after_three(dir);
      (void)parts;
      {
        FILE* fp = std::fopen((dir / "Content/big.pak").c_str(), "wb");
        CHECK(fp != nullptr);
        const auto& bytes = big.build.expected_files.at("Content/big.pak");
        std::fwrite(bytes.data(), 1, bytes.size(), fp);
        std::fclose(fp);
        FILE* jfp = std::fopen((dir / ".playden-download/epic-journal").c_str(), "ab");
        CHECK(jfp != nullptr);
        for (std::size_t p = 0; p < 7; ++p) {
          const std::string line = "p\t" + std::to_string(index) + "\t" + std::to_string(p) + "\t" +
                                   HexLower(big.part_sha1[p].data(), 20) + "\n";
          std::fwrite(line.data(), 1, line.size(), jfp);
        }
        std::fclose(jfp);
      }
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, no_cancel, {}, {}).ok);
      CHECK(big_gets() == 0);
      check_files(dir);
      CHECK(runner.Remove(dir.string()).empty());
    }

    // A copy cut shorter than its journaled parts keeps none of them: they are fetched again.
    {
      const fs::path dir = vol_internal / "resume-short";
      const auto [index, parts] = stop_after_three(dir);
      (void)index;
      fs::resize_file(dir / "Content/big.pak", 0);
      clear_logs();
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, no_cancel, {}, {}).ok);
      CHECK(big_gets() == 6);
      CHECK(logs().find("kept_parts=0 dropped=0 dropped_parts=" + std::to_string(parts.size())) != std::string::npos);
      check_files(dir);
      CHECK(runner.Remove(dir.string()).empty());
    }

    // A file written in full whose copy changed since (cut short) is written again, and an `x` line says so before
    // anything else is written: if Playden closes again, its old `f` line can't pass a half-written copy.
    {
      const fs::path dir = vol_internal / "resume-stale-f";
      const auto [index, parts] = stop_after_three(dir);
      (void)index;
      (void)parts;
      const auto exe_index = PlanEntryIndex(dir / ".playden-epic/plan", "Bin/Game.exe");
      const std::string& exe = big.build.expected_files.at("Bin/Game.exe");
      {
        FILE* fp = std::fopen((dir / ".playden-download/epic-journal").c_str(), "ab");
        CHECK(fp != nullptr);
        const std::string line = "f\t" + std::to_string(exe_index) + "\t" + std::to_string(exe.size()) + "\t" +
                                 HexLower(Sha1Of(exe.data(), exe.size()).data(), 20) + "\n";
        std::fwrite(line.data(), 1, line.size(), fp);
        std::fclose(fp);
        FILE* dfp = std::fopen((dir / "Bin/Game.exe").c_str(), "wb");
        CHECK(dfp != nullptr);
        std::fwrite(exe.data(), 1, 10, dfp);
        std::fclose(dfp);
      }
      std::atomic<bool> cancel_again{false};
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.chunk_gets = 0;
        stub.cancel_after_chunk_gets = 1;
        stub.cancel_to_trigger = &cancel_again;
      }
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, cancel_again, {}, {}).canceled);
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.cancel_after_chunk_gets = 0;
        stub.cancel_to_trigger = nullptr;
      }
      const std::string journal = ReadAllBytes(dir / ".playden-download/epic-journal");
      CHECK(journal.find("x\t" + std::to_string(exe_index) + "\n") != std::string::npos);
      CHECK(runner.Install(GameId::Epic(kCatalogId), dir.string(), {}, no_cancel, {}, {}).ok);
      check_files(dir);
      CHECK(runner.Remove(dir.string()).empty());
    }

    stub.active_build = saved_build;
    runner.SetTuning(tuning);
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

  // 8. The console's DNS stops answering mid-download (#1476). The download waits and tries again, each try logging
  //    what failed; after kNetworkStopsBeforeFailing tries in a row with nothing downloaded it stops and says the PS5
  //    couldn't find Epic's servers. Retried once DNS answers again: new links, and what was downloaded is kept.
  {
    stores::EpicInstallRunner::Tuning serial = tuning;
    serial.parallel = 1;
    runner.SetTuning(serial);
    const fs::path dns_dir = vol_internal / "dns";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.chunk_gets = 0;
      stub.chunk_gets_by_path.clear();
      stub.lookups_time_out_after_chunk_gets = 1;
    }
    {
      std::lock_guard<std::mutex> lk(log_mu);
      install_logs.clear();
    }
    std::uint64_t first_done = 0;
    bool reported = false;
    const auto progress = [&](std::uint64_t done, std::uint64_t, std::uint64_t) {
      if (!reported) first_done = done;
      reported = true;
    };
    const auto first = runner.Install(GameId::Epic(kCatalogId), dns_dir.string(), {}, no_cancel, progress, {});
    CHECK(!first.ok && first.retry_later && first.waiting == stores::EpicInstallRunner::kWaitingForEpic);
    {
      std::lock_guard<std::mutex> lk(log_mu);
      // The chunk's lookups timed out: the log says so, not just "timeout".
      CHECK(install_logs.find("result=chunk_network chunk=ChunksV") != std::string::npos);
      CHECK(install_logs.find("step=download result=stopped error=network") != std::string::npos);
      CHECK(install_logs.find(" last=timeout curl=28 at=lookup") != std::string::npos);
    }
    int lookups_before = 0;
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out_after_chunk_gets = 0;
      lookups_before = stub.timed_out_lookups;
    }
    // The first try downloaded a chunk; the next ones get nowhere. Each asks Epic again (a lookup each), and the
    // kNetworkStopsBeforeFailing-th stop in a row ends the wait.
    for (int attempt = 2; attempt < stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt) {
      reported = false;
      const auto again = runner.Install(GameId::Epic(kCatalogId), dns_dir.string(), {}, no_cancel, progress, {});
      CHECK(!again.ok && again.retry_later && again.waiting == stores::EpicInstallRunner::kWaitingForEpic);
      CHECK(reported && first_done > 0);  // what the first try downloaded is shown at once
    }
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      CHECK(stub.timed_out_lookups > lookups_before);
    }
    {
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(install_logs.find("error=network corrupt_retries=0 stalls=0 links=0 redone=0 last=timeout curl=28 "
                              "at=lookup") != std::string::npos);
      CHECK(install_logs.find("result=unreachable") == std::string::npos);
    }
    const auto gave_up = runner.Install(GameId::Epic(kCatalogId), dns_dir.string(), {}, no_cancel, progress, {});
    CHECK(!gave_up.ok && !gave_up.retry_later && gave_up.failure == stores::EpicInstallRunner::kCantFindEpic);
    {
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(install_logs.find("step=download result=unreachable stops=" +
                              std::to_string(stores::EpicInstallRunner::kNetworkStopsBeforeFailing) + " lookup=1") !=
            std::string::npos);
    }
    // A retry after that: the count started again, so it waits as before.
    const auto resumed_down = runner.Install(GameId::Epic(kCatalogId), dns_dir.string(), {}, no_cancel, progress, {});
    CHECK(!resumed_down.ok && resumed_down.retry_later);

    // DNS answers again: a new link, the rest downloaded, the first chunk not fetched again.
    std::map<std::string, int> gets_before;
    int locations_before = 0;
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = false;
      gets_before = stub.chunk_gets_by_path;
      locations_before = stub.location_gets;
    }
    CHECK(gets_before.size() == 1);
    const auto done = runner.Install(GameId::Epic(kCatalogId), dns_dir.string(), {}, no_cancel, progress, {});
    CHECK(done.ok);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      CHECK(stub.location_gets > locations_before);
      for (const auto& [rel, count] : gets_before) CHECK(stub.chunk_gets_by_path[rel] == count);
    }
    for (const auto& [rel, text] : stub.active_build.expected_files) CHECK(ReadAllBytes(dns_dir / rel) == text);
    CHECK(runner.Remove(dns_dir.string()).empty());
    runner.SetTuning(tuning);
  }

  // 8a. Without any download between them, the stops count up; one that downloads something starts the count again.
  {
    const fs::path flaky_dir = vol_internal / "flaky";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = true;
    }
    for (int attempt = 1; attempt < stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt) {
      const auto down = runner.Install(GameId::Epic(kCatalogId), flaky_dir.string(), {}, no_cancel, {}, {});
      CHECK(!down.ok && down.retry_later);
    }
    // Epic is reached for a moment: a chunk is downloaded before the lookups fail again.
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = false;
      stub.chunk_gets = 0;
      stub.lookups_time_out_after_chunk_gets = 1;
    }
    stores::EpicInstallRunner::Tuning serial = tuning;
    serial.parallel = 1;
    runner.SetTuning(serial);
    const auto partial = runner.Install(GameId::Epic(kCatalogId), flaky_dir.string(), {}, no_cancel,
                                        [](std::uint64_t, std::uint64_t, std::uint64_t) {}, {});
    CHECK(!partial.ok && partial.retry_later);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out_after_chunk_gets = 0;
    }
    // Another kNetworkStopsBeforeFailing - 2 stops still wait.
    for (int attempt = 2; attempt < stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt) {
      const auto down = runner.Install(GameId::Epic(kCatalogId), flaky_dir.string(), {}, no_cancel, {}, {});
      CHECK(!down.ok && down.retry_later);
    }
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = false;
    }
    CHECK(runner.Install(GameId::Epic(kCatalogId), flaky_dir.string(), {}, no_cancel, {}, {}).ok);
    CHECK(runner.Remove(flaky_dir.string()).empty());
    runner.SetTuning(tuning);
  }

  // 8b. A stop for an Epic that answers 503 says "Can't reach Epic", not DNS.
  {
    const fs::path busy_dir = vol_internal / "busy";
    stub.chunk_status = 503;
    stores::EpicInstallRunner::Result last;
    for (int attempt = 1; attempt <= stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt)
      last = runner.Install(GameId::Epic(kCatalogId), busy_dir.string(), {}, no_cancel, {}, {});
    CHECK(!last.ok && !last.retry_later && last.failure == stores::EpicInstallRunner::kCantReachEpic);
    stub.chunk_status = 0;
    {
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(install_logs.find(" last=status=503") != std::string::npos);
      CHECK(install_logs.find("lookup=0") != std::string::npos);
    }
    CHECK(runner.Remove(busy_dir.string()).empty());
  }

  // 8c. A canceled job's stops don't carry over: the game queued again starts its own count.
  {
    const fs::path again_dir = vol_internal / "requeued";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = true;
    }
    for (int attempt = 1; attempt < stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt)
      CHECK(runner.Install(GameId::Epic(kCatalogId), again_dir.string(), {}, no_cancel, {}, {}).retry_later);
    runner.Queued(GameId::Epic(kCatalogId));
    for (int attempt = 1; attempt < stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt)
      CHECK(runner.Install(GameId::Epic(kCatalogId), again_dir.string(), {}, no_cancel, {}, {}).retry_later);
    const auto last = runner.Install(GameId::Epic(kCatalogId), again_dir.string(), {}, no_cancel, {}, {});
    CHECK(!last.retry_later && last.failure == stores::EpicInstallRunner::kCantFindEpic);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = false;
    }
    CHECK(runner.Remove(again_dir.string()).empty());
  }

  // 8d. DNS fails while the access token needs refreshing: those stops count too, for an install and an update.
  {
    const fs::path expired_root = scratch / "expired-user";
    fs::create_directories(expired_root);
    epic::SessionStore expired_store({expired_root.string(), true, {}});
    CHECK(expired_store.Save(seed_session).ok);
    std::atomic<std::int64_t> clock{1000};
    epic::Session::Options opts;
    opts.user_root = expired_root.string();
    opts.now_seconds = [&clock] { return clock.load(); };
    epic::Session expiring(expired_store, MakeStubTransport(stub), std::move(opts));
    CHECK(expiring.Restore(no_cancel).kind == RestoreOutcome::Kind::kSignedIn);
    stores::EpicInstallRunner expiring_runner(
        expiring, [&] { return MakeStubTransport(stub); }, [] { return std::string("brazilian"); },
        bundled_exe.string(), append_log, [&](const std::string&) { return fake_free_bytes; });
    expiring_runner.SetTuning(tuning);
    const fs::path expired_dir = vol_internal / "expired";
    CHECK(expiring_runner.Install(GameId::Epic(kCatalogId), expired_dir.string(), {}, no_cancel, {}, {}).ok);
    clock += 100000;  // the access token has expired
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = true;
    }
    {
      std::lock_guard<std::mutex> lk(log_mu);
      install_logs.clear();
    }
    const fs::path other_dir = vol_internal / "expired-other";
    for (int attempt = 1; attempt < stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt) {
      const auto down = expiring_runner.Install(GameId::Epic(kCatalogId), other_dir.string(), {}, no_cancel, {}, {});
      CHECK(down.retry_later && down.waiting == stores::EpicInstallRunner::kWaitingForEpic);
    }
    const auto install_gave_up =
        expiring_runner.Install(GameId::Epic(kCatalogId), other_dir.string(), {}, no_cancel, {}, {});
    CHECK(!install_gave_up.retry_later && install_gave_up.failure == stores::EpicInstallRunner::kCantReachEpic);
    {
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(install_logs.find("step=plan result=network") != std::string::npos);
      CHECK(install_logs.find("result=unreachable stops=" +
                              std::to_string(stores::EpicInstallRunner::kNetworkStopsBeforeFailing)) !=
            std::string::npos);
    }
    stores::EpicInstallRunner::Result update_last;
    for (int attempt = 1; attempt <= stores::EpicInstallRunner::kNetworkStopsBeforeFailing; ++attempt)
      update_last = expiring_runner.Update(GameId::Epic(kCatalogId), expired_dir.string(), {}, no_cancel, {}, {},
                                           [] { return true; });
    CHECK(!update_last.retry_later && update_last.failure == stores::EpicInstallRunner::kCantReachEpic);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.lookups_time_out = false;
    }
    CHECK(expiring_runner.Remove(expired_dir.string()).empty());
    expiring_runner.Remove(other_dir.string());
  }

  {
    std::lock_guard<std::mutex> lk(log_mu);
    AssertNoSecretsInText(install_logs);
  }

  std::puts("epic_installer: ok");
  return 0;
}
