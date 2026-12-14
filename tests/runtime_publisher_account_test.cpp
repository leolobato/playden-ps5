#include "runtime/publisher_account.h"
#include "platform/data_roots.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace fs = std::filesystem;
using namespace playden::runtime;

namespace {

std::string Read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream bytes;
  bytes << in.rdbuf();
  return bytes.str();
}

void Write(const fs::path& path, const std::string& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << bytes;
}

unsigned Mode(const fs::path& path) {
  struct stat info {};
  CHECK(::stat(path.c_str(), &info) == 0);
  return static_cast<unsigned>(info.st_mode & 0777);
}

// A made-up publisher's account spec, as its stage manifest would declare it.
PublisherAccountSpec Spec() {
  PublisherAccountSpec spec;
  spec.name = "Example";
  spec.display_fields = {"name", "Name"};
  spec.stage_fields = {"token", "Token"};
  spec.stage_min = 8;
  spec.stage_max = 32;
  spec.max_bytes = 512;
  return spec;
}

const std::string kToken = "QUJDREVGR0hJSktM+/0=";

}  // namespace

int main() {
  const auto root = fs::temp_directory_path() / ("playden-publisher-account-" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root);  // the state folder itself is created on the first save
  const auto state = (root / "state").string();
  const auto spec = Spec();
  const auto file = root / "state" / "publisher-account-rockstar.v1";
  CHECK(PublisherAccountFileName(Publisher::kRockstar) == "publisher-account-rockstar.v1");
  CHECK(std::string(PublisherSlug(Publisher::kRockstar)) == "rockstar");

  // Nothing stored: signed out, no stage value, sign-out and expiry are no-ops.
  std::string reason, display, value;
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedOut);
  CHECK(!PublisherStageValue(state, Publisher::kRockstar, spec, &value, &reason) && value.empty());
  CHECK(MarkPublisherAccountExpired(state, Publisher::kRockstar, &reason) && !fs::exists(file));

  // Accepted: stored whole and privately; the second display field and stage field count too.
  const std::string blob = R"({"Name":"Player \"One\"","token":")" + kToken + R"(","extra":{"n":[1,2]}})";
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, blob, spec, 1760000000, &display, &reason));
  CHECK(display == "Player \"One\"");
  CHECK(Mode(file) == 0600);
  // Owner-only on the console's open tree too, and kept so by the self-heal.
  for (const auto publisher : kPublishers)
    CHECK(playden::platform::data_roots::IsSecretFile(PublisherAccountFileName(publisher)));
  CHECK(Read(file) == R"({"version":1,"obtained_at":1760000000,"state":"signed_in","display":"Player \"One\"","blob":)" +
                          blob + "}");
  CHECK(!fs::exists(file.string() + ".tmp"));
  auto account = LoadPublisherAccount(state, Publisher::kRockstar);
  CHECK(account.state == PublisherAccountState::kSignedIn && account.display == "Player \"One\"");
  CHECK(account.obtained_at == 1760000000);
  CHECK(PublisherStageValue(state, Publisher::kRockstar, spec, &value, &reason) && value == kToken);

  // A later sign-in replaces it; no display field leaves the name empty.
  const std::string second = R"({"Token":"ZXhhbXBsZTI="})";
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, second, spec, 1760000100, &display, &reason));
  CHECK(display.empty() && LoadPublisherAccount(state, Publisher::kRockstar).obtained_at == 1760000100);
  CHECK(PublisherStageValue(state, Publisher::kRockstar, spec, &value, &reason) && value == "ZXhhbXBsZTI=");
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, blob, spec, 1760000000, &display, &reason));

  // Refused shapes leave the stored account alone.
  const auto stored = Read(file);
  const auto refused = [&](const std::string& candidate) {
    reason.clear();
    const bool ok = AcceptPublisherCredential(state, Publisher::kRockstar, candidate, spec, 1, &display, &reason);
    CHECK(Read(file) == stored);
    return !ok && !reason.empty();
  };
  CHECK(refused(""));
  CHECK(refused("[\"" + kToken + "\"]"));                                       // not an object
  CHECK(refused("\"" + kToken + "\""));                                         // not an object
  CHECK(refused("{\"token\":\"" + kToken + "\""));                              // not JSON
  CHECK(refused(R"({"token":{"value":")" + kToken + R"("}})"));                 // JSON in the stage field
  CHECK(refused(R"({"token":"{\"value\":\")" + kToken + R"(\"}"})"));           // JSON text in the stage field
  CHECK(refused(R"({"token":"QUJD"})"));                                        // too short
  CHECK(refused(R"({"token":")" + std::string(33, 'A') + "\"}"));               // too long
  CHECK(refused(R"({"token":"QUJDREVG-_x"})"));                                 // base64url, not base64
  CHECK(refused(R"({"token":"QUJDREVGR0hJ SktM"})"));                           // a space
  CHECK(refused(R"({"other":")" + kToken + "\"}"));                             // no stage field
  CHECK(refused(R"({"token":")" + kToken + R"(","token":"AAAAAAAAAA"})"));      // repeated key
  CHECK(refused(R"({"token":")" + kToken + R"(","name":"a\nb"})"));             // display with a line break
  CHECK(refused(R"({"token":")" + kToken + R"(","name":")" + std::string(129, 'n') + "\"}"));
  CHECK(refused(R"({"token":")" + kToken + R"(","pad":")" + std::string(512, 'p') + "\"}"));  // over max_bytes
  // The first present string wins: a non-string first field falls through to the next.
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, R"({"token":7,"Token":")" + kToken + "\"}", spec, 5,
                                  &display, &reason));
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, blob, spec, 1760000000, &display, &reason));

  // A stage value the current spec no longer accepts is not handed out.
  auto narrower = spec;
  narrower.stage_max = 10;
  value.clear();
  CHECK(!PublisherStageValue(state, Publisher::kRockstar, narrower, &value, &reason) && value.empty());

  // Expired: the name and sign-in time stay, the blob goes.
  CHECK(MarkPublisherAccountExpired(state, Publisher::kRockstar, &reason));
  CHECK(Mode(file) == 0600);
  CHECK(Read(file) == R"({"version":1,"state":"expired","display":"Player \"One\"","obtained_at":1760000000})");
  CHECK(Read(file).find(kToken) == std::string::npos);
  account = LoadPublisherAccount(state, Publisher::kRockstar);
  CHECK(account.state == PublisherAccountState::kExpired && account.display == "Player \"One\"");
  CHECK(account.obtained_at == 1760000000);
  CHECK(!PublisherStageValue(state, Publisher::kRockstar, spec, &value, &reason));
  CHECK(MarkPublisherAccountExpired(state, Publisher::kRockstar, &reason));

  // Sign-out deletes it; twice is fine.
  CHECK(SignOutPublisherAccount(state, Publisher::kRockstar, &reason) && !fs::exists(file));
  CHECK(SignOutPublisherAccount(state, Publisher::kRockstar, &reason));

  // A damaged file reads as signed out.
  Write(file, "{\"version\":1,\"state\":\"signed_in\",\"display\":\"x\",\"obtained_at\":1}");  // no blob
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedOut);
  Write(file, "{\"version\":2,\"state\":\"expired\",\"display\":\"x\",\"obtained_at\":1}");
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedOut);
  Write(file, "not json");
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedOut);

  // The status a session leaves behind.
  const auto title = root / "game" / "Title";
  fs::create_directories(title);
  PublisherStatusSpec status{".examplepub/status", "state=stale"};
  bool expired = true;
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, blob, spec, 1760000000, &display, &reason));
  // Missing: no change.
  CHECK(ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), status, &expired, &reason));
  CHECK(!expired && LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
  // Another status: no change, the file is removed.
  Write(title / ".examplepub/status", "state=ok\n");
  CHECK(ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), status, &expired, &reason));
  CHECK(!expired && !fs::exists(title / ".examplepub/status"));
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
  // The expired status, with spaces and line ends around it: expired, the file is removed.
  Write(title / ".examplepub/status", "  state=stale\r\n");
  CHECK(ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), status, &expired, &reason));
  CHECK(expired && !fs::exists(title / ".examplepub/status"));
  account = LoadPublisherAccount(state, Publisher::kRockstar);
  CHECK(account.state == PublisherAccountState::kExpired && account.display == "Player \"One\"");
  // Links are not followed, neither for the file nor for its folder.
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, blob, spec, 1760000000, &display, &reason));
  Write(root / "elsewhere/status", "state=stale");
  fs::create_symlink(root / "elsewhere/status", title / ".examplepub/status");
  CHECK(!ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), status, &expired, &reason));
  CHECK(!expired && LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
  fs::remove_all(title / ".examplepub");
  fs::create_directory_symlink(root / "elsewhere", title / ".examplepub");
  CHECK(!ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), status, &expired, &reason));
  CHECK(!expired && fs::exists(root / "elsewhere/status"));
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
  // The status of a start without any sign-in: said, the account stays, the file is removed.
  fs::remove_all(title / ".examplepub");
  PublisherStatusSpec with_missing{".examplepub/status", "state=stale", "state=none"};
  bool missing = false;
  Write(title / ".examplepub/status", "state=none\n");
  CHECK(ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), with_missing, &expired, &reason, &missing));
  CHECK(missing && !expired && !fs::exists(title / ".examplepub/status"));
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
  // Without the manifest declaring it, the same content is just another status.
  Write(title / ".examplepub/status", "state=none\n");
  CHECK(ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), status, &expired, &reason, &missing));
  CHECK(!missing && !expired && !fs::exists(title / ".examplepub/status"));
  // An unsafe path is refused.
  PublisherStatusSpec unsafe{"../status", "state=stale"};
  CHECK(!ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), unsafe, &expired, &reason));

  // Read and remove apart (Playden renews a refused sign-in before it marks it expired): reading changes
  // nothing; the refused verdict; the detail file's first line, kept to safe characters and cut to 160.
  {
    PublisherStatusSpec full{".examplepub/status", "state=stale", "state=none", "state=denied", ".examplepub/detail"};
    PublisherSessionStatus session;
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(session.verdict == PublisherSessionVerdict::kNone && session.detail.empty());
    Write(title / ".examplepub/status", " state=stale\n");
    Write(title / ".examplepub/detail", "call=Create<b>Ticket http=200 code=\"Auth\"\tFailed \nsecond line\n");
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(session.verdict == PublisherSessionVerdict::kExpired);
    CHECK(session.detail == "call=CreatebTicket http=200 error=AuthFailed");
    CHECK(fs::exists(title / ".examplepub/status") && fs::exists(title / ".examplepub/detail"));
    CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
    CHECK(RemovePublisherSessionStatus(title.string(), full, &reason));
    CHECK(!fs::exists(title / ".examplepub/status") && !fs::exists(title / ".examplepub/detail"));
    CHECK(RemovePublisherSessionStatus(title.string(), full, &reason));  // nothing left is success
    Write(title / ".examplepub/status", "state=denied\n");
    Write(title / ".examplepub/detail", std::string(400, 'x'));
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(session.verdict == PublisherSessionVerdict::kRefused && session.detail == std::string(160, 'x'));
    // Only a code= key is renamed.
    Write(title / ".examplepub/detail", "code=NotAllowed.TitleAccessToken call=Get http=200 xcode=1\n");
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(session.detail == "error=NotAllowed.TitleAccessToken call=Get http=200 xcode=1");
    // #1275: the title isn't on the Rockstar account only when GetTitleLaunchData answered NotAllowed.TitleAccessToken.
    CHECK(!PublisherTitleNotActivated(session));
    Write(title / ".examplepub/detail", "call=GetTitleLaunchData http=200 code=NotAllowed.TitleAccessToken\n");
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(PublisherTitleNotActivated(session));
    Write(title / ".examplepub/detail", "call=GetTitleLaunchDataX http=200 code=NotAllowed.TitleAccessToken\n");
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(!PublisherTitleNotActivated(session));
    Write(title / ".examplepub/detail", "call=GetTitleLaunchData http=200 code=NotAllowed.Title\n");
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(!PublisherTitleNotActivated(session));
    {
      PublisherSessionStatus expired_session = session;
      expired_session.verdict = PublisherSessionVerdict::kExpired;
      expired_session.detail = "call=GetTitleLaunchData http=200 error=NotAllowed.TitleAccessToken";
      CHECK(!PublisherTitleNotActivated(expired_session));
    }
    // Without "refused" in the manifest it is just another status; Apply leaves the account and removes both.
    CHECK(ReadPublisherSessionStatus(title.string(), status, &session, &reason));
    CHECK(session.verdict == PublisherSessionVerdict::kNone && session.detail.empty());
    CHECK(ApplyPublisherSessionStatus(state, Publisher::kRockstar, title.string(), full, &expired, &reason));
    CHECK(!expired && !fs::exists(title / ".examplepub/status") && !fs::exists(title / ".examplepub/detail"));
    CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kSignedIn);
    // A linked detail file is not followed: the verdict still counts, without a detail.
    Write(title / ".examplepub/status", "state=denied\n");
    Write(root / "elsewhere/detail", "call=Secret\n");
    fs::create_symlink(root / "elsewhere/detail", title / ".examplepub/detail");
    CHECK(ReadPublisherSessionStatus(title.string(), full, &session, &reason));
    CHECK(session.verdict == PublisherSessionVerdict::kRefused && session.detail.empty());
    CHECK(RemovePublisherSessionStatus(title.string(), full, &reason));
    CHECK(fs::exists(root / "elsewhere/detail"));
  }

  // Refresh: a made-up recipe renewing the token from a cookie pair kept in the sign-in.
  PublisherRefreshSpec recipe;
  recipe.url = "https://accounts.example.test/renew?device=%7B%7D";
  recipe.headers = {{"X-Kind", "renew"}};
  recipe.cookies = {{"Access", "Session.Access"}, {"Renew", "Session.Renew"}};
  recipe.fields = {"token", "Ticket"};
  recipe.ok_field = "ok";
  recipe.expired_statuses = {401, 403};
  recipe.every_hours = 20;
  const std::string kRenewed = "UkVORVdFRFRPS0VO";
  const std::string session_blob = R"({"Name":"Player","token":")" + kToken +
                                   R"(","Session":{"Access":"aaa","Renew":"bbb"},"keep":[1,{"x":true}],"n":1.50})";
  const auto sign_in = [&](std::uint64_t at) {
    CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, session_blob, spec, at, &display, &reason));
  };
  // What the server answers, and what the transport saw.
  PublisherRefreshRequest seen;
  int calls = 0;
  PublisherRefreshAnswer next;
  const auto transport = [&](const PublisherRefreshRequest& request) {
    ++calls;
    seen = request;
    return next;
  };
  const auto good_answer = [&] {
    PublisherRefreshAnswer answer;
    answer.reached = true;
    answer.status = 200;
    answer.headers = {{"Content-Type", "application/json"},
                      {"Set-Cookie", "Access=ccc; expires=Sun, 22-Nov-2026 20:00:00 GMT; secure"},
                      {"set-cookie", "Renew=ddd; path=/; SameSite=Strict"},
                      {"Set-Cookie", "Other=zzz"}};
    answer.body = R"({"ok":true,"token":")" + kRenewed + R"(","Ticket":"t-1","other":"x"})";
    return answer;
  };
  const auto refresh = [&](std::uint64_t now) {
    return RefreshPublisherAccount(state, Publisher::kRockstar, spec, recipe, transport, now);
  };

  // Renewed: the request carries the recipe's headers and the cookies; the answer's recipe fields and the
  // renewed cookies replace the old ones, everything else stays as it was (numbers keep their text).
  sign_in(1760001000);
  next = good_answer();
  auto outcome = refresh(1760002000);
  CHECK(outcome.result == PublisherRefreshResult::kRefreshed && outcome.status == 200 && calls == 1);
  CHECK(std::string(PublisherRefreshResultName(outcome.result)) == "refreshed");
  CHECK(seen.url == recipe.url);
  CHECK(seen.headers.size() == 2 && seen.headers[0] == std::make_pair(std::string("X-Kind"), std::string("renew")));
  CHECK(seen.headers[1].first == "Cookie" && seen.headers[1].second == "Access=aaa; Renew=bbb");
  CHECK(Read(file) == R"({"version":1,"obtained_at":1760001000,"refreshed_at":1760002000,"state":"signed_in",)"
                      R"("display":"Player","blob":{"Name":"Player","token":")" + kRenewed +
                          R"(","Session":{"Access":"ccc","Renew":"ddd"},"keep":[1,{"x":true}],"n":1.50,"Ticket":"t-1"}})");
  CHECK(Mode(file) == 0600);
  account = LoadPublisherAccount(state, Publisher::kRockstar);
  CHECK(account.state == PublisherAccountState::kSignedIn && account.display == "Player");
  CHECK(account.obtained_at == 1760001000 && account.renewed_at == 1760002000 && account.refreshed);
  CHECK(PublisherStageValue(state, Publisher::kRockstar, spec, &value, &reason) && value == kRenewed);
  // The next refresh sends the renewed pair.
  next = good_answer();
  CHECK(refresh(1760003000).result == PublisherRefreshResult::kRefreshed);
  CHECK(seen.headers[1].second == "Access=ccc; Renew=ddd");
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).renewed_at == 1760003000);

  // A sign-in that was never renewed reports its sign-in time.
  sign_in(1760004000);
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).renewed_at == 1760004000);
  const auto unrenewed = Read(file);
  // Failures change nothing: no answer, another status, a refusal in the answer, a cookie not renewed,
  // a token Playden can't use, an answer that isn't JSON.
  next = PublisherRefreshAnswer{};
  outcome = refresh(1760005000);
  CHECK(outcome.result == PublisherRefreshResult::kFailed && Read(file) == unrenewed);
  next = good_answer();
  next.status = 500;
  CHECK(refresh(1760005000).result == PublisherRefreshResult::kFailed && Read(file) == unrenewed);
  next = good_answer();
  next.body = R"({"ok":false,"token":")" + kRenewed + R"("})";
  CHECK(refresh(1760005000).result == PublisherRefreshResult::kFailed && Read(file) == unrenewed);
  next = good_answer();
  next.headers.erase(next.headers.begin() + 2);  // Renew isn't set again
  outcome = refresh(1760005000);
  CHECK(outcome.result == PublisherRefreshResult::kFailed && outcome.reason.find("Renew") != std::string::npos);
  CHECK(Read(file) == unrenewed);
  next = good_answer();
  next.headers[1].second = "Access=bad value; secure";  // a space: not a value Playden keeps
  CHECK(refresh(1760005000).result == PublisherRefreshResult::kFailed && Read(file) == unrenewed);
  next = good_answer();
  next.body = R"({"ok":true,"token":"short"})";
  CHECK(refresh(1760005000).result == PublisherRefreshResult::kFailed && Read(file) == unrenewed);
  next = good_answer();
  next.body = "<html>busy</html>";
  CHECK(refresh(1760005000).result == PublisherRefreshResult::kFailed && Read(file) == unrenewed);
  // Nothing in the outcome holds a secret.
  CHECK(outcome.reason.find("aaa") == std::string::npos && outcome.reason.find(kRenewed) == std::string::npos);

  // A sign-in in the meantime wins: the refresh doesn't write over it.
  next = good_answer();
  const auto racing = [&](const PublisherRefreshRequest&) {
    sign_in(1760006000);
    return good_answer();
  };
  outcome = RefreshPublisherAccount(state, Publisher::kRockstar, spec, recipe, racing, 1760007000);
  CHECK(outcome.result == PublisherRefreshResult::kFailed);
  account = LoadPublisherAccount(state, Publisher::kRockstar);
  CHECK(account.obtained_at == 1760006000 && account.renewed_at == 1760006000 && !account.refreshed);
  CHECK(PublisherStageValue(state, Publisher::kRockstar, spec, &value, &reason) && value == kToken);

  // An expired status: the account becomes Expired.
  next = good_answer();
  next.status = 403;
  next.body = "{}";
  outcome = refresh(1760008000);
  CHECK(outcome.result == PublisherRefreshResult::kExpired && outcome.status == 403);
  CHECK(LoadPublisherAccount(state, Publisher::kRockstar).state == PublisherAccountState::kExpired);
  // Not signed in: nothing is sent.
  calls = 0;
  CHECK(refresh(1760009000).result == PublisherRefreshResult::kSignedOut && calls == 0);
  // A sign-in without the cookies (a pasted one) is not refreshable: nothing is sent.
  CHECK(AcceptPublisherCredential(state, Publisher::kRockstar, blob, spec, 1760010000, &display, &reason));
  CHECK(refresh(1760011000).result == PublisherRefreshResult::kNotRefreshable && calls == 0);

  // Token charset (JWT / base64url) + POST form refresh (as EA uses).
  {
    PublisherAccountSpec ea_spec;
    ea_spec.name = "EA";
    ea_spec.display_fields = {"display_name"};
    ea_spec.stage_fields = {"access_token"};
    ea_spec.stage_extra_fields = {"refresh_token"};
    ea_spec.stage_charset = StageCharset::kToken;
    ea_spec.stage_min = 8;
    ea_spec.stage_max = 128;
    ea_spec.max_bytes = 1024;

    const std::string kJwt1 = "eyJhbGciOiJFUzI1NiJ9.eyJzdWIiOiIxMjMifQ.sig_1-abc";
    const std::string kJwt2 = "eyJhbGciOiJFUzI1NiJ9.eyJzdWIiOiIxMjMifQ.sig_2-xyz";
    const std::string ea_blob =
        R"({"display_name":"Pilot","access_token":")" + kJwt1 + R"(","refresh_token":"rt+a/b=1"})";
    CHECK(AcceptPublisherCredential(state, Publisher::kEA, ea_blob, ea_spec, 1760020000, &display, &reason));
    CHECK(display == "Pilot");
    CHECK(PublisherStageValue(state, Publisher::kEA, ea_spec, &value, &reason) && value == kJwt1 + "\nrt+a/b=1");
    // Spaces still refused even under token charset.
    CHECK(!AcceptPublisherCredential(state, Publisher::kEA,
                                     R"({"access_token":"eyJ bad.token.here"})", ea_spec, 1760020001, &display, &reason));

    PublisherRefreshSpec ea_refresh;
    ea_refresh.url = "https://accounts.example.test/connect/token";
    ea_refresh.form = {{"grant_type", "refresh_token"}, {"client_id", "JUNO_PC_CLIENT"}};
    ea_refresh.form_fields = {{"refresh_token", "refresh_token"}};
    ea_refresh.fields = {"access_token", "refresh_token"};
    ea_refresh.expired_statuses = {400, 401};
    ea_refresh.every_hours = 24;

    PublisherRefreshRequest ea_seen;
    const auto ea_transport = [&](const PublisherRefreshRequest& request) {
      ea_seen = request;
      PublisherRefreshAnswer answer;
      answer.reached = true;
      answer.status = 200;
      answer.body = R"({"access_token":")" + kJwt2 + R"(","refresh_token":"rt_new_2"})";
      return answer;
    };
    const auto ea_outcome =
        RefreshPublisherAccount(state, Publisher::kEA, ea_spec, ea_refresh, ea_transport, 1760021000);
    CHECK(ea_outcome.result == PublisherRefreshResult::kRefreshed && ea_outcome.status == 200);
    CHECK(ea_seen.body == "grant_type=refresh_token&client_id=JUNO_PC_CLIENT&refresh_token=rt%2Ba%2Fb%3D1");
    CHECK(std::any_of(ea_seen.headers.begin(), ea_seen.headers.end(), [](const auto& h) {
      return h.first == "Content-Type" && h.second == "application/x-www-form-urlencoded";
    }));
    CHECK(PublisherStageValue(state, Publisher::kEA, ea_spec, &value, &reason) && value == kJwt2 + "\nrt_new_2");

    // Missing form_fields value is kNotRefreshable without sending.
    CHECK(AcceptPublisherCredential(state, Publisher::kEA, R"({"access_token":")" + kJwt1 + R"("})", ea_spec,
                                    1760022000, &display, &reason));
    int ea_calls = 0;
    const auto no_call = [&](const PublisherRefreshRequest&) {
      ++ea_calls;
      return PublisherRefreshAnswer{};
    };
    CHECK(RefreshPublisherAccount(state, Publisher::kEA, ea_spec, ea_refresh, no_call, 1760022100).result ==
              PublisherRefreshResult::kNotRefreshable &&
          ea_calls == 0);
    CHECK(SignOutPublisherAccount(state, Publisher::kEA, &reason));
  }

  // The untested notice the player went past, per game: kept apart from the account, so signing out keeps it.
  {
    const auto seen = root / "state" / "publisher-untested-rockstar.v1";
    CHECK(PublisherUntestedFileName(Publisher::kRockstar) == "publisher-untested-rockstar.v1");
    CHECK(!PublisherUntestedNoticeSeen(state, Publisher::kRockstar, 110800));
    CHECK(NotePublisherUntestedNoticeSeen(state, Publisher::kRockstar, 110800, &reason));
    CHECK(NotePublisherUntestedNoticeSeen(state, Publisher::kRockstar, 12200, &reason));
    CHECK(NotePublisherUntestedNoticeSeen(state, Publisher::kRockstar, 110800, &reason));  // once is enough
    CHECK(Read(seen) == "12200\n110800\n");
    CHECK(PublisherUntestedNoticeSeen(state, Publisher::kRockstar, 110800) &&
          PublisherUntestedNoticeSeen(state, Publisher::kRockstar, 12200));
    CHECK(!PublisherUntestedNoticeSeen(state, Publisher::kRockstar, 204100));
    CHECK(SignOutPublisherAccount(state, Publisher::kRockstar, &reason));
    CHECK(PublisherUntestedNoticeSeen(state, Publisher::kRockstar, 110800));
    // A damaged file holds nothing: the notice shows again, and the next note starts it over.
    for (const char* damaged : {"110800\nabc\n", "0110800\n", "99999999999\n", "110800\n\n", "110800 \n"}) {
      Write(seen, damaged);
      CHECK(!PublisherUntestedNoticeSeen(state, Publisher::kRockstar, 110800));
    }
    CHECK(NotePublisherUntestedNoticeSeen(state, Publisher::kRockstar, 204100, &reason));
    CHECK(Read(seen) == "204100\n");
  }

  // 1-step GET header exchange (Ubisoft-style SSO id in a header -> session JSON).
  {
    PublisherAccountSpec hdr_spec;
    hdr_spec.name = "Example";
    hdr_spec.display_fields = {"nameOnPlatform"};
    hdr_spec.stage_fields = {"ticket"};
    hdr_spec.stage_extra_fields = {"sessionId"};
    hdr_spec.stage_charset = StageCharset::kToken;
    hdr_spec.stage_min = 10;
    hdr_spec.stage_max = 256;
    hdr_spec.max_bytes = 4096;
    PublisherSignInExchangeSpec hx;
    hx.token_field = "connectSsoId";
    hx.token_url = "https://example.invalid/sso/refresh";
    hx.token_header = "Ubi-SsoId";
    hx.token_headers = {{"Ubi-AppId", "app-1"}, {"Accept", "application/json"}};
    hx.fields = {"ticket", "sessionId", "nameOnPlatform"};
    int calls = 0;
    std::string seen_url, seen_body, seen_sso, seen_app;
    auto transport = [&](const PublisherRefreshRequest& req) {
      ++calls;
      seen_url = req.url;
      seen_body = req.body;
      for (const auto& [k, v] : req.headers) {
        if (k == "Ubi-SsoId") seen_sso = v;
        if (k == "Ubi-AppId") seen_app = v;
      }
      PublisherRefreshAnswer ans;
      ans.reached = true;
      ans.status = 200;
      ans.body = R"({"ticket":"ticket_value_123456","sessionId":"sess-uuid-9999","nameOnPlatform":"Eivor"})";
      return ans;
    };
    const auto out = ExchangePublisherSignIn(R"({"connectSsoId":"sso-token-abcdef123456"})", hx, hdr_spec, transport);
    CHECK(out.ok && calls == 1 && seen_url == hx.token_url && seen_body.empty() &&
          seen_sso == "sso-token-abcdef123456" && seen_app == "app-1");
    std::string display;
    CHECK(AcceptPublisherCredential(state, Publisher::kUbisoft, out.blob, hdr_spec, 1760022200, &display, &reason));
    CHECK(display == "Eivor");
    std::string staged;
    CHECK(PublisherStageValue(state, Publisher::kUbisoft, hdr_spec, &staged, &reason));
    CHECK(staged == "ticket_value_123456\nsess-uuid-9999");
    CHECK(SignOutPublisherAccount(state, Publisher::kUbisoft, &reason));
  }

  // 1-step POST JSON header exchange (token_prefix + token_json_body) + header_fields/json_body refresh.
  {
    PublisherAccountSpec hdr_spec;
    hdr_spec.name = "Example";
    hdr_spec.display_fields = {"nameOnPlatform"};
    hdr_spec.stage_fields = {"ticket"};
    hdr_spec.stage_extra_fields = {"sessionId"};
    hdr_spec.stage_charset = StageCharset::kToken;
    hdr_spec.stage_min = 10;
    hdr_spec.stage_max = 256;
    hdr_spec.max_bytes = 4096;

    PublisherSignInExchangeSpec px;
    px.token_field = "basicAuth";
    px.token_url = "https://example.invalid/v3/profiles/sessions";
    px.token_header = "Authorization";
    px.token_prefix = "Basic ";
    px.token_headers = {{"X-App-Id", "app-1"}, {"Accept", "application/json"}};
    px.token_json_body = R"({"rememberMe":true})";
    px.fields = {"ticket", "sessionId", "rememberMeTicket", "nameOnPlatform"};

    std::string seen_auth, seen_ct, seen_body;
    auto transport = [&](const PublisherRefreshRequest& req) {
      seen_body = req.body;
      seen_auth.clear();
      seen_ct.clear();
      for (const auto& [k, v] : req.headers) {
        if (k == "Authorization") seen_auth = v;
        if (k == "Content-Type") seen_ct = v;
      }
      PublisherRefreshAnswer ans;
      ans.reached = true;
      ans.status = 200;
      ans.body = R"({"ticket":"ticket_initial_12345","sessionId":"sess-1","rememberMeTicket":"rm_tok_1","nameOnPlatform":"Eivor"})";
      return ans;
    };
    const auto out = ExchangePublisherSignIn(R"({"basicAuth":"dXNlcjpwYXNzd29yZDEyMzQ="})", px, hdr_spec, transport);
    CHECK(out.ok && seen_auth == "Basic dXNlcjpwYXNzd29yZDEyMzQ=" && seen_ct == "application/json" &&
          seen_body == R"({"rememberMe":true})");
    std::string display;
    CHECK(AcceptPublisherCredential(state, Publisher::kUbisoft, out.blob, hdr_spec, 1760022200, &display, &reason));
    CHECK(display == "Eivor");

    // Refresh using header_fields + json_body.
    PublisherRefreshSpec ref;
    ref.url = "https://example.invalid/v3/profiles/sessions";
    ref.headers = {{"X-App-Id", "app-1"}};
    ref.header_fields = {{"Authorization", "rememberMeTicket", "rm_v1 t="}};
    ref.json_body = R"({"rememberMe":true})";
    ref.fields = {"ticket", "sessionId", "rememberMeTicket"};
    ref.expired_statuses = {401, 403};
    ref.every_hours = 2;
    ref.before_launch_minutes = 90;

    auto refresh_transport = [&](const PublisherRefreshRequest& req) {
      seen_body = req.body;
      seen_auth.clear();
      seen_ct.clear();
      for (const auto& [k, v] : req.headers) {
        if (k == "Authorization") seen_auth = v;
        if (k == "Content-Type") seen_ct = v;
      }
      PublisherRefreshAnswer ans;
      ans.reached = true;
      ans.status = 200;
      ans.body = R"({"ticket":"ticket_renewed_67890","sessionId":"sess-2","rememberMeTicket":"rm_tok_2"})";
      return ans;
    };
    const auto refreshed =
        RefreshPublisherAccount(state, Publisher::kUbisoft, hdr_spec, ref, refresh_transport, 1760029400);
    CHECK(refreshed.result == PublisherRefreshResult::kRefreshed && seen_auth == "rm_v1 t=rm_tok_1" &&
          seen_ct == "application/json" && seen_body == R"({"rememberMe":true})");
    std::string staged;
    CHECK(PublisherStageValue(state, Publisher::kUbisoft, hdr_spec, &staged, &reason));
    CHECK(staged == "ticket_renewed_67890\nsess-2");
    CHECK(SignOutPublisherAccount(state, Publisher::kUbisoft, &reason));
  }

  fs::remove_all(root);
  return 0;
}
