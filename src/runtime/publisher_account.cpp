#include "runtime/publisher_account.h"

#include "platform/storage.h"
#include "steam/backend/json.h"
#include "steam/secret.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace playden::runtime {
namespace {

namespace json = steam::json;
using json::Value;
using steam::ZeroizeSecret;

constexpr std::size_t kMaxDisplayBytes = 128;
constexpr std::size_t kMaxStoredBytes = 80 * 1024;  // a blob of up to 64 KiB plus the wrapper
constexpr std::size_t kMaxStatusBytes = 4096;

bool Fail(std::string* reason, std::string text) {
  if (reason) *reason = std::move(text);
  return false;
}

void WipeBytes(Bytes& bytes) {
  volatile std::uint8_t* data = bytes.data();
  for (std::size_t i = 0; i < bytes.size(); ++i) data[i] = 0;
  bytes.clear();
}

// Wipes every string of a parsed document (keys included): blobs hold secrets.
void WipeJson(Value& value) {
  ZeroizeSecret(const_cast<std::string&>(value.text()));
  for (auto& item : const_cast<Value::Array&>(value.array())) WipeJson(item);
  for (auto& [key, item] : const_cast<Value::Object&>(value.object())) {
    ZeroizeSecret(key);
    WipeJson(item);
  }
}

// Holds a parsed document and wipes it when it goes.
struct WipedJson {
  std::optional<Value> value;
  ~WipedJson() {
    if (value) WipeJson(*value);
  }
};

bool UniqueKeys(const Value& object) {
  std::set<std::string_view> keys;
  for (const auto& entry : object.object())
    if (!keys.insert(entry.first).second) return false;
  return true;
}

bool Base64Char(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' ||
         c == '=';
}

bool TokenChar(unsigned char c) {
  return Base64Char(c) || c == '-' || c == '_' || c == '.';
}

// The first present string among names (nullptr when none).
const Value* FirstString(const Value& object, const std::vector<std::string>& names) {
  for (const auto& name : names) {
    const auto* value = object.Find(name);
    if (value && value->is_string()) return value;
  }
  return nullptr;
}

bool StageValueMatches(const std::string& value, const PublisherAccountSpec& spec) {
  if (value.size() < spec.stage_min || value.size() > spec.stage_max) return false;
  return spec.stage_charset == StageCharset::kToken
             ? std::all_of(value.begin(), value.end(), [](unsigned char c) { return TokenChar(c); })
             : std::all_of(value.begin(), value.end(), [](unsigned char c) { return Base64Char(c); });
}

std::string JsonString(const std::string& text) {
  static const char kHex[] = "0123456789abcdef";
  std::string out = "\"";
  for (unsigned char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c < 0x20) {
      out += "\\u00";
      out += kHex[c >> 4];
      out += kHex[c & 15];
    } else {
      out += static_cast<char>(c);
    }
  }
  return out + "\"";
}

bool Write(const std::string& state_root, Publisher publisher, std::string& text, std::string* reason) {
  const Storage storage(state_root);
  Bytes bytes(text.begin(), text.end());
  ZeroizeSecret(text);
  const auto root = storage.EnsureRootDirectory();
  const auto written = root.ok() ? storage.WriteAtomicPrivate(PublisherAccountFileName(publisher), bytes) : root;
  WipeBytes(bytes);
  return written.ok() || Fail(reason, "Playden couldn't save the account: " + written.message());
}

// The stored wrapper, parsed; empty when missing or damaged.
bool Read(const std::string& state_root, Publisher publisher, WipedJson* document) {
  const Storage storage(state_root);
  auto bytes = storage.Read(PublisherAccountFileName(publisher), kMaxStoredBytes);
  if (!bytes.ok()) return false;
  std::string text(bytes.value().begin(), bytes.value().end());
  WipeBytes(bytes.value());
  json::Limits limits;
  limits.max_bytes = kMaxStoredBytes;
  limits.max_values = 16384;
  document->value = json::Parse(text, limits);
  ZeroizeSecret(text);
  const auto& value = document->value;
  if (!value || !value->is_object() || !UniqueKeys(*value)) return false;
  const auto* version = value->Find("version");
  const auto* state = value->Find("state");
  const auto* display = value->Find("display");
  const auto* obtained = value->Find("obtained_at");
  if (!version || version->AsUint64() != std::optional<std::uint64_t>(1) || !state || !state->is_string() ||
      !display || !display->is_string() || !obtained || !obtained->AsUint64())
    return false;
  if (state->text() == "signed_in") {
    const auto* blob = value->Find("blob");
    return blob && blob->is_object();
  }
  return state->text() == "expired";
}

// A parsed value written back as JSON (numbers keep their text; strings are escaped like JsonString).
void Serialize(const Value& value, std::string& out) {
  switch (value.type()) {
    case Value::Type::kNull: out += "null"; return;
    case Value::Type::kBool: out += value.boolean() ? "true" : "false"; return;
    case Value::Type::kNumber: out += value.text(); return;
    case Value::Type::kString: {
      auto quoted = JsonString(value.text());
      out += quoted;
      ZeroizeSecret(quoted);
      return;
    }
    case Value::Type::kArray: {
      out += '[';
      bool first = true;
      for (const auto& item : value.array()) {
        if (!first) out += ',';
        first = false;
        Serialize(item, out);
      }
      out += ']';
      return;
    }
    case Value::Type::kObject: {
      out += '{';
      bool first = true;
      for (const auto& [key, item] : value.object()) {
        if (!first) out += ',';
        first = false;
        out += JsonString(key) + ':';
        Serialize(item, out);
      }
      out += '}';
      return;
    }
  }
}

// "Name" or "Object.Name" inside a blob (nullptr when absent).
const Value* FindField(const Value& blob, const std::string& field) {
  const auto dot = field.find('.');
  if (dot == std::string::npos) return blob.Find(field);
  const auto* parent = blob.Find(std::string_view(field).substr(0, dot));
  return parent && parent->is_object() ? parent->Find(std::string_view(field).substr(dot + 1)) : nullptr;
}

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
  return text;
}

