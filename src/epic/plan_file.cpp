// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/plan_file.h"

#include "epic/path_rules.h"

#include <charconv>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::epic {
namespace {

std::string DigestHex(const Sha1Digest& d) { return HexLower(d.data(), d.size()); }

bool ParseSha1Digest(std::string_view hex, Sha1Digest* out) {
  if (!IsSha1Hex(hex)) return false;
  Bytes raw;
  if (!HexDecode(hex, &raw) || raw.size() != out->size()) return false;
  std::memcpy(out->data(), raw.data(), out->size());
  return true;
}

bool HasTabOrControl(std::string_view s) {
  for (const char c : s) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20u || u == 0x7fu) return true;
  }
  return false;
}

bool ParseU64(std::string_view s, std::uint64_t* out) {
  if (s.empty() || s.front() < '0' || s.front() > '9') return false;
  std::uint64_t v = 0;
  const auto res = std::from_chars(s.data(), s.data() + s.size(), v);
  if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) return false;
  *out = v;
  return true;
}

bool ParseU32(std::string_view s, std::uint32_t* out) {
  std::uint64_t v = 0;
  if (!ParseU64(s, &v) || v > 0xFFFFFFFFull) return false;
  *out = static_cast<std::uint32_t>(v);
  return true;
}

std::vector<std::string_view> SplitTabs(std::string_view line) {
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  for (std::size_t i = 0; i <= line.size(); ++i) {
    if (i == line.size() || line[i] == '\t') {
      parts.push_back(line.substr(start, i - start));
      start = i + 1;
    }
  }
  return parts;
}

class HeapLineReader {
 public:
  explicit HeapLineReader(const std::string& path)
      : fp_(std::fopen(path.c_str(), "rb")), buf_(std::make_unique<char[]>(kMaxPlanLineBytes + 2)) {}
  ~HeapLineReader() {
    if (fp_) std::fclose(fp_);
  }
  bool open() const { return fp_ != nullptr; }
  bool failed() const { return fp_ && std::ferror(fp_) != 0; }

  bool Next(std::string* out, bool* complete) {
    out->clear();
    *complete = false;
    if (!fp_) return false;
    if (!std::fgets(buf_.get(), static_cast<int>(kMaxPlanLineBytes + 2), fp_)) return false;
    std::size_t len = std::strlen(buf_.get());
    if (len > 0 && buf_[len - 1] == '\n') {
      *complete = true;
      --len;
      if (len > 0 && buf_[len - 1] == '\r') --len;
    } else if (len > kMaxPlanLineBytes) {
      int ch = 0;
      while ((ch = std::fgetc(fp_)) != EOF && ch != '\n') {}
      *complete = false;
    }
    out->assign(buf_.get(), len);
    return true;
  }

 private:
  std::FILE* fp_ = nullptr;
  std::unique_ptr<char[]> buf_;
};

bool WriteAllFd(int fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = ::write(fd, data.data(), data.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    data.remove_prefix(static_cast<std::size_t>(n));
  }
  return true;
}

}  // namespace

bool SyncParentDir(const std::string& file_path) {
  const auto slash = file_path.rfind('/');
  if (slash == std::string::npos || slash == 0) return true;
  const std::string dir = file_path.substr(0, slash);
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0;
  ::close(fd);
  return ok;
}

PlanLayout InstallLayout(const std::string& root) {
  PlanLayout l;
  l.plan = root + "/.playden-epic/plan";
  l.plan_tmp = root + "/.playden-epic/plan.tmp";
  l.manifest_dir = root + "/.playden-epic/manifests";
  l.file_list = root + "/.playden-files";
  l.journal = root + "/.playden-download/epic-journal";
  return l;
}

