#include "steam/backend/cloud_sync.h"

#include "steam/backend/app_info.h"
#include "steam/backend/zip_file.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if !PLAYDEN_PLATFORM_PS5
#include <sys/time.h>
#endif

#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <utility>

namespace playden::steam::cloud {
namespace {

constexpr std::uint32_t kSessionDeadlineMs = 300'000;
// How long a transfer may go without a byte. It has no total limit: a large save on a slow line takes as long as it
// takes (#1541), and the Steam session is kept alive meanwhile, every kKeepSessionSeconds.
constexpr std::uint32_t kTransferStallMs = 60'000;
constexpr std::chrono::seconds kKeepSessionSeconds{5};
static_assert(kMaxRemoteFileBytes < kMaxHttpCloudSaveBytes);
// What a file on its way here is called; Enumerate skips such names.
constexpr const char* kPartialSuffix = ".playden-partial";
constexpr const char* kBaselineFile = "cloud-baseline.txt";
constexpr const char* kIndexFile = "cloud-index.txt";
constexpr const char* kClientIdFile = "cloud-client-id.txt";
constexpr const char* kBackupFolder = "backup";
// One folder per sync that replaced something, named by its Unix time. The suffix marks a sync that needed no choice. A
// bare time is a backup of the player's own choice (which saves to keep, or deleting them here), or one from before the
// two were told apart (#1645), which may be either. Each kind keeps its newest few, so routine syncs never push out
// what a choice replaced.
constexpr const char* kRoutineBackupSuffix = "-sync";
constexpr std::size_t kKeptChoiceBackups = 5;
constexpr std::size_t kKeptRoutineBackups = 5;

std::string Hex(const std::uint8_t* data, std::size_t size) {
  static const char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(size * 2);
  for (std::size_t index = 0; index < size; ++index) {
    text.push_back(digits[data[index] >> 4]);
    text.push_back(digits[data[index] & 15]);
  }
  return text;
}

std::optional<std::vector<std::uint8_t>> Unhex(const std::string& text) {
  if (text.size() % 2) return std::nullopt;
  std::vector<std::uint8_t> bytes;
  for (std::size_t index = 0; index < text.size(); index += 2) {
    unsigned value = 0;
    if (std::sscanf(text.c_str() + index, "%2x", &value) != 1) return std::nullopt;
    bytes.push_back(static_cast<std::uint8_t>(value));
  }
  return bytes;
}

bool IsDirectory(const std::string& path) {
  struct stat info {};
  return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool MakeDirectories(const std::string& path) {
  for (std::size_t slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1)) {
    const auto prefix = path.substr(0, slash);
    if (!IsDirectory(prefix) && mkdir(prefix.c_str(), 0777) != 0 && !IsDirectory(prefix)) return false;
  }
  return IsDirectory(path) || mkdir(path.c_str(), 0777) == 0 || IsDirectory(path);
}

std::string Parent(const std::string& path) {
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos || slash == 0 ? std::string() : path.substr(0, slash);
}

// Worker threads on the console have small stacks: file buffers live on the heap.
constexpr std::size_t kReadChunk = 64 * 1024;

std::optional<std::vector<std::uint8_t>> ReadFile(const std::string& path, std::uint64_t limit) {
  struct stat info {};
  if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || static_cast<std::uint64_t>(info.st_size) > limit)
    return std::nullopt;
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return std::nullopt;
  std::vector<std::uint8_t> data;
  data.reserve(static_cast<std::size_t>(info.st_size));
  std::vector<std::uint8_t> buffer(kReadChunk);
  std::size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
    if (data.size() + read > limit) {
      std::fclose(file);
      return std::nullopt;
    }
    data.insert(data.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read));
  }
  const bool failed = std::ferror(file) != 0;
  std::fclose(file);
  if (failed) return std::nullopt;
  return data;
}

bool WriteFileAtomic(const std::string& path, const std::vector<std::uint8_t>& data) {
  if (!MakeDirectories(Parent(path))) return false;
  const auto temporary = path + ".playden-partial";
  FILE* file = std::fopen(temporary.c_str(), "wb");
  if (!file) return false;
  const bool written = data.empty() || std::fwrite(data.data(), 1, data.size(), file) == data.size();
  if (std::fclose(file) != 0 || !written) {
    std::remove(temporary.c_str());
    return false;
  }
  if (std::rename(temporary.c_str(), path.c_str()) != 0) {
    std::remove(temporary.c_str());
    return false;
  }
  return true;
}

// Runs between the blocks of long file work; false stops it.
using Tick = std::function<bool()>;

// A file on its way to its place: removed unless it got there.
struct StagedFile {
  std::string path;
  StagedFile() = default;
  explicit StagedFile(std::string value) : path(std::move(value)) {}
  StagedFile(StagedFile&& other) noexcept : path(std::exchange(other.path, {})) {}
  StagedFile& operator=(StagedFile&& other) noexcept {
    std::swap(path, other.path);
    return *this;
  }
  ~StagedFile() {
    if (path.empty()) return;
    const int kept = errno;
    std::remove(path.c_str());
    errno = kept;
  }
  bool MoveTo(const std::string& target) {
    if (std::rename(path.c_str(), target.c_str()) != 0) return false;
    path.clear();
    return true;
  }
};

// WriteFileAtomic from another file, in blocks: saves can be too large for the console's heap (#1541). Leaves errno set.
bool CopyFileAtomic(const std::string& source, const std::string& target, const Tick& tick) {
  if (!MakeDirectories(Parent(target))) return false;
  FILE* in = std::fopen(source.c_str(), "rb");
  if (!in) return false;
  StagedFile staged(target + kPartialSuffix);
  FILE* out = std::fopen(staged.path.c_str(), "wb");
  bool ok = out != nullptr;
  int error = errno;
  std::vector<std::uint8_t> buffer(kReadChunk);
  while (ok) {
    if (tick && !tick()) {
      ok = false;
      error = ECANCELED;
      break;
    }
    const auto read = std::fread(buffer.data(), 1, buffer.size(), in);
    if (read == 0) {
      ok = std::ferror(in) == 0;
      if (!ok) error = errno;
      break;
    }
    ok = std::fwrite(buffer.data(), 1, read, out) == read;
    if (!ok) error = errno;
  }
  std::fclose(in);
  if (out && std::fclose(out) != 0 && ok) {
    ok = false;
    error = errno;
  }
  if (ok) return staged.MoveTo(target);
  errno = error;
  return false;
}

// Keeps a staged file somewhere else, which may be another drive.
bool KeepFile(StagedFile* file, const std::string& target, const Tick& tick) {
  return MakeDirectories(Parent(target)) && (file->MoveTo(target) || CopyFileAtomic(file->path, target, tick));
}

void SetModified(const std::string& path, std::uint64_t unix_seconds) {
#if PLAYDEN_PLATFORM_PS5
  (void)path;
  (void)unix_seconds;
#else
  if (unix_seconds == 0) return;
  struct timeval times[2] = {{static_cast<time_t>(unix_seconds), 0}, {static_cast<time_t>(unix_seconds), 0}};
  utimes(path.c_str(), times);
#endif
}

std::string RootFolder(const GameSaveLocation& location, SaveRoot root) {
  return root == SaveRoot::kGame ? location.game_root : location.prefix_root;
}

// The file or folder a path below a root names on this device. The emulator's Steam storage in the bottle stands for the
// account's Steam storage, which is elsewhere when steam_user_root says so (an Online game: Valve's client folder).
std::string Physical(const GameSaveLocation& location, SaveRoot root, const std::string& path) {
  const std::string steam = kEmulatorUserData;
  if (root == SaveRoot::kPrefix && !location.steam_user_root.empty() && !location.prefix_root.empty() &&
      path.compare(0, steam.size(), steam) == 0 && (path.size() == steam.size() || path[steam.size()] == '/'))
    return location.steam_user_root + path.substr(steam.size());
  const auto base = RootFolder(location, root);
  return path.empty() ? base : base + "/" + path;
}

std::string Absolute(const GameSaveLocation& location, const LocalSavePath& local) {
  return Physical(location, local.root, local.path);
}

// Where the account's Steam storage is on this device, as the baseline records it: empty for the emulator's folder in the
// bottle, which stays the same folder when the bottle moves (Keep saves renames it).
std::string SteamUserFolder(const GameSaveLocation& location) {
  return location.prefix_root.empty() ? std::string() : location.steam_user_root;
}

bool InSteamUserFolder(const SaveRule& rule) {
  const std::string steam = kEmulatorUserData;
  return rule.root == SaveRoot::kPrefix && rule.directory.compare(0, steam.size(), steam) == 0 &&
         (rule.directory.size() == steam.size() || rule.directory[steam.size()] == '/');
}

// Why Fingerprint has nothing: a file that is there but can't be read, or is too large, is not a missing one. Taken for
// missing, the Cloud's older copy would replace it.
enum class NoFingerprint { kMissing, kTooLarge, kUnreadable };