// A cookie value Playden sends and keeps as is: printable ASCII without space, '"', ',', ';' or '\'.
bool CookieValue(std::string_view value) {
  return !value.empty() && value.size() <= 8192 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return c > 0x20 && c < 0x7f && c != '"' && c != ',' && c != ';' && c != '\\';
  });
}

bool SameText(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
    return std::tolower(x) == std::tolower(y);
  });
}

bool FormFieldValue(std::string_view value) {
  return !value.empty() && value.size() <= 8192 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; });
}

void AppendUrlEncoded(std::string_view text, std::string* out) {
  static const char kHex[] = "0123456789ABCDEF";
  for (unsigned char c : text) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      *out += static_cast<char>(c);
    } else {
      *out += '%';
      *out += kHex[c >> 4];
      *out += kHex[c & 15];
    }
  }
}

// The blob with the refreshed members: top-level fields replaced (or added) from `top`, and
// Object.Name fields replaced inside their objects from `nested`. Values are JSON text.
std::string Rewrite(const Value& blob, const std::vector<std::pair<std::string, std::string>>& top,
                    const std::vector<std::pair<std::string, std::string>>& nested) {
  const auto lookup = [](const std::vector<std::pair<std::string, std::string>>& list, std::string_view key) {
    const auto found = std::find_if(list.begin(), list.end(), [&](const auto& entry) { return entry.first == key; });
    return found == list.end() ? nullptr : &found->second;
  };
  std::string out = "{";
  bool first = true;
  const auto member = [&](const std::string& key) {
    if (!first) out += ',';
    first = false;
    out += JsonString(key) + ':';
  };
  for (const auto& [key, value] : blob.object()) {
    member(key);
    if (const auto* replaced = lookup(top, key)) {
      out += *replaced;
      continue;
    }
    if (!value.is_object()) {
      Serialize(value, out);
      continue;
    }
    // An object some nested fields live in: its members, the renewed ones replaced.
    out += '{';
    bool inner_first = true;
    for (const auto& [inner_key, inner] : value.object()) {
      if (!inner_first) out += ',';
      inner_first = false;
      out += JsonString(inner_key) + ':';
      if (const auto* renewed = lookup(nested, key + "." + inner_key)) out += *renewed;
      else Serialize(inner, out);
    }
    out += '}';
  }
  for (const auto& [key, value] : top)
    if (!blob.Find(key)) {
      member(key);
      out += value;
    }
  return out + "}";
}

void AppendFormParam(std::string_view name, std::string_view value, std::string* body) {
  if (!body->empty()) *body += '&';
  AppendUrlEncoded(name, body);
  *body += '=';
  AppendUrlEncoded(value, body);
}

std::string_view TrimSpace(std::string_view text) {
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!text.empty() && space(text.front())) text.remove_prefix(1);
  while (!text.empty() && space(text.back())) text.remove_suffix(1);
  return text;
}

// A short-lived token a publisher page shows: 16-4096 token characters.
bool PastedTokenValue(std::string_view value) {
  return value.size() >= 16 && value.size() <= 4096 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) { return TokenChar(c); });
}

// A sign-in's long-lived field (account.stage_extra_fields) that a renewal can send: 1-8192 printable characters
// without spaces. The same rule decides whether a paste already holds one and whether step B gave one.
bool LongLivedValue(std::string_view value) {
  return !value.empty() && value.size() <= 8192 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; });
}

bool HoldsLongLivedField(const Value& object, const std::vector<std::string>& names) {
  return std::any_of(names.begin(), names.end(), [&](const std::string& name) {
    const auto* value = object.Find(name);
    return value && value->is_string() && LongLivedValue(value->text());
  });
}

// The JSON object in a paste: a phone's select-all may copy text around it. Empty when there is none.
std::string_view PastedObject(std::string_view paste) {
  const auto open = paste.find('{');
  const auto close = paste.rfind('}');
  return open != std::string_view::npos && close != std::string_view::npos && close > open
             ? paste.substr(open, close - open + 1)
             : std::string_view();
}

// A bare token copied with its quotes: straight, or the curly ones a phone's keyboard or notes app may add.
std::string_view Unquoted(std::string_view text) {
  if (text.size() >= 2 && text.front() == '"' && text.back() == '"') return text.substr(1, text.size() - 2);
  static constexpr std::string_view kOpen = "\xE2\x80\x9C", kClose = "\xE2\x80\x9D";
  if (text.size() >= kOpen.size() + kClose.size() && text.substr(0, kOpen.size()) == kOpen &&
      text.substr(text.size() - kClose.size()) == kClose)
    return text.substr(kOpen.size(), text.size() - kOpen.size() - kClose.size());
  return text;
}

enum class Pasted { kToken, kPublisherError, kUnreadable };

