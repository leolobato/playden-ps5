// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/ps5_trophy_sync.h"

#include "platform/managed_directory.h"

#include <sqlite3.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>

namespace playden::runtime {
namespace {

using platform::DirectoryPolicy;
using platform::ManagedDirectory;

constexpr std::size_t kT2pdHeadSize = 0x40;
constexpr std::size_t kT2pdChunkSize = 0x400;
constexpr std::size_t kT2pdHashSize = 0x20;
constexpr std::size_t kT2pdStride = kT2pdChunkSize + kT2pdHashSize;
constexpr std::size_t kMaxTrophies = 128;

// Compact self-contained SHA-1 (FIPS 180-4) for TROPHY.UCP header digest.
std::array<std::uint8_t, 20> Sha1(const std::uint8_t* data, std::size_t len) {
  std::uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
  auto rol = [](std::uint32_t x, unsigned n) -> std::uint32_t { return (x << n) | (x >> (32u - n)); };
  auto process = [&](const std::uint8_t blk[64]) {
    std::uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(blk[i * 4]) << 24) |
             (static_cast<std::uint32_t>(blk[i * 4 + 1]) << 16) |
             (static_cast<std::uint32_t>(blk[i * 4 + 2]) << 8) | blk[i * 4 + 3];
    }
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    std::uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; ++i) {
      std::uint32_t f = 0, k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const std::uint32_t temp = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = temp;
    }
    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  };

  std::size_t off = 0;
  while (off + 64 <= len) {
    process(data + off);
    off += 64;
  }
  std::uint8_t tail[128]{};
  const std::size_t rem = len - off;
  if (rem > 0) std::memcpy(tail, data + off, rem);
  tail[rem] = 0x80u;
  const std::size_t total = (rem + 9 <= 64) ? 64 : 128;
  const std::uint64_t bits = static_cast<std::uint64_t>(len) * 8ull;
  for (int i = 0; i < 8; ++i) tail[total - 8 + i] = static_cast<std::uint8_t>(bits >> (56 - i * 8));
  process(tail);
  if (total == 128) process(tail + 64);

  std::array<std::uint8_t, 20> out{};
  const std::uint32_t hs[5] = {h0, h1, h2, h3, h4};
  for (int i = 0; i < 5; ++i) {
    out[i * 4] = static_cast<std::uint8_t>(hs[i] >> 24);
    out[i * 4 + 1] = static_cast<std::uint8_t>(hs[i] >> 16);
    out[i * 4 + 2] = static_cast<std::uint8_t>(hs[i] >> 8);
    out[i * 4 + 3] = static_cast<std::uint8_t>(hs[i]);
  }
  return out;
}

// Compact self-contained SHA-256 (FIPS 180-4) for TRPTITLE.DAT 0x400-byte blocks.
std::array<std::uint8_t, 32> Sha256Chunk1024(const std::uint8_t data[kT2pdChunkSize]) {
  static constexpr std::uint32_t kK[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  auto rotr = [](std::uint32_t x, unsigned n) -> std::uint32_t { return (x >> n) | (x << (32u - n)); };
  std::uint32_t st[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                         0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  auto block = [&](const std::uint8_t blk[64]) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(blk[i * 4]) << 24) |
             (static_cast<std::uint32_t>(blk[i * 4 + 1]) << 16) |
             (static_cast<std::uint32_t>(blk[i * 4 + 2]) << 8) | blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
      const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t t1 = h + S1 + ch + kK[i] + w[i];
      const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t t2 = S0 + maj;
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
    st[4] += e;
    st[5] += f;
    st[6] += g;
    st[7] += h;
  };
  for (std::size_t o = 0; o < kT2pdChunkSize; o += 64) block(data + o);
  std::uint8_t pad[64]{};
  pad[0] = 0x80u;
  const std::uint64_t bits = static_cast<std::uint64_t>(kT2pdChunkSize) * 8ull;
  for (int i = 0; i < 8; ++i) pad[56 + i] = static_cast<std::uint8_t>(bits >> (56 - i * 8));
  block(pad);
  std::array<std::uint8_t, 32> out{};
  for (int i = 0; i < 8; ++i) {
    out[i * 4] = static_cast<std::uint8_t>(st[i] >> 24);
    out[i * 4 + 1] = static_cast<std::uint8_t>(st[i] >> 16);
    out[i * 4 + 2] = static_cast<std::uint8_t>(st[i] >> 8);
    out[i * 4 + 3] = static_cast<std::uint8_t>(st[i]);
  }
  return out;
}

void PutBe32(std::uint8_t* p, std::uint32_t v) {
  p[0] = static_cast<std::uint8_t>(v >> 24);
  p[1] = static_cast<std::uint8_t>(v >> 16);
  p[2] = static_cast<std::uint8_t>(v >> 8);
  p[3] = static_cast<std::uint8_t>(v);
}

void PutBe64(std::uint8_t* p, std::uint64_t v) {
  PutBe32(p, static_cast<std::uint32_t>(v >> 32));
  PutBe32(p + 4, static_cast<std::uint32_t>(v));
}

void AppendBe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
  std::uint8_t b[4];
  PutBe32(b, v);
  out.insert(out.end(), b, b + 4);
}

void AppendBe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
  std::uint8_t b[8];
  PutBe64(b, v);
  out.insert(out.end(), b, b + 8);
}

std::uint64_t UnixToTicks(std::int64_t unix_seconds) {
  return static_cast<std::uint64_t>(unix_seconds + 62135596800LL) * 1000000ULL;
}

