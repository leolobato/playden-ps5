// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EA's service aggregation layer (the GraphQL endpoint the EA app reads): the account's games, their catalog
// definitions (content ID, program, install folder), their builds, and a build's download address. Every call carries
// the player's EA access token (the publisher account's sign-in, runtime/publisher_account.h). Built on
// steam::HttpClient, so neither the token, the addresses nor the answers enter a log.

#include "steam/backend/http_client.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::ea {

inline constexpr char kServiceLayerUrl[] = "https://service-aggregation-layer.juno.ea.com/graphql";

using Transport = std::function<steam::HttpResponse(const steam::HttpRequest&, const std::atomic<bool>&)>;
Transport ClientTransport(std::string ca_bundle);

enum class ApiStatus {
  kOk,
  kNetwork,       // no HTTP answer
  kUnauthorized,  // 401, or a GraphQL error that says the token is missing, invalid or expired
  kHttp,          // another HTTP status
  kGraphql,       // an answer with errors and no usable data
  kMalformed,     // an answer Playden can't read
  kCanceled,
};
const char* ApiStatusName(ApiStatus status);

// The JSON body of a GraphQL POST: operationName, query and variables (a JSON object, written by the caller).
std::string GraphqlBody(std::string_view operation, std::string_view query, std::string_view variables_json);

struct CallResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  std::string body;  // the answer, when there was one; never logged
};
// POSTs a GraphQL body with "Authorization: Bearer <token>". 401 is kUnauthorized; other non-200 statuses are kHttp.
CallResult CallServiceLayer(Transport& transport, std::string_view access_token, std::string_view body,
                            const std::atomic<bool>& cancel);
// Whether a GraphQL answer's errors say the token is missing or no good: EA may refuse a token that way in an HTTP 200
// answer instead of with a 401.
bool RefusesToken(std::string_view body);
// Whether a GraphQL answer carries any error: a field it answers null may then be EA failing, not a thing EA lacks.
bool HasErrors(std::string_view body);

// --- The signed-in account ------------------------------------------------------------------------------------

inline constexpr char kTokenInfoUrl[] = "https://accounts.ea.com/connect/tokeninfo";

struct TokenInfo {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  std::string user_id;          // the EA account's user ID: hashed into the account key, never logged or shown
  std::uint64_t expires_in = 0;  // seconds the token has left
};
// Asks EA whom an access token belongs to (GET, the token in an access_token header, never in the URL). 400, 401 and
// 403 are kUnauthorized: the token is no good.
TokenInfo FetchTokenInfo(Transport& transport, std::string_view access_token, const std::atomic<bool>& cancel);
// The answer's user_id (digits) and expires_in; kMalformed without a usable user_id.
TokenInfo ParseTokenInfo(std::string_view body);

// --- The account's games ---------------------------------------------------------------------------------------

struct OwnedProduct {
  std::string offer_id;    // the game's Origin offer ID ("Origin.OFR.50.0001452"): what every later call names
  std::string name;        // the product's name
  std::string slug;        // the game's slug ("titanfall-2")
  std::string base_title;  // the base game's title, when the product names one
  std::string status;      // the account's status for it ("ACTIVE", ...)
  bool downloadable = false;
  std::optional<std::uint64_t> acquired_at;  // unix seconds the account first got it (initialEntitlementDate)
};

struct OwnedGamesPage {
  ApiStatus status = ApiStatus::kMalformed;
  std::vector<OwnedProduct> items;
  std::string next;  // the next page's cursor; empty on the last page
  std::uint64_t total = 0;
};

inline constexpr std::uint32_t kOwnedGamesPageSize = 100;
// One page of the account's PC full games from EA's own store, Steam and Epic (`next` empty: the first page).
std::string OwnedGamesBody(std::string_view next, std::uint32_t limit = kOwnedGamesPageSize);
OwnedGamesPage ParseOwnedGames(std::string_view body);

// --- A game's page: its pictures and facts ---------------------------------------------------------------------