// Size and SHA-1 of a file, hashed in chunks so large saves are never held in memory whole.
std::optional<FileFact> Fingerprint(const std::string& path, NoFingerprint* why = nullptr, const Tick& tick = {}) {
  NoFingerprint ignored;
  if (!why) why = &ignored;
  *why = NoFingerprint::kMissing;
  struct stat info {};
  if (stat(path.c_str(), &info) != 0) {
    if (errno != ENOENT && errno != ENOTDIR) *why = NoFingerprint::kUnreadable;
    return std::nullopt;
  }
  if (!S_ISREG(info.st_mode)) return std::nullopt;
  *why = NoFingerprint::kTooLarge;
  if (static_cast<std::uint64_t>(info.st_size) > kMaxRemoteFileBytes) return std::nullopt;
  *why = NoFingerprint::kUnreadable;
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return std::nullopt;
  mbedtls_sha1_context context;
  mbedtls_sha1_init(&context);
  mbedtls_sha1_starts(&context);
  std::vector<std::uint8_t> buffer(kReadChunk);
  std::uint64_t size = 0;
  std::size_t read = 0;
  bool stopped = false;
  while (!(stopped = tick && !tick()) && (read = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
    mbedtls_sha1_update(&context, buffer.data(), read);
    size += read;
  }
  const bool failed = stopped || std::ferror(file) != 0 || size > kMaxRemoteFileBytes;
  std::fclose(file);
  FileFact fact;
  fact.sha1.resize(20);
  mbedtls_sha1_finish(&context, fact.sha1.data());
  mbedtls_sha1_free(&context);
  if (failed) return std::nullopt;
  fact.present = true;
  fact.size = size;
  fact.time = static_cast<std::uint64_t>(info.st_mtime);
  return fact;
}

// Files below a rule's folder (relative to the save root). Playden's own staging names are skipped.
void Enumerate(const GameSaveLocation& location, SaveRoot root, const std::string& relative, bool recursive, int depth,
               std::vector<std::string>* out) {
  if (depth > 16 || out->size() >= kMaxLocalSaveFiles) return;
  const auto folder = Physical(location, root, relative);
  DIR* directory = opendir(folder.c_str());
  if (!directory) return;
  while (dirent* entry = readdir(directory)) {
    const std::string name = entry->d_name;
    if (name == "." || name == ".." || name.rfind(".playden", 0) == 0 ||
        name.find(".playden-partial") != std::string::npos)
      continue;
    const auto child = relative.empty() ? name : relative + "/" + name;
    struct stat info {};
    if (stat((folder + "/" + name).c_str(), &info) != 0) continue;
    if (S_ISDIR(info.st_mode)) {
      if (recursive) Enumerate(location, root, child, recursive, depth + 1, out);
    } else if (S_ISREG(info.st_mode)) {
      out->push_back(child);
      if (out->size() >= kMaxLocalSaveFiles) break;
    }
  }
  closedir(directory);
}

struct Baseline {
  bool loaded = false;
  std::string account_key;
  std::uint64_t change_number = 0;
  std::map<std::string, FileFact> files;  // by lowercased remote name
  bool uploaded = false;  // this console has changed this game's Cloud saves before
  // Where the account's Steam storage was (SteamUserFolder) when the files were in step; empty for the emulator's folder
  // in the bottle, as in every baseline from before it was recorded.
  std::string steam_user;
};

std::string Lower(std::string text) {
  for (auto& value : text) value = static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
  return text;
}

Baseline LoadBaseline(const std::string& state_root) {
  Baseline baseline;
  FILE* file = std::fopen((state_root + "/" + kBaselineFile).c_str(), "r");
  if (!file) return baseline;
  std::vector<char> buffer(8192);
  char* line = buffer.data();
  bool header = std::fgets(line, static_cast<int>(buffer.size()), file) && std::strncmp(line, "version=1", 9) == 0;
  while (header && std::fgets(line, static_cast<int>(buffer.size()), file)) {
    std::string text(line, std::strcspn(line, "\r\n"));
    if (text.rfind("account=", 0) == 0) baseline.account_key = text.substr(8);
    else if (text.rfind("change=", 0) == 0) baseline.change_number = std::strtoull(text.c_str() + 7, nullptr, 10);
    else if (text == "uploaded=1") baseline.uploaded = true;
    else if (text.rfind("steam_user=", 0) == 0) baseline.steam_user = text.substr(11);
    else {
      const auto first = text.find('\t');
      const auto second = first == std::string::npos ? std::string::npos : text.find('\t', first + 1);
      if (second == std::string::npos) continue;
      FileFact fact;
      fact.present = true;
      const auto sha = Unhex(text.substr(0, first));
      if (!sha || sha->size() != 20) continue;
      fact.sha1 = *sha;
      fact.size = std::strtoull(text.c_str() + first + 1, nullptr, 10);
      baseline.files[Lower(text.substr(second + 1))] = std::move(fact);
    }
  }
  std::fclose(file);
  baseline.loaded = header && !baseline.account_key.empty();
  return baseline;
}

bool SaveBaseline(const std::string& state_root, const std::string& account_key, std::uint64_t change_number,
                  const std::vector<std::pair<std::string, FileFact>>& files, bool uploaded, const std::string& steam_user) {
  std::string text = "version=1\naccount=" + account_key + "\nchange=" + std::to_string(change_number) + "\n" +
                     (uploaded ? "uploaded=1\n" : "") + (steam_user.empty() ? "" : "steam_user=" + steam_user + "\n");
  for (const auto& [name, fact] : files)
    text += Hex(fact.sha1.data(), fact.sha1.size()) + "\t" + std::to_string(fact.size) + "\t" + name + "\n";
  return WriteFileAtomic(state_root + "/" + kBaselineFile, std::vector<std::uint8_t>(text.begin(), text.end()));
}

std::uint64_t ClientId(const std::string& state_root) {
  const auto path = state_root + "/" + kClientIdFile;
  if (const auto data = ReadFile(path, 64)) {
    const std::string text(data->begin(), data->end());
    if (const auto value = std::strtoull(text.c_str(), nullptr, 10); value != 0) return value;
  }
  // Not std::random_device: on the console it goes through libc arc4random, and with exceptions off any
  // failure aborts Playden. The first Cloud upload, the first caller, crashed here or just after (#35).
  // Any non-zero value works; it only tells Steam which client this is.
  std::uint64_t value = 0;
  if (const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC); fd >= 0) {
    if (read(fd, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value))) value = 0;
    close(fd);
  }
  if (value == 0)
    value = static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count()) ^
            (static_cast<std::uint64_t>(getpid()) << 48);
  if (value == 0) value = 1;
  const auto text = std::to_string(value) + "\n";
  WriteFileAtomic(path, std::vector<std::uint8_t>(text.begin(), text.end()));
  return value;
}

bool SameContent(const FileFact& left, const FileFact& right) {
  return left.present && right.present && left.size == right.size && left.sha1 == right.sha1;
}

// Signed transfer URLs from Steam: a plain host name (optionally with a port) and an absolute path.
std::optional<std::string> TransferUrl(bool https, const std::string& host, const std::string& path) {
  if (host.empty() || host.size() > 253 || path.empty() || path.front() != '/') return std::nullopt;
  for (const char value : host)
    if (!(std::isalnum(static_cast<unsigned char>(value)) || value == '.' || value == '-' || value == ':')) return std::nullopt;
  for (const char value : path)
    if (static_cast<unsigned char>(value) <= 0x20 || value == '#') return std::nullopt;
  return std::string(https ? "https://" : "http://") + host + path;
}

// A backup's whole tree, however deep its saves are.
void RemoveBackup(const std::string& root) {
  std::vector<std::string> stack = {root}, files, directories;
  while (!stack.empty()) {
    const auto current = stack.back();
    stack.pop_back();
    directories.push_back(current);
    if (DIR* directory = opendir(current.c_str())) {
      while (dirent* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        struct stat info {};
        const auto path = current + "/" + name;
        (lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) ? stack : files).push_back(path);
      }
      closedir(directory);
    }
  }
  for (const auto& file : files) std::remove(file.c_str());
  for (auto it = directories.rbegin(); it != directories.rend(); ++it) rmdir(it->c_str());  // deepest first
}

// Gives up a choice's protected backup when the choice failed before it replaced anything: it is tried again, and its
// copies must not push out an older choice's.
void MakeRoutine(std::string* backup_root) {
  if (std::rename(backup_root->c_str(), (*backup_root + kRoutineBackupSuffix).c_str()) == 0)
    *backup_root += kRoutineBackupSuffix;
}

// Removes the oldest backups of each kind. Any other name in the folder is the player's own and stays.
void PruneBackups(const std::string& state_root) {
  std::vector<std::string> choices, routine;
  const auto folder = state_root + "/" + kBackupFolder;
  if (DIR* directory = opendir(folder.c_str())) {
    while (dirent* entry = readdir(directory)) {
      const std::string name = entry->d_name;
      const auto digits = std::min(name.find_first_not_of("0123456789"), name.size());
      if (digits == 0) continue;
      if (digits == name.size()) choices.push_back(name);
      else if (name.compare(digits, std::string::npos, kRoutineBackupSuffix) == 0) routine.push_back(name);
    }
    closedir(directory);
  }
  const auto prune = [&folder](std::vector<std::string>& names, std::size_t kept) {
    // By time: a console whose clock was not set made shorter names.
    std::sort(names.begin(), names.end(), [](const std::string& left, const std::string& right) {
      return left.size() != right.size() ? left.size() < right.size() : left < right;
    });
    for (std::size_t index = 0; index + kept < names.size(); ++index) RemoveBackup(folder + "/" + names[index]);
  };
  prune(choices, kKeptChoiceBackups);
  prune(routine, kKeptRoutineBackups);
}

std::string Plural(std::size_t count, const char* one, const char* many) {
  return std::to_string(count) + " " + (count == 1 ? one : many);
}

// ---- The index: what the last full check saw, so the quick check needs neither Steam's app info
// nor hashing. One file per game next to the baseline:
//   version=1, account=<key>, change=<n>
//   rule<TAB><g|p><TAB><recursive 0|1><TAB><directory><TAB><pattern><TAB><cloud prefix>
//   file<TAB><g|p><TAB><size><TAB><mtime><TAB><path>