std::string JsonEscape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (const unsigned char ch : s) {
    if (ch == '"') {
      out += "\\\"";
    } else if (ch == '\\') {
      out += "\\\\";
    } else if (ch == '\n') {
      out += "\\n";
    } else if (ch == '\r') {
      out += "\\r";
    } else if (ch == '\t') {
      out += "\\t";
    } else if (ch < 0x20u) {
      out.push_back(' ');
    } else {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

std::string SanitizeTsvField(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const unsigned char ch : s) {
    if (ch == '\t' || ch == '\r' || ch == '\n') {
      out.push_back(' ');
    } else if (ch >= 0x20u) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

std::string FormatUtcIso8601Z(std::int64_t sec) {
  std::int64_t days = sec / 86400;
  std::int64_t rem = sec % 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  const std::int64_t z = days + 719468;
  const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  y += (m <= 2);
  const unsigned hh = static_cast<unsigned>(rem / 3600);
  const unsigned mm = static_cast<unsigned>((rem % 3600) / 60);
  const unsigned ss = static_cast<unsigned>(rem % 60);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02uT%02u:%02u:%02uZ",
                static_cast<long long>(y), m, d, hh, mm, ss);
  return buf;
}

void SetBitmapBits(std::uint8_t* buf, std::size_t width, const std::vector<int>& ids) {
  std::memset(buf, 0, width);
  for (const int id : ids) {
    if (id >= 0 && static_cast<std::size_t>(id) < width * 8) {
      buf[id / 8] |= static_cast<std::uint8_t>(1u << (id % 8));
    }
  }
}

std::vector<std::uint8_t> WrapT2tdRecord(std::uint32_t kind, const std::vector<std::uint8_t>& body) {
  std::vector<std::uint8_t> out;
  out.reserve(16 + body.size());
  AppendBe32(out, kind);
  AppendBe32(out, static_cast<std::uint32_t>(body.size()));
  AppendBe64(out, 0);
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

std::optional<std::vector<std::uint8_t>> ReadLocalFile(const std::filesystem::path& p,
                                                       std::size_t max_bytes = 32u * 1024u * 1024u) {
  const int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      static_cast<std::size_t>(st.st_size) > max_bytes) {
    close(fd);
    return std::nullopt;
  }
  std::vector<std::uint8_t> data(static_cast<std::size_t>(st.st_size));
  std::size_t done = 0;
  while (done < data.size()) {
    const ssize_t n = read(fd, data.data() + done, data.size() - done);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return std::nullopt;
    }
    if (n == 0) break;
    done += static_cast<std::size_t>(n);
  }
  close(fd);
  data.resize(done);
  return data;
}

// Minimal loopback FTP client (127.0.0.1:2121) for writing /user/trophy2 and trophy_tracker.db.
class LoopbackFtp {
 public:
  LoopbackFtp(std::string host, std::uint16_t port) : host_(std::move(host)), port_(port) {}
  ~LoopbackFtp() { Close(); }

  bool Connect() {
    ctrl_ = TcpConnect(host_, port_);
    if (ctrl_ < 0) return false;
    if (ReadReply(nullptr) != 220) {
      Close();
      return false;
    }
    int code = Cmd("USER anonymous\r\n", nullptr);
    if (code == 331) code = Cmd("PASS anonymous@\r\n", nullptr);
    if ((code != 230 && code != 202) || Cmd("TYPE I\r\n", nullptr) != 200) {
      Close();
      return false;
    }
    return true;
  }

  void Close() {
    if (ctrl_ >= 0) {
      (void)Cmd("QUIT\r\n", nullptr);
      close(ctrl_);
      ctrl_ = -1;
    }
  }

  bool Mkdir(const std::string& path) {
    const int code = Cmd("MKD " + path + "\r\n", nullptr);
    return code == 257 || code == 550;
  }

  bool Exists(const std::string& path) { return Cmd("SIZE " + path + "\r\n", nullptr) == 213; }

  std::optional<std::vector<std::string>> Nlst(const std::string& path) {
    const int data_fd = OpenPasv();
    if (data_fd < 0) return std::nullopt;
    const int code = Cmd("NLST " + path + "\r\n", nullptr);
    if (code != 150 && code != 125) {
      close(data_fd);
      return std::nullopt;
    }
    std::string raw;
    char buf[1024];
    for (;;) {
      const ssize_t n = recv(data_fd, buf, sizeof(buf), 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      raw.append(buf, static_cast<std::size_t>(n));
    }
    close(data_fd);
    const int end_code = ReadReply(nullptr);
    if (end_code != 226 && end_code != 250) return std::nullopt;
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
      std::size_t nl = raw.find('\n', pos);
      if (nl == std::string::npos) nl = raw.size();
      std::string line = raw.substr(pos, nl - pos);
      while (!line.empty() && (line.back() == '\r' || line.back() == '/')) line.pop_back();
      const auto slash = line.rfind('/');
      if (slash != std::string::npos) line = line.substr(slash + 1);
      if (!line.empty() && line != "." && line != "..") out.push_back(std::move(line));
      pos = nl + 1;
    }
    return out;
  }

  std::optional<std::vector<std::uint8_t>> Retr(const std::string& remote,
                                                std::size_t max_bytes = 8u * 1024u * 1024u) {
    const int data_fd = OpenPasv();
    if (data_fd < 0) return std::nullopt;
    const int code = Cmd("RETR " + remote + "\r\n", nullptr);
    if (code != 150 && code != 125) {
      close(data_fd);
      return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    std::uint8_t buf[4096];
    for (;;) {
      const ssize_t n = recv(data_fd, buf, sizeof(buf), 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      if (out.size() + static_cast<std::size_t>(n) > max_bytes) {
        close(data_fd);
        return std::nullopt;
      }
      out.insert(out.end(), buf, buf + n);
    }
    close(data_fd);
    const int end_code = ReadReply(nullptr);
    if (end_code != 226 && end_code != 250) return std::nullopt;
    return out;
  }

  bool StorAtomic(const std::string& remote, const std::vector<std::uint8_t>& data) {
    const std::string tmp = remote + ".new";
    if (!StorRaw(tmp, data)) return false;
    if (Cmd("RNFR " + tmp + "\r\n", nullptr) == 350 &&
        Cmd("RNTO " + remote + "\r\n", nullptr) == 250) {
      return true;
    }
    // Fallback to direct STOR if RNTO is refused.
    (void)Cmd("DELE " + tmp + "\r\n", nullptr);
    return StorRaw(remote, data);
  }

 private:
  bool StorRaw(const std::string& remote, const std::vector<std::uint8_t>& data) {
    const int data_fd = OpenPasv();
    if (data_fd < 0) return false;
    const int code = Cmd("STOR " + remote + "\r\n", nullptr);
    if (code != 150 && code != 125) {
      close(data_fd);
      return false;
    }
    std::size_t off = 0;
    while (off < data.size()) {
      const ssize_t n = send(data_fd, data.data() + off, data.size() - off, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        close(data_fd);
        return false;
      }
      off += static_cast<std::size_t>(n);
    }
    close(data_fd);
    const int end_code = ReadReply(nullptr);
    return end_code == 226 || end_code == 250;
  }

  static int TcpConnect(const std::string& ip, std::uint16_t port) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv{};
    tv.tv_sec = 4;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1 ||
        connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
      close(fd);
      return -1;
    }
    return fd;
  }

  int ReadReply(std::string* last_line) {
    int code = 0;
    bool multi = false;
    for (int guard = 0; guard < 64; ++guard) {
      std::string line;
      char c = 0;
      while (line.size() < 512) {
        const ssize_t n = recv(ctrl_, &c, 1, 0);
        if (n <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r') line.push_back(c);
      }
      if (last_line) *last_line = line;
      if (line.size() >= 4 && std::isdigit(static_cast<unsigned char>(line[0])) &&
          std::isdigit(static_cast<unsigned char>(line[1])) &&
          std::isdigit(static_cast<unsigned char>(line[2]))) {
        const int c3 = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
        if (!multi) {
          code = c3;
          if (line[3] == '-') {
            multi = true;
            continue;
          }
          return code;
        }
        if (c3 == code && line[3] == ' ') return code;
      }
    }
    return -1;
  }

  int Cmd(const std::string& cmd, std::string* last_line) {
    std::size_t off = 0;
    while (off < cmd.size()) {
      const ssize_t n = send(ctrl_, cmd.data() + off, cmd.size() - off, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return -1;
      off += static_cast<std::size_t>(n);
    }
    return ReadReply(last_line);
  }

  int OpenPasv() {
    std::string reply;
    if (Cmd("PASV\r\n", &reply) != 227) return -1;
    const auto lp = reply.find('(');
    if (lp == std::string::npos) return -1;
    unsigned h1 = 0, h2 = 0, h3 = 0, h4 = 0, p1 = 0, p2 = 0;
    if (std::sscanf(reply.c_str() + lp + 1, "%u,%u,%u,%u,%u,%u", &h1, &h2, &h3, &h4, &p1, &p2) != 6) {
      return -1;
    }
    char ip[32];
    if (h1 == 0 && h2 == 0 && h3 == 0 && h4 == 0) {
      std::snprintf(ip, sizeof(ip), "%s", host_.c_str());
    } else {
      std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u", h1 & 255u, h2 & 255u, h3 & 255u, h4 & 255u);
    }
    return TcpConnect(ip, static_cast<std::uint16_t>(((p1 & 255u) << 8) | (p2 & 255u)));
  }

  std::string host_;
  std::uint16_t port_ = 2121;
  int ctrl_ = -1;
};

}  // namespace

std::string NpwrIdForSteamApp(std::uint32_t app_id) {
  std::uint32_t h = 2166136261u;
  for (int i = 0; i < 4; ++i) {
    h ^= (app_id >> (i * 8)) & 0xFFu;
    h *= 16777619u;
  }
  const unsigned num = 90000u + (h % 10000u);
  char buf[20];
  std::snprintf(buf, sizeof(buf), "NPWR%05u_00", num);
  return buf;
}

std::vector<Ps5TrophyEntry> BuildPs5TrophySet(
    const std::vector<AchievementSchemaEntry>& schema,
    const std::map<std::string, std::int64_t>& unlocked_unix_by_api) {
  std::vector<Ps5TrophyEntry> out;
  if (schema.empty()) return out;

  const std::size_t limit = std::min<std::size_t>(schema.size(), kMaxTrophies - 1);
  out.reserve(limit + 1);

  Ps5TrophyEntry plat;
  plat.id = 0;
  plat.grade = 'P';
  plat.hidden = false;
  plat.api_name = "__PLATINUM__";
  plat.name = "All Achievements";
  plat.detail = "Unlock every achievement.";
  out.push_back(std::move(plat));

  bool all_unlocked = true;
  std::int64_t max_ts = 0;
  for (std::size_t i = 0; i < limit; ++i) {
    const auto& s = schema[i];
    Ps5TrophyEntry e;
    e.id = static_cast<int>(i + 1);
    e.api_name = s.api_name;
    e.name = s.display_name.empty() ? s.api_name : s.display_name;
    e.detail = s.description.empty() ? e.name : s.description;
    e.hidden = s.hidden;
    e.icon_url = s.icon_url;
    e.global_percent = s.global_percent;
    if (s.global_percent < 8.0) {
      e.grade = 'G';
    } else if (s.global_percent < 22.0) {
      e.grade = 'S';
    } else {
      e.grade = 'B';
    }
    const auto it = unlocked_unix_by_api.find(s.api_name);
    if (it != unlocked_unix_by_api.end() && it->second > 0) {
      e.unlocked = true;
      e.unlock_time = it->second;
      if (it->second > max_ts) max_ts = it->second;
    } else {
      all_unlocked = false;
    }
    out.push_back(std::move(e));
  }

  if (all_unlocked && max_ts > 0) {
    out[0].unlocked = true;
    out[0].unlock_time = max_ts + 1;
  }
  return out;
}

std::optional<Ps5T2pdIdentity> ExtractT2pdIdentity(const std::vector<std::uint8_t>& trptitle_dat) {
  if (!VerifyTrpTitleDat(trptitle_dat)) return std::nullopt;
  std::vector<std::uint8_t> stream(trptitle_dat.begin(), trptitle_dat.begin() + kT2pdHeadSize);
  for (std::size_t o = kT2pdHeadSize; o + kT2pdStride <= trptitle_dat.size(); o += kT2pdStride) {
    stream.insert(stream.end(), trptitle_dat.begin() + static_cast<std::ptrdiff_t>(o),
                  trptitle_dat.begin() + static_cast<std::ptrdiff_t>(o + kT2pdChunkSize));
  }
  if (stream.size() < 0x40 + 0x260 + 0xB0) return std::nullopt;
  const std::uint8_t* t2td = stream.data() + 0x40;
  if (std::memcmp(t2td, "T2TD", 4) != 0) return std::nullopt;

  Ps5T2pdIdentity id;
  std::memcpy(id.account_id.data(), t2td + 0x1A0 + 0x20, 8);
  std::memcpy(id.user_id.data(), t2td + 0x1A0 + 0x28, 4);
  std::memcpy(id.unk_id.data(), t2td + 0x1A0 + 0x30, 16);
  std::memcpy(id.sec3_blob.data(), t2td + 0x250 + 0x10 + 0x10, 160);
  return id;
}

std::map<int, std::int64_t> ExtractEarnedFromTrpTitleDat(const std::vector<std::uint8_t>& trptitle_dat) {
  std::map<int, std::int64_t> out;
  if (!VerifyTrpTitleDat(trptitle_dat)) return out;
  std::vector<std::uint8_t> stream(trptitle_dat.begin(), trptitle_dat.begin() + kT2pdHeadSize);
  for (std::size_t o = kT2pdHeadSize; o + kT2pdStride <= trptitle_dat.size(); o += kT2pdStride) {
    stream.insert(stream.end(), trptitle_dat.begin() + static_cast<std::ptrdiff_t>(o),
                  trptitle_dat.begin() + static_cast<std::ptrdiff_t>(o + kT2pdChunkSize));
  }
  auto be32 = [](const std::uint8_t* p) -> std::uint32_t {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
  };
  auto be64 = [&](const std::uint8_t* p) -> std::uint64_t {
    return (static_cast<std::uint64_t>(be32(p)) << 32) | be32(p + 4);
  };
  for (std::size_t o = 0x1C0; o + 0x60 <= stream.size(); o += 16) {
    if (be32(stream.data() + o) == 0x800u && be32(stream.data() + o + 4) == 0x50u) {
      const std::uint32_t id = be32(stream.data() + o + 0x10);
      const std::uint32_t flags = be32(stream.data() + o + 0x14);
      const std::uint64_t ticks = be64(stream.data() + o + 0x20);
      if (id < kMaxTrophies && (flags & 1u) != 0u && ticks > 62135596800000000ULL) {
        out[static_cast<int>(id)] = static_cast<std::int64_t>(ticks / 1000000ULL) - 62135596800LL;
      }
    }
  }
  return out;
}

std::map<std::string, std::int64_t> ParseSteamCommunityUnlocksHtml(std::string_view html) {
  std::map<std::string, std::int64_t> out;
  const auto tag = html.find("id=\"valve-ssr-data\"");
  if (tag == std::string_view::npos) return out;
  const auto body_start = html.find('>', tag);
  if (body_start == std::string_view::npos) return out;
  const auto body_end = html.find("</script>", body_start);
  if (body_end == std::string_view::npos || body_end <= body_start) return out;

  // Unescape double-encoded \" -> " inside the queryData JSON blob so simple scans work cleanly.
  std::string text;
  text.reserve(body_end - body_start);
  for (std::size_t i = body_start + 1; i < body_end; ++i) {
    if (html[i] == '\\' && i + 1 < body_end && (html[i + 1] == '"' || html[i + 1] == '\\')) {
      text.push_back(html[++i]);
    } else {
      text.push_back(html[i]);
    }
  }

  // Pass 1: map internal_key -> api_name from schema group objects.
  std::map<std::int64_t, std::string> key_to_api;
  std::size_t pos = 0;
  while ((pos = text.find("\"internal_key\":", pos)) != std::string::npos) {
    std::size_t p = pos + 15;
    std::int64_t ikey = 0;
    bool has_num = false;
    while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
      ikey = ikey * 10 + (text[p++] - '0');
      has_num = true;
    }
    const std::size_t win_end = std::min<std::size_t>(text.size(), pos + 320);
    const std::string_view win(text.data() + pos, win_end - pos);
    const auto api_pos = win.find("\"api_name\":\"");
    if (has_num && api_pos != std::string_view::npos) {
      const std::size_t s = api_pos + 12;
      const auto e = win.find('"', s);
      if (e != std::string_view::npos && e > s) {
        key_to_api[ikey] = std::string(win.substr(s, e - s));
      }
    }
    pos = p;
  }

  // Pass 2: collect internal_key -> unlock_time where "unlocked":true.
  std::map<std::int64_t, std::int64_t> key_to_ts;
  pos = 0;
  while ((pos = text.find("\"internal_key\":", pos)) != std::string::npos) {
    std::size_t p = pos + 15;
    std::int64_t ikey = 0;
    bool has_num = false;
    while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
      ikey = ikey * 10 + (text[p++] - '0');
      has_num = true;
    }
    const std::size_t win_end = std::min<std::size_t>(text.size(), pos + 140);
    const std::string_view win(text.data() + pos, win_end - pos);
    if (has_num && win.find("\"unlocked\":true") != std::string_view::npos) {
      std::int64_t ts = 1;
      const auto tp = win.find("\"unlock_time\":");
      if (tp != std::string_view::npos) {
        std::size_t q = tp + 14;
        std::int64_t parsed = 0;
        while (q < win.size() && win[q] >= '0' && win[q] <= '9') parsed = parsed * 10 + (win[q++] - '0');
        if (parsed > 0) ts = parsed;
      }
      key_to_ts[ikey] = ts;
    }
    pos = p;
  }

  for (const auto& [ikey, ts] : key_to_ts) {
    const auto it = key_to_api.find(ikey);
    if (it != key_to_api.end()) out[it->second] = ts;
  }
  return out;
}

