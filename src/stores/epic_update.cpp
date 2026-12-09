// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic_update.h"

#include "epic/line_reader.h"
#include "epic/path_rules.h"
#include "epic/plan_file.h"
#include "epic/update_diff.h"
#include "installs/install_record.h"
#include "steam/backend/depot_installer.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playden::stores {
namespace {

using Error = epic::EpicInstaller::Outcome::Error;

constexpr char kWorkEpicDir[] = "epic";
constexpr char kWorkJournal[] = "epic-journal";
using epic::LineReader;

std::string Join(const std::string& root, std::string_view path) {
  std::string joined;
  joined.reserve(root.size() + 1 + path.size());
  return joined.append(root).append(1, '/').append(path);
}

std::string Parent(std::string_view path) {
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash));
}

bool Present(const std::string& path) {
  struct stat info {};
  return ::lstat(path.c_str(), &info) == 0;
}

bool IsDirectory(const std::string& path) {
  struct stat info {};
  return ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool IsRegular(const std::string& path) {
  struct stat info {};
  return ::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

// Whether every folder above <base>/<path> is a real folder (lstat: a link isn't). Nothing is moved or deleted through
// a link, which could lead out of the game's folder.
bool RealParents(const std::string& base, std::string_view path) {
  for (auto parent = Parent(path); !parent.empty(); parent = Parent(parent))
    if (!IsDirectory(Join(base, parent))) return false;
  return true;
}

void SyncFolder(const std::string& folder) {
  const int descriptor = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor < 0) return;
  (void)::fsync(descriptor);
  ::close(descriptor);
}

// `text` at `path` through a synced temporary file renamed over it, then its folder synced.
bool WriteSynced(const std::string& path, const std::string& text) {
  const std::string temporary = path + ".tmp";
  // Made afresh, never through a link left at its name: that would truncate what the link leads to.
  if (::unlink(temporary.c_str()) != 0 && errno != ENOENT) return false;
  const int descriptor = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (descriptor < 0) return false;
  FILE* file = ::fdopen(descriptor, "wb");
  if (!file) {
    ::close(descriptor);
    return false;
  }
  bool ok = text.empty() || std::fwrite(text.data(), 1, text.size(), file) == text.size();
  ok = std::fflush(file) == 0 && ok;
  ok = ::fsync(::fileno(file)) == 0 && ok;
  ok = std::fclose(file) == 0 && ok;
  ok = ok && std::rename(temporary.c_str(), path.c_str()) == 0;
  if (!ok) {
    std::remove(temporary.c_str());
    return false;
  }
  SyncFolder(Parent(path));
  return true;
}

// A folder's entry names, read before any is changed (changing while reading can make readdir skip entries). False
// when it can't be opened.
bool Names(const std::string& folder, std::vector<std::string>* names) {
  DIR* listing = ::opendir(folder.c_str());
  if (!listing) return false;
  while (const auto* entry = ::readdir(listing)) {
    const std::string name = entry->d_name;
    if (name != "." && name != "..") names->push_back(name);
  }
  ::closedir(listing);
  return true;
}

// Deletes a tree without following links.
bool RemoveTree(const std::string& path) {
  struct stat info {};
  if (::lstat(path.c_str(), &info) != 0) return errno == ENOENT;
  if (!S_ISDIR(info.st_mode)) return ::unlink(path.c_str()) == 0 || errno == ENOENT;
  std::vector<std::string> names;
  if (!Names(path, &names)) return false;
  bool ok = true;
  for (const auto& name : names) ok = RemoveTree(Join(path, name)) && ok;
  return (::rmdir(path.c_str()) == 0 || errno == ENOENT) && ok;
}

// A folder that must be a real one: made when missing.
bool EnsureFolder(const std::string& path) {
  if (::mkdir(path.c_str(), 0777) != 0 && errno != EEXIST) return false;
  return IsDirectory(path);
}

void DeepestFirst(std::vector<std::string>* folders) {
  std::sort(folders->begin(), folders->end());
  folders->erase(std::unique(folders->begin(), folders->end()), folders->end());
  std::stable_sort(folders->begin(), folders->end(),
                   [](const std::string& left, const std::string& right) { return left.size() > right.size(); });
}

struct ListedPath {
  char kind = 'f';
  std::string_view path;
};

// Keeps a list line as an update may touch it: "f\t<path>" or "d\t<path>", or with `plain` (the staged list) a path
// per line. False, counted in `skipped`, for any other line.
bool ParseListed(const std::string& line, bool plain, ListedPath* entry, std::uint64_t* skipped) {
  if (plain) {
    *entry = {'f', line};
  } else if (line.size() < 3 || line[1] != '\t' || (line[0] != 'f' && line[0] != 'd')) {
    ++*skipped;
    return false;
  } else {
    *entry = {line[0], std::string_view(line).substr(2)};
  }
  if (EpicUpdatePath(entry->path)) return true;
  ++*skipped;
  return false;
}

// A list read a line at a time, for one pass over it: nothing but the line is held. A torn last line is left out.
class ListCursor {
 public:
  ListCursor(const std::string& path, bool plain) : reader_(path), plain_(plain) {}
  bool open() const { return reader_.open(); }
  bool failed() const { return reader_.failed(); }
  // The next line kept, its path valid until the next call.
  bool Next(ListedPath* entry, std::uint64_t* skipped) {
    bool complete = false;
    while (reader_.Next(&line_, &complete))
      if (complete && ParseListed(line_, plain_, entry, skipped)) return true;
    return false;
  }

 private:
  LineReader reader_;
  bool plain_;
  std::string line_;
};

std::uint64_t KeyHash(std::string_view key) {
  std::uint64_t hash = 0xcbf29ce484222325ull;  // FNV-1a
  for (const unsigned char c : key) hash = (hash ^ c) * 0x100000001b3ull;
  return hash;
}

// A second, unrelated hash of a key: with KeyHash, 128 bits that name a key where no path is held.
std::uint64_t KeyHash2(std::string_view key) {
  std::uint64_t hash = key.size();
  for (const unsigned char c : key) hash = (hash + c + 1) * 0x9e3779b97f4a7c15ull;
  hash ^= hash >> 31;
  hash *= 0xbf58476d1ce4e5b9ull;
  return hash ^ (hash >> 29);
}

// A file list held for lookups, its paths packed in 1 MiB blocks of text (no heap string per path: a game has up to
// hundreds of thousands of files and the title's heap is small; blocks grow with what is kept, never with the file's
// size or by copying), with an index by the FoldCase key's hash. A hash found is checked against the path itself.
class HeldList {
 public:
  bool Read(const std::string& path, std::uint64_t* skipped) {
    ListCursor cursor(path, false);
    if (!cursor.open()) return false;
    ListedPath entry;
    while (cursor.Next(&entry, skipped)) {  // a kept path is at most kMaxPathBytes, well under a block
      if (blocks_.empty() || blocks_.back().size() + entry.path.size() > kBlockBytes) {
        blocks_.emplace_back();
        blocks_.back().reserve(kBlockBytes);
      }
      auto& block = blocks_.back();
      entries_.push_back({static_cast<std::uint32_t>(blocks_.size() - 1), static_cast<std::uint32_t>(block.size()),
                          static_cast<std::uint16_t>(entry.path.size()), entry.kind});
      block.append(entry.path);
    }
    if (cursor.failed()) return false;
    index_.reserve(entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i)
      index_.push_back({KeyHash(epic::FoldCase(at(i).path)), static_cast<std::uint32_t>(i)});
    std::sort(index_.begin(), index_.end());
    return true;
  }
  std::size_t size() const { return entries_.size(); }
  ListedPath at(std::size_t i) const {
    const Entry& entry = entries_[i];
    return {entry.kind, std::string_view(blocks_[entry.block]).substr(entry.offset, entry.size)};
  }
  // Calls `found` with the index of each entry whose key is `key` (a FoldCase key), in list order.
  template <typename Found>
  void ForEachMatch(const std::string& key, Found&& found) const {
    const std::pair<std::uint64_t, std::uint32_t> first{KeyHash(key), 0};
    for (auto it = std::lower_bound(index_.begin(), index_.end(), first); it != index_.end() && it->first == first.first;
         ++it)
      if (epic::FoldCase(at(it->second).path) == key) found(it->second);
  }

 private:
  static constexpr std::size_t kBlockBytes = 1024 * 1024;
  static_assert(epic::kMaxPathBytes < kBlockBytes && epic::kMaxPathBytes <= 0xffff, "a path fits a block and an Entry");
  struct Entry {
    std::uint32_t block;
    std::uint32_t offset;
    std::uint16_t size;
    char kind;
  };
  std::vector<std::string> blocks_;
  std::vector<Entry> entries_;
  std::vector<std::pair<std::uint64_t, std::uint32_t>> index_;  // sorted: key hash, entry
};

// The two versions' lists, keyed as exFAT compares names.
struct Lists {
  HeldList old_list, new_list;
  std::uint64_t skipped = 0;

  // A file of the old version.
  bool OldFile(const std::string& key) const {
    bool file = false;
    old_list.ForEachMatch(key, [&](std::size_t i) { file = file || old_list.at(i).kind == 'f'; });
    return file;
  }
  struct New {
    bool file = false, dir = false;
    std::optional<std::string_view> spelling;  // the path as the new version names it (its last entry with the key)
  };
  New NewEntry(const std::string& key) const {
    New found;
    std::size_t last = 0;
    new_list.ForEachMatch(key, [&](std::size_t i) {
      const auto entry = new_list.at(i);
      (entry.kind == 'd' ? found.dir : found.file) = true;
      if (!found.spelling || i >= last) {
        last = i;
        found.spelling = entry.path;
      }
    });
    return found;
  }
  bool NewFile(const std::string& key) const { return NewEntry(key).file; }
};

bool ReadLists(const std::string& work, Lists* lists) {
  return lists->old_list.Read(Join(work, epic::kUpdateOldName), &lists->skipped) &&
         lists->new_list.Read(Join(work, epic::kUpdateFilesName), &lists->skipped);
}

// Folders to sweep, each once: `Add` takes the folders above a path, stopping where it climbed before, so a folder's
// parents are taken once however many files are under it; `AddFolder` takes the folder alone.
class FolderSet {
 public:
  void Add(std::string_view path) {
    for (auto parent = Parent(path); !parent.empty(); parent = Parent(parent)) {
      if (!climbed_.insert(parent).second) break;
      seen_.insert(parent);
    }
  }
  void AddFolder(std::string_view folder) { seen_.insert(std::string(folder)); }
  // Deepest first.
  std::vector<std::string> Ordered() const {
    std::vector<std::string> folders(seen_.begin(), seen_.end());
    DeepestFirst(&folders);
    return folders;
  }

 private:
  std::unordered_set<std::string> seen_, climbed_;
};

// Makes <root>/<path> and the folders above it, from the top. Where one of them is something else, only a file the old
// version has and the new one doesn't is deleted to make way; anything else (a file the game wrote, a link) stays and
// the folder can't be made. With `apply` false nothing changes: it only says whether the folder could be made.
bool MakeGameDirs(const std::string& root, const std::string& path, const Lists& lists, bool apply = true) {
  std::size_t start = 0;
  while (start <= path.size()) {
    const auto slash = path.find('/', start);
    const auto prefix = path.substr(0, slash);
    const auto full = Join(root, prefix);
    struct stat info {};
    const bool present = ::lstat(full.c_str(), &info) == 0;
    if (present && !S_ISDIR(info.st_mode)) {
      const auto key = epic::FoldCase(prefix);
      if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode) || lists.NewFile(key) || !lists.OldFile(key))
        return false;
      if (!apply) return true;  // the old version's file goes; nothing is under it
      if (::unlink(full.c_str()) != 0) return false;
    } else if (!present && !apply) {
      return true;
    }
    if (apply && ::mkdir(full.c_str(), 0777) != 0 && !IsDirectory(full)) return false;
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return true;
}

