#include "steam/backend/app_info.h"
#include "steam/backend/cloud_mapping.h"
#include "steam/backend/cloud_messages.h"
#include "steam/backend/cloud_sync.h"
#include "steam/backend/steam_cloud_runner.h"
#include "steam/backend/proto_wire.h"

#include <mbedtls/sha1.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <thread>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>
#include "steam_id.h"

using namespace playden;
using namespace playden::steam;
using namespace playden::steam::cloud;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

// The largest single allocation the sync under test makes; the fake server's own are not counted.
std::atomic<bool> g_count_allocations{false};
std::atomic<std::size_t> g_largest_allocation{0};

void* operator new(std::size_t size) {
  if (g_count_allocations && size > g_largest_allocation) g_largest_allocation = size;
  if (void* memory = std::malloc(size ? size : 1)) return memory;
  std::abort();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

struct PauseCounting {
  bool counted = g_count_allocations.exchange(false);
  ~PauseCounting() { g_count_allocations = counted; }
};

constexpr std::uint32_t kApp = 4242;
constexpr std::uint64_t kSteamId = 76561197960287930ULL;

std::vector<std::uint8_t> Bytes(const std::string& text) { return std::vector<std::uint8_t>(text.begin(), text.end()); }

// Steam's transfer paths arrive URL-encoded; the fake encodes names the same way.
std::string Encode(const std::string& text) {
  std::string out;
  for (const char value : text) {
    if (value == ' ' || value == '%') {
      char escaped[4];
      std::snprintf(escaped, sizeof(escaped), "%%%02X", static_cast<unsigned char>(value));
      out += escaped;
    } else {
      out += value;
    }
  }
  return out;
}

std::string Decode(const std::string& text) {
  std::string out;
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (text[index] == '%' && index + 2 < text.size()) {
      out += static_cast<char>(std::strtol(text.substr(index + 1, 2).c_str(), nullptr, 16));
      index += 2;
    } else {
      out += text[index];
    }
  }
  return out;
}