std::map<std::string, std::int64_t> ReadOfflineGbeUnlocks(const std::filesystem::path& prefix,
                                                          std::uint32_t app_id) {
  std::map<std::string, std::int64_t> out;
  if (prefix.empty() || app_id == 0) return out;
  const std::filesystem::path candidates[] = {
      prefix / "drive_c" / "Program Files (x86)" / "Steam" / "userdata" / "0" / std::to_string(app_id) /
          "achievements.json",
      prefix / "drive_c" / "users" / "prospero" / "AppData" / "Roaming" / "GSE Saves" / std::to_string(app_id) /
          "achievements.json",
  };
  for (const auto& p : candidates) {
    const auto raw = ReadLocalFile(p, 2u * 1024u * 1024u);
    if (!raw || raw->empty()) continue;
    const std::string_view text(reinterpret_cast<const char*>(raw->data()), raw->size());
    std::size_t pos = 0;
    while (pos < text.size()) {
      const auto q1 = text.find('"', pos);
      if (q1 == std::string_view::npos) break;
      const auto q2 = text.find('"', q1 + 1);
      if (q2 == std::string_view::npos) break;
      const std::string_view key = text.substr(q1 + 1, q2 - q1 - 1);
      const auto colon = text.find(':', q2 + 1);
      if (colon == std::string_view::npos) break;
      std::size_t v = colon + 1;
      while (v < text.size() && (text[v] == ' ' || text[v] == '\t' || text[v] == '\r' || text[v] == '\n')) ++v;
      if (v < text.size() && text[v] == '{') {
        const auto close = text.find('}', v);
        if (close == std::string_view::npos) break;
        const std::string_view obj = text.substr(v, close - v + 1);
        if (obj.find("\"earned\"") != std::string_view::npos &&
            (obj.find("true") != std::string_view::npos || obj.find(": 1") != std::string_view::npos ||
             obj.find(":1") != std::string_view::npos)) {
          std::int64_t ts = 1;
          const auto ep = obj.find("\"earned_time\"");
          if (ep != std::string_view::npos) {
            const auto ec = obj.find(':', ep);
            if (ec != std::string_view::npos) {
              std::size_t q = ec + 1;
              while (q < obj.size() && (obj[q] == ' ' || obj[q] == '\t')) ++q;
              std::int64_t parsed = 0;
              while (q < obj.size() && obj[q] >= '0' && obj[q] <= '9') parsed = parsed * 10 + (obj[q++] - '0');
              if (parsed > 0) ts = parsed;
            }
          }
          if (!key.empty()) out[std::string(key)] = ts;
        }
        pos = close + 1;
      } else {
        pos = q2 + 1;
      }
    }
  }
  return out;
}

