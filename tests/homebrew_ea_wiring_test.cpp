// SPDX-License-Identifier: GPL-3.0-or-later
// The EA store in the app (ea-store line): the account key file; nothing without the line or the runtime host; through
// the controller, the publisher sign-in restores the EA account and its games join the Library; a restart offline shows
// the saved library of the same account. Synthetic tokens, IDs and games only.
#include "ea/account_key.h"
#include "ea/art_url.h"
#include "homebrew/artwork_backend.hpp"
#include "homebrew/controller.hpp"
#include "homebrew/ea_wiring.hpp"
#include "homebrew/simulation.hpp"
#include "homebrew/store_art.hpp"
#include "steam/store_details_service.h"
#include "stores/ea.h"
#include "stores/library_source.h"
#include "stores/registry.h"
#include "stores/steam.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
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

constexpr char kUserId[] = "1000000000001";
constexpr std::uint64_t kSignedInAt = 1760000000;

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

steam::HttpResponse Json(long status, const std::string& body) {
  steam::HttpResponse response;
  response.status_code = status;
  response.body.assign(body.begin(), body.end());
  return response;
}

// EA as the store sees it: tokeninfo, the account's games, their definitions; or no network at all.
struct FakeEa {
  std::mutex mutex;
  bool down = false;
  std::vector<std::string> urls;

  ea::Transport Transport() {
    return [this](const steam::HttpRequest& request, const std::atomic<bool>&) {
      std::lock_guard<std::mutex> lock(mutex);
      urls.push_back(request.url);
      if (down) {
        steam::HttpResponse response;
        response.error = steam::HttpError::kConnectionFailed;
        return response;
      }
      if (request.url == ea::kTokenInfoUrl) return Json(200, std::string(R"({"user_id":")") + kUserId + R"("})");
      const std::string body(request.body.begin(), request.body.end());
      if (body.find("\"getOwnedGames\"") != std::string::npos)
        return Json(200, R"({"data":{"me":{"ownedGameProducts":{"next":null,"items":[
          {"originOfferId":"OFR.3","status":"ACTIVE","product":{"name":"Titanfall 2","gameSlug":"titanfall-2","downloadable":true}}]}}}})");
      if (body.find("\"getGameDetails\"") != std::string::npos)
        return Json(200, R"({"data":{"g0":{"title":"Titanfall 2","shortDescription":"A synthetic campaign.",
          "genres":[{"name":"Shooter"}],"studio":{"name":"Synthetic Studio"},
          "keyArt":{"aspect16x9Image":{"path":"https://app-images.ea.com/x/hero.jpg"}},
          "packArt":{"aspect9x16Image":{"path":"https://app-images.ea.com/x/cover.jpg"}},
          "systemRequirements":[{"platform":"PC","minimum":"<b>Storage:</b> 45GB<br>"}]}}})");
      if (body.find("\"getLegacyCatalogDefs\"") != std::string::npos)
        return Json(200, R"({"data":{"legacyOffers":[
          {"offerId":"OFR.3","contentId":"1039093","softwarePlatform":"PCWIN","isDownloadable":true}]}})");
      return Json(400, "{}");
    };
  }
};

stores::EaSignIn SignedIn(bool) {
  stores::EaSignIn sign_in;
  sign_in.status = stores::EaSignIn::Status::kOk;
  sign_in.token = "synthetic-token";
  sign_in.obtained_at = kSignedInAt;
  sign_in.display = "Synthetic Pilot";
  return sign_in;
}

void AccountKeyFile(const std::filesystem::path& root) {
  std::filesystem::create_directories(root);
  Storage storage(root.string());
  CHECK(!ReadEaAccountKey(storage));
  CHECK(WriteEaAccountKey(storage, {kSignedInAt, 42}));
  const auto read = ReadEaAccountKey(storage);
  CHECK(read && read->obtained_at == kSignedInAt && read->key == 42);
  // Damaged or padded: none.
  for (const char* text : {"1760000000 42", "1760000000 42\nx", " 1760000000 42\n", "1760000000 0\n", "a b\n",
                           "1760000000  42\n", "01760000000 42\n"}) {
    std::ofstream(root / kEaAccountKeyFile, std::ios::binary | std::ios::trunc) << text;
    CHECK(!ReadEaAccountKey(storage));
  }
  CHECK(WriteEaAccountKey(storage, {}));
  CHECK(!std::filesystem::exists(root / kEaAccountKeyFile));
  CHECK(WriteEaAccountKey(storage, {}));  // already gone
}

void NothingWithoutTheLineOrTheRuntime(const std::filesystem::path& root) {
  std::filesystem::create_directories(root);
  Storage storage(root.string());
  EaWiringConfig off;
  off.library_storage = &storage;
  off.sign_in = SignedIn;
  CHECK(MakeEaServices(off) == nullptr);
  EaWiringConfig no_runtime;
  no_runtime.enabled = true;
  no_runtime.library_storage = &storage;
  CHECK(MakeEaServices(no_runtime) == nullptr);
  EaWiringConfig no_storage;
  no_storage.enabled = true;
  no_storage.sign_in = SignedIn;
  CHECK(MakeEaServices(no_storage) == nullptr);
}