// The token in a paste: the page's JSON answer (a phone's select-all may copy text around it), or the bare token,
// quoted or not. An answer without the token that names an error is the publisher asking for a sign-in first.
Pasted ReadPastedToken(std::string_view paste, const std::string& token_field, std::string* token) {
  paste = TrimSpace(paste);
  if (const auto object = PastedObject(paste); !object.empty()) {
    json::Limits limits;
    limits.max_bytes = 64 * 1024;
    limits.max_depth = 8;
    WipedJson parsed;
    parsed.value = json::Parse(object, limits);
    if (!parsed.value || !parsed.value->is_object()) return Pasted::kUnreadable;
    const auto* value = parsed.value->Find(token_field);
    if (value && value->is_string() && PastedTokenValue(value->text())) {
      *token = value->text();
      return Pasted::kToken;
    }
    return value || !parsed.value->Find("error") ? Pasted::kUnreadable : Pasted::kPublisherError;
  }
  paste = Unquoted(paste);
  if (!PastedTokenValue(paste)) return Pasted::kUnreadable;
  *token = std::string(paste);
  return Pasted::kToken;
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// The code parameter of a redirect address (query or fragment), percent-decoded; *error when the redirect names an
// error instead. Empty when there is none or it isn't 1-2048 printable characters without spaces.
std::string RedirectCode(std::string_view location, bool* error) {
  *error = false;
  std::string code;
  const auto start = location.find_first_of("?#");
  if (start == std::string_view::npos) return code;
  auto params = location.substr(start + 1);
  while (!params.empty()) {
    const auto end = params.find_first_of("&#");
    const auto param = params.substr(0, end);
    params = end == std::string_view::npos ? std::string_view() : params.substr(end + 1);
    const auto equals = param.find('=');
    const auto name = param.substr(0, equals);
    if (name == "error") *error = true;
    if (name != "code" || equals == std::string_view::npos || !code.empty()) continue;
    const auto raw = param.substr(equals + 1);
    bool malformed = false;
    code.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] != '%') {
        code += raw[i] == '+' ? ' ' : raw[i];
      } else if (i + 2 < raw.size() && HexValue(raw[i + 1]) >= 0 && HexValue(raw[i + 2]) >= 0) {
        code += static_cast<char>(HexValue(raw[i + 1]) * 16 + HexValue(raw[i + 2]));
        i += 2;
      } else {
        malformed = true;
      }
    }
    if (malformed) code += ' ';  // not usable below
  }
  // A redirect naming an error and a code is not one Playden trusts.
  const bool usable = !*error && !code.empty() && code.size() <= 2048 &&
                      std::all_of(code.begin(), code.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; });
  if (!usable) ZeroizeSecret(code);
  return code;
}

// Wipes an answer's body and headers when it goes.
struct WipedAnswer {
  PublisherRefreshAnswer answer;
  ~WipedAnswer() {
    ZeroizeSecret(answer.body);
    for (auto& [name, value] : answer.headers) ZeroizeSecret(value);
  }
};

// Sends a request and wipes it: its headers and body hold secrets.
void Send(const PublisherRefreshTransport& transport, PublisherRefreshRequest& request, WipedAnswer* out) {
  if (transport) out->answer = transport(request);
  for (auto& [name, value] : request.headers) ZeroizeSecret(value);
  ZeroizeSecret(request.body);
}

// The account name the display lookup gives; "" when it fails or the name isn't one Playden keeps.
std::string LookUpDisplay(const PublisherSignInDisplaySpec& display, const std::string& bearer,
                          const PublisherRefreshTransport& transport) {
  PublisherRefreshRequest request;
  request.url = display.url;
  request.headers = display.headers;
  request.headers.emplace_back("Authorization", "Bearer " + bearer);
  request.timeout_ms = kPublisherExchangeDisplayTimeoutMs;
  WipedAnswer reply;
  Send(transport, request, &reply);
  if (!reply.answer.reached || reply.answer.status != 200) return {};
  json::Limits limits;
  limits.max_bytes = 256 * 1024;
  limits.max_values = 20000;
  limits.max_depth = 15;
  WipedJson parsed;
  parsed.value = json::Parse(reply.answer.body, limits);
  if (!parsed.value || !parsed.value->is_object()) return {};
  const auto* list = FindField(*parsed.value, display.list);
  if (!list || !list->is_array()) return {};
  for (const auto& item : list->array()) {
    if (!item.is_object()) continue;
    if (!display.where_field.empty()) {
      const auto* match = item.Find(display.where_field);
      if (!match || !match->is_string() || match->text() != display.where_value) continue;
    }
    const auto* name = item.Find(display.field);
    if (!name || !name->is_string()) return {};
    const auto& text = name->text();
    const bool control = std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
    return text.empty() || text.size() > kMaxDisplayBytes || control ? std::string() : text;
  }
  return {};
}

}  // namespace

const char* PublisherRefreshResultName(PublisherRefreshResult result) {
  switch (result) {
    case PublisherRefreshResult::kRefreshed: return "refreshed";
    case PublisherRefreshResult::kExpired: return "expired";
    case PublisherRefreshResult::kFailed: return "failed";
    case PublisherRefreshResult::kNotRefreshable: return "not_refreshable";
    case PublisherRefreshResult::kSignedOut: return "signed_out";
  }
  return "failed";
}

const char* PublisherSlug(Publisher publisher) {
  switch (publisher) {
    case Publisher::kRockstar: return "rockstar";
    case Publisher::kUbisoft: return "ubisoft";
    case Publisher::kEA: return "ea";
  }
  return "";
}

std::string PublisherAccountFileName(Publisher publisher) {
  return std::string("publisher-account-") + PublisherSlug(publisher) + ".v1";
}

bool AcceptPublisherCredential(const std::string& state_root, Publisher publisher, std::string_view blob,
                               const PublisherAccountSpec& spec, std::uint64_t now, std::string* display,
                               std::string* reason) {
  if (blob.empty() || blob.size() > spec.max_bytes) return Fail(reason, "The sign-in is empty or too large.");
  json::Limits limits;
  limits.max_bytes = spec.max_bytes;
  limits.max_values = 16000;  // the stored wrapper adds a level and a few values
  limits.max_depth = 15;
  WipedJson parsed;
  parsed.value = json::Parse(blob, limits);
  if (!parsed.value || !parsed.value->is_object() || !UniqueKeys(*parsed.value))
    return Fail(reason, "The sign-in isn't in the expected form.");
  const auto* stage = FirstString(*parsed.value, spec.stage_fields);
  if (!stage || !StageValueMatches(stage->text(), spec))
    return Fail(reason, "The sign-in doesn't hold a usable " + spec.name + " credential.");
  std::string name;
  if (const auto* shown = FirstString(*parsed.value, spec.display_fields)) {
    name = shown->text();
    const bool control = std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
    if (name.size() > kMaxDisplayBytes || control) return Fail(reason, "The sign-in's account name isn't valid.");
  }
  std::string text = "{\"version\":1,\"obtained_at\":" + std::to_string(now) +
                     ",\"state\":\"signed_in\",\"display\":" + JsonString(name) + ",\"blob\":";
  text.append(blob.data(), blob.size());
  text += "}";
  if (!Write(state_root, publisher, text, reason)) return false;
  if (display) *display = name;
  return true;
}


