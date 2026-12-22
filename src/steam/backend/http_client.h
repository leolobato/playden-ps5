#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace playden::steam {

enum class HttpMethod {
  kGet,
  kPost,
  kPut,     // body sent as-is; no default Content-Type is added
  kDelete,  // no request body
};

enum class HttpError {
  kNone,
  kInvalidRequest,
  kInitializationFailed,
  kNameResolutionFailed,
  kConnectionFailed,
  kTlsVerificationFailed,
  kTimeout,
  kCanceled,
  kResponseTooLarge,
  kResponseHeadersTooLarge,
  kProtocolError,
  kSinkFailed,  // HttpRequest::body_sink returned false, or body_source had no more bytes
};

const char* HttpErrorName(HttpError error);

inline constexpr std::uint32_t kMaxHttpTimeoutMs = 120'000;
inline constexpr std::size_t kMaxHttpResponseBytes = 16 * 1024 * 1024;
// Steam depot manifests only (HttpRequest::depot_manifest): a large game's manifest is more than 16 MiB.
inline constexpr std::size_t kMaxHttpManifestResponseBytes = 64 * 1024 * 1024;
// A streamed body (HttpRequest::body_sink): its byte cap, the longest stall it may set, and its total deadline cap.
inline constexpr std::size_t kMaxHttpStreamResponseBytes = 64 * 1024 * 1024;
// A Steam Cloud save, streamed to or from a file (HttpRequest::cloud_save, body_source): Playden's own limit of 1 GiB
// (cloud::kMaxRemoteFileBytes), with room for a zip that is a little larger than the save in it.
inline constexpr std::uint64_t kMaxHttpCloudSaveBytes = (1024ULL + 16) * 1024 * 1024;
// A streamed request's non-2xx body: the first this many bytes are kept, whatever max_response_bytes says.
inline constexpr std::size_t kMaxHttpStreamErrorBodyBytes = 64 * 1024;
inline constexpr std::uint32_t kMaxHttpStallTimeoutMs = 120'000;
inline constexpr std::uint32_t kMaxHttpStreamTimeoutMs = 30 * 60 * 1000;
inline constexpr std::size_t kMaxHttpResponseHeaderBytes = 16 * 1024;
inline constexpr std::size_t kMaxHttpResponseHeaderCount = 64;

struct HttpRequest {
  HttpMethod method = HttpMethod::kGet;
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::vector<std::uint8_t> body;
  std::uint32_t timeout_ms = 10'000;
  // How long connecting may take, within timeout_ms; 0: all of it. A server that doesn't answer fails after this.
  std::uint32_t connect_timeout_ms = 0;
  std::size_t max_response_bytes = 1024 * 1024;
  // Also accept an http:// URL. Only for content checked by other means, such as Steam CDN chunks.
  // Community recipes set it only in a PLAYDEN_DEV_ENDPOINTS=ON build (community/endpoints.h).
  bool allow_plain_http = false;
  // A Steam depot manifest: max_response_bytes may be up to kMaxHttpManifestResponseBytes, not kMaxHttpResponseBytes.
  bool depot_manifest = false;
  // GET only. A 2xx body goes to the sink block by block, in order, and is not kept in HttpResponse::body
  // (timing.body_bytes counts it). Returning false fails the request with kSinkFailed. Any other status keeps its
  // body in HttpResponse::body and never reaches the sink: up to kMaxHttpStreamErrorBodyBytes, whatever
  // max_response_bytes is (a refused link to a small chunk still reads as its status); a longer one is cut there and
  // the transfer stops, still with that status. With a sink:
  // - max_response_bytes may be up to kMaxHttpStreamResponseBytes; depot_manifest is not allowed;
  // - stall_timeout_ms (1..kMaxHttpStallTimeoutMs) is required: the request fails with kTimeout when no body byte
  //   arrives for that long, counted from the start of the transfer;
  // - timeout_ms may be 0, meaning no total deadline, or up to kMaxHttpStreamTimeoutMs;
  // - connect_timeout_ms 0 means stall_timeout_ms.
  std::function<bool(const std::uint8_t* data, std::size_t size)> body_sink;
  std::uint32_t stall_timeout_ms = 0;
  // With a body_sink: a Steam Cloud save on its way to a file, so max_response_bytes may be up to kMaxHttpCloudSaveBytes.
  bool cloud_save = false;
  // POST and PUT only, instead of `body`: sends body_source_bytes (1..kMaxHttpCloudSaveBytes) read block by block. It
  // puts up to `size` bytes at `data` and returns how many; 0 fails the request with kSinkFailed. The response is kept
  // in HttpResponse::body. The rules for stall_timeout_ms (here: no byte taken and no answer), timeout_ms and
  // connect_timeout_ms are those of a body_sink.
  std::function<std::size_t(std::uint8_t* data, std::size_t size)> body_source;
  std::uint64_t body_source_bytes = 0;
  // With a body_sink: the one 2xx status whose body may reach the sink (206 for a range request); 0: any 2xx. A server
  // that ignores Range answers 200 with the whole file: that body is then kept as an error's is, and the sink never
  // sees a byte of it.
  long sink_status = 0;
  // With a body_sink: the range "<first>-<last>" the response's Content-Range must name ("bytes <first>-<last>/<total
  // or *>", the unit in any case); empty: not checked. A response that names another range, or none, is kept as an
  // error's is (HttpResponse::range_mismatch), and the sink never sees a byte of it.
  std::string sink_range;
};

