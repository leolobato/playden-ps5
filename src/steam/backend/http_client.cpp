#include "steam/backend/http_client.h"

#include <strings.h>

#include "steam/backend/native_network.h"
#include "steam/backend/native_resolution_cache.h"

#include <curl/curl.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <string_view>

namespace playden::steam {
namespace {

using Clock = std::chrono::steady_clock;

struct CurlGlobal {
  CurlGlobal() : ready(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK) {}
  ~CurlGlobal() {
    if (ready) curl_global_cleanup();
  }
  bool ready;
};

CurlGlobal& GlobalCurl() {
  static CurlGlobal global;
  return global;
}

struct TransferBuffer {
  HttpResponse response;
  std::uint64_t body_limit = 0;
  std::size_t header_bytes = 0;
  std::size_t header_count = 0;
  bool body_overflow = false;
  bool header_overflow = false;
  bool malformed_header = false;

  // Streaming (HttpRequest::body_sink) only.
  const std::function<bool(const std::uint8_t*, std::size_t)>* sink = nullptr;
  long sink_status = 0;  // HttpRequest::sink_status
  const std::string* sink_range = nullptr;  // HttpRequest::sink_range, when set
  int range_checked = 0;  // 0: not yet, 1: Content-Range names sink_range, -1: it doesn't
  const std::atomic<bool>* cancel = nullptr;
  CURL* easy = nullptr;
  std::uint64_t streamed = 0;
  Clock::time_point last_activity;
  bool sink_failed = false;
  bool canceled = false;
  // HttpRequest::body_source, and what it still has to give.
  const std::function<std::size_t(std::uint8_t*, std::size_t)>* source = nullptr;
  std::uint64_t source_left = 0;
  bool error_body_cut = false;  // a non-2xx body reached kMaxHttpStreamErrorBodyBytes: stopped, status kept
};

bool MultiplyWithin(std::size_t left, std::size_t right, std::size_t limit,
                    std::size_t& product) {
  if (right != 0 && left > limit / right) return false;
  product = left * right;
  return true;
}

bool AsciiEqualFold(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

// Whether a Content-Range value is "bytes <span>/<total or *>" (the unit in any case).
bool ContentRangeIs(std::string_view value, std::string_view span) {
  if (value.size() < 6 || !AsciiEqualFold(value.substr(0, 6), "bytes ")) return false;
  value.remove_prefix(6);
  if (value.size() <= span.size() || value.compare(0, span.size(), span) != 0 || value[span.size()] != '/')
    return false;
  const auto total = value.substr(span.size() + 1);
  return total == "*" || (!total.empty() && total.find_first_not_of("0123456789") == std::string_view::npos);
}

// Whether the response may feed the sink as far as its range goes: one Content-Range, naming sink_range.
bool RangeMatches(TransferBuffer& transfer) {
  if (!transfer.sink_range) return true;
  if (transfer.range_checked == 0) {
    int named = 0;
    bool matches = false;
    for (const auto& [name, value] : transfer.response.headers)
      if (AsciiEqualFold(name, "Content-Range")) {
        ++named;
        matches = ContentRangeIs(value, *transfer.sink_range);
      }
    transfer.range_checked = named == 1 && matches ? 1 : -1;
    transfer.response.range_mismatch = transfer.range_checked < 0;
  }
  return transfer.range_checked > 0;
}

// A 2xx body (only the request's sink_status, when it names one, and only for its sink_range) goes to the sink, checked against the limit before
// each block; any other status is buffered so the
// caller can read the error: its first kMaxHttpStreamErrorBodyBytes, apart from max_response_bytes (which sizes the
// 2xx body), then the transfer stops with the status kept. Headers have all arrived before the first body block.
size_t StreamBody(TransferBuffer& transfer, const char* bytes, size_t size, size_t count) {
  if (transfer.cancel->load(std::memory_order_acquire)) {
    transfer.canceled = true;
    return 0;
  }
  long status = 0;
  if (curl_easy_getinfo(transfer.easy, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK) return 0;
  const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes);
  if (status < 200 || status > 299 || (transfer.sink_status != 0 && status != transfer.sink_status) ||
      !RangeMatches(transfer)) {
    std::size_t length = 0;
    const std::size_t room = kMaxHttpStreamErrorBodyBytes - transfer.response.body.size();
    if (!MultiplyWithin(size, count, std::numeric_limits<std::size_t>::max(), length)) length = room + 1;
    if (length == 0) return 0;
    transfer.response.body.insert(transfer.response.body.end(), begin, begin + std::min(length, room));
    transfer.last_activity = Clock::now();
    if (length > room) {
      transfer.error_body_cut = true;
      return 0;
    }
    return length;
  }
  std::size_t length = 0;
  if (!MultiplyWithin(size, count, transfer.body_limit, length)) {
    transfer.body_overflow = true;
    return 0;
  }
  if (length == 0) return 0;
  if (length > transfer.body_limit - transfer.streamed) {
    transfer.body_overflow = true;
    return 0;
  }
  if (!(*transfer.sink)(begin, length)) {
    transfer.sink_failed = true;
    return 0;
  }
  transfer.streamed += length;
  // Stamped after the sink returns: time spent in the sink (a disk write) is not a network stall.
  transfer.last_activity = Clock::now();
  return length;
}

// Cloud saves move over one connection, often to a distant server. The console's default socket buffers hold about
// 64 KiB, so that is all that can be under way at a time: 0.55 MB/s was measured. A system with a lower limit may refuse
// a size instead of giving what it can.
int EnlargeSocketBuffers(void*, curl_socket_t socket, curlsocktype) {
  for (const int option : {SO_RCVBUF, SO_SNDBUF})
    for (int wanted = 1024 * 1024; wanted > 64 * 1024; wanted /= 2)
      if (::setsockopt(socket, SOL_SOCKET, option, &wanted, sizeof wanted) == 0) break;
  return CURL_SOCKOPT_OK;
}

size_t ReadBody(char* bytes, size_t size, size_t count, void* context) {
  auto& transfer = *static_cast<TransferBuffer*>(context);
  std::size_t room = 0;
  if (!MultiplyWithin(size, count, std::numeric_limits<std::size_t>::max(), room)) return CURL_READFUNC_ABORT;
  room = static_cast<std::size_t>(std::min<std::uint64_t>(room, transfer.source_left));
  if (room == 0) return 0;
  const auto length = (*transfer.source)(reinterpret_cast<std::uint8_t*>(bytes), room);
  if (length == 0 || length > room) {
    transfer.sink_failed = true;
    return CURL_READFUNC_ABORT;
  }
  transfer.source_left -= length;
  transfer.last_activity = Clock::now();
  return length;
}

size_t WriteBody(char* bytes, size_t size, size_t count, void* context) {
  auto& transfer = *static_cast<TransferBuffer*>(context);
  if (transfer.sink) return StreamBody(transfer, bytes, size, count);
  std::size_t length = 0;
  if (!MultiplyWithin(size, count, transfer.body_limit, length) ||
      length > transfer.body_limit - transfer.response.body.size()) {
    transfer.body_overflow = true;
    return 0;
  }
  const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes);
  transfer.response.body.insert(transfer.response.body.end(), begin, begin + length);
  return length;
}

std::string_view Trim(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
    value.remove_prefix(1);
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
          value.back() == '\n'))
    value.remove_suffix(1);
  return value;
}