// Clears the way for a file at <root>/<path> where the old version had a folder: the old version's files under it that
// the new one doesn't have go, then the folders under it (empty ones the game made too) and the folder itself. The
// whole tree is looked at first: anything else in there (a file the game wrote, a file the new version lists, a link)
// keeps every file where it is, and the update stops there. Nothing is followed through a link. With `apply` false
// nothing changes: it only says whether the folder could be cleared. Read by listing the folders, since the lists
// can't name what the game wrote.
bool ClearFolderForFile(const std::string& root, std::string_view path, const Lists& lists, bool apply = true) {
  if (!RealParents(root, path) || !IsDirectory(Join(root, path))) return false;
  std::vector<std::string> files, folders, pending{std::string(path)};
  while (!pending.empty()) {
    const auto folder = std::move(pending.back());
    pending.pop_back();
    std::vector<std::string> names;
    if (!Names(Join(root, folder), &names)) return false;
    for (const auto& name : names) {
      const auto child = folder + "/" + name;
      struct stat info {};
      if (::lstat(Join(root, child).c_str(), &info) != 0) {
        if (errno == ENOENT) continue;  // gone since the listing
        return false;
      }
      if (S_ISDIR(info.st_mode)) {
        folders.push_back(child);
        pending.push_back(child);
        continue;
      }
      const auto key = epic::FoldCase(child);
      if (!S_ISREG(info.st_mode) || !lists.OldFile(key) || lists.NewFile(key)) return false;
      files.push_back(child);
    }
  }
  if (!apply) return true;
  for (const auto& file : files)
    if (std::remove(Join(root, file).c_str()) != 0 && errno != ENOENT) return false;
  DeepestFirst(&folders);
  for (const auto& folder : folders)
    if (::rmdir(Join(root, folder).c_str()) != 0 && errno != ENOENT) return false;
  return ::rmdir(Join(root, path).c_str()) == 0;
}