std::vector<std::uint8_t> Sha1(const std::vector<std::uint8_t>& data) {
  std::vector<std::uint8_t> digest(20);
  mbedtls_sha1(data.data(), data.size(), digest.data());
  return digest;
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void WriteText(const std::filesystem::path& path, const std::string& text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

// A single stored zip entry, as Steam sends a compressed Cloud file (method 0 keeps the test simple).
std::vector<std::uint8_t> StoredZip(const std::string& name, const std::vector<std::uint8_t>& data) {
  std::vector<std::uint8_t> zip;
  const auto u16 = [&](std::uint16_t value) { zip.push_back(value & 0xff); zip.push_back(value >> 8); };
  const auto u32 = [&](std::uint32_t value) { for (int shift = 0; shift < 32; shift += 8) zip.push_back((value >> shift) & 0xff); };
  std::uint32_t crc = 0xffffffffu;
  for (const auto byte : data) {
    crc ^= byte;
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  crc = ~crc;
  u32(0x04034b50); u16(20); u16(0); u16(0); u16(0); u16(0); u32(crc); u32(data.size()); u32(data.size());
  u16(name.size()); u16(0);
  zip.insert(zip.end(), name.begin(), name.end());
  zip.insert(zip.end(), data.begin(), data.end());
  const auto central = zip.size();
  u32(0x02014b50); u16(20); u16(20); u16(0); u16(0); u16(0); u16(0); u32(crc); u32(data.size()); u32(data.size());
  u16(name.size()); u16(0); u16(0); u16(0); u16(0); u32(0); u32(0);
  zip.insert(zip.end(), name.begin(), name.end());
  const auto central_size = zip.size() - central;
  u32(0x06054b50); u16(0); u16(0); u16(1); u16(1); u32(central_size); u32(central); u16(0);
  return zip;
}

const char kAppInfo[] = R"VDF("appinfo"
{
	"appid"		"4242"
	"common" { "name" "Cloud Game" "type" "Game" }
	"ufs"
	{
		"quota"		"1000000"
		"maxnumfiles"		"100"
		"savefiles"
		{
			"0" { "root" "WinMyDocuments" "path" "My Games/Cloud Game" "pattern" "*.sav" }
			"1" { "root" "gameinstall" "path" "cfg\\" "pattern" "config.cfg" }
			"2" { "root" "WinAppDataRoaming" "path" "Cloud Game/{64BitSteamID}" "pattern" "*" "recursive" "1" }
			"3" { "root" "MacAppSupport" "path" "Cloud Game" "pattern" "*" "platforms" { "1" "MacOS" } }
			"4" { "root" "LinuxHome" "path" ".cloudgame" "pattern" "*.sav" }
		}
		"rootoverrides"
		{
			"0" { "root" "LinuxHome" "os" "Windows" "useinstead" "WinSavedGames" "addpath" "Cloud Game\\" }
			"1" { "root" "WinMyDocuments" "os" "MacOS" "useinstead" "MacHome" }
		}
	}
}
)VDF";

// Cat Quest (593280): one save location per OS, without "platforms", and overrides between them.
const char kCatQuestAppInfo[] = R"VDF("appinfo"
{
	"appid"		"4242"
	"common" { "name" "Cat Quest" "type" "Game" }
	"ufs"
	{
		"quota"		"1000000"
		"maxnumfiles"		"100"
		"savefiles"
		{
			"1" { "root" "WinAppDataLocalLow" "path" "The Gentlebros Pte_ Ltd_/Cat Quest" "pattern" "*.dat" }
			"2" { "root" "MacAppSupport" "path" "com.thegentlebros.catquest" "pattern" "*.dat" }
		}
		"rootoverrides"
		{
			"1" { "os" "MacOS" "oscompare" "=" "root" "WinAppDataLocalLow" "useinstead" "MacAppSupport"
			      "pathtransforms" { "0" { "find" "The Gentlebros Pte_ Ltd_/Cat Quest" "replace" "com.thegentlebros.catquest" } } }
			"3" { "os" "Windows" "oscompare" "=" "root" "MacAppSupport" "useinstead" "WinAppDataLocalLow"
			      "pathtransforms" { "0" { "find" "com.thegentlebros.catquest" "replace" "The Gentlebros Pte_ Ltd_/Cat Quest" } } }
		}
	}
}
)VDF";

// ---- An in-memory Steam Cloud behind fake CM and HTTP seams. ----
struct FakeCloud {
  struct File {
    std::vector<std::uint8_t> data;
    std::uint64_t time = 0;
    bool zipped = false;
  };
  std::map<std::string, File> files;
  std::uint64_t change = 10;
  std::uint64_t steam_id = kSteamId;
  bool declares_ufs = true;
  bool corrupt_downloads = false;
  bool corrupt_inside_zip = false;  // a zipped file arrives as a valid zip of the wrong bytes
  long upload_status = 200;  // another status refuses every upload block
  long download_status = 200;  // another status refuses every download
  int download_transport_code = 0;  // nonzero fails every download in transport with this curl code
  bool download_cut = false;  // half of every download arrives, then the connection drops
  HttpError download_cut_error = HttpError::kProtocolError;
  std::function<void()> on_begin_batch;
  std::function<void(std::size_t)> on_upload;  // before a block of an upload is read, with how much was
  std::function<void()> after_upload;  // once all of an upload is read
  std::string short_download;  // this file arrives cut, as a complete response
  std::string slow_download;  // this file's download pauses for longer than the keep-alive interval
  std::map<std::string, std::uint64_t> listed_sizes;  // a size the list gives instead of the file's own
  std::string download_blocked_address;  // nonempty: every download's host resolves to this unusable address
  std::uint64_t next_batch = 700;
  std::map<std::string, std::vector<std::uint8_t>> pending;  // uploads in the open batch
  std::vector<std::string> pending_deletes;
  int service_calls = 0;
  std::vector<std::string> methods;
  const char* app_info = kAppInfo;
  bool drop_last_location = true;  // kAppInfo's Linux-rooted location is covered by the mapping test

  std::vector<std::uint8_t> Changelist() const {
    proto::Writer body(8 * 1024 * 1024);
    body.AddVarint(1, change);
    body.AddString(4, "%WinMyDocuments%My Games/Cloud Game");
    for (const auto& [name, file] : files) {
      proto::Writer item;
      const std::string prefix = "%WinMyDocuments%My Games/Cloud Game/";
      if (name.rfind(prefix, 0) == 0) {
        item.AddString(1, name.substr(prefix.size()));
        item.AddVarint(7, 0);
      } else {
        item.AddString(1, name);
      }
      item.AddBytes(2, Sha1(file.data));
      item.AddVarint(3, file.time);
      item.AddVarint(4, listed_sizes.contains(name) ? listed_sizes.at(name) : file.data.size());
      body.AddMessage(2, item);
    }
    return body.bytes();
  }

  CmError Call(const std::string& method, const std::vector<std::uint8_t>& request, std::vector<std::uint8_t>* reply, int* eresult) {
    const PauseCounting pause;
    ++service_calls;
    methods.push_back(method);
    if (eresult) *eresult = 1;
    proto::Reader reader(request);
    proto::Field field;
    std::map<std::uint32_t, std::vector<proto::Field>> fields;
    while (reader.Next(&field)) fields[field.number].push_back(field);
    const auto text = [&](std::uint32_t number) { return fields[number].empty() ? std::string() : fields[number].front().AsString(); };
    const auto number = [&](std::uint32_t id) { return fields[id].empty() ? 0ULL : fields[id].front().value; };
    CHECK(number(1) == kApp || method == kClientCommitFileUpload);
    if (method == kGetAppFileChangelist) {
      *reply = Changelist();
    } else if (method == kClientFileDownload) {
      const auto found = files.find(text(2));
      if (found == files.end()) return CmError::kRejected;
      proto::Writer body;
      const auto wire = found->second.zipped ? StoredZip("f", found->second.data) : found->second.data;
      body.AddVarint(2, wire.size());
      body.AddVarint(3, found->second.data.size());
      body.AddBytes(4, Sha1(found->second.data));
      body.AddVarint(5, found->second.time);
      body.AddString(7, "cloud.test");
      body.AddString(8, "/dl/" + Encode(text(2)));
      body.AddVarint(9, 1);
      proto::Writer header;
      header.AddString(1, "x-test-signature");
      header.AddString(2, "ok");
      body.AddMessage(10, header);
      *reply = body.bytes();
    } else if (method == kBeginAppUploadBatch) {
      pending.clear();
      pending_deletes.clear();
      if (on_begin_batch) on_begin_batch();
      proto::Writer body;
      body.AddVarint(1, ++next_batch);
      body.AddVarint(4, change + 1);
      *reply = body.bytes();
    } else if (method == kClientBeginFileUpload) {
      CHECK(number(13) == next_batch);
      CHECK(number(2) == number(3));
      proto::Writer body;
      proto::Writer block;
      block.AddString(1, "cloud.test");
      block.AddString(2, "/up/" + Encode(text(6)));
      block.AddVarint(3, 1);
      block.AddVarint(4, 4);  // PUT
      block.AddVarint(6, 0);
      block.AddVarint(7, number(3));
      body.AddMessage(2, block);
      *reply = body.bytes();
    } else if (method == kClientCommitFileUpload) {
      proto::Writer body;
      body.AddVarint(1, number(1) != 0 && pending.contains(text(4)) ? 1 : 0);
      *reply = body.bytes();
    } else if (method == kClientDeleteFile) {
      pending_deletes.push_back(text(2));
      reply->clear();
    } else if (method == kCompleteAppUploadBatchBlocking) {
      if (number(3) == 1) {
        for (auto& [name, data] : pending) files[name] = {data, 2'000, false};
        for (const auto& name : pending_deletes) files.erase(name);
        ++change;
      }
      pending.clear();
      pending_deletes.clear();
      reply->clear();
    } else {
      return CmError::kProtocol;
    }
    return CmError::kNone;
  }

  // Runs the caller's side of a transfer, whose allocations count.
  template <typename Work>
  static void Counted(Work work) {
    g_count_allocations = counting;
    work();
    g_count_allocations = false;
  }
  static inline bool counting = false;

  // An upload's body, taken from its source as HttpClient does; nothing when the source fails.
  std::optional<std::vector<std::uint8_t>> Take(const HttpRequest& request) {
    if (!request.body_source) return request.body;
    CHECK(request.body.empty() && request.body_source_bytes >= 1 && request.body_source_bytes <= kMaxHttpCloudSaveBytes);
    CHECK(request.stall_timeout_ms >= 1 && request.stall_timeout_ms <= kMaxHttpStallTimeoutMs);
    std::vector<std::uint8_t> body(static_cast<std::size_t>(request.body_source_bytes));
    for (std::size_t at = 0; at < body.size();) {
      if (on_upload) on_upload(at);
      std::size_t got = 0;
      const auto room = std::min<std::size_t>(64 * 1024, body.size() - at);
      Counted([&] { got = request.body_source(body.data() + at, room); });
      if (got == 0) return std::nullopt;
      CHECK(got <= room);
      at += got;
    }
    if (after_upload) after_upload();
    return body;
  }

  // Hands a download over as HttpClient does: it refuses a request outside its limits, and a streamed 2xx body
  // reaches only the sink.
  static void Deliver(const HttpRequest& request, HttpResponse* response) {
    if (!request.body_sink) {
      CHECK(request.timeout_ms >= 1 && request.timeout_ms <= kMaxHttpTimeoutMs);
      CHECK(request.max_response_bytes >= 1 && request.max_response_bytes <= kMaxHttpResponseBytes);
      CHECK(response->body.size() <= request.max_response_bytes);
      return;
    }
    CHECK(request.stall_timeout_ms >= 1 && request.stall_timeout_ms <= kMaxHttpStallTimeoutMs);
    CHECK(request.timeout_ms <= kMaxHttpStreamTimeoutMs && !request.depot_manifest);
    CHECK(request.sink_status == 200);
    CHECK(request.max_response_bytes >= 1 && request.cloud_save && request.max_response_bytes <= kMaxHttpCloudSaveBytes);
    if (!response->ok() || response->status_code != 200) return;
    CHECK(response->body.size() <= request.max_response_bytes);
    constexpr std::size_t kBlock = 16 * 1024;
    for (std::size_t at = 0; at < response->body.size(); at += kBlock)
      Counted([&] { CHECK(request.body_sink(response->body.data() + at, std::min(kBlock, response->body.size() - at))); });
    response->body.clear();
  }

  HttpResponse Http(const HttpRequest& request) {
    counting = g_count_allocations;
    const PauseCounting pause;
    HttpResponse response;
    response.status_code = 200;
    const std::string base = "https://cloud.test";
    CHECK(request.url.rfind(base, 0) == 0);
    const auto path = Decode(request.url.substr(base.size()));
    if (path.rfind("/dl/", 0) == 0) {
      CHECK(request.method == HttpMethod::kGet);
      CHECK(request.headers.size() == 1 && request.headers[0].first == "x-test-signature");
      const auto& file = files.at(path.substr(4));
      auto data = file.data;
      if (corrupt_inside_zip && file.zipped && !data.empty()) data.front() ^= 0xff;
      response.body = file.zipped ? StoredZip("f", data) : data;
      // A zipped body loses its local header signature, so it no longer unzips.
      if (corrupt_downloads && !response.body.empty()) (file.zipped ? response.body.front() : response.body.back()) ^= 0xff;
      if (download_status != 200) {
        response.status_code = download_status;
        response.body.clear();
      }
      if (!download_blocked_address.empty()) {
        response.error = HttpError::kNameResolutionFailed;
        response.transport_code = 6;  // CURLE_COULDNT_RESOLVE_HOST
        response.address = download_blocked_address;
        response.status_code = 0;
        response.body.clear();
      }
      if (download_transport_code != 0) {
        response.error = HttpError::kProtocolError;
        response.transport_code = download_transport_code;
        response.status_code = 0;
        response.body.clear();
      }
      if (download_cut) response.body.resize(response.body.size() / 2);
      if (!slow_download.empty() && path.substr(4) == slow_download)
        std::this_thread::sleep_for(std::chrono::milliseconds(5'100));
      if (!short_download.empty() && path.substr(4) == short_download) response.body.resize(response.body.size() / 2);
      Deliver(request, &response);
      if (download_cut) {
        response.error = download_cut_error;
        response.status_code = 0;
      }
    } else if (path.rfind("/up/", 0) == 0) {
      CHECK(request.method == HttpMethod::kPut);
      if (upload_status != 200) response.status_code = upload_status;
      else if (auto body = Take(request)) pending[path.substr(4)] = std::move(*body);
      else response.error = HttpError::kSinkFailed;
    } else {
      response.status_code = 404;
    }
    return response;
  }

  CloudHooks Hooks() {
    CloudHooks hooks;
    hooks.session = [this](const StoredSession&, std::uint32_t, const std::atomic<bool>&,
                           const std::function<CmError(const CmClient::ServiceCall&, std::uint64_t)>& work) {
      const CmClient::ServiceCall call = [this](const std::string& method, const std::vector<std::uint8_t>& body,
                                                std::vector<std::uint8_t>* reply, int* eresult) {
        return Call(method, body, reply, eresult);
      };
      return work(call, steam_id);
    };
    hooks.app_info = [this](const StoredSession&, std::uint32_t app, const std::atomic<bool>&, CmError* error) -> std::optional<CloudSaveInfo> {
      *error = CmError::kNone;
      auto info = ParseAppInfo(app, app_info);
      CHECK(info.has_value());
      if (!declares_ufs) info->cloud = {};
      else if (drop_last_location) info->cloud.patterns.pop_back();
      return info->cloud;
    };
    hooks.http = [this](const HttpRequest& request, const std::atomic<bool>&) { return Http(request); };
    hooks.now = [] { return std::int64_t{1'800'000'000}; };
    return hooks;
  }
};

void MessagesRoundTrip() {
  // Requests carry the documented field numbers.
  {
    const auto request = EncodeChangelistRequest(kApp, 0);
    proto::Reader reader(request);
    proto::Field field;
    CHECK(reader.Next(&field) && field.number == 1 && field.value == kApp);
    CHECK(reader.Next(&field) && field.number == 2 && field.value == 0);
  }
  // A changelist resolves path prefixes only when an index is present and validates entries.
  proto::Writer body;
  body.AddVarint(1, 77);
  body.AddString(4, "%GameInstall%cfg");
  proto::Writer first;
  first.AddString(1, "config.cfg");
  first.AddBytes(2, Sha1(Bytes("a")));
  first.AddVarint(4, 1);
  first.AddVarint(7, 0);
  body.AddMessage(2, first);
  proto::Writer bare;
  bare.AddString(1, "remote.dat");
  bare.AddBytes(2, Sha1(Bytes("b")));
  bare.AddVarint(4, 1);
  bare.AddVarint(9, 1);
  body.AddMessage(2, bare);
  proto::Writer gone;
  gone.AddString(1, "old.dat");
  gone.AddVarint(5, 2);
  body.AddMessage(2, gone);
  auto list = DecodeChangelistResponse(body.bytes());
  CHECK(list && list->change_number == 77 && list->files.size() == 3);
  CHECK(list->files[0].name == "%GameInstall%cfg/config.cfg");
  CHECK(list->files[1].name == "remote.dat" && list->files[1].reupload_requested);
  CHECK(list->files[2].state == RemoteState::kDeleted);

  proto::Writer delta;
  delta.AddVarint(1, 1);
  delta.AddVarint(3, 1);
  CHECK(!DecodeChangelistResponse(delta.bytes()));  // deltas are refused
  proto::Writer missing;
  missing.AddVarint(1, 1);
  proto::Writer nosha;
  nosha.AddString(1, "x");
  nosha.AddVarint(4, 1);
  missing.AddMessage(2, nosha);
  CHECK(!DecodeChangelistResponse(missing.bytes()));  // a present file needs its SHA-1
  proto::Writer duplicate;
  duplicate.AddVarint(1, 1);
  duplicate.AddMessage(2, first);
  duplicate.AddMessage(2, first);
  duplicate.AddString(4, "p");
  CHECK(!DecodeChangelistResponse(duplicate.bytes()));
  proto::Writer bad_index;
  bad_index.AddVarint(1, 1);
  bad_index.AddMessage(2, first);  // index 0 with no prefixes
  CHECK(!DecodeChangelistResponse(bad_index.bytes()));

  proto::Writer begin;
  begin.AddVarint(1, 55);
  begin.AddVarint(4, 78);
  const auto batch = DecodeBeginBatchResponse(begin.bytes());
  CHECK(batch && batch->batch_id == 55 && batch->app_change_number == 78);
  proto::Writer commit;
  commit.AddVarint(1, 1);
  CHECK(DecodeCommitFileUploadResponse(commit.bytes()) == std::optional<bool>(true));
}

void ParsesUfsAndMaps() {
  const auto info = ParseAppInfo(kApp, kAppInfo);
  CHECK(info && info->cloud.declared && info->cloud.quota == 1'000'000 && info->cloud.max_num_files == 100);
  // The Mac-only location is dropped; the Linux one is overridden to Saved Games for Windows.
  CHECK(info->cloud.patterns.size() == 4);
  const auto& linux_override = info->cloud.patterns[3];
  CHECK(linux_override.root == SavePathRoot::kWinSavedGames && linux_override.path == "Cloud Game/.cloudgame");
  CHECK(linux_override.upload_root == SavePathRoot::kLinuxHome && linux_override.upload_path == ".cloudgame");
  CHECK(info->cloud.patterns[1].upload_path == "cfg/");

  CHECK(GlobMatch("*.sav", "SLOT1.SAV") && GlobMatch("save?.dat", "save7.dat") && !GlobMatch("*.sav", "slot.sav.bak"));
  CHECK(GlobMatch("*", "") && GlobMatch("a*b*c", "aXXbYYc") && !GlobMatch("a*b", "ac"));

  // Without an account the {64BitSteamID} location cannot be mapped; the Linux-rooted upload too.
  const auto unsigned_mapping = BuildSaveMapping(info->cloud, kApp, 0);
  CHECK(!unsigned_mapping.usable());

  auto windows_only = info->cloud;
  windows_only.patterns.pop_back();  // drop the Linux-rooted one
  const auto mapping = BuildSaveMapping(windows_only, kApp, kSteamId);
  CHECK(mapping.usable());
  const SavePaths paths(mapping);
  auto local = paths.LocalFor("%WinMyDocuments%My Games/Cloud Game/slot1.sav");
  CHECK(local && local->root == SaveRoot::kPrefix && local->path == "drive_c/users/prospero/Documents/My Games/Cloud Game/slot1.sav");
  CHECK(paths.LocalFor("%WinMyDocuments%/my games/cloud game/SLOT1.SAV")->key() == local->key());  // case and separator
  CHECK(paths.LocalFor("%SteamCloudDocuments%My Games/Cloud Game/slot1.sav")->key() == local->key());  // alias
  CHECK(!paths.LocalFor("%WinMyDocuments%My Games/Cloud Game/notes.txt"));  // pattern
  CHECK(!paths.LocalFor("%WinMyDocuments%My Games/Cloud Game/sub/slot1.sav"));  // not recursive
  local = paths.LocalFor("%GameInstall%cfg/config.cfg");
  CHECK(local && local->root == SaveRoot::kGame && local->path == "cfg/config.cfg");
  local = paths.LocalFor("%WinAppDataRoaming%Cloud Game/" + std::to_string(kSteamId) + "/deep/state.bin");
  CHECK(local && local->path == "drive_c/users/prospero/AppData/Roaming/Cloud Game/" + std::to_string(kSteamId) + "/deep/state.bin");
  local = paths.LocalFor("remote.dat");
  CHECK(local && local->path == "drive_c/Program Files (x86)/Steam/userdata/0/4242/remote/remote.dat");
  CHECK(!paths.LocalFor("%Unknown%thing.sav"));  // bare-name fallback never takes a %Root% name
  std::string error;
  CHECK(!paths.LocalFor("%WinMyDocuments%../escape.sav", &error) && !error.empty());

  // Local slots map back to the names Steam uses.
  CHECK(paths.RemoteFor({SaveRoot::kPrefix, "drive_c/users/prospero/Documents/My Games/Cloud Game/slot2.sav"}) ==
        std::optional<std::string>("%WinMyDocuments%My Games/Cloud Game/slot2.sav"));
  CHECK(paths.RemoteFor({SaveRoot::kGame, "cfg/config.cfg"}) == std::optional<std::string>("%GameInstall%cfg/config.cfg"));
  CHECK(!paths.RemoteFor({SaveRoot::kGame, "cfg/other.cfg"}));
}

void SyncEndToEnd() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const auto docs = base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};

  FakeCloud cloud;
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot1.sav"] = {Bytes("cloud slot one"), 1'000, false};
  cloud.files["%GameInstall%cfg/config.cfg"] = {Bytes("volume=5"), 1'100, true};  // arrives zipped
  cloud.files["remote.dat"] = {Bytes("api storage"), 1'200, false};
  CloudSync sync(cloud.Hooks());

  // First sync: everything comes down; downloads need no account confirmation.
  auto plan = sync.Check(session, location, cancel);
  if (plan.status != PlanStatus::kReady)
    std::fprintf(stderr, "status=%d message=%s downloads=%zu uploads=%zu\n", static_cast<int>(plan.status), plan.message.c_str(),
                 plan.downloads, plan.uploads);
  CHECK(plan.status == PlanStatus::kReady && plan.downloads == 3 && plan.uploads == 0 && plan.requires_account_confirmation);
  auto outcome = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  if (!outcome.ok) std::fprintf(stderr, "apply: %s downloaded=%zu\n", outcome.message.c_str(), outcome.downloaded);
  CHECK(outcome.ok && outcome.downloaded == 3);
  CHECK(ReadText(docs / "slot1.sav") == "cloud slot one");
  CHECK(ReadText(base / "game/cfg/config.cfg") == "volume=5");
  CHECK(ReadText(base / "prefix/drive_c/Program Files (x86)/Steam/userdata/0/4242/remote/remote.dat") == "api storage");
  CHECK(std::filesystem::exists(base / "state/cloud-baseline.txt"));

  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kUpToDate && plan.message == "Saves are up to date");

  // The first upload from this console that would replace Cloud saves asks (#69: a game that missed
  // the downloaded saves writes fresh ones); every upload of that sync is part of the one choice.
  WriteText(docs / "slot1.sav", "local progress");
  WriteText(docs / "slot2.sav", "new slot");
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kConflict && plan.first_overwrite && plan.conflicts == 2 && plan.uploads == 0 &&
        !plan.requires_account_confirmation);
  CHECK(!sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("cloud slot one"));
  outcome = sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel);
  CHECK(outcome.ok && outcome.uploaded == 2);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("local progress"));
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot2.sav").data == Bytes("new slot"));
  CHECK(cloud.change == 11);
  // The Cloud copy it replaced is kept with the backups; the new slot had none.
  CHECK(ReadText(base / "state/backup/1800000000/cloud/prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot1.sav") ==
        "cloud slot one");
  CHECK(!std::filesystem::exists(base / "state/backup/1800000000/cloud/prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot2.sav"));
  // The Saves page shows both sides as they are after the upload.
  CHECK(outcome.local_files == outcome.remote_files && outcome.remote_files == 4);
  CHECK(sync.Check(session, location, cancel).status == PlanStatus::kUpToDate);

  // From then on a local change uploads without asking.
  WriteText(docs / "slot1.sav", "more progress");
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kReady && plan.uploads == 1 && !plan.first_overwrite);
  outcome = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(outcome.ok && outcome.uploaded == 1);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("more progress"));

  // Both sides change: a conflict the player settles; local copies are backed up first.
  WriteText(docs / "slot1.sav", "local again");
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot1.sav"] = {Bytes("other device"), 3'000, false};
  ++cloud.change;
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kConflict && plan.conflicts == 1);
  CHECK(plan.local_files >= 1 && plan.remote_files >= 1 && plan.remote_latest == 3'000);
  CHECK(!sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);
  outcome = sync.Apply(session, location, plan, Resolution::kUseCloud, false, cancel);
  CHECK(outcome.ok && outcome.downloaded == 1);
  CHECK(ReadText(docs / "slot1.sav") == "other device");
  CHECK(ReadText(base / "state/backup/1800000000/prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot1.sav") ==
        "local again");

  // Cloud changed between check and apply: nothing is written.
  WriteText(docs / "slot2.sav", "edited");
  plan = sync.Check(session, location, cancel);
  ++cloud.change;
  outcome = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(!outcome.ok && outcome.message.find("changed") != std::string::npos);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot2.sav").data == Bytes("new slot"));

  // A different Steam account does not trust this baseline: differing files become choices.
  cloud.steam_id = kSteamId + 1;
  const StoredSession other{kSteamId + 1, "other", "refresh", "access", {}};
  plan = sync.Check(other, location, cancel);
  CHECK(plan.requires_account_confirmation && plan.status == PlanStatus::kConflict);
  cloud.steam_id = kSteamId;

  // Saves made here before any sync: uploading them waits for the player to confirm the account.
  {
    GameSaveLocation fresh{kApp, (base / "fresh-game").string(), (base / "fresh-prefix").string(), (base / "fresh-state").string()};
    FakeCloud empty;
    CloudSync first(empty.Hooks());
    WriteText(base / "fresh-prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/mine.sav", "offline progress");
    auto fresh_plan = first.Check(session, fresh, cancel);
    CHECK(fresh_plan.status == PlanStatus::kNeedsAccount && fresh_plan.uploads == 1);
    auto result = first.Apply(session, fresh, fresh_plan, Resolution::kAutomatic, false, cancel);
    CHECK(!result.ok && empty.files.empty());
    result = first.Apply(session, fresh, fresh_plan, Resolution::kAutomatic, true, cancel);
    CHECK(result.ok && result.uploaded == 1 && empty.files.contains("%WinMyDocuments%My Games/Cloud Game/mine.sav"));
    // Once a baseline exists for this account, later uploads need no confirmation.
    WriteText(base / "fresh-prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/mine.sav", "more progress");
    fresh_plan = first.Check(session, fresh, cancel);
    CHECK(fresh_plan.status == PlanStatus::kReady && !fresh_plan.requires_account_confirmation);
  }

  // A damaged download is refused and the local file is left alone.
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot3.sav"] = {Bytes("third"), 4'000, false};
  ++cloud.change;
  plan = sync.Check(session, location, cancel);
  cloud.corrupt_downloads = true;
  outcome = sync.Apply(session, location, plan, Resolution::kUseCloud, true, cancel);
  CHECK(!outcome.ok && outcome.message.find("damaged") != std::string::npos);
  CHECK(outcome.detail.find("file=%WinMyDocuments%My Games/Cloud Game/slot3.sav") != std::string::npos &&
        outcome.detail.find("sha1_match=0") != std::string::npos);
  CHECK(outcome.detail.find(" sha1=") != std::string::npos && outcome.detail.find(" listed_sha1=") != std::string::npos);
  CHECK(!std::filesystem::exists(docs / "slot3.sav"));
  // The bytes as they arrived are kept, to compare with the save they should have been: one copy per file, outside
  // the backups, so repeated failed downloads never push real backups out.
  CHECK(outcome.detail.find("(copy kept in cloud-damaged)") != std::string::npos);
  CHECK(std::filesystem::file_size(base / "state/cloud-damaged/prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot3.sav") == 5);
  CHECK(!std::filesystem::exists(base / "state/backup/1800000000/cloud-damaged") &&
        !std::filesystem::exists(base / "state/backup/1800000000-sync/cloud-damaged"));
  cloud.corrupt_downloads = false;

  // A download the server refuses: the player reads a short message, the log gets the file and the HTTP status.
  plan = sync.Check(session, location, cancel);
  cloud.download_status = 403;
  outcome = sync.Apply(session, location, plan, Resolution::kUseCloud, true, cancel);
  CHECK(!outcome.ok && outcome.message == "A Cloud save could not be downloaded. Try again.");
  CHECK(outcome.detail.find("file=%WinMyDocuments%My Games/Cloud Game/slot3.sav http error=") != std::string::npos &&
        outcome.detail.find(" status=403 ") != std::string::npos && outcome.detail.find("x-test-signature") == std::string::npos);
  cloud.download_status = 200;

  // A download that fails in transport: the log names curl's code, which several failures share one error for.
  plan = sync.Check(session, location, cancel);
  cloud.download_transport_code = 35;
  outcome = sync.Apply(session, location, plan, Resolution::kUseCloud, true, cancel);
  CHECK(!outcome.ok && outcome.message == "A Cloud save could not be downloaded. Try again.");
  CHECK(outcome.detail.find(" http error=protocol_error curl=35 status=0 ") != std::string::npos);
  cloud.download_transport_code = 0;

  // A DNS server that blocks the storage host: the player is pointed at the PS5's DNS settings, and the
  // log names the address it answered.
  plan = sync.Check(session, location, cancel);
  cloud.download_blocked_address = "0.0.0.0";
  outcome = sync.Apply(session, location, plan, Resolution::kUseCloud, true, cancel);
  CHECK(!outcome.ok && outcome.message == "The PS5 couldn't reach Steam Cloud's storage. Check its DNS settings, then try again.");
  CHECK(outcome.detail.find(" http error=name_resolution_failed curl=6 addr=0.0.0.0 status=0 ") != std::string::npos);
  cloud.download_blocked_address.clear();

  // A game without Steam Cloud says so.
  cloud.declares_ufs = false;
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kUnsupported && plan.message == "This game does not use Steam Cloud.");

  std::filesystem::remove_all(base);
}

