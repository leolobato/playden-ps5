// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The EA app's install runner: the install service's runner for Store::kEa. It installs the live build of an owned
// game with ea::EaInstaller, in the player's language, then writes .playden-install.json (FormatEaInstallRecord)
// atomically last and removes the download folder.
//
// The game's offers come from the EA library (EaLibrarySource::OffersOf): the first one with a live build is
// installed, and its ID and program are saved in <root>/.playden-ea/offer, so a download resumed before the library
// has loaded carries on. A game the library hasn't listed yet waits. The sign-in is the EA account's
// (EaAccount::Token): signed out or expired, the download waits for a sign-in; EA or the CDN out of reach, it waits for
// the network, and NetworkStops turns the kStopsBeforeFailing-th wait in a row with nothing downloaded into a failure.
//
// No updates: Update keeps the base class's answer. Remove deletes the game's folder (steam::RemoveManagedInstall);
// the bottle, with the game's saves and settings, stays as for every store.
//
// install.log gets "ea install game=ea-<value> step=<offer|plan|download|record> result=<..>" lines and the
// installer's own lines: never a token, an account, a path or an address.

#include "ea/api.h"
#include "ea/installer.h"
#include "installs/install_service.h"
#include "stores/ea_library.h"
#include "stores/network_stops.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playden::stores {

// <root>/.playden-ea/offer: "ea-offer\t1\n<offer ID>\n<program>\n<arguments>\n".
inline constexpr char kEaOfferPath[] = ".playden-ea/offer";
std::string FormatEaOffer(const EaGameOffer& offer);
std::optional<EaGameOffer> ParseEaOffer(const std::string& text);

class EaInstallRunner final : public installs::InstallRunner {
 public:
  static constexpr const char* kWaitingForSignIn = "Downloads paused · Sign in to EA";
  static constexpr const char* kWaitingForEa = "Waiting to reach EA. It tries again by itself.";
  static constexpr const char* kWaitingForLibrary = "Waiting for the EA library to load.";
  static constexpr const char* kCantFindEa =
      "The PS5 couldn't find EA's servers. Check its DNS settings, then retry the download.";
  static constexpr const char* kCantReachEa = "Can't reach EA. Check the PS5's internet connection, then retry the download.";
  static constexpr int kNetworkStopsBeforeFailing = NetworkStops::kStopsBeforeFailing;
  static constexpr std::size_t kPlannerStackBytes = 1024 * 1024;

  using FreeBytes = std::function<std::optional<std::uint64_t>(const std::string& path)>;
  using Offers = std::function<std::vector<EaGameOffer>(const std::string& value)>;

  struct Tuning {
    int parallel = ea::kEaDefaultParallel;
    std::function<void(std::uint32_t ms, const std::atomic<bool>& cancel)> pause;
    std::uint64_t range_bytes = 0;         // 0: the installer's
    std::uint64_t resume_every_bytes = 0;  // 0: the installer's
  };

  // `tokens`: the EA account's (EaAccount::Token). `make_transport`: a new client for EA's service layer and CDN; each
  // thread gets its own.
  EaInstallRunner(EaTokenSource tokens, Offers offers, std::function<ea::Transport()> make_transport,
                  std::function<std::string()> content_language, std::function<void(const std::string&)> log,
                  FreeBytes free_bytes = {});

  void SetTuning(Tuning tuning) { tuning_ = std::move(tuning); }

  Result Install(const GameId& id, const std::string& root, const installs::InstallOptions& options,
                 const std::atomic<bool>& cancel,
                 const std::function<void(std::uint64_t done, std::uint64_t total, std::uint64_t held)>& progress,
                 const std::function<void(installs::InstallStep)>& step) override;
  std::string Remove(const std::string& root) override;
  std::string DownloadServerName() const override { return "EA"; }
  void Queued(const GameId& id) override;

 private:
  Result Run(const GameId& id, const std::string& root, const installs::InstallOptions& options,
             const std::atomic<bool>& cancel,
             const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress);
  // The download address of `offer`'s build (`build_id` empty: its live build), asked with the account's token; a
  // refused token renews the sign-in once.
  ea::EaInstaller::Link FetchLink(const std::string& offer_id, const std::string& build_id,
                                  const std::atomic<bool>& cancel, std::shared_ptr<NetworkTrace> trace);
  Result Finish(const GameId& id, const std::string& root, const EaGameOffer& offer,
                const ea::EaInstaller::Outcome& outcome);
  void Log(const std::string& line) const;

  EaTokenSource tokens_;
  Offers offers_;
  std::function<ea::Transport()> make_transport_;
  std::function<std::string()> content_language_;
  std::function<void(const std::string&)> log_;
  FreeBytes free_bytes_;
  Tuning tuning_;
  NetworkStops network_stops_;
};

}  // namespace playden::stores
