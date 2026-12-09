// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Build-bound, secret-free Epic install & update plan file (.playden-epic/plan) and verified-file journal
// (.playden-download/epic-journal). Never persists CDN URLs, query tokens, or AES chunk decryption keys.
// Uses POSIX/stdio calls only (no iostreams, no exceptions, no RTTI).

#include "epic/hash.h"
#include "epic/manifest.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playden::epic {

inline constexpr char kEpicDirName[] = ".playden-epic";
inline constexpr char kDownloadDirName[] = ".playden-download";
inline constexpr char kUpdateDirName[] = ".playden-update";
inline constexpr char kFileListName[] = ".playden-files";
inline constexpr char kPlanPath[] = ".playden-epic/plan";
inline constexpr char kJournalPath[] = ".playden-download/epic-journal";
// The install record the runner writes (installs::kInstallRecordName): an update needs one in the game's folder.
inline constexpr char kInstallRecordName[] = ".playden-install.json";
// An update's work folder's names, the Steam and GOG installers' (in .playden-update/), which
// steam::DiscardManagedUpdate, RemoveManagedInstall, the move and the scan read:
// - staging/<path>: each staged file, at the path the new plan places it;
// - staged: one path per line, the new plan's files that differ from the installed ones (written once);
// - old: a copy of the live .playden-files when staging began; paths: both versions' paths (file list format);
// - files: the new build's file list (UpdateLayout's file_list).
inline constexpr char kUpdateStagingName[] = "staging";
inline constexpr char kUpdateStagedName[] = "staged";
inline constexpr char kUpdateOldName[] = "old";
inline constexpr char kUpdateFilesName[] = "files";
inline constexpr char kUpdatePathsName[] = "paths";
inline constexpr std::size_t kMaxPlanLineBytes = 64 * 1024;
inline constexpr std::uint64_t kMaxPartsPerFile = 1u << 20;

// v2 (2026-11-26): a part no longer stores its chunk's path, secret and source as text (three heap strings per
// part: tens of MB for a 100 GB game); the path is rebuilt from the chunk's hash and group (PlanChunkPath), and the
// source and manifest feature level are kept once per file. A v1 plan doesn't parse: the install plans again.
inline constexpr int kPlanVersion = 2;

// A DLC whose manifest the plan merges over the base game's (#1483): its build's identity, so a resume or an update
// reuses the plan only while Epic names the same DLC builds. Written as one `S` line each after the header, only when
// the plan has DLC, so a plan without DLC reads as before (an older Playden can't read a plan with DLC: it plans
// again, or for an update hashes the files).
struct PlanSource {
  std::string catalog_item_id;  // 32 lowercase hex
  std::string app_name;
  std::string namespace_id;
  std::string build_version;
  std::string manifest_sha1;  // 40 lowercase hex
  bool operator==(const PlanSource& o) const {
    return catalog_item_id == o.catalog_item_id && app_name == o.app_name && namespace_id == o.namespace_id &&
           build_version == o.build_version && manifest_sha1 == o.manifest_sha1;
  }
  bool operator!=(const PlanSource& o) const { return !(*this == o); }
};
inline constexpr std::size_t kMaxPlanSources = 256;

struct PlanHeader {
  int version = kPlanVersion;
  std::string build_version;
  std::string manifest_sha1;  // 40 lowercase hex of base manifest
  std::string app_name;
  std::string namespace_id;
  std::string catalog_item_id;  // 32 lowercase hex
  std::uint64_t total_install_bytes = 0;
  std::uint64_t total_download_bytes = 0;
  std::vector<PlanSource> dlc;  // sorted by catalog_item_id, each once; never the base game
};

// One slice of a chunk in a file. Fixed size, no heap: a 100 GB game has about 100,000 of them.
struct PlanPart {
  Guid chunk_guid;
  Guid secret_guid;  // zero when the chunk isn't encrypted
  Sha1Digest chunk_sha1{};
  std::uint64_t rolling_hash = 0;  // with the group and the file's feature level: the chunk's CDN path
  std::uint64_t compressed_size = 0;
  std::uint64_t file_offset = 0;
  std::uint32_t window_size = 0;
  std::uint32_t slice_offset = 0;
  std::uint32_t slice_size = 0;
  std::uint8_t group_number = 0;
};

struct PlanEntry {
  bool directory = false;
  std::string path;  // normalized '/'-separated relative path
  std::uint64_t size = 0;
  Sha1Digest sha1{};
  std::uint8_t flags = 0;
  std::uint32_t feature_level = 0;  // of the manifest the file comes from (chunk paths depend on it)
  std::string source_id;            // catalog_item_id of that manifest (base game or DLC); empty: unknown
  std::vector<PlanPart> parts;
};