// #1103: a conflict says why each file needs a choice (changed on both sides, deleted here, deleted in Steam Cloud),
// and what each choice does. The counts the player reads must be what Apply then does, for either choice, including
// the transfers that need no choice.
void ConflictReasonsMatchWhatApplyDoes() {
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  for (const auto resolution : {Resolution::kUseCloud, Resolution::kUseLocal}) {
    const auto base = std::filesystem::temp_directory_path() /
                      ("playden-cloud-reasons-" + std::to_string(::getpid()) + (resolution == Resolution::kUseCloud ? "-cloud" : "-local"));
    std::filesystem::remove_all(base);
    GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
    std::filesystem::create_directories(location.game_root);
    const auto docs = base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
    const auto name = [](int slot) { return "%WinMyDocuments%My Games/Cloud Game/slot" + std::to_string(slot) + ".sav"; };
    FakeCloud cloud;
    for (int slot = 1; slot <= 4; ++slot)
      cloud.files[name(slot)] = {Bytes("cloud " + std::to_string(slot)), 1'000, false};
    CloudSync sync(cloud.Hooks());
    auto plan = sync.Check(session, location, cancel);
    CHECK(sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);
    // One upload, so a later one is no first overwrite.
    WriteText(docs / "slot4.sav", "local 4");
    plan = sync.Check(session, location, cancel);
    CHECK(sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel).ok);
    CHECK(sync.Check(session, location, cancel).status == PlanStatus::kUpToDate);

    WriteText(docs / "slot1.sav", "local 1");  // changed on both sides
    cloud.files[name(1)] = {Bytes("other device 1"), 2'000, false};
    std::filesystem::remove(docs / "slot2.sav");  // deleted here
    cloud.files.erase(name(3));                  // deleted in Steam Cloud
    cloud.files[name(5)] = {Bytes("cloud 5"), 2'000, false};  // new in Steam Cloud: comes down either way
    ++cloud.change;
    plan = sync.Check(session, location, cancel);
    CHECK(plan.status == PlanStatus::kConflict && plan.conflicts == 3 && !plan.first_overwrite);
    CHECK(plan.changed_both == 1 && plan.deleted_here == 1 && plan.deleted_in_cloud == 1);
    CHECK((plan.use_cloud == ChoiceOutcome{3, 0, 1, 0}));  // slots 1, 2, 5 down; slot 3 deleted here
    CHECK((plan.use_local == ChoiceOutcome{1, 2, 0, 1}));  // slot 5 down; slots 1, 3 up; slot 2 deleted from Cloud
    const auto& expected = resolution == Resolution::kUseCloud ? plan.use_cloud : plan.use_local;
    const auto outcome = sync.Apply(session, location, plan, resolution, false, cancel);
    CHECK(outcome.ok);
    CHECK(outcome.downloaded == expected.downloads && outcome.uploaded == expected.uploads &&
          outcome.removed_local == expected.local_deletes && outcome.removed_remote == expected.remote_deletes);
    CHECK(sync.Check(session, location, cancel).status == PlanStatus::kUpToDate);
    if (resolution == Resolution::kUseCloud) {
      CHECK(ReadText(docs / "slot2.sav") == "cloud 2" && !std::filesystem::exists(docs / "slot3.sav"));
    } else {
      CHECK(!cloud.files.contains(name(2)) && cloud.files.at(name(3)).data == Bytes("cloud 3"));
    }
    // A slot made on two devices after a sync has no last-sync entry of its own, but this is no first sync: it
    // changed on both sides.
    WriteText(docs / "slot6.sav", "here 6");
    cloud.files[name(6)] = {Bytes("there 6"), 3'000, false};
    ++cloud.change;
    plan = sync.Check(session, location, cancel);
    CHECK(plan.status == PlanStatus::kConflict && plan.conflicts == 1 && plan.changed_both == 1 && !plan.requires_account_confirmation);

    // A first sync has no last sync to compare with: no reason, but the choices still count.
    {
      GameSaveLocation fresh{kApp, (base / "fresh-game").string(), (base / "fresh-prefix").string(), (base / "fresh-state").string()};
      WriteText(base / "fresh-prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot1.sav", "offline");
      const auto first = sync.Check(session, fresh, cancel);
      CHECK(first.status == PlanStatus::kConflict && first.requires_account_confirmation);
      CHECK(first.changed_both == 0 && first.deleted_here == 0 && first.deleted_in_cloud == 0);
      CHECK(first.use_cloud.downloads >= 1 && first.use_local.uploads == 1);
    }
    std::filesystem::remove_all(base);
  }
}

// #50: a Cloud copy Steam serves damaged (not the size and SHA-1 it lists) must not block the upload that replaces
// it. Before, the backup of the Cloud copy failed and every later upload of the game stopped there.
void DamagedCloudCopyDoesNotBlockUploads() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-damaged-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const auto docs = base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};

  FakeCloud cloud;
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot1.sav"] = {Bytes("cloud slot one"), 1'000, false};
  cloud.files["%GameInstall%cfg/config.cfg"] = {Bytes("volume=5"), 1'100, true};  // arrives zipped
  CloudSync sync(cloud.Hooks());
  auto plan = sync.Check(session, location, cancel);
  CHECK(sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);

  // Both Cloud copies now arrive damaged: one fails its SHA-1, the zipped one fails to unzip.
  WriteText(docs / "slot1.sav", "local progress");
  WriteText(base / "game/cfg/config.cfg", "volume=7");
  cloud.corrupt_downloads = true;
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kConflict && plan.first_overwrite && plan.conflicts == 2);
  const auto outcome = sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel);
  if (!outcome.ok) std::fprintf(stderr, "apply: %s (%s)\n", outcome.message.c_str(), outcome.detail.c_str());
  CHECK(outcome.ok && outcome.uploaded == 2);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("local progress"));
  CHECK(cloud.files.at("%GameInstall%cfg/config.cfg").data == Bytes("volume=7"));
  // The log says which copies were replaced and why; the bytes as they arrived are kept with the backups.
  CHECK(outcome.detail.rfind("replaced damaged Cloud copy file=", 0) == 0 &&
        outcome.detail.find("(copy kept in backup/1800000000/cloud-damaged)") != std::string::npos);
  CHECK(outcome.detail.find("file=%WinMyDocuments%My Games/Cloud Game/slot1.sav content size=14 listed_size=14 sha1_match=0") !=
        std::string::npos);
  CHECK(outcome.detail.find("file=%GameInstall%cfg/config.cfg unzip failed") != std::string::npos);
  const auto kept = base / "state/backup/1800000000/cloud-damaged";
  auto damaged = Bytes("cloud slot one");
  damaged.back() ^= 0xff;
  CHECK(ReadText(kept / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot1.sav") ==
        std::string(damaged.begin(), damaged.end()));
  CHECK(std::filesystem::exists(kept / "game/cfg/config.cfg"));
  CHECK(!std::filesystem::exists(base / "state/backup/1800000000/cloud/prefix"));
  cloud.corrupt_downloads = false;
  CHECK(sync.Check(session, location, cancel).status == PlanStatus::kUpToDate);

  // A Cloud copy that could not be fetched at all still stops the upload: that one may be fine, so try again.
  WriteText(docs / "slot1.sav", "even more");
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kReady && plan.uploads == 1);
  cloud.download_status = 403;
  CHECK(!sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("local progress"));
  cloud.download_status = 200;

  // A damaged copy that cannot be kept is not replaced: without the copy the player could not get it back.
  const auto routine = base / "state/backup/1800000000-sync/cloud-damaged";  // no choice this time
  std::filesystem::remove_all(routine);
  WriteText(routine, "in the way");
  cloud.corrupt_downloads = true;
  auto failed = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(!failed.ok && failed.message == "Playden could not keep a copy of the Cloud saves it would replace.");
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("local progress"));
  std::filesystem::remove(routine);

  // The upload fails after the damaged copy was kept: the log still names it, as found, not replaced.
  cloud.upload_status = 503;
  failed = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(!failed.ok && failed.message == "A Cloud save could not be uploaded. Try again.");
  CHECK(failed.detail.find("; found damaged Cloud copy file=%WinMyDocuments%My Games/Cloud Game/slot1.sav content ") !=
            std::string::npos &&
        failed.detail.find("(copy kept in backup/1800000000-sync/cloud-damaged)") != std::string::npos &&
        failed.detail.find("replaced") == std::string::npos);
  CHECK(cloud.files.at("%WinMyDocuments%My Games/Cloud Game/slot1.sav").data == Bytes("local progress"));
  cloud.upload_status = 200;
  cloud.corrupt_downloads = false;
  CHECK(sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);

  // A valid zip of the wrong bytes: the zip is kept as it arrived. Removing the save here removes the
  // damaged Cloud copy too, and the log says removed.
  std::filesystem::remove_all(kept);
  std::filesystem::remove(base / "game/cfg/config.cfg");
  cloud.files["%GameInstall%cfg/config.cfg"].zipped = true;
  cloud.corrupt_inside_zip = true;
  plan = sync.Check(session, location, cancel);
  const auto removed = sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel);
  if (!removed.ok) std::fprintf(stderr, "apply: %s (%s)\n", removed.message.c_str(), removed.detail.c_str());
  CHECK(removed.ok && removed.removed_remote == 1 && !cloud.files.contains("%GameInstall%cfg/config.cfg"));
  CHECK(removed.detail.rfind("removed damaged Cloud copy file=%GameInstall%cfg/config.cfg content ", 0) == 0);
  const auto zip = ReadText(kept / "game/cfg/config.cfg");
  CHECK(zip.rfind("PK", 0) == 0);
  cloud.corrupt_inside_zip = false;
  std::filesystem::remove_all(base);
}