size_t WriteHeader(char* bytes, size_t size, size_t count, void* context) {
  auto& transfer = *static_cast<TransferBuffer*>(context);
  std::size_t length = 0;
  if (!MultiplyWithin(size, count, kMaxHttpResponseHeaderBytes, length) ||
      length > kMaxHttpResponseHeaderBytes - transfer.header_bytes) {
    transfer.header_overflow = true;
    return 0;
  }
  transfer.header_bytes += length;
  std::string_view line(bytes, length);
  if (line == "\r\n" || line == "\n") return length;
  if (line.rfind("HTTP/", 0) == 0) {
    transfer.response.headers.clear();
    return length;
  }
  const auto colon = line.find(':');
  if (colon == std::string_view::npos || colon == 0 ||
      transfer.header_count >= kMaxHttpResponseHeaderCount) {
    transfer.header_overflow = transfer.header_count >= kMaxHttpResponseHeaderCount;
    transfer.malformed_header = !transfer.header_overflow;
    return 0;
  }
  const std::string_view name = Trim(line.substr(0, colon));
  const std::string_view value = Trim(line.substr(colon + 1));
  if (name.empty() || name.find('\0') != std::string_view::npos ||
      value.find('\0') != std::string_view::npos) {
    transfer.malformed_header = true;
    return 0;
  }
  ++transfer.header_count;
  transfer.response.headers.emplace_back(name, value);
  return length;
}

