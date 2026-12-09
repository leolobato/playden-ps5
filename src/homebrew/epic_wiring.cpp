// epic_wiring.cpp - Epic Games Store in the Mac and PS5 apps, behind the epic_store feature.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "homebrew/epic_wiring.hpp"

#include "app/diagnostic_log.h"
#include "epic/store_graphql.h"
#include "homebrew/simulation.hpp"
#include "stores/epic.h"
#include "stores/epic_details.h"
#include "stores/epic_install.h"
#include "stores/epic_library.h"
#include "stores/registry.h"

#include <utility>

namespace playden::homebrew {

EpicServices::EpicServices(EpicWiringConfig config) : config_(std::move(config)) {
  const auto transport = [this] {
    return config_.transport ? config_.transport() : epic::ClientTransport(config_.ca_bundle);
  };
  const std::string logs = config_.log_directory;
  const auto epic_log = [logs](const std::string& line) { app::AppendLogLine(logs, "epic.log", line); };

  epic::SessionStore::Options store_opts;
  store_opts.user_root = config_.user_root;
  store_opts.persist = config_.stay_signed_in;
  store_ = std::make_unique<epic::SessionStore>(std::move(store_opts));

  epic::Session::Options session_opts;
  session_opts.user_root = config_.user_root;
  session_opts.fetch_remote_config = config_.fetch_remote_config;
  session_opts.now_seconds = config_.now_seconds;
  session_opts.unix_seconds = config_.unix_seconds;
  session_opts.log = epic_log;
  session_ = std::make_unique<epic::Session>(*store_, transport(), std::move(session_opts));

  cache_ = std::make_unique<LibraryCache>(*config_.library_storage, "library-epic-");
  collections_ = std::make_unique<CollectionsCache>(*config_.library_storage, "collections-epic-");

  const std::string install_logs = config_.install_log_directory.empty() ? logs : config_.install_log_directory;
  install_runner_ = std::make_unique<stores::EpicInstallRunner>(
      *session_, transport, config_.content_language, config_.launcher_exe_path,
      [install_logs](const std::string& line) { app::AppendLogLine(install_logs, "install.log", line); },
      config_.free_bytes);

  stores::EpicAccount::Options account_opts;
  account_opts.log = epic_log;
  account_opts.now_seconds = config_.now_seconds;
  account_opts.wait_poll = config_.wait_poll;
  account_opts.saved_account = [cache = cache_.get()] { return cache->LastSavedAccount(); };
  owned_account_ = std::make_unique<stores::EpicAccount>(*session_, *store_, std::move(account_opts));
  account_ = owned_account_.get();

  std::function<std::uint64_t()> library_unix_now;
  if (config_.unix_seconds) {
    const auto fn = config_.unix_seconds;
    library_unix_now = [fn] {
      const auto v = fn();
      return v > 0 ? static_cast<std::uint64_t>(v) : 0u;
    };
  }
  owned_library_ = std::make_unique<stores::EpicLibrarySource>(
      *session_, transport(), *cache_, config_.user_root, epic_log, std::move(library_unix_now),
      config_.installed_bindings, collections_.get());
  library_ = owned_library_.get();

  owned_details_ = std::make_unique<stores::EpicDetailsSource>(*session_, transport, config_.user_root, epic_log);
  if (config_.installed_record) owned_details_->SetInstalled(config_.installed_record);
  if (config_.install_root) owned_details_->SetInstallRoot(config_.install_root);
  if (config_.content_language) owned_details_->SetContentLanguage(config_.content_language);
  details_ = owned_details_.get();
}

EpicServices::~EpicServices() = default;

void EpicServices::Register(stores::Registry& registry, Simulation& model) {
  if (owned_account_) registry.Add(std::move(owned_account_));
  if (owned_library_) registry.Add(std::move(owned_library_));
  if (owned_details_) registry.Add(std::unique_ptr<stores::DetailsSource>(std::move(owned_details_)));
  model.SetEpicStoreEnabled(true);
  model.SetStoreInstalls(Store::kEpic, true);
}

installs::InstallRunner* EpicServices::install_runner() const { return install_runner_.get(); }

steam::StoreDetailsService::Resolve EpicServices::StoreDetailsResolver() {
  // On the store details worker, which the apps stop before these services go: the store page's description, genres
  // and "Controller Support" tag (Epic has no partial level: "full", or unknown without the tag).
  // A game the library hasn't listed yet (its page opened on the saved library, before this run's refresh) or a store
  // not reached is asked again when its page next opens.
  using Resolved = steam::StoreDetailsService::Resolved;
  return [this](GameId id, const std::atomic<bool>& cancel) -> Resolved {
    if (id.store != Store::kEpic || library_ == nullptr) return {};
    const auto key = library_->StoreKeyOf(id.value);
    const std::string logs = config_.log_directory;
    if (!key) {
      app::AppendLogLine(logs, "epic.log", "store content result=no_namespace");
      return {std::nullopt, true};
    }
    auto transport = config_.transport ? config_.transport() : epic::ClientTransport(config_.ca_bundle);
    auto client = session_->config();
    const auto result =
        epic::FetchStoreContent(transport, client, key->namespace_id, id.value, key->title, "en-US", "US", cancel);
    client.Wipe();
    const char* outcome = result.status == epic::ApiStatus::kOk         ? "ok"
                          : result.status == epic::ApiStatus::kNotFound ? "not_found"
                          : result.status == epic::ApiStatus::kNetwork  ? "network"
                                                                        : "protocol";
    app::AppendLogLine(logs, "epic.log",
                       std::string("store content result=") + outcome +
                           " description=" + (result.content.description.empty() ? "0" : "1") +
                           " genres=" + std::to_string(result.content.genres.size()) +
                           " controller=" + (result.content.controller_support ? "1" : "0"));
    if (result.status != epic::ApiStatus::kOk) return {std::nullopt, result.status == epic::ApiStatus::kNetwork};
    steam::StoreDetails details;
    details.id = id;
    details.description = result.content.description;
    details.genres = result.content.genres;
    details.controller_support = result.content.controller_support ? "full" : "";
    return {std::move(details), false};
  };
}

void EpicServices::SetStaySignedIn(bool stay) {
  account_->SetPersist(stay, [logs = config_.log_directory](const epic::SaveResult& moved) {
    app::AppendLogLine(logs, "auth.log", std::string("stay signed in epic moved=") + (moved.ok ? "1" : "0"));
  });
}

void ApplyEpicStaySignedIn(EpicServices* services, bool stay, const std::string& user_root,
                           const std::string& log_directory) {
  if (services) {
    services->SetStaySignedIn(stay);
  } else if (!stay && !epic::SessionStore::ForgetIfNotPersisted(user_root)) {
    app::AppendLogLine(log_directory, "auth.log", "stay signed in epic forget result=failed");
  }
}

std::unique_ptr<EpicServices> MakeEpicServices(EpicWiringConfig config) {
  if (!config.stay_signed_in && !epic::SessionStore::ForgetIfNotPersisted(config.user_root)) {
    app::AppendLogLine(config.log_directory, "auth.log", "stay signed in epic forget result=failed");
  }
  if (!config.enabled || !config.library_storage) return nullptr;
  return std::unique_ptr<EpicServices>(new EpicServices(std::move(config)));
}

}  // namespace playden::homebrew
