// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/http.h"

#include "epic/hash.h"
#include "platform/secret.h"
#include "steam/backend/json.h"

#include <memory>

namespace playden::epic {
namespace {

namespace json = steam::json;

bool Unreserved(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
         c == '_' || c == '~';
}

bool CaseInsensitiveEndsWith(std::string_view text, std::string_view suffix) {
  if (text.size() < suffix.size()) return false;
  const std::size_t offset = text.size() - suffix.size();
  for (std::size_t i = 0; i < suffix.size(); ++i) {
    char a = text[offset + i];
    char b = suffix[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

}  // namespace

Transport ClientTransport(std::string ca_bundle) {
  auto client = std::make_shared<steam::HttpClient>(std::move(ca_bundle));
  return [client](const steam::HttpRequest& request, const std::atomic<bool>& cancel) {
    return client->Perform(request, cancel);
  };
}

void AppendUrlEncoded(std::string& out, std::string_view text) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  for (const char c : text) {
    if (Unreserved(c)) {
      out.push_back(c);
    } else {
      const auto u = static_cast<unsigned char>(c);
      out.push_back('%');
      out.push_back(kDigits[u >> 4]);
      out.push_back(kDigits[u & 0x0f]);
    }
  }
}

std::string EncodeForm(const std::vector<std::pair<std::string_view, std::string_view>>& fields) {
  std::size_t reserve_bytes = 0;
  for (const auto& [key, value] : fields) reserve_bytes += key.size() + value.size() * 3 + 2;
  std::string out;
  out.reserve(reserve_bytes);
  for (std::size_t i = 0; i < fields.size(); ++i) {
    if (i != 0) out.push_back('&');
    AppendUrlEncoded(out, fields[i].first);
    out.push_back('=');
    AppendUrlEncoded(out, fields[i].second);
  }
  return out;
}

std::string BasicAuthorization(const ClientCredentials& client) {
  std::string raw;
  raw.reserve(client.id.size() + 1 + client.secret.size());
  raw += client.id;
  raw.push_back(':');
  raw += client.secret;
  std::string encoded = Base64Encode(raw.data(), raw.size());
  platform::ZeroizeSecret(raw);
  if (encoded.empty()) return {};
  std::string header;
  header.reserve(6 + encoded.size());
  header += "Basic ";
  header += encoded;
  platform::ZeroizeSecret(encoded);
  return header;
}

std::string BearerAuthorization(std::string_view access_token) {
  std::string header;
  header.reserve(7 + access_token.size());
  header += "bearer ";
  header.append(access_token.data(), access_token.size());
  return header;
}

bool IsAllowedEpicWebUrl(std::string_view url) {
  constexpr std::string_view kScheme = "https://";
  if (url.size() <= kScheme.size() || url.size() > 1024 || url.substr(0, kScheme.size()) != kScheme) return false;
  for (const char c : url) {
    if (c <= ' ' || c > '~') return false;
  }
  const auto rest = url.substr(kScheme.size());
  const auto slash = rest.find_first_of("/?#");
  const auto host = rest.substr(0, slash);
  if (host.empty() || host.find('@') != std::string_view::npos || host.find(':') != std::string_view::npos)
    return false;
  return CaseInsensitiveEndsWith(host, ".epicgames.com") ||
         (host.size() == 13 && CaseInsensitiveEndsWith(host, "epicgames.com"));
}

EpicErrorInfo ParseEpicError(const std::vector<std::uint8_t>& body) {
  EpicErrorInfo info;
  if (body.empty() || body.size() > 64 * 1024) return info;
  json::Limits limits;
  limits.max_bytes = 64 * 1024;
  limits.max_values = 128;
  limits.max_string_bytes = 4096;
  const std::string_view text(reinterpret_cast<const char*>(body.data()), body.size());
  const auto parsed = json::Parse(text, limits);
  if (!parsed || !parsed->is_object()) return info;
  if (const auto* code = parsed->Find("errorCode"); code && code->is_string()) info.error_code = code->text();
  if (const auto* num = parsed->Find("numericErrorCode"); num && num->is_number()) {
    if (const auto u = num->AsUint64()) info.numeric_code = static_cast<std::int64_t>(*u);
  }
  if (const auto* url = parsed->Find("continuationUrl");
      url && url->is_string() && IsAllowedEpicWebUrl(url->text())) {
    info.continuation_url = url->text();
  }
  return info;
}

}  // namespace playden::epic