std::vector<std::uint8_t> BuildTrophyUcp(
    std::string_view npwr_id,
    std::string_view game_name,
    const std::vector<Ps5TrophyEntry>& trophies,
    const std::vector<std::uint8_t>& game_icon_png,
    const std::map<int, std::vector<std::uint8_t>>& badge_pngs,
    std::array<std::uint8_t, 20>* out_sha1) {
  std::string tropconf =
      "{\"schemaVersion\":\"1.00\",\"trophyDefinitionRevision\":1,\"platform\":[\"PS5\"],"
      "\"trophyNpCommId\":\"" +
      JsonEscape(npwr_id) + "\",\"udsNpCommId\":\"" + JsonEscape(npwr_id) +
      "\",\"trophySetVersion\":\"1.0\",\"defaultLanguage\":\"en-US\","
      "\"languages\":[\"en-US\",\"pt-BR\"],\"trophies\":[";

  std::string tropmeta =
      "{\"schemaVersion\":\"0.90\",\"trophyDefinitionRevision\":1,\"trophySetVersion\":\"1.0\","
      "\"trophyNpCommId\":\"" +
      JsonEscape(npwr_id) + "\",\"metadata\":{\"titleMetadata\":{\"name\":\"" + JsonEscape(game_name) +
      "\"},\"trophyMetadata\":[";

  for (std::size_t i = 0; i < trophies.size(); ++i) {
    const auto& t = trophies[i];
    char idbuf[8];
    std::snprintf(idbuf, sizeof(idbuf), "%04d", t.id);
    if (i > 0) {
      tropconf.push_back(',');
      tropmeta.push_back(',');
    }
    tropconf += "{\"id\":\"";
    tropconf += idbuf;
    tropconf += "\",\"hidden\":";
    tropconf += t.hidden ? "true" : "false";
    tropconf += ",\"grade\":\"";
    tropconf.push_back(t.grade);
    tropconf += "\",\"hasReward\":false";
    if (t.id > 0) {
      tropconf += ",\"platinumTrophyId\":\"0000\",\"unlockCondition\":{\"udsStatId\":\"" +
                  std::to_string(100 + t.id) +
                  "\",\"comparator\":\"ge\",\"targetValue\":\"1\",\"progressive\":false,"
                  "\"locations\":[{\"unlockType\":\"client\",\"platform\":[\"PS5\"]}]}";
    }
    tropconf.push_back('}');

    tropmeta += "{\"id\":\"";
    tropmeta += idbuf;
    tropmeta += "\",\"name\":\"" + JsonEscape(t.name) + "\",\"detail\":\"" + JsonEscape(t.detail) + "\"}";
  }
  tropconf += "]}";
  tropmeta += "]}}";

  std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
  files.emplace_back("icon0_en-US.png", game_icon_png);
  for (const auto& t : trophies) {
    char fname[32];
    std::snprintf(fname, sizeof(fname), "trop%04d.png", t.id);
    const auto it = badge_pngs.find(t.id);
    files.emplace_back(fname, (it != badge_pngs.end() && !it->second.empty()) ? it->second : game_icon_png);
  }
  files.emplace_back("tropconf.json", std::vector<std::uint8_t>(tropconf.begin(), tropconf.end()));
  const std::vector<std::uint8_t> meta_bytes(tropmeta.begin(), tropmeta.end());
  files.emplace_back("tropmeta_en-US.json", meta_bytes);
  files.emplace_back("tropmeta_pt-BR.json", meta_bytes);

  constexpr std::size_t kHeaderSize = 0x60;
  constexpr std::size_t kEntrySize = 0x40;
  const std::size_t data_start = kHeaderSize + files.size() * kEntrySize;
  std::size_t cur_off = (data_start + 15u) & ~std::size_t{15u};

  std::vector<std::uint8_t> toc;
  toc.reserve(files.size() * kEntrySize);
  std::vector<std::uint8_t> blobs(cur_off - data_start, 0);

  for (const auto& [name, payload] : files) {
    std::uint8_t entry[kEntrySize]{};
    const std::size_t copy_n = std::min<std::size_t>(name.size(), 31);
    std::memcpy(entry, name.data(), copy_n);
    PutBe64(entry + 32, static_cast<std::uint64_t>(cur_off));
    PutBe64(entry + 40, static_cast<std::uint64_t>(payload.size()));
    toc.insert(toc.end(), entry, entry + kEntrySize);

    blobs.insert(blobs.end(), payload.begin(), payload.end());
    const std::size_t aligned = (payload.size() + 15u) & ~std::size_t{15u};
    blobs.insert(blobs.end(), aligned - payload.size(), 0);
    cur_off += aligned;
  }

  const std::size_t total_size = kHeaderSize + toc.size() + blobs.size();
  std::vector<std::uint8_t> ucp(kHeaderSize, 0);
  PutBe32(ucp.data() + 0x00, 0xB228C60Au);
  PutBe32(ucp.data() + 0x04, 1u);
  PutBe64(ucp.data() + 0x08, static_cast<std::uint64_t>(total_size));
  PutBe32(ucp.data() + 0x10, static_cast<std::uint32_t>(files.size()));
  PutBe32(ucp.data() + 0x14, static_cast<std::uint32_t>(kEntrySize));
  PutBe32(ucp.data() + 0x18, 0u);
  ucp.insert(ucp.end(), toc.begin(), toc.end());
  ucp.insert(ucp.end(), blobs.begin(), blobs.end());

  const auto sha1 = Sha1(ucp.data(), ucp.size());
  std::memcpy(ucp.data() + 0x1C, sha1.data(), 20);
  if (out_sha1) *out_sha1 = sha1;
  return ucp;
}