// Whether an old version's folder stays: the new version lists it in the same spelling, or in another spelling that
// is the same folder on disk (a filesystem that ignores case).
bool FolderStays(const std::string& root, const Lists& lists, std::string_view path) {
  const auto found = lists.NewEntry(epic::FoldCase(path));
  if (!found.dir) return false;
  if (!found.spelling || *found.spelling == path) return true;
  struct stat old_info {}, new_info {};
  if (::lstat(Join(root, path).c_str(), &old_info) != 0 || ::lstat(Join(root, *found.spelling).c_str(), &new_info) != 0)
    return true;
  return old_info.st_dev == new_info.st_dev && old_info.st_ino == new_info.st_ino;
}

bool SameFileOnDisk(const std::string& left, const std::string& right) {
  struct stat a {}, b {};
  if (::lstat(left.c_str(), &a) != 0 || ::lstat(right.c_str(), &b) != 0) return true;  // nothing to tell apart
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

// `from` renamed to `to` when it is still there.
bool MoveIfPresent(const std::string& from, const std::string& to) {
  if (!Present(from)) return true;
  if (!IsRegular(from)) return false;
  return std::rename(from.c_str(), to.c_str()) == 0;
}

// The new build's manifest (named by its SHA-1) moved into the live manifests folder; the other builds' manifests
// there go. Only when the work folder still has it: a finish carried on after the move finds it in place.
// The new plan's manifests (the base game's and each DLC's, #1483, by SHA-1) go into place; any other goes.
bool MoveManifests(const std::string& from, const std::string& to, const std::vector<std::string>& keep) {
  const auto kept = [&keep](const std::string& name) { return std::find(keep.begin(), keep.end(), name) != keep.end(); };
  if (!Present(from)) return true;
  if (!IsDirectory(from) || !EnsureFolder(to)) return false;
  std::vector<std::string> names;
  if (!Names(from, &names)) return false;
  for (const auto& name : names) {
    const auto source = Join(from, name);
    if (!IsRegular(source)) continue;  // the sweep at the end takes it
    if (kept(name)) {
      if (std::rename(source.c_str(), Join(to, name).c_str()) != 0) return false;
    } else if (std::remove(source.c_str()) != 0 && errno != ENOENT) {
      return false;
    }
  }
  if (keep.empty() || !IsRegular(Join(to, keep.front()))) return true;
  names.clear();
  if (!Names(to, &names)) return true;
  for (const auto& name : names)
    if (!kept(name) && IsRegular(Join(to, name))) std::remove(Join(to, name).c_str());
  return true;
}

bool ValidRoot(const std::string& root) {
  return root.size() >= 2 && root.front() == '/' && root.back() != '/' && root.find("/..") == std::string::npos;
}

}  // namespace