struct SaveFixture {
  std::filesystem::path base;
  GameSaveLocation location;
  std::filesystem::path docs;
  StoredSession session{kSteamId, "account", "refresh", "access", {}};
  std::atomic<bool> cancel{false};
  static constexpr const char* kFolder = "%WinMyDocuments%My Games/Cloud Game/";

  explicit SaveFixture(const char* name)
      : base(std::filesystem::temp_directory_path() / ("playden-cloud-" + std::string(name) + "-" + std::to_string(::getpid()))),
        location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()},
        docs(base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game") {
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(location.game_root);
  }
  ~SaveFixture() { std::filesystem::remove_all(base); }
  std::filesystem::path Backup(const char* kind) const {
    return base / "state/backup/1800000000" / kind / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
  }
  bool NoPartials() const {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(base))
      if (entry.path().string().find(".playden-partial") != std::string::npos) return false;
    return true;
  }
};

std::vector<std::uint8_t> Large(std::size_t size, std::uint64_t seed) {
  std::vector<std::uint8_t> data(size);
  for (std::size_t at = 0; at < size; at += 8) {
    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    const auto value = seed ^ (seed >> 29);
    std::memcpy(data.data() + at, &value, std::min<std::size_t>(8, size - at));
  }
  return data;
}

bool Same(const std::filesystem::path& path, const std::vector<std::uint8_t>& data) {
  const auto text = ReadText(path);
  return text.size() == data.size() && std::memcmp(text.data(), data.data(), data.size()) == 0;
}