PlanLayout UpdateLayout(const std::string& root) {
  PlanLayout l;
  l.plan = root + "/.playden-update/epic/plan";
  l.plan_tmp = root + "/.playden-update/epic/plan.tmp";
  l.manifest_dir = root + "/.playden-update/epic/manifests";
  l.file_list = root + "/.playden-update/files";
  l.journal = root + "/.playden-update/epic-journal";
  return l;
}

std::string FormatHeaderLine(const PlanHeader& h) {
  std::string out = "epic-plan\tv" + std::to_string(kPlanVersion) + "\t";
  out += h.build_version;
  out.push_back('\t');
  out += h.manifest_sha1;
  out.push_back('\t');
  out += h.app_name;
  out.push_back('\t');
  out += h.namespace_id;
  out.push_back('\t');
  out += h.catalog_item_id;
  out.push_back('\t');
  out += std::to_string(h.total_install_bytes);
  out.push_back('\t');
  out += std::to_string(h.total_download_bytes);
  out.push_back('\n');
  return out;
}

static bool ParseHex64(std::string_view text, std::uint64_t* out) {
  if (text.size() != 16) return false;
  std::uint64_t value = 0;
  for (const char c : text) {
    const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (digit < 0) return false;
    value = (value << 4) | static_cast<std::uint64_t>(digit);
  }
  *out = value;
  return true;
}

bool ParseHeaderLine(std::string_view line, PlanHeader* out) {
  if (!out || HasTabOrControl(std::string_view{}) || line.empty()) return false;
  const auto f = SplitTabs(line);
  if (f.size() != 9 || f[0] != "epic-plan" || f[1] != "v" + std::to_string(kPlanVersion)) return false;
  for (const auto seg : f) {
    if (HasTabOrControl(seg)) return false;
  }
  Sha1Digest dummy{};
  if (f[2].empty() || !ParseSha1Digest(f[3], &dummy) || f[4].empty() || f[5].empty() || !IsCatalogItemId(f[6])) {
    return false;
  }
  std::uint64_t inst = 0, dl = 0;
  if (!ParseU64(f[7], &inst) || !ParseU64(f[8], &dl)) return false;

  out->version = kPlanVersion;
  out->dlc.clear();
  out->build_version = std::string(f[2]);
  out->manifest_sha1 = std::string(f[3]);
  out->app_name = std::string(f[4]);
  out->namespace_id = std::string(f[5]);
  out->catalog_item_id = std::string(f[6]);
  out->total_install_bytes = inst;
  out->total_download_bytes = dl;
  return true;
}

std::string FormatSourceLines(const PlanHeader& h) {
  std::string out;
  for (const auto& d : h.dlc) {
    out += "S\t" + d.catalog_item_id + "\t" + d.build_version + "\t" + d.manifest_sha1 + "\t" + d.app_name + "\t" +
           d.namespace_id + "\n";
  }
  return out;
}

bool ParseSourceLine(std::string_view line, PlanHeader* out) {
  if (!out || line.empty()) return false;
  const auto f = SplitTabs(line);
  if (f.size() != 6 || f[0] != "S") return false;
  for (const auto seg : f) {
    if (HasTabOrControl(seg)) return false;
  }
  Sha1Digest dummy{};
  if (!IsCatalogItemId(f[1]) || f[2].empty() || f[2].size() > 256 || !ParseSha1Digest(f[3], &dummy) || f[4].empty() ||
      f[5].empty())
    return false;
  // Sorted, each once, never the base game, and bounded.
  if (f[1] == out->catalog_item_id || out->dlc.size() >= kMaxPlanSources ||
      (!out->dlc.empty() && !(out->dlc.back().catalog_item_id < f[1])))
    return false;
  PlanSource source;
  source.catalog_item_id = std::string(f[1]);
  source.build_version = std::string(f[2]);
  source.manifest_sha1 = std::string(f[3]);
  source.app_name = std::string(f[4]);
  source.namespace_id = std::string(f[5]);
  out->dlc.push_back(std::move(source));
  return true;
}

