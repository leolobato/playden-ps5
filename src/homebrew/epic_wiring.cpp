// epic_wiring.cpp - Epic Games Store in the Mac and PS5 apps, behind the epic-store line.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "homebrew/epic_wiring.hpp"

#include "app/diagnostic_log.h"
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

  const std::string install_logs = config_.install_log_directory.empty() ? logs : config_.install_log_directory;
  install_runner_ = std::make_unique<stores::EpicInstallRunner>(
      *session_, transport, config_.content_language, config_.launcher_exe_path,
      [install_logs](const std::string& line) { app::AppendLogLine(install_logs, "install.log", line); },
      config_.free_bytes);

  stores::EpicAccount::Options account_opts;
  account_opts.log = epic_log;
  account_opts.now_seconds = config_.now_seconds;
  account_opts.wait_poll = config_.wait_poll;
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
      config_.installed_bindings);
  library_ = owned_library_.get();

  owned_details_ = std::make_unique<stores::EpicDetailsSource>(*session_, transport, config_.user_root, epic_log);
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

void EpicServices::SetStaySignedIn(bool stay) {
  account_->SetPersist(stay, [logs = config_.log_directory](const epic::SaveResult& moved) {
    app::AppendLogLine(logs, "auth.log", std::string("stay signed in epic moved=") + (moved.ok ? "1" : "0"));
  });
}

std::unique_ptr<EpicServices> MakeEpicServices(EpicWiringConfig config) {
  if (!config.stay_signed_in && !epic::SessionStore::ForgetIfNotPersisted(config.user_root)) {
    app::AppendLogLine(config.log_directory, "auth.log", "stay signed in epic forget result=failed");
  }
  if (!config.enabled || !config.library_storage) return nullptr;
  return std::unique_ptr<EpicServices>(new EpicServices(std::move(config)));
}

}  // namespace playden::homebrew
