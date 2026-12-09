// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/update_diff.h"

#include "epic/path_rules.h"
#include "epic/plan_file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <memory>
#include <utility>

namespace playden::epic {
namespace {

constexpr std::size_t kHashBufferBytes = 256 * 1024;

}  // namespace

bool FileMatches(const std::string& path, std::uint64_t size, const Sha1Digest& sha1) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) != size) {
    ::close(fd);
    return false;
  }
  std::unique_ptr<std::uint8_t[]> buffer(new std::uint8_t[kHashBufferBytes]);
  Sha1 hasher;
  std::uint64_t total = 0;
  bool ok = true;
  while (total < size) {
    const ssize_t n = ::read(fd, buffer.get(), kHashBufferBytes);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (n == 0) {
      ok = false;
      break;
    }
    hasher.Update(buffer.get(), static_cast<std::size_t>(n));
    total += static_cast<std::uint64_t>(n);
  }
  ::close(fd);
  return ok && total == size && hasher.FinalBytes() == sha1;
}

InstalledFiles::InstalledFiles(std::string root, bool hash_without_plan)
    : root_(std::move(root)), hash_without_plan_(hash_without_plan) {
  std::unordered_map<std::string, File> files;
  from_plan_ = ReadPlanFiles(InstallLayout(root_).plan, nullptr,
                             [&files](const std::string& path, std::uint64_t size, const Sha1Digest& sha1) {
                               files[FoldCase(path)] = File{path, size, sha1};
                             });
  if (from_plan_) files_ = std::move(files);
}

bool InstalledFiles::Unchanged(std::string_view path, std::uint64_t size, const Sha1Digest& sha1) const {
  if (from_plan_) {
    const auto found = files_.find(FoldCase(path));
    if (found == files_.end() || found->second.size != size || found->second.sha1 != sha1) return false;
    // A file the player deleted (or replaced with something else) comes back with the update. Looked for where the
    // install put it: a manifest may spell a folder otherwise than the drive does.
    struct stat st {};
    const std::string full = root_ + "/" + found->second.path;
    return ::lstat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 &&
           static_cast<std::uint64_t>(st.st_size) == size;
  }
  if (!hash_without_plan_) return false;
  ++hashed_;
  return FileMatches(root_ + "/" + std::string(path), size, sha1);
}

std::uint64_t InstalledFiles::Removed(const std::unordered_set<std::string>& kept) const {
  std::uint64_t removed = 0;
  for (const auto& [key, file] : files_)
    if (!kept.count(key)) ++removed;
  return removed;
}

UpdateMeasure MeasureUpdate(const Manifest& manifest, const InstalledFiles& installed, const std::atomic<bool>& cancel,
                            const std::vector<std::string>* selected_tags) {
  return MeasureUpdate(std::vector<const Manifest*>{&manifest}, installed, cancel, selected_tags);
}

UpdateMeasure MeasureUpdate(const std::vector<const Manifest*>& manifests, const InstalledFiles& installed,
                            const std::atomic<bool>& cancel, const std::vector<std::string>* selected_tags) {
  UpdateMeasure out;
  std::unordered_map<Guid, std::uint64_t, GuidHash> chunk_bytes;
  for (const auto* manifest : manifests)
    for (const auto& chunk : manifest->chunks) chunk_bytes.emplace(chunk.guid, chunk.file_size);
  std::unordered_set<Guid, GuidHash> counted;
  std::unordered_set<std::string> kept;
  // Two spellings of one path are one file on the drive: the install keeps the last one (a later manifest's over an
  // earlier one's, as the plan merges them), so that is the one sized.
  std::vector<std::vector<std::size_t>> indices;
  std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> last;
  for (std::size_t m = 0; m < manifests.size(); ++m) {
    indices.push_back(SelectManifestFileIndices(*manifests[m], m == 0 ? selected_tags : nullptr));
    for (const auto index : indices.back()) {
      if (const auto path = NormalizePath(manifests[m]->files[index].filename)) last[FoldCase(*path)] = {m, index};
    }
  }
  for (std::size_t m = 0; m < manifests.size(); ++m) {
    for (const auto index : indices[m]) {
      if (cancel.load()) {
        out.canceled = true;
        return out;
      }
      const auto& file = manifests[m]->files[index];
      const auto path = NormalizePath(file.filename);
      if (!path) continue;
      const auto key = FoldCase(*path);
      if (last.at(key) != std::make_pair(m, index)) continue;
      kept.insert(key);
      out.install_bytes += file.file_size;
      if (installed.Unchanged(*path, file.file_size, file.sha1)) continue;
      ++out.changed;
      out.staged_bytes += file.file_size;
      for (const auto& part : file.chunk_parts) {
        if (!counted.insert(part.guid).second) continue;
        if (const auto found = chunk_bytes.find(part.guid); found != chunk_bytes.end()) out.download_bytes += found->second;
      }
    }
  }
  out.removed = installed.Removed(kept);
  out.hashed = installed.hashed();
  return out;
}

std::uint64_t UpdateTarget(std::string_view build_version, std::string_view manifest_sha1) {
  // FNV-1a over both, with a separator: a stable number, not a secret.
  std::uint64_t hash = 0xcbf29ce484222325ull;
  const auto mix = [&hash](std::string_view text) {
    for (const char c : text) {
      hash ^= static_cast<unsigned char>(c);
      hash *= 0x100000001b3ull;
    }
  };
  mix(build_version);
  mix(std::string_view("\n", 1));
  mix(manifest_sha1);
  return hash == 0 ? 1 : hash;
}

std::uint64_t UpdateTarget(std::string_view build_version, std::string_view manifest_sha1,
                           const std::vector<DlcBuildId>& dlc) {
  if (dlc.empty()) return UpdateTarget(build_version, manifest_sha1);
  std::string text(build_version);
  text += '\n';
  text += manifest_sha1;
  for (const auto& d : dlc) text += "\n" + d.catalog_item_id + "\t" + d.build_version + "\t" + d.manifest_sha1;
  return UpdateTarget(text, "dlc");
}

}  // namespace playden::epic