bool PublisherSignInNeedsExchange(std::string_view paste, const PublisherStageManifest& manifest) {
  if (!manifest.signin_exchange) return false;
  json::Limits limits;
  limits.max_bytes = std::max<std::size_t>(manifest.account.max_bytes, 1);
  limits.max_values = 16000;
  limits.max_depth = 15;
  WipedJson parsed;
  parsed.value = json::Parse(PastedObject(paste), limits);
  return !parsed.value || !parsed.value->is_object() ||
         !HoldsLongLivedField(*parsed.value, manifest.account.stage_extra_fields);
}

PublisherSignInExchange ExchangePublisherSignIn(std::string_view paste, const PublisherSignInExchangeSpec& exchange,
                                                const PublisherAccountSpec& account,
                                                const PublisherRefreshTransport& transport) {
  PublisherSignInExchange result;
  const auto& name = account.name;
  const auto fail = [&](std::string message, std::string log) {
    result.message = std::move(message);
    result.log = std::move(log);
    return result;
  };
  const auto status = [](const PublisherRefreshAnswer& answer) {
    return answer.reached ? std::to_string(answer.status) : std::string("none");
  };
  const auto unreachable = "Playden couldn't reach " + name + ". Check your PS5's connection, then send it again.";

  std::string token;
  struct WipeText {
    std::string& text;
    ~WipeText() { ZeroizeSecret(text); }
  } wipe_token{token};
  switch (ReadPastedToken(paste, exchange.token_field, &token)) {
    case Pasted::kToken: break;
    case Pasted::kPublisherError:
      return fail(name + " asked you to sign in first. Sign in, then open the " + name + " sign-in again.",
                  "exchange step=paste reason=publisher_error");
    case Pasted::kUnreadable:
      return fail("That isn't what " + name + " shows. Open the " + name + " sign-in again and copy the whole page.",
                  "exchange step=paste reason=unreadable");
  }

  // Step A (2-step OAuth): the token for a code, read from the redirect. Skipped for 1-step GET header exchanges.
  std::string code;
  WipeText wipe_code{code};
  if (exchange.token_header.empty()) {
    PublisherRefreshRequest request;
    request.url = exchange.auth_url;
    request.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
    for (const auto& [param, value] : exchange.auth_form) AppendFormParam(param, value, &request.body);
    AppendFormParam(exchange.token_field, token, &request.body);
    request.timeout_ms = kPublisherExchangeCodeTimeoutMs;
    WipedAnswer reply;
    Send(transport, request, &reply);
    if (!reply.answer.reached) return fail(unreachable, "exchange step=code status=none");
    bool error = false;
    if (reply.answer.status >= 300 && reply.answer.status < 400)
      for (const auto& [header, value] : reply.answer.headers)
        if (SameText(header, "location")) {
          code = RedirectCode(value, &error);
          break;
        }
    if (code.empty())
      return fail(name + " didn't take that sign-in. It may be old: open the " + name +
                      " sign-in again and copy the new page.",
                  "exchange step=code status=" + status(reply.answer) +
                      (error ? " reason=refused" : " reason=no_code"));
  }

  // Step B: the code (or header token) for the tokens.
  std::vector<std::pair<std::string, std::string>> kept;  // field -> JSON text
  struct WipeList {
    std::vector<std::pair<std::string, std::string>>& list;
    ~WipeList() {
      for (auto& [field, value] : list) ZeroizeSecret(value);
    }
  } wipe_kept{kept};
  std::string bearer;
  WipeText wipe_bearer{bearer};
  {
    PublisherRefreshRequest request;
    request.url = exchange.token_url;
    if (!exchange.token_header.empty()) {
      request.headers = exchange.token_headers;
      request.headers.emplace_back(exchange.token_header, exchange.token_prefix + token);
      ZeroizeSecret(token);
      if (!exchange.token_json_body.empty()) {
        const bool has_content_type = std::any_of(request.headers.begin(), request.headers.end(), [](const auto& h) {
          return SameText(h.first, "content-type");
        });
        if (!has_content_type) request.headers.emplace_back("Content-Type", "application/json");
        request.body = exchange.token_json_body;
      }
    } else {
      request.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
      for (const auto& [param, value] : exchange.token_form) AppendFormParam(param, value, &request.body);
      AppendFormParam("code", code, &request.body);
      ZeroizeSecret(code);
    }
    request.timeout_ms = kPublisherExchangeTokenTimeoutMs;
    WipedAnswer reply;
    Send(transport, request, &reply);
    if (!reply.answer.reached) return fail(unreachable, "exchange step=token status=none");
    const auto refused = name + " refused the sign-in. Open the " + name + " sign-in again and send it once more.";
    if (reply.answer.status == 401)
      return fail(name + " didn't accept the sign-in. Check your details and try again.",
                  "exchange step=token status=401");
    if (reply.answer.status != 200) return fail(refused, "exchange step=token status=" + status(reply.answer));
    // The answer holds more than the sign-in keeps (an id token, for one): only the kept part must fit max_bytes.
    json::Limits limits;
    limits.max_bytes = 64 * 1024;
    limits.max_values = 16000;
    limits.max_depth = 15;
    WipedJson parsed;
    parsed.value = json::Parse(reply.answer.body, limits);
    if (!parsed.value || !parsed.value->is_object() || !UniqueKeys(*parsed.value))
      return fail(refused, "exchange step=token status=200 reason=not_json");
    for (const auto& field : exchange.fields) {
      const auto* value = parsed.value->Find(field);
      if (!value) continue;
      std::string text;
      text.reserve(value->text().size() + 64);  // grows once at most, so no partial copy is freed unwiped
      Serialize(*value, text);
      kept.emplace_back(field, std::move(text));
    }
    const auto* stage = FirstString(*parsed.value, account.stage_fields);
    const auto* extra = FirstString(*parsed.value, account.stage_extra_fields);
    const auto kept_field = [&](const Value* value, const std::vector<std::string>& names) {
      return std::any_of(names.begin(), names.end(), [&](const std::string& field) {
        return parsed.value->Find(field) == value &&
               std::find(exchange.fields.begin(), exchange.fields.end(), field) != exchange.fields.end();
      });
    };
    if (!stage || !StageValueMatches(stage->text(), account) || !kept_field(stage, account.stage_fields) || !extra ||
        !LongLivedValue(extra->text()) || !kept_field(extra, account.stage_extra_fields))
      return fail(refused, "exchange step=token status=200 reason=fields");
    bearer = stage->text();
  }

  // The name is a nicety: without one the account shows no name.
  std::string display;
  if (exchange.display && !account.display_fields.empty()) display = LookUpDisplay(*exchange.display, bearer, transport);
  ZeroizeSecret(bearer);

  // Built in place, in storage sized up front: no copy of a token is left in freed memory.
  std::size_t size = 2;
  for (const auto& [field, value] : kept) size += JsonString(field).size() + value.size() + 2;
  const auto name_member = display.empty() ? std::string()
                                           : "," + JsonString(account.display_fields.front()) + ':' + JsonString(display);
  std::string blob;
  blob.reserve(size + name_member.size());
  blob += '{';
  for (const auto& [field, value] : kept) {
    if (blob.size() > 1) blob += ',';
    blob += JsonString(field);
    blob += ':';
    blob += value;
  }
  // The name is left out when the answer already has that field, or when it would make the sign-in too large.
  const bool named = !name_member.empty() && blob.size() > 1 && blob.size() + name_member.size() + 1 <= account.max_bytes &&
                     std::none_of(kept.begin(), kept.end(), [&](const auto& entry) {
                       return entry.first == account.display_fields.front();
                     });
  if (named) blob += name_member;
  blob += '}';
  if (blob.size() > account.max_bytes) {
    ZeroizeSecret(blob);
    return fail(name + " refused the sign-in. Open the " + name + " sign-in again and send it once more.",
                "exchange step=token status=200 reason=too_large");
  }
  result.ok = true;
  result.blob = std::move(blob);
  result.log = std::string("exchange ok display=") + (named ? "1" : "0");
  return result;
}

