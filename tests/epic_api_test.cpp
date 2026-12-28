// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/api.h"
#include "epic/catalog_cache.h"
#include "epic/chunk.h"
#include "epic/hash.h"
#include "epic/manifest.h"
#include "platform/utc_time.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace playden;
using namespace playden::epic;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

steam::HttpResponse JsonResponse(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

void TestImageUrlAllowlist() {
  CHECK(IsAllowedEpicImageUrl("https://cdn1.epicgames.com/offer/ns/tall.jpg"));
  CHECK(IsAllowedEpicImageUrl("https://cdn2.unrealengine.com/Diesel/product/wide.png?w=1200"));
  CHECK(IsAllowedEpicImageUrl("https://static-assets-prod.epicgames.com/item.jpg"));

  CHECK(!IsAllowedEpicImageUrl("http://cdn1.epicgames.com/offer/tall.jpg"));
  CHECK(!IsAllowedEpicImageUrl("https://cdn1.epicgames.com:8443/offer/tall.jpg"));
  CHECK(!IsAllowedEpicImageUrl("https://user@cdn1.epicgames.com/offer/tall.jpg"));
  CHECK(!IsAllowedEpicImageUrl("https://notepicgames.com/offer/tall.jpg"));
  CHECK(!IsAllowedEpicImageUrl("https://cdn.cloudflare.steamstatic.com/steam/apps/220/header.jpg"));
}

void TestAssetsRecordsAndCatalog() {
  const auto cfg = ClientConfig::Default();
  std::atomic<bool> cancel{false};

  Transport assets_tx = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(
        200,
        R"([{"appName":"Delores","labelName":"Live-Windows","buildVersion":"1.0.4","catalogItemId":"0F8FAD5BD9CB469FA16570867728950E","namespace":"delores_ns","assetId":"Delores","sidecarRvn":2},{"appName":"../bad","buildVersion":"1","catalogItemId":"0f8fad5bd9cb469fa16570867728950e","namespace":"ns"}])");
  };
  const auto assets = FetchWindowsAssets(assets_tx, cfg, "tok", cancel);
  CHECK(assets.status == ApiStatus::kOk && assets.assets.size() == 1);
  CHECK(assets.assets[0].app_name == "Delores");
  CHECK(assets.assets[0].catalog_item_id == "0f8fad5bd9cb469fa16570867728950e");
  CHECK(assets.assets[0].sidecar_rvn == 2);

  // Library pagination with nextCursor + loop stop.
  int pages = 0;
  Transport lib_tx = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
    ++pages;
    if (pages == 1) {
      CHECK(req.url.find("cursor=") == std::string::npos);
      return JsonResponse(
          200,
          R"({"records":[{"namespace":"ns1","catalogItemId":"0F8FAD5BD9CB469FA16570867728950E","appName":"App1","sandboxType":"Public","acquisitionDate":"2026-12-28T17:00:05.123Z"}],"responseMetadata":{"nextCursor":"page2"}})");
    }
    CHECK(req.url.find("cursor=page2") != std::string::npos);
    return JsonResponse(
        200,
        R"({"records":[{"namespace":"ns2","catalogItemId":"7c9e6679742540de944be07fc1f90ae7","appName":"App2","sandboxType":"Mods","acquisitionDate":"yesterday"}],"responseMetadata":{}})");
  };
  const auto records = FetchLibraryRecords(lib_tx, cfg, "tok", cancel);
  CHECK(records.status == ApiStatus::kOk && pages == 2 && records.records.size() == 2);
  CHECK(records.records[0].catalog_item_id == "0f8fad5bd9cb469fa16570867728950e");
  CHECK(records.records[1].sandbox_type == "Mods");
  // When the account got it; a date that doesn't read as one is none.
  CHECK(records.records[0].acquired_at == 1'798'477'205u && !records.records[1].acquired_at);
  {
    using playden::platform::ParseIsoTime;
    CHECK(ParseIsoTime("2026-12-28T17:00:05Z") == 1'798'477'205u);
    CHECK(ParseIsoTime("2026-12-28T17:00:05+0000") == 1'798'477'205u);
    CHECK(ParseIsoTime("2026-12-28T18:30:05.5+01:30") == 1'798'477'205u);
    CHECK(ParseIsoTime("2026-12-28T12:00:05-05:00") == 1'798'477'205u);
    CHECK(ParseIsoTime("2024-02-29T00:00:00Z") == 1'709'164'800u && !ParseIsoTime("2023-02-29T00:00:00Z"));
    for (const char* bad : {"", "2026-12-28", "2026-12-28T17:00:05", "2026-12-28 17:00:05Z", "2026-13-01T00:00:00Z",
                            "2026-12-32T00:00:00Z", "2026-12-28T24:00:00Z", "2026-12-28T17:00:05.Z",
                            "2026-12-28T17:00:05Zx", "2026-12-28T17:00:05+1:00x", "2026-12-28T17:00:05+ab:cd",
                            "1970-01-01T00:00:00Z", "0001-01-01T00:00:00Z", "20x6-12-28T17:00:05Z"})
      CHECK(!ParseIsoTime(bad));
  }

  // The date joins its asset by app name; an asset whose record names no app takes its item's date.
  {
    const auto asset = [](const char* app, const char* id) {
      Asset a;
      a.app_name = app;
      a.catalog_item_id = id;
      a.namespace_id = "ns";
      return a;
    };
    const auto record = [](const char* app, const char* id, std::uint64_t date) {
      LibraryRecord r;
      r.namespace_id = "ns";
      r.catalog_item_id = id;
      r.app_name = app;
      r.acquired_at = date;
      return r;
    };
    constexpr char kOne[] = "11111111111111111111111111111111";
    constexpr char kTwo[] = "22222222222222222222222222222222";
    constexpr char kThree[] = "33333333333333333333333333333333";
    constexpr char kFour[] = "44444444444444444444444444444444";
    const auto selected = SelectLibraryAssets({asset("One", kOne), asset("Two", kTwo), asset("Three", kThree),
                                               asset("Four", kFour)},
                                              {record("One", kOne, 50), record("Other", kOne, 10), record("", kTwo, 30),
                                               record("", kTwo, 20), record("FourStaging", kFour, 40)});
    CHECK(selected.candidates.size() == 4);
    CHECK(!selected.candidates[3].acquired_at);  // another app's date is not this one's
    CHECK(selected.candidates[0].acquired_at == 50u && selected.candidates[1].acquired_at == 20u);
    CHECK(!selected.candidates[2].acquired_at);
  }

  // Catalog response: cover/hero filtering, offline default true unless "false", OwnershipToken, partner store.
  const auto cat = ParseCatalogResponse(
      R"({
        "0f8fad5bd9cb469fa16570867728950e": {
          "id": "0f8fad5bd9cb469fa16570867728950e",
          "namespace": "delores_ns",
          "title": "Delores",
          "description": "Mini-adventure",
          "developer": "Terrible Toybox",
          "keyImages": [
            {"type": "OfferImageTall", "url": "https://evil.example/bad.jpg"},
            {"type": "DieselGameBoxTall", "url": "https://cdn1.epicgames.com/delores/tall.jpg"},
            {"type": "DieselGameBox", "url": "https://cdn2.unrealengine.com/delores/wide.jpg"}
          ],
          "categories": [{"path": "games"}, {"path": "applications"}],
          "dlcItemList": [{"id": "7C9E6679742540DE944BE07FC1F90AE7"}],
          "customAttributes": {
            "FolderName": {"type": "STRING", "value": "Delores"},
            "CanRunOffline": {"type": "STRING", "value": "false"},
            "OwnershipToken": {"type": "STRING", "value": "true"},
            "AdditionalCommandLine": {"type": "STRING", "value": "-windowed"},
            "ProcessNames": {"type": "STRING", "value": "LeagueClientUx.exe, Bin/Helper.EXE,,LeagueClientUx.exe"},
            "MainWindowProcessName": {"type": "STRING", "value": "leagueclientux.exe"}
          }
        }
      })",
      "0f8fad5bd9cb469fa16570867728950e");
  CHECK(cat.status == ApiStatus::kOk);
  CHECK(cat.item.title == "Delores" && cat.item.developer == "Terrible Toybox");
  CHECK(cat.item.cover_url == "https://cdn1.epicgames.com/delores/tall.jpg");
  CHECK(cat.item.hero_url == "https://cdn2.unrealengine.com/delores/wide.jpg");
  // Program names: both attributes, file names only, lower case, each once.
  CHECK((cat.item.process_names == std::vector<std::string>{"leagueclientux.exe", "helper.exe"}));
  {
    const auto with_names = [](const std::string& names) {
      return ParseCatalogResponse(
                 R"({"0f8fad5bd9cb469fa16570867728950e":{"id":"0f8fad5bd9cb469fa16570867728950e","title":"G",)"
                 R"("customAttributes":{"ProcessNames":{"value":")" + names + R"("},)"
                 R"("MainWindowProcessName":{"value":"Main.exe"}}}})",
                 "0f8fad5bd9cb469fa16570867728950e")
          .item.process_names;
    };
    // Semicolons separate too; spaces, tabs and line breaks around a name go; a Windows path keeps its file name.
    CHECK((with_names(R"(A.exe;  B.exe\r\n, C:\\Games\\D.EXE)") ==
           std::vector<std::string>{"a.exe", "b.exe", "d.exe", "main.exe"}));
    // Too many names to keep: the list says nothing rather than leave out the one the build has.
    std::string many;
    for (std::size_t i = 0; i < kMaxProcessNames; ++i) many += "p" + std::to_string(i) + ".exe,";
    CHECK(with_names(many).empty());
  }
  CHECK(!cat.item.can_run_offline && cat.item.requires_ownership_token && !cat.item.is_dlc());
  CHECK(cat.item.dlc_catalog_ids == std::vector<std::string>{"7c9e6679742540de944be07fc1f90ae7"});
  CHECK(cat.item.additional_command_line == "-windowed");
}

void TestChunkAndJsonManifest() {
  // Uncompressed, zlib-compressed, and AES-256 encrypted test chunks.
  const std::string plain = "Hello Epic BuildPatch chunk payload! " + std::string(512, 'Z');
  const Sha1Digest expected_sha = Sha1Of(plain.data(), plain.size());
  const Guid guid{0x01020304u, 0x05060708u, 0x090a0b0cu, 0x0d0e0f10u};

  for (bool compress : {false, true}) {
    Bytes raw;
    CHECK(EncodeTestChunk(guid, plain.data(), plain.size(), 0x1122334455667788ull, compress, nullptr, nullptr, &raw));
    DecodedChunk out;
    CHECK(DecodeChunk(raw.data(), raw.size(), {}, &expected_sha, &out) == ChunkStatus::kOk);
    CHECK(out.guid == guid && out.data.size() == plain.size());
    CHECK(std::memcmp(out.data.data(), plain.data(), plain.size()) == 0);

    Sha1Digest wrong_sha = expected_sha;
    wrong_sha[0] ^= 0xff;
    CHECK(DecodeChunk(raw.data(), raw.size(), {}, &wrong_sha, &out) == ChunkStatus::kHashMismatch);
  }

  // AES-256 encrypted chunk: requires matching key in secrets map.
  const Guid secret_guid{0xaabbccddu, 0x11223344u, 0x55667788u, 0x9900aabb};
  Bytes aes_key(32, 0x42);
  Bytes enc_raw;
  CHECK(EncodeTestChunk(guid, plain.data(), plain.size(), 12345ull, true, &secret_guid, &aes_key, &enc_raw));
  DecodedChunk enc_out;
  CHECK(DecodeChunk(enc_raw.data(), enc_raw.size(), {}, &expected_sha, &enc_out) == ChunkStatus::kMissingKey);
  const std::map<std::string, std::string> secrets{
      {secret_guid.ToUpperHex(), std::string(64, '0').replace(0, 64, [] {
         std::string h;
         for (int i = 0; i < 32; ++i) h += "42";
         return h;
       }())}};
  CHECK(DecodeChunk(enc_raw.data(), enc_raw.size(), secrets, &expected_sha, &enc_out) == ChunkStatus::kOk);
  CHECK(enc_out.data.size() == plain.size() && std::memcmp(enc_out.data.data(), plain.data(), plain.size()) == 0);

  // Legacy JSON manifest with UE 3-digit little-endian byte blobs.
  const std::string json_manifest = R"({
    "ManifestFileVersion": "013000000000",
    "bIsFileData": false,
    "AppID": "000000000000",
    "AppNameString": "HorizonChaseTurbo",
    "BuildVersionString": "1.9.1",
    "LaunchExeString": "HorizonChase.exe",
    "LaunchCommand": "-epic",
    "FileManifestList": [
      {
        "Filename": "HorizonChase.exe",
        "FileHash": "001002003004005006007008009010011012013014015016017018019020",
        "bIsUnixExecutable": true,
        "FileChunkParts": [
          {"Guid": "0102030405060708090A0B0C0D0E0F10", "Offset": "000000000000", "Size": "000004000000"}
        ]
      }
    ],
    "ChunkHashList": {"0102030405060708090A0B0C0D0E0F10": "232003000000000000000000"},
    "ChunkShaList": {"0102030405060708090A0B0C0D0E0F10": "00112233445566778899aabbccddeeff00112233"},
    "DataGroupList": {"0102030405060708090A0B0C0D0E0F10": "005"},
    "ChunkFilesizeList": {"0102030405060708090A0B0C0D0E0F10": "032003000000"}
  })";
  Manifest parsed;
  std::string reason;
  CHECK(ParseManifest(json_manifest.data(), json_manifest.size(), {}, &parsed, &reason) == ManifestStatus::kOk);
  CHECK(parsed.meta.app_name == "HorizonChaseTurbo" && parsed.meta.launch_exe == "HorizonChase.exe");
  CHECK(parsed.files.size() == 1 && parsed.files[0].file_size == 1024 && parsed.files[0].is_executable());
  CHECK(parsed.chunks.size() == 1 && parsed.chunks[0].group_number == 5 && parsed.chunks[0].file_size == 800);
  CHECK(parsed.TotalInstallBytes() == 1024);
  CHECK(parsed.ChunkPath(parsed.chunks[0]) == "ChunksV3/05/00000000000003E8_0102030405060708090A0B0C0D0E0F10.chunk");
}

}  // namespace

int main() {
  TestImageUrlAllowlist();
  TestAssetsRecordsAndCatalog();
  TestChunkAndJsonManifest();
  std::puts("epic_api: ok");
  return 0;
}