bool IsTokenCharacter(unsigned char c) {
  return c != 0 && ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                    (c >= 'a' && c <= 'z') || std::strchr("!#$%&'*+-.^_`|~", c));
}

bool ValidRequestHeader(const std::pair<std::string, std::string>& header) {
  if (header.first.empty() || header.first.size() > 1024 || header.second.size() > 8192)
    return false;
  for (unsigned char c : header.first)
    if (!IsTokenCharacter(c)) return false;
  for (unsigned char c : header.second)
    if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
  return true;
}

bool ValidUrl(const std::string& url, bool allow_plain_http) {
  if (url.empty() || url.size() > 8192 || url.find('\0') != std::string::npos) return false;
  CURLU* parsed = curl_url();
  if (!parsed) return false;
  char* scheme = nullptr;
  char* host = nullptr;
  const CURLUcode set = curl_url_set(parsed, CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER);
  bool valid = set == CURLUE_OK &&
               curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
               curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK &&
               scheme && (std::strcmp(scheme, "https") == 0 || (allow_plain_http && std::strcmp(scheme, "http") == 0)) &&
               host && *host;
  curl_free(scheme);
  curl_free(host);
  curl_url_cleanup(parsed);
  return valid;
}

bool ValidStreamRequest(const HttpRequest& request) {
  return request.method == HttpMethod::kGet && !request.depot_manifest && request.stall_timeout_ms != 0 &&
         request.stall_timeout_ms <= kMaxHttpStallTimeoutMs && request.timeout_ms <= kMaxHttpStreamTimeoutMs &&
         request.max_response_bytes != 0 && !request.body_source &&
         request.max_response_bytes <= (request.cloud_save ? kMaxHttpCloudSaveBytes : kMaxHttpStreamResponseBytes);
}

bool ValidSourceRequest(const HttpRequest& request) {
  return (request.method == HttpMethod::kPost || request.method == HttpMethod::kPut) && request.body.empty() &&
         request.body_source_bytes != 0 && request.body_source_bytes <= kMaxHttpCloudSaveBytes &&
         request.stall_timeout_ms != 0 && request.stall_timeout_ms <= kMaxHttpStallTimeoutMs &&
         request.timeout_ms <= kMaxHttpStreamTimeoutMs && request.max_response_bytes != 0 &&
         request.max_response_bytes <= kMaxHttpResponseBytes;
}

bool ValidRequest(const HttpRequest& request) {
  if (request.body_sink) {
    if (!ValidStreamRequest(request)) return false;
  } else if (request.body_source) {
    if (!ValidSourceRequest(request)) return false;
  } else if (request.timeout_ms == 0 || request.timeout_ms > kMaxHttpTimeoutMs || request.max_response_bytes == 0 ||
             request.max_response_bytes > (request.depot_manifest ? kMaxHttpManifestResponseBytes : kMaxHttpResponseBytes)) {
    return false;
  }
  if (!ValidUrl(request.url, request.allow_plain_http) || request.body.size() > kMaxHttpResponseBytes ||
      request.headers.size() > kMaxHttpResponseHeaderCount)
    return false;
  if ((request.method != HttpMethod::kGet && request.method != HttpMethod::kPost && request.method != HttpMethod::kPut &&
       request.method != HttpMethod::kDelete) ||
      ((request.method == HttpMethod::kGet || request.method == HttpMethod::kDelete) && !request.body.empty()))
    return false;
  std::size_t total_header_bytes = 0;
  for (const auto& header : request.headers) {
    constexpr std::size_t kWireOverhead = 4;  // colon, space, CRLF
    if (!ValidRequestHeader(header) ||
        kWireOverhead > kMaxHttpResponseHeaderBytes - total_header_bytes)
      return false;
    total_header_bytes += kWireOverhead;
    if (header.first.size() > kMaxHttpResponseHeaderBytes - total_header_bytes) return false;
    total_header_bytes += header.first.size();
    if (header.second.size() > kMaxHttpResponseHeaderBytes - total_header_bytes) return false;
    total_header_bytes += header.second.size();
  }
  return true;
}

