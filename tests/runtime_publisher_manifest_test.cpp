#include "runtime/publisher_manifest.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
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

// A made-up publisher's manifest with every section.
const std::string kManifest = R"({
  "version": 1,
  "account": {
    "name": "Example Publisher",
    "display_fields": ["name", "Name"],
    "stage_fields": ["token", "Token"],
    "stage_pattern": { "charset": "base64", "min": 8, "max": 64 },
    "max_bytes": 4096
  },
  "signin": { "page": "page/index.html" },
  "runtime": {
    "label": "Example Runtime",
    "installers": ["Redist/Example-Setup.exe", "Setup/Example-Setup.exe"],
    "version_file": "x86/runtime.dll",
    "folders": { "x86": "x86", "x64": "lib64/Example Runtime" }
  },
  "titles": {
    "4000": { "arch": "x86", "args": "-one -two=4000" },
    "4001": { "arch": "x64", "args": "" }
  },
  "files": [
    { "source": "proxy32.dll", "target": "proxy.dll", "keep_original": "proxy_real.dll", "arch": "x86" },
    { "source": "helper64.dll", "target": "helper.dll", "arch": "x64" },
    { "text": "", "target": ".examplepub/marker" }
  ],
  "ini": { "target": "helper.ini", "lines": ["args=${title.args}", "root=${runtime}\\lib64", "debug=0"] },
  "credential_file": "credential.txt",
  "status": { "file": ".examplepub/status", "expired": "state=stale" }
})";

std::string Replace(std::string text, const std::string& from, const std::string& to) {
  const auto at = text.find(from);
  CHECK(at != std::string::npos);
  return text.replace(at, from.size(), to);
}

bool Parses(const std::string& text, std::string* reason = nullptr) {
  PublisherStageManifest manifest;
  std::string why;
  const bool ok = ParsePublisherStageManifest(text, &manifest, &why);
  if (reason) *reason = why;
  CHECK(ok || !why.empty());
  return ok;
}

}  // namespace

