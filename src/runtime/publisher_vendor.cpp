// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Playden contributors
#include "runtime/publisher_vendor.h"

#include "runtime/artifact_hash.h"
#include "runtime/nsis_reader.h"
#include "platform/managed_directory.h"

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

// directory's folder, opened (and made, 0777) from open_root down through ManagedDirectory: no link anywhere on the way.
std::optional<platform::ManagedDirectory> OpenFolder(const std::string& open_root, const std::string& directory) {
  using platform::DirectoryPolicy;
  using platform::ManagedDirectory;
  if (open_root.size() < 2 || open_root.front() != '/' || open_root.back() == '/' ||
      directory.compare(0, open_root.size() + 1, open_root + "/") != 0)
    return std::nullopt;
  const auto slash = open_root.rfind('/');
  auto parent = ManagedDirectory::Open(slash == 0 ? std::string("/") : open_root.substr(0, slash), DirectoryPolicy::kApprovedTree);
  if (!parent) return std::nullopt;
  auto folder = parent->OpenChild(open_root.substr(slash + 1), DirectoryPolicy::kOpenTree, true);
  for (std::size_t start = open_root.size() + 1; folder && start <= directory.size();) {
    auto end = directory.find('/', start);
    if (end == std::string::npos) end = directory.size();
    const auto part = directory.substr(start, end - start);
    if (part.empty() || part == "." || part == "..") return std::nullopt;
    folder = folder->OpenChild(part, DirectoryPolicy::kOpenTree, true);
    start = end + 1;
  }
  return folder;
}

// Writes bytes as name through .name.new and a rename, in folder.
bool Place(const platform::ManagedDirectory& folder, const std::string& name, std::string_view bytes) {
  const auto temporary = "." + name + ".new";
  folder.RemoveRegularFile(temporary);
  const int fd = folder.CreateExclusiveFile(temporary, 0666);
  if (fd < 0) return false;
  const bool written = WriteAll(fd, bytes.data(), bytes.size(), 0) && ::fsync(fd) == 0;
  ::close(fd);
  if (!written || !folder.RenameChild(temporary, folder, name, true)) {
    folder.RemoveRegularFile(temporary);
    return false;
  }
  return folder.Sync();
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

PublisherVendorResult EnsurePublisherVendor(const PublisherVendorSpec& spec, const std::string& open_root,
                                            const std::string& directory,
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
  const auto folder = OpenFolder(open_root, directory);
  if (!folder) return fail("its folder can't be made");

  // The installer, from the start each time: the publisher may have replaced it since an earlier attempt.
  const auto installer = Join(directory, kInstaller);
  struct Remove {
    const platform::ManagedDirectory& folder;
    ~Remove() { folder.RemoveRegularFile(kInstaller); }
  } remove{*folder};
  folder->RemoveRegularFile(kInstaller);
  std::string error;
  const auto size = fetch.size(spec.url, &error);
  if (!size) return fail("the download didn't start (" + error + ")");
  if (*size == 0 || *size > spec.max_bytes) return fail("the download is not the expected size");
  {
    const int fd = folder->CreateExclusiveFile(kInstaller, 0666);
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
        if (!Place(*folder, name->second, bytes)) {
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
