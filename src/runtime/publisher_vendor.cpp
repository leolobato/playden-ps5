// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Playden contributors
#include "runtime/publisher_vendor.h"

#include "runtime/artifact_hash.h"
#include "runtime/nsis_reader.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

constexpr std::uint64_t kChunkBytes = 8 * 1024 * 1024;
constexpr int kRangeAttempts = 4;  // per range: a network error in a 250 MB download doesn't start it again
constexpr const char* kInstaller = ".installer";

std::string Join(const std::string& directory, const std::string& name) { return directory + "/" + name; }

bool Allowed(const PublisherVendorSpec& spec, const std::string& name, const std::string& hash) {
  const auto listed = spec.files.find(name);
  return listed != spec.files.end() && !hash.empty() &&
         std::find(listed->second.begin(), listed->second.end(), hash) != listed->second.end();
}

bool WriteAll(int fd, const char* bytes, std::size_t size, std::uint64_t offset) {
  std::size_t written = 0;
  while (written < size) {
    const auto count = ::pwrite(fd, bytes + written, size - written, static_cast<off_t>(offset + written));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    written += static_cast<std::size_t>(count);
  }
  return true;
}

// mkdir -p by absolute path: every part a real folder, never a link; the ones it makes are open (#868).
bool MakeDirectories(const std::string& directory) {
  if (directory.empty() || directory.front() != '/') return false;
  for (std::size_t end = directory.find('/', 1);; end = directory.find('/', end + 1)) {
    const auto part = directory.substr(0, end);
    struct stat info {};
    if (::lstat(part.c_str(), &info) != 0) {
      if (errno != ENOENT || (::mkdir(part.c_str(), 0777) != 0 && errno != EEXIST)) return false;
      ::chmod(part.c_str(), 0777);
      if (::lstat(part.c_str(), &info) != 0) return false;
    }
    if (!S_ISDIR(info.st_mode)) return false;
    if (end == std::string::npos) return true;
  }
}

// Writes bytes as directory/name through directory/.name.new.
bool Place(const std::string& directory, const std::string& name, std::string_view bytes) {
  const auto temporary = Join(directory, "." + name + ".new");
  ::unlink(temporary.c_str());
  const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (fd < 0) return false;
  ::fchmod(fd, 0666);
  const bool written = WriteAll(fd, bytes.data(), bytes.size(), 0) && ::fsync(fd) == 0;
  ::close(fd);
  if (!written || ::rename(temporary.c_str(), Join(directory, name).c_str()) != 0) {
    ::unlink(temporary.c_str());
    return false;
  }
  return true;
}

}  // namespace

bool PublisherVendorReady(const PublisherVendorSpec& spec, const std::string& directory) {
  for (const auto& [name, hashes] : spec.files) {
    (void)hashes;
    const auto hash = HashArtifactFile(Join(directory, name));
    if (!hash || !Allowed(spec, name, *hash)) return false;
  }
  return true;
}

PublisherVendorResult EnsurePublisherVendor(const PublisherVendorSpec& spec, const std::string& directory,
                                            const PublisherVendorFetch& fetch,
                                            const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                                            const std::function<bool()>& canceled) {
  PublisherVendorResult result;
  if (PublisherVendorReady(spec, directory)) {
    result.ok = true;
    return result;
  }
  const auto fail = [&](std::string reason) {
    result.reason = std::move(reason);
    return result;
  };
  if (!fetch.size || !fetch.range) return fail("this Playden can't download it");
  if (!MakeDirectories(directory)) return fail("its folder can't be made");

  // The installer, from the start each time: the publisher may have replaced it since an earlier attempt.
  const auto installer = Join(directory, kInstaller);
  struct Remove {
    std::string path;
    ~Remove() { ::unlink(path.c_str()); }
  } remove{installer};
  ::unlink(installer.c_str());
  std::string error;
  const auto size = fetch.size(spec.url, &error);
  if (!size) return fail("the download didn't start (" + error + ")");
  if (*size == 0 || *size > spec.max_bytes) return fail("the download is not the expected size");
  {
    const int fd = ::open(installer.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) return fail("the download can't be written");
    struct Close {
      int fd;
      ~Close() { ::close(fd); }
    } close{fd};
    for (std::uint64_t done = 0; done < *size;) {
      if (canceled && canceled()) return fail("canceled");
      const auto length = std::min(kChunkBytes, *size - done);
      std::optional<std::string> bytes;
      for (int attempt = 0; attempt < kRangeAttempts && !(bytes && bytes->size() == length); ++attempt) {
        if (attempt && canceled && canceled()) return fail("canceled");
        error.clear();
        bytes = fetch.range(spec.url, done, length, &error);
      }
      if (!bytes || bytes->size() != length) return fail("the download failed (" + error + ")");
      if (!WriteAll(fd, bytes->data(), bytes->size(), done)) return fail("the download can't be written");
      done += length;
      if (progress) progress(done, *size * 2);
    }
  }
  result.downloaded = true;

  // Each allowed block under its name. A hash names at most one file (the manifest parser checks).
  std::map<std::string, std::string> wanted;  // hash -> name
  for (const auto& [name, hashes] : spec.files)
    for (const auto& hash : hashes) wanted.emplace(hash, name);
  // Each file is placed once (an installer may hold the same bytes twice), and the walk stops once all are.
  std::set<std::string> missing;
  for (const auto& [name, hashes] : spec.files) missing.insert(name);
  bool placed_all = true;
  const auto scan = ScanNsisBlocks(
      installer,
      [&](const std::string& hash, std::string_view bytes) {
        const auto name = wanted.find(hash);
        if (name == wanted.end() || !missing.count(name->second)) return true;
        if (!Place(directory, name->second, bytes)) {
          placed_all = false;
          return false;
        }
        result.taken.push_back(name->second);
        missing.erase(name->second);
        return !missing.empty();
      },
      kNsisDefaultMaxBlockBytes,
      [&](std::uint64_t done, std::uint64_t total) {
        if (progress && total) progress(*size + done * *size / total, *size * 2);
      },
      canceled);
  if (scan.canceled) return fail("canceled");
  if (!placed_all) return fail("a file can't be written");
  if (!scan.ok) return fail("the download can't be read (" + scan.reason + ")");
  for (const auto& [name, hashes] : spec.files) {
    (void)hashes;
    const auto hash = HashArtifactFile(Join(directory, name));
    if (!hash || !Allowed(spec, name, *hash)) return fail("the download no longer holds " + name);
  }
  if (progress) progress(*size * 2, *size * 2);  // the walk may have stopped early
  result.ok = true;
  return result;
}

}  // namespace playden::runtime