PublisherAccount LoadPublisherAccount(const std::string& state_root, Publisher publisher) {
  PublisherAccount account;
  WipedJson document;
  if (!Read(state_root, publisher, &document)) return account;
  account.state = document.value->Find("state")->text() == "signed_in" ? PublisherAccountState::kSignedIn
                                                                        : PublisherAccountState::kExpired;
  account.display = document.value->Find("display")->text();
  account.obtained_at = *document.value->Find("obtained_at")->AsUint64();
  const auto* renewed = document.value->Find("refreshed_at");
  account.refreshed = renewed && renewed->AsUint64();
  account.renewed_at = account.refreshed ? *renewed->AsUint64() : account.obtained_at;
  return account;
}

PublisherRefreshOutcome RefreshPublisherAccount(const std::string& state_root, Publisher publisher,
                                                const PublisherAccountSpec& account, const PublisherRefreshSpec& refresh,
                                                const PublisherRefreshTransport& transport, std::uint64_t now) {
  PublisherRefreshOutcome outcome;
  const auto finish = [&](PublisherRefreshResult result, std::string reason) {
    outcome.result = result;
    outcome.reason = std::move(reason);
    return outcome;
  };
  // The account as it was when the request left: written over only if it is still the same.
  PublisherAccount before;
  PublisherRefreshRequest request;
  {
    WipedJson document;
    if (!Read(state_root, publisher, &document) || document.value->Find("state")->text() != "signed_in")
      return finish(PublisherRefreshResult::kSignedOut, "no signed-in account");
    const auto& blob = *document.value->Find("blob");
    std::string cookie;
    for (const auto& [name, field] : refresh.cookies) {
      const auto* value = FindField(blob, field);
      if (!value || !value->is_string() || !CookieValue(value->text())) {
        ZeroizeSecret(cookie);
        return finish(PublisherRefreshResult::kNotRefreshable, "the sign-in has no " + name + " to renew it with");
      }
      cookie += (cookie.empty() ? "" : "; ") + name + "=" + value->text();
    }
    std::string form;
    for (const auto& [name, value] : refresh.form) {
      if (!form.empty()) form += '&';
      AppendUrlEncoded(name, &form);
      form += '=';
      AppendUrlEncoded(value, &form);
    }
    for (const auto& [name, field] : refresh.form_fields) {
      const auto* value = FindField(blob, field);
      if (!value || !value->is_string() || !FormFieldValue(value->text())) {
        ZeroizeSecret(cookie);
        ZeroizeSecret(form);
        return finish(PublisherRefreshResult::kNotRefreshable, "the sign-in has no " + name + " to renew it with");
      }
      if (!form.empty()) form += '&';
      AppendUrlEncoded(name, &form);
      form += '=';
      AppendUrlEncoded(value->text(), &form);
    }
    request.url = refresh.url;
    request.headers = refresh.headers;
    for (const auto& hf : refresh.header_fields) {
      const auto* value = FindField(blob, hf.field);
      if (!value || !value->is_string() || !LongLivedValue(value->text())) {
        for (auto& [k, v] : request.headers) ZeroizeSecret(v);
        ZeroizeSecret(cookie);
        ZeroizeSecret(form);
        return finish(PublisherRefreshResult::kNotRefreshable, "the sign-in has no " + hf.field + " to renew it with");
      }
      request.headers.emplace_back(hf.header, hf.prefix + value->text());
    }
    if (!cookie.empty()) request.headers.emplace_back("Cookie", std::move(cookie));
    ZeroizeSecret(cookie);
    if (!form.empty()) {
      const bool has_content_type = std::any_of(request.headers.begin(), request.headers.end(), [](const auto& h) {
        return SameText(h.first, "content-type");
      });
      if (!has_content_type) request.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
      request.body = std::move(form);
    } else if (!refresh.json_body.empty()) {
      const bool has_content_type = std::any_of(request.headers.begin(), request.headers.end(), [](const auto& h) {
        return SameText(h.first, "content-type");
      });
      if (!has_content_type) request.headers.emplace_back("Content-Type", "application/json");
      request.body = refresh.json_body;
    }
    ZeroizeSecret(form);
  }
  before = LoadPublisherAccount(state_root, publisher);
  auto answer = transport ? transport(request) : PublisherRefreshAnswer{};
  for (auto& [name, value] : request.headers) ZeroizeSecret(value);
  ZeroizeSecret(request.body);
  struct WipeAnswer {
    PublisherRefreshAnswer& answer;
    ~WipeAnswer() {
      ZeroizeSecret(answer.body);
      for (auto& [name, value] : answer.headers) ZeroizeSecret(value);
    }
  } wipe_answer{answer};
  outcome.status = answer.status;
  if (!answer.reached) return finish(PublisherRefreshResult::kFailed, "no answer");
  const auto unchanged = [&] {
    const auto now_account = LoadPublisherAccount(state_root, publisher);
    return now_account.state == PublisherAccountState::kSignedIn && now_account.obtained_at == before.obtained_at &&
           now_account.renewed_at == before.renewed_at;
  };
  if (std::find(refresh.expired_statuses.begin(), refresh.expired_statuses.end(), answer.status) !=
      refresh.expired_statuses.end()) {
    if (!unchanged()) return finish(PublisherRefreshResult::kFailed, "the account changed during the refresh");
    std::string reason;
    if (!MarkPublisherAccountExpired(state_root, publisher, &reason)) return finish(PublisherRefreshResult::kFailed, reason);
    return finish(PublisherRefreshResult::kExpired, "the server no longer accepts the sign-in");
  }
  if (answer.status != 200) return finish(PublisherRefreshResult::kFailed, "unexpected answer");

  json::Limits limits;
  limits.max_bytes = account.max_bytes;
  limits.max_values = 16000;
  limits.max_depth = 15;
  WipedJson parsed;
  parsed.value = json::Parse(answer.body, limits);
  if (!parsed.value || !parsed.value->is_object() || !UniqueKeys(*parsed.value))
    return finish(PublisherRefreshResult::kFailed, "the answer isn't a JSON object");
  if (!refresh.ok_field.empty()) {
    const auto* ok = parsed.value->Find(refresh.ok_field);
    if (!ok || !ok->is_bool() || !ok->boolean()) return finish(PublisherRefreshResult::kFailed, "the answer says it failed");
  }

  // The renewed values, as JSON text: answer fields at the top, cookies where the recipe keeps them.
  std::vector<std::pair<std::string, std::string>> top, nested;
  struct WipeList {
    std::vector<std::pair<std::string, std::string>>& list;
    ~WipeList() {
      for (auto& [name, value] : list) ZeroizeSecret(value);
    }
  } wipe_top{top}, wipe_nested{nested};
  for (const auto& field : refresh.fields) {
    const auto* value = parsed.value->Find(field);
    if (!value) continue;
    std::string text;
    Serialize(*value, text);
    top.emplace_back(field, std::move(text));
  }
  for (const auto& [name, field] : refresh.cookies) {
    std::string value;
    for (const auto& [header, line] : answer.headers) {
      if (!SameText(header, "set-cookie")) continue;
      const auto equals = line.find('=');
      if (equals == std::string::npos || Trim(std::string_view(line).substr(0, equals)) != name) continue;
      const auto end = line.find(';', equals + 1);
      ZeroizeSecret(value);
      value = std::string(Trim(std::string_view(line).substr(equals + 1, end == std::string::npos ? std::string::npos
                                                                                                   : end - equals - 1)));
    }
    if (!CookieValue(value)) {
      ZeroizeSecret(value);
      return finish(PublisherRefreshResult::kFailed, "the answer didn't renew " + name);
    }
    auto text = JsonString(value);
    ZeroizeSecret(value);
    if (field.find('.') == std::string::npos) top.emplace_back(field, std::move(text));
    else nested.emplace_back(field, std::move(text));
  }

  // The renewed sign-in must still be one Playden accepts.
  std::string blob;
  {
    WipedJson document;
    if (!Read(state_root, publisher, &document) || document.value->Find("state")->text() != "signed_in")
      return finish(PublisherRefreshResult::kFailed, "the account changed during the refresh");
    blob = Rewrite(*document.value->Find("blob"), top, nested);
  }
  struct WipeText {
    std::string& text;
    ~WipeText() { ZeroizeSecret(text); }
  } wipe_blob{blob};
  if (blob.size() > account.max_bytes) return finish(PublisherRefreshResult::kFailed, "the renewed sign-in is too large");
  {
    WipedJson renewed;
    renewed.value = json::Parse(blob, limits);
    const auto* stage = renewed.value && renewed.value->is_object() ? FirstString(*renewed.value, account.stage_fields)
                                                                   : nullptr;
    if (!stage || !StageValueMatches(stage->text(), account))
      return finish(PublisherRefreshResult::kFailed, "the answer has no usable " + account.name + " credential");
  }
  if (!unchanged()) return finish(PublisherRefreshResult::kFailed, "the account changed during the refresh");
  std::string text = "{\"version\":1,\"obtained_at\":" + std::to_string(before.obtained_at) +
                     ",\"refreshed_at\":" + std::to_string(now) + ",\"state\":\"signed_in\",\"display\":" +
                     JsonString(before.display) + ",\"blob\":" + blob + "}";
  std::string reason;
  if (!Write(state_root, publisher, text, &reason)) return finish(PublisherRefreshResult::kFailed, reason);
  return finish(PublisherRefreshResult::kRefreshed, {});
}

