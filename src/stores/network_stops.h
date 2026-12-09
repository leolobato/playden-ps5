// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A store download that can't reach its store waits and tries again by itself (the install service's growing wait).
// These pieces stop it trying forever (#1476 for Epic, #1491 for GOG): each run notes what its requests last failed
// with (NetworkTrace, through TracedTransport), and NetworkStops counts the runs of a game that ended waiting for the
// network with nothing downloaded. The kStopsBeforeFailing-th in a row turns the wait into a failure that says what was
// out of reach: the console's DNS (the resolver failed) or the store. Retry download then tries again and keeps what
// was downloaded; the count starts again after it, after a run that downloaded something, after any other end and
// when a new job for the game joins the queue (Reset, from InstallRunner::Queued).

#include "installs/install_service.h"
#include "steam/backend/http_client.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace playden::stores {

// How a store's requests are noted.
struct TraceOptions {
  bool with_address = true;       // keep the server's numeric address in the name (GOG's lines never carry one)
  bool any_error_status = false;  // note every 4xx answer too, not only 429 (GOG stops for a chunk's 403 or 404)
  std::function<bool(const steam::HttpRequest&)> is_chunk;  // successful requests that count as progress; optional
};

// What one run's requests last failed with, for its log line and the player's message.
struct NetworkTrace {
  std::mutex mutex;
  std::string last_failure;  // steam::HttpFailureName, or "status=<code>" for an error answer
  bool lookup_failed = false;  // the last failure was the console's resolver (no answer has come since)
  std::atomic<std::uint64_t> progressed{0};  // chunks (or ranges) downloaded: the run got somewhere

  // Notes `response` when it failed (not canceled) or the server answered an error status (429 or 5xx, or any 4xx
  // with `any_error_status`). Any answer clears an earlier lookup failure: the name was found after all.
  void Note(const steam::HttpResponse& response, bool with_address, bool any_error_status) {
    const bool failed = !response.ok() && response.error != steam::HttpError::kCanceled;
    const long status = response.status_code;
    const bool error_status = response.ok() && (status == 429 || status >= 500 || (any_error_status && status >= 400));
    if (!failed && !error_status) {
      if (response.ok()) {
        std::lock_guard<std::mutex> lock(mutex);
        lookup_failed = false;
      }
      return;
    }
    std::string name;
    if (failed) {
      if (with_address) {
        name = steam::HttpFailureName(response);
      } else {
        steam::HttpResponse bare;
        bare.error = response.error;
        bare.transport_code = response.transport_code;
        bare.lookup_failed = response.lookup_failed;
        name = steam::HttpFailureName(bare);
      }
    } else {
      name = "status=" + std::to_string(response.status_code);
    }
    std::lock_guard<std::mutex> lock(mutex);
    last_failure = std::move(name);
    lookup_failed = failed && response.lookup_failed;
  }
  // A token refresh that got no answer (it goes through the session's own transport, which says only whether the
  // console's resolver failed).
  void NoteRefresh(bool lookup) {
    std::lock_guard<std::mutex> lock(mutex);
    last_failure = lookup ? "token_refresh at=lookup" : "token_refresh";
    lookup_failed = lookup;
  }
  // " last=<...>" for a log line, or empty before any failure.
  std::string LastFailure() {
    std::lock_guard<std::mutex> lock(mutex);
    return last_failure.empty() ? std::string() : " last=" + last_failure;
  }
  bool LookupFailed() {
    std::lock_guard<std::mutex> lock(mutex);
    return lookup_failed;
  }
};

using HttpTransport = std::function<steam::HttpResponse(const steam::HttpRequest&, const std::atomic<bool>&)>;

// `inner` with each answer noted in `trace` as `options` say.
inline HttpTransport TracedTransport(HttpTransport inner, std::shared_ptr<NetworkTrace> trace, TraceOptions options) {
  if (!inner) return inner;
  return [inner = std::move(inner), trace = std::move(trace), options = std::move(options)](
             const steam::HttpRequest& request, const std::atomic<bool>& cancel) {
    auto response = inner(request, cancel);
    if (options.is_chunk && response.ok() && response.status_code == 200 && options.is_chunk(request))
      trace->progressed.fetch_add(1);
    trace->Note(response, options.with_address, options.any_error_status);
    return response;
  };
}

// Per game: the runs in a row that ended waiting for the network with nothing downloaded.
class NetworkStops {
 public:
  static constexpr int kStopsBeforeFailing = 8;

  // What Count says to the player and the log.
  struct Wording {
    const char* waiting;     // the runner's network wait (Result::waiting)
    const char* cant_find;   // the failure when the console's resolver failed
    const char* cant_reach;  // otherwise
  };

  // A new job for the game: nothing an earlier one met carries over.
  void Reset(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    stops_.erase(key);
  }

  // After a run of the game `key` ends with `result`: counts a network wait (retry_later with `wording.waiting`)
  // unless the run downloaded something, and turns the kStopsBeforeFailing-th in a row into a failure (logged as
  // "<game> step=download result=unreachable stops=N lookup=0|1"); any other end starts the count again.
  void Count(const std::string& key, const std::string& game, NetworkTrace& trace, const Wording& wording,
             const std::function<void(const std::string&)>& log, installs::InstallRunner::Result* result) {
    const bool network_wait = result->retry_later && result->waiting == wording.waiting;
    int stops = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!network_wait) {
        stops_.erase(key);
        return;
      }
      // A run that downloaded something starts a new count: the network came back in between.
      stops = trace.progressed.load() > 0 ? 1 : stops_[key] + 1;
      if (stops >= kStopsBeforeFailing) stops_.erase(key);
      else stops_[key] = stops;
    }
    if (stops < kStopsBeforeFailing) return;
    const bool lookup = trace.LookupFailed();
    // Tried for minutes with nothing downloaded: said once, and Retry download tries again (the download is kept).
    if (log)
      log(game + " step=download result=unreachable stops=" + std::to_string(stops) + " lookup=" + (lookup ? "1" : "0"));
    result->retry_later = false;
    result->waiting.clear();
    result->failure = lookup ? wording.cant_find : wording.cant_reach;
  }

 private:
  std::mutex mutex_;
  std::map<std::string, int> stops_;
};

}  // namespace playden::stores