// #1541: large Cloud saves download and upload, in blocks: no part of a sync holds a save in memory whole, because the
// console's heap can be as small as 128 MiB.
void LargeCloudSavesSync() {
  SaveFixture test("large");
  const std::string folder = SaveFixture::kFolder;
  const auto plain = Large(70 * 1024 * 1024, 1);
  const auto zipped = Large(20 * 1024 * 1024 + 3, 2);
  FakeCloud cloud;
  cloud.files[folder + "plain.sav"] = {plain, 1'000, false};
  cloud.files[folder + "zipped.sav"] = {zipped, 1'100, true};
  int kept = 0;
  auto hooks = cloud.Hooks();
  hooks.keep_session = [&](std::uint32_t deadline_ms) {
    CHECK(deadline_ms > 0);
    ++kept;
  };
  CloudSync sync(hooks);
  const auto check = [&] { return sync.Check(test.session, test.location, test.cancel); };
  const auto apply = [&](const CloudPlan& plan, Resolution resolution = Resolution::kAutomatic) {
    std::uint64_t last = 0;
    g_largest_allocation = 0;
    g_count_allocations = true;
    auto outcome = sync.Apply(test.session, test.location, plan, resolution, true, test.cancel,
                              [&](std::uint64_t done, std::uint64_t total) {
                                CHECK(done >= last && done <= total);
                                last = done;
                              });
    g_count_allocations = false;
    if (g_largest_allocation > 1024 * 1024) std::fprintf(stderr, "allocated %zu bytes at once\n", g_largest_allocation.load());
    CHECK(g_largest_allocation <= 1024 * 1024);
    CHECK(test.NoPartials());
    return outcome;
  };
  auto plan = check();
  CHECK(plan.status == PlanStatus::kReady && plan.downloads == 2);
  // A transfer that takes longer than the keep-alive interval keeps the Steam session open.
  cloud.slow_download = folder + "plain.sav";
  auto outcome = apply(plan);
  if (!outcome.ok) std::fprintf(stderr, "apply: %s (%s)\n", outcome.message.c_str(), outcome.detail.c_str());
  CHECK(outcome.ok && outcome.downloaded == 2 && kept >= 1);
  cloud.slow_download.clear();
  CHECK(Same(test.docs / "plain.sav", plain) && Same(test.docs / "zipped.sav", zipped));

  // An upload of a large save replaces a large Cloud copy, which is backed up first.
  const auto progress = Large(66 * 1024 * 1024, 3);
  { std::ofstream(test.docs / "plain.sav", std::ios::binary).write(reinterpret_cast<const char*>(progress.data()), static_cast<std::streamsize>(progress.size())); }
  outcome = apply(check(), Resolution::kUseLocal);
  if (!outcome.ok) std::fprintf(stderr, "apply: %s (%s)\n", outcome.message.c_str(), outcome.detail.c_str());
  CHECK(outcome.ok && outcome.uploaded == 1);
  CHECK(cloud.files.at(folder + "plain.sav").data == progress && Same(test.Backup("cloud") / "plain.sav", plain));

  // A download that stops part way (dropped, or canceled) replaces nothing here, and leaves no partial or damaged copy.
  cloud.files[folder + "zipped.sav"] = {Bytes("newer"), 2'000, false};
  ++cloud.change;
  cloud.download_cut = true;
  for (const auto error : {HttpError::kProtocolError, HttpError::kCanceled}) {
    cloud.download_cut_error = error;
    plan = check();
    CHECK(plan.status == PlanStatus::kReady && plan.downloads == 1);
    outcome = apply(plan);
    CHECK(!outcome.ok && outcome.canceled == (error == HttpError::kCanceled));
    CHECK(Same(test.docs / "zipped.sav", zipped) && !std::filesystem::exists(test.base / "state/cloud-damaged"));
  }
  cloud.download_cut = false;
  // Neither does one whose local copy can't be backed up.
  const auto blocked = test.base / "state/backup/1800000000-sync/prefix";
  std::filesystem::remove_all(blocked);
  WriteText(blocked, "in the way");
  outcome = apply(check());
  CHECK(!outcome.ok && Same(test.docs / "zipped.sav", zipped));
  std::filesystem::remove(blocked);
  CHECK(apply(check()).ok && ReadText(test.docs / "zipped.sav") == "newer");

  // An upload does not go on without a whole copy of what it replaces.
  WriteText(test.docs / "plain.sav", "more progress");
  plan = check();
  CHECK(plan.status == PlanStatus::kReady && plan.uploads == 1);
  cloud.download_cut = true;
  cloud.download_cut_error = HttpError::kProtocolError;
  CHECK(!apply(plan).ok && cloud.files.at(folder + "plain.sav").data == progress);
  cloud.download_cut = false;
  // A save that changes once the batch is open, to the same size or a smaller one, is not uploaded.
  for (const char* text : {"changed again", "short"}) {
    WriteText(test.docs / "plain.sav", "more progress");
    plan = check();
    cloud.on_begin_batch = [&] { WriteText(test.docs / "plain.sav", text); };
    outcome = apply(plan);
    CHECK(!outcome.ok && outcome.message == "A local save changed since the check. Check again.");
    CHECK(cloud.files.at(folder + "plain.sav").data == progress);
  }
}

// #1541: a save Playden can't sync is left alone on both sides, and the others still sync. Taken for missing, the
// Cloud's copy would replace the one here.
void SavesLeftOutStayAsTheyAre() {
  SaveFixture test("left-out");
  const std::string folder = SaveFixture::kFolder;
  FakeCloud cloud;
  cloud.files[folder + "huge-here.sav"] = {Bytes("small"), 1'000, false};
  cloud.files[folder + "huge-cloud.sav"] = {Bytes("listed as huge"), 1'000, false};
  cloud.files[folder + "locked.sav"] = {Bytes("older"), 1'000, false};
  cloud.files[folder + "fine.sav"] = {Bytes("fine"), 1'000, false};
  cloud.listed_sizes[folder + "huge-cloud.sav"] = kMaxRemoteFileBytes + 1;
  WriteText(test.docs / "huge-here.sav", "");
  std::filesystem::resize_file(test.docs / "huge-here.sav", kMaxRemoteFileBytes + 1);  // sparse
  WriteText(test.docs / "locked.sav", "newer");
  std::filesystem::permissions(test.docs / "locked.sav", std::filesystem::perms::none);
  const bool locked = ::geteuid() != 0;  // root reads it anyway
  CloudSync sync(cloud.Hooks());
  for (const auto resolution : {Resolution::kUseCloud, Resolution::kUseLocal}) {
    const auto plan = sync.Check(test.session, test.location, test.cancel);
    if (locked)
      CHECK(plan.left_out == "2 saves are too large to sync · 1 save here can't be read" &&
            plan.message.find(plan.left_out) != std::string::npos);
    const auto outcome = sync.Apply(test.session, test.location, plan, resolution, true, test.cancel);
    if (!outcome.ok) std::fprintf(stderr, "apply: %s (%s)\n", outcome.message.c_str(), outcome.detail.c_str());
    CHECK(outcome.ok && outcome.message.find(plan.left_out) != std::string::npos);
    CHECK(ReadText(test.docs / "fine.sav") == "fine" && !std::filesystem::exists(test.docs / "huge-cloud.sav"));
    CHECK(std::filesystem::file_size(test.docs / "huge-here.sav") == kMaxRemoteFileBytes + 1);
    CHECK(cloud.files.size() == 4 && cloud.files.at(folder + "huge-here.sav").data == Bytes("small"));
    if (!locked) break;
  }
  std::filesystem::permissions(test.docs / "locked.sav", std::filesystem::perms::owner_all);
  if (locked) CHECK(ReadText(test.docs / "locked.sav") == "newer");
}

// What the check saw must still hold when a transfer replaces or removes a save, and a part of a save is never taken for
// the whole of it.
void ChangedSavesAreNotReplaced() {
  SaveFixture test("changed");
  const std::string folder = SaveFixture::kFolder;
  constexpr const char* kChanged = "A local save changed since the check. Check again.";
  FakeCloud cloud;
  cloud.files[folder + "one.sav"] = {Bytes("cloud one"), 1'000, false};
  cloud.files[folder + "two.sav"] = {Bytes("cloud two"), 1'000, true};
  CloudSync sync(cloud.Hooks());
  const auto check = [&] { return sync.Check(test.session, test.location, test.cancel); };
  const auto apply = [&](const CloudPlan& plan, Resolution resolution) {
    return sync.Apply(test.session, test.location, plan, resolution, true, test.cancel);
  };
  // A save that appears, or changes, before the download that would replace it.
  auto plan = check();
  CHECK(plan.downloads == 2);
  WriteText(test.docs / "one.sav", "just played");
  auto outcome = apply(plan, Resolution::kAutomatic);
  CHECK(!outcome.ok && outcome.message == kChanged && ReadText(test.docs / "one.sav") == "just played");
  plan = check();
  WriteText(test.docs / "one.sav", "played more");
  outcome = apply(plan, Resolution::kUseCloud);
  CHECK(!outcome.ok && outcome.message == kChanged && ReadText(test.docs / "one.sav") == "played more");
  std::filesystem::remove(test.docs / "one.sav");
  CHECK(apply(check(), Resolution::kUseCloud).ok && ReadText(test.docs / "two.sav") == "cloud two");

  // Deleted in the Cloud, changed here before the delete reaches this device; and one that can't be deleted.
  auto one = cloud.files.at(folder + "one.sav");
  cloud.files.erase(folder + "one.sav");
  ++cloud.change;
  plan = check();
  WriteText(test.docs / "one.sav", "played more");
  outcome = apply(plan, Resolution::kUseCloud);
  CHECK(!outcome.ok && outcome.message == kChanged && ReadText(test.docs / "one.sav") == "played more");
  WriteText(test.docs / "one.sav", "cloud one");
  if (::geteuid() != 0) {
    std::filesystem::permissions(test.docs, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    outcome = apply(check(), Resolution::kUseCloud);
    std::filesystem::permissions(test.docs, std::filesystem::perms::owner_all);
    CHECK(!outcome.ok && outcome.removed_local == 0 && ReadText(test.docs / "one.sav") == "cloud one");
  }
  cloud.files[folder + "one.sav"] = one;
  ++cloud.change;
  CHECK(apply(check(), Resolution::kUseLocal).ok);

  // Deleted here, and back before the delete reaches the Cloud.
  std::filesystem::remove(test.docs / "one.sav");
  plan = check();
  WriteText(test.docs / "one.sav", "restored");
  outcome = apply(plan, Resolution::kUseLocal);
  CHECK(!outcome.ok && outcome.message == kChanged && cloud.files.contains(folder + "one.sav"));

  // The copy an upload replaces arrives cut, plain or zipped, as if it were whole: nothing is replaced.
  for (const char* name : {"one.sav", "two.sav"}) {
    WriteText(test.docs / name, "new progress");
    cloud.short_download = folder + name;
    const auto before = cloud.files.at(folder + name).data;
    outcome = apply(check(), Resolution::kUseLocal);
    CHECK(!outcome.ok && outcome.detail.find("short body=") != std::string::npos);
    CHECK(cloud.files.at(folder + name).data == before && !std::filesystem::exists(test.Backup("cloud-damaged")) &&
          !std::filesystem::exists(test.base / "state/backup/1800000000-sync/cloud-damaged"));
    cloud.short_download.clear();
  }

  // Written to while it is sent, and put back before the end: the bytes Steam got are not the save.
  const auto save = Large(300 * 1024, 9);
  const auto write = [&](std::uint8_t last) {
    std::fstream file(test.docs / "one.sav", std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(save.size() - 1));
    file.put(static_cast<char>(last));
  };
  { std::ofstream(test.docs / "one.sav", std::ios::binary).write(reinterpret_cast<const char*>(save.data()), static_cast<std::streamsize>(save.size())); }
  const auto before = cloud.files.at(folder + "one.sav").data;
  plan = check();
  cloud.on_upload = [&](std::size_t at) {
    if (at == 0) write(static_cast<std::uint8_t>(save.back() ^ 1));
  };
  cloud.after_upload = [&] { write(save.back()); };
  outcome = apply(plan, Resolution::kUseLocal);
  CHECK(!outcome.ok && outcome.message == kChanged && cloud.files.at(folder + "one.sav").data == before);
  cloud.on_upload = nullptr;
  cloud.after_upload = nullptr;
  CHECK(apply(check(), Resolution::kUseLocal).ok && cloud.files.at(folder + "one.sav").data == save);
}

// Two rules for one folder: a file's Cloud name can't be told from here, but the Cloud's list gives it. The file here is
// seen, not taken for missing.
void AmbiguousNamesStillSeeTheLocalSave() {
  SaveFixture test("ambiguous");
  std::string text = kAppInfo;
  const std::string mark = "\"4\" { \"root\" \"LinuxHome\"";
  CHECK(text.find(mark) != std::string::npos);
  text.insert(text.find(mark), "\"5\" { \"root\" \"WinSavedGames\" \"path\" \"Shared/x\" \"pattern\" \"*.sav\" }\n"
                               "\"6\" { \"root\" \"WinAppDataLocalLow\" \"path\" \"x\" \"pattern\" \"*.sav\" }\n");
  const std::string overrides = "\"rootoverrides\"\n\t\t{\n";
  CHECK(text.find(overrides) != std::string::npos);
  text.insert(text.find(overrides) + overrides.size(), "\"2\" { \"root\" \"WinAppDataLocalLow\" \"os\" \"Windows\" "
                                                       "\"useinstead\" \"WinSavedGames\" \"addpath\" \"Shared\" }\n");
  FakeCloud cloud;
  cloud.app_info = text.c_str();
  const std::string name = "%WinAppDataLocalLow%x/slot.sav";
  const std::string path = "drive_c/users/prospero/Saved Games/Shared/x/slot.sav";
  const SavePaths paths(BuildSaveMapping(ParseAppInfo(kApp, text)->cloud, kApp, kSteamId));
  CHECK(paths.LocalFor(name) && paths.LocalFor(name)->path == path && !paths.RemoteFor(*paths.LocalFor(name)));
  cloud.files[name] = {Bytes("from the Cloud"), 1'000, false};
  WriteText(test.base / "prefix" / path, "played here");
  CloudSync sync(cloud.Hooks());
  const auto plan = sync.Check(test.session, test.location, test.cancel);
  CHECK(plan.status == PlanStatus::kConflict && plan.conflicts == 1 && plan.downloads == 0);
}

// A game synced here before, uninstalled with its bottle and installed again, but not set up yet (#1395): its
// Cloud saves are not deleted here, the bottle just isn't there. The check offers no choice (one that could not
// be applied, and "Use this console's" would delete the Cloud copies); it waits until the game is set up.
void NotSetUpOffersNoChoice() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-not-set-up-" + std::to_string(getpid()));
  std::filesystem::remove_all(base);
  CloudLocation managed{SteamId(kApp), (base / "game").string(), (base / "cloud").string()};
  managed.prefix_root = (base / "bottle").string();
  std::filesystem::create_directories(managed.game_root);
  std::filesystem::create_directories(managed.prefix_root);
  FakeCloud remote;
  remote.files["%WinMyDocuments%My Games/Cloud Game/cloud.sav"] = {Bytes("cloud progress"), 1'000, false};
  SteamCloudRunner runner(remote.Hooks());
  const StoredSession session{kSteamId, "user", "refresh", "access", {}};
  std::atomic<bool> cancel{false};
  auto report = runner.Check(session, managed, cancel);
  CHECK(report.state == CloudState::kSyncing && report.downloads == 1);
  report = runner.Apply(session, managed, CloudResolution::kAutomatic, true, cancel);
  CHECK(report.state == CloudState::kSynced);
  // Set up, the same check finds the saves in step.
  CHECK(runner.Check(session, managed, cancel).state == CloudState::kUpToDate);

  CloudLocation not_set_up = managed;
  not_set_up.prefix_root.clear();
  report = runner.Check(session, not_set_up, cancel);
  CHECK(report.state == CloudState::kWaiting);
  CHECK(!report.choices && report.conflicts == 0 && report.deleted_here == 0);
  CHECK(report.message.find("set up") != std::string::npos);
  // No choice moves anything either: the Cloud copy stays.
  report = runner.Apply(session, not_set_up, CloudResolution::kUseLocal, true, cancel);
  CHECK(report.state == CloudState::kFailed);
  CHECK(remote.files.count("%WinMyDocuments%My Games/Cloud Game/cloud.sav") == 1);
  // An uninstalled game's kept bottle (no game folder) still gets its choices.
  CloudLocation kept = managed;
  kept.game_root.clear();
  std::filesystem::remove_all(managed.prefix_root);
  std::filesystem::create_directories(managed.prefix_root);
  report = runner.Check(session, kept, cancel);
  CHECK(report.state == CloudState::kConflict && report.choices && report.deleted_here == 1);
  std::filesystem::remove_all(base);
}

void ManagedPrefixAndPlanBinding() {
  const auto base = std::filesystem::temp_directory_path() /
                    ("playden-cloud-managed-" + std::to_string(getpid()));
  std::filesystem::remove_all(base);
  const CloudLocation legacy{SteamId(kApp), (base / "game").string(), (base / "cloud").string()};
  CHECK(SteamCloudRunner::SaveLocation(legacy).prefix_root == legacy.state_root + "/prefix");
  CloudLocation managed = legacy;
  managed.prefix_root = (base / "library/prefixes/game").string();
  const auto mapping = SteamCloudRunner::SaveLocation(managed);
  CHECK(mapping.prefix_root == managed.prefix_root);
  CHECK(mapping.state_root == managed.state_root);
  const std::string relative = "/drive_c/users/prospero/Documents/My Games/Cloud Game/mine.sav";
  WriteText(managed.prefix_root + relative, "managed progress");
  FakeCloud remote;
  SteamCloudRunner runner(remote.Hooks());
  const StoredSession session{kSteamId, "user", "refresh", "access", {}};
  std::atomic<bool> cancel{false};
  // A game without its bottle yet (not set up): a check is fine, a transfer is refused, so nothing
  // lands in a folder the game never reads (#72).
  remote.files["%WinMyDocuments%My Games/Cloud Game/cloud.sav"] = {Bytes("cloud progress"), 1'000, false};
  auto report = runner.Check(session, legacy, cancel);
  CHECK(report.downloads == 1);
  report = runner.Apply(session, legacy, CloudResolution::kUseCloud, true, cancel);
  CHECK(report.state == CloudState::kFailed && report.message.find("Press Play") != std::string::npos);
  CHECK(!std::filesystem::exists(base / "cloud/prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/cloud.sav"));
  remote.files.clear();
  report = runner.Check(session, managed, cancel);
  CHECK(report.uploads == 1);
  CloudLocation replacement = managed;
  replacement.prefix_root = (base / "other-bottle").string();
  std::filesystem::copy(managed.prefix_root, replacement.prefix_root,
                        std::filesystem::copy_options::recursive);
  report = runner.Apply(session, replacement, CloudResolution::kUseLocal, true, cancel);
  CHECK(report.state == CloudState::kFailed);
  CHECK(remote.files.empty());
  // A refused location switch invalidates the stale plan, including when the
  // old location is supplied again. Only a new check authorizes a transfer.
  report = runner.Apply(session, managed, CloudResolution::kUseLocal, true, cancel);
  CHECK(report.state == CloudState::kFailed);
  runner.Check(session, managed, cancel);
  report = runner.Apply(session, managed, CloudResolution::kUseLocal, true, cancel);
  CHECK(report.state == CloudState::kSynced);
  CHECK(remote.files.at("%WinMyDocuments%My Games/Cloud Game/mine.sav").data == Bytes("managed progress"));
  CHECK(!std::filesystem::exists(base / "cloud/prefix"));
  std::filesystem::remove_all(base);
}

void QuickCheckAndIndex() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-quick-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const auto docs = base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  FakeCloud cloud;
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot1.sav"] = {Bytes("same"), 1'000, false};
  CloudSync sync(cloud.Hooks());

  // No index yet: nothing to compare with.
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kUnknown});

  // Already in step before any sync: the up-to-date check records a baseline, so a later local
  // change uploads without asking to confirm the account.
  WriteText(docs / "slot1.sav", "same");
  auto plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kUpToDate);
  CHECK(std::filesystem::exists(base / "state/cloud-baseline.txt") && std::filesystem::exists(base / "state/cloud-index.txt"));
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kUnchanged});

  // Local change (new size), remote change (new change number), both.
  WriteText(docs / "slot1.sav", "local progress");
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kLocal});
  ++cloud.change;
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kBoth});
  --cloud.change;
  plan = sync.Check(session, location, cancel);
  // This console never uploaded for the game: the first replacement of a Cloud save is asked.
  CHECK(plan.status == PlanStatus::kConflict && plan.first_overwrite && plan.conflicts == 1 && !plan.requires_account_confirmation);
  std::vector<std::pair<std::uint64_t, std::uint64_t>> steps;
  auto outcome = sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel,
                            [&](std::uint64_t done, std::uint64_t total) { steps.emplace_back(done, total); });
  CHECK(outcome.ok && outcome.uploaded == 1);
  CHECK(steps.size() >= 2 && steps.front().first == 0 && steps.back().first == 14 && steps.back().second == 14 &&
        std::is_sorted(steps.begin(), steps.end()));
  // The Apply refreshed the index: in step again.
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kUnchanged});
  // The web page's previous versions and temporary files beside a save are not saves.
  WriteText(docs / ".playden-bak.slot1.sav", "older progress");
  WriteText(docs / ".playden-upload-1234", "half an upload");
  WriteText(docs / ".playden-restore-1234", "a restore's other half");
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kUnchanged});
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kUpToDate);
  std::filesystem::remove(docs / ".playden-upload-1234");
  std::filesystem::remove(docs / ".playden-restore-1234");
  // A save replaced from the web page is a local change.
  WriteText(docs / "slot1.sav", "uploaded from a computer");
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kLocal});
  outcome = sync.Apply(session, location, sync.Check(session, location, cancel), Resolution::kUseLocal, false, cancel, nullptr);
  CHECK(outcome.ok && outcome.uploaded == 1);
  CHECK(cloud.files.count("%WinMyDocuments%My Games/Cloud Game/.playden-bak.slot1.sav") == 0);
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot2.sav"] = {Bytes("other device"), 3'000, false};
  ++cloud.change;
  // A new file in a save folder is a local change too; a game without an index stays unknown.
  WriteText(docs / "slot3.sav", "new here");
  GameSaveLocation fresh{kApp, (base / "fresh-game").string(), (base / "fresh-prefix").string(), (base / "fresh-state").string()};
  CHECK((sync.QuickCheck(session, {location, fresh}, cancel) == std::vector<Drift>{Drift::kBoth, Drift::kUnknown}));
  std::filesystem::remove(docs / "slot3.sav");
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kRemote});
  // Another signed-in account: the index is not this account's.
  cloud.steam_id = kSteamId + 1;
  const StoredSession other{kSteamId + 1, "other", "refresh", "access", {}};
  CHECK(sync.QuickCheck(other, {location}, cancel) == std::vector<Drift>{Drift::kUnknown});
  cloud.steam_id = kSteamId;

  // Deleting the local saves backs them up first and leaves Cloud alone.
  std::string message;
  CHECK(sync.RemoveLocal(location, &message) && message == "1 save deleted");
  CHECK(!std::filesystem::exists(docs / "slot1.sav"));
  CHECK(ReadText(base / "state/backup/1800000000/prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/slot1.sav") ==
        "uploaded from a computer");
  CHECK(cloud.files.count("%WinMyDocuments%My Games/Cloud Game/slot1.sav") == 1);
  CHECK(!sync.RemoveLocal(fresh, &message));
  std::filesystem::remove_all(base);
}