bool PublisherStageValue(const std::string& state_root, Publisher publisher, const PublisherAccountSpec& spec,
                         std::string* value, std::string* reason) {
  WipedJson document;
  if (!Read(state_root, publisher, &document) || document.value->Find("state")->text() != "signed_in")
    return Fail(reason, "Sign in to " + spec.name + " first.");
  const auto* stage = FirstString(*document.value->Find("blob"), spec.stage_fields);
  if (!stage || !StageValueMatches(stage->text(), spec))
    return Fail(reason, "The " + spec.name + " sign-in can't be used. Sign in again.");
  *value = stage->text();
  // The second line, in the same file so it is written, renewed and removed with the credential. One that isn't a
  // token is left out: the publisher then refuses the sign-in, which the status says.
  for (const auto& name : spec.stage_extra_fields) {
    const auto* extra = document.value->Find("blob")->Find(name);
    if (!extra || !extra->is_string() || extra->text().empty()) continue;
    const auto& text = extra->text();
    if (text.size() <= 1024 &&
        std::all_of(text.begin(), text.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; }))
      *value += "\n" + text;
    break;
  }
  return true;
}

bool MarkPublisherAccountExpired(const std::string& state_root, Publisher publisher, std::string* reason) {
  const auto account = LoadPublisherAccount(state_root, publisher);
  if (account.state != PublisherAccountState::kSignedIn) return true;
  std::string text = "{\"version\":1,\"state\":\"expired\",\"display\":" + JsonString(account.display) +
                     ",\"obtained_at\":" + std::to_string(account.obtained_at) + "}";
  return Write(state_root, publisher, text, reason);
}

