// homebrew_publisher_sign_in_wiring_test.cpp - A publisher sign-in asked for before the publisher's pack is loaded:
// the real controller, runtime host, pack download and phone page, over loopback (#1600).
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "homebrew/controller.hpp"
#include "homebrew/publisher_accounts.hpp"
#include "homebrew/runtime_host.hpp"
#include "runtime/artifact_hash.h"
#include "runtime_host_fixture.h"
#include "fake_library_source.h"
#include "update/file_ops.h"
#include "update/update_service.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace playden::homebrew;
using namespace playden::runtime;
using namespace playden::test::runtime_host;
namespace fs = std::filesystem;
namespace update = playden::update;
using playden::steam::HttpRequest;
using playden::steam::HttpResponse;

namespace {

constexpr const char* kPage = "<html>the EA pack's page</html>";
constexpr const char* kPrefix = "https://builds.example/packs/";

// Steam signed in from a saved session: the controller needs its account and a library.
class SavedSteamSession final : public playden::SessionRepository {
 public:
  playden::Result<std::optional<playden::StoredSession>> Load() const override {
    return playden::Result<std::optional<playden::StoredSession>>::Success(
        playden::StoredSession{12345, "Synthetic account", "refresh", "access", {}});
  }
  playden::Result<void> Save(const playden::StoredSession&) const override { return playden::Result<void>::Success(); }
  playden::Result<void> Clear() const override { return playden::Result<void>::Success(); }
};
class SteamSignIn final : public playden::steam::AuthBackend {
 public:
  playden::steam::AuthResult AuthenticateQr(const std::atomic<bool>&, const playden::steam::ChallengeCallback&) override {
    return {playden::steam::AuthError::kCanceled, std::nullopt};
  }
  playden::steam::AuthResult Restore(const playden::StoredSession& session, const std::atomic<bool>&) override {
    return {playden::steam::AuthError::kNone, session};
  }
};

std::string Get(const std::string& address) {
  const auto colon = address.rfind(':');
  const auto slash = address.find('/', colon);
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(static_cast<std::uint16_t>(std::stoi(address.substr(colon + 1, slash - colon - 1))));
  to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  std::string answer;
  if (::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) {
    const auto request = "GET " + address.substr(slash) + " HTTP/1.1\r\nHost: x\r\n\r\n";
    ::send(fd, request.data(), request.size(), 0);
    char buffer[4096];
    for (ssize_t got; (got = ::recv(fd, buffer, sizeof(buffer), 0)) > 0;) answer.append(buffer, static_cast<std::size_t>(got));
  }
  ::close(fd);
  return answer;
}

// Playden with the EA store on and no EA pack on the console. The network and the pack are the test's.
struct App {
  Fixture fixture;
  RuntimeKit kit;
  fs::path pack = fixture.root / "pack";
  std::atomic<bool> in_place{false};      // the pack's archive is on the console
  std::atomic<bool> other_in_place{true};  // the pack of another publisher
  std::atomic<bool> usable{true};         // the runtime can unpack it
  std::atomic<bool> online{true};         // the builds page answers
  std::atomic<bool> hold_refresh{false};  // the runtime is slow to look at the pack
  std::atomic<bool> hold_download{false};
  std::atomic<bool> hold_other{false};    // only the other publisher's
  std::atomic<bool> page_there{true};     // the runtime put the pack's page in place
  std::atomic<int> requests{0};
  std::atomic<int> ea_requests{0};
  std::atomic<int> pages{0};              // sign-in pages opened
  std::string archive = std::string(3000, 'e');
  std::unique_ptr<RuntimeHost> host;
  std::unique_ptr<update::UpdateService> updates;
  std::unique_ptr<PublisherAccounts> accounts;
  SavedSteamSession steam_sessions;
  SteamSignIn steam_sign_in;
  playden::stores::Registry registry;
  Simulation model{{}, {}, ModelMode::Live};
  std::unique_ptr<Controller> controller;

