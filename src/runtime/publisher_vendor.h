// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// publisher_vendor.h - A publisher's own files a pack needs but can't carry (Ubisoft Connect's SDK DLLs): downloaded
// from the publisher (its NSIS installer, stage manifest "vendor"), and only the blocks whose SHA-256 the manifest
// allows are kept, one folder per publisher.
// Copyright (c) 2026 Playden contributors

#include "runtime/publisher_manifest.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playden::runtime {

struct PublisherVendorFetch {
  // The length of the file at url (one ranged GET), or nullopt with *error.
  std::function<std::optional<std::uint64_t>(const std::string& url, std::string* error)> size;
  // Exactly length bytes at offset, or nullopt with *error.
  std::function<std::optional<std::string>(const std::string& url, std::uint64_t offset, std::uint64_t length,
                                           std::string* error)>
      range;
};

struct PublisherVendorResult {
  bool ok = false;
  bool downloaded = false;          // the installer was downloaded this time
  std::vector<std::string> taken;   // files written this time
  std::string reason;               // when !ok: a short reason, for the log and the player
};

// Every file of spec.files is in directory with bytes the manifest allows for it.
bool PublisherVendorReady(const PublisherVendorSpec& spec, const std::string& directory);

// Makes sure directory (an absolute path; the folders missing on the way made 0777, none of them a link) holds every file of spec.files: when one is
// missing or not allowed, downloads spec.url (at most spec.max_bytes) into directory/.installer, reads its blocks
// (runtime/nsis_reader.h) and writes each allowed one under its name (through a temporary and a rename), then removes
// the installer. A range that fails is asked for again a few times; a download is never resumed from an earlier
// attempt. Without fetch.size or fetch.range nothing is
// downloaded. progress: bytes of the download, then of the read.
PublisherVendorResult EnsurePublisherVendor(const PublisherVendorSpec& spec, const std::string& directory,
                                            const PublisherVendorFetch& fetch,
                                            const std::function<void(std::uint64_t done, std::uint64_t total)>& progress,
                                            const std::function<bool()>& canceled);

}  // namespace playden::runtime