std::string PublisherUntestedFileName(Publisher publisher) {
  return std::string("publisher-untested-") + PublisherSlug(publisher) + ".v1";
}

namespace {
constexpr std::size_t kMaxUntestedBytes = 16 * 1024;

std::set<std::uint32_t> UntestedSeen(const std::string& state_root, Publisher publisher) {
  std::set<std::uint32_t> seen;
  const Storage storage(state_root);
  const auto bytes = storage.Read(PublisherUntestedFileName(publisher), kMaxUntestedBytes);
  if (!bytes.ok()) return seen;
  const std::string text(bytes.value().begin(), bytes.value().end());
  for (std::size_t begin = 0; begin < text.size();) {
    auto end = text.find('\n', begin);
    if (end == std::string::npos) end = text.size();
    const auto line = text.substr(begin, end - begin);
    begin = end + 1;
    const bool digits = !line.empty() && line.size() <= 10 && line[0] != '0' &&
                        std::all_of(line.begin(), line.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!digits) return {};  // damaged: the notice shows again
    const auto value = std::stoull(line);
    if (value > 0xffffffffull) return {};
    seen.insert(static_cast<std::uint32_t>(value));
  }
  return seen;
}
}  // namespace

bool PublisherUntestedNoticeSeen(const std::string& state_root, Publisher publisher, std::uint32_t app) {
  return UntestedSeen(state_root, publisher).count(app) != 0;
}

bool NotePublisherUntestedNoticeSeen(const std::string& state_root, Publisher publisher, std::uint32_t app,
                                     std::string* reason) {
  auto seen = UntestedSeen(state_root, publisher);
  if (!seen.insert(app).second) return true;
  // Not a secret: open like Playden's other data (#868).
  std::string text;
  for (const auto id : seen) text += std::to_string(id) + "\n";
  const Storage storage(state_root);
  const Bytes bytes(text.begin(), text.end());
  const auto root = storage.EnsureRootDirectory();
  const auto written = root.ok() ? storage.WriteAtomicOpen(PublisherUntestedFileName(publisher), bytes) : root;
  return written.ok() || Fail(reason, "Playden couldn't remember the notice: " + written.message());
}

bool SignOutPublisherAccount(const std::string& state_root, Publisher publisher, std::string* reason) {
  const Storage storage(state_root);
  const auto name = PublisherAccountFileName(publisher);
  const auto removed = storage.Remove(name);
  const auto leftover = storage.Remove(name + ".tmp");  // a write that failed half-way
  if (!removed.ok()) return Fail(reason, "Playden couldn't remove the account: " + removed.message());
  return leftover.ok() || Fail(reason, "Playden couldn't remove the account: " + leftover.message());
}

