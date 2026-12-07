#pragma once

#include "runtime/publisher_manifest.h"
#include "runtime/publisher_pack.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playden::runtime {

// A publisher account on the console: the credential blob the player's sign-in delivered
// (opaque JSON, read only through the stage manifest's account spec), kept privately in the
// Steam state root as publisher-account-<slug>.v1 (0600, replaced atomically). Playden never
// checks it over the network: a launch that finds it expired leaves a status file, and the
// account becomes Expired (display name kept, blob dropped) until the player signs in again.
enum class PublisherAccountState { kSignedOut, kSignedIn, kExpired };

struct PublisherAccount {
  PublisherAccountState state = PublisherAccountState::kSignedOut;
  std::string display;          // the account's display field ("" when the blob has none)
  std::uint64_t obtained_at = 0;  // unix seconds of the sign-in
  std::uint64_t renewed_at = 0;   // unix seconds of the last refresh (RefreshPublisherAccount), else obtained_at
  bool refreshed = false;         // renewed at least once since the sign-in
};

// One refresh request and its answer, for the transport the caller provides (HTTPS in Playden, a
// fake in tests). The request's Cookie header and POST body hold secrets: the transport never logs them.
struct PublisherRefreshRequest {
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;  // non-empty: POST body
  std::uint32_t timeout_ms = 0;  // the whole request; 0 = the transport's default
};
struct PublisherRefreshAnswer {
  bool reached = false;  // false: no HTTP answer (network, TLS, timeout)
  long status = 0;
  std::vector<std::pair<std::string, std::string>> headers;  // all of them, Set-Cookie included, in order
  std::string body;
};
using PublisherRefreshTransport = std::function<PublisherRefreshAnswer(const PublisherRefreshRequest&)>;

enum class PublisherRefreshResult {
  kRefreshed,        // the sign-in now holds the answer's fields and cookies
  kExpired,          // the server says the sign-in is gone: the account is Expired
  kFailed,           // nothing changed (no answer, an answer Playden can't use, or a sign-in in the meantime)
  kNotRefreshable,   // the sign-in lacks the refresh cookies (pasted, or from an older page)
  kSignedOut,        // no signed-in account
};
struct PublisherRefreshOutcome {
  PublisherRefreshResult result = PublisherRefreshResult::kFailed;
  long status = 0;     // the HTTP status, when there was an answer
  std::string reason;  // for the log; never holds a secret
};

const char* PublisherRefreshResultName(PublisherRefreshResult result);

// "rockstar": the name used in file names and recipes.
const char* PublisherSlug(Publisher publisher);
// publisher-account-<slug>.v1
std::string PublisherAccountFileName(Publisher publisher);

// The sign-in sink. Accepts a JSON object of at most spec.max_bytes whose first present stage
// field is a string matching the spec's pattern, and stores it whole, replacing any account.
// display receives the first present display field. Copies of the blob are wiped; the caller
// wipes its own. On refusal, reason is a sentence for the player.
bool AcceptPublisherCredential(const std::string& state_root, Publisher publisher, std::string_view blob,
                               const PublisherAccountSpec& spec, std::uint64_t now, std::string* display,
                               std::string* reason);

// A phone sign-in that pasted a publisher page's short-lived token (PublisherSignInExchangeSpec): whether the
// paste goes through the exchange. Not when the manifest has none, or when the paste is a JSON object that already
// holds one of account.stage_extra_fields (a sign-in copied from Playden for Mac): that one is accepted as it is.
bool PublisherSignInNeedsExchange(std::string_view paste, const PublisherStageManifest& manifest);

// The exchange's request budgets, per call: a code, the tokens, the account name. Together they stay within the
// phone page's 30 s wait (RuntimeHost::SubmitPublisherSignInNow).
inline constexpr std::uint32_t kPublisherExchangeCodeTimeoutMs = 10'000;
inline constexpr std::uint32_t kPublisherExchangeTokenTimeoutMs = 10'000;
inline constexpr std::uint32_t kPublisherExchangeDisplayTimeoutMs = 4'000;

struct PublisherSignInExchange {
  bool ok = false;
  std::string blob;     // the sign-in to accept (AcceptPublisherCredential); the caller wipes it
  std::string message;  // a fixed sentence for the player
  std::string log;      // the step and HTTP status that failed; never a token, code, address or answer text
};