  explicit App(bool with_download = true) {
    Write(pack / "stage.json", R"({"version":1,"account":{"name":"EA","display_fields":["name"],"stage_fields":["token"],
      "stage_pattern":{"charset":"base64","min":8,"max":64},"max_bytes":4096},"signin":{"page":"signin.html"},
      "titles":{"220":{"arch":"x86","args":"-example"}},
      "files":[{"source":"helper.dll","target":"helper.dll"}],"credential_file":"credential.txt",
      "status":{"file":".example/status","expired":"state=stale","missing":"state=none"}})", 0644);
    Write(pack / "helper.dll", "helper", 0644);
    Write(pack / "signin.html", kPage, 0644);
    auto config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    kit = SyntheticKit(fixture.root / "kit");
    config.admit_kit = [this](std::string*) { return std::optional<RuntimeKit>(kit); };
    config.publisher_account_root = fixture.root / "data/accounts";
    config.publisher_pack_download = with_download;
    config.publisher_release = [this](Publisher publisher) {
      if (publisher != Publisher::kEA || !in_place) return PublisherReleaseResult{false, {}, "no pack here"};
      if (!usable) return PublisherReleaseResult{false, {}, "The publisher pack could not be unpacked: no room"};
      while (hold_refresh) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      page_there = true;
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    host = std::make_unique<RuntimeHost>(std::move(config));

    update::UpdateConfig self;
    self.work_root = (fixture.root / "self-update").string();
    self.current = {0, 3, 0};
    self.wait_before_retry = [](int) {};
    self.hash_file = [](const std::string& path) { return HashArtifactFile(path); };
    self.fetch = [this](const HttpRequest& request, const std::atomic<bool>& cancel) {
      ++requests;
      const bool other = request.url.find("rgschost") != std::string::npos;
      if (!other) ++ea_requests;
      while ((hold_download || (hold_other && other)) && !cancel) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      HttpResponse response;
      if (!online || cancel) {
        response.error = cancel ? playden::steam::HttpError::kCanceled : playden::steam::HttpError::kConnectionFailed;
        return response;
      }
      std::string range;
      for (const auto& [key, value] : request.headers)
        if (key == "Range") range = value;
      const auto dash = range.find('-');
      const auto from = range.empty() ? 0 : std::stoull(range.substr(6, dash - 6));
      const auto to = range.empty() ? archive.size() - 1
                                    : std::min<std::size_t>(std::stoull(range.substr(dash + 1)), archive.size() - 1);
      response.status_code = range.empty() ? 200 : 206;
      response.body.assign(archive.begin() + static_cast<long>(from), archive.begin() + static_cast<long>(to) + 1);
      response.headers.push_back({"Content-Range", "bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" +
                                                       std::to_string(archive.size())});
      return response;
    };
    if (with_download) {
      update::UpdateConfig::PublisherPack ea;
      ea.name = "EA pack";
      ea.url = std::string(kPrefix) + "9/playden-ea-ps5-9.tzst";
      ea.allowed_url_prefix = kPrefix;
      ea.archive = "playden-ea-ps5-9.tzst";
      ea.size = archive.size();
      ea.sha256 = *HashArtifactBytes(archive);
      ea.ready = [this] { return in_place.load(); };
      ea.install = [this](const std::string&, std::string*) { in_place = true; return true; };
      // Another publisher's pack after it, which fails too while offline: its error isn't EA's.
      auto other = ea;
      other.name = "Rockstar Games pack";
      other.archive = "playden-rgschost-9.tzst";
      other.url = std::string(kPrefix) + "9/" + other.archive;
      other.ready = [this] { return other_in_place.load(); };
      other.install = [this](const std::string&, std::string*) { other_in_place = true; return true; };
      self.packs.push_back(std::move(ea));
      self.packs.push_back(std::move(other));
    }
    updates = std::make_unique<update::UpdateService>(std::move(self));

    PublisherAccounts::Config phone;
    phone.lan_address = [] { return std::optional<std::string>("127.0.0.1"); };
    phone.port = 18299;
    phone.now_unix = [] { return std::int64_t{1'800'000'000}; };
    phone.log = [this](const std::string& line) { if (line.find(" page open") != std::string::npos) ++pages; };
    phone.read_page = [this](const std::string&) {
      return page_there ? std::optional<std::string>(kPage) : std::nullopt;
    };
    phone.submit = [this](Publisher publisher, std::string credential) {
      const auto outcome = host->SubmitPublisherSignInNow(publisher, std::move(credential), std::chrono::seconds(30));
      return PhoneRelayAnswer{outcome.ok, outcome.display, outcome.message};
    };
    accounts = std::make_unique<PublisherAccounts>(std::move(phone));
    registry.Add(std::make_unique<playden::stores::SteamAccount>(steam_sign_in, steam_sessions));
    registry.Add(std::make_unique<playden::test::FakeLibrarySource>(playden::Store::kSteam));
    CHECK(host->Start());
    WaitFor(*host, Started);
    model.SetEaStoreEnabled(true);
    controller = std::make_unique<Controller>(model, registry, nullptr, nullptr, nullptr, host.get());
    controller->SetPublisherAccounts(accounts.get());
    controller->SetSelfUpdate(updates.get());
  }
  ~App() {
    hold_download = hold_other = hold_refresh = false;
    controller->Shutdown();
    updates->Shutdown();
    accounts.reset();
    host->Shutdown();
  }

  const LivePublisherSignIn& sign_in() const { return model.state().publishers.sign_in; }
  void Until(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
      controller->Tick();
      if (done()) return;
      if (std::chrono::steady_clock::now() >= deadline)
        std::fprintf(stderr, "timed out: sign-in state=%d message=%s\n", static_cast<int>(sign_in().state), sign_in().message.c_str());
      CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  void TickFor(std::chrono::milliseconds time) {
    const auto end = std::chrono::steady_clock::now() + time;
    Until([&] { return std::chrono::steady_clock::now() >= end; });
  }
  std::string Row(const std::string& key) const {
    for (const auto& row : model.view().rows) if (row.key == key) return row.title;
    return {};
  }
  // Settings > EA: the row the EA store always lists.
  void PressSignIn() {
    // Steam's answer first: it moves the screen when it comes.
    Until([&] {
      return !model.state().publishers.publishers.empty() &&
             model.state().account(playden::Store::kSteam).authentication == AuthState::SignedIn;
    });
    for (int i = 0; i < 8 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    CHECK(model.action("focus:settings-store-ea") && model.action("cross"));
    CHECK(model.state().navigation.route == Route::PublisherSignIn);
  }
};

bool OnThePacksPage(const App& app) {
  return app.sign_in().state == PublisherSignInState::Waiting && app.pages == 1 &&
         Get(app.sign_in().address).find(kPage) != std::string::npos;
}

// The builds page doesn't answer: no page opens for the phone (it was the bare paste page), and the screen says why.
// Try again downloads the pack, the runtime loads it without a restart, and the pack's page opens by itself.
void AFailedDownloadIsTriedAgain() {
  App app;
  app.online = false;
  app.other_in_place = false;
  app.PressSignIn();
  app.Until([&] {
    return app.sign_in().state != PublisherSignInState::Idle && app.sign_in().state != PublisherSignInState::Starting &&
           app.sign_in().state != PublisherSignInState::GettingPack;
  });
  CHECK(app.sign_in().address.empty() && app.pages == 0);
  CHECK(app.sign_in().slug == "ea" && app.sign_in().state == PublisherSignInState::Failed);
  CHECK(app.sign_in().message == "Playden could not download the EA pack. Check the network and try again.");
  CHECK(app.Row("publisher-step-1").empty() && app.model.state().navigation.focus_key == "publisher-retry");
  // Nothing is asked again until the player does.
  const int requests = app.requests;
  app.TickFor(std::chrono::milliseconds(100));
  CHECK(app.requests == requests && app.sign_in().state == PublisherSignInState::Failed);

  app.online = true;
  CHECK(app.model.action("cross"));
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Waiting; });
  CHECK(OnThePacksPage(app));
}

// Asked for while the pack downloads: the screen says so, and goes on by itself.
void WaitsForARunningDownload() {
  App app;
  app.hold_download = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().message.rfind("Downloading the EA pack", 0) == 0; });
  CHECK(app.sign_in().state == PublisherSignInState::GettingPack && app.sign_in().address.empty());
  CHECK(app.Row("publisher-status") == app.sign_in().message && app.Row("publisher-step-1").empty());
  app.hold_download = false;
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Waiting; });
  CHECK(OnThePacksPage(app));
}