bool EpicUpdatePath(std::string_view path) {
  if (path.empty() || path.size() > epic::kMaxPathBytes) return false;
  const auto norm = epic::NormalizePath(path);
  if (!norm || *norm != path) return false;
  return !epic::IsReservedName(path.substr(0, path.find('/')));
}

bool EpicUpdateStaged(const std::string& root) {
  if (!ValidRoot(root) || !IsDirectory(root)) return false;
  const auto state = installs::ReadUpdateState(root);
  if (!state || state->phase != installs::UpdatePhase::kStaging) return false;
  const auto work = Join(root, epic::kUpdateDirName);
  if (!IsDirectory(work) || !IsRegular(Join(work, epic::kUpdateStagedName)) ||
      !IsRegular(Join(work, epic::kUpdateOldName)) || !IsRegular(Join(work, epic::kUpdateFilesName)))
    return false;
  const auto record = installs::ReadInstallRecord(Join(work, kEpicUpdateRecordName));
  if (!record || !record->epic) return false;
  const auto header = epic::ReadPlanHeader(epic::UpdateLayout(root).plan);
  if (!header || header->build_version != record->epic->build_version ||
      header->manifest_sha1 != record->epic->manifest_sha1 || header->catalog_item_id != record->epic->catalog_item_id)
    return false;
  // The same DLC builds as the plan staged (#1483): a record from another staging is not put in place.
  const auto& builds = record->epic->dlc_builds;
  if (builds.size() != header->dlc.size()) return false;
  for (std::size_t i = 0; i < builds.size(); ++i) {
    if (builds[i].catalog_item_id != header->dlc[i].catalog_item_id ||
        builds[i].build_version != header->dlc[i].build_version ||
        builds[i].manifest_sha1 != header->dlc[i].manifest_sha1)
      return false;
  }
  return true;
}

