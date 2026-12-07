// publisher_refresh_fetch.hpp - HTTPS transport for a publisher pack's sign-in refresh and sign-in exchange.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "runtime/publisher_account.h"
#include "steam/backend/http_client.h"
#include "steam/secret.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace playden::homebrew {

// The client is made on first use on the runtime worker, its only caller. The request and answer hold the
// sign-in's secrets: HttpClient never logs them, and the copies made here are wiped.
inline runtime::PublisherRefreshTransport PublisherRefreshFetch(std::string ca_bundle) {
    auto client = std::make_shared<std::unique_ptr<steam::HttpClient>>();
    return [client, ca_bundle = std::move(ca_bundle)](const runtime::PublisherRefreshRequest& refresh) {
        if (!*client) *client = std::make_unique<steam::HttpClient>(ca_bundle);
        steam::HttpRequest request;
        request.url = refresh.url;
        request.headers = refresh.headers;
        if (!refresh.body.empty()) {
            request.method = steam::HttpMethod::kPost;
            request.body.assign(refresh.body.begin(), refresh.body.end());
        }
        // A sign-in exchange sets its own, shorter budget per call (runtime/publisher_account.h).
        request.timeout_ms = refresh.timeout_ms ? refresh.timeout_ms : 15'000;
        request.connect_timeout_ms = std::min<std::uint32_t>(8'000, request.timeout_ms);
        request.max_response_bytes = 256 * 1024;
        const std::atomic<bool> cancel{false};
        auto response = (*client)->Perform(request, cancel);
        // No redirect is followed (HttpClient): a sign-in exchange reads the code from the Location header.
        for (auto& [name, value] : request.headers) steam::ZeroizeSecret(value);
        std::fill(request.body.begin(), request.body.end(), std::uint8_t{0});
        runtime::PublisherRefreshAnswer answer;
        answer.reached = response.ok();
        answer.status = response.status_code;
        answer.headers = std::move(response.headers);
        answer.body.assign(response.body.begin(), response.body.end());
        std::fill(response.body.begin(), response.body.end(), std::uint8_t{0});
        return answer;
    };
}

}  // namespace playden::homebrew