struct LocalStamp {
  std::uint64_t size = 0;
  std::int64_t time = 0;
  bool operator==(const LocalStamp& other) const { return size == other.size && time == other.time; }
};
using LocalFiles = std::map<std::string, std::pair<LocalSavePath, LocalStamp>>;  // by LocalSavePath::key()

struct SaveIndex {
  bool loaded = false;
  std::string account_key;
  std::uint64_t change_number = 0;
  // The folders the files were found in: a reinstall (game folder back, new bottle) changes them.
  std::string game_root, prefix_root, steam_user_root;
  std::vector<SaveRule> rules;
  LocalFiles files;
};

bool SameFiles(const LocalFiles& left, const LocalFiles& right) {
  if (left.size() != right.size()) return false;
  for (const auto& [key, entry] : left) {
    const auto other = right.find(key);
    if (other == right.end() || !(other->second.second == entry.second)) return false;
  }
  return true;
}

// The save files a mapping covers on this device now: everything under each rule's folder plus the
// known paths (the console may not list some folders), with size and time. Roots that are not
// there (an uninstalled game's folder) are skipped.
LocalFiles ScanLocal(const GameSaveLocation& location, const SavePaths& paths, const std::vector<LocalSavePath>& known) {
  std::vector<LocalSavePath> candidates;
  for (const auto& rule : paths.rules()) {
    const auto root = RootFolder(location, rule.root);
    if (root.empty()) continue;
    std::vector<std::string> found;
    Enumerate(location, rule.root, rule.directory, rule.recursive, 0, &found);
    for (const auto& path : found) candidates.push_back({rule.root, path});
  }
  candidates.insert(candidates.end(), known.begin(), known.end());
  LocalFiles files;
  for (const auto& candidate : candidates) {
    if (files.size() >= kMaxLocalSaveFiles) break;
    if (RootFolder(location, candidate.root).empty() || files.count(candidate.key()) || !paths.RemoteFor(candidate)) continue;
    struct stat info {};
    if (stat(Absolute(location, candidate).c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
    files[candidate.key()] = {candidate, {static_cast<std::uint64_t>(info.st_size), static_cast<std::int64_t>(info.st_mtime)}};
  }
  return files;
}

std::vector<std::string> SplitTabs(const std::string& text, std::size_t fields) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (out.size() + 1 < fields) {
    const auto tab = text.find('\t', start);
    if (tab == std::string::npos) return {};
    out.push_back(text.substr(start, tab - start));
    start = tab + 1;
  }
  out.push_back(text.substr(start));  // the last field keeps any tabs
  return out;
}

bool WriteIndex(const GameSaveLocation& location, const std::string& account_key, std::uint64_t change_number,
                const std::vector<SaveRule>& rules, const LocalFiles& files) {
  const auto root = [](SaveRoot value) { return value == SaveRoot::kGame ? "g" : "p"; };
  std::string text = "version=1\naccount=" + account_key + "\nchange=" + std::to_string(change_number) + "\ngame_root=" +
                     location.game_root + "\nprefix_root=" + location.prefix_root + "\n" +
                     (location.steam_user_root.empty() ? "" : "steam_user_root=" + location.steam_user_root + "\n");
  for (const auto& rule : rules)
    text += std::string("rule\t") + root(rule.root) + "\t" + (rule.recursive ? "1" : "0") + "\t" + rule.directory + "\t" +
            rule.pattern + "\t" + rule.cloud_prefix + "\n";
  for (const auto& [key, entry] : files)
    text += std::string("file\t") + root(entry.first.root) + "\t" + std::to_string(entry.second.size) + "\t" +
            std::to_string(entry.second.time) + "\t" + entry.first.path + "\n";
  return WriteFileAtomic(location.state_root + "/" + kIndexFile, std::vector<std::uint8_t>(text.begin(), text.end()));
}

SaveIndex LoadIndex(const std::string& state_root) {
  SaveIndex index;
  const auto data = ReadFile(state_root + "/" + kIndexFile, 16 * 1024 * 1024);
  if (!data) return index;
  const std::string text(data->begin(), data->end());
  std::size_t start = 0;
  bool header = false;
  while (start < text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    const auto line = text.substr(start, end - start);
    start = end + 1;
    if (!header) {
      if (line != "version=1") return index;
      header = true;
    } else if (line.rfind("account=", 0) == 0) {
      index.account_key = line.substr(8);
    } else if (line.rfind("change=", 0) == 0) {
      index.change_number = std::strtoull(line.c_str() + 7, nullptr, 10);
    } else if (line.rfind("game_root=", 0) == 0) {
      index.game_root = line.substr(10);
    } else if (line.rfind("prefix_root=", 0) == 0) {
      index.prefix_root = line.substr(12);
    } else if (line.rfind("steam_user_root=", 0) == 0) {
      index.steam_user_root = line.substr(16);
    } else if (line.rfind("rule\t", 0) == 0) {
      const auto fields = SplitTabs(line.substr(5), 5);
      if (fields.size() != 5 || (fields[0] != "g" && fields[0] != "p")) return index;
      index.rules.push_back({fields[0] == "g" ? SaveRoot::kGame : SaveRoot::kPrefix, fields[2], fields[3], fields[1] == "1", fields[4]});
    } else if (line.rfind("file\t", 0) == 0) {
      const auto fields = SplitTabs(line.substr(5), 4);
      if (fields.size() != 4 || (fields[0] != "g" && fields[0] != "p") || fields[3].empty()) return index;
      const LocalSavePath path{fields[0] == "g" ? SaveRoot::kGame : SaveRoot::kPrefix, fields[3]};
      index.files[path.key()] = {path, {std::strtoull(fields[1].c_str(), nullptr, 10), std::strtoll(fields[2].c_str(), nullptr, 10)}};
    }
  }
  index.loaded = header && !index.account_key.empty() && !index.rules.empty();
  return index;
}

std::vector<LocalSavePath> Paths(const LocalFiles& files) {
  std::vector<LocalSavePath> out;
  for (const auto& [key, entry] : files) out.push_back(entry.first);
  return out;
}

}  // namespace

Action ResolvedAction(const Decision& decision, Resolution resolution) {
  if (decision.action != Action::kConflict || resolution == Resolution::kAutomatic) return decision.action;
  if (resolution == Resolution::kUseLocal) return decision.local_fact.present ? Action::kUpload : Action::kDeleteRemote;
  return decision.remote_fact.present ? Action::kDownload : Action::kDeleteLocal;
}

std::string AccountKey(std::uint64_t steam_id) {
  const std::string input = "steam:" + std::to_string(steam_id);
  std::uint8_t digest[32] = {};
  mbedtls_sha256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest, 0);
  return Hex(digest, sizeof(digest));
}

// A CM logon refused with AccessDenied. On 10 Oct Steam answered this both to a token it no longer
// accepted and, it seems, to logons it was limiting; Playden waits for its next run before trying the
// token again (cm_client.cpp).
constexpr const char* kSignInRefused =
    "Steam turned down the sign-in. Playden tries again next time it starts; if this keeps happening, use Settings, Account, Sign in again.";

namespace {

// Why a Cloud call could not use a Steam session, for the player: Steam asking for a pause, a name the
// console's DNS server would not resolve, no answer in time, an answer Playden could not read, and only
// then plain unreachable.
std::string SessionFailureMessage(CmError error, const CmFailure& failure) {
  switch (error) {
    case CmError::kNoSession: return "Sign in to Steam to sync saves.";
    case CmError::kRejected: return kSignInRefused;
    case CmError::kCanceled: return "Cloud sync stopped.";
    case CmError::kTimeout: return "Steam did not answer in time. Try again.";
    case CmError::kProtocol: return "Steam sent an answer Playden could not read. Try again.";
    default: break;
  }
  if (failure.stage == CmStage::kBackoff || failure.refused)
    return "Steam asked Playden to wait before connecting again. Try again in a few minutes.";
  if ((failure.stage == CmStage::kDirectory || failure.stage == CmStage::kConnect) &&
      failure.transport == HttpError::kNameResolutionFailed)
    return "The PS5 couldn't find Steam's servers. Check its DNS settings, then try again.";
  if (failure.transport == HttpError::kTimeout) return "Steam did not answer in time. Try again.";
  return "Steam is not reachable. Try again.";
}

// "error=network stage=connect transport=name_resolution_failed", for the log.
std::string SessionFailureDetail(const char* step, CmError error, const CmFailure& failure) {
  std::string detail = std::string(step) + " error=" + CmErrorName(error);
  if (const auto text = CmFailureText(failure); !text.empty()) detail += " " + text;
  return detail;
}

}  // namespace

CloudSync::CloudSync(CmClient& cm, HttpClient& http) {
  hooks_.session = [&cm](const StoredSession& session, std::uint32_t deadline_ms, const std::atomic<bool>& cancel,
                         const std::function<CmError(const CmClient::ServiceCall&, std::uint64_t)>& work) {
    return cm.WithServiceSession(session, deadline_ms, cancel, work);
  };
  hooks_.app_info = [&cm](const StoredSession& session, std::uint32_t app_id, const std::atomic<bool>& cancel,
                          CmError* error) -> std::optional<CloudSaveInfo> {
    const auto buffers = cm.FetchAppInfo(session, {app_id}, cancel);
    *error = buffers.error;
    if (buffers.error != CmError::kNone) return std::nullopt;
    const auto found = buffers.buffers.find(app_id);
    if (found == buffers.buffers.end()) return std::nullopt;
    if (const auto info = ParseAppInfo(app_id, found->second)) return info->cloud;
    return std::nullopt;
  };
  hooks_.http = [&http](const HttpRequest& request, const std::atomic<bool>& cancel) { return http.Perform(request, cancel); };
  hooks_.keep_session = [&cm](std::uint32_t deadline_ms) { cm.KeepServiceSession(deadline_ms); };
  hooks_.failure = [&cm] { return cm.last_failure(); };
}