bool EpicUpdateFoldersClear(const std::string& root) {
  if (!ValidRoot(root)) return false;
  const auto work = Join(root, epic::kUpdateDirName);
  if (!IsDirectory(work)) return false;
  Lists lists;
  if (!ReadLists(work, &lists)) return false;
  ListCursor staged(Join(work, epic::kUpdateStagedName), true);
  if (!staged.open()) return false;
  std::uint64_t skipped = 0;
  ListedPath entry;
  while (staged.Next(&entry, &skipped)) {
    if (!Parent(entry.path).empty() && !MakeGameDirs(root, Parent(entry.path), lists, false)) return false;
    // A folder where the file now goes: only the old version's files may be in it.
    if (IsDirectory(Join(root, entry.path)) && !ClearFolderForFile(root, entry.path, lists, false)) return false;
  }
  if (staged.failed()) return false;
  for (std::size_t i = 0; i < lists.new_list.size(); ++i) {
    const auto listed = lists.new_list.at(i);
    if (listed.kind == 'd' && !MakeGameDirs(root, std::string(listed.path), lists, false)) return false;
  }
  return true;
}

EpicApplyResult ApplyEpicUpdate(const std::string& root, const std::atomic<bool>& cancel, const EpicUpdateHooks& hooks) {
  EpicApplyResult result;
  const auto fail = [&result](Error error) {
    result.error = error;
    return result;
  };
  if (!ValidRoot(root) || !IsDirectory(root)) return fail(Error::kProtocol);
  auto state = installs::ReadUpdateState(root);
  if (!state || state->phase == installs::UpdatePhase::kStaging) return fail(Error::kProtocol);
  const auto work = Join(root, epic::kUpdateDirName);
  if (!IsDirectory(work)) return fail(Error::kStorage);
  const auto staging = Join(work, epic::kUpdateStagingName);
  const auto staged_path = Join(work, epic::kUpdateStagedName);
  const auto set_phase = [&](installs::UpdatePhase phase) {
    state->phase = phase;
    return WriteSynced(Join(work, installs::kUpdateStateName), installs::FormatUpdateState(*state));
  };

  // The old list goes once the deletion is done; after that the lists aren't needed. The staged list is read a line at
  // a time: once to replace (or, carrying on at deleting, to note what was replaced) and once to clear the staging.
  const bool deleted = !Present(Join(work, epic::kUpdateOldName));
  Lists lists;
  if (!deleted) {
    if (!ReadLists(work, &lists)) return fail(Error::kStorage);
    result.skipped += lists.skipped;
  }
  // The staged files in place, by what they are on disk: an old spelling exFAT takes for one of them (a case its
  // folding has and FoldCase hasn't) is that file, never removed. Noted while replacing, from the same read of the
  // staged list, or read from it when the apply carries on at deleting.
  struct Replaced {
    std::vector<std::pair<dev_t, ino_t>> files;
    bool noted = false;
    void Note(const std::string& path) {
      struct stat info {};
      if (::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode)) files.push_back({info.st_dev, info.st_ino});
    }
  } replaced;

  // 1. Replacing: each staged file over the game's. One already moved (no staged copy left) is done: the game's copy is
  // the new build's (its plan's size and SHA-1), or the update stops here rather than name a build the game doesn't hold.
  if (state->phase == installs::UpdatePhase::kReplacing && !deleted) {
    // The plan's files by their key (two hashes; no path held), the last of a key's entries kept as before: a size and
    // SHA-1 to match.
    struct Planned {
      std::pair<std::uint64_t, std::uint64_t> key;
      std::uint64_t size;
      epic::Sha1Digest sha1;
    };
    const auto key_of = [](std::string_view path) {
      const auto folded = epic::FoldCase(path);
      return std::make_pair(KeyHash(folded), KeyHash2(folded));
    };
    const auto by_key = [](const Planned& left, const Planned& right) { return left.key < right.key; };
    std::vector<Planned> planned;
    bool plan_read = false;
    ListCursor staged(staged_path, true);
    if (!staged.open()) return fail(Error::kStorage);
    ListedPath entry;
    while (staged.Next(&entry, &result.skipped)) {
      if (cancel.load()) return fail(Error::kCanceled);
      const auto source = Join(staging, entry.path);
      const auto target = Join(root, entry.path);
      if (!Present(source)) {
        if (!plan_read) {
          plan_read = true;
          if (!epic::ReadPlanFiles(epic::UpdateLayout(root).plan, nullptr,
                                   [&](const std::string& path, std::uint64_t size, const epic::Sha1Digest& sha1) {
                                     planned.push_back({key_of(path), size, sha1});
                                   }))
            return fail(Error::kStorage);
          // In plan order within a key, then the last of each key kept.
          std::stable_sort(planned.begin(), planned.end(), by_key);
          std::vector<Planned> last;
          for (std::size_t i = 0; i < planned.size(); ++i)
            if (i + 1 == planned.size() || planned[i + 1].key != planned[i].key) last.push_back(planned[i]);
          planned.swap(last);
        }
        const Planned wanted{key_of(entry.path), 0, {}};
        const auto found = std::lower_bound(planned.begin(), planned.end(), wanted, by_key);
        if (found == planned.end() || found->key != wanted.key || !RealParents(root, entry.path) ||
            !epic::FileMatches(target, found->size, found->sha1))
          return fail(Error::kStorage);
        replaced.Note(target);
        continue;
      }
      if (!IsRegular(source) || !RealParents(staging, entry.path)) {
        ++result.skipped;
        replaced.Note(target);
        continue;
      }
      const auto parent = Parent(entry.path);
      if (!parent.empty() && !MakeGameDirs(root, parent, lists)) return fail(Error::kStorage);
      if (IsDirectory(target) && !ClearFolderForFile(root, entry.path, lists)) return fail(Error::kStorage);
      if (std::rename(source.c_str(), target.c_str()) != 0) return fail(Error::kStorage);
      replaced.Note(target);
      ++result.replaced;
      if (hooks.replaced) hooks.replaced(std::string(entry.path));
    }
    if (staged.failed()) return fail(Error::kStorage);
    replaced.noted = true;
    // Folders the new version lists, empty ones included.
    for (std::size_t i = 0; i < lists.new_list.size(); ++i) {
      const auto listed = lists.new_list.at(i);
      if (listed.kind == 'd' && !MakeGameDirs(root, std::string(listed.path), lists)) return fail(Error::kStorage);
    }
    if (!set_phase(installs::UpdatePhase::kDeleting)) return fail(Error::kStorage);
  }

  // 2. Deleting: the old version's files the new one doesn't have; one the new version names in another spelling goes
  // too, unless it is the same file (a filesystem that ignores case).
  if (!deleted) {
    if (!replaced.noted) {
      ListCursor staged(staged_path, true);
      if (!staged.open()) return fail(Error::kStorage);
      ListedPath entry;
      while (staged.Next(&entry, &result.skipped)) replaced.Note(Join(root, entry.path));
      if (staged.failed()) return fail(Error::kStorage);
    }
    std::sort(replaced.files.begin(), replaced.files.end());
    FolderSet folders;
    for (std::size_t i = 0; i < lists.old_list.size(); ++i) {
      if (cancel.load()) return fail(Error::kCanceled);
      const auto entry = lists.old_list.at(i);
      if (entry.kind == 'd') {
        if (!FolderStays(root, lists, entry.path)) folders.AddFolder(entry.path);
        continue;
      }
      const auto key = epic::FoldCase(entry.path);
      const auto old_path = Join(root, entry.path);
      const auto found = lists.NewEntry(key);
      if (found.file) {
        if (!found.spelling || *found.spelling == entry.path || SameFileOnDisk(old_path, Join(root, *found.spelling)))
          continue;
      } else if (found.dir) {
        continue;  // made a folder while replacing
      }
      if (IsDirectory(old_path)) continue;
      // A folder above it became a link: what it leads to is not the game's.
      if (!RealParents(root, entry.path)) continue;
      if (struct stat info {}; ::lstat(old_path.c_str(), &info) == 0 &&
                               std::binary_search(replaced.files.begin(), replaced.files.end(),
                                                  std::make_pair(info.st_dev, info.st_ino)))
        continue;
      if (std::remove(old_path.c_str()) == 0) {
        ++result.deleted;
      } else if (errno != ENOENT && errno != ENOTDIR) {
        return fail(Error::kStorage);
      }
      folders.Add(entry.path);
    }
    // Folders left empty, deepest first; a folder the new version has, or holding anything, stays.
    for (const auto& folder : folders.Ordered())
      if (EpicUpdatePath(folder) && !FolderStays(root, lists, folder) && RealParents(root, folder))
        ::rmdir(Join(root, folder).c_str());
    // The game's launch was set up from the old build (its files and its record, which epic-launch.txt is made from):
    // it is made again before the game next starts.
    if (!WriteSynced(Join(root, installs::kFilesChangedName), "v1\n")) return fail(Error::kStorage);
    if (std::remove(Join(work, epic::kUpdateOldName).c_str()) != 0 && errno != ENOENT) return fail(Error::kStorage);
  }

  // 3. The new build's plan, manifest and file list into place.
  const auto work_epic = Join(work, kWorkEpicDir);
  const auto live_epic = Join(root, epic::kEpicDirName);
  if (!EnsureFolder(live_epic)) return fail(Error::kStorage);
  std::vector<std::string> keep;  // the base game's first
  {
    const auto staged_plan = Join(work_epic, "plan");
    const auto header = epic::ReadPlanHeader(Present(staged_plan) ? staged_plan : Join(root, epic::kPlanPath));
    if (header) {
      keep.push_back(header->manifest_sha1);
      for (const auto& dlc : header->dlc) keep.push_back(dlc.manifest_sha1);
    }
  }
  // The plan's language goes with it (epic/installer.cpp), ahead of it as when it was saved.
  if (!MoveIfPresent(Join(work_epic, "plan.language"), Join(root, std::string(epic::kPlanPath) + ".language")) ||
      !MoveIfPresent(Join(work_epic, "plan"), Join(root, epic::kPlanPath)) ||
      !MoveManifests(Join(work_epic, "manifests"), Join(live_epic, "manifests"), keep) ||
      !MoveIfPresent(Join(work, epic::kUpdateFilesName), Join(root, epic::kFileListName)))
    return fail(Error::kStorage);

  // 4. The record: it says the game holds the new build.
  if (!MoveIfPresent(Join(work, kEpicUpdateRecordName), Join(root, installs::kInstallRecordName)))
    return fail(Error::kStorage);
  SyncFolder(root);

  // 5. The work folder: the staged files by their list (the console's readdir is unreliable), the journal, epic/, the
  // lists, and the state last. Without the state the game is updated; a folder the sweep
  // leaves goes at uninstall.
  {
    ListCursor leftovers(staged_path, true);
    std::uint64_t ignored = 0;
    FolderSet folders;
    ListedPath entry;
    while (leftovers.Next(&entry, &ignored)) {
      if (!RealParents(staging, entry.path)) continue;
      std::remove(Join(staging, entry.path).c_str());
      folders.Add(entry.path);
    }
    for (const auto& folder : folders.Ordered()) ::rmdir(Join(staging, folder).c_str());
  }
  ::rmdir(staging.c_str());
  std::remove(Join(work, kWorkJournal).c_str());
  (void)RemoveTree(work_epic);
  for (const char* name : {epic::kUpdateStagedName, epic::kUpdatePathsName, epic::kUpdateFilesName, epic::kUpdateOldName})
    std::remove(Join(work, name).c_str());
  if (std::remove(Join(work, installs::kUpdateStateName).c_str()) != 0 && errno != ENOENT)
    return fail(Error::kStorage);
  (void)RemoveTree(work);

  const auto record = installs::ReadInstallRecord(Join(root, installs::kInstallRecordName));
  result.install_bytes = record ? record->install_bytes : 0;
  result.error = Error::kNone;
  return result;
}

bool DiscardEpicUpdate(const std::string& root, std::string* failure) {
  return steam::DiscardManagedUpdate(root, failure);
}

}  // namespace playden::stores
