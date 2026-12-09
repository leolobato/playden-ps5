// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/account_key.h"
#include "epic/art_url.h"
#include "homebrew/artwork_backend.hpp"
#include "homebrew/browse.hpp"
#include "homebrew/controller.hpp"
#include "homebrew/epic_wiring.hpp"
#include "homebrew/simulation.hpp"
#include "homebrew/store_art.hpp"
#include "steam/store_details_service.h"
#include "stores/library_source.h"
#include "stores/registry.h"
#include "stores/steam.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace playden;
using namespace playden::homebrew;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

constexpr char kAccountA[] = "0f8fad5bd9cb469fa16570867728950e";
constexpr char kAccountB[] = "7c9e6679742540de944be07fc1f90ae7";
constexpr char kEpicGameA[] = "11111111111111111111111111111111";
constexpr char kEpicGameB[] = "22222222222222222222222222222222";

// Minimal valid 1x1 PNG.
const std::vector<std::uint8_t> kTinyPng = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00,
    0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D,
    0xB4, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

steam::HttpResponse Json(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

class NoSteamSession final : public SessionRepository {
 public:
  Result<std::optional<StoredSession>> Load() const override {
    return Result<std::optional<StoredSession>>::Success(std::nullopt);
  }
  Result<void> Save(const StoredSession&) const override { return Result<void>::Success(); }
  Result<void> Clear() const override { return Result<void>::Success(); }
};

class NoSteamSignIn final : public steam::AuthBackend {
 public:
  steam::AuthResult AuthenticateQr(const std::atomic<bool>&, const steam::ChallengeCallback&) override {
    return {steam::AuthError::kCanceled, std::nullopt};
  }
  steam::AuthResult Restore(const StoredSession&, const std::atomic<bool>&) override {
    return {steam::AuthError::kCanceled, std::nullopt};
  }
};

class NoSteamLibrary final : public stores::LibrarySource {
 public:
  Store store() const override { return Store::kSteam; }
  std::uint64_t Refresh(std::uint64_t, std::uint64_t) override { return 0; }
  std::uint64_t LoadCached(std::uint64_t, std::uint64_t) override { return 0; }
  std::uint64_t Clear(std::uint64_t, std::uint64_t) override { return 0; }
  void Invalidate(std::uint64_t) override {}
  void Shutdown() override {}
  std::vector<LibraryEvent> Pump(std::size_t) override { return {}; }
};

template <typename Pred>
void SpinUntil(Controller& controller, Pred&& pred) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    controller.Tick();
    if (pred()) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  controller.Tick();
  CHECK(pred());
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 3);
  const std::filesystem::path fixtures(argv[1]);
  const std::filesystem::path root(argv[2]);
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  const auto user_root = root / "user";
  const auto lib_root = root / "lib";
  const auto logs_root = root / "logs";
  const auto art_root = root / "art";
  std::filesystem::create_directories(user_root);
  std::filesystem::create_directories(lib_root);
  std::filesystem::create_directories(logs_root);
  std::filesystem::create_directories(art_root);

  // 0. Manage DLC starts from an Epic install record's DLC (#1483): the selected ones are installed, the excluded ones
  //    turned off; a record without the epic object, or of another store's game, says nothing about Epic DLC.
  {
    const GameId game = GameId::Epic(kEpicGameA);
    installs::InstalledRecord record;
    installs::EpicRecord epic;
    epic.catalog_item_id = kEpicGameA;
    epic.selected_dlc = {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", kEpicGameA};
    epic.excluded_dlc = {"cccccccccccccccccccccccccccccccc", "not-an-id"};
    record.epic = epic;
    LiveInstalledGame live;
    ApplyRecordDlc(game, record, &live);
    CHECK(live.dlc_known);
    CHECK((live.installed_dlc == std::vector<GameId>{GameId::Epic("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
                                                     GameId::Epic("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")}));
    CHECK((live.excluded_dlc == std::vector<GameId>{GameId::Epic("cccccccccccccccccccccccccccccccc")}));
    LiveInstalledGame none;
    ApplyRecordDlc(game, installs::InstalledRecord{}, &none);
    CHECK(!none.dlc_known && none.installed_dlc.empty());
    LiveInstalledGame gog;
    ApplyRecordDlc(GameId::Gog(1900000001), record, &gog);
    CHECK(!gog.dlc_known);
  }

  // 1. Disabled + stay_signed_in=false deletes any leftover session file and makes nothing.
  {
    epic::SessionStore seed({user_root.string(), true, {}});
    epic::StoredSession s;
    s.account_id = kAccountA;
    s.display_name = "Leftover";
    s.refresh_token = "old_ref";
    s.refresh_expires_at = 1'900'000'000;
    s.generation = 1;
    s.kept = true;
    CHECK(seed.Save(s).ok);
    CHECK(std::filesystem::exists(user_root / "epic" / "session"));

    EpicWiringConfig off_cfg;
    off_cfg.enabled = false;
    off_cfg.stay_signed_in = false;
    off_cfg.user_root = user_root.string();
    off_cfg.log_directory = logs_root.string();
    auto none = MakeEpicServices(std::move(off_cfg));
    CHECK(none == nullptr);
    CHECK(!std::filesystem::exists(user_root / "epic" / "session"));
  }

  // 1b. Epic off (no services) but a session kept from when it was on: turning Stay signed in off deletes it at once;
  // turning it on leaves it.
  {
    epic::SessionStore seed({user_root.string(), true, {}});
    epic::StoredSession s;
    s.account_id = kAccountA;
    s.display_name = "Kept";
    s.refresh_token = "kept_ref";
    s.refresh_expires_at = 1'900'000'000;
    s.generation = 1;
    s.kept = true;
    CHECK(seed.Save(s).ok);
    ApplyEpicStaySignedIn(nullptr, true, user_root.string(), logs_root.string());
    CHECK(std::filesystem::exists(user_root / "epic" / "session"));
    ApplyEpicStaySignedIn(nullptr, false, user_root.string(), logs_root.string());
    CHECK(!std::filesystem::exists(user_root / "epic" / "session"));
  }

  // 2. Epic-only first run (Web access OFF!) -> device-code sign-in -> Library -> offline restart -> A->B switch + 3 stores!
  std::mutex mu;
  bool approve_device = false;
  bool current_is_b = false;
  bool offline = false;

  const auto make_tx = [&]() -> epic::Transport {
    return [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
      std::lock_guard<std::mutex> lk(mu);
      if (offline) {
        steam::HttpResponse down;
        down.error = steam::HttpError::kInitializationFailed;
        return down;
      }
      const std::string_view body(reinterpret_cast<const char*>(req.body.data()), req.body.size());
      if (body.find("grant_type=client_credentials") != std::string::npos) {
        return Json(200, R"({"access_token":"sw_tok","expires_in":3600})");
      }
      if (req.url.find("/oauth/deviceAuthorization") != std::string::npos) {
        return Json(
            200,
            R"({"user_code":"EPIC2026","device_code":"DEV_SECRET_2026","verification_uri":"https://www.epicgames.com/activate","verification_uri_complete":"https://www.epicgames.com/activate?userCode=EPIC2026","expires_in":600,"interval":2})");
      }
      if (body.find("grant_type=device_code") != std::string::npos) {
        if (!approve_device) {
          return Json(400, R"({"errorCode":"errors.com.epicgames.account.oauth.authorization_pending"})");
        }
        return Json(200, current_is_b
                             ? R"({"access_token":"c_b","expires_in":3600,"refresh_token":"cr_b","account_id":"7c9e6679742540de944be07fc1f90ae7","displayName":"PlayerB"})"
                             : R"({"access_token":"c_a","expires_in":3600,"refresh_token":"cr_a","account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"PlayerA"})");
      }
      if (req.url.find("/oauth/exchange") != std::string::npos) {
        return Json(200, R"({"code":"EX_2026","expiresInSeconds":300})");
      }
      if (body.find("grant_type=exchange_code") != std::string::npos ||
          body.find("grant_type=refresh_token") != std::string::npos) {
        return Json(200, current_is_b
                             ? R"({"access_token":"l_b","expires_in":7200,"refresh_token":"lr_b","refresh_expires":28800,"account_id":"7c9e6679742540de944be07fc1f90ae7","displayName":"PlayerB"})"
                             : R"({"access_token":"l_a","expires_in":7200,"refresh_token":"lr_a","refresh_expires":28800,"account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"PlayerA"})");
      }
      if (req.url.find("/oauth/sessions/kill/") != std::string::npos) {
        return Json(204, "");
      }
      if (req.url.find("/launcher/api/public/assets/Windows") != std::string::npos) {
        return Json(200, current_is_b
                             ? R"([{"appName":"LoopHero","labelName":"Live-Windows","buildVersion":"1.1","catalogItemId":"22222222222222222222222222222222","namespace":"ns_b"}])"
                             : R"([{"appName":"Delores","labelName":"Live-Windows","buildVersion":"1.0","catalogItemId":"11111111111111111111111111111111","namespace":"ns_a"}])");
      }
      if (req.url.find("/library/api/public/items") != std::string::npos) {
        return Json(200, R"({"records":[],"responseMetadata":{}})");
      }
      if (req.url.find("/catalog/api/shared/namespace/ns_a/") != std::string::npos) {
        return Json(
            200,
            R"({"11111111111111111111111111111111":{"id":"11111111111111111111111111111111","namespace":"ns_a","title":"Delores","keyImages":[{"type":"DieselGameBoxTall","url":"https://cdn1.epicgames.com/offer/ns_a/delores_tall.jpg"},{"type":"DieselGameBox","url":"https://cdn1.epicgames.com/offer/ns_a/delores_wide.jpg"}],"categories":[{"path":"games"}]}})");
      }
      if (req.url.find("/catalog/api/shared/namespace/ns_b/") != std::string::npos) {
        return Json(
            200,
            R"({"22222222222222222222222222222222":{"id":"22222222222222222222222222222222","namespace":"ns_b","title":"Loop Hero","categories":[{"path":"games"}]}})");
      }
      if (req.url == "https://launcher.store.epicgames.com/graphql") {
        const std::string body(req.body.begin(), req.body.end());
        // The player's collections need the token (PlayerA has one; PlayerB's can't be read); the store content is
        // public: no token goes there.
        if (body.find("playdenCollections") != std::string::npos) {
          if (current_is_b) return Json(503, "");
          return Json(200, R"({"data":{"Library":{"collection":{"collections":[{"name":"Oldies","collectionId":"c-1"}]}}}})");
        }
        if (body.find("playdenCollectionItems") != std::string::npos)
          return Json(200, R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"11111111111111111111111111111111"}],"responseMetadata":{}}}}}})");
        for (const auto& header : req.headers) CHECK(header.first != "Authorization");
        if (body.find("\"namespace\":\"ns_a\"") == std::string::npos) return Json(200, R"({"data":{"Catalog":{}}})");
        return Json(
            200,
            R"({"data":{"Catalog":{"searchStore":{"elements":[{"id":"o1","title":"Delores","description":"Delores is back home.","offerType":"BASE_GAME","items":[{"id":"11111111111111111111111111111111"}],"tags":[{"id":"1298"},{"id":"9549"},{"id":"1117"}]}]},"tags":{"elements":[{"id":"1298","name":"Puzzle","groupName":"genre"},{"id":"9549","name":"Controller Support","groupName":"feature"},{"id":"1117","name":"Adventure","groupName":"genre"}]}}}})");
      }
      return Json(404, "{}");
    };
  };

  Storage lib_storage(lib_root.string());
  {
    Simulation model(fixtures, root / "profile.json", ModelMode::Live);
    EpicWiringConfig cfg;
    cfg.enabled = true;
    cfg.stay_signed_in = true;
    cfg.fetch_remote_config = false;
    cfg.user_root = user_root.string();
    cfg.log_directory = logs_root.string();
    cfg.library_storage = &lib_storage;
    cfg.transport = make_tx;
    cfg.wait_poll = [](std::uint32_t, const std::atomic<bool>& cancel) {
      if (cancel.load()) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      return !cancel.load();
    };
    auto epic = MakeEpicServices(std::move(cfg));
    CHECK(epic != nullptr);

    NoSteamSession steam_sessions;
    NoSteamSignIn steam_sign_in;
    stores::Registry registry;
    registry.Add(std::make_unique<stores::SteamAccount>(steam_sign_in, steam_sessions));
    registry.Add(std::make_unique<NoSteamLibrary>());
    epic->Register(registry, model);
    CHECK(model.EpicStoreEnabled());
    CHECK(model.StoreInstalls(Store::kEpic));

    Controller controller(model, registry);
    SpinUntil(controller, [&] { return model.state().account(Store::kEpic).authentication == AuthState::SignedOut; });
    {
      const auto pref_tok = model.BeginPreferencesLoad();
      PreferencesLoadResult loaded;
      loaded.preferences.web_access = false;
      CHECK(model.ApplyPreferences(pref_tok, loaded));
    }
    CHECK(!model.state().web_access);
    CHECK(model.state().navigation.route == Route::Startup);

    // Controller-only: step down to "Sign in to Epic" on Startup and press Cross (with Web Access OFF).
    for (int i = 0; i < 6 && model.state().navigation.focus_key != "startup-epic"; ++i) {
      CHECK(model.action("down"));
    }
    CHECK(model.state().navigation.focus_key == "startup-epic");
    CHECK(model.action("cross"));
    SpinUntil(controller, [&] { return model.state().account(Store::kEpic).user_code == "EPIC2026"; });
    CHECK(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().id == "epic-sign-in");
    CHECK(model.state().navigation.modals.back().link == "https://www.epicgames.com/activate?userCode=EPIC2026");
    CHECK(model.state().navigation.modals.back().link_caption == "Code: EPIC2026");

    {
      std::lock_guard<std::mutex> lk(mu);
      approve_device = true;
    }
    SpinUntil(controller, [&] {
      return model.state().account(Store::kEpic).authentication == AuthState::SignedIn &&
             !model.state().games.empty();
    });
    // Epic-only sign-in from Startup lands on Library with Delores!
    CHECK(model.state().navigation.route == Route::Library);
    CHECK(model.state().games.size() == 1 && model.state().games[0].id == (GameId{Store::kEpic, kEpicGameA}));
    // PlayerA's Epic collection comes with the library.
    SpinUntil(controller, [&] {
      return std::any_of(model.state().store_collections.begin(), model.state().store_collections.end(),
                         [](const StoreCollection& value) { return value.store == Store::kEpic && value.id == "c-1"; });
    });
    // Epic is a folder in the rail, named as Epic's own: opening it says Left closes Epic, not Steam.
    {
      const auto focus = [&] { return model.state().navigation.focus_key; };
      const auto legend = [&](const std::string& value) {
        const auto& legends = model.view().legends;
        return std::find(legends.begin(), legends.end(), value) != legends.end();
      };
      for (int i = 0; i < 8 && !model.state().navigation.library_rail_focused; ++i) model.action("left");
      for (int i = 0; i < 12 && focus() != "rail-store-epic"; ++i) model.action("down");
      CHECK(focus() == "rail-store-epic");
      CHECK(model.action("cross"));
      CHECK(legend("Left Close Epic") && !legend("Left Close Steam"));
      CHECK(model.action("left"));  // closes Epic again
      for (int i = 0; i < 8 && model.state().navigation.library_rail_focused; ++i) model.action("right");
      CHECK(!model.state().navigation.library_rail_focused);
    }

    // Its page asks Epic's store (by the namespace the library listed) for the description, genres and controller
    // support, as Steam's store details do.
    {
      steam::StoreDetailsService store_details(
          [](const std::string&, const std::atomic<bool>&) -> std::optional<std::string> { return std::nullopt; });
      store_details.SetResolver(Store::kEpic, epic->StoreDetailsResolver());
      controller.SetStoreDetails(&store_details);
      CHECK(model.state().games[0].description.empty());
      CHECK(model.action("cross"));  // open Delores' page
      CHECK(model.state().navigation.detail_id == std::optional<GameId>(GameId{Store::kEpic, kEpicGameA}));
      SpinUntil(controller, [&] { return !model.state().games[0].genres.empty(); });
      CHECK(model.state().games[0].description == "Delores is back home.");
      CHECK((model.state().games[0].genres == std::vector<std::string>{"Puzzle", "Adventure"}));
      CHECK(model.state().games[0].controller_support == "full");
      controller.SetStoreDetails(nullptr);
      store_details.Shutdown();
      CHECK(model.action("circle"));
      CHECK(model.state().navigation.route == Route::Library);
    }
    // A page opened before the store could tell (the library not refreshed yet) is asked again when it opens again.
    {
      steam::StoreDetailsService store_details(
          [](const std::string&, const std::atomic<bool>&) -> std::optional<std::string> { return std::nullopt; });
      std::atomic<int> asked{0};
      store_details.SetResolver(Store::kEpic, [&](GameId id, const std::atomic<bool>&) {
        steam::StoreDetailsService::Resolved resolved;
        if (++asked == 1) {
          resolved.ask_again = true;
          return resolved;
        }
        steam::StoreDetails details;
        details.id = id;
        details.genres = {"Asked again"};
        resolved.details = details;
        return resolved;
      });
      controller.SetStoreDetails(&store_details);
      controller.Tick();  // the controller sees the earlier page closed, as each frame does
      CHECK(model.action("cross"));
      SpinUntil(controller, [&] { return asked.load() == 1; });
      // The service lets the game through again right after the resolver returns.
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      CHECK(model.action("circle"));
      controller.Tick();
      CHECK(model.action("cross"));
      SpinUntil(controller, [&] {
        return !model.state().games[0].genres.empty() && model.state().games[0].genres[0] == "Asked again";
      });
      CHECK(asked.load() == 2);
      controller.SetStoreDetails(nullptr);
      store_details.Shutdown();
      CHECK(model.action("circle"));
    }

    // Verify Epic resized artwork URLs and HttpArtworkBackend cache + host allowlist!
    const std::string cover_url = CoverUrl(model.state().games[0]);
    const std::string hero_url = HeroUrl(model.state().games[0]);
    CHECK(epic::IsEpicArtUrl(cover_url, epic::EpicArtKind::kCover));
    CHECK(epic::IsEpicArtUrl(hero_url, epic::EpicArtKind::kHero));

    HttpArtworkBackend art_backend(
        [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
          steam::HttpResponse r;
          r.error = steam::HttpError::kNone;
          r.status_code = 200;
          r.body = kTinyPng;
          CHECK(req.url.find("resize=1") != std::string::npos);
          return r;
        },
        art_root.string());
    const std::atomic<bool> no_cancel{false};
    CHECK(art_backend.Load({1, GameId{Store::kEpic, kEpicGameA}, cover_url}, no_cancel).has_value());
    CHECK(!art_backend.Load({1, GameId{Store::kEpic, kEpicGameA}, "https://evil.example.com/x.jpg?h=800&resize=1&w=600"},
                            no_cancel)
               .has_value());

    // Switch account: sign out of A, sign in as B in a mixed Steam + GOG + Epic library!
    model.SetGogStoreEnabled(true);
    {
      LibraryUpdate steam_up;
      steam_up.source = Store::kSteam;
      steam_up.games = {{GameId::Steam(620), "Portal 2"}};
      steam_up.cache_available = true;
      steam_up.retrieved_at = 1700000000;
      model.UpdateLibrary(std::move(steam_up));

      LibraryUpdate gog_up;
      gog_up.source = Store::kGog;
      gog_up.games = {{GameId::Gog(1207658924), "The Witcher"}};
      gog_up.cache_available = true;
      gog_up.retrieved_at = 1700000000;
      model.UpdateLibrary(std::move(gog_up));
    }
    CHECK((library_store_scopes(model.state()) == std::vector<std::string>{"steam", "gog", "epic"}));

    // Navigate with controller buttons to Settings › Stores › Epic -> Sign out… -> Confirm.
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) {
      CHECK(model.action("r1"));
    }
    CHECK(model.state().navigation.route == Route::Settings);
    for (int i = 0; i < 30 && model.state().navigation.focus_key != "settings-store-epic"; ++i) {
      CHECK(model.action("down"));
    }
    CHECK(model.state().navigation.focus_key == "settings-store-epic");
    CHECK(model.action("cross"));  // open epic-account sheet
    CHECK(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().id == "epic-account");
    CHECK(model.action("down"));   // epic-signout-confirm
    CHECK(model.action("cross"));  // open confirmation dialog
    // Signing out empties the Epic library until the next sign-in, so the dialog must not promise installed games stay.
    CHECK(!model.state().navigation.modals.empty());
    CHECK(model.state().navigation.modals.back().body ==
          "Your Epic games leave the Library until you sign in again. Installed games that can run offline still start "
          "from their PS5 Home tiles.");
    CHECK(model.action("right"));  // confirm-destructive
    CHECK(model.action("cross"));
    SpinUntil(controller, [&] { return model.state().account(Store::kEpic).authentication == AuthState::SignedOut; });
    // Delores is gone, while Portal 2 (Steam) and The Witcher (GOG) remain!
    CHECK(model.state().games.size() == 2);
    const auto epic_collections = [&] {
      return std::count_if(model.state().store_collections.begin(), model.state().store_collections.end(),
                           [](const StoreCollection& value) { return value.store == Store::kEpic; });
    };
    // PlayerA's collections went with PlayerA's library.
    CHECK(epic_collections() == 0);

    {
      std::lock_guard<std::mutex> lk(mu);
      current_is_b = true;
      approve_device = true;
    }
    CHECK(model.action("cross"));  // open epic-account sheet
    CHECK(model.action("cross"));  // epic-sign-in
    SpinUntil(controller, [&] {
      return model.state().account(Store::kEpic).authentication == AuthState::SignedIn &&
             has_epic_games(model.state());
    });
    CHECK(model.state().account(Store::kEpic).display_name == "PlayerB");
    CHECK(model.state().games.size() == 3);
    // PlayerB's collections couldn't be read: PlayerA's never come back in their place.
    SpinUntil(controller, [&] { return model.state().account(Store::kEpic).last_sync != 0; });
    CHECK(epic_collections() == 0);

    controller.Shutdown();
  }

  // 3. Offline restart: PlayerB's cached Epic library survives without network!
  {
    std::lock_guard<std::mutex> lk(mu);
    offline = true;
  }
  {
    Simulation model(fixtures, root / "profile2.json", ModelMode::Live);
    EpicWiringConfig cfg;
    cfg.enabled = true;
    cfg.stay_signed_in = true;
    cfg.fetch_remote_config = false;
    cfg.user_root = user_root.string();
    cfg.log_directory = logs_root.string();
    cfg.library_storage = &lib_storage;
    cfg.transport = make_tx;
    auto epic = MakeEpicServices(std::move(cfg));
    NoSteamSession steam_sessions;
    NoSteamSignIn steam_sign_in;
    stores::Registry registry;
    registry.Add(std::make_unique<stores::SteamAccount>(steam_sign_in, steam_sessions));
    registry.Add(std::make_unique<NoSteamLibrary>());
    epic->Register(registry, model);
    Controller controller(model, registry);

    SpinUntil(controller, [&] {
      return model.state().account(Store::kEpic).authentication == AuthState::Offline &&
             !model.state().games.empty();
    });
    CHECK(model.state().games.size() == 1 && model.state().games[0].id == (GameId{Store::kEpic, kEpicGameB}));
    controller.Shutdown();
  }

  std::filesystem::remove_all(root);
  std::puts("homebrew_epic_wiring: ok");
  return 0;
}