// Canceled while it waits: the pack still installs, and no page opens behind the player's back.
void ACanceledWaitOpensNothing() {
  App app;
  app.hold_download = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().message.rfind("Downloading the EA pack", 0) == 0; });
  CHECK(app.model.action("circle") && app.model.state().navigation.route == Route::Settings);
  app.hold_download = false;
  app.Until([&] { return app.host->Snapshot().publishers.at(Publisher::kEA).pack_ready; });
  app.TickFor(std::chrono::milliseconds(50));
  CHECK(app.pages == 0 && app.sign_in().state == PublisherSignInState::Idle);
}

// In place, but the runtime can't use it: what the runtime says; Try again has the runtime look again.
void AnUnusablePackSaysWhy() {
  App app;
  app.usable = false;
  app.in_place = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Failed; });
  CHECK(app.sign_in().message == "The publisher pack could not be unpacked: no room" && app.pages == 0);
  app.usable = true;
  CHECK(app.model.action("cross"));
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Waiting; });
  CHECK(OnThePacksPage(app) && app.requests == 0);
}

// Without the pack download (feature publisher-pack-download off) the runtime's answer ends the wait too.
void WithoutTheDownloadTheRuntimeAnswers() {
  App app(false);
  app.PressSignIn();
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Failed; });
  CHECK(app.sign_in().message == "no pack here" && app.pages == 0);
}