CloudSync::CloudSync(CloudHooks hooks) : hooks_(std::move(hooks)) {}

#define PLAYDEN_CLOUD_TRACE(step) \
  do { if (hooks_.trace) hooks_.trace(step); } while (false)

CloudPlan CloudSync::Check(const StoredSession& session, const GameSaveLocation& location, const std::atomic<bool>& cancel) {
  CloudPlan plan;
  const auto fail = [&](PlanStatus status, std::string message, std::string detail = {}) {
    plan.status = status;
    plan.message = std::move(message);
    plan.detail = std::move(detail);
    plan.decisions.clear();
    return plan;
  };
  const auto failure = [&] { return hooks_.failure ? hooks_.failure() : CmFailure{}; };
  PLAYDEN_CLOUD_TRACE("app-info");
  CmError info_error = CmError::kNone;
  const auto info = hooks_.app_info(session, location.app_id, cancel, &info_error);
  if (info_error != CmError::kNone) {
    plan.canceled = info_error == CmError::kCanceled;
    const auto why = failure();
    return fail(PlanStatus::kFailed, SessionFailureMessage(info_error, why), SessionFailureDetail("app-info", info_error, why));
  }
  if (!info || !info->declared) return fail(PlanStatus::kUnsupported, "This game does not use Steam Cloud.");

  PLAYDEN_CLOUD_TRACE("list");
  std::optional<RemoteFileList> remote;
  std::uint64_t steam_id = 0;
  const auto listed = hooks_.session(session, kSessionDeadlineMs, cancel,
                                     [&](const CmClient::ServiceCall& call, std::uint64_t logged_on) {
    steam_id = logged_on;
    std::vector<std::uint8_t> reply;
    if (const auto error = call(kGetAppFileChangelist, EncodeChangelistRequest(location.app_id, 0), &reply, nullptr);
        error != CmError::kNone)
      return error;
    remote = DecodeChangelistResponse(reply);
    return remote ? CmError::kNone : CmError::kProtocol;
  });
  if (listed != CmError::kNone || !remote) {
    plan.canceled = listed == CmError::kCanceled;
    const auto why = failure();
    // The session itself could not be opened (the list request never ran): say why, as for the app info.
    if (listed != CmError::kNone && why.stage != CmStage::kNone && why.stage != CmStage::kRequest)
      return fail(PlanStatus::kFailed, SessionFailureMessage(listed, why), SessionFailureDetail("list", listed, why));
    if (listed == CmError::kRejected)
      return fail(PlanStatus::kFailed, "Steam refused the Cloud save list.", SessionFailureDetail("list", listed, why));
    return fail(PlanStatus::kFailed, "Steam did not return the Cloud save list. Try again.",
                SessionFailureDetail("list", listed == CmError::kNone ? CmError::kProtocol : listed, why));
  }

  PLAYDEN_CLOUD_TRACE("mapping");
  const auto mapping = BuildSaveMapping(*info, location.app_id, steam_id);
  if (!mapping.usable()) return fail(PlanStatus::kUnsupported, mapping.unresolved.empty() ? "This game has no Cloud save locations."
                                                                                     : mapping.unresolved.front());
  const SavePaths paths(mapping);
  plan.change_number = remote->change_number;
  plan.account_key = AccountKey(steam_id);
  auto baseline = LoadBaseline(location.state_root);
  const bool trusted = baseline.loaded && baseline.account_key == plan.account_key;
  if (!trusted) baseline.files.clear();
  plan.requires_account_confirmation = !trusted;
  // The account's Steam storage moved since the files were in step (the game was switched to or from Steam features =
  // Online): what the last sync knew is about the other folder, so its files sync as on a first sync here. Without this
  // the Cloud copies would look deleted here, and Playden would offer to delete them (#1435).
  const auto steam_user = SteamUserFolder(location);
  if (baseline.steam_user != steam_user)
    for (auto it = baseline.files.begin(); it != baseline.files.end();) {
      const auto local = paths.LocalFor(it->first);
      const bool moved = local && local->root == SaveRoot::kPrefix &&
                         InSteamUserFolder({SaveRoot::kPrefix, local->path, "*", true, ""});
      it = moved ? baseline.files.erase(it) : std::next(it);
    }

  // Every slot either side knows about, keyed by local identity.
  std::map<std::string, Decision> slots;
  std::set<std::string> unmapped_remote;
  std::set<std::string> too_large, unreadable;  // files no transfer may touch, on either side
  for (const auto& file : remote->files) {
    std::string error;
    const auto local = paths.LocalFor(file.name, &error);
    if (!local) {
      if (file.state == RemoteState::kPresent) unmapped_remote.insert(file.name);
      continue;
    }
    auto& slot = slots[local->key()];
    slot.remote_name = file.name;
    slot.local = *local;
    if (RootFolder(location, local->root).empty()) {
      // Its folder is not on this device (an uninstalled game's own folder): never written or deleted.
      slot.action = Action::kUnavailable;
      continue;
    }
    if (file.state == RemoteState::kPresent && file.raw_size > kMaxRemoteFileBytes) {
      slot.action = Action::kUnavailable;
      too_large.insert(local->key());
      continue;
    }
    if (file.state == RemoteState::kPresent) {
      slot.remote_fact = {true, file.sha1, file.raw_size, file.time_stamp};
      if (file.reupload_requested) slot.action = Action::kUpload;  // provisional; settled below
    } else if (file.state == RemoteState::kForgotten) {
      slot.action = Action::kUnavailable;
    }
  }
  PLAYDEN_CLOUD_TRACE("scan");
  // Local files under every rule's folder, plus the known names (the console may not list folders).
  std::vector<LocalSavePath> candidates;
  for (const auto& rule : paths.rules()) {
    std::vector<std::string> found;
    const auto root = RootFolder(location, rule.root);
    if (root.empty()) continue;
    Enumerate(location, rule.root, rule.directory, rule.recursive, 0, &found);
    for (const auto& path : found) candidates.push_back({rule.root, path});
  }
  for (const auto& [key, slot] : slots) candidates.push_back(slot.local);
  PLAYDEN_CLOUD_TRACE("fingerprint");
  std::set<std::string> seen;
  std::uint64_t scanned_bytes = 0;
  for (const auto& candidate : candidates) {
    if (!seen.insert(candidate.key()).second || RootFolder(location, candidate.root).empty()) continue;
    // A file the Cloud list already named is looked at even when its name can't be worked out from here (two rules for one
    // folder): left out, it would count as missing.
    const auto known = slots.find(candidate.key());
    const auto name = known != slots.end() ? std::optional<std::string>(known->second.remote_name) : paths.RemoteFor(candidate);
    if (!name) continue;
    NoFingerprint why;
    const auto fact = Fingerprint(Absolute(location, candidate), &why, [&cancel] { return !cancel.load(); });
    if (cancel.load()) {
      plan.canceled = true;
      return fail(PlanStatus::kFailed, "Cloud sync stopped.", "fingerprint canceled");
    }
    if (!fact && why == NoFingerprint::kMissing) continue;
    if (!fact) {
      (why == NoFingerprint::kTooLarge ? too_large : unreadable).insert(candidate.key());
      auto& slot = slots[candidate.key()];
      if (slot.remote_name.empty()) slot.remote_name = *name;
      slot.local = candidate;
      slot.action = Action::kUnavailable;
      continue;
    }
    scanned_bytes += fact->size;
    if (seen.size() > kMaxLocalSaveFiles || scanned_bytes > kMaxLocalSaveBytes)
      return fail(PlanStatus::kFailed, "This game's local saves are too large to sync.");
    auto& slot = slots[candidate.key()];
    if (slot.remote_name.empty()) slot.remote_name = *name;
    slot.local = candidate;
    slot.local_fact = *fact;
  }

  PLAYDEN_CLOUD_TRACE("plan");
  for (auto& [key, slot] : slots) {
    const bool reupload = slot.action == Action::kUpload;
    if (slot.action == Action::kUnavailable) {
      plan.decisions.push_back(slot);
      continue;
    }
    const auto& local = slot.local_fact;
    const auto& cloud = slot.remote_fact;
    const auto base_it = baseline.files.find(Lower(slot.remote_name));
    const FileFact* base = base_it == baseline.files.end() ? nullptr : &base_it->second;
    if (!local.present && !cloud.present) continue;
    if (SameContent(local, cloud)) slot.action = reupload ? Action::kUpload : Action::kUnchanged;
    else if (cloud.present && !local.present) {
      // Missing here but unchanged in the Cloud since the last sync: deleted on purpose? Ask.
      const bool deleted = base && SameContent(*base, cloud);
      slot.action = deleted ? Action::kConflict : Action::kDownload;
      if (deleted) slot.reason = ConflictReason::kDeletedHere;
    } else if (local.present && !cloud.present) {
      const bool deleted = base && SameContent(*base, local);
      slot.action = deleted ? Action::kConflict : Action::kUpload;
      if (deleted) slot.reason = ConflictReason::kDeletedInCloud;
    } else if (base && SameContent(*base, local)) slot.action = Action::kDownload;
    else if (base && SameContent(*base, cloud)) slot.action = Action::kUpload;
    else {
      slot.action = Action::kConflict;
      // With a trusted last sync, a file new on both sides (a slot made on two devices) changed on both; without
      // one this is the first sync and nothing is known.
      slot.reason = base || trusted ? ConflictReason::kChangedBoth : ConflictReason::kNone;
    }
    plan.decisions.push_back(slot);
  }
  // The first time this console would replace Cloud saves, it asks: right after Cloud saves were
  // downloaded, a game that did not find them writes fresh ones, which would otherwise go up over
  // the account's progress (#69). Every upload of that sync becomes part of the one choice.
  if (!baseline.uploaded) {
    bool replaces = false;
    for (const auto& decision : plan.decisions)
      if (decision.action == Action::kUpload && decision.remote_fact.present && !SameContent(decision.local_fact, decision.remote_fact))
        replaces = true;
    if (replaces) {
      plan.first_overwrite = true;
      for (auto& decision : plan.decisions)
        if (decision.action == Action::kUpload) decision.action = Action::kConflict;
    }
  }
  for (const auto& decision : plan.decisions) {
    if (decision.action == Action::kUnavailable) continue;
    switch (decision.action) {
      case Action::kDownload: ++plan.downloads; break;
      case Action::kUpload: ++plan.uploads; break;
      case Action::kConflict: ++plan.conflicts; break;
      default: break;
    }
    if (decision.action == Action::kConflict) {
      if (decision.reason == ConflictReason::kChangedBoth) ++plan.changed_both;
      if (decision.reason == ConflictReason::kDeletedHere) ++plan.deleted_here;
      if (decision.reason == ConflictReason::kDeletedInCloud) ++plan.deleted_in_cloud;
    }
    for (const auto resolution : {Resolution::kUseLocal, Resolution::kUseCloud}) {
      auto& outcome = resolution == Resolution::kUseLocal ? plan.use_local : plan.use_cloud;
      switch (ResolvedAction(decision, resolution)) {
        case Action::kDownload: ++outcome.downloads; break;
        case Action::kUpload: ++outcome.uploads; break;
        case Action::kDeleteLocal: ++outcome.local_deletes; break;
        case Action::kDeleteRemote: ++outcome.remote_deletes; break;
        default: break;
      }
    }
    if (decision.local_fact.present) {
      ++plan.local_files;
      plan.local_bytes += decision.local_fact.size;
      plan.local_latest = std::max(plan.local_latest, decision.local_fact.time);
    }
    if (decision.remote_fact.present) {
      ++plan.remote_files;
      plan.remote_bytes += decision.remote_fact.size;
      plan.remote_latest = std::max(plan.remote_latest, decision.remote_fact.time);
    }
  }
  if (plan.conflicts > 0) {
    plan.status = PlanStatus::kConflict;
    // Deleted on one side only says so (#1103); anything else is a change on both sides.
    const bool only_here = plan.changed_both == 0 && plan.deleted_here > 0 && plan.deleted_in_cloud == 0;
    const bool only_cloud = plan.changed_both == 0 && plan.deleted_in_cloud > 0 && plan.deleted_here == 0;
    plan.message = plan.first_overwrite
                       ? "Saves here would replace the ones in Steam Cloud, and this console hasn't uploaded any for this game before. Choose which to keep."
                   : only_here  ? "Saves were deleted here since the last sync; Steam Cloud still has them. Choose which to keep."
                   : only_cloud ? "Saves were deleted from Steam Cloud since the last sync; this console still has them. Choose which to keep."
                                : "Saves here and in Steam Cloud both changed. Choose which to keep.";
  } else if (plan.uploads > 0 && plan.requires_account_confirmation) {
    plan.status = PlanStatus::kNeedsAccount;
    plan.message = "Confirm this Steam account before Playden changes its Cloud saves.";
  } else if (plan.downloads > 0 || plan.uploads > 0) {
    plan.status = PlanStatus::kReady;
    plan.message = plan.downloads > 0 && plan.uploads > 0
                       ? Plural(plan.downloads, "save to download", "saves to download") + ", " +
                             Plural(plan.uploads, "to upload", "to upload")
                   : plan.downloads > 0 ? Plural(plan.downloads, "save to download", "saves to download")
                                        : Plural(plan.uploads, "save to upload", "saves to upload");
  } else {
    plan.status = PlanStatus::kUpToDate;
    plan.message = plan.remote_files == 0 && plan.local_files == 0 ? "No Cloud saves yet" : "Saves are up to date";
  }
  if (!unmapped_remote.empty() && plan.status != PlanStatus::kConflict)
    plan.message += " · " + Plural(unmapped_remote.size(), "Cloud file is", "Cloud files are") + " outside known save folders";

  if (!too_large.empty())
    plan.left_out = Plural(too_large.size(), "save is too large to sync", "saves are too large to sync");
  if (!unreadable.empty())
    plan.left_out += (plan.left_out.empty() ? "" : " · ") +
                     Plural(unreadable.size(), "save here can't be read", "saves here can't be read");
  if (!plan.left_out.empty()) {
    if (plan.status != PlanStatus::kConflict) plan.message += " · " + plan.left_out;
    else plan.detail = plan.left_out;
  }

  PLAYDEN_CLOUD_TRACE("index");
  std::vector<LocalSavePath> known;
  std::vector<std::pair<std::string, FileFact>> agreed;
  for (const auto& decision : plan.decisions) {
    if (decision.local_fact.present) known.push_back(decision.local);
    if (decision.action != Action::kUnavailable && SameContent(decision.local_fact, decision.remote_fact))
      agreed.emplace_back(decision.remote_name, decision.remote_fact);
  }
  WriteIndex(location, plan.account_key, plan.change_number, paths.rules(), ScanLocal(location, paths, known));
  // Already in step: that is a baseline too, so the first later change on one side syncs without
  // asking. An empty agreement only refreshes a baseline this account already has.
  if (plan.status == PlanStatus::kUpToDate && (trusted || !agreed.empty()))
    SaveBaseline(location.state_root, plan.account_key, plan.change_number, agreed, trusted && baseline.uploaded, steam_user);
  return plan;
}