int main() {
  // The whole manifest.
  PublisherStageManifest manifest;
  std::string reason;
  CHECK(ParsePublisherStageManifest(kManifest, &manifest, &reason));
  CHECK(manifest.account.name == "Example Publisher");
  CHECK((manifest.account.display_fields == std::vector<std::string>{"name", "Name"}));
  CHECK((manifest.account.stage_fields == std::vector<std::string>{"token", "Token"}));
  CHECK(manifest.account.stage_min == 8 && manifest.account.stage_max == 64 && manifest.account.max_bytes == 4096);
  CHECK(manifest.signin_page == "page/index.html");
  CHECK(manifest.runtime && manifest.runtime->label == "Example Runtime");
  CHECK(manifest.runtime->installers.size() == 2 && manifest.runtime->installers[1] == "Setup/Example-Setup.exe");
  CHECK(manifest.runtime->version_file == "x86/runtime.dll");
  CHECK(manifest.runtime->folders.at("x64") == "lib64/Example Runtime");
  CHECK(manifest.titles.size() == 2 && manifest.titles.at("4000").arch == StageArch::kX86);
  CHECK(manifest.titles.at("4000").args == "-one -two=4000" && manifest.titles.at("4001").arch == StageArch::kX64);
  CHECK(manifest.files.size() == 3);
  CHECK(manifest.files[0].source == std::optional<std::string>("proxy32.dll") && !manifest.files[0].text);
  CHECK(manifest.files[0].keep_original == "proxy_real.dll" && manifest.files[0].arch == StageArch::kX86);
  CHECK(manifest.files[1].keep_original.empty() && manifest.files[1].arch == StageArch::kX64);
  CHECK(manifest.files[2].text == std::optional<std::string>("") && !manifest.files[2].source && !manifest.files[2].arch);
  CHECK(manifest.files[2].target == ".examplepub/marker");
  CHECK(manifest.ini && manifest.ini->target == "helper.ini" && manifest.ini->lines.size() == 3);
  CHECK(manifest.credential_file == "credential.txt");
  CHECK(manifest.status && manifest.status->file == ".examplepub/status" && manifest.status->expired == "state=stale");
  CHECK(manifest.status->missing.empty());  // optional

  // The status of a start without any sign-in (optional): a single trimmed line, not the expired one.
  {
    const std::string expired = "\"expired\": \"state=stale\"";
    PublisherStageManifest with_missing;
    CHECK(ParsePublisherStageManifest(Replace(kManifest, expired, expired + ", \"missing\": \"state=none\""),
                                      &with_missing, &reason));
    CHECK(with_missing.status && with_missing.status->missing == "state=none");
    CHECK(with_missing.status->expired == "state=stale");
    for (const char* bad : {"\"\"", "\" state=none\"", "\"state=none \"", "\"state\\nnone\"", "1", "\"state=stale\""})
      CHECK(!Parses(Replace(kManifest, expired, expired + ", \"missing\": " + bad), &reason));
    CHECK(reason.find("status.missing must differ from status.expired") != std::string::npos);
  }

  // The publisher refused this game for the account (optional): a single trimmed line, not the other two; and the
  // detail file naming the refused call (optional): a safe relative path, not the status file.
  {
    CHECK(manifest.status->refused.empty() && manifest.status->detail.empty());
    const std::string expired = "\"expired\": \"state=stale\"";
    const std::string both = expired + ", \"missing\": \"state=none\"";
    PublisherStageManifest with_refused;
    CHECK(ParsePublisherStageManifest(
        Replace(kManifest, expired, both + ", \"refused\": \"state=denied\", \"detail\": \".examplepub/detail\""),
        &with_refused, &reason));
    CHECK(with_refused.status && with_refused.status->refused == "state=denied");
    CHECK(with_refused.status->detail == ".examplepub/detail" && with_refused.status->missing == "state=none");
    for (const char* bad : {"\"\"", "\" state=denied\"", "\"state\\ndenied\"", "1"})
      CHECK(!Parses(Replace(kManifest, expired, both + ", \"refused\": " + bad), &reason));
    for (const char* same : {"\"state=stale\"", "\"state=none\""}) {
      CHECK(!Parses(Replace(kManifest, expired, both + ", \"refused\": " + same), &reason));
      CHECK(reason.find("status.refused must differ") != std::string::npos);
    }
    for (const char* bad : {"\"../detail\"", "\"/detail\"", "\"\"", "2"})
      CHECK(!Parses(Replace(kManifest, expired, expired + ", \"detail\": " + bad), &reason));
    CHECK(!Parses(Replace(kManifest, expired, expired + ", \"detail\": \".examplepub/status\""), &reason));
    CHECK(reason.find("status.detail must differ from status.file") != std::string::npos);
    // Nor any other title folder path: the credential would be logged and removed with the status.
    CHECK(!Parses(Replace(kManifest, expired, expired + ", \"detail\": \"Credential.TXT\""), &reason));
    CHECK(reason.find("used twice") != std::string::npos);
  }

  // #1252: account.stage_extra_fields (optional): 1 to 16 names.
  {
    CHECK(manifest.account.stage_extra_fields.empty());
    const std::string fields = "\"stage_fields\"";
    const auto at = kManifest.find(fields);
    CHECK(at != std::string::npos);
    PublisherStageManifest with_extra;
    CHECK(ParsePublisherStageManifest(
        kManifest.substr(0, at) + "\"stage_extra_fields\": [\"Machine\"], " + kManifest.substr(at), &with_extra, &reason));
    CHECK(with_extra.account.stage_extra_fields == std::vector<std::string>{"Machine"});
    for (const char* bad : {"[]", "\"Machine\"", "[\"\"]", "[1]"})
      CHECK(!Parses(kManifest.substr(0, at) + "\"stage_extra_fields\": " + bad + ", " + kManifest.substr(at), &reason));
  }

  // Ini lines with their variables.
  std::vector<std::string> lines;
  PublisherTitleSpec title;
  title.args = "-one -two=4000";
  CHECK(ExpandPublisherStageIni(manifest, title, "Z:\\data\\runtime\\1.0", &lines, &reason));
  CHECK((lines == std::vector<std::string>{"args=-one -two=4000", "root=Z:\\data\\runtime\\1.0\\lib64", "debug=0"}));
  title.args = "-one";
  CHECK(!ExpandPublisherStageIni(manifest, title, "", &lines, &reason) && lines.empty());
  CHECK(reason.find("${runtime}") != std::string::npos);
  title.args = "-one\r\nextra=1";
  CHECK(!ExpandPublisherStageIni(manifest, title, "Z:\\r", &lines, &reason));
  title.args = "-one";
  title.vars["mode"] = "a\nb";
  CHECK(!ExpandPublisherStageIni(manifest, title, "Z:\\r", &lines, &reason));

  // A title nobody has tested yet ("status": "untested"): Playden asks the player once before its first Play.
  // A title without the key is tested, as every title of an older pack is.
  {
    const auto untested = Replace(kManifest, "\"args\": \"\" }", "\"args\": \"\", \"status\": \"untested\" }");
    PublisherStageManifest marked;
    CHECK(ParsePublisherStageManifest(untested, &marked, &reason));
    CHECK(marked.titles.at("4001").untested && !marked.titles.at("4000").untested);
    CHECK(!manifest.titles.at("4000").untested && !manifest.titles.at("4001").untested);
    for (const char* bad : {"\"tested\"", "\"Untested\"", "\"\"", "1", "true", "null"}) {
      CHECK(!Parses(Replace(kManifest, "\"args\": \"\" }", "\"args\": \"\", \"status\": " + std::string(bad) + " }"), &reason));
      CHECK(reason.find("titles.4001.status") != std::string::npos);
    }
  }

  // Title ids are 32-bit like Playden's runtime numbers: a larger one would stand for another game.
  CHECK(!Parses(Replace(kManifest, "\"4001\": {", "\"4294971297\": {"), &reason));
  CHECK(reason.find("titles keys must be Steam app ids") != std::string::npos);
  CHECK(Parses(Replace(kManifest, "\"4001\": {", "\"4294967295\": {")));

  // A title's own program (install-root relative, a safe path).
  {
    PublisherStageManifest own;
    CHECK(manifest.titles.at("4000").program.empty());
    CHECK(ParsePublisherStageManifest(
        Replace(kManifest, "\"args\": \"\" }", "\"args\": \"\", \"program\": \"Game Folder/game64.exe\" }"), &own, &reason));
    CHECK(own.titles.at("4001").program == "Game Folder/game64.exe" && own.titles.at("4000").program.empty());
    for (const char* bad : {"../game.exe", "/game.exe", "C:game.exe", "bin\\\\game.exe", "", "bin//game.exe"})
      CHECK(!Parses(Replace(kManifest, "\"args\": \"\" }", "\"args\": \"\", \"program\": \"" + std::string(bad) + "\" }")));
    CHECK(!Parses(Replace(kManifest, "\"args\": \"\" }", "\"args\": \"\", \"program\": 1 }")));
  }

  // Per-title values: ${title.<key>} when every title defines the key.
  {
    const auto with_vars = Replace(Replace(Replace(kManifest,
        "\"args\": \"-one -two=4000\" }", "\"args\": \"-one -two=4000\", \"vars\": { \"mode\": \"fast\", \"lib_dir\": \"x86\" } }"),
        "\"args\": \"\" }", "\"args\": \"\", \"vars\": { \"mode\": \"slow\" } }"),
        "\"debug=0\"", "\"debug=0\", \"mode=${title.mode}${title.mode}\"");
    PublisherStageManifest titled;
    CHECK(ParsePublisherStageManifest(with_vars, &titled, &reason));
    CHECK(titled.titles.at("4000").vars.size() == 2 && titled.titles.at("4000").vars.at("lib_dir") == "x86");
    CHECK(titled.titles.at("4001").vars.at("mode") == "slow");
    CHECK(ExpandPublisherStageIni(titled, titled.titles.at("4001"), "Z:\\r", &lines, &reason));
    CHECK(lines.back() == "mode=slowslow" && lines.front() == "args=");
    CHECK(ExpandPublisherStageIni(titled, titled.titles.at("4000"), "Z:\\r", &lines, &reason));
    CHECK(lines.back() == "mode=fastfast");
    // A key one title lacks can't be used, nor can a key no title has.
    CHECK(!Parses(Replace(with_vars, "${title.mode}${title.mode}", "${title.lib_dir}"), &reason));
    CHECK(reason.find("${title.lib_dir}") != std::string::npos && reason.find("every title") != std::string::npos);
    CHECK(!Parses(Replace(with_vars, "${title.mode}${title.mode}", "${title.other}")));
    CHECK(!Parses(Replace(kManifest, "\"debug=0\"", "\"debug=${title.mode}\"")));
    // Keys, values and the vars object are checked.
    CHECK(!Parses(Replace(with_vars, "\"lib_dir\"", "\"Lib\""), &reason));
    CHECK(reason.find("titles.4000.vars keys") != std::string::npos);
    CHECK(!Parses(Replace(with_vars, "\"lib_dir\"", "\"args\"")));
    CHECK(!Parses(Replace(with_vars, "\"lib_dir\"", "\"\"")));
    CHECK(!Parses(Replace(with_vars, "\"lib_dir\"", "\"" + std::string(33, 'a') + "\"")));
    CHECK(Parses(Replace(with_vars, "\"lib_dir\"", "\"" + std::string(32, 'a') + "\"")));
    CHECK(!Parses(Replace(with_vars, "\"x86\" }", "\"" + std::string(257, 'x') + "\" }")));
    CHECK(Parses(Replace(with_vars, "\"x86\" }", "\"" + std::string(256, 'x') + "\" }")));
    CHECK(!Parses(Replace(with_vars, "\"x86\" }", "\"a\\nb\" }")));
    CHECK(!Parses(Replace(with_vars, "\"x86\" }", "1 }")));
    CHECK(!Parses(Replace(with_vars, "\"vars\": { \"mode\": \"slow\" }", "\"vars\": [\"slow\"]")));
    CHECK(!Parses(Replace(with_vars, "\"mode\": \"slow\"", "\"mode\": \"slow\", \"mode\": \"slow\"")));
    std::string many;
    for (int index = 0; index < 17; ++index) many += ", \"k" + std::to_string(index) + "\": \"v\"";
    CHECK(!Parses(Replace(with_vars, "\"mode\": \"slow\"", "\"mode\": \"slow\"" + many)));
  }

  // Only the required sections.
  const std::string minimal = R"({"version":1,
    "account":{"name":"Example","display_fields":[],"stage_fields":["token"],
               "stage_pattern":{"charset":"base64","min":1,"max":10},"max_bytes":100},
    "titles":{},"files":[],"credential_file":"credential.txt"})";
  CHECK(ParsePublisherStageManifest(minimal, &manifest, &reason));
  CHECK(manifest.signin_page.empty() && !manifest.runtime && !manifest.ini && !manifest.status && !manifest.refresh);
  CHECK(ExpandPublisherStageIni(manifest, PublisherTitleSpec{}, "", &lines, &reason) && lines.empty());

  // The refresh recipe.
  {
    const std::string kRefresh = R"("refresh": {
      "url": "https://accounts.example.test/renew?device=%7B%22id%22%3A1%7D",
      "headers": { "X-Kind": "renew", "Accept": "application/json" },
      "cookies": { "Access": "Session.Access", "Renew": "Session.Renew" },
      "fields": ["token", "Ticket"],
      "ok_field": "ok",
      "expired_statuses": [401, 403],
      "every_hours": 20,
      "before_launch_minutes": 30
    },)";
    const auto with = [&](const std::string& refresh) {
      return Replace(kManifest, "\"signin\": { \"page\": \"page/index.html\" },",
                     "\"signin\": { \"page\": \"page/index.html\" }, " + refresh);
    };
    PublisherStageManifest renewing;
    CHECK(ParsePublisherStageManifest(with(kRefresh), &renewing, &reason));
    CHECK(renewing.refresh && renewing.refresh->url == "https://accounts.example.test/renew?device=%7B%22id%22%3A1%7D");
    CHECK(renewing.refresh->headers.size() == 2 && renewing.refresh->headers[0].first == "X-Kind" &&
          renewing.refresh->headers[0].second == "renew");
    CHECK(renewing.refresh->cookies.size() == 2 && renewing.refresh->cookies[1].first == "Renew" &&
          renewing.refresh->cookies[1].second == "Session.Renew");
    CHECK((renewing.refresh->fields == std::vector<std::string>{"token", "Ticket"}));
    CHECK(renewing.refresh->ok_field == "ok" && (renewing.refresh->expired_statuses == std::vector<long>{401, 403}));
    CHECK(renewing.refresh->every_hours == 20 && renewing.refresh->before_launch_minutes == 30);
    // Optional parts.
    const std::string bare = R"("refresh": { "url": "https://a.example.test/r", "fields": ["Token"],
      "expired_statuses": [401], "every_hours": 1 },)";
    CHECK(ParsePublisherStageManifest(with(bare), &renewing, &reason));
    CHECK(renewing.refresh->headers.empty() && renewing.refresh->cookies.empty() && renewing.refresh->ok_field.empty());
    CHECK(renewing.refresh->before_launch_minutes == 0);
    // Refused.
    const auto refused = [&](const std::string& from, const std::string& to) {
      std::string why;
      CHECK(!Parses(with(Replace(kRefresh, from, to)), &why));
      CHECK(why.find("refresh") != std::string::npos);
    };
    refused("https://accounts", "http://accounts");                                // not https
    refused("renew?device", "renew device");                                       // a space
    refused("\"X-Kind\": \"renew\"", "\"Cookie\": \"a=b\"");                       // Playden sets Cookie
    refused("\"X-Kind\": \"renew\"", "\"Host\": \"elsewhere\"");
    refused("\"X-Kind\": \"renew\"", "\"X Kind\": \"renew\"");                     // not a header name
    refused("\"X-Kind\": \"renew\"", "\"X-Kind\": \"re\\nnew\"");                  // a line break
    refused("\"Session.Access\"", "\"Session.Access.Deep\"");                      // one level only
    refused("\"Session.Access\"", "\"Session.\"");
    refused("\"Access\": \"Session.Access\"", "\"Acc;ess\": \"Session.Access\"");  // not a cookie name
    refused("[\"token\", \"Ticket\"]", "[\"Ticket\"]");                            // no stage field renewed
    refused("[\"token\", \"Ticket\"]", "[\"token\", \"A.B\"]");                    // answer fields are top-level
    refused("[401, 403]", "[]");
    refused("[401, 403]", "[200]");
    refused("\"every_hours\": 20", "\"every_hours\": 0");
    refused("\"every_hours\": 20", "\"every_hours\": 169");
    refused("\"before_launch_minutes\": 30", "\"before_launch_minutes\": 1441");
    refused("\"ok_field\": \"ok\"", "\"ok_field\": \"a.b\"");
    refused("\"ok_field\": \"ok\"", "\"retry\": 3");                               // an unknown setting
    refused("\"every_hours\": 20,", "");                                           // every_hours is required

    // POST form refresh (static form values + form_fields read from the sign-in) and token charset.
    const std::string kFormRefresh = R"("refresh": {
      "url": "https://accounts.example.test/connect/token",
      "form": { "grant_type": "refresh_token", "client_id": "EXAMPLE_CLIENT" },
      "form_fields": { "refresh_token": "refresh_token" },
      "fields": ["token", "refresh_token"],
      "expired_statuses": [400, 401],
      "every_hours": 24,
      "before_launch_minutes": 60
    },)";
    PublisherStageManifest form_manifest;
    CHECK(ParsePublisherStageManifest(Replace(with(kFormRefresh), "\"charset\": \"base64\"", "\"charset\": \"token\""),
                                      &form_manifest, &reason));
    CHECK(form_manifest.account.stage_charset == StageCharset::kToken);
    CHECK(form_manifest.refresh && form_manifest.refresh->form.size() == 2 &&
          form_manifest.refresh->form_fields.size() == 1 &&
          form_manifest.refresh->form_fields[0] == std::make_pair(std::string("refresh_token"), std::string("refresh_token")));
    CHECK(!Parses(Replace(kManifest, "\"charset\": \"base64\"", "\"charset\": \"hex\"")));
    CHECK(!Parses(with(Replace(kFormRefresh, "\"refresh_token\": \"refresh_token\"", "\"grant_type\": \"refresh_token\""))));  // duplicate key
    CHECK(!Parses(with(Replace(kFormRefresh, "\"refresh_token\": \"refresh_token\"", "\"refresh_token\": \"a.b.c\""))));
    CHECK(!Parses(with(Replace(kFormRefresh, "\"EXAMPLE_CLIENT\"", "\"bad\\nvalue\""))));
  }
  // No titles: no ${title.<key>} is defined everywhere.
  CHECK(!Parses(Replace(Replace(kManifest, "\"4000\": { \"arch\": \"x86\", \"args\": \"-one -two=4000\" },\n    \"4001\": { \"arch\": \"x64\", \"args\": \"\" }", ""),
                        "\"debug=0\"", "\"debug=${title.mode}\"")));

  // Strictness: version, unknown top-level keys, repeated keys, types.
  CHECK(!Parses(Replace(kManifest, "\"version\": 1", "\"version\": 2"), &reason));
  CHECK(reason.find("version") != std::string::npos);
  CHECK(!Parses(Replace(kManifest, "\"version\": 1", "\"version\": \"1\"")));
  CHECK(!Parses(Replace(kManifest, "\"version\": 1,", "\"version\": 1, \"extra\": true,"), &reason));
  CHECK(reason.find("unknown key extra") != std::string::npos);
  CHECK(!Parses(Replace(kManifest, "\"version\": 1,", "\"version\": 1, \"version\": 1,")));
  // Other installers the pack stands in for (optional; safe relative paths).
  {
    PublisherStageManifest covered;
    CHECK(manifest.covered_installers.empty());
    CHECK(ParsePublisherStageManifest(
        Replace(kManifest, "\"version\": 1,", "\"version\": 1, \"covered_installers\": [\"Setup/Example-Launcher.exe\"],"),
        &covered, &reason));
    CHECK((covered.covered_installers == std::vector<std::string>{"Setup/Example-Launcher.exe"}));
    CHECK(!Parses(Replace(kManifest, "\"version\": 1,", "\"version\": 1, \"covered_installers\": [\"../x.exe\"],")));
    CHECK(!Parses(Replace(kManifest, "\"version\": 1,", "\"version\": 1, \"covered_installers\": \"x.exe\",")));
  }
  // A launcher run beside the game (optional): an .exe below the title folder, a ready file below drive_c, 1-120 s.
  {
    CHECK(!manifest.helper);
    PublisherStageManifest with_helper;
    const auto helper = [&](const std::string& body) {
      return Replace(kManifest, "\"version\": 1,", "\"version\": 1, \"helper\": {" + body + "},");
    };
    CHECK(ParsePublisherStageManifest(helper("\"program\": \".x/Launcher.exe\", \"ready\": \"playden/x.ready\", \"wait\": 90"),
                                      &with_helper, &reason));
    CHECK(with_helper.helper && with_helper.helper->program == ".x/Launcher.exe" &&
          with_helper.helper->ready == "playden/x.ready" && with_helper.helper->wait == 90);
    CHECK(ParsePublisherStageManifest(helper("\"program\": \"L.exe\", \"ready\": \"r\""), &with_helper, &reason));
    CHECK(with_helper.helper->wait == 60 && with_helper.helper->identity.empty());
    CHECK(ParsePublisherStageManifest(helper("\"program\": \"L.exe\", \"ready\": \"r\", \"identity\": \"launcher\""), &with_helper, &reason));
    CHECK(with_helper.helper->identity == "launcher");
    for (const char* bad : {"\"ready\": \"r\"", "\"program\": \"L.exe\"", "\"program\": \"L.dll\", \"ready\": \"r\"",
                            "\"program\": \"../L.exe\", \"ready\": \"r\"", "\"program\": \"L.exe\", \"ready\": \"a b\"",
                            "\"program\": \"L.exe\", \"ready\": \"r\", \"wait\": 0",
                            "\"program\": \"L.exe\", \"ready\": \"r\", \"wait\": 121",
                            "\"program\": \"L.exe\", \"ready\": \"r\", \"other\": 1",
                            "\"program\": \"L.exe\", \"ready\": \"r\", \"identity\": \"steam\""})
      CHECK(!Parses(helper(bad)));
  }
  // A publisher without sign-in: no account and no credential file, with registry values and files taken from the
  // publisher's own installer (vendor).
  {
    const std::string kHash1(64, 'a'), kHash2(64, 'b'), kHash3(64, 'c');
    const std::string open_manifest = R"({
      "version": 1,
      "titles": {
        "5000": { "arch": "x86", "args": "", "program": "bin/game.exe", "program_args": "-session one",
                  "vars": { "appid": "5000" } }
      },
      "files": [
        { "source": "proxy.dll", "target": ".pub/proxy.dll", "arch": "x86" },
        { "vendor": "real.dll", "target": ".pub/proxy_real.dll", "arch": "x86" }
      ],
      "ini": { "target": ".pub/proxy.ini", "lines": ["appid=${title.appid}"] },
      "registry": [ { "key": "Software\\Pub\\Launcher", "name": "InstallDir", "value": "${title_folder}\\.pub\\" } ],
      "vendor": {
        "label": "Pub Connect", "url": "https://example.com/setup.exe", "max_bytes": 400000000, "format": "nsis",
        "files": { "real.dll": [")" + kHash1 + R"(", ")" + kHash2 + R"("], "other.dll": [")" + kHash3 + R"("] }
      },
      "covered_installers": ["PubSetup.exe"]
    })";
    PublisherStageManifest open;
    CHECK(ParsePublisherStageManifest(open_manifest, &open, &reason));
    CHECK(!open.needs_account() && open.credential_file.empty() && open.account.name.empty());
    CHECK(open.titles.at("5000").program == "bin/game.exe" && open.titles.at("5000").program_args == "-session one");
    CHECK(open.files.size() == 2 && open.files[1].vendor == std::optional<std::string>("real.dll") && !open.files[1].source);
    CHECK(open.registry.size() == 1 && open.registry[0].key == "Software\\Pub\\Launcher" && open.registry[0].name == "InstallDir");
    CHECK(open.vendor && open.vendor->label == "Pub Connect" && open.vendor->max_bytes == 400000000);
    CHECK((open.vendor->files.at("real.dll") == std::vector<std::string>{kHash1, kHash2}));
    std::vector<PublisherRegistryValue> values;
    CHECK(ExpandPublisherRegistry(open, "D:\\games\\5000", &values, &reason));
    CHECK(values.size() == 1 && values[0].value == "D:\\games\\5000\\.pub\\");
    CHECK(!ExpandPublisherRegistry(open, "D:\\a\nb", &values, &reason) && values.empty());
    CHECK(manifest.needs_account() && manifest.registry.empty() && !manifest.vendor);

    // Account and credential file together, and nothing that needs a sign-in without them.
    CHECK(!Parses(Replace(open_manifest, R"("covered_installers")", R"("credential_file": "c.txt", "covered_installers")"), &reason));
    CHECK(reason.find("account is missing") != std::string::npos);
    CHECK(!Parses(Replace(kManifest, "\"credential_file\": \"credential.txt\",", ""), &reason));
    CHECK(reason.find("credential_file is missing") != std::string::npos);
    CHECK(!Parses(Replace(open_manifest, R"("covered_installers")", R"("signin": {"page": "p.html"}, "covered_installers")"), &reason));
    CHECK(reason.find("need an account") != std::string::npos);
    CHECK(!Parses(Replace(open_manifest, R"("covered_installers")",
                          R"("status": {"file": ".pub/s", "expired": "x"}, "covered_installers")"), &reason));
    // program_args only with a program, on one line.
    CHECK(!Parses(Replace(open_manifest, R"("program": "bin/game.exe", )", ""), &reason));
    CHECK(reason.find("program_args needs program") != std::string::npos);
    CHECK(!Parses(Replace(open_manifest, "-session one", "-a\\nb")));
    // Files: one source kind, and a vendor name the vendor section lists.
    CHECK(!Parses(Replace(open_manifest, R"({ "vendor": "real.dll",)", R"({ "vendor": "real.dll", "text": "",)"), &reason));
    CHECK(reason.find("exactly one of source, text and vendor") != std::string::npos);
    CHECK(!Parses(Replace(open_manifest, R"("vendor": "real.dll")", R"("vendor": "missing.dll")"), &reason));
    CHECK(reason.find("doesn't list") != std::string::npos);
    // Registry: machine keys below Software, ${title_folder} only.
    for (const char* bad : {R"("key": "System\\Pub")", R"("key": "Software\\")", R"("key": "Software\\\\Pub")",
                            R"("key": "Software/Pub")", R"("key": "Software\\Pub\nX")"})
      CHECK(!Parses(Replace(open_manifest, R"("key": "Software\\Pub\\Launcher")", bad)));
    CHECK(!Parses(Replace(open_manifest, "${title_folder}", "${runtime}"), &reason));
    CHECK(reason.find("${title_folder}") != std::string::npos);
    CHECK(!Parses(Replace(open_manifest, R"("name": "InstallDir")", R"("name": "")")));
    CHECK(!Parses(Replace(open_manifest, R"("name": "InstallDir")", R"("name": "InstallDir", "type": "dword")")));
    CHECK(!Parses(Replace(open_manifest, R"([ { "key")", R"([ 1, { "key")")));
    // Vendor: https, the NSIS format, a size cap, plain names and distinct lowercase SHA-256 values.
    CHECK(!Parses(Replace(open_manifest, "https://example.com/setup.exe", "http://example.com/setup.exe")));
    CHECK(!Parses(Replace(open_manifest, R"("format": "nsis")", R"("format": "7z")")));
    CHECK(!Parses(Replace(open_manifest, "400000000", "0")));
    CHECK(!Parses(Replace(open_manifest, "400000000", "2000000000")));
    CHECK(!Parses(Replace(open_manifest, R"("other.dll")", R"("../other.dll")")));
    CHECK(!Parses(Replace(open_manifest, kHash3, std::string(64, 'C'))));
    CHECK(!Parses(Replace(open_manifest, kHash3, std::string(63, 'c'))));
    CHECK(!Parses(Replace(open_manifest, kHash3, kHash1), &reason));
    CHECK(reason.find("twice") != std::string::npos);
    CHECK(!Parses(Replace(open_manifest, R"("format": "nsis")", R"("format": "nsis", "sha256": "x")")));
  }
  {
    // DLL overrides: pack-level (optional arch) and per-title.
    const std::string with_overrides = Replace(
        Replace(kManifest, "\"credential_file\":",
                R"("dll_overrides": [ { "value": "winhttp=n,b", "arch": "x86" }, { "value": "wintrust=n,b", "arch": "x64" } ], "credential_file":)"),
        R"("arch": "x64", "args": "")", R"("arch": "x64", "args": "", "dll_overrides": "crypt32=n,b")");
    PublisherStageManifest m;
    CHECK(ParsePublisherStageManifest(with_overrides, &m, &reason));
    CHECK(m.dll_overrides.size() == 2);
    CHECK(PublisherDllOverridesFor(m, m.titles.at("4000")) == "winhttp=n,b");
    CHECK(PublisherDllOverridesFor(m, m.titles.at("4001")) == "wintrust=n,b;crypt32=n,b");
    CHECK(!Parses(Replace(with_overrides, "winhttp=n,b", "winhttp=bad")));
    CHECK(!Parses(Replace(with_overrides, "crypt32=n,b", "not_an_override")));
  }
  CHECK(!Parses("[]"));
  CHECK(!Parses("{"));
  CHECK(!Parses(Replace(kManifest, "\"max_bytes\": 4096", "\"max_bytes\": \"4096\"")));
  CHECK(!Parses(Replace(kManifest, "\"max_bytes\": 4096", "\"max_bytes\": 32")));  // below stage max
  CHECK(!Parses(Replace(kManifest, "\"max_bytes\": 4096", "\"max_bytes\": 70000")));
  CHECK(!Parses(Replace(kManifest, "\"min\": 8", "\"min\": 0")));
  CHECK(!Parses(Replace(kManifest, "\"min\": 8", "\"min\": 80")));
  CHECK(!Parses(Replace(kManifest, "\"min\": 8", "\"min\": 8.5")));
  CHECK(!Parses(Replace(kManifest, "\"charset\": \"base64\"", "\"charset\": \"hex\"")));
  CHECK(!Parses(Replace(kManifest, "\"stage_fields\": [\"token\", \"Token\"]", "\"stage_fields\": []")));
  CHECK(!Parses(Replace(kManifest, "\"stage_fields\": [\"token\", \"Token\"]", "\"stage_fields\": [\"token\", 3]")));
  CHECK(!Parses(Replace(kManifest, "\"display_fields\": [\"name\", \"Name\"]", "\"display_fields\": \"name\"")));
  CHECK(!Parses(Replace(kManifest, "\"signin\": { \"page\": \"page/index.html\" }", "\"signin\": \"page\"")));
  CHECK(!Parses(Replace(kManifest, "\"folders\": { \"x86\": \"x86\", \"x64\": \"lib64/Example Runtime\" }",
                        "\"folders\": {}")));
  CHECK(!Parses(Replace(kManifest, "\"x86\": \"x86\",", "\"x86/sub\": \"x86\",")));

  // Titles: Steam app ids, x86 or x64, single-line arguments.
  CHECK(!Parses(Replace(kManifest, "\"4001\":", "\"0401\":")));
  CHECK(!Parses(Replace(kManifest, "\"4001\":", "\"game\":")));
  CHECK(!Parses(Replace(kManifest, "\"arch\": \"x64\", \"args\": \"\"", "\"arch\": \"arm64\", \"args\": \"\"")));
  CHECK(!Parses(Replace(kManifest, "\"arch\": \"x64\", \"args\": \"\"", "\"arch\": \"x64\"")));
  CHECK(!Parses(Replace(kManifest, "\"args\": \"\"", "\"args\": \"-a\\n-b\"")));

  // Files: exactly one of source and text; safe, distinct paths.
  CHECK(!Parses(Replace(kManifest, "{ \"text\": \"\", \"target\"", "{ \"text\": \"\", \"source\": \"x.dll\", \"target\"")));
  CHECK(!Parses(Replace(kManifest, "{ \"text\": \"\", \"target\"", "{ \"target\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"../proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"/proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"C:proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"sub\\\\proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"sub//proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"./proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"target\": \"proxy.dll\"", "\"target\": \"\"")));
  CHECK(!Parses(Replace(kManifest, "\"source\": \"proxy32.dll\"", "\"source\": \"../proxy32.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"keep_original\": \"proxy_real.dll\"", "\"keep_original\": \"\"")));
  // A path is used once per architecture: the x86 and the x64 entry may share a target or a kept
  // original (at most one applies to a title); entries of the same or of every architecture may not.
  {
    PublisherStageManifest shared;
    CHECK(ParsePublisherStageManifest(Replace(kManifest, "\"target\": \"helper.dll\"", "\"target\": \"PROXY.dll\""),
                                      &shared, &reason));
    CHECK(shared.files[0].target == "proxy.dll" && shared.files[1].target == "PROXY.dll");
    const auto both_keep = Replace(Replace(kManifest, "\"target\": \"helper.dll\"",
                                           "\"target\": \"proxy.dll\", \"keep_original\": \"proxy_real.dll\""),
                                   "\"source\": \"helper64.dll\"", "\"source\": \"proxy64.dll\"");
    CHECK(ParsePublisherStageManifest(both_keep, &shared, &reason));
    CHECK(shared.files[1].target == "proxy.dll" && shared.files[1].keep_original == "proxy_real.dll");
    CHECK(!Parses(Replace(both_keep, "\"arch\": \"x64\" }", "\"arch\": \"x86\" }"), &reason));
    CHECK(reason.find("proxy.dll is used twice") != std::string::npos);
    CHECK(!Parses(Replace(both_keep, ", \"arch\": \"x64\" }", " }"), &reason));
    CHECK(reason.find("proxy.dll is used twice") != std::string::npos);
    // A kept original of one architecture may be the other's target, never its own entry's.
    CHECK(Parses(Replace(kManifest, "\"target\": \"helper.dll\"", "\"target\": \"proxy_real.dll\"")));
    CHECK(!Parses(Replace(kManifest, "\"text\": \"\", \"target\": \".examplepub/marker\"",
                          "\"text\": \"\", \"target\": \"proxy_real.dll\""), &reason));
    CHECK(reason.find("proxy_real.dll is used twice") != std::string::npos);
    // The ini, credential and status paths are every title's.
    CHECK(!Parses(Replace(kManifest, "\"target\": \"helper.dll\"", "\"target\": \"helper.ini\"")));
  }
  CHECK(!Parses(Replace(kManifest, "\"keep_original\": \"proxy_real.dll\"", "\"keep_original\": \"proxy.dll\"")));
  CHECK(!Parses(Replace(kManifest, "\"credential_file\": \"credential.txt\"", "\"credential_file\": \"helper.ini\"")));
  CHECK(!Parses(Replace(kManifest, "\"arch\": \"x64\" }", "\"arch\": \"any\" }")));
  CHECK(!Parses(Replace(kManifest, "\"page\": \"page/index.html\"", "\"page\": \"../index.html\"")));
  CHECK(!Parses(Replace(kManifest, "\"Redist/Example-Setup.exe\"", "\"Redist/../Example-Setup.exe\"")));

  // Ini: known variables only, and ${runtime} needs a runtime.
  CHECK(!Parses(Replace(kManifest, "\"debug=0\"", "\"debug=${cache}\""), &reason));
  CHECK(reason.find("${cache}") != std::string::npos);
  CHECK(!Parses(Replace(kManifest, "\"debug=0\"", "\"debug=${title.args\"")));
  const auto without_runtime = Replace(kManifest, R"("runtime": {
    "label": "Example Runtime",
    "installers": ["Redist/Example-Setup.exe", "Setup/Example-Setup.exe"],
    "version_file": "x86/runtime.dll",
    "folders": { "x86": "x86", "x64": "lib64/Example Runtime" }
  },)", "");
  CHECK(!Parses(without_runtime, &reason));
  CHECK(reason.find("without a runtime") != std::string::npos);
  CHECK(Parses(Replace(without_runtime, "\"root=${runtime}\\\\lib64\", ", "")));

  // Status: a trimmed single line.
  CHECK(!Parses(Replace(kManifest, "\"expired\": \"state=stale\"", "\"expired\": \"\"")));
  CHECK(!Parses(Replace(kManifest, "\"expired\": \"state=stale\"", "\"expired\": \" state=stale\"")));
  CHECK(!Parses(Replace(kManifest, "\"expired\": \"state=stale\"", "\"expired\": 1")));

  // Size limit.
  CHECK(!Parses(Replace(kManifest, "\"debug=0\"", "\"debug=" + std::string(64 * 1024, 'a') + "\""), &reason));
  CHECK(reason.find("64 KiB") != std::string::npos);

  // A default title for games the pack doesn't list (Game settings › Ubisoft Connect = On): no arch or program, and
  // program_args go on the game's own program. ${app} is the game's Steam app id.
  {
    const std::string offline = R"({ "version": 1,
      "titles": { "220240": { "arch": "x86", "args": "-a", "program": "bin/fc3.exe", "program_args": "-s" } },
      "default_title": { "args": "-uplay_steam_mode", "program_args": "-upc_session_id playden" },
      "files": [ { "source": "x86.dll", "target": "p/u.dll", "arch": "x86" },
                 { "source": "x64.dll", "target": "p/u.dll", "arch": "x64" } ],
      "ini": { "target": "p/pdubi.ini", "lines": [ "appid=${app}", "args=${title.args}" ] } })";
    PublisherStageManifest served;
    CHECK(ParsePublisherStageManifest(offline, &served, &reason));
    CHECK(served.default_title && served.default_title->args == "-uplay_steam_mode" &&
          served.default_title->program.empty() && served.default_title->program_args == "-upc_session_id playden");
    std::vector<std::string> lines;
    CHECK(ExpandPublisherStageIni(served, served.titles.at("220240"), "", &lines, &reason, "220240"));
    CHECK((lines == std::vector<std::string>{"appid=220240", "args=-a"}));
    // The pack's own entry wins on Automatic and On; On serves another game through the default title, with the arch
    // of its program; Off serves none.
    CHECK(PublisherTitleFor(served, "220240", PublisherChoice::kAuto, std::nullopt)->program == "bin/fc3.exe");
    CHECK(PublisherTitleFor(served, "220240", PublisherChoice::kOn, StageArch::kX64)->arch == StageArch::kX86);
    CHECK(!PublisherTitleFor(served, "220240", PublisherChoice::kOff, StageArch::kX86));
    CHECK(!PublisherTitleFor(served, "582160", PublisherChoice::kAuto, StageArch::kX64));
    CHECK(!PublisherTitleFor(served, "582160", PublisherChoice::kOn, std::nullopt));
    // Automatic serves it like On when its Steam page names the launcher; Off still serves none.
    CHECK(PublisherTitleFor(served, "582160", PublisherChoice::kAuto, StageArch::kX64, true)->arch == StageArch::kX64);
    CHECK(!PublisherTitleFor(served, "582160", PublisherChoice::kOff, StageArch::kX64, true));
    CHECK(!PublisherTitleFor(served, "582160", PublisherChoice::kAuto, std::nullopt, true));
    const auto origins = PublisherTitleFor(served, "582160", PublisherChoice::kOn, StageArch::kX64);
    CHECK(origins && origins->arch == StageArch::kX64 && origins->args == "-uplay_steam_mode");
    CHECK(ExpandPublisherStageIni(served, *origins, "", &lines, &reason, "582160"));
    CHECK((lines == std::vector<std::string>{"appid=582160", "args=-uplay_steam_mode"}));
    // ${app} takes only a Steam app id: none, or one with a line break, is refused, never written.
    CHECK(!ExpandPublisherStageIni(served, *origins, "", &lines, &reason) && lines.empty());
    CHECK(reason.find("${app}") != std::string::npos);
    CHECK(!ExpandPublisherStageIni(served, *origins, "", &lines, &reason, "58\n2160") && lines.empty());
    // ${locale} is the language the game was installed in (#1502): empty when Playden doesn't know it, and only a
    // language code, never a value that could break the line.
    PublisherStageManifest localized;
    CHECK(ParsePublisherStageManifest(Replace(offline, R"("args=${title.args}")", R"("locale=${locale}")"), &localized,
                                      &reason));
    CHECK(ExpandPublisherStageIni(localized, localized.titles.at("220240"), "", &lines, &reason, "220240", "fr_FR"));
    CHECK((lines == std::vector<std::string>{"appid=220240", "locale=fr_FR"}));
    CHECK(ExpandPublisherStageIni(localized, localized.titles.at("220240"), "", &lines, &reason, "220240"));
    CHECK((lines == std::vector<std::string>{"appid=220240", "locale="}));
    CHECK(ExpandPublisherStageIni(localized, localized.titles.at("220240"), "", &lines, &reason, "220240", "zh-Hant"));
    CHECK((lines == std::vector<std::string>{"appid=220240", "locale=zh-Hant"}));
    for (const auto& bad : std::vector<std::string>{"fr_FR\r\nreg_key=x", "fr FR", "fr=FR", std::string(17, 'a')}) {
      CHECK(!ExpandPublisherStageIni(localized, localized.titles.at("220240"), "", &lines, &reason, "220240", bad) &&
            lines.empty());
      CHECK(reason.find("${locale}") != std::string::npos);
    }
    CHECK(PublisherChoiceFromSetting("on") == PublisherChoice::kOn &&
          PublisherChoiceFromSetting("off") == PublisherChoice::kOff &&
          PublisherChoiceFromSetting("auto") == PublisherChoice::kAuto);
    // A pack without a default title serves only its list.
    PublisherStageManifest listed_only;
    CHECK(ParsePublisherStageManifest(Replace(offline, R"("default_title": { "args": "-uplay_steam_mode", "program_args": "-upc_session_id playden" },)", ""),
                                      &listed_only, &reason));
    CHECK(!listed_only.default_title && !PublisherTitleFor(listed_only, "582160", PublisherChoice::kOn, StageArch::kX64));
    // The game's program decides arch and program: the default title can't name them.
    CHECK(!Parses(Replace(offline, R"("default_title": { "args")", R"("default_title": { "arch": "x64", "args")"), &reason));
    CHECK(reason.find("default_title.") != std::string::npos);
    CHECK(!Parses(Replace(offline, R"("default_title": { "args")", R"("default_title": { "program": "a.exe", "args")"), &reason));
    // A ${title.<key>} needs the key in the default title's vars too.
    const auto keyed = Replace(Replace(offline, R"("program_args": "-s" })", R"("program_args": "-s", "vars": { "k": "1" } })"),
                               R"("appid=${app}")", R"("k=${title.k}")");
    CHECK(!Parses(keyed, &reason));
    CHECK(Parses(Replace(keyed, R"("program_args": "-upc_session_id playden" })",
                         R"("program_args": "-upc_session_id playden", "vars": { "k": "2" } })"), &reason));
  }

  // Optional runtime.steam_depot pin: valid & rejected shapes.
  {
    const std::string pinned = Replace(
        kManifest,
        R"("folders": { "x86": "x86", "x64": "lib64/Example Runtime" })",
        R"("folders": { "x86": "x86", "x64": "lib64/Example Runtime" }, "steam_depot": { "depot_id": 1899671, "manifest_id": "2664286918078880347", "file": "Redistributables/Social-Club-Setup.exe", "sha256": "d1fa5e7f121d74322d5671075a4fad803ee7746517e69cc06043c0848bb857c8", "version": "2.4.0.319" })");
    PublisherStageManifest m;
    CHECK(ParsePublisherStageManifest(pinned, &m, &reason));
    CHECK(m.runtime && m.runtime->steam_depot);
    CHECK(m.runtime->steam_depot->depot_id == 1899671);
    CHECK(m.runtime->steam_depot->manifest_id == 2664286918078880347ULL);
    CHECK(m.runtime->steam_depot->file == "Redistributables/Social-Club-Setup.exe");
    CHECK(m.runtime->steam_depot->version == "2.4.0.319");
    CHECK(!Parses(Replace(pinned, R"("depot_id": 1899671)", R"("depot_id": 0)"), &reason));
    CHECK(!Parses(Replace(pinned, R"("manifest_id": "2664286918078880347")", R"("manifest_id": "abc")"), &reason));
    CHECK(!Parses(Replace(pinned, R"("sha256": "d1fa5e7f121d74322d5671075a4fad803ee7746517e69cc06043c0848bb857c8")",
                          R"("sha256": "deadbeef")"), &reason));
    CHECK(!Parses(Replace(pinned, R"("version": "2.4.0.319")", R"("version": "../2.4")"), &reason));
  }

  // An EA app copy added from a folder has no Steam app ID: the title whose vars.content_ids (a comma-separated list)
  // names one of the content IDs from its installerdata.xml serves it, under that title's key.
  {
    const std::string ea = R"({ "version": 1,
      "titles": { "1237970": { "arch": "x64", "args": "", "program": "Titanfall2.exe", "vars": { "content_ids": "1039093" } },
                  "1328670": { "arch": "x64", "args": "", "vars": { "content_ids": "198196, 1050000" } },
                  "1262560": { "arch": "x86", "args": "" } },
      "files": [ { "source": "w.dll", "target": "wintrust.dll" } ] })";
    PublisherStageManifest served;
    CHECK(ParsePublisherStageManifest(ea, &served, &reason));
    std::string app;
    const auto titanfall = PublisherTitleForContentIds(served, {"1039093"}, &app);
    CHECK(titanfall && titanfall->program == "Titanfall2.exe" && app == "1237970");
    // Any ID of the list, with spaces after the commas; the copy may list other IDs too.
    CHECK(PublisherTitleForContentIds(served, {"5", "1050000"}, &app) && app == "1328670");
    CHECK(PublisherTitleForContentIds(served, {"198196"}, &app) && app == "1328670");
    // A copy whose IDs no title names (or only part of one) is left as it is; *app_id isn't touched.
    app = "unchanged";
    CHECK(!PublisherTitleForContentIds(served, {"71530"}, &app) && app == "unchanged");
    CHECK(!PublisherTitleForContentIds(served, {"98196", "103909"}, &app) && app == "unchanged");
    CHECK(!PublisherTitleForContentIds(served, {}, &app) && !PublisherTitleForContentIds(served, {""}, &app));
    // Two titles naming the copy: neither is chosen.
    PublisherStageManifest twice;
    CHECK(ParsePublisherStageManifest(Replace(ea, R"("content_ids": "198196, 1050000")", R"("content_ids": "1039093")"),
                                      &twice, &reason));
    CHECK(!PublisherTitleForContentIds(twice, {"1039093"}, &app) && app == "unchanged");
  }

  // An EA game from any store (Game settings › EA app): the pack's entry by Steam app ID, then by content IDs; a game
  // it doesn't list gets the default title when the player turned it on, or left it automatic and the game has EA's
  // licence check, with the game's arch and its content IDs and name in the vars the ini lines use.
  {
    const std::string ea = R"({ "version": 1,
      "titles": { "1237970": { "arch": "x64", "args": "", "vars": { "content_ids": "1039093", "title": "Titanfall 2" } },
                  "1262560": { "arch": "x86", "args": "", "vars": { "content_ids": "71530", "title": "NFS" } } },
      "default_title": { "status": "untested", "args": "", "vars": { "content_ids": "", "title": "" } },
      "files": [ { "source": "w.dll", "target": "wintrust.dll" } ],
      "ini": { "target": "pdea.ini", "lines": [ "content_ids=${title.content_ids}", "title=${title.title}" ] } })";
    PublisherStageManifest served;
    CHECK(ParsePublisherStageManifest(ea, &served, &reason));
    std::string app;
    bool unlisted = true;
    const auto x64 = std::optional<StageArch>(StageArch::kX64);
    // Listed by Steam app ID: its own key.
    auto title = EAPublisherTitleFor(served, "1237970", {}, "", PublisherChoice::kAuto, x64, false, &app, &unlisted);
    CHECK(title && title->vars.at("title") == "Titanfall 2" && app.empty() && !unlisted);
    // Listed by content ID, from another store or a Steam copy listed under another app ID.
    title = EAPublisherTitleFor(served, "", {"71530"}, "", PublisherChoice::kAuto, std::nullopt, false, &app, &unlisted);
    CHECK(title && title->arch == StageArch::kX86 && app == "1262560" && !unlisted);
    title = EAPublisherTitleFor(served, "999", {"71530"}, "", PublisherChoice::kOn, x64, true, &app, &unlisted);
    CHECK(title && app == "1262560" && !unlisted);
    // Off serves none, a listed game included.
    CHECK(!EAPublisherTitleFor(served, "1237970", {"1039093"}, "", PublisherChoice::kOff, x64, true, &app, &unlisted));
    // Unlisted: automatic only with the licence check; on without it too.
    CHECK(!EAPublisherTitleFor(served, "", {"1001"}, "Game", PublisherChoice::kAuto, x64, false, &app, &unlisted) &&
          !unlisted && app.empty());
    title = EAPublisherTitleFor(served, "", {"1001", "1002_pc"}, "Battlefield\t1", PublisherChoice::kAuto, x64, true,
                                &app, &unlisted);
    CHECK(title && unlisted && app.empty() && title->untested && title->arch == StageArch::kX64);
    CHECK(title->vars.at("content_ids") == "1001,1002_pc" && title->vars.at("title") == "Battlefield 1");
    std::vector<std::string> lines;
    CHECK(ExpandPublisherStageIni(served, *title, "", &lines, &reason));
    CHECK(lines.size() == 2 && lines[0] == "content_ids=1001,1002_pc" && lines[1] == "title=Battlefield 1");
    title = EAPublisherTitleFor(served, "", {"1001"}, "Game", PublisherChoice::kOn, StageArch::kX86, false, &app, &unlisted);
    CHECK(title && unlisted && title->arch == StageArch::kX86);
    // Not served: no arch (not a Windows program), no content ID, or a pack without a default title.
    CHECK(!EAPublisherTitleFor(served, "", {"1001"}, "Game", PublisherChoice::kOn, std::nullopt, true, &app, &unlisted));
    CHECK(!EAPublisherTitleFor(served, "", {}, "Game", PublisherChoice::kOn, x64, true, &app, &unlisted));
    CHECK(!EAPublisherTitleFor(served, "", {"", "a,b"}, "Game", PublisherChoice::kOn, x64, true, &app, &unlisted));
    PublisherStageManifest listed_only;
    CHECK(ParsePublisherStageManifest(Replace(ea, R"("default_title": { "status": "untested", "args": "", "vars": { "content_ids": "", "title": "" } },)", ""),
                                      &listed_only, &reason));
    CHECK(!EAPublisherTitleFor(listed_only, "", {"1001"}, "Game", PublisherChoice::kOn, x64, true, &app, &unlisted));
    // Values stay one line of up to 256 bytes: as many content IDs as fit, the name cut on a character boundary.
    std::vector<std::string> many(40, "1234567");
    std::string name(255, 'a');
    name += "\xc3\xa9";  // é across the 256th byte
    title = EAPublisherTitleFor(served, "", many, name, PublisherChoice::kOn, x64, true, &app, &unlisted);
    CHECK(title && title->vars.at("content_ids").size() <= 256 && title->vars.at("content_ids").size() > 200);
    CHECK(title->vars.at("title") == std::string(255, 'a'));
    CHECK(ExpandPublisherStageIni(served, *title, "", &lines, &reason));

    // The ID the player owns goes first: EA refuses a licence for another one (Mass Effect 2 lists 1003291 first).
    const auto ids_for = [&](const std::string& app_id, const std::vector<std::string>& ids, const std::string& owned) {
      const auto served_title =
          EAPublisherTitleFor(served, app_id, ids, "Game", PublisherChoice::kAuto, x64, true, &app, &unlisted, owned);
      return served_title ? served_title->vars.at("content_ids") : std::string("-");
    };
    CHECK(ids_for("", {"1003291", "1005288", "1003290"}, "1005288") == "1005288,1003291,1003290" && unlisted);
    CHECK(ids_for("", {"1005288", "1003291"}, "1005288") == "1005288,1003291");
    // As the game spells it, where the library's value has '-' for '_' and small letters.
    CHECK(ids_for("", {"1001", "OFB_1002_PC"}, "ofb-1002-pc") == "OFB_1002_PC,1001");
    // Not one of the game's, or a copy that isn't from the EA store: their order.
    CHECK(ids_for("", {"1003291", "1005288"}, "777") == "1003291,1005288");
    CHECK(ids_for("", {"1003291", "1005288"}, "") == "1003291,1005288");
    // Never the one left out when they don't all fit.
    many.clear();
    for (int i = 0; i < 40; ++i) many.push_back(std::to_string(1000000 + i));
    CHECK(ids_for("", many, "").find("1000039") == std::string::npos);
    CHECK(ids_for("", many, "1000039").rfind("1000039,1000000,1000001,", 0) == 0 && ids_for("", many, "1000039").size() <= 256);
    // A game the pack lists: its own list, with the player's ID first whether or not the list has it.
    PublisherStageManifest several;
    CHECK(ParsePublisherStageManifest(Replace(ea, R"("content_ids": "71530")", R"("content_ids": "71530, 71531")"), &several, &reason));
    served = several;
    CHECK(ids_for("", {"71530", "71531"}, "71531") == "71531,71530" && app == "1262560" && !unlisted);
    CHECK(ids_for("", {"71530", "71532"}, "71532") == "71532,71530,71531" && app == "1262560" && !unlisted);
    CHECK(ids_for("", {"71530", "71531"}, "") == "71530, 71531");
    CHECK(ids_for("1262560", {"71530", "71531"}, "") == "71530, 71531");
    // A list that already fills the value loses its last ones instead.
    std::string full;
    for (int i = 0; i < 32; ++i) full += (i ? "," : "") + std::to_string(2000000 + i);
    full += "0";  // 256 bytes
    PublisherStageManifest packed;
    CHECK(full.size() == 256 && ParsePublisherStageManifest(Replace(ea, R"("content_ids": "71530")", "\"content_ids\": \"" + full + "\""),
                                                            &packed, &reason));
    served = packed;
    const auto cut = ids_for("", {"2000000", "71532"}, "71532");
    CHECK(cut.rfind("71532,2000000,", 0) == 0 && cut.size() <= 256);
  }

  // 1-step GET header exchange (signin.exchange with token_header, no auth_url/auth_form/token_form).
  {
    const std::string header_exchange = R"json({
      "version": 1,
      "account": {
        "name": "Example",
        "display_fields": ["name"],
        "stage_fields": ["ticket"],
        "stage_extra_fields": ["sessionId"],
        "stage_pattern": { "charset": "token", "min": 10, "max": 256 },
        "max_bytes": 4096
      },
      "signin": {
        "page": "signin.html",
        "exchange": {
          "token_field": "ssoId",
          "token_url": "https://example.invalid/sso/refresh",
          "token_header": "X-Sso-Id",
          "token_headers": { "X-App-Id": "app-1", "Accept": "application/json" },
          "fields": ["ticket", "sessionId", "name"]
        }
      },
      "titles": { "100": { "arch": "x64", "args": "" } },
      "files": [{ "source": "a.dll", "target": "a.dll" }],
      "credential_file": "tok.txt"
    })json";
    PublisherStageManifest hx;
    CHECK(ParsePublisherStageManifest(header_exchange, &hx, &reason));
    CHECK(hx.signin_exchange && hx.signin_exchange->token_header == "X-Sso-Id" &&
          hx.signin_exchange->auth_url.empty() && hx.signin_exchange->token_headers.size() == 2);
    // Rejects mixing token_header with auth_url or duplicating token_header in token_headers.
    CHECK(!Parses(Replace(header_exchange, R"("token_header": "X-Sso-Id",)",
                          R"("token_header": "X-Sso-Id", "auth_url": "https://example.invalid/auth",)"), &reason));
    CHECK(!Parses(Replace(header_exchange, R"("X-App-Id": "app-1",)", R"("x-sso-id": "dup",)"), &reason));
    CHECK(!Parses(Replace(header_exchange, R"("token_header": "X-Sso-Id",)", ""), &reason));

    // 1-step POST JSON header exchange (token_prefix + token_json_body) and header_fields + json_body refresh.
    const std::string post_exchange = Replace(
        Replace(header_exchange, R"("token_header": "X-Sso-Id",)",
                R"("token_header": "Authorization", "token_prefix": "Basic ", "token_json_body": "{\"rememberMe\":true}",)"),
        R"("titles":)",
        R"("refresh": {
          "url": "https://example.invalid/sessions",
          "headers": { "X-App-Id": "app-1" },
          "header_fields": { "Authorization": { "field": "rememberMeTicket", "prefix": "rm_v1 t=" } },
          "json_body": "{\"rememberMe\":true}",
          "fields": ["ticket", "sessionId", "rememberMeTicket"],
          "expired_statuses": [401, 403],
          "every_hours": 2,
          "before_launch_minutes": 90
        }, "titles":)");
    PublisherStageManifest px;
    CHECK(ParsePublisherStageManifest(post_exchange, &px, &reason));
    CHECK(px.signin_exchange && px.signin_exchange->token_prefix == "Basic " &&
          px.signin_exchange->token_json_body == R"({"rememberMe":true})");
    CHECK(px.refresh && px.refresh->header_fields.size() == 1 &&
          px.refresh->header_fields[0].header == "Authorization" &&
          px.refresh->header_fields[0].field == "rememberMeTicket" &&
          px.refresh->header_fields[0].prefix == "rm_v1 t=" &&
          px.refresh->json_body == R"({"rememberMe":true})");
    // Rejects duplicate header between refresh.headers and refresh.header_fields, and mixing json_body with form.
    CHECK(!Parses(Replace(post_exchange, R"("X-App-Id": "app-1")", R"("authorization": "dup")"), &reason));
    CHECK(!Parses(Replace(post_exchange, R"("json_body": "{\"rememberMe\":true}",)",
                          R"("form": { "a": "b" }, "json_body": "{\"rememberMe\":true}",)"), &reason));
    CHECK(!Parses(Replace(post_exchange, R"("token_header": "Authorization", )", ""), &reason));
  }

  // From a folder: a regular file, links not followed.
  const auto root = fs::temp_directory_path() / ("playden-manifest-" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root / "pack");
  CHECK(!LoadPublisherStageManifest((root / "pack").string(), &manifest, &reason));
  std::ofstream(root / "real.json", std::ios::binary) << kManifest;
  fs::create_symlink(root / "real.json", root / "pack/stage.json");
  CHECK(!LoadPublisherStageManifest((root / "pack").string(), &manifest, &reason));
  fs::remove(root / "pack/stage.json");
  fs::copy_file(root / "real.json", root / "pack/stage.json");
  manifest = {};
  CHECK(LoadPublisherStageManifest((root / "pack").string(), &manifest, &reason));
  CHECK(manifest.titles.count("4000") == 1);
  fs::remove_all(root);
  return 0;
}
