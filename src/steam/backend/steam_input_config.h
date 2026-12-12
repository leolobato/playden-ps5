// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "steam/backend/cm_client.h"
#include "steam/backend/http_client.h"
#include "steam/backend/workshop_client.h"
#include "steam/backend/workshop_legacy.h"
#include "steam/session_store.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::steam {

// A game's own Steam Input configuration, as its developer published it on Steam (#1500). A game that ships no action
// manifest in its files (Streets of Kamurocho) still has one: appinfo config/steamcontrollerconfigdetails lists a
// Workshop file per controller type, and Steam hands the one for the player's controller to the game. The file is an
// old-style UGC file, fetched like an old-style Workshop item (workshop_legacy.h) and checked against the SHA-1 its
// URL names:
//   "steamcontrollerconfigdetails" { "2249297099" { "controller_type" "controller_xboxone"
//                                                   "enabled_branches" "default,beta" } ... }

// A configuration is a small text file; anything larger is refused.
inline constexpr std::uint64_t kSteamInputConfigMaxBytes = 1u << 20;

struct SteamInputConfigChoice {
  std::uint64_t published_file_id = 0;
  std::string controller_type;  // "controller_xboxone"
};

// The configurations Playden can convert for the emulator, best first: Xbox One, then Xbox 360, PS5, PS4 (as a shipped
// manifest is read, runtime::SteamInputConfigPath), and only ones Steam turns on for the public branch ("default" in
// enabled_branches). `appinfo` is the app's PICS text VDF. Empty when the app lists none.
std::vector<SteamInputConfigChoice> SteamInputConfigChoices(std::string_view appinfo);
// The first of them; none when there is none.
std::optional<SteamInputConfigChoice> ChooseSteamInputConfig(std::string_view appinfo);

enum class SteamInputConfigOutcome {
  kFound,   // `text` holds the configuration
  kNone,    // the game has none Playden can use: no need to ask again soon
  kFailed,  // Steam couldn't be asked or the file didn't arrive whole: ask again at the next start
};

struct SteamInputConfigFetch {
  SteamInputConfigOutcome outcome = SteamInputConfigOutcome::kFailed;
  std::string text;
  SteamInputConfigChoice choice;
  std::string detail;  // short, for a log line ("appinfo=network", "details=missing", "http=404", "sha1")
};

// The app's PICS text VDF; none when Steam couldn't be asked (the reason in `detail`).
using SteamInputAppInfoFn =
    std::function<std::optional<std::string>(std::uint32_t app_id, const std::atomic<bool>& cancel, std::string* detail)>;

// Reads the app's appinfo, chooses a configuration, asks Steam for its file's details (PublishedFile.GetDetails#1
// over `run`) and downloads it over `perform` from Steam's user content server: https, at most
// kSteamInputConfigMaxBytes, and the SHA-1 the URL names. A file Steam can't serve that way (too large, no usable URL,
// banned) is passed over for the next one.
SteamInputConfigFetch FetchSteamInputConfig(const SteamInputAppInfoFn& app_info, const WorkshopSessionRunner& run,
                                            const LegacyWorkshopPerform& perform, std::uint32_t app_id,
                                            const std::atomic<bool>& cancel);
// The same over a CM client and the signed-in session, with `http` for the file.
SteamInputConfigFetch FetchSteamInputConfig(CmClient& cm, const StoredSession& session, HttpClient& http,
                                            std::uint32_t app_id, const std::atomic<bool>& cancel);

}  // namespace playden::steam