std::vector<std::uint8_t> BuildTrpTitleDat(
    std::string_view npwr_id,
    const std::array<std::uint8_t, 20>& ucp_sha1,
    const std::vector<Ps5TrophyEntry>& trophies,
    const Ps5T2pdIdentity& identity,
    std::int64_t now_unix_seconds) {
  if (now_unix_seconds <= 0) now_unix_seconds = static_cast<std::int64_t>(std::time(nullptr));
  const std::uint64_t now_ticks = UnixToTicks(now_unix_seconds);

  std::uint64_t first_ticks = 0;
  std::uint64_t last_ticks = 0;
  std::vector<int> all_ids, hid_ids, nonhid_ids, p_ids, g_ids, s_ids, b_ids, earned_ids, non_plat_ids;
  for (const auto& t : trophies) {
    all_ids.push_back(t.id);
    if (t.hidden) hid_ids.push_back(t.id);
    else if (t.id > 0) nonhid_ids.push_back(t.id);
    if (t.id > 0) non_plat_ids.push_back(t.id);
    if (t.grade == 'P') p_ids.push_back(t.id);
    else if (t.grade == 'G') g_ids.push_back(t.id);
    else if (t.grade == 'S') s_ids.push_back(t.id);
    else b_ids.push_back(t.id);
    if (t.unlocked) {
      earned_ids.push_back(t.id);
      const std::uint64_t tk = UnixToTicks(t.unlock_time > 0 ? t.unlock_time : now_unix_seconds);
      if (first_ticks == 0 || tk < first_ticks) first_ticks = tk;
      if (tk > last_ticks) last_ticks = tk;
    }
  }
  if (first_ticks == 0) first_ticks = now_ticks;
  if (last_ticks == 0) last_ticks = now_ticks;

  // sec[0] 0x1 (0x30)
  std::vector<std::uint8_t> b1(0x30, 0);
  PutBe32(b1.data() + 0, 0x00010005u);
  PutBe32(b1.data() + 4, 0x00010000u);

  // sec[1] 0x2 (0x60)
  std::vector<std::uint8_t> b2(0x60, 0);
  PutBe64(b2.data() + 0x08, first_ticks);
  PutBe64(b2.data() + 0x10, last_ticks);
  PutBe64(b2.data() + 0x18, last_ticks);
  std::memcpy(b2.data() + 0x20, identity.account_id.data(), 8);
  std::memcpy(b2.data() + 0x28, identity.user_id.data(), 4);
  std::memcpy(b2.data() + 0x30, identity.unk_id.data(), 16);

  // sec[2] 0x100 (0x40)
  std::vector<std::uint8_t> b100(0x40, 0);
  std::memcpy(b100.data(), ucp_sha1.data(), 20);

  // sec[3] 0x300 (0x480)
  std::vector<std::uint8_t> b300(0x480, 0);
  const std::size_t npwr_n = std::min<std::size_t>(npwr_id.size(), 15);
  std::memcpy(b300.data() + 0x00, npwr_id.data(), npwr_n);
  std::memcpy(b300.data() + 0x10, identity.sec3_blob.data(), 160);
  std::memcpy(b300.data() + 0xB0, npwr_id.data(), npwr_n);
  PutBe32(b300.data() + 0xD0, 0x00010000u);
  PutBe32(b300.data() + 0xD4, 0x00010000u);
  PutBe32(b300.data() + 0xD8, 1u);
  PutBe32(b300.data() + 0xE0, 0x00010001u);
  PutBe32(b300.data() + 0xE4, 0x00000212u);
  SetBitmapBits(b300.data() + 0xF0, 128, all_ids);
  SetBitmapBits(b300.data() + 0x170, 128, hid_ids);
  SetBitmapBits(b300.data() + 0x1F0, 128, p_ids);
  SetBitmapBits(b300.data() + 0x270, 128, g_ids);
  SetBitmapBits(b300.data() + 0x2F0, 128, s_ids);
  SetBitmapBits(b300.data() + 0x370, 128, b_ids);
  SetBitmapBits(b300.data() + 0x3F0, 128, nonhid_ids);

  // sec[4] 0x400 (0x90)
  std::vector<std::uint8_t> b400(0x90, 0);
  SetBitmapBits(b400.data() + 0x10, 128, all_ids);

  // sec[5] 0x500 (0xC0 * n)
  static constexpr std::uint8_t kTrailer[16] = {0x55, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 1};
  std::vector<std::uint8_t> sec5;
  for (const auto& t : trophies) {
    std::vector<std::uint8_t> b500(0xC0, 0);
    const std::uint32_t gnum = (t.grade == 'P') ? 1u : (t.grade == 'G') ? 2u : (t.grade == 'S') ? 3u : 4u;
    PutBe32(b500.data() + 0x00, static_cast<std::uint32_t>(t.id));
    PutBe32(b500.data() + 0x04, gnum);
    PutBe32(b500.data() + 0x08, t.hidden ? 1u : 0u);
    if (t.id == 0) {
      PutBe32(b500.data() + 0x10, 0xFFFFFFFFu);
      PutBe32(b500.data() + 0x14, 0xFFFFFFFFu);
      SetBitmapBits(b500.data() + 0x40, 128, non_plat_ids);
    } else {
      PutBe32(b500.data() + 0x10, 0u);
      PutBe32(b500.data() + 0x14, 0xFFFFFFFFu);
      PutBe32(b500.data() + 0x20, 6u);
      PutBe32(b500.data() + 0x24, 4u);
      PutBe32(b500.data() + 0x28, 2u);
      std::memcpy(b500.data() + 0x30, kTrailer, 16);
    }
    const auto rec = WrapT2tdRecord(0x500u, b500);
    sec5.insert(sec5.end(), rec.begin(), rec.end());
  }

  // sec[6] 0x600 (0x1F0)
  std::vector<std::uint8_t> b600(0x1F0, 0);
  PutBe64(b600.data() + 0x00, static_cast<std::uint64_t>(earned_ids.size() + 1));
  PutBe64(b600.data() + 0x10, first_ticks);
  PutBe64(b600.data() + 0x18, first_ticks);
  PutBe64(b600.data() + 0x20, last_ticks);
  PutBe64(b600.data() + 0x28, last_ticks);
  PutBe64(b600.data() + 0x30, last_ticks);
  PutBe64(b600.data() + 0x40, last_ticks);
  PutBe64(b600.data() + 0x48, last_ticks);
  PutBe64(b600.data() + 0x50, last_ticks);
  PutBe64(b600.data() + 0x60, last_ticks);
  SetBitmapBits(b600.data() + 0x70, 16, earned_ids);
  SetBitmapBits(b600.data() + 0x170, 16, earned_ids);

  // sec[7] 0x700 (0xB0)
  std::vector<std::uint8_t> b700(0xB0, 0);
  PutBe64(b700.data() + 0x10, last_ticks);
  SetBitmapBits(b700.data() + 0x30, 16, earned_ids);

  // sec[8] 0x800 (0x50 * n)
  std::vector<std::uint8_t> sec8;
  for (const auto& t : trophies) {
    std::vector<std::uint8_t> b800(0x50, 0);
    PutBe32(b800.data() + 0x00, static_cast<std::uint32_t>(t.id));
    if (t.unlocked) {
      const std::uint64_t when = UnixToTicks(t.unlock_time > 0 ? t.unlock_time : now_unix_seconds);
      PutBe32(b800.data() + 0x04, 0x11u);
      PutBe32(b800.data() + 0x08, 0x2000u);
      PutBe64(b800.data() + 0x10, when);
      PutBe64(b800.data() + 0x20, when);
      std::memcpy(b800.data() + 0x30, kTrailer, 16);
    }
    const auto rec = WrapT2tdRecord(0x800u, b800);
    sec8.insert(sec8.end(), rec.begin(), rec.end());
  }

  struct Section {
    std::uint32_t kind;
    std::uint32_t rsize;
    std::uint32_t num;
    std::vector<std::uint8_t> blob;
  };
  std::vector<Section> sections = {
      {0x0001u, 0x030u, 1u, WrapT2tdRecord(0x0001u, b1)},
      {0x0002u, 0x060u, 1u, WrapT2tdRecord(0x0002u, b2)},
      {0x0100u, 0x040u, 1u, WrapT2tdRecord(0x0100u, b100)},
      {0x0300u, 0x480u, 1u, WrapT2tdRecord(0x0300u, b300)},
      {0x0400u, 0x090u, 1u, WrapT2tdRecord(0x0400u, b400)},
      {0x0500u, 0x0C0u, static_cast<std::uint32_t>(trophies.size()), std::move(sec5)},
      {0x0600u, 0x1F0u, 1u, WrapT2tdRecord(0x0600u, b600)},
      {0x0700u, 0x0B0u, 1u, WrapT2tdRecord(0x0700u, b700)},
      {0x0800u, 0x050u, static_cast<std::uint32_t>(trophies.size()), std::move(sec8)},
  };

  std::vector<std::uint8_t> t2td(0x30 + sections.size() * 0x20, 0);
  std::memcpy(t2td.data(), "T2TD", 4);
  PutBe32(t2td.data() + 4, 0x00010000u);
  PutBe32(t2td.data() + 8, static_cast<std::uint32_t>(sections.size()));

  std::size_t cur = t2td.size();
  std::vector<std::uint8_t> body;
  for (std::size_t i = 0; i < sections.size(); ++i) {
    std::uint8_t* row = t2td.data() + 0x30 + i * 0x20;
    PutBe32(row + 0, sections[i].kind);
    PutBe32(row + 4, sections[i].rsize);
    PutBe32(row + 8, 1u);
    PutBe32(row + 12, sections[i].num);
    PutBe64(row + 16, static_cast<std::uint64_t>(cur));
    body.insert(body.end(), sections[i].blob.begin(), sections[i].blob.end());
    cur += sections[i].blob.size();
  }
  t2td.insert(t2td.end(), body.begin(), body.end());
  const std::size_t blocks = (t2td.size() + kT2pdChunkSize - 1) / kT2pdChunkSize;
  t2td.resize(blocks * kT2pdChunkSize, 0);

  std::vector<std::uint8_t> out(kT2pdHeadSize, 0);
  std::memcpy(out.data(), "T2PD", 4);
  PutBe32(out.data() + 4, 0x00010000u);
  PutBe64(out.data() + 8, static_cast<std::uint64_t>(kT2pdStride));
  PutBe64(out.data() + 0x20, static_cast<std::uint64_t>(blocks));
  out.reserve(kT2pdHeadSize + blocks * kT2pdStride);

  for (std::size_t b = 0; b < blocks; ++b) {
    const std::uint8_t* chunk = t2td.data() + b * kT2pdChunkSize;
    out.insert(out.end(), chunk, chunk + kT2pdChunkSize);
    bool nonzero = false;
    for (std::size_t i = 0; i < kT2pdChunkSize; ++i) {
      if (chunk[i] != 0) {
        nonzero = true;
        break;
      }
    }
    if (nonzero) {
      const auto h = Sha256Chunk1024(chunk);
      out.insert(out.end(), h.begin(), h.end());
    } else {
      out.insert(out.end(), kT2pdHashSize, 0);
    }
  }
  return out;
}

