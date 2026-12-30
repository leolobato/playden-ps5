#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playden::runtime {

// The stage manifest (stage.json at the root of an unpacked publisher archive): what a
// publisher's games need placed in their title folder before Play. Everything specific to a
// publisher (file names, launch arguments, credential fields) is data here; Playden only knows
// these generic shapes. Version 1; unknown top-level keys are refused.
inline constexpr const char* kPublisherStageManifestName = "stage.json";
inline constexpr std::size_t kMaxPublisherStageManifestBytes = 64 * 1024;

enum class StageArch { kX86, kX64 };
enum class StageCharset { kBase64, kToken };

// How to read a credential blob: a JSON object of at most max_bytes whose first present
// stage field is a string of stage_min..stage_max characters from stage_charset (base64:
// A-Za-z0-9+/=; token: A-Za-z0-9+/=._-, for JWTs and base64url tokens). The first present
// display field names the account in the UI.
struct PublisherAccountSpec {
  std::string name;  // UI text
  std::vector<std::string> display_fields;
  std::vector<std::string> stage_fields;
  // Optional: the sign-in fields of a second value the credential file carries on its second line, the first of them
  // the sign-in holds as 1 to 1024 printable characters without spaces (Rockstar's RememberedMachineToken, without
  // which an account with two-factor authentication is refused, #1252). A sign-in without one gets a one-line file.
  std::vector<std::string> stage_extra_fields;
  StageCharset stage_charset = StageCharset::kBase64;
  std::size_t stage_min = 0;
  std::size_t stage_max = 0;
  std::size_t max_bytes = 0;
};

// Optional Steam depot manifest pin for a publisher runtime installer: Playden prefers the pinned version
// (already extracted on disk, matching sha256 in the game's folder, or downloaded from Steam depot_id at
// manifest_id under the game's own Steam app license and verified against sha256), falling back to the
// game's bundled installer if offline or if Steam no longer serves the manifest.
struct PublisherRuntimeDepotPin {
  std::uint32_t depot_id = 0;
  std::uint64_t manifest_id = 0;
  std::string file;     // relative path inside depot, e.g. "Redistributables/Social-Club-Setup.exe"
  std::string sha256;   // lowercase 64-hex SHA-256
  std::string version;  // expected runtime version string, e.g. "2.4.0.319"
};

// A runtime extracted from an installer the game ships (paths below the install root).
struct PublisherRuntimeSpec {
  std::string label;                          // UI text
  std::vector<std::string> installers;        // first one present wins
  std::string version_file;                   // inside the installer's archive
  std::map<std::string, std::string> folders;  // archive top folder -> folder below the version folder
  std::optional<PublisherRuntimeDepotPin> steam_depot;
};

struct PublisherTitleSpec {
  StageArch arch = StageArch::kX86;
  std::string args;
  // More values for the ini lines, as ${title.<key>}: keys [a-z0-9_]{1,32} (not "args"), single-line
  // values of at most 256 bytes, up to 16 of them.
  std::map<std::string, std::string> vars;
  // The program Playden starts for this title instead of Steam's launch entries (a launcher that
  // would start the game as another process), relative to the game's install root (not the
  // title folder). "" = Steam's.
  std::string program;
  // Arguments for program, on the game's command line ("" = none). Only with program.
  std::string program_args;
  // "status": "untested": nobody has played it through the pack yet. Playden tells the player so once,
  // before the first Play, and reports name it. Absent = tested (every title of an older pack). An older
  // Playden ignores the key: title objects don't refuse keys they don't know.
  bool untested = false;
  // Optional Wine DLL override list (e.g. "wintrust=n,b") added for this title.
  std::string dll_overrides;
};

struct PublisherDllOverride {
  std::string value;
  std::optional<StageArch> arch;  // none = every title
};

// One file placed in the title folder: a file of the unpacked pack (source), literal text, or a file Playden took
// from the publisher's own download (vendor: a name of the vendor section's files).
struct PublisherStageFile {
  std::optional<std::string> source;
  std::optional<std::string> text;
  std::optional<std::string> vendor;
  std::string target;
  std::string keep_original;      // "" = none
  std::optional<StageArch> arch;  // none = every title
};