void MissingGameFolder() {
  // An uninstalled game keeps its bottle but not its own folder: Cloud files that belong in the game
  // folder are never downloaded, uploaded or deleted.
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-kept-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation kept{kApp, "", (base / "prefix").string(), (base / "state").string()};
  const auto docs = base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
  WriteText(docs / "slot1.sav", "kept slot");
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  FakeCloud cloud;
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot1.sav"] = {Bytes("kept slot"), 1'000, false};
  cloud.files["%GameInstall%cfg/config.cfg"] = {Bytes("volume=5"), 1'100, false};
  CloudSync sync(cloud.Hooks());
  auto plan = sync.Check(session, kept, cancel);
  CHECK(plan.status == PlanStatus::kUpToDate && plan.downloads == 0 && plan.uploads == 0 && plan.remote_files == 1);
  for (const auto& decision : plan.decisions)
    if (decision.remote_name.rfind("%GameInstall%", 0) == 0) CHECK(decision.action == Action::kUnavailable);
  const auto outcome = sync.Apply(session, kept, plan, Resolution::kUseLocal, true, cancel);
  CHECK(outcome.ok && outcome.uploaded == 0 && outcome.removed_remote == 0);
  CHECK(cloud.files.count("%GameInstall%cfg/config.cfg") == 1 && !std::filesystem::exists("/cfg/config.cfg"));
  CHECK(sync.QuickCheck(session, {kept}, cancel) == std::vector<Drift>{Drift::kUnchanged});
  // Reinstalled: the game folder is back, so the index no longer describes this location.
  GameSaveLocation reinstalled = kept;
  reinstalled.game_root = (base / "game").string();
  std::filesystem::create_directories(reinstalled.game_root);
  CHECK(sync.QuickCheck(session, {reinstalled}, cancel) == std::vector<Drift>{Drift::kUnknown});
  std::filesystem::remove_all(base);
}

// Save paths that start with a separator, as Steam lists them for many games (shapes from their appinfo): the
// separator only says "below the root". A second one (UNC), a drive letter or ".." is still refused.
std::string UfsAppInfo(const std::string& savefiles) {
  return "\"appinfo\"\n{\n\t\"appid\"\t\t\"4242\"\n\t\"common\" { \"name\" \"Slash Game\" \"type\" \"Game\" }\n\t\"ufs\"\n\t{\n"
         "\t\t\"quota\"\t\t\"1000000\"\n\t\t\"maxnumfiles\"\t\t\"100\"\n\t\t\"savefiles\"\n\t\t{\n" + savefiles + "\t\t}\n\t}\n}\n";
}

void MapsLeadingSeparatorPaths() {
  const auto mapping_of = [](const std::string& savefiles) {
    const auto info = ParseAppInfo(kApp, UfsAppInfo(savefiles));
    CHECK(info && info->cloud.declared);
    return BuildSaveMapping(info->cloud, kApp, kSteamId);
  };
  {  // Fallout 4: WinMyDocuments "/My Games/Fallout4/Saves", platforms Windows.
    const auto mapping = mapping_of(
        "\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"/My Games/Fallout4/Saves\" \"pattern\" \"*.fos\""
        " \"platforms\" { \"1\" \"Windows\" } }\n");
    CHECK(mapping.usable() && mapping.unresolved.empty());
    const SavePaths paths(mapping);
    const auto local = paths.LocalFor("%WinMyDocuments%My Games/Fallout4/Saves/Save1.fos");
    CHECK(local && local->root == SaveRoot::kPrefix &&
          local->path == "drive_c/users/prospero/Documents/My Games/Fallout4/Saves/Save1.fos");
    CHECK(paths.LocalFor("%WinMyDocuments%/My Games/Fallout4/Saves/Save1.fos")->key() == local->key());
    CHECK(paths.RemoteFor(*local) == std::optional<std::string>("%WinMyDocuments%My Games/Fallout4/Saves/Save1.fos"));
    CHECK(!paths.LocalFor("%WinMyDocuments%My Games/Fallout4/Saves/notes.txt"));
  }
  {  // Black Mesa and Hexcells: gameinstall "/bms/save" and "/saves".
    for (const auto& [folder, name] : {std::pair{"/bms/save", "bms/save/quick.sav"}, std::pair{"/saves", "saves/hex.dat"}}) {
      const auto mapping = mapping_of(std::string("\t\t\t\"0\" { \"root\" \"gameinstall\" \"path\" \"") + folder +
                                      "\" \"pattern\" \"*\" }\n");
      CHECK(mapping.usable() && mapping.unresolved.empty());
      const auto local = SavePaths(mapping).LocalFor(std::string("%GameInstall%") + name);
      CHECK(local && local->root == SaveRoot::kGame && local->path == name);
    }
  }
  {  // The Witcher 3: two Documents locations, one ending in a separator too.
    const auto mapping = mapping_of(
        "\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"/The Witcher 3/gamesaves/\" \"pattern\" \"*\""
        " \"platforms\" { \"1\" \"Windows\" } }\n"
        "\t\t\t\"1\" { \"root\" \"WinMyDocuments\" \"path\" \"/The Witcher 3/\" \"pattern\" \"user.settings\""
        " \"platforms\" { \"1\" \"Windows\" } }\n");
    CHECK(mapping.usable() && mapping.unresolved.empty());
    const SavePaths paths(mapping);
    CHECK(paths.LocalFor("%WinMyDocuments%The Witcher 3/gamesaves/AutoSave_0001.sav")->path ==
          "drive_c/users/prospero/Documents/The Witcher 3/gamesaves/AutoSave_0001.sav");
    CHECK(paths.LocalFor("%WinMyDocuments%The Witcher 3/user.settings")->path ==
          "drive_c/users/prospero/Documents/The Witcher 3/user.settings");
    CHECK(!paths.LocalFor("%WinMyDocuments%The Witcher 3/other.ini"));
  }
  // Still refused: a UNC path (two separators, either way), a drive letter, a way out of the root.
  for (const char* path : {"//server/share", "\\\\\\\\server\\\\share", "\\\\/server", "/\\\\server", "C:/Saves", "/C:/Saves",
                           "/../escape", "/Saves/../..", "/./Saves"}) {
    const auto mapping = mapping_of(std::string("\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"") + path +
                                    "\" \"pattern\" \"*\" }\n");
    if (mapping.usable()) std::fprintf(stderr, "accepted: %s\n", path);
    CHECK(!mapping.usable() && !mapping.unresolved.empty());
  }

  {  // One leading backslash is the same as a slash.
    const auto mapping = mapping_of(
        "\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"\\\\My Games\\\\Fallout4\\\\Saves\" \"pattern\" \"*.fos\" }\n");
    CHECK(mapping.usable());
    CHECK(SavePaths(mapping).LocalFor("%WinMyDocuments%My Games/Fallout4/Saves/Save1.fos"));
  }

  // Synced end to end: a Fallout 4 save Steam names with or without the separator comes down to Documents.
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-slash-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  const auto fallout = UfsAppInfo(
      "\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"/My Games/Fallout4/Saves\" \"pattern\" \"*.fos\""
      " \"platforms\" { \"1\" \"Windows\" } }\n");
  FakeCloud cloud;
  cloud.app_info = fallout.c_str();
  cloud.drop_last_location = false;
  cloud.files["%WinMyDocuments%My Games/Fallout4/Saves/Save1.fos"] = {Bytes("vault 111"), 1'000, false};
  CloudSync sync(cloud.Hooks());
  const auto plan = sync.Check(session, location, cancel);
  if (plan.status != PlanStatus::kReady) std::fprintf(stderr, "fallout: %d %s\n", static_cast<int>(plan.status), plan.message.c_str());
  CHECK(plan.status == PlanStatus::kReady && plan.downloads == 1);
  const auto outcome = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(outcome.ok && outcome.downloaded == 1);
  CHECK(ReadText(base / "prefix/drive_c/users/prospero/Documents/My Games/Fallout4/Saves/Save1.fos") == "vault 111");
  // A new save made here uploads under the name without the separator, the form the other Cloud names here use.
  WriteText(base / "prefix/drive_c/users/prospero/Documents/My Games/Fallout4/Saves/Save2.fos", "new save");
  auto upload = sync.Check(session, location, cancel);
  CHECK(upload.status == PlanStatus::kReady && upload.uploads == 1);
  CHECK(sync.Apply(session, location, upload, Resolution::kAutomatic, false, cancel).ok);
  CHECK(cloud.files.count("%WinMyDocuments%My Games/Fallout4/Saves/Save2.fos") &&
        cloud.files.at("%WinMyDocuments%My Games/Fallout4/Saves/Save2.fos").data == Bytes("new save"));
  std::filesystem::remove_all(base);
}

void MapsAccountTokensInAnyCase() {
  // UNCHARTED: Legacy of Thieves Collection (1659420) writes the token as {Steam3AccountId}; Steam matches it
  // whatever the case, so the location maps like {Steam3AccountID}.
  const auto info = ParseAppInfo(kApp, UfsAppInfo(
      "\t\t\t\"2\" { \"root\" \"WinSavedGames\" \"path\" \"Uncharted Legacy of Thieves Collection/users/{Steam3AccountId}/\""
      " \"pattern\" \"*\" \"recursive\" \"1\" }\n"));
  CHECK(info && info->cloud.declared);
  const auto mapping = BuildSaveMapping(info->cloud, kApp, kSteamId);
  CHECK(mapping.usable() && mapping.unresolved.empty());
  const auto account = std::to_string(kSteamId & 0xffffffffULL);
  const auto local = SavePaths(mapping).LocalFor("%WinSavedGames%Uncharted Legacy of Thieves Collection/users/" +
                                                 account + "/SAVEDATA/save1.sav");
  CHECK(local && local->root == SaveRoot::kPrefix &&
        local->path == "drive_c/users/prospero/Saved Games/Uncharted Legacy of Thieves Collection/users/" + account +
                           "/SAVEDATA/save1.sav");
  // Without an account it asks for one, as {Steam3AccountID} does, instead of calling the location unsupported.
  const auto unsigned_mapping = BuildSaveMapping(info->cloud, kApp, 0);
  CHECK(unsigned_mapping.unresolved == std::vector<std::string>{"Sign in to resolve this game's account save folder."});
  // {64bitsteamid} in any case too.
  const auto lower = ParseAppInfo(kApp, UfsAppInfo(
      "\t\t\t\"0\" { \"root\" \"WinAppDataRoaming\" \"path\" \"Game/{64bitsteamid}\" \"pattern\" \"*\" }\n"));
  CHECK(lower && BuildSaveMapping(lower->cloud, kApp, kSteamId).usable());
}

// A save location Steam lists for macOS beside the Windows one (Cat Quest) is the Mac client's: the Windows one maps
// and syncs, and the Mac client's Cloud files are left alone.
// #714: the folders Playden makes in a new bottle before the first start are the Cloud save locations inside the
// Windows user folder, and only those.
void ProfileSaveFoldersStayInUserFolder() {
  const auto folders_of = [](const std::string& savefiles) {
    const auto info = ParseAppInfo(kApp, UfsAppInfo(savefiles));
    CHECK(info && info->cloud.declared);
    return ProfileSaveFolders(info->cloud, kApp);
  };
  // Leaf It Alone (3981100), as Steam lists it.
  CHECK(folders_of("\t\t\t\"0\" { \"path\" \"Eternity/Leaf it Alone/Saves\" \"pattern\" \"*\" \"root\" \"WinAppDataLocalLow\" }\n") ==
        std::vector<std::string>{"AppData/LocalLow/Eternity/Leaf it Alone/Saves"});
  // Every Windows user root, a leading and a trailing separator, backslashes; one folder named twice (in another case
  // too) is made once.
  CHECK(folders_of("\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"/My Games/Game\\\\Saves/\" \"pattern\" \"*.sav\" }\n"
                   "\t\t\t\"1\" { \"root\" \"WinMyDocuments\" \"path\" \"My Games/game/saves\" \"pattern\" \"*.cfg\" }\n"
                   "\t\t\t\"2\" { \"root\" \"WinAppDataRoaming\" \"path\" \"Studio\" \"pattern\" \"*\" }\n"
                   "\t\t\t\"3\" { \"root\" \"WinAppDataLocal\" \"path\" \"Studio/Game\" \"pattern\" \"*\" }\n"
                   "\t\t\t\"4\" { \"root\" \"WinSavedGames\" \"path\" \"Game\" \"pattern\" \"*\" }\n"
                   "\t\t\t\"5\" { \"root\" \"Root\" \"path\" \"Game Data\" \"pattern\" \"*\" }\n") ==
        (std::vector<std::string>{"Documents/My Games/Game/Saves", "AppData/Roaming/Studio", "AppData/Local/Studio/Game",
                                  "Saved Games/Game", "Game Data"}));
  // A root's own folder is one of the profile's (Playden makes them all).
  CHECK(folders_of("\t\t\t\"0\" { \"root\" \"WinMyDocuments\" \"path\" \"\" \"pattern\" \"*.sav\" }\n") ==
        std::vector<std::string>{"Documents"});
  // Outside the user folder (the game, ProgramData, the emulator's storage), the user folder itself, a location that
  // names the account, one that climbs out or is a network path, and one for macOS only: none.
  for (const char* location : {
           R"("root" "gameinstall" "path" "saves")", R"("root" "WinProgramData" "path" "Studio")",
           R"("root" "SteamUserData" "path" "saves")",
           R"("root" "Root" "path" "")", R"("root" "WinAppDataLocal" "path" "Game/{64BitSteamID}")",
           R"("root" "WinAppDataLocal" "path" "../../../../Windows")", R"("root" "WinAppDataLocal" "path" "Game/../../Roaming")",
           R"("root" "WinMyDocuments" "path" "//server/share")", R"("root" "WinMyDocuments" "path" "C:/Saves")",
           R"("root" "MacAppSupport" "path" "Game")"}) {
    const auto folders = folders_of(std::string("\t\t\t\"0\" { ") + location + " \"pattern\" \"*\" }\n");
    CHECK(folders.empty());
  }
}

void SkipsOtherPlatformLocations() {
  const auto info = ParseAppInfo(kApp, kCatQuestAppInfo);
  CHECK(info && info->cloud.patterns.size() == 2);
  // The Windows override gives the Mac entry the Windows folder; its Cloud names keep the Mac root.
  CHECK(info->cloud.patterns[1].root == SavePathRoot::kWinAppDataLocalLow &&
        info->cloud.patterns[1].upload_root == SavePathRoot::kMacAppSupport);
  const auto mapping = BuildSaveMapping(info->cloud, kApp, kSteamId);
  CHECK(mapping.usable() && mapping.unresolved.empty());
  const SavePaths paths(mapping);
  const std::string windows = "%WinAppDataLocalLow%The Gentlebros Pte_ Ltd_/Cat Quest/save1.dat";
  const auto local = paths.LocalFor(windows);
  CHECK(local && local->path == "drive_c/users/prospero/AppData/LocalLow/The Gentlebros Pte_ Ltd_/Cat Quest/save1.dat");
  CHECK(!paths.LocalFor("%MacAppSupport%com.thegentlebros.catquest/save1.dat"));
  CHECK(paths.RemoteFor(*local) == std::optional<std::string>(windows));  // one Cloud name for the local file
  // Patterns and folders that differ only in case are the same location (GlobMatch ignores case).
  auto other_case = info->cloud;
  other_case.patterns[1].pattern = "*.DAT";
  other_case.patterns[1].path = "the gentlebros pte_ ltd_/cat quest/";
  CHECK(BuildSaveMapping(other_case, kApp, kSteamId).usable());
  // A Mac location with no Windows override at all is the Mac client's as well.
  auto mac_only = info->cloud;
  mac_only.patterns[1].root = SavePathRoot::kMacAppSupport;
  mac_only.patterns[1].path = mac_only.patterns[1].upload_path;
  CHECK(BuildSaveMapping(mac_only, kApp, kSteamId).unresolved.empty());
  // One a Windows override sends to a folder of its own is not a copy: it stays unsupported, as before.
  auto own_folder = info->cloud;
  own_folder.patterns[1].path = "Elsewhere";
  CHECK(!BuildSaveMapping(own_folder, kApp, kSteamId).usable());

  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-cat-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  FakeCloud cloud;
  cloud.app_info = kCatQuestAppInfo;
  cloud.drop_last_location = false;
  cloud.files[windows] = {Bytes("windows save"), 1'000, false};
  cloud.files["%MacAppSupport%com.thegentlebros.catquest/save1.dat"] = {Bytes("mac save"), 1'100, false};
  CloudSync sync(cloud.Hooks());
  const auto plan = sync.Check(session, location, cancel);
  if (plan.status != PlanStatus::kReady) std::fprintf(stderr, "cat quest: %d %s\n", static_cast<int>(plan.status), plan.message.c_str());
  CHECK(plan.status == PlanStatus::kReady && plan.downloads == 1 && plan.uploads == 0);
  CHECK(plan.message.find("1 Cloud file is outside known save folders") != std::string::npos);
  const auto outcome = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(outcome.ok && outcome.downloaded == 1);
  CHECK(ReadText(base / "prefix" / local->path) == "windows save");
  CHECK(cloud.files.count("%MacAppSupport%com.thegentlebros.catquest/save1.dat"));  // left alone
  std::filesystem::remove_all(base);
}

// A check that never reached Steam says why (#822): Steam asking for a pause, a name the console's DNS
// server won't resolve, no answer in time, an unreadable answer and no sign-in each have their own
// message, and the log line names the stage. Only a lost connection stays "not reachable".
void SessionFailuresSayWhy() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-why-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  FakeCloud cloud;
  struct Case {
    CmError error;
    CmFailure failure;
    const char* message;
    const char* detail;
  };
  const Case cases[] = {
      {CmError::kNetwork, {CmStage::kDirectory, HttpError::kTimeout, 28, 0},
       "Steam did not answer in time. Try again.", "app-info error=network stage=directory transport=timeout curl=28"},
      // The first refusal (busy, rate limited) starts Steam's pause: it already says to wait.
      {CmError::kNetwork, {CmStage::kLogon, HttpError::kNone, 0, 84, true},
       "Steam asked Playden to wait before connecting again. Try again in a few minutes.",
       "app-info error=network stage=logon eresult=84 refused=1"},
      {CmError::kCanceled, {}, "Cloud sync stopped.", "app-info error=canceled"},
      {CmError::kNetwork, {CmStage::kConnect, HttpError::kNameResolutionFailed, 0, 0},
       "The PS5 couldn't find Steam's servers. Check its DNS settings, then try again.",
       "app-info error=network stage=connect transport=name_resolution_failed"},
      {CmError::kNetwork, {CmStage::kDirectory, HttpError::kNameResolutionFailed, 6, 0},
       "The PS5 couldn't find Steam's servers. Check its DNS settings, then try again.",
       "app-info error=network stage=directory transport=name_resolution_failed curl=6"},
      {CmError::kNetwork, {CmStage::kBackoff, HttpError::kNone, 0, 0},
       "Steam asked Playden to wait before connecting again. Try again in a few minutes.",
       "app-info error=network stage=backoff"},
      {CmError::kNetwork, {CmStage::kConnect, HttpError::kConnectionFailed, 0, 0}, "Steam is not reachable. Try again.",
       "app-info error=network stage=connect transport=connection_failed"},
      {CmError::kTimeout, {CmStage::kRequest, HttpError::kNone, 0, 0}, "Steam did not answer in time. Try again.",
       "app-info error=timeout stage=request"},
      {CmError::kProtocol, {CmStage::kRequest, HttpError::kNone, 0, 20},
       "Steam sent an answer Playden could not read. Try again.", "app-info error=protocol stage=request eresult=20"},
      {CmError::kNoSession, {}, "Sign in to Steam to sync saves.", "app-info error=no_session"},
  };
  for (const auto& test : cases) {
    auto hooks = cloud.Hooks();
    hooks.app_info = [&](const StoredSession&, std::uint32_t, const std::atomic<bool>&, CmError* error) {
      *error = test.error;
      return std::optional<CloudSaveInfo>{};
    };
    hooks.failure = [&] { return test.failure; };
    CloudSync sync(hooks);
    const auto plan = sync.Check(session, location, cancel);
    if (plan.message != test.message || plan.detail != test.detail)
      std::fprintf(stderr, "message=%s detail=%s\n", plan.message.c_str(), plan.detail.c_str());
    CHECK(plan.status == PlanStatus::kFailed && plan.message == test.message && plan.detail == test.detail);
    CHECK(plan.canceled == (test.error == CmError::kCanceled));
  }

  // The save list's session that could not be opened (the request never ran) says why too.
  {
    auto hooks = cloud.Hooks();
    hooks.session = [](const StoredSession&, std::uint32_t, const std::atomic<bool>&,
                       const std::function<CmError(const CmClient::ServiceCall&, std::uint64_t)>&) { return CmError::kRejected; };
    hooks.failure = [] { return CmFailure{CmStage::kLogon, HttpError::kNone, 0, 5}; };
    const auto plan = CloudSync(hooks).Check(session, location, cancel);
    CHECK(plan.message.rfind("Steam turned down the sign-in.", 0) == 0 && plan.detail == "list error=rejected stage=logon eresult=5");
    // A list request Steam refused on an open session stays as it was, with its detail.
    hooks.failure = [] { return CmFailure{}; };
    const auto refused = CloudSync(hooks).Check(session, location, cancel);
    CHECK(refused.message == "Steam refused the Cloud save list." && refused.detail == "list error=rejected");
  }

  // The transfer's session that could not be opened says why as well.
  CloudSync sync(cloud.Hooks());
  cloud.files["remote.dat"] = {Bytes("api storage"), 1'200, false};
  const auto plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kReady);
  auto hooks = cloud.Hooks();
  hooks.session = [](const StoredSession&, std::uint32_t, const std::atomic<bool>&,
                     const std::function<CmError(const CmClient::ServiceCall&, std::uint64_t)>&) { return CmError::kNetwork; };
  hooks.failure = [] { return CmFailure{CmStage::kConnect, HttpError::kNameResolutionFailed, 0, 0}; };
  CloudSync failing(hooks);
  const auto outcome = failing.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(!outcome.ok && outcome.message == "The PS5 couldn't find Steam's servers. Check its DNS settings, then try again." &&
        outcome.detail == "session error=network stage=connect transport=name_resolution_failed" && !outcome.canceled);

  // A download the caller canceled is a canceled outcome, not a failure to keep.
  auto stopped = cloud.Hooks();
  stopped.http = [](const HttpRequest&, const std::atomic<bool>&) {
    HttpResponse response;
    response.error = HttpError::kCanceled;
    return response;
  };
  const auto canceled = CloudSync(stopped).Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(!canceled.ok && canceled.canceled);
  std::filesystem::remove_all(base);
}

// A game on Steam features = Online plays with Valve's Steam client, which keeps the game's ISteamRemoteStorage files in
// its own folder (userdata/<Steam3 account ID>/<app>/remote), not in the emulator's folder in the bottle (#1435).
void OnlineGameUsesClientSteamStorage() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-online-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const auto docs = base / "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game";
  const auto emulator = base / "prefix/drive_c/Program Files (x86)/Steam/userdata/0/4242/remote";
  const auto client_user = base / "client/userdata" / std::to_string(kSteamId & 0xffffffffULL);
  const auto client = client_user / "4242/remote";
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  FakeCloud cloud;
  cloud.files["%WinMyDocuments%My Games/Cloud Game/slot1.sav"] = {Bytes("cloud slot one"), 1'000, false};
  cloud.files["out/save/save.sav"] = {Bytes("api storage"), 1'200, false};
  CloudSync sync(cloud.Hooks());

  // Offline emulation first: both come down into the bottle.
  auto plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kReady && plan.downloads == 2);
  CHECK(sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);
  CHECK(ReadText(emulator / "out/save/save.sav") == "api storage");
  CHECK(sync.Check(session, location, cancel).status == PlanStatus::kUpToDate);

  // Switched to Online: the Steam storage is the client's now. The save the last sync knew is not there, but it was
  // never deleted here: it downloads, with no choice to delete the Cloud copy. The Windows-folder save is where it was.
  location.steam_user_root = client_user.string();
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kUnknown});
  plan = sync.Check(session, location, cancel);
  if (plan.status != PlanStatus::kReady)
    std::fprintf(stderr, "online: status=%d message=%s conflicts=%zu\n", static_cast<int>(plan.status), plan.message.c_str(),
                 plan.conflicts);
  CHECK(plan.status == PlanStatus::kReady && plan.downloads == 1 && plan.conflicts == 0 && plan.deleted_here == 0);
  auto outcome = sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel);
  CHECK(outcome.ok && outcome.downloaded == 1);
  CHECK(ReadText(client / "out/save/save.sav") == "api storage");
  CHECK(ReadText(docs / "slot1.sav") == "cloud slot one");
  CHECK(sync.Check(session, location, cancel).status == PlanStatus::kUpToDate);
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kUnchanged});

  // What the game writes there is what goes up; the copy left in the bottle is not looked at.
  WriteText(client / "out/save/save.sav", "online progress");
  WriteText(emulator / "out/save/save.sav", "stale bottle copy");
  CHECK(sync.QuickCheck(session, {location}, cancel) == std::vector<Drift>{Drift::kLocal});
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kConflict && plan.first_overwrite && plan.conflicts == 1);
  outcome = sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel);
  CHECK(outcome.ok && outcome.uploaded == 1);
  CHECK(cloud.files.at("out/save/save.sav").data == Bytes("online progress"));

  // Back to Offline emulation: the bottle's copy is the one the game will read, and it is not in step with the Cloud.
  // With no last sync for that folder, it is a first-sync choice, never a delete.
  location.steam_user_root.clear();
  plan = sync.Check(session, location, cancel);
  CHECK(plan.status == PlanStatus::kConflict && plan.deleted_here == 0 && plan.deleted_in_cloud == 0 && plan.conflicts == 1);
  std::filesystem::remove_all(base);
}