// Turns a pasted token into a sign-in: the publisher page's whole answer (JSON, with text around it), or the bare
// token. Step A trades it for a code, step B the code for the tokens (see PublisherSignInExchangeSpec); the
// account name is looked up last and never fails the sign-in (a bad or missing one is left out). The blob holds
// the spec's fields and account.display_fields[0]. Every copy of a token, the code and the redirect is wiped.
PublisherSignInExchange ExchangePublisherSignIn(std::string_view paste, const PublisherSignInExchangeSpec& exchange,
                                                const PublisherAccountSpec& account,
                                                const PublisherRefreshTransport& transport);

// The stored account; a missing or damaged file is kSignedOut.
PublisherAccount LoadPublisherAccount(const std::string& state_root, Publisher publisher);

// The stage value of a signed-in account, for the credential file: the stage field, then "\n" and the stage extra
// field when the spec names one and the sign-in holds it (PublisherAccountSpec::stage_extra_fields). The caller wipes it
// (steam::ZeroizeSecret) once written.
bool PublisherStageValue(const std::string& state_root, Publisher publisher, const PublisherAccountSpec& spec,
                         std::string* value, std::string* reason);

// Drops the blob and keeps the display name and sign-in time. Nothing to do when signed out.
bool MarkPublisherAccountExpired(const std::string& state_root, Publisher publisher, std::string* reason);

// Renews a signed-in account with the pack's refresh recipe: one request carrying the recipe's
// cookies (read from the sign-in), then the answer's recipe fields and renewed cookies replace the
// old ones, and renewed_at becomes now. The display name and sign-in time stay. An answer whose
// status is one of refresh.expired_statuses marks the account expired. The account is re-read
// before writing: a sign-in, sign-out or expiry in the meantime wins and the result is kFailed.
// Every copy of a secret is wiped.
PublisherRefreshOutcome RefreshPublisherAccount(const std::string& state_root, Publisher publisher,
                                                const PublisherAccountSpec& account, const PublisherRefreshSpec& refresh,
                                                const PublisherRefreshTransport& transport, std::uint64_t now);

// The publisher titles whose "not tested yet" notice the player went past (PublisherTitleSpec::untested), by
// Steam app id: publisher-untested-<slug>.v1, one decimal id per line. It isn't part of the account: signing
// out keeps it. A missing or damaged file holds none, so the notice shows again.
std::string PublisherUntestedFileName(Publisher publisher);
bool PublisherUntestedNoticeSeen(const std::string& state_root, Publisher publisher, std::uint32_t app);
bool NotePublisherUntestedNoticeSeen(const std::string& state_root, Publisher publisher, std::uint32_t app,
                                     std::string* reason);

// Deletes the account. Signed out already is success.
bool SignOutPublisherAccount(const std::string& state_root, Publisher publisher, std::string* reason);

// What the status a session left says (PublisherStatusSpec).
enum class PublisherSessionVerdict { kNone, kExpired, kMissing, kRefused };
struct PublisherSessionStatus {
  PublisherSessionVerdict verdict = PublisherSessionVerdict::kNone;
  // The first line of status.detail, kept to letters, digits, spaces and =._:- and cut to 160 characters,
  // its code= key written error= (the log redaction keeps that); "" when the pack names no detail file or the
  // session left none. Logged; PublisherTitleNotActivated is the one decision read from it.
  std::string detail;
  // When the launcher wrote the status (the file's modification time, unix seconds): a status older than the
  // account's current credential was about an earlier one.
  std::uint64_t written_at = 0;
};

// After a session of a staged game: reads <title_folder>/<status.file> and its detail file (links not
// followed) without changing anything. A missing status file is kNone.
bool ReadPublisherSessionStatus(const std::string& title_folder, const PublisherStatusSpec& status,
                                PublisherSessionStatus* session, std::string* reason);

// Whether a refused session was Rockstar Games refusing the game's launch data because the account doesn't hold the
// game yet (#1275): the refused call is GetTitleLaunchData and Rockstar's code NotAllowed.TitleAccessToken. A Steam
// purchase reaches the account only once the real Rockstar Games Launcher has started the game through Steam.
bool PublisherTitleNotActivated(const PublisherSessionStatus& session);

// Deletes the status file and its detail file once their verdict is applied. Missing files are success.
bool RemovePublisherSessionStatus(const std::string& title_folder, const PublisherStatusSpec& status,
                                  std::string* reason);

// Read, apply and remove in one: when the status says expired the account is marked expired and
// *expired is set; when it says missing (the game started without a sign-in) *missing is set once
// the file is gone, and the account stays as it is. The file is deleted once read, but stays when
// the account could not be marked. A missing file changes nothing.
bool ApplyPublisherSessionStatus(const std::string& state_root, Publisher publisher, const std::string& title_folder,
                                 const PublisherStatusSpec& status, bool* expired, std::string* reason,
                                 bool* missing = nullptr);

}  // namespace playden::runtime