struct PublisherStageIni {
  std::string target;
  std::vector<std::string> lines;  // may use ${title.args} and ${runtime}
};

// Read after a session: when the file's trimmed content equals `expired`, the account expired;
// when it equals `missing` (optional, "" = none), the game started without any sign-in; when it equals
// `refused` (optional, "" = none), the publisher accepted the sign-in but refused this game for the account.
// `detail` (optional, "" = none) is a file beside it naming the refused call, for the log only.
struct PublisherStatusSpec {
  std::string file;
  std::string expired;
  std::string missing;
  std::string refused;
  std::string detail;
};

// A launcher the title runs beside the game, in a second process on the game's Wine server ([helper] in the
// profile, kit capability helper-process). program is relative to the title folder and ends in .exe; the
// program writes ready, a path below the bottle's drive_c, when the game may start; the title waits wait
// seconds (1-120) for it.
struct PublisherHelperSpec {
  std::string program;
  std::string ready;
  std::uint32_t wait = 60;
  // "launcher": the game's required storefront launcher (the runtime reports it as the parent); "" otherwise.
  std::string identity;
};

struct PublisherHeaderField {
  std::string header;  // HTTP header name (not Cookie, Host or Content-Length)
  std::string field;   // sign-in blob field: "Name" or "Object.Name"
  std::string prefix;  // optional literal prefix before the field value (e.g. "Bearer ")
};

// How Playden renews a sign-in before it runs out: one HTTPS GET (or POST with an
// application/x-www-form-urlencoded body when `form` or `form_fields` is set, or a JSON
// body when `json_body` is set) whose answer replaces some of the sign-in's fields.
// Names refer to the credential blob: "Field" or "Object.Field" (one level).
struct PublisherRefreshSpec {
  std::string url;                                           // https://, no spaces or control characters
  std::vector<std::pair<std::string, std::string>> headers;  // sent as is (not Cookie, Host or Content-Length)
  // Headers built from sign-in blob fields: "<prefix><blob[field]>".
  std::vector<PublisherHeaderField> header_fields;
  // Cookie name -> blob field: sent from the sign-in, and the answer must set each of them again
  // (Set-Cookie); the new values are stored back in the same fields.
  std::vector<std::pair<std::string, std::string>> cookies;
  // Optional POST form parameters: `form` holds literal values and `form_fields` maps parameter names to
  // sign-in blob fields. Non-empty sends a POST with application/x-www-form-urlencoded body.
  std::vector<std::pair<std::string, std::string>> form;
  std::vector<std::pair<std::string, std::string>> form_fields;
  // Optional literal JSON body for POST (application/json); cannot be combined with form/form_fields.
  std::string json_body;
  std::vector<std::string> fields;      // answer fields copied into the sign-in; a stage field is among them
  std::string ok_field;                 // a boolean the answer must hold true; "" = none
  std::vector<long> expired_statuses;   // HTTP statuses that mean the sign-in is gone
  std::uint32_t every_hours = 24;       // 1-168: renew when the last renewal is older
  std::uint32_t before_launch_minutes = 0;  // 0-1440: renew before placing the credential; 0 = not then
};

// How a short-lived token the player pastes from the publisher's own page becomes a sign-in (signin.exchange):
// one fixed OAuth shape, token -> code -> tokens, all on the console.
// - Step A: POST auth_form plus token_field=<token> to auth_url (form body; the token is never in a URL). The
//   answer is a redirect, not followed: its Location carries code=<code>.
// - Step B: POST token_form plus code=<code> to token_url. The answer's `fields` become the sign-in blob.
// - display (optional, best effort): GET display.url with "Authorization: Bearer <answer's stage field>"; the first
//   object in the answer's `list` array whose where_field is where_value gives its `field` as the account name.
// A paste that already holds one of account.stage_extra_fields (a sign-in copied from Playden for Mac) skips it.
struct PublisherSignInDisplaySpec {
  std::string url;                                           // https://
  std::vector<std::pair<std::string, std::string>> headers;  // sent as is (not Authorization, Cookie, Host...)
  std::string list;         // "Object.Array" or "Array" in the answer
  std::string where_field;  // "" = the first object
  std::string where_value;
  std::string field;        // a string member of that object
};