HttpError MapError(CURLcode code, const TransferBuffer& transfer, bool canceled) {
  if (canceled) return HttpError::kCanceled;
  if (transfer.sink_failed) return HttpError::kSinkFailed;
  if (transfer.body_overflow) return HttpError::kResponseTooLarge;
  if (transfer.header_overflow) return HttpError::kResponseHeadersTooLarge;
  if (transfer.malformed_header) return HttpError::kProtocolError;
  // The write callback stopped it on purpose: the status and the start of the error body stand.
  if (transfer.error_body_cut && code == CURLE_WRITE_ERROR) return HttpError::kNone;
  switch (code) {
    case CURLE_OK:
      return HttpError::kNone;
    case CURLE_OPERATION_TIMEDOUT:
      return HttpError::kTimeout;
    case CURLE_COULDNT_RESOLVE_HOST:
      return HttpError::kNameResolutionFailed;
    case CURLE_COULDNT_CONNECT:
      return HttpError::kConnectionFailed;
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
      return HttpError::kTlsVerificationFailed;
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL:
      return HttpError::kInvalidRequest;
    default:
      return HttpError::kProtocolError;
  }
}

}  // namespace

const char* HttpErrorName(HttpError error) {
  switch (error) {
    case HttpError::kNone: return "none";
    case HttpError::kInvalidRequest: return "invalid_request";
    case HttpError::kInitializationFailed: return "initialization_failed";
    case HttpError::kNameResolutionFailed: return "name_resolution_failed";
    case HttpError::kConnectionFailed: return "connection_failed";
    case HttpError::kTlsVerificationFailed: return "tls_verification_failed";
    case HttpError::kTimeout: return "timeout";
    case HttpError::kCanceled: return "canceled";
    case HttpError::kResponseTooLarge: return "response_too_large";
    case HttpError::kResponseHeadersTooLarge: return "response_headers_too_large";
    case HttpError::kProtocolError: return "protocol_error";
    case HttpError::kSinkFailed: return "sink_failed";
  }
  return "protocol_error";
}

std::string HttpFailureName(const HttpResponse& response) {
  std::string name = HttpErrorName(response.error);
  if (response.transport_code != 0) name += " curl=" + std::to_string(response.transport_code);
  if (!response.ok() && !response.address.empty()) name += " addr=" + response.address;
  if (!response.ok() && response.lookup_failed) name += " at=lookup";
  return name;
}

class HttpClient::Impl {
 public:
  explicit Impl(std::string ca_bundle) : ca_bundle_(std::move(ca_bundle)) { Ready(); }

  ~Impl() {
    if (multi_) curl_multi_cleanup(multi_);
    curl_slist_free_all(resolve_entries_);
  }

