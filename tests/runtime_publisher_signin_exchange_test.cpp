// SPDX-License-Identifier: GPL-3.0-or-later
// The phone sign-in exchange of a publisher pack (stage.json signin.exchange): the manifest section, reading the
// paste, the two calls, the account name, and what reaches the log and the player.
#include "runtime/publisher_account.h"
#include "runtime/publisher_manifest.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

using namespace playden::runtime;

namespace {

std::string Replace(std::string text, const std::string& from, const std::string& to) {
  const auto at = text.find(from);
  CHECK(at != std::string::npos);
  return text.replace(at, from.size(), to);
}

// A made-up publisher shaped like EA's pack.
const std::string kExchange = R"("exchange": {
      "token_field": "access_token",
      "auth_url": "https://accounts.example.test/connect/auth",
      "auth_form": {"client_id": "DESKTOP", "response_type": "code", "redirect_uri": "app:///done.html"},
      "token_url": "https://accounts.example.test/connect/token",
      "token_form": {"grant_type": "authorization_code", "client_id": "DESKTOP", "client_secret": "s3cr+t",
                     "redirect_uri": "app:///done.html"},
      "fields": ["access_token", "refresh_token"],
      "display": {"url": "https://gateway.example.test/me/personas", "headers": {"X-Expand-Results": "true"},
                  "list": "personas.persona", "where": {"namespaceName": "ea_id"}, "field": "displayName"}
    })";

std::string Manifest(const std::string& signin) {
  return R"({"version":1,
    "account":{"name":"Example","display_fields":["display_name","displayName"],"stage_fields":["access_token","accessToken"],
               "stage_extra_fields":["refresh_token","refreshToken"],
               "stage_pattern":{"charset":"token","min":20,"max":200},"max_bytes":2048},
    "signin": )" + signin + R"(,
    "titles":{},"files":[],"credential_file":"credential.txt"})";
}

bool Parses(const std::string& text, PublisherStageManifest* manifest = nullptr, std::string* reason = nullptr) {
  PublisherStageManifest local;
  std::string why;
  const bool ok = ParsePublisherStageManifest(text, manifest ? manifest : &local, reason ? reason : &why);
  return ok;
}

const std::string kBrowserToken = "QVQxOjMuMDozLjA6MjQwOmFiY2RlZmdoaWprbG1ub3BxcnN0dXZ3eHl6";
const std::string kAccess = "eyJhbGciOiJSUzI1NiJ9.eyJzdWIiOiIxIn0.c2lnbmF0dXJl_-";
const std::string kRefresh = "eyJhbGciOiJSUzI1NiJ9.eyJyIjoiMSJ9.cmVmcmVzaA";
const std::string kCode = "QUM6Y29kZS8rPQ";  // decoded from %2F, %2B and %3D below

struct Fake {
  std::vector<PublisherRefreshRequest> seen;
  std::vector<PublisherRefreshAnswer> answers;
  PublisherRefreshTransport transport() {
    return [this](const PublisherRefreshRequest& request) {
      seen.push_back(request);
      if (seen.size() > answers.size()) return PublisherRefreshAnswer{};
      return answers[seen.size() - 1];
    };
  }
};

PublisherRefreshAnswer Redirect(const std::string& location, long status = 302) {
  PublisherRefreshAnswer answer;
  answer.reached = true;
  answer.status = status;
  answer.headers = {{"Server", "x"}, {"location", location}};
  return answer;
}

PublisherRefreshAnswer Json(const std::string& body, long status = 200) {
  PublisherRefreshAnswer answer;
  answer.reached = true;
  answer.status = status;
  answer.body = body;
  return answer;
}

const std::string kTokens =
    R"({"access_token":")" + kAccess + R"(","refresh_token":")" + kRefresh +
    R"(","id_token":"eyJ.id.tok","expires_in":259199,"token_type":"Bearer"})";
const std::string kPersonas =
    R"({"personas":{"persona":[{"namespaceName":"steam","displayName":"SteamName"},)"
    R"({"namespaceName":"ea_id","displayName":"Pilot_77"}]}})";

// No secret, code or address in what is logged or shown.
void NoSecrets(const PublisherSignInExchange& result) {
  for (const auto* text : {&result.log, &result.message})
    for (const auto& secret : {kBrowserToken, kAccess, kRefresh, kCode, std::string("QUM6Y29kZS"),
                               std::string("app:"), std::string("https:"), std::string("s3cr+t")})
      CHECK(text->find(secret) == std::string::npos);
}

}  // namespace

