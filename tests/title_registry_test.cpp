#include "platform/ps5/title_registry.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace playden::ps5;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
int main() {
  std::string response = R"({"status":0,"games":[]})";
  std::string mutation_response = R"({"status":0})";
  std::vector<std::string> requests;
  TitleRegistry registry([&](const std::string& route, const std::string& body) -> std::optional<std::string> {
    requests.push_back(route + " " + body); return route == "/api/v1/games" ? response : mutation_response;
  });
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kAbsent);
  response = R"({"status":0,"games":[{"title_id":"FAKE78000","installed":true,"managed":true,"source_available":true,"source_type":"folder","path":"/data/homebrew/FAKE78000"}]})";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kReady);
  response = R"({"status":0,"games":[{"title_id":"FAKE78000","installed":true,"managed":true,"source_available":true,"path":"/data/somebody-else"}]})";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kCollision);
  // The reason quotes ShadowMount's source type on one short line.
  response = R"({"status":0,"games":[{"title_id":"FAKE78000","installed":true,"managed":true,"source_available":true,"source_type":"image\nfake log line 0123456789abcdefghij","path":"/data/somebody-else"}]})";
  CHECK(registry.Query("FAKE78000").reason == "path:image?fake?log?line?0123456789ab");
  // A console full of games (#1408): every title Playden can make and 1000 other games, as ShadowMountPlus 1.7beta12
  // lists them. The answer is over 1 MiB and 65536 values, and is still read to its last entry.
  {
    std::string games;
    for (int number = 0; number < 2000; ++number) {
      char title[16];
      std::snprintf(title, sizeof(title), number < 1000 ? "PPSA%05d" : "FAKE%05d", number < 1000 ? 10000 + number : 77000 + number);
      const std::string id = title, path = "/data/homebrew/" + id;
      games += std::string(games.empty() ? "" : ",") + R"({"path":")" + path + R"(","runtime_path":")" + path +
          R"(","backport_path":"","source_type":"folder","image_type":"","platform":"ps4","title_id":")" + id +
          R"(","content_id":"UP9000-)" + id + R"(_00-PROSPEROWIN00001","title_name":"A game with a name of usual length",)"
          R"("version":"01.000.000","last_access_time":"2026-12-30 16:44:34.247","install_time":"2026-12-30 09:36:00.960",)"
          R"("icon_url":"/api/v1/games/icon?title_id=)" + id + R"(&size=thumb&v=3-e5f91e52ebd38aa5","app_db_size_bytes":17825792,)"
          R"("installed":true,"managed":true,"mounted":false,"image_backed":false,"source_available":true,"installed_pkg":false,)"
          R"("can_uninstall":true,"can_manage_source":true,"can_toggle_fakelib":false,"ignore_global_fakelib":false,)"
          R"("fakelib_enabled":true,"fakelib_mode":"full","fakelib_default_mode":"full","fakelib_mode_override":"default",)"
          R"("fakelib_effective_enabled":true,"patch_info_status":0,"has_patch":false,"dlc_info_status":0,"dlc_count":0})";
    }
    response = R"({"status":0,"games":[)" + games + "]}";
    CHECK(response.size() > 1024 * 1024);
    CHECK(registry.Query("FAKE78999").state == RegistrationState::kReady);
    response.insert(response.size() - 2, std::string(TitleRegistry::kMaxAnswerBytes, ' '));
    CHECK(registry.Query("FAKE78999").reason == "response-too-large");
    response = R"({"status":0,"games":[{"title_id":"FAKE78000","installed":true,"managed":true,"source_available":true,"path":"/data/somebody-else"}]})";
  }
  auto collisions_before = requests.size();
  CHECK(!registry.Register("FAKE78000").ok);
  CHECK(requests.size() == collisions_before + 1);
  response = "{}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kUnavailable);
  response = R"({"status":0,"games":[{"title_id":"FAKE78000","installed":false,"managed":true,"source_available":true,"source_type":"folder","path":"/data/homebrew/FAKE78000"}]})";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kPending);
  // ShadowMount keeps removed titles as unmanaged, unavailable tombstones.
  const std::string removed = R"({"title_id":"FAKE78000","installed":false,"managed":false,"mounted":false,"source_available":false,"source_type":"folder","runtime_path":"/data/homebrew/FAKE78000","path":"/data/homebrew/FAKE78000"})";
  response = "{\"status\":0,\"games\":[" + removed + "]}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kAbsent);
  CHECK(registry.Register("FAKE78000").ok);
  CHECK(requests[requests.size()-2] == "/api/v1/manual/add {\"path\":\"/data/homebrew/FAKE78000\"}");
  // Unregistered with its folder kept, before ShadowMount's next scan registers it again (#1001): pending, as
  // measured on the console. Mounted, installed, elsewhere or with a field missing, it is still a collision.
  const std::string unregistered = R"({"title_id":"FAKE78000","installed":false,"managed":false,"mounted":false,"source_available":true,"source_type":"folder","runtime_path":"/data/homebrew/FAKE78000","path":"/data/homebrew/FAKE78000"})";
  response = "{\"status\":0,\"games\":[" + unregistered + "]}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kPending);
  const auto pending_before = requests.size();
  CHECK(registry.Register("FAKE78000").ok && requests.size() == pending_before + 1);  // only the query: never submitted
  for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
           {"\"mounted\":false", "\"mounted\":true"}, {"\"installed\":false", "\"installed\":true"},
           {"\"runtime_path\":\"/data/homebrew/FAKE78000\"", "\"runtime_path\":\"/mnt/other\""},
           {"\"source_type\":\"folder\"", "\"source_type\":\"image\""}}) {
    auto other = unregistered;
    other.replace(other.find(from), from.size(), to);
    response = "{\"status\":0,\"games\":[" + other + "]}";
    CHECK(registry.Query("FAKE78000").state != RegistrationState::kPending);
  }
  auto partial = unregistered;
  partial.erase(partial.find("\"mounted\":false,"), std::string("\"mounted\":false,").size());
  response = "{\"status\":0,\"games\":[" + partial + "]}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kCollision);
  for (const auto* flag : {"installed", "managed", "mounted", "source_available"}) {
    auto live = removed;
    const std::string field = "\"" + std::string(flag) + "\":false";
    live.replace(live.find(field), field.size(), "\"" + std::string(flag) + "\":true");
    response = "{\"status\":0,\"games\":[" + live + "]}";
    CHECK(registry.Query("FAKE78000").state != RegistrationState::kAbsent);
    live = removed;
    live.erase(live.find(field), field.size() + 1);
    response = "{\"status\":0,\"games\":[" + live + "]}";
    CHECK(registry.Query("FAKE78000").state != RegistrationState::kAbsent);
    live = removed;
    live.replace(live.find(field), field.size(), "\"" + std::string(flag) + "\":0");
    response = "{\"status\":0,\"games\":[" + live + "]}";
    CHECK(registry.Query("FAKE78000").state != RegistrationState::kAbsent);
  }
  for (const auto* key : {"path", "runtime_path", "source_type"}) {
    auto foreign = removed;
    const auto value = foreign.find(":\"", foreign.find("\"" + std::string(key) + "\"")) + 2;
    foreign.replace(value, foreign.find('"', value) - value, "other");
    response = "{\"status\":0,\"games\":[" + foreign + "]}";
    CHECK(registry.Query("FAKE78000").state != RegistrationState::kAbsent);
  }
  auto incomplete = removed;
  incomplete.erase(incomplete.find("\"mounted\":false,"), std::string("\"mounted\":false,").size());
  response = "{\"status\":0,\"games\":[" + incomplete + "]}";
  CHECK(registry.Query("FAKE78000").state != RegistrationState::kAbsent);
  response = "{\"status\":0,\"games\":[" + removed + "," + removed + "]}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kCollision);
  response = R"({"status":0,"games":[]})";
  CHECK(registry.Register("FAKE78000").ok);
  CHECK(requests[requests.size()-2] == "/api/v1/manual/add {\"path\":\"/data/homebrew/FAKE78000\"}");
  CHECK(requests.back() == "/api/v1/scan {}");
  auto before = requests.size();
  CHECK(!registry.Register("FAKE77031").ok && !registry.Register("PPSA99995").ok);
  CHECK(requests.size() == before);
  mutation_response = R"({"status":16,"error":"busy"})";
  const auto busy = registry.Register("FAKE78000");
  CHECK(!busy.ok && busy.code == 16);
  mutation_response = R"({"status":0})";
  CHECK(registry.RemoveManualSource("FAKE78000").ok);
  CHECK(requests.back() == "/api/v1/manual/remove {\"path\":\"/data/homebrew/FAKE78000\"}");
  CHECK(registry.Unregister("FAKE78000").ok);
  CHECK(requests.back() == "/api/v1/games/uninstall {\"title_id\":\"FAKE78000\"}");
  CHECK(!registry.Unregister("FAKE77031").ok);
  // A title already pending its scan is never submitted again.
  response = R"({"status":0,"games":[{"title_id":"FAKE78000","installed":false,"managed":true,"source_available":true,"source_type":"folder","path":"/data/homebrew/FAKE78000"}]})";
  before = requests.size();
  const auto pending = registry.Register("FAKE78000");
  CHECK(pending.ok && pending.stage == "pending" && requests.size() == before + 1);
  response = R"({"status":0,"games":[]})";
  // No answer to the add: uncertain, not a failure to retry.
  bool answer_add = false, answer_scan = true;
  TitleRegistry flaky([&](const std::string& route, const std::string&) -> std::optional<std::string> {
    if (route == "/api/v1/games") return response;
    if (route == "/api/v1/manual/add") return answer_add ? std::optional<std::string>(R"({"status":0})") : std::nullopt;
    return answer_scan ? std::optional<std::string>(R"({"status":0})") : std::nullopt;
  });
  const auto unanswered = flaky.Register("FAKE78000");
  CHECK(!unanswered.ok && unanswered.stage == "uncertain");
  // A lost scan request after an accepted add still counts as submitted.
  answer_add = true; answer_scan = false;
  const auto deferred = flaky.Register("FAKE78000");
  CHECK(deferred.ok && deferred.stage == "scan-deferred");
  // Another source's malformed ID says nothing about this title; one in this title's folder does.
  response = R"({"status":0,"games":[{"title_id":"homebrew","path":"/data/homebrew/other"},{"title_id":"ABCD1234"}]})";
  auto odd = registry.Query("FAKE78000");
  CHECK(odd.state == RegistrationState::kUnavailable && odd.reason == "bad-title-id");
  response = R"({"status":0,"games":[{"title_id":"homebrew","path":"/data/homebrew/other"},{"path":"/mnt/usb0/x"}]})";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kAbsent);
  response = R"({"status":0,"games":[{"title_id":"fake78000","path":"/data/homebrew/FAKE78000"}]})";
  CHECK(registry.Query("FAKE78000").reason == "bad-title-id");
  // An odd entry elsewhere never hides a real collision, in either order.
  const std::string foreign_valid = R"({"title_id":"FAKE78000","installed":true,"managed":true,"source_available":true,"source_type":"folder","path":"/mnt/usb0/x"})";
  const std::string unrelated = R"({"title_id":"odd","path":"/data/homebrew/other"})";
  response = "{\"status\":0,\"games\":[" + unrelated + "," + foreign_valid + "]}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kCollision);
  response = "{\"status\":0,\"games\":[" + foreign_valid + "," + unrelated + "]}";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kCollision);
  response = R"({"status":0,"games":[{"title_id":"x","path":"/data/homebrew/other"},{"title_id":"FAKE78000","installed":true,"managed":true,"source_available":true,"source_type":"folder","path":"/data/homebrew/FAKE78000"}]})";
  CHECK(registry.Query("FAKE78000").state == RegistrationState::kReady);
  response = "{}";
  CHECK(registry.Query("FAKE78000").reason == "status");
  response = "not json";
  CHECK(registry.Query("FAKE78000").reason == "bad-json");
  TitleRegistry offline([](const auto&, const auto&) -> std::optional<std::string> { return {}; });
  CHECK(offline.Query("FAKE78000").state == RegistrationState::kUnavailable);
  CHECK(offline.Query("FAKE78000").reason == "no-response");
  CHECK(offline.DescribeVersion() == "shadowmount=unreachable");
  TitleRegistry versioned([&](const std::string& route, const std::string&) -> std::optional<std::string> {
    return route == "/api/v1/version" ? response : std::string("{}");
  });
  response = R"({"status":0,"api_version":1,"shadowmount_version":"1.7beta2","capabilities":["list_games"]})";
  CHECK(versioned.DescribeVersion() == "shadowmount=1.7beta2 api=1");
  response = R"({"status":0,"shadowmount_version":"1.7 beta\n5"})";
  CHECK(versioned.DescribeVersion() == "shadowmount=1.7?beta?5 api=unknown");
  response = R"({"status":2})";
  CHECK(versioned.DescribeVersion() == "shadowmount=bad-answer");
  response = "{\"status\":0,\"shadowmount_version\":\"" + std::string(100, 'v') + "\"}";
  CHECK(versioned.DescribeVersion() == "shadowmount=" + std::string(64, 'v') + " api=unknown");
  // Kraken Mount on ShadowMountPlus's port names only its own version.
  response = R"({"status":0,"api_version":1,"kraken_mount_version":"0.4.1","capabilities":["fakelib"]})";
  CHECK(versioned.DescribeVersion() == "kraken_mount=0.4.1 api=1");
  CHECK(!offline.Register("FAKE78000").ok);

  // Overlay off (Kraken Mount's games/fakelib): only for a game title of Playden's, and every answer is reported,
  // never acted on: ShadowMountPlus's refusal (1.7beta12, a title it doesn't list as a PS5 game), an older
  // ShadowMountPlus's unknown route, Kraken Mount's "not listed yet", no answer at all.
  requests.clear();
  mutation_response = R"({"status":0,"fakelib_mode":"disabled","saved":true})";
  CHECK(registry.TurnOverlayOff("FAKE78000").ok);
  CHECK(requests.size() == 1 && requests[0] == R"(/api/v1/games/fakelib {"title_id":"FAKE78000","mode":"disabled"})");
  mutation_response = R"({"status":22,"error":"fakelib settings are only available for PS5 games"})";
  const auto refused = registry.TurnOverlayOff("FAKE78000");
  CHECK(!refused.ok && refused.code == 22);
  mutation_response = R"({"status":2,"error":"unknown API route"})";
  const auto unknown = registry.TurnOverlayOff("FAKE78000");
  CHECK(!unknown.ok && unknown.code == 2);
  CHECK(!offline.TurnOverlayOff("FAKE78000").ok);
  requests.clear();
  CHECK(!registry.TurnOverlayOff("FAKE77031").ok && !registry.TurnOverlayOff("CUSA00001").ok && requests.empty());
  std::puts("title registry tests passed");
}