bool VerifyTrpTitleDat(const std::vector<std::uint8_t>& data) {
  if (data.size() < kT2pdHeadSize + kT2pdStride) return false;
  if (std::memcmp(data.data(), "T2PD", 4) != 0) return false;
  if ((data.size() - kT2pdHeadSize) % kT2pdStride != 0) return false;
  for (std::size_t o = kT2pdHeadSize; o + kT2pdStride <= data.size(); o += kT2pdStride) {
    const std::uint8_t* chunk = data.data() + o;
    bool nonzero = false;
    for (std::size_t i = 0; i < kT2pdChunkSize; ++i) {
      if (chunk[i] != 0) {
        nonzero = true;
        break;
      }
    }
    std::array<std::uint8_t, 32> want{};
    if (nonzero) want = Sha256Chunk1024(chunk);
    if (std::memcmp(want.data(), chunk + kT2pdChunkSize, 32) != 0) return false;
  }
  return true;
}

std::string FormatTrophySyncTsv(std::string_view npwr_id,
                                std::string_view user_uid,
                                const std::vector<Ps5TrophyEntry>& trophies) {
  std::string out;
  if (!npwr_id.empty() || !user_uid.empty()) {
    out += "#npwr=" + SanitizeTsvField(npwr_id) + "\tuid=" + SanitizeTsvField(user_uid) + "\n";
  }
  for (const auto& t : trophies) {
    out += std::to_string(t.id) + "\t" + SanitizeTsvField(t.api_name) + "\t";
    out.push_back(t.grade);
    out += "\t";
    out.push_back(t.unlocked ? '1' : '0');
    out += "\t" + SanitizeTsvField(t.name) + "\n";
  }
  return out;
}

