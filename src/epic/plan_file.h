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

struct PlanHeader {
  int version = kPlanVersion;
  std::string build_version;
  std::string manifest_sha1;  // 40 lowercase hex of base manifest
  std::string app_name;
  std::string namespace_id;
  std::string catalog_item_id;  // 32 lowercase hex
  std::uint64_t total_install_bytes = 0;
  std::uint64_t total_download_bytes = 0;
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

// Append-only verified-file journal (`f\t<file_index>\t<size>\t<sha1_hex>\n`). Torn trailing lines without '\n' are
// ignored on read.
bool AppendVerifiedFileJournal(std::FILE* journal_fp, int journal_fd, std::size_t file_index, std::uint64_t size,
                               const Sha1Digest& sha1);
std::vector<bool> ReadVerifiedFileJournal(const std::string& journal_path, const std::vector<PlanEntry>& entries);

}  // namespace playden::epic
