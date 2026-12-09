// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What an Epic update changes, shared by the update's staging (EpicInstaller::Run with Target::update) and the update
// size the details source measures, so both name the same files:
// - a file of the new build is unchanged when the installed plan (<root>/.playden-epic/plan) has its path (exFAT case
//   folding) with the same size and SHA-1, and <root>/<path> is a regular file (lstat: never a link) of exactly that
//   size, as GOG's DiffPlans decides. Without an installed plan that reads (missing, damaged, an older format) the
//   file on disk is hashed instead; one that isn't there or differs is changed. Never "unchanged" for want of a plan;
// - every other file of the new build is changed: staged beside the game and downloaded;
// - the installed files the new build lacks are removed when the update is put in place (from the file lists).
// Builds are compared as opaque strings: another build version or another manifest SHA-1 is an update.
//
// POSIX/stdio calls only (no iostreams, no exceptions, no RTTI).

#include "epic/hash.h"
#include "epic/manifest.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playden::epic {

class InstalledFiles {
 public:
  // Reads <root>/.playden-epic/plan (its files only, never their parts). Without a readable plan, Unchanged hashes
  // the file on disk when `hash_without_plan`, and otherwise counts every file as changed (an estimate for sizing on
  // the details worker, which must not read a whole game).
  explicit InstalledFiles(std::string root, bool hash_without_plan = true);

  // Whether the installed plan was read; false: Unchanged hashes the files on disk.
  bool from_plan() const { return from_plan_; }
  // Whether the installed build already holds `path` with this size and SHA-1 (see the top of this file). Counts the
  // files it hashed.
  bool Unchanged(std::string_view path, std::uint64_t size, const Sha1Digest& sha1) const;
  // The installed plan's files whose key `kept` (FoldCase of the new build's paths) lacks; 0 without a plan.
  std::uint64_t Removed(const std::unordered_set<std::string>& kept) const;
  std::uint64_t hashed() const { return hashed_; }

 private:
  struct File {
    std::string path;  // as the installed plan spells it: the spelling on disk (a case-sensitive drive)
    std::uint64_t size = 0;
    Sha1Digest sha1{};
  };
  std::string root_;
  bool from_plan_ = false;
  bool hash_without_plan_ = true;
  std::unordered_map<std::string, File> files_;
  mutable std::uint64_t hashed_ = 0;
};

// Whether the regular file at `path` (never through a link) has this size and SHA-1.
bool FileMatches(const std::string& path, std::uint64_t size, const Sha1Digest& sha1);

struct UpdateMeasure {
  std::uint64_t download_bytes = 0;  // the changed files' chunks, each once
  std::uint64_t staged_bytes = 0;    // the changed files' sizes
  std::uint64_t install_bytes = 0;   // the new build's files
  std::uint64_t changed = 0;
  std::uint64_t removed = 0;
  std::uint64_t hashed = 0;
  bool canceled = false;
};

// The update from the installed build to `manifest`: every file, as an install takes them, or with `selected_tags` the
// files those tags select (SelectManifestFileIndices: a language's, epic/language_tags.h).
UpdateMeasure MeasureUpdate(const Manifest& manifest, const InstalledFiles& installed, const std::atomic<bool>& cancel,
                            const std::vector<std::string>* selected_tags = nullptr);
// The same for a plan merged from several manifests, the base game's first, then each DLC's (#1483): a later
// manifest's file at a path an earlier one has wins, as the installer's plan places it. `selected_tags` selects the
// base game's files only; a DLC's are all taken, as the installer takes them.
UpdateMeasure MeasureUpdate(const std::vector<const Manifest*>& manifests, const InstalledFiles& installed,
                            const std::atomic<bool>& cancel, const std::vector<std::string>* selected_tags = nullptr);

// The update a build is, as the details answer it and its measure names it (GameDetails::Update::target): a number
// from the build version and the manifest SHA-1, never 0.
std::uint64_t UpdateTarget(std::string_view build_version, std::string_view manifest_sha1);
// With the DLC the update installs (sorted by catalog item ID): the same number as above when there are none.
struct DlcBuildId {
  std::string catalog_item_id;
  std::string build_version;
  std::string manifest_sha1;
};
std::uint64_t UpdateTarget(std::string_view build_version, std::string_view manifest_sha1,
                           const std::vector<DlcBuildId>& dlc);

}  // namespace playden::epic