struct PublisherSignInExchangeSpec {
  std::string token_field;  // the pasted page's token field, and the step A form parameter (or token_header value)
  std::string auth_url;     // https:// (empty for a 1-step GET header exchange when token_header is set)
  std::vector<std::pair<std::string, std::string>> auth_form;
  std::string token_url;    // https://
  std::vector<std::pair<std::string, std::string>> token_form;
  // Optional 1-step header exchange (no auth_url/auth_form/token_form): GET (or POST when token_json_body is
  // set) token_url with token_headers plus "<token_header>: <token_prefix><pasted token>".
  std::string token_header;
  std::string token_prefix;
  std::vector<std::pair<std::string, std::string>> token_headers;
  std::string token_json_body;
  std::vector<std::string> fields;  // step B answer fields kept: a stage field and a stage extra field among them
  std::optional<PublisherSignInDisplaySpec> display;
};

// A machine registry value (HKLM, both registry views) the game needs before it starts, written into the game's
// bottle at each Play. value may use ${title_folder}: the Windows path of the title folder, without a trailing
// backslash.
struct PublisherRegistryValue {
  std::string key;  // below HKLM, starting with "Software\"
  std::string name;
  std::string value;
};

// Files the publisher's own installer carries, which Playden never hosts: the console downloads the installer from
// the publisher (url, at most max_bytes) and keeps only the files whose SHA-256 is listed for a name. The installer's
// format is NSIS (runtime/nsis_reader.h); its own bytes are not pinned, the files' are.
struct PublisherVendorSpec {
  std::string label;  // UI text: "Ubisoft Connect"
  std::string url;    // https://
  std::uint64_t max_bytes = 0;
  std::map<std::string, std::vector<std::string>> files;  // name -> accepted SHA-256 (lowercase hex)
};

struct PublisherStageManifest {
  // A publisher without sign-in (no account and no credential_file) has an empty account: needs_account() is false.
  PublisherAccountSpec account;
  std::string signin_page;  // "" = none
  std::optional<PublisherSignInExchangeSpec> signin_exchange;
  std::optional<PublisherRefreshSpec> refresh;
  std::optional<PublisherRuntimeSpec> runtime;
  std::map<std::string, PublisherTitleSpec> titles;  // Steam app id (decimal) -> title
  // "default_title": how a game the pack doesn't list is served when the player turns the publisher on for it (Game
  // settings, PublisherTitleFor). It has no arch or program: Playden starts the program it would start anyway, whose
  // PE header gives the arch, and program_args go on that program's command line. Absent: such a game isn't served.
  // Each Playden build reads only the pack version it pins (or older ones), so an older build never meets the key.
  std::optional<PublisherTitleSpec> default_title;
  std::vector<PublisherStageFile> files;             // in placement order
  std::optional<PublisherStageIni> ini;
  std::string credential_file;
  std::optional<PublisherStatusSpec> status;
  // Other installers of the game (paths below the install root) the pack stands in for, like the
  // runtime's installers: the game's install scripts don't need to run them.
  std::vector<std::string> covered_installers;
  std::optional<PublisherHelperSpec> helper;
  std::vector<PublisherRegistryValue> registry;
  std::optional<PublisherVendorSpec> vendor;
  std::vector<PublisherDllOverride> dll_overrides;

  bool needs_account() const { return !credential_file.empty(); }
};

// Parses and validates a manifest. Required: version (1), titles and files. account and credential_file come
// together or not at all (a publisher without sign-in, which then has no signin, refresh or status either);
// runtime, ini, covered_installers, helper, registry and vendor are optional. Paths are relative with '/'
// separators and no empty, "." or ".." parts, drive, backslash or control characters. On
// failure, reason says what is wrong.
bool ParsePublisherStageManifest(std::string_view text, PublisherStageManifest* manifest, std::string* reason);

// Reads <directory>/stage.json (a regular file, links not followed) and parses it.
bool LoadPublisherStageManifest(const std::string& directory, PublisherStageManifest* manifest, std::string* reason);