struct HttpTiming {
  std::uint32_t resolve_ms = 0;
  std::uint32_t connect_ms = 0;
  std::uint32_t tls_ms = 0;
  std::uint32_t first_byte_ms = 0;
  std::uint32_t total_ms = 0;
  std::uint32_t new_connections = 0;
  std::uint64_t body_bytes = 0;
  bool connected = false;  // a connection to the server was made (false: nothing reached it, so nothing was sent)
};

struct HttpResponse {
  HttpError error = HttpError::kNone;
  long status_code = 0;
  // Header names preserve server casing and duplicates preserve wire order. Protocol consumers
  // decide whether a duplicated semantic header such as X-EResult is acceptable.
  std::vector<std::pair<std::string, std::string>> headers;
  std::vector<std::uint8_t> body;

  HttpTiming timing;  // Retained when a failed response discards its payload.
  // The transport library's numeric result code when the transfer failed (0 otherwise), for logs:
  // several codes share one HttpError, such as a TLS handshake failure and kProtocolError.
  int transport_code = 0;
  // The server's numeric address from the console's resolver, for logs (empty on host builds, where
  // curl resolves): a DNS server that blocks a host answers one no server listens on.
  std::string address;
  // The console's resolver failed or timed out before the request was sent (a DNS problem, not the server's).
  bool lookup_failed = false;
  // A 2xx whose Content-Range is not HttpRequest::sink_range: its body was kept from the sink.
  bool range_mismatch = false;

  bool ok() const { return error == HttpError::kNone; }
};

// HttpErrorName plus the transport code and the server's address when there are, such as
// "connection_failed curl=7 addr=203.0.113.5", and " at=lookup" when the console's resolver failed ("timeout curl=28
// at=lookup": the DNS server didn't answer).
std::string HttpFailureName(const HttpResponse& response);

// One worker thread owns each instance and calls Perform synchronously. The cancel flag may be
// changed by another thread. Responses contain stable categories and never expose URLs, headers,
// bodies, or transport-library error text.
class HttpClient {
 public:
  explicit HttpClient(std::string ca_bundle);
  ~HttpClient();

  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;
  HttpClient(HttpClient&&) noexcept;
  HttpClient& operator=(HttpClient&&) noexcept;

  HttpResponse Perform(const HttpRequest& request, const std::atomic<bool>& cancel);

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace playden::steam