bool IsValidPlanSource(const PlanSource& s) {
  for (const std::string_view field : {std::string_view(s.catalog_item_id), std::string_view(s.build_version),
                                       std::string_view(s.manifest_sha1), std::string_view(s.app_name),
                                       std::string_view(s.namespace_id)}) {
    if (field.empty() || HasTabOrControl(field)) return false;
  }
  Sha1Digest dummy{};
  return IsCatalogItemId(s.catalog_item_id) && s.build_version.size() <= 256 && s.manifest_sha1.size() == 40 &&
         ParseSha1Digest(s.manifest_sha1, &dummy);
}

namespace {
bool IsSourceLine(const std::string& line) { return line.size() > 2 && line[0] == 'S' && line[1] == '\t'; }
}  // namespace

std::string PlanChunkPath(const PlanEntry& entry, const PlanPart& part) {
  ChunkInfo chunk;
  chunk.guid = part.chunk_guid;
  chunk.rolling_hash = part.rolling_hash;
  chunk.group_number = part.group_number;
  chunk.secret_guid = part.secret_guid;
  return ChunkRelativePath(chunk, entry.feature_level);
}

std::string FormatEntryText(const PlanEntry& entry) {
  if (entry.directory) {
    return "D\t" + entry.path + "\n";
  }
  std::string out = "F\t" + entry.path + "\t" + std::to_string(entry.size) + "\t" + DigestHex(entry.sha1) + "\t" +
                    std::to_string(entry.flags) + "\t" + std::to_string(entry.parts.size()) + "\t" +
                    std::to_string(entry.feature_level) + "\t" +
                    (entry.source_id.empty() ? std::string("-") : entry.source_id) + "\n";
  for (const auto& p : entry.parts) {
    char hash[17];
    std::snprintf(hash, sizeof(hash), "%016llX", static_cast<unsigned long long>(p.rolling_hash));
    out += "P\t" + p.chunk_guid.ToUpperHex() + "\t" + DigestHex(p.chunk_sha1) + "\t" + hash + "\t" +
           std::to_string(p.group_number) + "\t" + std::to_string(p.compressed_size) + "\t" +
           std::to_string(p.window_size) + "\t" +
           (p.secret_guid.is_zero() ? std::string("-") : p.secret_guid.ToUpperHex()) + "\t" +
           std::to_string(p.slice_offset) + "\t" + std::to_string(p.slice_size) + "\t" +
           std::to_string(p.file_offset) + "\n";
  }
  return out;
}