void SignedInThenOffline(const std::filesystem::path& root) {
  const auto lib_root = root / "lib";
  const auto logs_root = root / "logs";
  std::filesystem::create_directories(lib_root);
  std::filesystem::create_directories(logs_root);
  Storage storage(lib_root.string());
  FakeEa fake;
  const auto config = [&] {
    EaWiringConfig config;
    config.enabled = true;
    config.log_directory = logs_root.string();
    config.library_storage = &storage;
    config.sign_in = SignedIn;
    config.transport = [&fake] { return fake.Transport(); };
    config.unix_seconds = [] { return std::int64_t{1760000500}; };
    return config;
  };
  const auto run = [&](AuthState expected) {
    Simulation model({}, root / "profile.json", ModelMode::Live);
    auto ea = MakeEaServices(config());
    CHECK(ea != nullptr);
    NoSteamSession steam_sessions;
    NoSteamSignIn steam_sign_in;
    stores::Registry registry;
    registry.Add(std::make_unique<stores::SteamAccount>(steam_sign_in, steam_sessions));
    registry.Add(std::make_unique<NoSteamLibrary>());
    ea->Register(registry, model);
    CHECK(model.EaStoreEnabled());
    CHECK(registry.account(Store::kEa) && registry.library(Store::kEa));
    Controller controller(model, registry);
    SpinUntil(controller, [&] {
      return model.state().account(Store::kEa).authentication == expected && !model.state().games.empty();
    });
    CHECK(model.state().account(Store::kEa).display_name == "Synthetic Pilot");
    CHECK(model.state().games.size() == 1 && model.state().games[0].id == GameId::Ea("1039093") &&
          model.state().games[0].title == "Titanfall 2");
    // Its pictures, resized on EA's image server (EA didn't give their size), and its description, from the saved library offline too.
    const auto& game = model.state().games[0];
    CHECK(CoverUrl(game) == "https://app-images.ea.com/x/cover.jpg?w=600&h=900&fm=jpg&fit=fill");
    CHECK(HeroUrl(game) == "https://app-images.ea.com/x/hero.jpg?w=1280&h=720&fm=jpg&fit=fill");
    CHECK(game.description == "A synthetic campaign.");
    if (expected == AuthState::SignedIn) {
      // The artwork cache fetches them, and nothing from another host.
      const auto art_root = root / "art";
      std::filesystem::create_directories(art_root);
      std::vector<std::string> fetched;
      HttpArtworkBackend art([&](const steam::HttpRequest& request, const std::atomic<bool>&) {
        fetched.push_back(request.url);
        return Json(500, "");
      }, art_root.string());
      const std::atomic<bool> no_cancel{false};
      art.Load({1, game.id, CoverUrl(game)}, no_cancel);
      art.Load({1, game.id, HeroUrl(game)}, no_cancel);
      art.Load({1, game.id, "https://evil.test/x/cover.jpg?w=600&h=900&fm=jpg&fit=fill"}, no_cancel);
      art.Load({1, game.id, "https://app-images.ea.com/x/cover.webp"}, no_cancel);  // not one Playden decodes as it is
      CHECK((fetched == std::vector<std::string>{CoverUrl(game), HeroUrl(game)}));
      // Its page asks EA for its genres, by the slug the library listed.
      const auto resolve = ea->StoreDetailsResolver();
      const auto resolved = resolve(game.id, no_cancel);
      CHECK(resolved.details && resolved.details->genres == std::vector<std::string>{"Shooter"} &&
            resolved.details->description == "A synthetic campaign." && !resolved.ask_again);
      // And the disk space its system requirements ask for, the page's size while the game isn't installed.
      CHECK(resolved.details->size_estimate_bytes == 45'000'000'000ULL);
      CHECK(!resolve(GameId::Ea("196216"), no_cancel).details);
      CHECK(resolve(GameId::Ea("196216"), no_cancel).ask_again);
    }
    controller.Shutdown();
  };

  run(AuthState::SignedIn);
  // The account's key is saved with the sign-in's time, and names its saved library.
  const auto key = ea::AccountKey(kUserId);
  const auto saved = ReadEaAccountKey(storage);
  CHECK(saved && saved->obtained_at == kSignedInAt && saved->key == key);
  CHECK(std::filesystem::exists(lib_root / ("library-ea-" + std::to_string(key) + ".cache")));
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    CHECK(fake.urls.size() == 5 && fake.urls[0] == ea::kTokenInfoUrl);  // tokeninfo, games, offers, pages, the page
  }

  // Started again without the network: the same account, offline, with its saved games.
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    fake.down = true;
  }
  run(AuthState::Offline);

  // Nothing secret in the store's log.
  std::ifstream log(logs_root / "ea.log");
  const std::string text((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
  CHECK(text.find("ea account restore") != std::string::npos);
  CHECK(text.find("synthetic-token") == std::string::npos && text.find(kUserId) == std::string::npos &&
        text.find("Synthetic Pilot") == std::string::npos && text.find("Titanfall") == std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::filesystem::path parent(argv[1]);
  std::filesystem::remove_all(parent);
  std::filesystem::create_directories(parent);
  const auto root = std::filesystem::canonical(parent);
  AccountKeyFile(root / "key");
  NothingWithoutTheLineOrTheRuntime(root / "none");
  SignedInThenOffline(root / "run");
  std::filesystem::remove_all(root);
  std::puts("homebrew_ea_wiring: ok");
  return 0;
}
