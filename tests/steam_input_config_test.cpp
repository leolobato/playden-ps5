// SPDX-License-Identifier: GPL-3.0-or-later
// A game's Steam Input configuration from Steam (#1500, Streets of Kamurocho): which one Playden picks from appinfo,
// the Workshop details that name its file, and the download checked against the SHA-1 its URL names.
#include "steam/backend/proto_wire.h"
#include "steam/backend/steam_input_config.h"

#include <mbedtls/sha1.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

using namespace playden::steam;

namespace {

int failures = 0;
#define CHECK(condition)                                                                 \
  do {                                                                                   \
    if (!(condition)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      ++failures;                                                                        \
    }                                                                                    \
  } while (false)

std::string Sha1Hex(const std::string& data) {
  unsigned char digest[20];
  mbedtls_sha1(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
  static const char* kDigits = "0123456789abcdef";
  std::string out;
  for (unsigned char c : digest) {
    out += kDigits[c >> 4];
    out += kDigits[c & 15];
  }
  return out;
}

// Streets of Kamurocho's appinfo config section, as Steam lists it.
const char* kKamurocho = R"("appinfo"
{
  "appid" "1368430"
  "config"
  {
    "steamcontrollerconfigdetails"
    {
      "2210310547" { "controller_type" "controller_switch_pro" "enabled_branches" "default" }
      "2219885348" { "controller_type" "controller_steamcontroller_gordon" "enabled_branches" "default" }
      "2249299431" { "controller_type" "controller_ps4" "enabled_branches" "default,beta" }
      "2249297099" { "controller_type" "controller_xboxone" "enabled_branches" "default,beta,qa_logging" }
    }
    "steamconfigurator3rdpartynative" "65535"
  }
}
)";

const char* kConfig = R"("controller_mappings" { "version" "3" "game" "1368430" })";

void TestChoosesXboxOneOnDefaultBranch() {
  const auto choice = ChooseSteamInputConfig(kKamurocho);
  CHECK(choice.has_value());
  if (!choice) return;
  CHECK(choice->published_file_id == 2249297099ull);
  CHECK(choice->controller_type == "controller_xboxone");
}

void TestSkipsConfigsOffTheDefaultBranch() {
  // Rocket League's Xbox One config is on no branch: the PS4 one, turned on, is taken instead.
  const char* appinfo = R"("appinfo" { "config" { "steamcontrollerconfigdetails" {
      "11" { "controller_type" "controller_xboxone" "enabled_branches" "" }
      "12" { "controller_type" "controller_ps4" "enabled_branches" "beta, Default" } } } })";
  const auto choice = ChooseSteamInputConfig(appinfo);
  CHECK(choice && choice->published_file_id == 12 && choice->controller_type == "controller_ps4");
  // Only a beta, a Steam Controller or Switch config, or none at all: nothing.
  CHECK(!ChooseSteamInputConfig(R"("appinfo" { "config" { "steamcontrollerconfigdetails" {
      "21" { "controller_type" "controller_xboxone" "enabled_branches" "beta" }
      "22" { "controller_type" "controller_switch_pro" "enabled_branches" "default" } } } })"));
  CHECK(!ChooseSteamInputConfig(R"("appinfo" { "config" { "controller_support" "full" } })"));
  CHECK(!ChooseSteamInputConfig("not vdf {"));
  // A key that overflows 64 bits is skipped, not thrown on; the next entry is still taken.
  const auto next = ChooseSteamInputConfig(R"("appinfo" { "config" { "steamcontrollerconfigdetails" {
      "99999999999999999999" { "controller_type" "controller_xboxone" "enabled_branches" "default" }
      "31" { "controller_type" "controller_xboxone" "enabled_branches" "default" } } } })");
  CHECK(next && next->published_file_id == 31);
  // Every eligible one, best first.
  const auto all = SteamInputConfigChoices(kKamurocho);
  CHECK(all.size() == 2 && all[0].published_file_id == 2249297099ull && all[1].published_file_id == 2249299431ull);
  // A key that isn't a file ID is skipped.
  CHECK(!ChooseSteamInputConfig(R"("appinfo" { "config" { "steamcontrollerconfigdetails" {
      "x1" { "controller_type" "controller_xboxone" "enabled_branches" "default" } } } })"));
}