int main() {
  // --- The manifest section. ---
  PublisherStageManifest manifest;
  std::string reason;
  CHECK(Parses(Manifest(R"({"page": "signin.html", )" + kExchange + "}"), &manifest, &reason));
  CHECK(manifest.signin_page == "signin.html" && manifest.signin_exchange);
  const auto& exchange = *manifest.signin_exchange;
  CHECK(exchange.token_field == "access_token" && exchange.auth_form.size() == 3 && exchange.token_form.size() == 4);
  CHECK(exchange.display && exchange.display->list == "personas.persona" &&
        exchange.display->where_field == "namespaceName" && exchange.display->where_value == "ea_id");
  // A page alone, as every pack before it.
  PublisherStageManifest plain;
  CHECK(Parses(Manifest(R"({"page": "signin.html"})"), &plain) && !plain.signin_exchange);
  // Refused shapes.
  const auto with = [&](const std::string& from, const std::string& to) {
    return Manifest(R"({"page": "signin.html", )" + Replace(kExchange, from, to) + "}");
  };
  CHECK(!Parses(Manifest(R"({"page": "signin.html", "bookmark": "x"})")));                  // unknown signin key
  CHECK(!Parses(with("\"display\":", "\"steps\": [], \"display\":")));                        // unknown exchange key
  CHECK(!Parses(with("https://accounts.example.test/connect/auth", "http://accounts.example.test/auth")));
  CHECK(!Parses(with("\"response_type\": \"code\"", "\"access_token\": \"x\"")));             // Playden adds it
  CHECK(!Parses(with("\"grant_type\": \"authorization_code\"", "\"code\": \"x\"")));          // Playden adds it
  CHECK(!Parses(with("[\"access_token\", \"refresh_token\"]", "[\"access_token\"]")));        // no long-lived field
  CHECK(!Parses(with("[\"access_token\", \"refresh_token\"]", "[\"refresh_token\"]")));       // no stage field
  CHECK(!Parses(with("\"token_field\": \"access_token\"", "\"token_field\": \"a.b\"")));
  CHECK(!Parses(with("\"X-Expand-Results\"", "\"Authorization\"")));                         // Playden sends it
  CHECK(!Parses(with("{\"namespaceName\": \"ea_id\"}", "{\"a\": \"1\", \"b\": \"2\"}")));
  CHECK(!Parses(with("\"redirect_uri\": \"app:///done.html\"}", "\"redirect_uri\": \"a\\nb\"}")));
  // The display lookup is optional.
  PublisherStageManifest unnamed;
  CHECK(Parses(Manifest(R"({"page": "signin.html", )" +
                        Replace(kExchange, kExchange.substr(kExchange.find(",\n      \"display\"")),
                                "\n    }") +
                        "}"),
               &unnamed, &reason));
  CHECK(unnamed.signin_exchange && !unnamed.signin_exchange->display);

  // --- Which pastes go through it. ---
  CHECK(PublisherSignInNeedsExchange(R"({"access_token":")" + kBrowserToken + R"(","expires_in":14399})", manifest));
  CHECK(PublisherSignInNeedsExchange(kBrowserToken, manifest));
  CHECK(PublisherSignInNeedsExchange("garbage", manifest));
  // A sign-in from Playden for Mac already holds the long-lived field, under either name.
  CHECK(!PublisherSignInNeedsExchange(R"({"accessToken":")" + kAccess + R"(","refreshToken":")" + kRefresh + R"("})",
                                      manifest));
  CHECK(!PublisherSignInNeedsExchange(
      "\n " R"({"access_token":")" + kAccess + R"(","refresh_token":")" + kRefresh + R"("})" "\n", manifest));
  // ...also inside select-all text; but an empty or spaced long-lived field doesn't count.
  CHECK(!PublisherSignInNeedsExchange("Pretty-print\n" R"({"accessToken":")" + kAccess + R"(","refreshToken":")" +
                                          kRefresh + R"("})" "\n",
                                      manifest));
  CHECK(PublisherSignInNeedsExchange(R"({"access_token":")" + kBrowserToken + R"(","refresh_token":""})", manifest));
  CHECK(PublisherSignInNeedsExchange(R"({"access_token":")" + kBrowserToken + R"(","refresh_token":"a b"})", manifest));
  // Without an exchange, nothing does.
  CHECK(!PublisherSignInNeedsExchange(kBrowserToken, plain));

  const auto& account = manifest.account;
  const std::string location = "app:///done.html?code=QUM6Y29kZS8rPQ%2F%2B%3D&state=1";
  const std::string decoded_code = kCode + "/+=";

  // --- The whole page's text, as a phone's select-all copies it (Chrome's viewer adds a line above). ---
  {
    Fake fake;
    fake.answers = {Redirect(location), Json(kTokens), Json(kPersonas)};
    const auto paste = "Pretty-print \xE2\x9C\x93\n{\"access_token\":\"" + kBrowserToken +
                       "\",\"token_type\":\"Bearer\",\"expires_in\":\"14399\"}\n";
    auto result = ExchangePublisherSignIn(paste, exchange, account, fake.transport());
    CHECK(result.ok);
    CHECK(fake.seen.size() == 3);
    // Step A: a form POST holding the token; the address holds no secret.
    CHECK(fake.seen[0].url == "https://accounts.example.test/connect/auth");
    CHECK(fake.seen[0].body ==
          "client_id=DESKTOP&response_type=code&redirect_uri=app%3A%2F%2F%2Fdone.html&access_token=" + kBrowserToken);
    CHECK(fake.seen[0].timeout_ms == kPublisherExchangeCodeTimeoutMs);
    // Step B: the decoded code.
    CHECK(fake.seen[1].url == "https://accounts.example.test/connect/token");
    CHECK(fake.seen[1].body.find("client_secret=s3cr%2Bt") != std::string::npos);
    CHECK(fake.seen[1].body.find("&code=QUM6Y29kZS8rPQ%2F%2B%3D") != std::string::npos);
    CHECK(fake.seen[1].timeout_ms == kPublisherExchangeTokenTimeoutMs);
    for (std::size_t i = 0; i < 2; ++i)
      CHECK(std::any_of(fake.seen[i].headers.begin(), fake.seen[i].headers.end(), [](const auto& header) {
        return header.first == "Content-Type" && header.second == "application/x-www-form-urlencoded";
      }));
    // The name: a GET with the new access token, the matching persona's name.
    CHECK(fake.seen[2].url == "https://gateway.example.test/me/personas" && fake.seen[2].body.empty());
    CHECK(fake.seen[2].timeout_ms == kPublisherExchangeDisplayTimeoutMs);
    CHECK(std::find(fake.seen[2].headers.begin(), fake.seen[2].headers.end(),
                    std::make_pair(std::string("Authorization"), "Bearer " + kAccess)) != fake.seen[2].headers.end());
    CHECK(kPublisherExchangeCodeTimeoutMs + kPublisherExchangeTokenTimeoutMs + kPublisherExchangeDisplayTimeoutMs <
          30'000);
    // Only the spec's fields and the name are kept, and the store takes it.
    CHECK(result.blob == R"({"access_token":")" + kAccess + R"(","refresh_token":")" + kRefresh +
                             R"(","display_name":"Pilot_77"})");
    CHECK(result.log == "exchange ok display=1");
    NoSecrets(result);
  }

  // --- A bare token, quoted or not; no display lookup in the spec; a name the lookup can't give. ---
  for (const auto& paste : {kBrowserToken, "  \"" + kBrowserToken + "\"\n",
                            "\xE2\x80\x9C" + kBrowserToken + "\xE2\x80\x9D"}) {
    Fake fake;
    fake.answers = {Redirect(location), Json(kTokens)};
    const auto result = ExchangePublisherSignIn(paste, *unnamed.signin_exchange, account, fake.transport());
    CHECK(result.ok && fake.seen.size() == 2 && result.log == "exchange ok display=0");
    CHECK(result.blob.find("display_name") == std::string::npos);
  }
  for (const auto& personas :
       {Json("{}", 500), Json("not json"), Json(R"({"personas":{"persona":[{"namespaceName":"steam","displayName":"S"}]}})"),
        Json(R"({"personas":{"persona":[{"namespaceName":"ea_id","displayName":"bad\u0001name"}]}})"),
        Json(R"({"personas":{"persona":[{"namespaceName":"ea_id","displayName":")" + std::string(129, 'x') + "\"}]}}"),
        PublisherRefreshAnswer{}}) {
    Fake fake;
    fake.answers = {Redirect(location), Json(kTokens), personas};
    const auto result = ExchangePublisherSignIn(kBrowserToken, exchange, account, fake.transport());
    CHECK(result.ok && result.log == "exchange ok display=0" && result.blob.find("display_name") == std::string::npos);
  }

  // --- Refusals: a fixed sentence for the player, the step and status for the log, no call when the paste is bad. ---
  const auto refused = [&](const std::string& paste, std::vector<PublisherRefreshAnswer> answers, std::size_t calls,
                           const std::string& log, const std::string& says) {
    Fake fake;
    fake.answers = std::move(answers);
    const auto result = ExchangePublisherSignIn(paste, exchange, account, fake.transport());
    CHECK(!result.ok && result.blob.empty());
    CHECK(fake.seen.size() == calls);
    if (result.log != log) std::fprintf(stderr, "log: %s\n", result.log.c_str());
    CHECK(result.log == log);
    CHECK(result.message.find(says) != std::string::npos);
    NoSecrets(result);
  };
  // EA's own error page: the phone wasn't signed in.
  refused(R"({"error_code":"login_required","error":"login_required","error_number":"102100"})", {}, 0,
          "exchange step=paste reason=publisher_error", "asked you to sign in first");
  refused("", {}, 0, "exchange step=paste reason=unreadable", "copy the whole page");
  refused("hello there", {}, 0, "exchange step=paste reason=unreadable", "copy the whole page");
  refused(R"({"access_token":"short"})", {}, 0, "exchange step=paste reason=unreadable", "copy the whole page");
  refused(R"({"something":"else"})", {}, 0, "exchange step=paste reason=unreadable", "copy the whole page");
  refused("{\"access_token\":\"" + kBrowserToken, {}, 0, "exchange step=paste reason=unreadable", "whole page");
  // Step A: no answer, an old token (EA answers with an error redirect, or a page), a code that isn't one.
  refused(kBrowserToken, {PublisherRefreshAnswer{}}, 1, "exchange step=code status=none", "couldn't reach");
  refused(kBrowserToken, {Redirect("app:///done.html?error=login_required&error_description=" + kBrowserToken)}, 1,
          "exchange step=code status=302 reason=refused", "It may be old");
  refused(kBrowserToken, {Json(R"({"error":"invalid_token"})", 400)}, 1, "exchange step=code status=400 reason=no_code",
          "It may be old");
  refused(kBrowserToken, {Json("", 200)}, 1, "exchange step=code status=200 reason=no_code", "It may be old");
  refused(kBrowserToken, {Redirect("app:///done.html?code=a%20b")}, 1, "exchange step=code status=302 reason=no_code",
          "It may be old");
  refused(kBrowserToken, {Redirect("app:///done.html")}, 1, "exchange step=code status=302 reason=no_code", "old");
  // A redirect with an error and a code, or a code with a broken escape: no step B.
  refused(kBrowserToken, {Redirect("app:///done.html?code=abc&error=access_denied")}, 1,
          "exchange step=code status=302 reason=refused", "It may be old");
  refused(kBrowserToken, {Redirect("app:///done.html?code=abc%2")}, 1, "exchange step=code status=302 reason=no_code",
          "It may be old");
  refused(kBrowserToken, {Redirect("app:///done.html?code=ab%zzc")}, 1, "exchange step=code status=302 reason=no_code",
          "It may be old");
  // A long-lived field Playden couldn't renew with.
  refused(kBrowserToken, {Redirect(location), Json(R"({"access_token":")" + kAccess + R"(","refresh_token":"has space"})")},
          2, "exchange step=token status=200 reason=fields", "refused");
  // Step B: no answer, refused, an answer without the long-lived field or with a token Playden won't place.
  refused(kBrowserToken, {Redirect(location), PublisherRefreshAnswer{}}, 2, "exchange step=token status=none",
          "couldn't reach");
  refused(kBrowserToken, {Redirect(location), Json(R"({"error":"invalid_grant"})", 400)}, 2,
          "exchange step=token status=400", "refused the sign-in");
  refused(kBrowserToken, {Redirect(location), Json("<html>")}, 2, "exchange step=token status=200 reason=not_json",
          "refused");
  refused(kBrowserToken, {Redirect(location), Json(R"({"access_token":")" + kAccess + R"("})")}, 2,
          "exchange step=token status=200 reason=fields", "refused");
  refused(kBrowserToken, {Redirect(location), Json(R"({"access_token":"has space here and more","refresh_token":"r"})")},
          2, "exchange step=token status=200 reason=fields", "refused");
  // Fields named in the answer under a name the spec doesn't keep don't count.
  refused(kBrowserToken, {Redirect(location), Json(R"({"accessToken":")" + kAccess + R"(","refresh_token":"r"})")}, 2,
          "exchange step=token status=200 reason=fields", "refused");

  // --- A name that would make the sign-in too large is left out; the sign-in still works. ---
  {
    auto tight = account;
    const auto bare = std::string(R"({"access_token":")") + kAccess + R"(","refresh_token":")" + kRefresh + "\"}";
    tight.max_bytes = bare.size() + 10;
    Fake fake;
    fake.answers = {Redirect(location), Json(kTokens), Json(kPersonas)};
    const auto result = ExchangePublisherSignIn(kBrowserToken, exchange, tight, fake.transport());
    CHECK(result.ok && result.blob == bare && result.log == "exchange ok display=0");
  }

  // --- The decoded code reaches step B exactly. ---
  {
    Fake fake;
    fake.answers = {Redirect("app:///done.html#state=x&code=" + kCode), Json(kTokens), Json(kPersonas)};
    CHECK(ExchangePublisherSignIn(kBrowserToken, exchange, account, fake.transport()).ok);
    CHECK(fake.seen[1].body.find("&code=" + kCode) != std::string::npos);
    (void)decoded_code;
  }
  return 0;
}