  HttpResponse Perform(const HttpRequest& request, const std::atomic<bool>& cancel) {
    // A canceled request doesn't wait for a network check on a client that isn't ready.
    if (cancel.load(std::memory_order_acquire)) return {HttpError::kCanceled, 0, {}, {}};
    if (!Ready() || ca_bundle_.empty()) return {HttpError::kInitializationFailed, 0, {}, {}};
    if (!ValidRequest(request)) return {HttpError::kInvalidRequest, 0, {}, {}};
    const auto request_start = Clock::now();
    // A streamed request may have no total deadline (timeout_ms 0); a stall limit bounds it instead.
    const bool streaming = request.body_sink || request.body_source;
    const bool has_deadline = request.timeout_ms != 0;
    const auto deadline = has_deadline ? request_start + std::chrono::milliseconds(request.timeout_ms)
                                       : Clock::time_point::max();
    const auto stall_limit = std::chrono::milliseconds(request.stall_timeout_ms);
    // The console resolver needs a nonzero budget: for a stream, the stall limit, within the total when there is one.
    const std::uint32_t resolve_ms =
        !streaming ? request.timeout_ms
                   : (has_deadline ? std::min(request.timeout_ms, request.stall_timeout_ms) : request.stall_timeout_ms);

    CURL* easy = curl_easy_init();
    CURLM* multi = multi_;
    curl_slist* request_headers = nullptr;
    auto transfer_buffer = std::make_unique<TransferBuffer>();
    auto& transfer = *transfer_buffer;
    transfer.body_limit = request.max_response_bytes;
    if (request.body_source) {
      transfer.source = &request.body_source;
      transfer.source_left = request.body_source_bytes;
    }
    if (request.body_sink) {
      transfer.sink = &request.body_sink;
      transfer.sink_status = request.sink_status;
      if (!request.sink_range.empty()) transfer.sink_range = &request.sink_range;
      transfer.cancel = &cancel;
      transfer.easy = easy;
    }
    CURLcode result = CURLE_FAILED_INIT;
    internal::NativeResolveError resolve_error = internal::NativeResolveError::kFailed;
    bool added = false;
    bool canceled = false;

    if (!easy || !multi) goto cleanup;
    for (const auto& header : request.headers) {
      const std::string line = header.first + ": " + header.second;
      curl_slist* appended = curl_slist_append(request_headers, line.c_str());
      if (!appended) goto cleanup;
      request_headers = appended;
    }
    if (request.method == HttpMethod::kPut || request.body_source) {
      // A signed upload carries exactly the headers it was given: drop curl's form Content-Type and
      // the Expect: 100-continue handshake unless the caller set them.
      bool has_content_type = false;
      for (const auto& header : request.headers)
        if (header.first.size() == 12 && strncasecmp(header.first.c_str(), "Content-Type", 12) == 0) has_content_type = true;
      for (const char* removal : {has_content_type ? nullptr : "Content-Type:", "Expect:"}) {
        if (!removal) continue;
        curl_slist* appended = curl_slist_append(request_headers, removal);
        if (!appended) goto cleanup;
        request_headers = appended;
      }
    }

#define PLAYDEN_SETOPT(option, value) \
    do { if (curl_easy_setopt(easy, option, value) != CURLE_OK) goto cleanup; } while (false)
    PLAYDEN_SETOPT(CURLOPT_URL, request.url.c_str());
    PLAYDEN_SETOPT(CURLOPT_CAINFO, ca_bundle_.c_str());
    PLAYDEN_SETOPT(CURLOPT_SSL_VERIFYPEER, 1L);
    PLAYDEN_SETOPT(CURLOPT_SSL_VERIFYHOST, 2L);
    PLAYDEN_SETOPT(CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    PLAYDEN_SETOPT(CURLOPT_PROXY, "");
    PLAYDEN_SETOPT(CURLOPT_FOLLOWLOCATION, 0L);
    PLAYDEN_SETOPT(CURLOPT_MAXREDIRS, 0L);
    PLAYDEN_SETOPT(CURLOPT_PROTOCOLS_STR, request.allow_plain_http ? "http,https" : "https");
    PLAYDEN_SETOPT(CURLOPT_REDIR_PROTOCOLS_STR, "https");
    PLAYDEN_SETOPT(CURLOPT_NOSIGNAL, 1L);
    PLAYDEN_SETOPT(CURLOPT_TCP_KEEPALIVE, 1L);
    if (request.cloud_save || request.body_source) PLAYDEN_SETOPT(CURLOPT_SOCKOPTFUNCTION, EnlargeSocketBuffers);
    if (request.method != HttpMethod::kGet) {
      PLAYDEN_SETOPT(CURLOPT_FRESH_CONNECT, 1L);
      PLAYDEN_SETOPT(CURLOPT_FORBID_REUSE, 1L);
    }
    PLAYDEN_SETOPT(CURLOPT_WRITEFUNCTION, WriteBody);
    PLAYDEN_SETOPT(CURLOPT_WRITEDATA, &transfer);
    PLAYDEN_SETOPT(CURLOPT_HEADERFUNCTION, WriteHeader);
    PLAYDEN_SETOPT(CURLOPT_HEADERDATA, &transfer);
    if (request_headers) PLAYDEN_SETOPT(CURLOPT_HTTPHEADER, request_headers);
    if (request.method == HttpMethod::kPost || request.method == HttpMethod::kPut) {
      PLAYDEN_SETOPT(CURLOPT_POST, 1L);
      if (request.method == HttpMethod::kPut) PLAYDEN_SETOPT(CURLOPT_CUSTOMREQUEST, "PUT");
      if (request.body_source) {
        PLAYDEN_SETOPT(CURLOPT_READFUNCTION, ReadBody);
        PLAYDEN_SETOPT(CURLOPT_READDATA, &transfer);
      } else {
        PLAYDEN_SETOPT(CURLOPT_POSTFIELDS,
                       request.body.empty() ? "" : reinterpret_cast<const char*>(request.body.data()));
      }
      PLAYDEN_SETOPT(CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(request.body_source ? request.body_source_bytes : request.body.size()));
    } else {
      PLAYDEN_SETOPT(CURLOPT_HTTPGET, 1L);
      if (request.method == HttpMethod::kDelete) PLAYDEN_SETOPT(CURLOPT_CUSTOMREQUEST, "DELETE");
    }
#undef PLAYDEN_SETOPT

    {
      const auto start = Clock::now();
      resolve_error = resolution_cache_.Attach(easy, request.url, resolve_ms, cancel,
                                               &resolve_entries_, Clock::now());
      transfer.response.address = resolution_cache_.address();
#if PLAYDEN_PLATFORM_PS5
      transfer.response.timing.resolve_ms = static_cast<std::uint32_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
#else
      (void)start;
#endif
    }
    if (resolve_error != internal::NativeResolveError::kNone) {
      canceled = resolve_error == internal::NativeResolveError::kCanceled;
      transfer.response.lookup_failed = resolution_cache_.lookup_failed();
      result = canceled ? CURLE_ABORTED_BY_CALLBACK
                        : (resolve_error == internal::NativeResolveError::kTimeout
                               ? CURLE_OPERATION_TIMEDOUT
                               : CURLE_COULDNT_RESOLVE_HOST);
      goto cleanup;
    }
    if (cancel.load(std::memory_order_acquire)) {
      canceled = true;
      result = CURLE_ABORTED_BY_CALLBACK;
      goto cleanup;
    }
    {
      // Without a deadline (a stream with timeout_ms 0) curl gets no total timeout: 0 means none.
      const long remaining = has_deadline ? static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                deadline - Clock::now()).count())
                                          : 0;
      if (has_deadline && remaining <= 0) {
        result = CURLE_OPERATION_TIMEDOUT;
        goto cleanup;
      }
      long connect_ms = request.connect_timeout_ms != 0 ? static_cast<long>(request.connect_timeout_ms)
                                                        : (streaming ? static_cast<long>(request.stall_timeout_ms) : remaining);
      if (has_deadline) connect_ms = std::min(connect_ms, remaining);
      if (curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, connect_ms) != CURLE_OK ||
          curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, remaining) != CURLE_OK)
        goto cleanup;
    }
    // The stall clock starts with the transfer, so it also bounds connecting and the time to the first byte.
    transfer.last_activity = Clock::now();
    if (curl_multi_add_handle(multi, easy) != CURLM_OK) goto cleanup;
    added = true;
    {
      int running = 0;
      do {
        if (cancel.load(std::memory_order_acquire)) {
          canceled = true;
          result = CURLE_ABORTED_BY_CALLBACK;
          break;
        }
        if (Clock::now() >= deadline) {
          result = CURLE_OPERATION_TIMEDOUT;
          break;
        }
        if (curl_multi_perform(multi, &running) != CURLM_OK) break;
        if (!running) {
          int messages = 0;
          CURLMsg* message = nullptr;
          while ((message = curl_multi_info_read(multi, &messages)))
            if (message->msg == CURLMSG_DONE && message->easy_handle == easy)
              result = message->data.result;
          break;
        }
        // Checked after curl_multi_perform, so a block that arrived during the last poll counts as activity.
        if (streaming && Clock::now() - transfer.last_activity >= stall_limit) {
          result = CURLE_OPERATION_TIMEDOUT;
          break;
        }
        const auto remaining = has_deadline ? std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()).count() : 25;
        const int wait_ms = static_cast<int>(std::clamp<long long>(remaining, 1, 25));
        if (curl_multi_poll(multi, nullptr, 0, wait_ms, nullptr) != CURLM_OK) break;
      } while (true);
    }
    if (curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &transfer.response.status_code) !=
        CURLE_OK)
      result = CURLE_FAILED_INIT;
    if (result == CURLE_OK && transfer.response.status_code == 0) result = CURLE_WEIRD_SERVER_REPLY;
    // A 2xx without a body never reached StreamBody: its Content-Range is checked here, so an empty answer for
    // another range, or with none, is flagged as one with a body would be.
    if (result == CURLE_OK && transfer.sink_range && transfer.response.status_code >= 200 &&
        transfer.response.status_code <= 299 &&
        (transfer.sink_status == 0 || transfer.response.status_code == transfer.sink_status))
      RangeMatches(transfer);

  cleanup:
    if (easy) {
      curl_off_t lookup = 0, connect = 0, tls = 0, first = 0;
      long connections = 0;
      curl_easy_getinfo(easy, CURLINFO_NAMELOOKUP_TIME_T, &lookup);
      curl_easy_getinfo(easy, CURLINFO_CONNECT_TIME_T, &connect);
      curl_easy_getinfo(easy, CURLINFO_APPCONNECT_TIME_T, &tls);
      curl_easy_getinfo(easy, CURLINFO_STARTTRANSFER_TIME_T, &first);
      curl_easy_getinfo(easy, CURLINFO_NUM_CONNECTS, &connections);
      const auto ms = [](curl_off_t us) { return static_cast<std::uint32_t>(std::max<curl_off_t>(0, us) / 1000); };
      transfer.response.timing.connect_ms = ms(connect - lookup);
      transfer.response.timing.connected = connect > 0;
      transfer.response.timing.tls_ms = ms(tls - connect);
      transfer.response.timing.first_byte_ms = ms(first);
      transfer.response.timing.new_connections = static_cast<std::uint32_t>(std::max(0L, connections));
    }
    transfer.response.timing.body_bytes = transfer.response.body.size() + transfer.streamed;
    if (added) curl_multi_remove_handle(multi, easy);
    if (easy) curl_easy_cleanup(easy);
    curl_slist_free_all(request_headers);
    canceled = canceled || transfer.canceled;
    transfer.response.error = MapError(result, transfer, canceled);
    // Accepted before the whole body_source was sent: the server can't have all of it.
    if (transfer.response.ok() && transfer.source_left != 0 && transfer.response.status_code >= 200 &&
        transfer.response.status_code < 300)
      transfer.response.error = HttpError::kProtocolError;
    if (!transfer.response.ok()) {
      transfer.response.transport_code = result == CURLE_OK ? 0 : static_cast<int>(result);
      // Clearing both caches covers transport failure and abandonment before curl consumes
      // staged DNS removals. Successful GETs retain their multi connection and DNS caches.
      resolution_cache_.ResetTransport(multi_);
      transfer.response.status_code = 0;
      transfer.response.headers.clear();
      transfer.response.body.clear();
    }
    return std::move(transfer.response);
  }

 private:
  // A client that wasn't ready (the native network check failed, for example while the console's network was still
  // coming up) checks again on its next request, so a long-lived client recovers without a restart.
  bool Ready() {
    if (multi_) return true;
    if (!internal::InitializeNativeNetwork() || !GlobalCurl().ready) return false;
    multi_ = internal::NativeResolutionCache::CreateTransport();
    return multi_ != nullptr;
  }

  std::string ca_bundle_;
  CURLM* multi_ = nullptr;
  curl_slist* resolve_entries_ = nullptr;
  internal::NativeResolutionCache resolution_cache_;
};

HttpClient::HttpClient(std::string ca_bundle)
    : impl_(std::make_unique<Impl>(std::move(ca_bundle))) {}
HttpClient::~HttpClient() = default;
HttpClient::HttpClient(HttpClient&&) noexcept = default;
HttpClient& HttpClient::operator=(HttpClient&&) noexcept = default;

HttpResponse HttpClient::Perform(const HttpRequest& request, const std::atomic<bool>& cancel) {
  const auto start = std::chrono::steady_clock::now();
  auto response = impl_ ? impl_->Perform(request, cancel)
                        : HttpResponse{HttpError::kInitializationFailed, 0, {}, {}};
  response.timing.total_ms = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start).count());
  return response;
}

}  // namespace playden::steam
