// ea_wiring.cpp - The EA app's store in the Mac and PS5 apps, behind the ea_store feature.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "homebrew/ea_wiring.hpp"

#include "app/diagnostic_log.h"
#include "homebrew/runtime_host.hpp"
#include "homebrew/simulation.hpp"
#include "platform/secret.h"
#include "stores/ea.h"
#include "stores/ea_details.h"
#include "stores/ea_install.h"
#include "stores/ea_library.h"
#include "stores/registry.h"

#include <cstdio>
#include <string>
#include <utility>

namespace playden::homebrew {

std::optional<stores::EaSavedKey> ReadEaAccountKey(const Storage& storage) {
  auto bytes = storage.Read(kEaAccountKeyFile, 64);
  if (!bytes.ok()) return std::nullopt;
  const std::string text(bytes.value().begin(), bytes.value().end());
  unsigned long long obtained_at = 0, key = 0;
  char end = 0;
  // Exactly two decimal numbers and a line ending.
  if (std::sscanf(text.c_str(), "%llu %llu%c", &obtained_at, &key, &end) != 3 || end != '\n' || !obtained_at || !key ||
      text != std::to_string(obtained_at) + " " + std::to_string(key) + "\n")
    return std::nullopt;
  return stores::EaSavedKey{obtained_at, key};
}

bool WriteEaAccountKey(const Storage& storage, const stores::EaSavedKey& key) {
  if (!key.key) return storage.Remove(kEaAccountKeyFile).ok();
  const std::string text = std::to_string(key.obtained_at) + " " + std::to_string(key.key) + "\n";
  return storage.WriteAtomic(kEaAccountKeyFile, Bytes(text.begin(), text.end())).ok();
}

namespace {

stores::EaSignIn FromRuntime(RuntimePublisherToken answer) {
  stores::EaSignIn sign_in;
  using Status = RuntimePublisherToken::Status;
  switch (answer.status) {
    case Status::kOk: sign_in.status = stores::EaSignIn::Status::kOk; break;
    case Status::kSignedOut: sign_in.status = stores::EaSignIn::Status::kSignedOut; break;
    case Status::kExpired: sign_in.status = stores::EaSignIn::Status::kExpired; break;
    case Status::kFailed: sign_in.status = stores::EaSignIn::Status::kFailed; break;
    case Status::kBusy: sign_in.status = stores::EaSignIn::Status::kBusy; break;
  }
  sign_in.token = std::move(answer.token);
  sign_in.obtained_at = answer.obtained_at;
  sign_in.display = std::move(answer.display);
  return sign_in;
}

}  // namespace

EaServices::EaServices(EaWiringConfig config) : config_(std::move(config)) {
  const auto transport = [this] {
    return config_.transport ? config_.transport() : ea::ClientTransport(config_.ca_bundle);
  };
  const std::string logs = config_.log_directory;
  const auto ea_log = [logs](const std::string& line) { app::AppendLogLine(logs, "ea.log", line); };
  cache_ = std::make_unique<LibraryCache>(*config_.library_storage, "library-ea-");

  stores::EaAccount::Options account_opts;
  if (config_.sign_in) {
    account_opts.sign_in = config_.sign_in;
  } else {
    account_opts.sign_in = [runtime = config_.runtime, timeout = config_.token_timeout](
                               bool renew, const std::atomic<bool>& cancel) {
      return FromRuntime(runtime->PublisherAccessToken(runtime::Publisher::kEA, renew, timeout, &cancel));
    };
  }
  account_opts.transport = transport();
  if (config_.runtime) account_opts.sign_out = [runtime = config_.runtime] { runtime->SignOutPublisher(runtime::Publisher::kEA); };
  account_opts.load_key = [storage = config_.library_storage] { return ReadEaAccountKey(*storage); };
  account_opts.save_key = [storage = config_.library_storage, ea_log](const stores::EaSavedKey& key) {
    if (!WriteEaAccountKey(*storage, key)) ea_log("ea account key save result=failed");
  };
  account_opts.saved_account = [cache = cache_.get()] { return cache->LastSavedAccount(); };
  account_opts.log = ea_log;
  owned_account_ = std::make_unique<stores::EaAccount>(std::move(account_opts));
  account_ = owned_account_.get();

  std::function<std::uint64_t()> library_unix_now;
  if (config_.unix_seconds) {
    const auto fn = config_.unix_seconds;
    library_unix_now = [fn] {
      const auto v = fn();
      return v > 0 ? static_cast<std::uint64_t>(v) : 0u;
    };
  }
  // The account outlives the library: the registry keeps both until the controller has stopped them.
  owned_library_ = std::make_unique<stores::EaLibrarySource>(
      [account = account_](bool renew, const std::atomic<bool>& cancel) { return account->Token(renew, cancel); },
      transport(), *cache_, [ea_log](const std::string& line) { ea_log("ea " + line); }, std::move(library_unix_now));
  library_ = owned_library_.get();

  // Installs: the account's token, the offers the library listed, and a client per thread.
  const std::string install_logs = config_.install_log_directory.empty() ? logs : config_.install_log_directory;
  install_runner_ = std::make_unique<stores::EaInstallRunner>(
      [account = account_](bool renew, const std::atomic<bool>& cancel) { return account->Token(renew, cancel); },
      [library = library_](const std::string& value) { return library->OffersOf(value); }, transport,
      config_.content_language,
      [install_logs](const std::string& line) { app::AppendLogLine(install_logs, "install.log", line); },
      config_.free_bytes);

  // Game pages: each language's sizes, measured through the runner (its offers and sign-in).
  owned_details_ = std::make_unique<stores::EaDetailsSource>(
      [runner = install_runner_.get()](const GameId& id, const std::string& offer, const std::atomic<bool>& cancel) {
        return runner->Measure(id, offer, cancel);
      },
      config_.content_language, config_.installed_record,
      [ea_log](const std::string& line) { ea_log("ea " + line); });
}

installs::InstallRunner* EaServices::install_runner() const { return install_runner_.get(); }

EaServices::~EaServices() = default;

steam::StoreDetailsService::Resolve EaServices::StoreDetailsResolver() {
  // On the store details worker. A game the library hasn't listed this run (its page opened on the saved library), a
  // token not there yet or EA not reached is asked again when its page next opens.
  using Resolved = steam::StoreDetailsService::Resolved;
  return [this](GameId id, const std::atomic<bool>& cancel) -> Resolved {
    if (id.store != Store::kEa || !library_ || !account_) return {};
    const std::string logs = config_.log_directory;
    const auto slug = library_->SlugOf(id.value);
    if (!slug) {
      app::AppendLogLine(logs, "ea.log", "ea store details result=no_slug");
      return {std::nullopt, true};
    }
    auto token = account_->Token(false, cancel);
    if (token.status != stores::EaAccessToken::Status::kOk || token.account == 0) {
      platform::ZeroizeSecret(token.token);
      app::AppendLogLine(logs, "ea.log", "ea store details result=no_token");
      return {std::nullopt, true};
    }
    auto transport = config_.transport ? config_.transport() : ea::ClientTransport(config_.ca_bundle);
    const auto call = ea::CallServiceLayer(transport, token.token, ea::GameDetailsBody({*slug}), cancel);
    platform::ZeroizeSecret(token.token);
    if (call.status != ea::ApiStatus::kOk) {
      app::AppendLogLine(logs, "ea.log", std::string("ea store details result=") + ea::ApiStatusName(call.status));
      return {std::nullopt, true};
    }
    const auto parsed = ea::ParseGameDetails(call.body, 1);
    if (parsed.status != ea::ApiStatus::kOk) {
      // A refused token or an answer EA may not give again: asked again when the page next opens.
      app::AppendLogLine(logs, "ea.log", std::string("ea store details result=") + ea::ApiStatusName(parsed.status));
      return {std::nullopt, true};
    }
    if (parsed.games.empty() || !parsed.games[0].found) {
      if (ea::HasErrors(call.body)) {
        // Null beside an error: EA failed to answer, the page may well be there.
        app::AppendLogLine(logs, "ea.log", "ea store details result=error");
        return {std::nullopt, true};
      }
      app::AppendLogLine(logs, "ea.log", "ea store details result=not_found");
      return {std::nullopt, false};
    }
    const auto& game = parsed.games[0];
    app::AppendLogLine(logs, "ea.log", "ea store details result=ok genres=" + std::to_string(game.genres.size()) +
                                           " size=" + (game.storage_bytes ? "1" : "0"));
    steam::StoreDetails details;
    details.id = id;
    details.description = game.description;
    details.genres = game.genres;
    details.size_estimate_bytes = game.storage_bytes;
    return {std::move(details), false};
  };
}

void EaServices::Register(stores::Registry& registry, Simulation& model) {
  if (owned_account_) registry.Add(std::move(owned_account_));
  if (owned_library_) registry.Add(std::move(owned_library_));
  if (owned_details_) registry.Add(std::unique_ptr<stores::DetailsSource>(std::move(owned_details_)));
  model.SetEaStoreEnabled(true);
  model.SetStoreInstalls(Store::kEa, true);
}

std::unique_ptr<EaServices> MakeEaServices(EaWiringConfig config) {
  if (!config.enabled || !config.library_storage || (!config.runtime && !config.sign_in)) return nullptr;
  return std::unique_ptr<EaServices>(new EaServices(std::move(config)));
}

}  // namespace playden::homebrew