bool WriteTrophySyncTsv(const std::filesystem::path& prefix,
                        std::string_view npwr_id,
                        std::string_view user_uid,
                        const std::vector<Ps5TrophyEntry>& trophies) {
  constexpr const char* kTempName = "trophy-sync.tsv.tmp";
  const auto drive = ManagedDirectory::Open(prefix / "drive_c", DirectoryPolicy::kApprovedTree);
  if (!drive) return false;
  const auto dir = drive->OpenChild("playden", DirectoryPolicy::kApprovedTree, true, 0777);
  if (!dir) return false;
  const std::string tsv = FormatTrophySyncTsv(npwr_id, user_uid, trophies);
  dir->RemoveRegularFile(kTempName);
  const int file = dir->CreateExclusiveFile(kTempName, 0666);
  if (file < 0) return false;
  std::size_t written = 0;
  while (written < tsv.size()) {
    const auto count = ::write(file, tsv.data() + written, tsv.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    written += static_cast<std::size_t>(count);
  }
  bool ok = written == tsv.size() && ::fsync(file) == 0;
  ok = ::close(file) == 0 && ok;
  ok = ok && dir->RenameChild(kTempName, *dir, kTrophySyncTsvFile) && dir->Sync();
  if (!ok) dir->RemoveRegularFile(kTempName);
  return ok;
}

bool UpdateTrophyTrackerDb(const std::filesystem::path& db_path,
                           std::string_view npwr_id,
                           std::string_view title_id,
                           std::string_view game_name,
                           const std::vector<Ps5TrophyEntry>& trophies,
                           std::int64_t now_unix_seconds) {
  if (now_unix_seconds <= 0) now_unix_seconds = static_cast<std::int64_t>(std::time(nullptr));
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK || !db) {
    if (db) sqlite3_close(db);
    return false;
  }

  int p_tot = 0, g_tot = 0, s_tot = 0, b_tot = 0;
  int p_un = 0, g_un = 0, s_un = 0, b_un = 0;
  std::int64_t max_ts = 0;
  for (const auto& t : trophies) {
    if (t.grade == 'P') {
      ++p_tot;
      if (t.unlocked) ++p_un;
    } else if (t.grade == 'G') {
      ++g_tot;
      if (t.unlocked) ++g_un;
    } else if (t.grade == 'S') {
      ++s_tot;
      if (t.unlocked) ++s_un;
    } else {
      ++b_tot;
      if (t.unlocked) ++b_un;
    }
    if (t.unlocked && t.unlock_time > max_ts) max_ts = t.unlock_time;
  }
  const int pts_tot = g_tot * 90 + s_tot * 30 + b_tot * 15;
  const int pts_un = g_un * 90 + s_un * 30 + b_un * 15;
  const int progress = pts_tot > 0 ? (pts_un * 100) / pts_tot : 0;
  const std::string last_iso = FormatUtcIso8601Z(max_ts > 0 ? max_ts : now_unix_seconds);
  const std::string tid_key = "20:" + std::string(npwr_id);
  const std::string icon_uri =
      title_id.empty() ? std::string() : ("/user/app/" + std::string(title_id) + "/sce_sys/icon0.png");

  auto exec_bind = [&](const char* sql, const std::function<void(sqlite3_stmt*)>& binder) -> bool {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    binder(stmt);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
  };

  bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (ok) {
    ok = exec_bind(
        "INSERT OR REPLACE INTO titles "
        "(titleid, platform_set, platinum_num, gold_num, silver_num, bronze_num, has_group, name, icon_uri) "
        "VALUES (?, 0, ?, ?, ?, ?, 0, ?, ?);",
        [&](sqlite3_stmt* s) {
          sqlite3_bind_text(s, 1, tid_key.c_str(), -1, SQLITE_TRANSIENT);
          sqlite3_bind_int(s, 2, p_tot);
          sqlite3_bind_int(s, 3, g_tot);
          sqlite3_bind_int(s, 4, s_tot);
          sqlite3_bind_int(s, 5, b_tot);
          sqlite3_bind_text(s, 6, game_name.data(), static_cast<int>(game_name.size()), SQLITE_TRANSIENT);
          sqlite3_bind_text(s, 7, icon_uri.c_str(), -1, SQLITE_TRANSIENT);
        });
  }
  if (ok) {
    ok = exec_bind(
        "INSERT OR REPLACE INTO title_records "
        "(titleid, unlocked_platinum_num, unlocked_gold_num, unlocked_silver_num, unlocked_bronze_num, progress, time_last_update) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);",
        [&](sqlite3_stmt* s) {
          sqlite3_bind_text(s, 1, tid_key.c_str(), -1, SQLITE_TRANSIENT);
          sqlite3_bind_int(s, 2, p_un);
          sqlite3_bind_int(s, 3, g_un);
          sqlite3_bind_int(s, 4, s_un);
          sqlite3_bind_int(s, 5, b_un);
          sqlite3_bind_int(s, 6, progress);
          sqlite3_bind_text(s, 7, last_iso.c_str(), -1, SQLITE_TRANSIENT);
        });
  }
  if (ok && !title_id.empty()) {
    const std::string np_tid = std::string(title_id) + "_00";
    ok = exec_bind(
        "INSERT OR REPLACE INTO id_bindings (nptitleid, titleid) VALUES (?, ?);",
        [&](sqlite3_stmt* s) {
          sqlite3_bind_text(s, 1, np_tid.c_str(), -1, SQLITE_TRANSIENT);
          sqlite3_bind_text(s, 2, tid_key.c_str(), -1, SQLITE_TRANSIENT);
        });
  }
  if (ok) {
    ok = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
  } else {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
  }
  sqlite3_close(db);
  return ok;
}