struct GameDetails {
  bool found = false;          // EA knows the slug
  std::string title;
  std::string description;     // EA's short description
  std::string studio;
  std::string publisher;
  std::vector<std::string> genres;
  std::string cover;           // the 9:16 pack art's address (app-images.ea.com), as EA gives it
  std::string hero;            // the 16:9 key art's address
  // Each picture's size as EA gives it (0 when it doesn't say): one small enough is fetched as it is (ea/art_url.h).
  std::uint32_t cover_width = 0, cover_height = 0;
  std::uint32_t hero_width = 0, hero_height = 0;
  // The PC disk space EA's system requirements ask for (EaStorageBytes); nothing when they don't say.
  std::optional<std::uint64_t> storage_bytes;
};

// The disk space one of EA's system requirements (HTML, a "<b>Label:</b> value" line each) asks for: the first size
// ("45GB", "50 GB", "At least 25 GB", "1.5 TB") on a line whose label names storage or a hard drive, in bytes
// (decimal units). Nothing when no such line has a size.
std::optional<std::uint64_t> EaStorageBytes(std::string_view requirements);

struct GameDetailsResult {
  ApiStatus status = ApiStatus::kMalformed;
  std::vector<GameDetails> games;  // one per slug asked for, in that order
};

inline constexpr std::size_t kMaxGamesPerCall = 20;
// Up to kMaxGamesPerCall games by slug in one call (one alias each, the slugs as variables), in English.
std::string GameDetailsBody(const std::vector<std::string>& slugs);
GameDetailsResult ParseGameDetails(std::string_view body, std::size_t count);

// --- Catalog definitions ---------------------------------------------------------------------------------------

struct OfferBuild {
  std::string version;        // the download's version
  std::string game_version;   // the game's own version, when EA lists it
  std::string download_type;  // "LIVE", ...
};

struct LegacyOffer {
  std::string offer_id;
  std::string content_id;              // "1039093": what the game's installerdata.xml and the EA stand-in name
  std::string display_name;
  std::string installation_directory;  // the folder name the EA app installs into ("Titanfall2")
  std::string execute_path_override;   // the program, as the EA app writes it ("[HKEY_...\Install Dir]Titanfall2.exe")
  std::string install_check_override;  // the file whose presence means "installed", in the same form
  std::string execute_parameters;
  std::string software_id;
  std::string software_platform;       // "PCWIN"
  std::string download_package_type;   // "DownloadInPlace", ...
  std::string dip_manifest_relative_path;  // "__Installer/installerdata.xml"
  std::string processor_architecture;
  bool downloadable = false;
  std::vector<OfferBuild> downloads;
};

struct LegacyOffersResult {
  ApiStatus status = ApiStatus::kMalformed;
  std::vector<LegacyOffer> offers;
};

// At most kMaxOffersPerCall offer IDs per call.
inline constexpr std::size_t kMaxOffersPerCall = 100;
std::string LegacyOffersBody(const std::vector<std::string>& offer_ids);
LegacyOffersResult ParseLegacyOffers(std::string_view body);

// --- Builds and their download ---------------------------------------------------------------------------------

struct AvailableBuild {
  std::string build_id;
  std::string download_type;
  std::string game_version;
  std::string live_date;
};

struct AvailableBuildsResult {
  ApiStatus status = ApiStatus::kMalformed;
  std::vector<AvailableBuild> builds;
};

std::string AvailableBuildsBody(std::string_view offer_id);
AvailableBuildsResult ParseAvailableBuilds(std::string_view body);

struct DownloadUrlResult {
  ApiStatus status = ApiStatus::kMalformed;
  std::string url;       // the build's ZIP (ea/zip.h); signed, short-lived: never logged
  std::string sync_url;  // EA's sync package, when there is one
};

// `build_id` empty: the live build.
std::string DownloadUrlBody(std::string_view offer_id, std::string_view build_id);
DownloadUrlResult ParseDownloadUrl(std::string_view body);

// An https:// address with a host and no user info, spaces or control characters.
bool IsAllowedDownloadUrl(std::string_view url);

// Turns "[HKEY_LOCAL_MACHINE\SOFTWARE\Respawn\Titanfall2\Install Dir]Titanfall2.exe" (or a plain relative path) into
// the path below the install folder, with '/' separators ("Titanfall2.exe"). Empty when it can't (an absolute path,
// "..", another root).
std::string InstallRelativePath(std::string_view ea_path);

}  // namespace playden::ea