// Asked for while the pack downloads, then that download fails: the player is told, and it isn't started again.
void ARunningDownloadIsNotAskedForTwice() {
  App app;
  app.online = false;
  app.hold_download = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().message.rfind("Downloading the EA pack", 0) == 0; });
  app.updates->Cancel();
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Failed; });
  CHECK(app.sign_in().message == "The EA pack download was cancelled.");
  const int requests = app.requests;
  CHECK(app.model.action("circle"));
  app.TickFor(std::chrono::milliseconds(100));
  CHECK(app.requests == requests && !app.updates->Busy());
}

// EA's download failed and another publisher's goes on: EA's error doesn't wait for it.
void AnotherPacksDownloadDoesNotHoldTheError() {
  App app;
  app.online = false;
  app.other_in_place = false;
  app.hold_download = app.hold_other = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().message.rfind("Downloading the EA pack", 0) == 0; });
  app.hold_download = false;
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Failed; });
  CHECK(app.updates->Busy());
  CHECK(app.sign_in().message == "Playden could not download the EA pack. Check the network and try again.");
  // Try again waits for its turn and says for what; canceled, it leaves no download behind.
  const int before = app.ea_requests;
  CHECK(app.model.action("cross"));
  app.Until([&] { return app.sign_in().message == "Waiting for the Rockstar Games pack's download"; });
  CHECK(app.model.action("circle"));
  app.TickFor(std::chrono::milliseconds(20));
  app.hold_other = false;
  app.Until([&] { return !app.updates->Busy(); });
  app.TickFor(std::chrono::milliseconds(100));
  CHECK(app.ea_requests == before && !app.updates->Busy());
}

// The download fails, but a pack the runtime can use is there (put on the console by hand): the sign-in goes on.
void AUsablePackWinsOverAFailedDownload() {
  App app;
  app.online = false;
  app.hold_download = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().message.rfind("Downloading the EA pack", 0) == 0; });
  app.in_place = true;
  app.hold_download = false;
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Waiting; });
  CHECK(OnThePacksPage(app));
}

// The pack's page can't be read: Try again waits for the runtime to put it in place again, and doesn't read the same one.
void AnUnreadablePageIsPutBackFirst() {
  App app;
  app.in_place = true;
  app.host->RefreshPublishers();
  app.Until([&] { return app.host->Snapshot().publishers.at(Publisher::kEA).pack_ready; });
  app.TickFor(std::chrono::milliseconds(50));
  app.page_there = false;
  app.hold_refresh = true;
  app.PressSignIn();
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Failed; });
  CHECK(app.sign_in().message == "Playden couldn't read the sign-in page of the EA pack. Try again.");
  CHECK(app.model.action("cross"));
  app.Until([&] { return app.sign_in().state == PublisherSignInState::GettingPack; });
  app.TickFor(std::chrono::milliseconds(50));
  CHECK(app.sign_in().state == PublisherSignInState::GettingPack && app.pages == 0);
  app.hold_refresh = false;
  app.Until([&] { return app.sign_in().state == PublisherSignInState::Waiting; });
  CHECK(OnThePacksPage(app));
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  g_runtime_dir = argv[1];
  AFailedDownloadIsTriedAgain();
  WaitsForARunningDownload();
  ACanceledWaitOpensNothing();
  AnUnusablePackSaysWhy();
  WithoutTheDownloadTheRuntimeAnswers();
  ARunningDownloadIsNotAskedForTwice();
  AnotherPacksDownloadDoesNotHoldTheError();
  AUsablePackWinsOverAFailedDownload();
  AnUnreadablePageIsPutBackFirst();
  std::puts("homebrew_publisher_sign_in_wiring: ok");
  return 0;
}
