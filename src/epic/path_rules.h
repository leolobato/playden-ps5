// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Safe relative path normalization, exFAT case folding, PathSet merging and BuildPatch install-tag selection for Epic
// manifests. Pure in-memory rules: no disk access, no exceptions or RTTI.

#include "epic/manifest.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playden::epic {

enum class PathRefusal {
  kNone,
  kEmpty,
  kAbsolute,
  kDrive,
  kDotComponent,
  kEmptyComponent,
  kControl,
  kTooLong,
  kComponentTooLong,
  kReserved,  // starts with ".playden" (case-insensitive, including dotless-i / long-s look-alikes)
  kLink,      // symlink_target non-empty
  kClash,     // file vs directory collision
};

const char* PathRefusalName(PathRefusal refusal);

inline constexpr std::size_t kMaxPathBytes = 1024;
inline constexpr std::size_t kMaxComponentBytes = 255;

std::optional<std::string> NormalizePath(std::string_view raw, PathRefusal* why = nullptr);

bool IsReservedName(std::string_view name);

// exFAT case-folding key (ASCII lowercase + two-byte UTF-8 case pairs including dotless i and long s).
std::string FoldCase(std::string_view text);

class PathSet {
 public:
  struct Added {
    PathRefusal refusal = PathRefusal::kNone;
    std::string path;
    std::optional<std::size_t> replaced;
    bool ok() const { return refusal == PathRefusal::kNone; }
  };

  Added Add(std::string_view raw, bool is_directory, bool is_symlink, std::size_t index);

  // Seeds an already-installed path's spelling (from .playden-files) before Add calls so updates preserve on-disk case.
  void Seed(std::string_view path, bool is_directory);

  // Resolves a relative path (such as manifest `launch_exe` or `prereq_path`) to the canonical spelling placed in the
  // PathSet, matching case-insensitively with FoldCase.
  std::optional<std::string> ResolveFile(std::string_view raw_relative) const;

  std::size_t entries() const { return entries_.size(); }

 private:
  struct Entry {
    bool is_directory = false;
    std::size_t index = 0;
    std::string canonical_path;
  };
  Added Merge(std::string path, bool is_directory, std::size_t index);

  std::unordered_map<std::string, Entry> entries_;
  std::unordered_map<std::string, std::string> folders_;
  std::unordered_map<std::string, std::string> seeds_;
};

// Selects the manifest file indices included in an install:
// - When `selected_tags` is nullptr (the default install): includes every file, tagged or not.
// - When `selected_tags` is non-null: includes untagged files plus any file carrying at least one tag in `selected_tags`.
std::vector<std::size_t> SelectManifestFileIndices(const Manifest& manifest,
                                                   const std::vector<std::string>* selected_tags = nullptr);

// Computes `(download_bytes, install_bytes)` for the selected manifest files, counting each referenced BuildPatch chunk
// at most once toward `download_bytes`.
struct ManifestSelectionSize {
  std::uint64_t download_bytes = 0;
  std::uint64_t install_bytes = 0;
};
ManifestSelectionSize MeasureManifestSelection(const Manifest& manifest,
                                               const std::vector<std::string>* selected_tags = nullptr);

}  // namespace playden::epic