bool WritePlanAtomically(const PlanLayout& layout, const PlanHeader& header, const std::vector<PlanEntry>& entries) {
  ::unlink(layout.plan_tmp.c_str());
  const int fd = ::open(layout.plan_tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (fd < 0) return false;

  bool ok = WriteAllFd(fd, FormatHeaderLine(header)) && WriteAllFd(fd, FormatSourceLines(header));
  for (std::size_t i = 0; ok && i < entries.size(); ++i) {
    ok = WriteAllFd(fd, FormatEntryText(entries[i]));
  }
  ok = ok && (::fsync(fd) == 0);
  ok = (::close(fd) == 0) && ok;
  if (!ok) {
    ::unlink(layout.plan_tmp.c_str());
    return false;
  }
  if (std::rename(layout.plan_tmp.c_str(), layout.plan.c_str()) != 0) {
    ::unlink(layout.plan_tmp.c_str());
    return false;
  }
  return SyncParentDir(layout.plan);
}

std::optional<PlanHeader> ReadPlanHeader(const std::string& plan_path) {
  HeapLineReader reader(plan_path);
  if (!reader.open()) return std::nullopt;
  std::string line;
  bool complete = false;
  if (!reader.Next(&line, &complete) || !complete) return std::nullopt;
  PlanHeader h;
  if (!ParseHeaderLine(line, &h)) return std::nullopt;
  while (reader.Next(&line, &complete)) {
    if (!complete || !IsSourceLine(line)) break;
    if (!ParseSourceLine(line, &h)) return std::nullopt;
  }
  if (reader.failed()) return std::nullopt;
  return h;
}

bool ReadPlan(const std::string& plan_path, PlanHeader* header, std::vector<PlanEntry>* entries) {
  if (!header || !entries) return false;
  entries->clear();
  HeapLineReader reader(plan_path);
  if (!reader.open()) return false;

  std::string line;
  bool complete = false;
  if (!reader.Next(&line, &complete) || !complete || !ParseHeaderLine(line, header)) return false;

  bool sources = true;  // `S` lines come right after the header
  while (reader.Next(&line, &complete)) {
    if (!complete || line.empty()) return false;
    if (IsSourceLine(line)) {
      if (!sources || !ParseSourceLine(line, header)) return false;
      continue;
    }
    sources = false;
    const auto f = SplitTabs(line);
    if (f.empty()) return false;
    if (f[0] == "D") {
      if (f.size() != 2) return false;
      const auto norm = NormalizePath(f[1]);
      if (!norm || *norm != f[1]) return false;
      PlanEntry e;
      e.directory = true;
      e.path = std::move(*norm);
      entries->push_back(std::move(e));
    } else if (f[0] == "F") {
      if (f.size() != 8) return false;
      const auto norm = NormalizePath(f[1]);
      if (!norm || *norm != f[1]) return false;
      PlanEntry e;
      e.directory = false;
      e.path = std::move(*norm);
      std::uint64_t flags_u64 = 0, part_count = 0;
      if (!ParseU64(f[2], &e.size) || !ParseSha1Digest(f[3], &e.sha1) || !ParseU64(f[4], &flags_u64) ||
          flags_u64 > 255u || !ParseU64(f[5], &part_count) || part_count > kMaxPartsPerFile ||
          !ParseU32(f[6], &e.feature_level)) {
        return false;
      }
      if (f[7] != "-") {
        if (!IsCatalogItemId(f[7])) return false;
        e.source_id = std::string(f[7]);
      }
      e.flags = static_cast<std::uint8_t>(flags_u64);
      e.parts.reserve(static_cast<std::size_t>(part_count));

      std::uint64_t expected_offset = 0;
      for (std::uint64_t p = 0; p < part_count; ++p) {
        if (!reader.Next(&line, &complete) || !complete) return false;
        const auto pf = SplitTabs(line);
        if (pf.size() != 11 || pf[0] != "P") return false;
        PlanPart part;
        if (!Guid::FromJsonHex(pf[1], &part.chunk_guid) || !ParseSha1Digest(pf[2], &part.chunk_sha1)) return false;
        std::uint32_t group = 0;
        if (!ParseHex64(pf[3], &part.rolling_hash) || !ParseU32(pf[4], &group) || group > 255u) return false;
        part.group_number = static_cast<std::uint8_t>(group);
        if (!ParseU64(pf[5], &part.compressed_size) || part.compressed_size == 0 ||
            !ParseU32(pf[6], &part.window_size) || part.window_size == 0) {
          return false;
        }
        if (pf[7] != "-" && (!Guid::FromJsonHex(pf[7], &part.secret_guid) || part.secret_guid.is_zero())) return false;
        if (!ParseU32(pf[8], &part.slice_offset) || !ParseU32(pf[9], &part.slice_size) ||
            !ParseU64(pf[10], &part.file_offset)) {
          return false;
        }
        if (static_cast<std::uint64_t>(part.slice_offset) + part.slice_size > part.window_size) return false;
        if (part.file_offset != expected_offset) return false;
        expected_offset += part.slice_size;
        e.parts.push_back(part);
      }
      if (expected_offset != e.size) return false;
      entries->push_back(std::move(e));
    } else {
      return false;
    }
  }
  return !reader.failed();
}

bool ReadPlanFiles(const std::string& plan_path, PlanHeader* header,
                   const std::function<void(const std::string& path, std::uint64_t size, const Sha1Digest& sha1)>& file) {
  PlanHeader local;
  if (!header) header = &local;
  HeapLineReader reader(plan_path);
  if (!reader.open()) return false;
  std::string line;
  bool complete = false;
  if (!reader.Next(&line, &complete) || !complete || !ParseHeaderLine(line, header)) return false;
  std::uint64_t parts_left = 0;
  bool sources = true;  // `S` lines come right after the header
  while (reader.Next(&line, &complete)) {
    if (!complete || line.empty()) return false;
    if (sources && IsSourceLine(line)) {
      if (!ParseSourceLine(line, header)) return false;
      continue;
    }
    sources = false;
    if (parts_left > 0) {
      if (line[0] != 'P' || line.size() < 2 || line[1] != '\t') return false;
      --parts_left;
      continue;
    }
    const auto f = SplitTabs(line);
    if (f.empty()) return false;
    if (f[0] == "D") {
      if (f.size() != 2) return false;
      continue;
    }
    if (f[0] != "F" || f.size() != 8) return false;
    const auto norm = NormalizePath(f[1]);
    if (!norm || *norm != f[1]) return false;
    std::uint64_t size = 0;
    Sha1Digest sha1{};
    if (!ParseU64(f[2], &size) || !ParseSha1Digest(f[3], &sha1) || !ParseU64(f[5], &parts_left) ||
        parts_left > kMaxPartsPerFile)
      return false;
    if (file) file(*norm, size, sha1);
  }
  return parts_left == 0 && !reader.failed();
}

bool WriteFileListAtomically(const std::string& file_list_path, const std::vector<PlanEntry>& entries,
                             const std::vector<std::string>& extra_files) {
  const std::string tmp = file_list_path + ".tmp";
  ::unlink(tmp.c_str());
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (fd < 0) return false;

  bool ok = true;
  for (const auto& e : entries) {
    const std::string line = std::string(e.directory ? "d\t" : "f\t") + e.path + "\n";
    ok = WriteAllFd(fd, line);
    if (!ok) break;
  }
  for (const auto& extra : extra_files) {
    if (!ok) break;
    ok = WriteAllFd(fd, "f\t" + extra + "\n");
  }
  ok = ok && (::fsync(fd) == 0);
  ok = (::close(fd) == 0) && ok;
  if (!ok) {
    ::unlink(tmp.c_str());
    return false;
  }
  if (std::rename(tmp.c_str(), file_list_path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  return SyncParentDir(file_list_path);
}

bool AppendVerifiedFileJournal(std::FILE* journal_fp, int journal_fd, std::size_t file_index, std::uint64_t size,
                               const Sha1Digest& sha1) {
  if (!journal_fp || journal_fd < 0) return false;
  const std::string line =
      "f\t" + std::to_string(file_index) + "\t" + std::to_string(size) + "\t" + DigestHex(sha1) + "\n";
  if (std::fwrite(line.data(), 1, line.size(), journal_fp) != line.size()) return false;
  if (std::fflush(journal_fp) != 0) return false;
  return ::fsync(journal_fd) == 0;
}

bool AppendPartJournal(std::FILE* journal_fp, std::size_t file_index, std::size_t part_index, const Sha1Digest& slice_sha1) {
  if (!journal_fp) return false;
  char line[96];
  const int n = std::snprintf(line, sizeof(line), "p\t%zu\t%zu\t%s\n", file_index, part_index, DigestHex(slice_sha1).c_str());
  if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(line)) return false;
  if (std::fwrite(line, 1, static_cast<std::size_t>(n), journal_fp) != static_cast<std::size_t>(n)) return false;
  return std::fflush(journal_fp) == 0;
}

bool AppendDroppedFileJournal(std::FILE* journal_fp, int journal_fd, std::size_t file_index) {
  if (!journal_fp || journal_fd < 0) return false;
  const std::string line = "x\t" + std::to_string(file_index) + "\n";
  if (std::fwrite(line.data(), 1, line.size(), journal_fp) != line.size()) return false;
  if (std::fflush(journal_fp) != 0) return false;
  return ::fsync(journal_fd) == 0;
}

ResumeJournal ReadResumeJournal(const std::string& journal_path, const std::vector<PlanEntry>& entries) {
  ResumeJournal out;
  out.verified.assign(entries.size(), false);
  HeapLineReader reader(journal_path);
  if (!reader.open()) return out;

  // A file's parts leave the list when its `f` or `x` line comes, so it holds only the files being written at once
  // (one flat list, 28 bytes a part: no tree, no second copy).
  auto& parts = out.parts;
  const auto drop_file = [&parts](std::uint32_t file) {
    parts.erase(std::remove_if(parts.begin(), parts.end(), [file](const auto& p) { return p.first.file == file; }),
                parts.end());
  };
  std::string line;
  bool complete = false;
  while (reader.Next(&line, &complete)) {
    if (!complete) break;  // Ignore a torn last line from an interrupted write / power loss.
    const auto f = SplitTabs(line);
    std::uint64_t idx = 0;
    if (f.size() < 2 || !ParseU64(f[1], &idx) || idx >= entries.size() || entries[idx].directory) continue;
    const auto& entry = entries[static_cast<std::size_t>(idx)];
    const auto file = static_cast<std::uint32_t>(idx);
    if (f[0] == "f" && f.size() == 4) {
      std::uint64_t sz = 0;
      Sha1Digest sha1{};
      if (!ParseU64(f[2], &sz) || !ParseSha1Digest(f[3], &sha1)) continue;
      if (entry.size == sz && entry.sha1 == sha1) {
        out.verified[file] = true;
        drop_file(file);
      }
    } else if (f[0] == "p" && f.size() == 4) {
      std::uint64_t part = 0;
      Sha1Digest sha1{};
      if (out.verified[file] || !ParseU64(f[2], &part) || part >= entry.parts.size() || !ParseSha1Digest(f[3], &sha1))
        continue;
      parts.emplace_back(ResumeJournal::PartKey{file, static_cast<std::uint32_t>(part)}, sha1);
    } else if (f[0] == "x" && f.size() == 2) {
      // Written again from the start: an earlier `f` no longer holds either.
      out.verified[file] = false;
      drop_file(file);
    }
  }
  // One entry per part, the last line winning (a part is written once per run; stable_sort keeps the lines' order).
  std::stable_sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::size_t kept = 0;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i + 1 < parts.size() && !(parts[i].first < parts[i + 1].first)) continue;
    parts[kept++] = parts[i];
  }
  parts.resize(kept);
  parts.shrink_to_fit();
  return out;
}

bool TrimTornJournalTail(const std::string& journal_path) {
  const int fd = ::open(journal_path.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return false;
  }
  off_t end = st.st_size;
  char buf[4096];
  bool ok = true;
  while (end > 0) {
    const off_t from = end > static_cast<off_t>(sizeof(buf)) ? end - static_cast<off_t>(sizeof(buf)) : 0;
    const ssize_t n = ::pread(fd, buf, static_cast<std::size_t>(end - from), from);
    if (n < 0 && errno == EINTR) continue;
    if (n != end - from) {
      ok = false;
      break;
    }
    const void* nl = nullptr;
    for (ssize_t i = n; i > 0; --i) {
      if (buf[i - 1] == '\n') {
        nl = buf + i - 1;
        break;
      }
    }
    if (nl) {
      end = from + (static_cast<const char*>(nl) - buf) + 1;
      break;
    }
    end = from;
  }
  if (ok && end != st.st_size) ok = ::ftruncate(fd, end) == 0 && ::fsync(fd) == 0;
  ::close(fd);
  return ok;
}

}  // namespace playden::epic
