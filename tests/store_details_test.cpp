// store_details_test.cpp - Steam store details parsing and the fetch service.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#include "steam/store_details_service.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "steam_id.h"

using namespace playden::steam;
using playden::GameId;
using playden::Store;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

int main() {
  const std::string body =
      R"({"220":{"success":true,"data":{"steam_appid":220,"short_description":"<b>Half-Life 2</b> &amp; friends:\n )"
      R"(the &quot;best&quot;  game.","controller_support":"full","genres":[{"id":"1","description":"Action"}]}}})";
  const auto details = ParseStoreDetails(220, body);
  CHECK(details && details->id == SteamId(220));
  CHECK(details->description == "Half-Life 2 & friends: the \"best\" game.");
  CHECK(details->genres == std::vector<std::string>{"Action"} && details->controller_support == "full");
  CHECK(!details->vac);  // no categories
  // Category 8 is "Valve Anti-Cheat enabled".
  const auto vac = ParseStoreDetails(240, R"({"240":{"success":true,"data":{"steam_appid":240,"categories":[)"
                                          R"({"id":1,"description":"Multi-player"},{"id":8,"description":"Valve Anti-Cheat enabled"}]}}})");
  CHECK(vac && vac->vac);
  const auto other = ParseStoreDetails(240, R"({"240":{"success":true,"data":{"steam_appid":240,"categories":[{"id":2,"description":"Single-player"}]}}})");
  CHECK(other && !other->vac);
  // The DRM and account notices (#1418): in Steam's words, absent when missing, blank or not a string.
  CHECK(details->drm_notice.empty() && details->account_notice.empty());
  const auto titanfall = ParseStoreDetails(
      1237970, R"({"1237970":{"success":true,"data":{"steam_appid":1237970,)"
               R"("drm_notice":"EA on-line activation and Origin client software installation and background use required",)"
               R"j("ext_user_account_notice":"EA Account (Supports Linking to Steam Account)"}}})j");
  CHECK(titanfall && titanfall->drm_notice ==
                         "EA on-line activation and Origin client software installation and background use required");
  CHECK(titanfall->account_notice == "EA Account (Supports Linking to Steam Account)");
  const auto denuvo = ParseStoreDetails(
      990080, R"({"990080":{"success":true,"data":{"steam_appid":990080,"drm_notice":"  Denuvo Anti-Tampering\n"}}})");
  CHECK(denuvo && denuvo->drm_notice == "Denuvo Anti-Tampering" && denuvo->account_notice.empty());
  // Steam's wording, case and punctuation stay as they are, but its HTML does not: entities decode once, and a '<'
  // or '&' that is not markup stays text.
  const auto verbatim = ParseStoreDetails(
      234140, R"({"234140":{"success":true,"data":{"steam_appid":234140,)"
              R"("drm_notice":"Denuvo Antitamper &amp; Arxan &lt;v2&gt; &amp;lt; R&D <3 &#39;x&#x27; &bogus; 1 < 2"}}})");
  CHECK(verbatim && verbatim->drm_notice == "Denuvo Antitamper & Arxan <v2> &lt; R&D <3 'x' &bogus; 1 < 2");
  // Steam joins lines with <br> (Watch Dogs 2, Far Cry 5 as the store sends them): each is a line of its own.
  const auto watch_dogs = ParseStoreDetails(
      447040, R"({"447040":{"success":true,"data":{"steam_appid":447040,)"
              R"("drm_notice":"Denuvo Anti-tamper<br>5 different PC within a day machine activation limit",)"
              R"j("ext_user_account_notice":"Uplay (Supports Linking to Steam Account)"}}})j");
  CHECK(watch_dogs && watch_dogs->drm_notice == "Denuvo Anti-tamper\n5 different PC within a day machine activation limit");
  CHECK(watch_dogs->account_notice == "Uplay (Supports Linking to Steam Account)");
  const auto far_cry = ParseStoreDetails(
      552520, R"({"552520":{"success":true,"data":{"steam_appid":552520,"drm_notice":"Denuvo<br>5 machine activation limit"}}})");
  CHECK(far_cry && far_cry->drm_notice == "Denuvo\n5 machine activation limit");
  // Any spelling of <br>; other tags go; no empty line, no spaces at a line's ends, none at the notice's ends.
  const auto breaks = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,)"
           R"("drm_notice":"<br> <BR/>Requires <a href=\"https://example.com\">3rd-Party Account</a>:  <b>Ubisoft</b> <br />)"
           R"(<br\t/> <Br>\n Online  activation <bR>",)"
           R"("ext_user_account_notice":"<p>One</p><broken>Two<!-- note -->Three<span>s</SPAN> <bold>x"}}})");
  CHECK(breaks && breaks->drm_notice == "Requires 3rd-Party Account: Ubisoft\nOnline activation");
  CHECK(breaks->account_notice == "One Two Threes x");  // <broken> is not <br>
  // A '>' inside a quoted attribute or a comment does not end the tag; a name that only starts like br or span is
  // another tag; no-break spaces of every spelling are spaces; zero-padded and multibyte code points decode.
  const auto edges = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,)"
           R"("drm_notice":"<a title='x > y'>Account</a>:<!-- a > b -->ok A<br-note>B<span-box>C</span-box>D",)"
           R"("ext_user_account_notice":"&#00000039;&#xE9;&#x2122;&#x1F3AE;é &#1114112; &#xD800;"}}})");
  CHECK(edges && edges->drm_notice == "Account: ok A B C D");
  CHECK(edges->account_notice == "'\xC3\xA9\xE2\x84\xA2\xF0\x9F\x8E\xAE\xC3\xA9 &#1114112; &#xD800;");
  for (const char* blank_space : {"&#160;", "&#xA0;", " ", "&nbsp;<br>&#xa0;"}) {
    const auto spaces = ParseStoreDetails(240, std::string(R"({"240":{"success":true,"data":{"steam_appid":240,"drm_notice":")") +
                                                   blank_space + "\"}}}");
    CHECK(spaces && spaces->drm_notice.empty());
  }
  // A quote never closed inside a tag: the tag ends at its first '>', and later tags still go.
  const auto quote = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,"drm_notice":"<a title=don't>Uplay</a><br>Online <b>only</b>"}}})");
  CHECK(quote && quote->drm_notice == "Uplay\nOnline only");
  // A '<' never closed is text, and the rest after it stays text too, in one pass however many there are.
  std::string unclosed = R"({"240":{"success":true,"data":{"steam_appid":240,"drm_notice":"a <b c)";
  for (int index = 0; index < 100000; ++index) unclosed += " <b";
  unclosed += R"( <i d"}}})";
  const auto open_tags = ParseStoreDetails(240, unclosed);
  CHECK(open_tags && open_tags->drm_notice.substr(0, 7) == "a <b c " && open_tags->drm_notice.size() > 300000);
  // Inline tags join what they wrap: "<b>Action</b><i>RPG</i>" reads as the store shows it.
  const auto genres = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,"genres":[{"description":"<b>Action</b><i>RPG</i>"},{"description":"A<p>B"}]}}})");
  CHECK(genres && genres->genres == (std::vector<std::string>{"ActionRPG", "A B"}));
  // Nothing but markup and spaces: no notice.
  const auto markup = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,"drm_notice":"<br><br/>&nbsp;<b> </b>"}}})");
  CHECK(markup && markup->drm_notice.empty());
  // The description and genres stay on one line: a <br> there is a space.
  const auto described = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,"short_description":"One<br>two","genres":[{"description":"A<br/>B"}]}}})");
  CHECK(described && described->description == "One two" && described->genres == std::vector<std::string>{"A B"});
  const auto blank = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,"drm_notice":"","ext_user_account_notice":" \n "}}})");
  CHECK(blank && blank->drm_notice.empty() && blank->account_notice.empty());
  const auto wrong = ParseStoreDetails(
      240, R"({"240":{"success":true,"data":{"steam_appid":240,"drm_notice":7,"ext_user_account_notice":null}}})");
  CHECK(wrong && wrong->drm_notice.empty() && wrong->account_notice.empty());
  CHECK(!ParseStoreDetails(221, body));  // another game's answer
  CHECK(!ParseStoreDetails(220, R"({"220":{"success":false}})"));
  CHECK(!ParseStoreDetails(220, R"({"220":{"success":true,"data":{"steam_appid":221}}})"));
  CHECK(!ParseStoreDetails(220, "not json"));
  CHECK(StoreDetailsUrl(220) == "https://store.steampowered.com/api/appdetails?appids=220&l=english");

  std::atomic<int> fetches{0};
  StoreDetailsService service([&](const std::string& url, const std::atomic<bool>&) -> std::optional<std::string> {
    ++fetches;
    if (url == StoreDetailsUrl(220)) return body;
    return std::nullopt;
  });
  service.Request(SteamId(220));
  service.Request(SteamId(220));  // asked once per run
  service.Request(SteamId(999));  // fails: nothing comes back
  std::vector<StoreDetails> results;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((results.empty() || fetches < 2) && std::chrono::steady_clock::now() < deadline) {
    for (auto& item : service.Pump()) results.push_back(std::move(item));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(results.size() == 1 && results[0].id == SteamId(220) && fetches == 2);

  // Another store's games: ignored while no resolver answers for that store, then asked through it, once each.
  const GameId epic{Store::kEpic, "2ba194d11eb24831b69c9de7a9706945"};
  const GameId gog{Store::kGog, "1207658924"};
  service.Request(epic);  // no Epic resolver yet: not asked, not remembered
  std::atomic<int> resolved{0};
  std::atomic<bool> known{false};
  service.SetResolver(Store::kEpic, [&](GameId id, const std::atomic<bool>&) -> StoreDetailsService::Resolved {
    ++resolved;
    if (!known) return {std::nullopt, true};  // can't tell yet: the next Request asks again
    StoreDetails details;
    details.id = GameId::Steam(1);  // the service answers for the game asked, whatever the resolver says
    details.description = "Come home to Possum Springs.";
    details.genres = {"Adventure"};
    details.controller_support = id == epic ? "full" : "";
    return {details, false};
  });
  service.Request(epic);
  const auto first_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resolved < 1 && std::chrono::steady_clock::now() < first_deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  CHECK(resolved == 1 && service.Pump().empty());
  known = true;
  service.Request(gog);  // GOG has no resolver: never asked
  results.clear();
  const auto epic_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (results.empty() && std::chrono::steady_clock::now() < epic_deadline) {
    service.Request(epic);  // let through again once the "not yet" is handled, then asked once per run
    for (auto& item : service.Pump()) results.push_back(std::move(item));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  service.Request(epic);
  service.Shutdown();
  CHECK(results.size() == 1 && results[0].id == epic && results[0].controller_support == "full");
  CHECK(results[0].description == "Come home to Possum Springs." && resolved == 2 && fetches == 2);
  std::puts("store details tests passed");
  return 0;
}
