// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// HTTP helpers and error parsing for the Epic Games Store client.
// Built on steam::HttpClient so neither URLs, headers nor response bodies ever enter logs.

#include "epic/client_config.h"
#include "steam/backend/http_client.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playden::epic {

using Transport = std::function<steam::HttpResponse(const steam::HttpRequest&, const std::atomic<bool>&)>;

Transport ClientTransport(std::string ca_bundle);

void AppendUrlEncoded(std::string& out, std::string_view text);
std::string EncodeForm(const std::vector<std::pair<std::string_view, std::string_view>>& fields);

// Builds "Basic <base64(id:secret)>" or "bearer <token>". Caller wipes the returned string after use.
std::string BasicAuthorization(const ClientCredentials& client);
std::string BearerAuthorization(std::string_view access_token);

struct EpicErrorInfo {
  std::string error_code;
  std::string continuation_url;  // Verified https:// URL on epicgames.com when corrective action is needed
  std::int64_t numeric_code = 0;

  bool is_corrective_action() const {
    constexpr std::string_view kSuffix = ".corrective_action_required";
    return error_code.size() >= kSuffix.size() &&
           error_code.substr(error_code.size() - kSuffix.size()) == kSuffix;
  }
};

EpicErrorInfo ParseEpicError(const std::vector<std::uint8_t>& body);

// Safe https:// URL on epicgames.com or *.epicgames.com (used for verification_uri and corrective continuationUrl).
bool IsAllowedEpicWebUrl(std::string_view url);

}  // namespace playden::epic