// The ini lines with ${title.args}, ${title.<key>} (the title's vars), ${app} (the game's Steam app id, app_id),
// ${locale} (the language the game was installed in, such as fr_FR; "" when Playden doesn't know it) and ${runtime}
// replaced. A locale that isn't a plain language code is an error.
// runtime_path is the Windows path of the runtime's version folder ("" when there is none). An
// unknown variable, ${runtime} without a runtime, or a value with a line break is an error. The
// parser accepts ${title.<key>} only when every title defines that key.
// The registry values with ${title_folder} replaced by title_folder (a Windows path, no trailing backslash). A
// value with a line break is an error.
bool ExpandPublisherRegistry(const PublisherStageManifest& manifest, const std::string& title_folder,
                             std::vector<PublisherRegistryValue>* values, std::string* reason);

bool ExpandPublisherStageIni(const PublisherStageManifest& manifest, const PublisherTitleSpec& title,
                             const std::string& runtime_path, std::vector<std::string>* lines, std::string* reason,
                             const std::string& app_id = {}, const std::string& locale = {});

// The player's choice for a publisher that serves only the games its pack lists (Game settings › Ubisoft Connect):
// automatic (the pack's list), on (a game it doesn't list too, through the default title) or off (never).
enum class PublisherChoice { kAuto, kOn, kOff };
PublisherChoice PublisherChoiceFromSetting(std::string_view value);  // "on", "off", anything else automatic

// The title a game is served with: the pack's own entry for app_id (automatic or on), or, when the player turned it on
// (or left it automatic and the game's Steam page names the publisher's launcher: store_names) and the pack has a
// default title, that one with program_arch (from the game's program; none: not served). Nothing when the choice is
// off.
std::optional<PublisherTitleSpec> PublisherTitleFor(const PublisherStageManifest& manifest, const std::string& app_id,
                                                    PublisherChoice choice, std::optional<StageArch> program_arch,
                                                    bool store_names = false);

// The pack's title for a game the pack can't know by Steam app ID (an EA app copy added from a folder): the one whose
// vars.content_ids, a comma-separated list, names one of content_ids (from the game's __Installer/installerdata.xml).
// *app_id gets its key. Nothing when no title names one, or when more than one does.
std::optional<PublisherTitleSpec> PublisherTitleForContentIds(const PublisherStageManifest& manifest,
                                                              const std::vector<std::string>& content_ids,
                                                              std::string* app_id);

// The title an EA game is served with, whatever store it came from. The pack's own entry: by app_id (a Steam game's
// app ID; "" for another store's), then by content_ids (from its __Installer/installerdata.xml), with *listed_as set to
// that entry's key when it isn't app_id. A game the pack doesn't list gets the pack's default title, with program_arch
// (from the game's program; none: not served) and its vars content_ids and title filled from the game's own
// installerdata.xml (name: its title there), when the player turned it on (Game settings › EA app), or left it
// automatic and the game checks its licence through EA's Activation DLL (activation); *unlisted is then set. Nothing
// when the choice is off, or for an unlisted game with no content ID.
//
// The stand-in asks EA for the licence of the first content ID it is given when the game doesn't name one (Mass Effect 2
// lists nine), and EA refuses an ID the player doesn't own. owned is an EA-store game's own value (GameId::value;
// empty for a copy from elsewhere): the one of content_ids it stands for goes first in the title's vars.content_ids,
// listed or not. An owned value that content_ids doesn't name changes nothing.
std::optional<PublisherTitleSpec> EAPublisherTitleFor(const PublisherStageManifest& manifest, const std::string& app_id,
                                                      const std::vector<std::string>& content_ids,
                                                      const std::string& name, PublisherChoice choice,
                                                      std::optional<StageArch> program_arch, bool activation,
                                                      std::string* listed_as, bool* unlisted,
                                                      const std::string& owned = {});

// Combined ';'-separated Wine DLL override list for title (pack entries matching title.arch, then title.dll_overrides).
std::string PublisherDllOverridesFor(const PublisherStageManifest& manifest, const PublisherTitleSpec& title);

}  // namespace playden::runtime