// The CDN-relative path of a part's chunk (e.g. "ChunksV4/42/<HASH>_<GUID>.chunk"; no host, no query).
std::string PlanChunkPath(const PlanEntry& entry, const PlanPart& part);

struct PlanLayout {
  std::string plan;          // <root>/.playden-epic/plan
  std::string plan_tmp;      // <root>/.playden-epic/plan.tmp
  std::string manifest_dir;  // <root>/.playden-epic/manifests
  std::string file_list;     // <root>/.playden-files
  std::string journal;       // <root>/.playden-download/epic-journal
};

PlanLayout InstallLayout(const std::string& root);
PlanLayout UpdateLayout(const std::string& root);

std::string FormatHeaderLine(const PlanHeader& header);
bool ParseHeaderLine(std::string_view line, PlanHeader* out);
// The header's `S` lines (none without DLC), and one parsed into `out`'s dlc.
std::string FormatSourceLines(const PlanHeader& header);
bool ParseSourceLine(std::string_view line, PlanHeader* out);
// A DLC build a plan's `S` line and the install record can carry: a catalog item ID, a build version (at most 256 bytes),
// the manifest's SHA-1, an app name and a namespace, none with a tab or a control character.
bool IsValidPlanSource(const PlanSource& source);

std::string FormatEntryText(const PlanEntry& entry);

bool WritePlanAtomically(const PlanLayout& layout, const PlanHeader& header, const std::vector<PlanEntry>& entries);
bool ReadPlan(const std::string& plan_path, PlanHeader* header, std::vector<PlanEntry>* entries);
// Reads a plan's files without their parts (an update compares the installed build's files by path, size and SHA-1,
// so the old plan's parts never sit in memory beside the new plan's): `file` gets each file entry, directories are
// skipped. False when the plan is missing, damaged or of another version.
bool ReadPlanFiles(const std::string& plan_path, PlanHeader* header,
                   const std::function<void(const std::string& path, std::uint64_t size, const Sha1Digest& sha1)>& file);
std::optional<PlanHeader> ReadPlanHeader(const std::string& plan_path);
// fsyncs the folder holding `file_path`, so a rename into it is on the drive before what comes after.
bool SyncParentDir(const std::string& file_path);

// Writes `.playden-files` ("d\t<path>\n", "f\t<path>\n") atomically via `.playden-files.tmp` + fsync + rename.
bool WriteFileListAtomically(const std::string& file_list_path, const std::vector<PlanEntry>& entries,
                             const std::vector<std::string>& extra_files = {});

// Append-only download journal, keyed by the plan's indexes (a new plan unlinks it). Torn trailing lines without '\n'
// are ignored on read. Three kinds of line:
// - `f\t<file_index>\t<size>\t<sha1_hex>`: the file is written in full and its SHA-1 checked (fsynced);
// - `p\t<file_index>\t<part_index>\t<sha1_hex>`: one part's slice is written, with the slice's SHA-1, so a resume can
//   check it on the drive before keeping it (#1469). Flushed, not fsynced: the file's SHA-1 is still checked at the end;
// - `x\t<file_index>`: the file is written again from the start (it failed its SHA-1, or its copy changed after its
//   `f` line): its earlier `f` and `p` lines no longer count.
bool AppendVerifiedFileJournal(std::FILE* journal_fp, int journal_fd, std::size_t file_index, std::uint64_t size,
                               const Sha1Digest& sha1);
bool AppendPartJournal(std::FILE* journal_fp, std::size_t file_index, std::size_t part_index, const Sha1Digest& slice_sha1);
bool AppendDroppedFileJournal(std::FILE* journal_fp, int journal_fd, std::size_t file_index);

struct ResumeJournal {
  std::vector<bool> verified;  // per plan entry: an `f` line names it
  // The `p` lines of files with no `f` line, sorted by (file index, part index), one per part, the last line winning.
  // Kept only for files not yet verified, so it holds the parts of the files that were being written, not one entry per
  // part of the game.
  struct PartKey {
    std::uint32_t file = 0;
    std::uint32_t part = 0;
    bool operator<(const PartKey& o) const { return file != o.file ? file < o.file : part < o.part; }
  };
  std::vector<std::pair<PartKey, Sha1Digest>> parts;  // sorted by key, one per key
};
ResumeJournal ReadResumeJournal(const std::string& journal_path, const std::vector<PlanEntry>& entries);
// Cuts a torn last line (no '\n') off the journal before a run appends to it, so it doesn't join the next line.
// True when the journal is whole now or isn't there.
bool TrimTornJournalTail(const std::string& journal_path);

}  // namespace playden::epic