Ps5TrophySyncResult SyncSteamGameToPs5(const Ps5TrophySyncRequest& request) {
  Ps5TrophySyncResult res;
  if (request.app_id == 0 || request.schema.empty()) {
    res.detail = "no achievements";
    return res;
  }

  res.npwr_id = NpwrIdForSteamApp(request.app_id);
  std::map<std::string, std::int64_t> merged_unlocks = request.unlocked_unix_by_api;
  if (!request.prefix.empty()) {
    for (const auto& [api, ts] : ReadOfflineGbeUnlocks(request.prefix, request.app_id)) {
      if (merged_unlocks[api] < ts) merged_unlocks[api] = ts;
    }
  }

  // Connect to loopback FTP (127.0.0.1:2121) to discover active PS5 user UID + T2PD identity.
  LoopbackFtp ftp(request.ftp_host, request.ftp_port);
  std::optional<Ps5T2pdIdentity> identity;
  std::optional<std::vector<std::uint8_t>> existing_dat;
  bool ucp_exists = false;
  if (ftp.Connect()) {
    if (const auto users = ftp.Nlst("/user/home")) {
      for (const auto& uid : *users) {
        const auto npwrs = ftp.Nlst("/user/home/" + uid + "/trophy2/nobackup/data");
        if (!npwrs) continue;
        for (const auto& existing : *npwrs) {
          if (existing == res.npwr_id) continue;
          const auto raw = ftp.Retr("/user/home/" + uid + "/trophy2/nobackup/data/" + existing + "/TRPTITLE.DAT");
          if (raw) {
            if (const auto id = ExtractT2pdIdentity(*raw)) {
              identity = id;
              res.user_uid = uid;
              break;
            }
          }
        }
        if (identity) break;
      }
    }
    if (identity && !res.user_uid.empty()) {
      ucp_exists = ftp.Exists("/user/trophy2/nobackup/conf/" + res.npwr_id + "/TROPHY.UCP");
      existing_dat = ftp.Retr("/user/home/" + res.user_uid + "/trophy2/nobackup/data/" + res.npwr_id + "/TRPTITLE.DAT");
    }
  }

  // Preserve any unlocks already recorded in the console's TRPTITLE.DAT.
  std::map<int, std::int64_t> prev_earned;
  if (existing_dat && VerifyTrpTitleDat(*existing_dat)) {
    prev_earned = ExtractEarnedFromTrpTitleDat(*existing_dat);
    const auto base = BuildPs5TrophySet(request.schema, merged_unlocks);
    for (const auto& t : base) {
      const auto it = prev_earned.find(t.id);
      if (it != prev_earned.end() && t.id > 0 && merged_unlocks[t.api_name] < it->second) {
        merged_unlocks[t.api_name] = it->second;
      }
    }
  }

  const auto trophies = BuildPs5TrophySet(request.schema, merged_unlocks);
  res.trophies = trophies;
  if (!request.prefix.empty()) {
    res.tsv_written = WriteTrophySyncTsv(request.prefix, res.npwr_id, res.user_uid, trophies);
  }

  if (!identity || res.user_uid.empty()) {
    res.detail = "local trophy2 FTP unavailable or no reference TRPTITLE.DAT found";
    return res;
  }

  const std::string conf_dir = "/user/trophy2/nobackup/conf/" + res.npwr_id;
  const std::string data_dir = "/user/home/" + res.user_uid + "/trophy2/nobackup/data/" + res.npwr_id;

  // Fast incremental path: UCP + TRPTITLE.DAT already exist and no new unlocks arrived.
  std::size_t new_earned = 0;
  for (const auto& t : trophies) {
    if (t.unlocked && prev_earned.find(t.id) == prev_earned.end()) ++new_earned;
  }
  if (ucp_exists && !request.force_rebuild_ucp && existing_dat && VerifyTrpTitleDat(*existing_dat) &&
      new_earned == 0) {
    res.console_synced = true;
    res.detail = "up-to-date";
    return res;
  }

  std::array<std::uint8_t, 20> ucp_sha1{};
  bool ucp_ok = ucp_exists && !request.force_rebuild_ucp;
  if (ucp_ok && existing_dat && existing_dat->size() > 0x40 + 0x250 + 20) {
    // Reuse existing TROPHY.UCP SHA-1 from sec[2] (0x100) of the existing TRPTITLE.DAT.
    std::vector<std::uint8_t> st(existing_dat->begin(), existing_dat->begin() + kT2pdHeadSize);
    for (std::size_t o = kT2pdHeadSize; o + kT2pdStride <= existing_dat->size(); o += kT2pdStride) {
      st.insert(st.end(), existing_dat->begin() + static_cast<std::ptrdiff_t>(o),
                existing_dat->begin() + static_cast<std::ptrdiff_t>(o + kT2pdChunkSize));
    }
    if (st.size() >= 0x40 + 0x210 + 20) {
      std::memcpy(ucp_sha1.data(), st.data() + 0x40 + 0x210, 20);
    } else {
      ucp_ok = false;
    }
  } else {
    ucp_ok = false;
  }

  if (!ucp_ok) {
    std::vector<std::uint8_t> game_icon;
    if (!request.title_icon_png_path.empty()) {
      if (auto bytes = ReadLocalFile(request.title_icon_png_path)) game_icon = std::move(*bytes);
    }
    if (game_icon.empty()) {
      res.detail = "missing title icon0.png";
      return res;
    }
    std::map<int, std::vector<std::uint8_t>> badges;
    if (request.fetch_bytes) {
      for (const auto& t : trophies) {
        if (t.icon_url.empty()) continue;
        if (auto raw = request.fetch_bytes(t.icon_url)) {
          if (raw->size() >= 8 && std::memcmp(raw->data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
            badges[t.id] = std::move(*raw);
          }
        }
      }
    }
    const auto ucp = BuildTrophyUcp(res.npwr_id, request.game_name, trophies, game_icon, badges, &ucp_sha1);
    ftp.Mkdir(conf_dir);
    ucp_ok = ftp.StorAtomic(conf_dir + "/TROPHY.UCP", ucp);
  }

  const auto dat = BuildTrpTitleDat(res.npwr_id, ucp_sha1, trophies, *identity, request.now_unix_seconds);
  ftp.Mkdir(data_dir);
  const bool dat_ok = ftp.StorAtomic(data_dir + "/TRPTITLE.DAT", dat);

  // Best-effort update of trophy_tracker.db through a temporary file inside the game prefix.
  if (ucp_ok && dat_ok && !request.prefix.empty()) {
    const std::string tracker_remote = "/user/home/" + res.user_uid + "/trophy_ui/trophy_tracker.db";
    if (const auto db_raw = ftp.Retr(tracker_remote)) {
      const auto tmp_db = request.prefix / "drive_c" / "playden" / "trophy_tracker.tmp.db";
      const int fd = open(tmp_db.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
      if (fd >= 0) {
        std::size_t off = 0;
        while (off < db_raw->size()) {
          const ssize_t n = write(fd, db_raw->data() + off, db_raw->size() - off);
          if (n <= 0) break;
          off += static_cast<std::size_t>(n);
        }
        close(fd);
        if (off == db_raw->size() &&
            UpdateTrophyTrackerDb(tmp_db, res.npwr_id, request.title_id, request.game_name, trophies,
                                  request.now_unix_seconds)) {
          if (const auto updated = ReadLocalFile(tmp_db)) {
            (void)ftp.StorAtomic(tracker_remote, *updated);
          }
        }
        unlink(tmp_db.c_str());
      }
    }
  }

  res.console_synced = ucp_ok && dat_ok;
  res.detail = res.console_synced ? "synced" : "ftp upload failed";
  return res;
}

std::vector<Ps5TrophyEntry> LoadCachedTrophiesForPrefix(const std::filesystem::path& prefix,
                                                        std::uint32_t app_id) {
  std::vector<Ps5TrophyEntry> out;
  if (prefix.empty() || app_id == 0) return out;
  const auto playden_dir = prefix / "drive_c" / "playden";
  struct MetaRow {
    std::string title;
    std::string detail;
    std::string icon_url;
  };
  std::map<std::string, MetaRow> meta_by_api;
  if (const auto meta_raw = ReadLocalFile(playden_dir / kAchievementMetaFile)) {
    std::string_view sv(reinterpret_cast<const char*>(meta_raw->data()), meta_raw->size());
    std::size_t pos = 0;
    while (pos < sv.size()) {
      std::size_t nl = sv.find('\n', pos);
      if (nl == std::string_view::npos) nl = sv.size();
      std::string_view line = sv.substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      pos = nl < sv.size() ? nl + 1 : sv.size();
      if (line.empty()) continue;
      const std::size_t t1 = line.find('\t');
      if (t1 == std::string_view::npos) continue;
      const std::size_t t2 = line.find('\t', t1 + 1);
      const std::size_t t3 = t2 == std::string_view::npos ? std::string_view::npos : line.find('\t', t2 + 1);
      std::string api(line.substr(0, t1));
      MetaRow row;
      if (t2 == std::string_view::npos) {
        row.title.assign(line.substr(t1 + 1));
      } else {
        row.title.assign(line.substr(t1 + 1, t2 - t1 - 1));
        if (t3 == std::string_view::npos) {
          row.detail.assign(line.substr(t2 + 1));
        } else {
          row.detail.assign(line.substr(t2 + 1, t3 - t2 - 1));
          row.icon_url.assign(line.substr(t3 + 1));
        }
      }
      meta_by_api[std::move(api)] = std::move(row);
    }
  }

  const auto offline_unlocks = ReadOfflineGbeUnlocks(prefix, app_id);
  if (const auto tsv_raw = ReadLocalFile(playden_dir / kTrophySyncTsvFile)) {
    std::string_view sv(reinterpret_cast<const char*>(tsv_raw->data()), tsv_raw->size());
    std::size_t pos = 0;
    while (pos < sv.size()) {
      std::size_t nl = sv.find('\n', pos);
      if (nl == std::string_view::npos) nl = sv.size();
      std::string_view line = sv.substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      pos = nl < sv.size() ? nl + 1 : sv.size();
      if (line.empty() || line[0] == '#') continue;
      // Format: <id>\t<api_name>\t<grade>\t<earned>\t<title>
      const std::size_t t1 = line.find('\t');
      if (t1 == std::string_view::npos) continue;
      const std::size_t t2 = line.find('\t', t1 + 1);
      if (t2 == std::string_view::npos) continue;
      const std::size_t t3 = line.find('\t', t2 + 1);
      if (t3 == std::string_view::npos) continue;
      const std::size_t t4 = line.find('\t', t3 + 1);
      if (t4 == std::string_view::npos) continue;
      Ps5TrophyEntry e;
      e.id = std::atoi(std::string(line.substr(0, t1)).c_str());
      e.api_name.assign(line.substr(t1 + 1, t2 - t1 - 1));
      const std::string_view g = line.substr(t2 + 1, t3 - t2 - 1);
      e.grade = g.empty() ? 'B' : g[0];
      e.unlocked = (line.substr(t3 + 1, t4 - t3 - 1) == "1");
      e.name.assign(line.substr(t4 + 1));
      if (const auto mit = meta_by_api.find(e.api_name); mit != meta_by_api.end()) {
        if (!mit->second.title.empty()) e.name = mit->second.title;
        e.detail = mit->second.detail;
        e.icon_url = mit->second.icon_url;
      } else if (e.id == 0) {
        e.detail = "Unlock every achievement.";
      }
      if (!e.unlocked) {
        if (const auto uit = offline_unlocks.find(e.api_name); uit != offline_unlocks.end() && uit->second > 0) {
          e.unlocked = true;
          e.unlock_time = uit->second;
        }
      }
      out.push_back(std::move(e));
    }
    // Keep Platinum in sync if all non-platinum entries are unlocked.
    if (out.size() > 1 && out[0].id == 0 && !out[0].unlocked) {
      bool all = true;
      for (std::size_t i = 1; i < out.size(); ++i) {
        if (!out[i].unlocked) { all = false; break; }
      }
      if (all) out[0].unlocked = true;
    }
    return out;
  }

  // No trophy-sync.tsv yet, but achievements-meta.tsv exists.
  if (!meta_by_api.empty()) {
    std::vector<AchievementSchemaEntry> schema;
    schema.reserve(meta_by_api.size());
    for (const auto& [api, row] : meta_by_api) {
      AchievementSchemaEntry s;
      s.api_name = api;
      s.display_name = row.title;
      s.description = row.detail;
      s.icon_url = row.icon_url;
      schema.push_back(std::move(s));
    }
    out = BuildPs5TrophySet(schema, offline_unlocks);
  }
  return out;
}

}  // namespace playden::runtime