// One PublishedFileDetails message for a configuration file.
proto::Writer Details(std::uint64_t id, const std::string& url, std::uint64_t size, std::uint64_t result = 1) {
  proto::Writer details;
  details.AddVarint(1, result);
  details.AddVarint(2, id);
  details.AddVarint(5, 241100);
  details.AddString(7, "controller_configs/kamurocho_xboxone.vdf");
  details.AddVarint(8, size);
  details.AddString(10, url);
  details.AddFixed64(14, 9007199254740993ull);  // the UGC handle
  details.AddVarint(34, 12);
  return details;
}

std::vector<std::uint8_t> Reply(const std::vector<proto::Writer>& items) {
  proto::Writer reply;
  for (const auto& item : items) reply.AddMessage(1, item);
  return reply.bytes();
}

void TestParsesDetails() {
  const auto url = "https://cdn.steamusercontent.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  const auto request = PublishedFileDetailsRequest(2249297099ull);
  CHECK(!request.empty());
  const auto item = ParsePublishedFileDetails(Reply({Details(2249297099ull, url, 30)}), 2249297099ull);
  CHECK(item && item->file_url == url && item->file_size == 30 && item->manifest == 9007199254740993ull);
  // Another item's details, a failed result, or a damaged answer: none.
  CHECK(!ParsePublishedFileDetails(Reply({Details(5, url, 30)}), 2249297099ull));
  CHECK(!ParsePublishedFileDetails(Reply({Details(2249297099ull, url, 30, 9)}), 2249297099ull));
  CHECK(!ParsePublishedFileDetails({0x0a, 0x7f, 0x01}, 2249297099ull));
}

struct Fake {
  std::optional<std::string> appinfo = std::string(kKamurocho);
  std::string url;
  std::uint64_t size = 0;
  std::string ps4_url;  // the PS4 configuration's file, for when the Xbox One one can't be used
  std::uint64_t ps4_size = 0;
  CmError call_error = CmError::kNone;
  std::string body = kConfig;
  long status = 200;
  int appinfo_calls = 0;
  int detail_calls = 0;
  int http_calls = 0;
  std::string asked_method;
  std::string asked_url;

  SteamInputConfigFetch Fetch() {
    const SteamInputAppInfoFn info = [this](std::uint32_t app, const std::atomic<bool>&, std::string* detail) {
      ++appinfo_calls;
      CHECK(app == 1368430);
      if (!appinfo) *detail = "network";
      return appinfo;
    };
    const WorkshopSessionRunner run = [this](const auto& work) {
      const CmClient::ServiceCall call = [this](const std::string& method, const std::vector<std::uint8_t>&,
                                                std::vector<std::uint8_t>* reply, int* eresult) {
        ++detail_calls;
        asked_method = method;
        *eresult = 1;
        if (call_error != CmError::kNone) return call_error;
        *reply = Reply({Details(2249297099ull, url, size), Details(2249299431ull, ps4_url, ps4_size)});
        return CmError::kNone;
      };
      return work(call, 76561198000000000ull);
    };
    const LegacyWorkshopPerform perform = [this](const HttpRequest& request, const std::atomic<bool>&) {
      ++http_calls;
      asked_url = request.url;
      CHECK(request.max_response_bytes == kSteamInputConfigMaxBytes);
      HttpResponse response;
      response.status_code = status;
      response.body.assign(body.begin(), body.end());
      return response;
    };
    std::atomic<bool> cancel{false};
    return FetchSteamInputConfig(info, run, perform, 1368430, cancel);
  }
};

void TestDownloadsTheChosenConfig() {
  Fake fake;
  fake.url = "https://cdn.steamusercontent.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  fake.size = std::string(kConfig).size();
  const auto got = fake.Fetch();
  CHECK(got.outcome == SteamInputConfigOutcome::kFound);
  CHECK(got.text == kConfig);
  CHECK(got.choice.published_file_id == 2249297099ull && got.choice.controller_type == "controller_xboxone");
  CHECK(fake.asked_method == "PublishedFile.GetDetails#1");
  CHECK(fake.asked_url == fake.url);
}