CloudOutcome CloudSync::Apply(const StoredSession& session, const GameSaveLocation& location, const CloudPlan& plan,
                              Resolution resolution, bool confirm_account, const std::atomic<bool>& cancel,
                              const ApplyProgress& progress) {
  CloudOutcome outcome;
  const auto fail = [&](std::string message, std::string detail = {}) {
    outcome.ok = false;
    outcome.message = std::move(message);
    outcome.detail = std::move(detail);
    return outcome;
  };
  if (plan.status == PlanStatus::kFailed || plan.status == PlanStatus::kUnsupported) return fail(plan.message);

  // Settle conflicts with the player's choice.
  std::vector<Decision> downloads, uploads, local_deletes, remote_deletes;
  for (const auto& decision : plan.decisions) {
    if (decision.action == Action::kConflict && resolution == Resolution::kAutomatic)
      return fail("Choose which saves to keep first.");
    const auto action = ResolvedAction(decision, resolution);
    switch (action) {
      case Action::kDownload: downloads.push_back(decision); break;
      case Action::kUpload: uploads.push_back(decision); break;
      case Action::kDeleteLocal: local_deletes.push_back(decision); break;
      case Action::kDeleteRemote: remote_deletes.push_back(decision); break;
      default: break;
    }
  }
  std::uint64_t total = 0, done = 0;
  for (const auto& decision : downloads) total += decision.remote_fact.size;
  for (const auto& decision : uploads) total += decision.local_fact.size;
  const auto count_bytes = [&](std::uint64_t bytes) {
    done += bytes;
    if (progress) progress(done, total);
  };
  // A file still moving, of which `moved` bytes went over the wire (a zip has fewer than the save in it).
  const auto count_part = [&](std::uint64_t moved, std::uint64_t size) {
    if (progress) progress(done + std::min(moved, size), total);
  };
  // Set when a request stopped because the caller canceled it: that failure is not Steam's or this device's.
  bool canceled = false;
  // Between the blocks of long work, while the Steam session is open: keeps it from closing meanwhile.
  auto kept = std::chrono::steady_clock::now();
  const auto keep = [&] {
    const auto time = std::chrono::steady_clock::now();
    if (!hooks_.keep_session || time - kept < kKeepSessionSeconds) return;
    hooks_.keep_session(kSessionDeadlineMs);
    kept = std::chrono::steady_clock::now();
  };
  const Tick tick = [&] {
    if (cancel.load()) {
      canceled = true;
      return false;
    }
    keep();
    return true;
  };
  // What to tell the player about a failed write, from errno.
  const auto storage_failure = [&canceled](const char* otherwise) -> std::string {
    if (canceled) return "Cloud sync stopped.";
    return errno == ENOSPC ? "There isn't enough free space for a Cloud save. Free up space, then try again." : otherwise;
  };
  if (progress) progress(0, total);
  const bool remote_changes = !uploads.empty() || !remote_deletes.empty();
  if (remote_changes && plan.requires_account_confirmation && !confirm_account)
    return fail("Confirm this Steam account before Playden changes its Cloud saves.");

  // The whole sync of a choice is the choice's: it shows one result, and its backup is one folder.
  const bool choice = std::any_of(plan.decisions.begin(), plan.decisions.end(),
                                  [](const Decision& decision) { return decision.action == Action::kConflict; });
  auto backup_root = location.state_root + "/" + kBackupFolder + "/" +
                     std::to_string(hooks_.now ? hooks_.now() : std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch()).count()) +
                     (choice ? "" : kRoutineBackupSuffix);
  bool backed_up = false;
  bool replaced = false;  // a save that was here or in the Cloud was replaced or removed, or may have been
  const auto backup = [&](const Decision& decision) {
    const auto source = Absolute(location, decision.local);
    struct stat info {};
    if (stat(source.c_str(), &info) != 0 && (errno == ENOENT || errno == ENOTDIR)) return true;  // nothing there to keep
    backed_up = true;
    // A copy that can't be made stops the sync: the save it is for would be gone.
    return CopyFileAtomic(source, backup_root + "/" + (decision.local.root == SaveRoot::kGame ? "game/" : "prefix/") +
                                      decision.local.path, tick);
  };

  std::string failure;
  std::string detail;  // for the log: which file and what failed (never a URL path or header: they carry tokens)
  std::optional<RemoteFileList> final_list;
  // For the log: the damaged Cloud copies this upload replaces or removes, with whether it removes them.
  std::vector<std::pair<bool, std::string>> damaged_copies;
  const auto damaged_notes = [&](bool done) {
    std::string text;
    for (const auto& [removed, note] : damaged_copies)
      text += (text.empty() ? "" : "; ") + std::string(!done ? "found" : removed ? "removed" : "replaced") +
              " damaged Cloud copy " + note + " (copy kept in backup/" +
              backup_root.substr(backup_root.find_last_of('/') + 1) + "/cloud-damaged)";
    return text;
  };
  const auto http = [&](const HttpRequest& request) {
    auto response = hooks_.http(request, cancel);
    if (response.error == HttpError::kCanceled) canceled = true;
    keep();
    return response;
  };
  const auto result = hooks_.session(session, kSessionDeadlineMs, cancel,
                                     [&](const CmClient::ServiceCall& session_call, std::uint64_t steam_id) {
    kept = std::chrono::steady_clock::now();
    const CmClient::ServiceCall call = [&](const std::string& method, const std::vector<std::uint8_t>& body,
                                           std::vector<std::uint8_t>* reply, int* eresult) {
      const auto error = session_call(method, body, reply, eresult);
      if (error == CmError::kCanceled) canceled = true;
      return error;
    };
    if (AccountKey(steam_id) != plan.account_key) {
      failure = "The signed-in Steam account changed. Check again.";
      return CmError::kRejected;
    }
    std::vector<std::uint8_t> reply;
    const auto list = [&]() -> std::optional<RemoteFileList> {
      reply.clear();
      if (call(kGetAppFileChangelist, EncodeChangelistRequest(location.app_id, 0), &reply, nullptr) != CmError::kNone)
        return std::nullopt;
      return DecodeChangelistResponse(reply);
    };
    const auto current = list();
    if (!current) {
      failure = "Steam did not return the Cloud save list. Try again.";
      return CmError::kProtocol;
    }
    if (current->change_number != plan.change_number) {
      failure = "Steam Cloud changed since the check. Check again.";
      return CmError::kRejected;
    }

    // One Cloud file's current content in `out`, a file named after `target` for the caller to move, checked against
    // what the check saw. When Steam served a body that fails that check, `damaged` receives the body as it arrived
    // (still zipped if it came zipped). Never held in memory whole. `shown`: part of the progress the player sees.
    const auto fetch = [&](const Decision& decision, const std::string& target, StagedFile* out, StagedFile* damaged,
                           bool shown) {
      PLAYDEN_CLOUD_TRACE("download");
      reply.clear();
      const auto named = "file=" + decision.remote_name;
      int eresult = 0;
      if (call(kClientFileDownload, EncodeFileDownloadRequest(location.app_id, decision.remote_name), &reply, &eresult) !=
          CmError::kNone) {
        failure = "Steam refused a Cloud save download.";
        detail = named + " download-request eresult=" + std::to_string(eresult);
        return false;
      }
      const auto ticket = DecodeFileDownloadResponse(reply);
      if (!ticket || ticket->encrypted || ticket->explicit_delete || ticket->sha1 != decision.remote_fact.sha1 ||
          ticket->raw_file_size != decision.remote_fact.size || ticket->file_size > kMaxHttpCloudSaveBytes) {
        detail = !ticket ? named + " ticket=undecodable"
                         : named + " ticket encrypted=" + std::to_string(ticket->encrypted) +
                               " deleted=" + std::to_string(ticket->explicit_delete) +
                               " sha1_match=" + std::to_string(ticket->sha1 == decision.remote_fact.sha1) +
                               " raw_size=" + std::to_string(ticket->raw_file_size) + " listed_size=" +
                               std::to_string(decision.remote_fact.size) + " file_size=" + std::to_string(ticket->file_size);
        failure = ticket && ticket->file_size > kMaxHttpCloudSaveBytes ? "A Cloud save is too large to download yet."
                                                                             : "Steam described a Cloud save Playden cannot use.";
        return false;
      }
      const auto url = TransferUrl(ticket->use_https, ticket->host, ticket->path);
      if (!url) {
        failure = "Steam described a Cloud save Playden cannot use.";
        detail = named + " transfer-url refused host=" + ticket->host;
        return false;
      }
      HttpRequest request;
      request.url = *url;
      request.headers = ticket->headers;
      request.max_response_bytes = static_cast<std::size_t>(std::max<std::uint64_t>(ticket->file_size, 1));
      request.cloud_save = true;
      request.sink_status = 200;
      request.stall_timeout_ms = kTransferStallMs;
      request.timeout_ms = 0;
      if (!MakeDirectories(Parent(target))) {
        failure = storage_failure("A Cloud save could not be written on this device.");
        detail = named + " folder failed errno=" + std::to_string(errno);
        return false;
      }
      StagedFile body(target + ".download" + kPartialSuffix);
      FILE* file = std::fopen(body.path.c_str(), "wb");
      int write_errno = file ? 0 : errno;
      std::uint64_t received = 0;
      request.body_sink = [&](const std::uint8_t* bytes, std::size_t size) {
        if (std::fwrite(bytes, 1, size, file) != size) {
          write_errno = errno ? errno : EIO;
          return false;
        }
        received += size;
        if (shown) count_part(received, ticket->raw_file_size);
        keep();
        return true;
      };
      HttpResponse response;
      if (file) response = http(request);
      if (file && std::fclose(file) != 0 && write_errno == 0) write_errno = errno;
      if (write_errno != 0) {
        errno = write_errno;
        failure = storage_failure("A Cloud save could not be written on this device.");
        detail = named + " write failed errno=" + std::to_string(write_errno);
        return false;
      }
      if (!response.ok() || response.status_code != 200) {
        // A DNS server that blocks the storage host (a sinkhole address) fails here every time.
        failure = response.error == HttpError::kNameResolutionFailed
                      ? "The PS5 couldn't reach Steam Cloud's storage. Check its DNS settings, then try again."
                      : "A Cloud save could not be downloaded. Try again.";
        detail = named + " http error=" + HttpFailureName(response) + " status=" + std::to_string(response.status_code) +
                 " host=" + ticket->host + " file_size=" + std::to_string(ticket->file_size) +
                 " raw_size=" + std::to_string(ticket->raw_file_size) + " body=" +
                 std::to_string(received + response.body.size());
        return false;
      }
      // A part of the file, although the server called it complete: not the damaged copy an upload may replace (#50).
      if (received != ticket->file_size) {
        failure = "A Cloud save could not be downloaded. Try again.";
        detail = named + " short body=" + std::to_string(received) + " file_size=" + std::to_string(ticket->file_size);
        return false;
      }
      const bool zipped = ticket->file_size != ticket->raw_file_size;
      StagedFile content;
      if (zipped) {
        content = StagedFile(target + kPartialSuffix);
        const auto unzipped = UnzipFirstEntryToFile(body.path, content.path, ticket->raw_file_size, tick);
        if (unzipped == UnzipFileResult::kStorage || unzipped == UnzipFileResult::kStopped) {
          const int error = errno;
          failure = storage_failure("A Cloud save could not be written on this device.");
          detail = named + " unzip stopped errno=" + std::to_string(error);
          return false;
        }
        if (unzipped != UnzipFileResult::kOk) {
          failure = "A downloaded Cloud save was damaged.";
          detail = named + " unzip failed body=" + std::to_string(received);
          *damaged = std::move(body);
          return false;
        }
      }
      auto& data = zipped ? content : body;
      const auto fact = Fingerprint(data.path, nullptr, tick);
      if (!fact) {
        failure = storage_failure("A Cloud save could not be written on this device.");
        detail = named + " read back failed";
        return false;
      }
      if (!SameContent(*fact, decision.remote_fact)) {
        failure = "A downloaded Cloud save was damaged.";
        detail = named + " content size=" + std::to_string(fact->size) + " listed_size=" +
                 std::to_string(decision.remote_fact.size) + " sha1_match=0 sha1=" + Hex(fact->sha1.data(), fact->sha1.size()) +
                 " listed_sha1=" + Hex(decision.remote_fact.sha1.data(), decision.remote_fact.sha1.size());
        *damaged = std::move(body);
        return false;
      }
      *out = std::move(data);
      return true;
    };

    const auto side = [](const Decision& decision) {
      return std::string(decision.local.root == SaveRoot::kGame ? "game/" : "prefix/") + decision.local.path;
    };
    // A file here must still be what the check saw (or still missing) when a transfer reads, replaces or removes it.
    constexpr const char* kLocalChanged = "A local save changed since the check. Check again.";
    const auto unchanged = [&](const Decision& decision) {
      NoFingerprint why;
      const auto local = Fingerprint(Absolute(location, decision.local), &why, tick);
      if (!decision.local_fact.present) return !local && why == NoFingerprint::kMissing;
      return local && SameContent(*local, decision.local_fact);
    };
    const auto refuse_changed = [&](const Decision& decision) {
      failure = canceled ? "Cloud sync stopped." : kLocalChanged;
      detail = "file=" + decision.remote_name + " not what the check saw";
      return CmError::kRejected;
    };
    for (const auto& decision : downloads) {
      const auto target = Absolute(location, decision.local);
      StagedFile fetched, damaged;
      if (!fetch(decision, target, &fetched, &damaged, true)) {
        // Kept so it can be compared with the save it should have been (#50): one copy per file, outside the
        // backups, so failed downloads never push real backups out.
        if (!damaged.path.empty())
          detail += KeepFile(&damaged, location.state_root + "/cloud-damaged/" + side(decision), tick)
                        ? " (copy kept in cloud-damaged)" : " (no copy kept)";
        return CmError::kProtocol;
      }
      if (!unchanged(decision)) return refuse_changed(decision);
      if (!backup(decision) || !fetched.MoveTo(target)) {
        const int error = errno;
        failure = storage_failure("A Cloud save could not be written on this device.");
        detail = "file=" + decision.remote_name + " write failed errno=" + std::to_string(error);
        return CmError::kProtocol;
      }
      replaced = replaced || decision.local_fact.present;
      SetModified(target, decision.remote_fact.time);
      ++outcome.downloaded;
      count_bytes(decision.remote_fact.size);
    }
    for (const auto& decision : local_deletes) {
      if (!unchanged(decision)) return refuse_changed(decision);
      if (!backup(decision)) {
        failure = storage_failure("A local save could not be backed up.");
        return CmError::kProtocol;
      }
      if (std::remove(Absolute(location, decision.local).c_str()) != 0 && errno != ENOENT) {
        const int error = errno;
        failure = "A local save could not be removed.";
        detail = "file=" + decision.remote_name + " remove failed errno=" + std::to_string(error);
        return CmError::kProtocol;
      }
      replaced = true;
      ++outcome.removed_local;
    }

    if (!uploads.empty() || !remote_deletes.empty()) {
      // Before the batch opens; an upload is checked again as it is sent.
      for (const auto* list : {&uploads, &remote_deletes})
        for (const auto& decision : *list)
          if (!unchanged(decision)) return refuse_changed(decision);
      // Keep the Cloud copies this upload replaces or removes, next to the local backups. A copy Steam serves
      // damaged (not the size and SHA-1 it lists) is kept as it arrived, under cloud-damaged/, and the upload goes
      // on, which replaces it. Stopping there would block every later upload of this game (#50).
      for (const auto* list : {&uploads, &remote_deletes})
        for (const auto& decision : *list) {
          if (!decision.remote_fact.present) continue;
          PLAYDEN_CLOUD_TRACE("backup-cloud");
          const auto copy = backup_root + "/cloud/" + side(decision);
          StagedFile fetched, damaged;
          const bool whole = fetch(decision, location.state_root + "/cloud-download", &fetched, &damaged, false);
          if (!whole && damaged.path.empty()) return CmError::kProtocol;
          if (!whole) {
            if (!KeepFile(&damaged, backup_root + "/cloud-damaged/" + side(decision), tick)) {
              failure = "Playden could not keep a copy of the Cloud saves it would replace.";
              return CmError::kProtocol;
            }
            backed_up = true;
            damaged_copies.emplace_back(list == &remote_deletes, detail);
            failure.clear();
            detail.clear();
            continue;
          }
          backed_up = true;
          if (!KeepFile(&fetched, copy, tick)) {
            failure = "Playden could not keep a copy of the Cloud saves it would replace.";
            return CmError::kProtocol;
          }
        }
      PLAYDEN_CLOUD_TRACE("upload-batch");
      std::vector<std::string> upload_names, delete_names;
      for (const auto& decision : uploads) upload_names.push_back(decision.remote_name);
      for (const auto& decision : remote_deletes) delete_names.push_back(decision.remote_name);
      const auto client_id = ClientId(location.state_root);
      PLAYDEN_CLOUD_TRACE("begin-batch");
      reply.clear();
      if (call(kBeginAppUploadBatch, EncodeBeginBatchRequest(location.app_id, kMachineName, upload_names, delete_names,
                                                             client_id, 0),
               &reply, nullptr) != CmError::kNone) {
        failure = "Steam refused the Cloud save upload.";
        return CmError::kRejected;
      }
      const auto batch = DecodeBeginBatchResponse(reply);
      if (!batch) {
        failure = "Steam refused the Cloud save upload.";
        return CmError::kProtocol;
      }
      const auto abort_batch = [&](const std::string& why, CmError error) {
        std::vector<std::uint8_t> ignored;
        call(kCompleteAppUploadBatchBlocking, EncodeCompleteBatchRequest(location.app_id, batch->batch_id, false), &ignored, nullptr);
        failure = why;
        return error;
      };
      if (batch->app_change_number != 0 && batch->app_change_number != plan.change_number + 1)
        return abort_batch("Steam Cloud changed since the check. Check again.", CmError::kRejected);
      for (const auto& decision : uploads) {
        const auto size = decision.local_fact.size;
        const auto time_stamp = decision.local_fact.time;
        PLAYDEN_CLOUD_TRACE("upload-file");
        reply.clear();
        int eresult = 0;
        if (call(kClientBeginFileUpload,
                 EncodeBeginFileUploadRequest(location.app_id, size, decision.local_fact.sha1, time_stamp,
                                              decision.remote_name, batch->batch_id),
                 &reply, &eresult) != CmError::kNone) {
          detail = "file=" + decision.remote_name + " upload-request eresult=" + std::to_string(eresult);
          return abort_batch("Steam refused a Cloud save upload (" + std::to_string(eresult) + ").", CmError::kRejected);
        }
        const auto upload = DecodeBeginFileUploadResponse(reply);
        if (!upload || upload->encrypt_file) return abort_batch("Steam asked for an upload Playden cannot make.", CmError::kProtocol);
        const auto source = Absolute(location, decision.local);
        const int fd = ::open(source.c_str(), O_RDONLY);
        bool transferred = fd >= 0;
        if (!transferred) detail = "file=" + decision.remote_name + " open failed errno=" + std::to_string(errno);
        std::uint64_t sent = 0;
        // The SHA-1 of what was sent, while Steam takes the blocks in order.
        mbedtls_sha1_context sha1;
        mbedtls_sha1_init(&sha1);
        mbedtls_sha1_starts(&sha1);
        std::uint64_t hashed = 0;
        if (transferred) for (const auto& block : upload->blocks) {
          const auto url = TransferUrl(block.use_https, block.host, block.path);
          if (!url || (block.http_method != 3 && block.http_method != 4) ||
              (!block.explicit_body && (block.offset > size || block.length > size - block.offset))) {
            detail = "file=" + decision.remote_name + " upload block refused method=" + std::to_string(block.http_method) +
                     " host=" + block.host;
            transferred = false;
            break;
          }
          HttpRequest request;
          request.method = block.http_method == 4 ? HttpMethod::kPut : HttpMethod::kPost;
          request.url = *url;
          request.headers = block.headers;
          std::uint64_t at = block.offset;
          if (block.explicit_body || block.length == 0) {
            request.timeout_ms = kMaxHttpTimeoutMs;
            if (block.explicit_body) request.body = *block.explicit_body;
          } else {
            request.timeout_ms = 0;
            request.stall_timeout_ms = kTransferStallMs;
            request.body_source_bytes = block.length;
            request.body_source = [&](std::uint8_t* bytes, std::size_t room) -> std::size_t {
              ssize_t read = 0;
              do read = ::pread(fd, bytes, room, static_cast<off_t>(at));
              while (read < 0 && errno == EINTR);
              if (read <= 0) return 0;  // shorter than the check saw, or unreadable
              if (at == hashed) {
                mbedtls_sha1_update(&sha1, bytes, static_cast<std::size_t>(read));
                hashed += static_cast<std::uint64_t>(read);
              }
              at += static_cast<std::uint64_t>(read);
              sent += static_cast<std::uint64_t>(read);
              count_part(sent, size);
              keep();
              return static_cast<std::size_t>(read);
            };
          }
          const auto response = http(request);
          if (!response.ok() || response.status_code < 200 || response.status_code >= 300) {
            detail = "file=" + decision.remote_name + " upload http error=" + HttpFailureName(response) +
                     " status=" + std::to_string(response.status_code) + " host=" + block.host +
                     " bytes=" + std::to_string(request.body.size() + request.body_source_bytes);
            transferred = false;
            break;
          }
        }
        if (fd >= 0) ::close(fd);
        // Read while it was sent: a save that changed meanwhile is not what Steam was told it gets. Blocks that came out
        // of order, or Steam's own, leave only the file to look at.
        std::array<std::uint8_t, 20> sent_sha1{};
        mbedtls_sha1_finish(&sha1, sent_sha1.data());
        mbedtls_sha1_free(&sha1);
        const bool same = hashed == size ? std::equal(sent_sha1.begin(), sent_sha1.end(), decision.local_fact.sha1.begin(),
                                                      decision.local_fact.sha1.end())
                                         : unchanged(decision);
        const bool changed = !canceled && !same;
        if (changed) transferred = false;
        // Steam may keep the file even when its answer never arrives.
        replaced = replaced || (transferred && decision.remote_fact.present);
        reply.clear();
        const auto committed = call(kClientCommitFileUpload,
                                    EncodeCommitFileUploadRequest(transferred, location.app_id, decision.local_fact.sha1,
                                                                  decision.remote_name),
                                    &reply, nullptr);
        const auto committed_ok = committed == CmError::kNone ? DecodeCommitFileUploadResponse(reply) : std::nullopt;
        if (!transferred || !committed_ok || !*committed_ok) {
          if (transferred)
            detail = "file=" + decision.remote_name + " commit " +
                     (committed != CmError::kNone ? "request failed" : !committed_ok ? "reply undecodable" : "refused");
          return abort_batch(changed && !canceled ? kLocalChanged : "A Cloud save could not be uploaded. Try again.",
                             CmError::kNetwork);
        }
        ++outcome.uploaded;
        count_bytes(decision.local_fact.size);
      }
      for (const auto& decision : remote_deletes) {
        replaced = true;
        reply.clear();
        if (call(kClientDeleteFile, EncodeDeleteFileRequest(location.app_id, decision.remote_name, batch->batch_id), &reply,
                 nullptr) != CmError::kNone)
          return abort_batch("Steam refused to remove a Cloud save.", CmError::kRejected);
        ++outcome.removed_remote;
      }
      PLAYDEN_CLOUD_TRACE("complete-batch");
      reply.clear();
      if (call(kCompleteAppUploadBatchBlocking, EncodeCompleteBatchRequest(location.app_id, batch->batch_id, true), &reply,
               nullptr) != CmError::kNone) {
        failure = "Steam did not finish the Cloud save upload.";
        return CmError::kRejected;
      }
    }
    PLAYDEN_CLOUD_TRACE("verify");
    final_list = list();
    if (!final_list) {
      failure = "Steam did not confirm the Cloud saves. Check again.";
      return CmError::kProtocol;
    }
    return CmError::kNone;
  });
  if (backed_up) {
    if (choice && !replaced) MakeRoutine(&backup_root);
    PruneBackups(location.state_root);
  }
  if (result != CmError::kNone) {
    outcome.canceled = canceled || result == CmError::kCanceled;
    // A damaged copy found on the way is still worth the log, even though nothing was confirmed replaced.
    if (!damaged_copies.empty()) detail += (detail.empty() ? "" : "; ") + damaged_notes(false);
    if (!failure.empty()) return fail(failure, detail);
    // The work never ran: the session could not be opened.
    const auto why = hooks_.failure ? hooks_.failure() : CmFailure{};
    return fail(SessionFailureMessage(result, why), SessionFailureDetail("session", result, why));
  }

  // The verified common state becomes the next baseline: every Cloud file that maps locally and
  // now matches its local copy.
  std::vector<std::pair<std::string, FileFact>> agreed;
  std::map<std::string, const Decision*> by_name;
  for (const auto& decision : plan.decisions)
    if (decision.action != Action::kUnavailable) by_name[Lower(decision.remote_name)] = &decision;
  std::map<std::string, std::optional<FileFact>> local_facts;  // hashed once: saves can be large
  const auto local_fact = [&](const Decision& decision) -> const std::optional<FileFact>& {
    const auto [found, added] = local_facts.try_emplace(decision.local.key());
    if (added) found->second = Fingerprint(Absolute(location, decision.local));
    return found->second;
  };
  for (const auto& file : final_list->files) {
    if (file.state != RemoteState::kPresent) continue;
    const auto found = by_name.find(Lower(file.name));
    if (found == by_name.end()) continue;
    const auto& local = local_fact(*found->second);
    const FileFact cloud{true, file.sha1, file.raw_size, file.time_stamp};
    if (local && SameContent(*local, cloud)) agreed.emplace_back(file.name, cloud);
  }
  const auto before = LoadBaseline(location.state_root);
  const bool uploaded_before = before.loaded && before.account_key == plan.account_key && before.uploaded;
  SaveBaseline(location.state_root, plan.account_key, final_list->change_number, agreed,
               uploaded_before || outcome.uploaded > 0 || outcome.removed_remote > 0, SteamUserFolder(location));
  // What each side holds now, for the game's Saves page.
  for (const auto& file : final_list->files) {
    if (file.state != RemoteState::kPresent || !by_name.count(Lower(file.name))) continue;
    ++outcome.remote_files;
    outcome.remote_bytes += file.raw_size;
    outcome.remote_latest = std::max<std::uint64_t>(outcome.remote_latest, file.time_stamp);
  }
  for (const auto& decision : plan.decisions) {
    if (decision.action == Action::kUnavailable) continue;
    if (const auto& local = local_fact(decision)) {
      ++outcome.local_files;
      outcome.local_bytes += local->size;
      outcome.local_latest = std::max<std::uint64_t>(outcome.local_latest, local->time);
    }
  }
  // The index the quick check compares with: the local files as they are now, after the transfers.
  if (const auto index = LoadIndex(location.state_root); index.loaded && index.account_key == plan.account_key) {
    std::vector<LocalSavePath> known = Paths(index.files);
    for (const auto& decision : plan.decisions) known.push_back(decision.local);
    const SavePaths paths(SaveMapping{index.rules, {}});
    WriteIndex(location, plan.account_key, final_list->change_number, index.rules, ScanLocal(location, paths, known));
  }
  outcome.ok = true;
  outcome.detail = damaged_notes(true);
  const std::size_t moved = outcome.downloaded + outcome.uploaded + outcome.removed_local + outcome.removed_remote;
  outcome.message = moved == 0 ? "Saves are up to date"
                    : outcome.downloaded > 0 && outcome.uploaded > 0
                        ? Plural(outcome.downloaded, "save downloaded", "saves downloaded") + ", " +
                              Plural(outcome.uploaded, "uploaded", "uploaded")
                    : outcome.downloaded > 0 ? Plural(outcome.downloaded, "save downloaded", "saves downloaded")
                    : outcome.uploaded > 0   ? Plural(outcome.uploaded, "save uploaded", "saves uploaded")
                                             : "Saves updated";
  if (!plan.left_out.empty()) outcome.message += " · " + plan.left_out;
  return outcome;
}

