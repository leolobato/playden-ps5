// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Downloads and assembles an Epic BuildPatch Windows build into a game folder (<root>), below EpicInstallRunner.
// Plans once into .playden-epic/plan (secret-free), fetches each unique referenced chunk once across bounded workers,
// writes slices into target files, verifies whole-file SHA-1 + byte size before committing to .playden-download/epic-journal,
// and refreshes ManifestLocation on CDN 401/403 link expiry. Never persists or logs CDN tokens or AES keys.

#include "epic/chunk_fetch.h"
#include "epic/client_config.h"
#include "epic/http.h"
#include "epic/plan_file.h"
#include "epic/session.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::epic {

inline constexpr std::uint64_t kEpicSpaceMargin = 64ull * 1024 * 1024;
inline constexpr int kDefaultParallel = 4;
inline constexpr int kMaxParallel = 16;
inline constexpr std::size_t kWorkerStackBytes = 256 * 1024;
inline constexpr std::size_t kPlannerStackBytes = 1024 * 1024;
inline constexpr int kMaxLinkRefreshesPerChunk = 2;

class EpicInstaller {
 public:
  struct Hooks {
    std::function<Transport()> make_transport;
    std::function<ClientConfig()> config;
    std::function<AccessToken(const std::atomic<bool>& cancel)> token;
    std::function<std::string()> account_id;
    std::function<void(std::uint64_t generation, std::string_view token)> invalidate;
    std::function<std::uint64_t(const std::string& path)> free_bytes;
    ChunkPause pause;
    std::function<void(const std::string& line)> log;
    std::function<void(const char* endpoint)> endpoint;
    // The app heap's live bytes (default: platform::OwnedHeapLiveBytes, the PS5 app's owned heap; nothing elsewhere):
    // logged after planning and as the download's peak.
    std::function<std::optional<std::size_t>()> heap_bytes;
    int parallel = kDefaultParallel;
  };

  struct Target {
    std::string catalog_item_id;  // 32 lowercase hex
    std::string root;             // absolute path, created when missing
    std::string seed_list;        // optional .playden-files path to preserve case on updates
    bool use_selected_tags = false;
    std::vector<std::string> selected_tags;
    // Phase 6 enables ownership-token games; Phase 3 keeps this false so install refuses before downloading.
    bool allow_ownership_token = false;
  };

  struct Progress {
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    std::uint64_t held = 0;
  };

  struct Outcome {
    enum class Error {
      kNone,
      kCanceled,
      kSignedOut,
      kNetwork,
      kCorrupt,
      kNoSpace,
      kStorage,
      kProtocol,
      kNoBuild,
      kNotOwned,
      kPartnerLauncher,
      kOwnershipTokenUnsupported,
      kChunkUnavailable,  // a chunk every CDN says is missing, or still refused after the links were refreshed
    };
    Error error = Error::kProtocol;
    std::uint64_t install_bytes = 0;
    std::uint64_t download_bytes = 0;
    std::size_t files = 0;
    std::string build_version;
    std::string manifest_sha1;
    std::string namespace_id;
    std::string catalog_item_id;
    std::string app_name;
    std::string deployment_id;
    std::string installed_account_id;
    bool can_run_offline = true;
    bool ownership_token = false;
    std::string launch_exe;
    std::string launch_working_dir;
    std::string launch_arguments;
    std::string prereq_name;
    std::string prereq_path;
    std::string prereq_args;
    struct Stats {
      int corrupt_retries = 0;
      int stalls = 0;
      int link_fetches = 0;
      int redone_files = 0;
      int parallel = 0;
    } stats;
  };

  explicit EpicInstaller(Hooks hooks);

  Outcome Run(const Target& target, const std::atomic<bool>& cancel,
              const std::function<void(const Progress&)>& progress = {});

 private:
  Hooks hooks_;
};

}  // namespace playden::epic