void TestRefusesWhatDoesNotCheckOut() {
  // Other bytes than the URL's SHA-1, a wrong size: failed, asked again later.
  Fake tampered;
  tampered.url = "https://cdn.steamusercontent.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  tampered.size = std::string(kConfig).size();
  tampered.body = std::string(kConfig).replace(0, 1, "'");
  CHECK(tampered.Fetch().outcome == SteamInputConfigOutcome::kFailed);
  // A URL off Steam's user content servers, or a file larger than a configuration: Playden has none it can use.
  Fake elsewhere;
  elsewhere.url = "https://example.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  elsewhere.size = std::string(kConfig).size();
  CHECK(elsewhere.Fetch().outcome == SteamInputConfigOutcome::kNone);
  CHECK(elsewhere.http_calls == 0);
  // ...unless the next one (the PS4 configuration) can be: it is taken instead.
  Fake fallback;
  fallback.url = elsewhere.url;
  fallback.size = elsewhere.size;
  fallback.ps4_url = "https://cdn.steamusercontent.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  fallback.ps4_size = std::string(kConfig).size();
  const auto taken = fallback.Fetch();
  CHECK(taken.outcome == SteamInputConfigOutcome::kFound && taken.choice.controller_type == "controller_ps4");
  CHECK(fallback.detail_calls == 2 && fallback.asked_url == fallback.ps4_url);
  Fake large;
  large.url = "https://cdn.steamusercontent.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  large.size = kSteamInputConfigMaxBytes + 1;
  CHECK(large.Fetch().outcome == SteamInputConfigOutcome::kNone);
  CHECK(large.http_calls == 0);
  // A server error: failed.
  Fake refused;
  refused.url = "https://cdn.steamusercontent.com/ugc/9007199254740993/" + Sha1Hex(kConfig) + "/";
  refused.size = std::string(kConfig).size();
  refused.status = 503;
  const auto got = refused.Fetch();
  CHECK(got.outcome == SteamInputConfigOutcome::kFailed && got.detail == "http=503");
}

void TestStopsEarly() {
  // No appinfo (offline): failed, nothing else asked.
  Fake offline;
  offline.appinfo.reset();
  const auto got = offline.Fetch();
  CHECK(got.outcome == SteamInputConfigOutcome::kFailed && got.detail == "appinfo=network");
  CHECK(offline.detail_calls == 0 && offline.http_calls == 0);
  // An app with no configuration: none, without asking for details.
  Fake none;
  none.appinfo = std::string(R"("appinfo" { "config" { } })");
  CHECK(none.Fetch().outcome == SteamInputConfigOutcome::kNone);
  CHECK(none.detail_calls == 0);
  // A game that ships its own manifest: Steam names where it is, and that is the answer, whatever else it lists.
  Fake manifest;
  manifest.appinfo = std::string(R"("appinfo" { "config" { "steaminputmanifestpath" "steam_input/action_manifest_hl2.vdf"
      "steamcontrollerconfigdetails" { "11" { "controller_type" "controller_xboxone" "enabled_branches" "default" } } } })") + '\0';
  const auto named = manifest.Fetch();
  CHECK(named.outcome == SteamInputConfigOutcome::kNone && named.manifest_path == "steam_input/action_manifest_hl2.vdf");
  CHECK(manifest.detail_calls == 0 && manifest.http_calls == 0);
  CHECK(got.manifest_path.empty() && SteamInputManifestPath(kKamurocho).empty() && SteamInputManifestPath("not vdf {").empty());
  CHECK(SteamInputManifestPath("\"appinfo\" { \"config\" { \"steaminputmanifestpath\" \"two\nlines\" } }").empty());
  // The details call fails: failed.
  Fake cm;
  cm.call_error = CmError::kTimeout;
  CHECK(cm.Fetch().outcome == SteamInputConfigOutcome::kFailed);
  CHECK(cm.http_calls == 0);
}

}  // namespace

int main() {
  TestChoosesXboxOneOnDefaultBranch();
  TestSkipsConfigsOffTheDefaultBranch();
  TestParsesDetails();
  TestDownloadsTheChosenConfig();
  TestRefusesWhatDoesNotCheckOut();
  TestStopsEarly();
  if (failures) std::fprintf(stderr, "%d failure(s)\n", failures);
  return failures ? 1 : 0;
}