std::vector<Drift> CloudSync::QuickCheck(const StoredSession& session, const std::vector<GameSaveLocation>& locations,
                                         const std::atomic<bool>& cancel) {
  std::vector<Drift> drift(locations.size(), Drift::kUnknown);
  std::vector<SaveIndex> indexes(locations.size());
  std::vector<bool> local_changed(locations.size(), false);
  bool any = false;
  PLAYDEN_CLOUD_TRACE("quick-local");
  for (std::size_t index = 0; index < locations.size(); ++index) {
    indexes[index] = LoadIndex(locations[index].state_root);
    // Folders that moved (a reinstall, a new bottle) leave nothing to compare with.
    if (indexes[index].loaded && (indexes[index].game_root != locations[index].game_root ||
                                  indexes[index].prefix_root != locations[index].prefix_root ||
                                  indexes[index].steam_user_root != locations[index].steam_user_root))
      indexes[index].loaded = false;
    if (!indexes[index].loaded) continue;
    any = true;
    const SavePaths paths(SaveMapping{indexes[index].rules, {}});
    local_changed[index] = !SameFiles(ScanLocal(locations[index], paths, Paths(indexes[index].files)), indexes[index].files);
  }
  if (!any) return drift;
  PLAYDEN_CLOUD_TRACE("quick-remote");
  hooks_.session(session, kSessionDeadlineMs, cancel, [&](const CmClient::ServiceCall& call, std::uint64_t steam_id) {
    const auto account = AccountKey(steam_id);
    for (std::size_t index = 0; index < locations.size(); ++index) {
      if (cancel.load()) break;
      const auto& known = indexes[index];
      if (!known.loaded || known.account_key != account) continue;
      std::vector<std::uint8_t> reply;
      if (call(kGetAppFileChangelist, EncodeChangelistRequest(locations[index].app_id, known.change_number), &reply, nullptr) !=
          CmError::kNone)
        continue;
      const auto current = DecodeChangelistChangeNumber(reply);
      if (!current) continue;
      const bool remote = *current != known.change_number;
      drift[index] = remote && local_changed[index] ? Drift::kBoth
                     : remote                       ? Drift::kRemote
                     : local_changed[index]         ? Drift::kLocal
                                                    : Drift::kUnchanged;
    }
    return CmError::kNone;
  });
  return drift;
}