namespace {

// <title_folder>/<file>, every folder from the title folder down checked with lstat so a link or file is
// never followed (path-based calls only: the PS5 title can't use openat). *path is "" when a folder on the
// way is missing.
bool StatusPath(const std::string& title_folder, const std::string& file, std::string* path, std::string* reason) {
  path->clear();
  std::vector<std::string> parts;
  for (std::size_t begin = 0;;) {
    const auto end = file.find('/', begin);
    parts.push_back(file.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
    if (parts.back().empty() || parts.back() == "." || parts.back() == "..")
      return Fail(reason, "the status file path is not safe");
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  struct stat info {};
  const auto reasoned = [&](const std::string& text, int error) {
    return Fail(reason, text + " (" + std::strerror(error) + ")");
  };
  if (::lstat(title_folder.c_str(), &info) != 0)
    return errno == ENOENT || reasoned("cannot open the title folder", errno);
  if (!S_ISDIR(info.st_mode)) return Fail(reason, "cannot open the title folder (not a plain folder)");
  std::string at = title_folder;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    at += (!at.empty() && at.back() == '/' ? "" : "/") + parts[i];
    if (i + 1 == parts.size()) break;
    if (::lstat(at.c_str(), &info) != 0)
      return errno == ENOENT || reasoned("the status file's folder is not a plain folder", errno);
    if (!S_ISDIR(info.st_mode)) return Fail(reason, "the status file's folder is not a plain folder");
  }
  *path = at;
  return true;
}

// The whole file, up to kMaxStatusBytes; *found is false (and the call succeeds) when it doesn't exist.
bool ReadStatusFile(const std::string& path, std::string* text, bool* found, std::string* reason,
                    std::uint64_t* written_at = nullptr) {
  *found = false;
  text->clear();
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT || Fail(reason, std::string("cannot open the status file (") + std::strerror(errno) + ")");
  struct stat info {};
  bool ok = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
            static_cast<std::uint64_t>(info.st_size) <= kMaxStatusBytes;
  if (ok) {
    text->resize(static_cast<std::size_t>(info.st_size));
    std::size_t at = 0;
    while (at < text->size()) {
      const auto count = ::read(fd, text->data() + at, text->size() - at);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      at += static_cast<std::size_t>(count);
    }
    ok = at == text->size();
  }
  ::close(fd);
  if (!ok) return Fail(reason, "cannot read the status file");
  if (written_at) *written_at = info.st_mtime > 0 ? static_cast<std::uint64_t>(info.st_mtime) : 0;
  *found = true;
  return true;
}

bool RemoveStatusFile(const std::string& path, std::string* reason) {
  if (path.empty() || ::unlink(path.c_str()) == 0 || errno == ENOENT) return true;
  return Fail(reason, std::string("cannot remove the status file (") + std::strerror(errno) + ")");
}

}  // namespace

bool ReadPublisherSessionStatus(const std::string& title_folder, const PublisherStatusSpec& status,
                                PublisherSessionStatus* session, std::string* reason) {
  *session = {};
  std::string path, text;
  bool found = false;
  if (!StatusPath(title_folder, status.file, &path, reason)) return false;
  if (path.empty() || !ReadStatusFile(path, &text, &found, reason, &session->written_at)) return path.empty();
  if (!found) return true;
  const auto first = text.find_first_not_of(" \t\r\n");
  const auto last = text.find_last_not_of(" \t\r\n");
  const auto trimmed = first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
  if (trimmed == status.expired) session->verdict = PublisherSessionVerdict::kExpired;
  else if (!status.missing.empty() && trimmed == status.missing) session->verdict = PublisherSessionVerdict::kMissing;
  else if (!status.refused.empty() && trimmed == status.refused) session->verdict = PublisherSessionVerdict::kRefused;
  // The detail is only ever logged: an unreadable one is left out, never a failure.
  std::string detail_path, detail, ignored;
  bool detail_found = false;
  if (!status.detail.empty() && StatusPath(title_folder, status.detail, &detail_path, &ignored) &&
      !detail_path.empty() && ReadStatusFile(detail_path, &detail, &detail_found, &ignored) && detail_found) {
    const auto line = detail.substr(0, detail.find_first_of("\r\n"));
    for (const unsigned char c : line) {
      if (session->detail.size() >= 160) break;
      if (std::isalnum(c) || c == ' ' || std::string_view("=._:-").find(static_cast<char>(c)) != std::string_view::npos)
        session->detail += static_cast<char>(c);
    }
    const auto end = session->detail.find_last_not_of(' ');
    session->detail.erase(end == std::string::npos ? 0 : end + 1);
    // The log redaction takes a code= of 16 characters or more for a sign-in code (#1252: Rockstar's
    // code=AuthenticationFailed came out as code=<redacted>): the publisher's error code is logged as error=.
    for (std::size_t at = 0; (at = session->detail.find("code=", at)) != std::string::npos;) {
      if (at == 0 || session->detail[at - 1] == ' ') session->detail.replace(at, 4, "error");
      at += 5;
    }
  }
  return true;
}

bool PublisherTitleNotActivated(const PublisherSessionStatus& session) {
  if (session.verdict != PublisherSessionVerdict::kRefused) return false;
  // The detail is space-separated key=value words (ReadPublisherSessionStatus renames code= to error=).
  bool call = false, code = false;
  std::size_t at = 0;
  while (at < session.detail.size()) {
    const auto end = std::min(session.detail.find(' ', at), session.detail.size());
    const auto word = std::string_view(session.detail).substr(at, end - at);
    call = call || word == "call=GetTitleLaunchData";
    code = code || word == "error=NotAllowed.TitleAccessToken";
    at = end + 1;
  }
  return call && code;
}

bool RemovePublisherSessionStatus(const std::string& title_folder, const PublisherStatusSpec& status,
                                  std::string* reason) {
  std::string path;
  if (!StatusPath(title_folder, status.file, &path, reason) || !RemoveStatusFile(path, reason)) return false;
  // A detail file that stays is replaced at the next start, and only ever logged.
  std::string ignored;
  if (!status.detail.empty() && StatusPath(title_folder, status.detail, &path, &ignored)) RemoveStatusFile(path, &ignored);
  return true;
}

bool ApplyPublisherSessionStatus(const std::string& state_root, Publisher publisher, const std::string& title_folder,
                                 const PublisherStatusSpec& status, bool* expired, std::string* reason,
                                 bool* missing) {
  *expired = false;
  if (missing) *missing = false;
  PublisherSessionStatus session;
  if (!ReadPublisherSessionStatus(title_folder, status, &session, reason)) return false;
  if (session.verdict == PublisherSessionVerdict::kExpired) {
    if (!MarkPublisherAccountExpired(state_root, publisher, reason)) return false;  // the file stays for the next import
    *expired = true;
  }
  if (!RemovePublisherSessionStatus(title_folder, status, reason)) return false;
  // Said once: a status file that stays would say it again at every read.
  if (missing && session.verdict == PublisherSessionVerdict::kMissing) *missing = true;
  return true;
}

}  // namespace playden::runtime