// #1645: every sync that replaces a save keeps a backup, and only the newest few stay. The copies a player's own choice
// replaced must not be pushed out by the routine syncs of a few short sessions.
void ChoiceBackupsOutliveRoutineSyncs() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-cloud-backups-" + std::to_string(::getpid()));
  std::filesystem::remove_all(base);
  GameSaveLocation location{kApp, (base / "game").string(), (base / "prefix").string(), (base / "state").string()};
  std::filesystem::create_directories(location.game_root);
  const std::string saves = "prefix/drive_c/users/prospero/Documents/My Games/Cloud Game/";
  const auto slot = base / saves / "slot1.sav";
  const std::string name = "%WinMyDocuments%My Games/Cloud Game/slot1.sav";
  const auto backups = base / "state/backup";
  const StoredSession session{kSteamId, "account", "refresh", "access", {}};
  const std::atomic<bool> cancel{false};
  FakeCloud cloud;
  cloud.files[name] = {Bytes("cloud start"), 1'000, false};
  std::int64_t clock = 1'800'000'000;
  auto hooks = cloud.Hooks();
  hooks.now = [&] { return clock; };
  CloudSync sync(hooks);

  const auto entries = [&] {
    std::set<std::string> found;
    for (const auto& entry : std::filesystem::directory_iterator(backups)) found.insert(entry.path().filename().string());
    return found;
  };
  // The backups with this text as their copy of the slot, from this console or from the Cloud.
  const auto copies = [&](const std::string& text) {
    std::size_t found = 0;
    for (const auto& entry : entries())
      for (const auto* side : {"", "cloud/"}) found += ReadText(backups / entry / side / saves / "slot1.sav") == text;
    return found;
  };
  int edits = 0;
  const auto routine = [&](int count) {
    for (int index = 0; index < count; ++index) {
      clock += 60;
      if (++edits % 2) {
        WriteText(slot, "session " + std::to_string(edits));
      } else {
        cloud.files[name] = {Bytes("other device " + std::to_string(edits)), 2'000, false};
        ++cloud.change;
      }
      const auto plan = sync.Check(session, location, cancel);
      CHECK(plan.status == PlanStatus::kReady);
      CHECK(sync.Apply(session, location, plan, Resolution::kAutomatic, false, cancel).ok);
    }
  };
  const auto conflict = [&](const std::string& here, const std::string& there) {
    clock += 60;
    WriteText(slot, here);
    cloud.files[name] = {Bytes(there), 3'000, false};
    ++cloud.change;
    auto plan = sync.Check(session, location, cancel);
    CHECK(plan.status == PlanStatus::kConflict);
    return plan;
  };

  // Folders an older Playden left don't say what made them: one may hold the saves a choice replaced, so routine syncs
  // leave them alone. A folder Playden didn't make is the player's.
  for (int index = 1; index <= 5; ++index)
    WriteText(backups / std::to_string(1'700'000'000 + index) / saves / "slot1.sav", "older " + std::to_string(index));
  // Pruning takes the whole of a backup, however deep a save in it is.
  auto deep = backups / "1700000001";
  for (int level = 0; level < 20; ++level) deep /= "d";
  WriteText(deep / "deep.sav", "deep");
  WriteText(backups / "1 my copy" / "slot1.sav", "by hand");

  // Each choice keeps what it replaced: this console's save, then the Cloud's.
  CHECK(sync.Apply(session, location, conflict("played offline", "cloud two"), Resolution::kUseCloud, false, cancel).ok);
  CHECK(sync.Apply(session, location, conflict("played more", "cloud three"), Resolution::kUseLocal, true, cancel).ok);
  CHECK(copies("played offline") == 1 && copies("cloud three") == 1);
  routine(8);
  CHECK(copies("played offline") == 1 && copies("cloud three") == 1);
  // The two choices took the places of the two oldest folders; the routine syncs took none.
  CHECK(!entries().contains("1700000001") && !entries().contains("1700000002"));
  CHECK(copies("older 3") == 1 && copies("older 4") == 1 && copies("older 5") == 1);
  CHECK(ReadText(backups / "1 my copy/slot1.sav") == "by hand");
  // Disk use stays bounded: five of each kind, and the player's own folder.
  CHECK(entries().size() == 11);

  // A choice that fails before it replaced anything is no reason to drop an older choice's backup, however often it is
  // tried.
  for (int attempt = 0; attempt < 6; ++attempt) {
    const auto plan = conflict("refused " + std::to_string(attempt), "cloud refused " + std::to_string(attempt));
    cloud.upload_status = 403;
    CHECK(!sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel).ok);
    cloud.upload_status = 200;
  }
  CHECK(copies("played offline") == 1 && copies("cloud three") == 1 && copies("older 3") == 1);
  CHECK(copies("cloud refused 5") == 1 && copies("cloud refused 0") == 0);
  CHECK(entries().size() == 11);

  // Neither is one that only brought a new save down before it failed.
  for (int attempt = 0; attempt < 6; ++attempt) {
    const auto fresh = "%WinMyDocuments%My Games/Cloud Game/new" + std::to_string(attempt) + ".sav";
    cloud.files[fresh] = {Bytes("new"), 3'000, false};
    const auto plan = conflict("mixed " + std::to_string(attempt), "cloud mixed " + std::to_string(attempt));
    cloud.upload_status = 403;
    const auto outcome = sync.Apply(session, location, plan, Resolution::kUseLocal, false, cancel);
    CHECK(!outcome.ok && outcome.downloaded == 1);
    cloud.upload_status = 200;
  }
  CHECK(copies("played offline") == 1 && copies("cloud three") == 1 && copies("older 3") == 1);

  // Nor a delete that stopped because a save couldn't be backed up.
  const auto unreadable = base / saves / "new5.sav";
  std::filesystem::permissions(unreadable, std::filesystem::perms::none);
  std::string message;
  for (int attempt = 0; attempt < 6; ++attempt) {
    clock += 60;
    CHECK(!sync.RemoveLocal(location, &message) && std::filesystem::exists(slot));
  }
  std::filesystem::permissions(unreadable, std::filesystem::perms::owner_all);
  CHECK(copies("played offline") == 1 && copies("cloud three") == 1 && copies("older 3") == 1);
  CHECK(entries().size() == 11);

  // A choice that stops part way has replaced a save already: its backup stays like any other choice's.
  const std::string second = "%WinMyDocuments%My Games/Cloud Game/slot2.sav";
  cloud.files[second] = {Bytes("second slot"), 3'000, false};
  auto plan = conflict("half done", "cloud half");
  cloud.short_download = second;
  CHECK(!sync.Apply(session, location, plan, Resolution::kUseCloud, false, cancel).ok);
  cloud.short_download.clear();
  CHECK(ReadText(slot) == "cloud half");
  plan = sync.Check(session, location, cancel);
  clock += 60;
  CHECK(sync.Apply(session, location, plan, Resolution::kUseCloud, false, cancel).ok);
  routine(6);
  CHECK(copies("half done") == 1);

  // Deleting the saves here is the player's own choice too, and its dialog promises a backup.
  WriteText(slot, "deleted by hand");
  clock += 60;
  CHECK(sync.RemoveLocal(location, &message));
  plan = sync.Check(session, location, cancel);
  clock += 60;
  CHECK(sync.Apply(session, location, plan, Resolution::kUseCloud, false, cancel).ok);
  routine(6);
  CHECK(copies("deleted by hand") == 1);

  // Newer choices push out the oldest ones, so those are bounded as well.
  for (int index = 0; index < 5; ++index)
    CHECK(sync.Apply(session, location, conflict("kept " + std::to_string(index), "cloud kept " + std::to_string(index)),
                     Resolution::kUseCloud, false, cancel).ok);
  CHECK(copies("kept 0") == 1 && copies("kept 4") == 1 && copies("played offline") == 0 && copies("deleted by hand") == 0);
  CHECK(entries().size() == 11);
  std::filesystem::remove_all(base);
}

}  // namespace

int main() {
  SessionFailuresSayWhy();
  ManagedPrefixAndPlanBinding();
  NotSetUpOffersNoChoice();
  MessagesRoundTrip();
  ParsesUfsAndMaps();
  SkipsOtherPlatformLocations();
  MapsLeadingSeparatorPaths();
  MapsAccountTokensInAnyCase();
  ProfileSaveFoldersStayInUserFolder();
  SyncEndToEnd();
  DamagedCloudCopyDoesNotBlockUploads();
  LargeCloudSavesSync();
  SavesLeftOutStayAsTheyAre();
  ChangedSavesAreNotReplaced();
  AmbiguousNamesStillSeeTheLocalSave();
  ConflictReasonsMatchWhatApplyDoes();
  QuickCheckAndIndex();
  ChoiceBackupsOutliveRoutineSyncs();
  OnlineGameUsesClientSteamStorage();
  MissingGameFolder();
  std::puts("steam cloud tests passed");
}