bool CloudSync::RemoveLocal(const GameSaveLocation& location, std::string* message) {
  const auto index = LoadIndex(location.state_root);
  if (!index.loaded) {
    *message = "Check this game's saves first.";
    return false;
  }
  const SavePaths paths(SaveMapping{index.rules, {}});
  const auto files = ScanLocal(location, paths, Paths(index.files));
  auto backup_root = location.state_root + "/" + kBackupFolder + "/" +
                     std::to_string(hooks_.now ? hooks_.now() : std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch()).count());
  for (const auto& [key, entry] : files) {
    const auto source = Absolute(location, entry.first);
    if (!CopyFileAtomic(source, backup_root + "/" + (entry.first.root == SaveRoot::kGame ? "game/" : "prefix/") +
                                    entry.first.path, {})) {
      *message = "A save could not be backed up, so nothing was deleted.";
      MakeRoutine(&backup_root);
      PruneBackups(location.state_root);
      return false;
    }
  }
  std::size_t removed = 0;
  for (const auto& [key, entry] : files)
    if (std::remove(Absolute(location, entry.first).c_str()) == 0) ++removed;
  if (!files.empty()) {
    if (removed == 0) MakeRoutine(&backup_root);
    PruneBackups(location.state_root);
  }
  *message = removed == 0 ? "No saves to delete on this console." : Plural(removed, "save deleted", "saves deleted");
  return removed == files.size();
}

}  // namespace playden::steam::cloud
