#include "runtime/package_installer.h"
#include "runtime/prospero_profile.h"
#include "runtime/kit_trust.h"
#include "runtime/private_directories.h"
#include "runtime/profile_save_folder.h"
#include "platform/managed_directory.h"
#include "platform/usb_mount.h"
#include "pw_title_publication_native.h"
#include "pw_title_publication.h"

#include "steam/backend/json.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <vector>
#include <system_error>
#include <thread>
#include <utility>

#include <sys/stat.h>
#include <sys/file.h>

#if defined(__PROSPERO__) || (defined(PLAYDEN_PLATFORM_PS5) && PLAYDEN_PLATFORM_PS5)
extern "C" int playden_ps5_file_lock(int descriptor, int operation);
#endif
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <memory>

namespace playden::runtime {
namespace fs = std::filesystem;

struct FilesystemPackageInstaller::Mapping {
  const KitFile* file = nullptr;
  std::string source_relative;
  std::string destination_relative;
  // Absolute source. Kit files come from the verified kit; a game's own title
  // metadata (name and icon) comes from its private title-metadata folder, and
  // then owned describes it with the kit file's destination mode.
  fs::path source;
  std::shared_ptr<const KitFile> owned;
};

namespace {
// The title files a game replaces with its own metadata, and the marker that
// says its metadata was generated.
constexpr const char* kTitleMetadataFiles[] = {"sce_sys/param.json", "sce_sys/icon0.png"};
constexpr const char* kTitleMetadataMarker = ".generated";
// Custom title art (#213), under title-metadata/: what Playden last copied into the title's
// icon0.png and param.json, and the player's art adopted from the title.
constexpr const char* kInstalledTitleArt = ".installed";
constexpr const char* kCustomIcon = "custom/icon0.png";
constexpr const char* kCustomTitleName = "custom/title-name";
constexpr const char* kCustomFiles = "custom/sce_sys";
// Bounds on what is adopted from sce_sys, a folder any app can write: a 3840x2160 BC7 pic0.dds is
// about 8 MiB.
constexpr std::uint64_t kMaxCustomFileBytes = 64ULL * 1024 * 1024;
constexpr std::size_t kMaxCustomFiles = 64;
constexpr std::size_t kMaxParamBytes = 64 * 1024;
}  // namespace

struct FilesystemPackageInstaller::ResolvedPaths {
  fs::path title;
  fs::path game;
  fs::path library;
  fs::path bottle;
  fs::path title_staging;
  fs::path bottle_staging;
  PublicationPaths publication;
};

struct FilesystemPackageInstaller::SharedRuntimeFolder {
  std::string digest;                 // SHA-256 of the sorted "path<TAB>sha256<TAB>mode" lines of the win/ files
  fs::path host;                      // <data>/playden/runtimes/<digest>
  std::string pointer;                // the title's runtime-root: "/data/playden/runtimes/<digest>\n"
  std::string folder;                 // the folder it names (the pointer without its newline)
  std::string stage_text;             // its staging marker: names no install, so any game's staging is reclaimed
  std::string owner_text;             // its marker: also the kit that made it
  std::vector<Mapping> mappings;      // the win/ files, destinations as in a title
  std::uint64_t bytes = 0;
};

namespace {

constexpr std::uint64_t kCopyOverheadFloor = 1024 * 1024;
// Larger reads and writes per call: package copies run at about 11 MB/s on console
// storage with 64 KiB.
constexpr std::size_t kCopyBufferBytes = 1024 * 1024;

// Time spent in each named part of a package copy or check, for the console's
// runtime log ("source_hash_ms=… copy_ms=…", in the order the parts first ran).
class PartTimes {
 public:
  using Clock = std::chrono::steady_clock;
  void Add(const char* part, Clock::time_point since) {
    const auto spent = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - since).count();
    for (auto& [name, micros] : parts_)
      if (name == part) { micros += static_cast<std::uint64_t>(spent); return; }
    parts_.emplace_back(part, static_cast<std::uint64_t>(spent));
  }
  std::string Summary(Clock::time_point started) const {
    std::string text = "total_ms=" + Millis(Clock::now() - started);
    for (const auto& [name, micros] : parts_) text += " " + name + "_ms=" + std::to_string(micros / 1000);
    return text;
  }
 private:
  static std::string Millis(Clock::duration spent) {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(spent).count());
  }
  std::vector<std::pair<std::string, std::uint64_t>> parts_;
};
constexpr std::size_t kMaxPublicationBytes = 8192;
constexpr char kTitleOwner[] = ".playden-title-owner";
constexpr char kTemplateOwner[] = ".playden-template-owner";
constexpr char kStageOwner[] = ".playden-stage-owner";
// A title that shares the runtime (#1001) names the folder in this one-line file, which the title shell reads; the
// folder's marker says it is Playden's and which runtime content it holds.
constexpr char kRuntimePointer[] = "runtime-root";
constexpr char kRuntimeOwner[] = ".playden-runtime-owner";
constexpr char kRuntimeFolders[] = "playden/runtimes";
// A PS5 title's folders and files are open to FTP (#868): its owner markers are 0666. A bottle's
// stay 0600 until its title shell accepts open modes.
mode_t MarkerMode(const std::string& kind) { return kind == "template" ? 0600 : 0666; }

PackageActionResult Complete() {
  return {PackageActionState::kComplete, {}, {}};
}

PackageActionResult Failed(std::string code, std::string message) {
  return {PackageActionState::kFailed, std::move(code), std::move(message)};
}

PackageActionResult Canceled() {
  return {PackageActionState::kCanceled, "canceled", "package installation was canceled"};
}

bool IsHexDigest(const std::string& value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](unsigned char byte) {
           return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
         });
}

bool IsSafeRelative(const std::string& value) {
  if (value.empty() || value.find('\\') != std::string::npos) return false;
  const fs::path path(value);
  if (path.is_absolute() || path.root_name() != fs::path{}) return false;
  for (const auto& part : path)
    if (part.empty() || part == "." || part == "..") return false;
  return path.generic_string() == value;
}

bool HasPrefix(const std::string& path, const std::string& prefix,
               std::string* suffix = nullptr) {
  if (path.size() <= prefix.size() || path.compare(0, prefix.size(), prefix) != 0 ||
      path[prefix.size()] != '/')
    return false;
  if (suffix) *suffix = path.substr(prefix.size() + 1);
  return true;
}

bool IsRegularNoSymlink(const fs::path& path) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  return !error && fs::is_regular_file(status) && !fs::is_symlink(status);
}

bool ExistsNoThrow(const fs::path& path, bool* known = nullptr) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  if (error) {
    if (known) *known = error == std::errc::no_such_file_or_directory;
    return false;
  }
  if (known) *known = true;
  return status.type() != fs::file_type::not_found;
}

bool IsDirectoryNoSymlink(const fs::path& path) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  return !error && fs::is_directory(status) && !fs::is_symlink(status);
}

bool NativeSync(const fs::path& path, bool directory) {
  int flags = O_RDONLY;
#ifdef O_DIRECTORY
  if (directory) flags |= O_DIRECTORY;
#else
  (void)directory;
#endif
  const int descriptor = ::open(path.c_str(), flags);
  if (descriptor < 0) return false;
  const bool ok = ::fsync(descriptor) == 0;
  const bool closed = ::close(descriptor) == 0;
  return ok && closed;
}

bool PathComponentsHaveNoSymlink(const fs::path& root, const fs::path& relative,
                                 bool include_leaf) {
  fs::path current = root;
  std::size_t index = 0;
  const std::size_t count = static_cast<std::size_t>(std::distance(relative.begin(),
                                                                   relative.end()));
  for (const auto& part : relative) {
    current /= part;
    ++index;
    if (!include_leaf && index == count) break;
    std::error_code error;
    const auto status = fs::symlink_status(current, error);
    if (!error && fs::is_symlink(status)) return false;
    if (error && error != std::errc::no_such_file_or_directory) return false;
  }
  return true;
}

unsigned FileMode(const fs::path& path, bool* ok) {
  struct stat status {};
  if (::lstat(path.c_str(), &status) != 0 || !S_ISREG(status.st_mode)) {
    *ok = false;
    return 0;
  }
  *ok = true;
  return static_cast<unsigned>(status.st_mode & 07777);
}

std::optional<std::string> ReadBounded(const fs::path& path, std::size_t limit) {
  if (!IsRegularNoSymlink(path)) return std::nullopt;
  std::error_code error;
  const auto size = fs::file_size(path, error);
  if (error || size > limit) return std::nullopt;
  // POSIX reads: the console's libc lacks the locale support iostreams need.
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  std::string bytes(static_cast<std::size_t>(size), '\0');
  std::size_t done = 0;
  while (done < bytes.size()) {
    const auto count = ::read(fd, bytes.data() + done, bytes.size() - done);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) { ::close(fd); return std::nullopt; }
    done += static_cast<std::size_t>(count);
  }
  ::close(fd);
  return bytes;
}

// The folder a title's runtime-root names, read as the title shell reads it: one line, the newline optional.
std::optional<std::string> ReadRuntimePointer(const fs::path& path) {
  auto text = ReadBounded(path, 512);
  if (!text) return std::nullopt;
  if (!text->empty() && text->back() == '\n') text->pop_back();
  if (text->empty() || text->find('\n') != std::string::npos) return std::string();
  return text;
}

bool WriteFile(const fs::path& path, const std::string& bytes, unsigned mode) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
  if (fd < 0) return false;
  struct stat info{};
  bool ok = ::fchmod(fd, mode) == 0 && ::fstat(fd, &info) == 0 &&
            S_ISREG(info.st_mode) && info.st_uid == ::geteuid() &&
            (info.st_mode & 07777) == mode;
  std::size_t offset = 0;
  while (ok && offset < bytes.size()) {
    const auto written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) { ok = false; break; }
    offset += static_cast<std::size_t>(written);
  }
  if (::close(fd) != 0) ok = false;
  return ok;
}

// Only the just-created directory and its initial marker may be removed here.
// An interrupted initialization must not strand an unidentifiable staging tree.
void CleanInitialStage(const fs::path& staging, const struct stat& created) {
  using platform::DirectoryPolicy;
  using platform::ManagedDirectory;
  auto directory = ManagedDirectory::Open(staging, DirectoryPolicy::kApprovedTree);
  auto parent = ManagedDirectory::Open(staging.parent_path(), DirectoryPolicy::kApprovedTree);
  if (!directory || !parent) return;
  struct stat current{};
  if (::fstat(directory->fd(), &current) != 0 || current.st_dev != created.st_dev ||
      current.st_ino != created.st_ino || current.st_uid != ::geteuid()) return;
  const int listing_fd = ::dup(directory->fd());
  if (listing_fd < 0) return;
  DIR* listing = ::fdopendir(listing_fd);
  if (!listing) { ::close(listing_fd); return; }
  bool safe = true;
  errno = 0;
  while (const auto* entry = ::readdir(listing)) {
    const std::string name = entry->d_name;
    if (name != "." && name != ".." && name != kStageOwner) safe = false;
  }
  if (errno != 0) safe = false;
  ::closedir(listing);
  if (!safe || !directory->Validate()) return;
  struct stat marker{};
  if (directory->InspectChild(kStageOwner, &marker)) {
    if (!S_ISREG(marker.st_mode) || marker.st_uid != ::geteuid() ||
        ((marker.st_mode & 07777) != 0600 && (marker.st_mode & 07777) != 0666) ||
        !directory->RemoveRegularFile(kStageOwner) ||
        !directory->Sync()) return;
  } else if (errno != ENOENT) return;
  if (!directory->Validate() || !parent->InspectChild(staging.filename().string(), &current) ||
      current.st_dev != created.st_dev || current.st_ino != created.st_ino) return;
  if (parent->RemoveEmptyDirectory(staging.filename().string())) parent->Sync();
}

std::map<std::string, std::string> ParseMarker(const std::string& bytes) {
  std::map<std::string, std::string> values;
  std::size_t start = 0;
  while (start < bytes.size()) {
    const auto end = bytes.find('\n', start);
    if (end == std::string::npos || end == start) return {};
    const auto equal = bytes.find('=', start);
    if (equal == std::string::npos || equal >= end || equal == start) return {};
    const auto key = bytes.substr(start, equal - start);
    const auto value = bytes.substr(equal + 1, end - equal - 1);
    if (!values.emplace(key, value).second) return {};
    start = end + 1;
  }
  return values;
}

// Deletes a tree with lstat/unlink/rmdir, never following links.
// std::filesystem::remove_all crashed the console title on a title folder
// (results/20261007-game-removal), so staging cleanup does not use it.
bool RemoveTreeNoFollow(const std::string& path) {
  struct stat info{};
  if (::lstat(path.c_str(), &info) != 0) return errno == ENOENT;
  if (!S_ISDIR(info.st_mode)) return ::unlink(path.c_str()) == 0;
  bool ok = true;
  if (DIR* directory = ::opendir(path.c_str())) {
    while (const dirent* entry = ::readdir(directory)) {
      const std::string name = entry->d_name;
      if (name == "." || name == "..") continue;
      ok = RemoveTreeNoFollow(path + "/" + name) && ok;
    }
    ::closedir(directory);
  } else {
    ok = false;
  }
  return ::rmdir(path.c_str()) == 0 && ok;
}

std::string OwnerMarker(const RuntimeInstall& record, const VerifiedKitView& kit,
                        const char* kind) {
  const auto* variant = KitVariantFor(kit, record.title_id);
  const std::string variant_id = variant ? variant->id : std::string();
  return std::string("schema=1\nkind=") + kind + "\ninstall_id=" + record.install_id +
         "\ntitle_id=" + record.title_id + "\nkit_id=" + kit.kit_id +
         "\nfiles_sha256=" + kit.files_sha256 +
         "\nruntime_bundle_id=" + kit.runtime.bundle_id +
         "\nruntime_revision=" + kit.runtime.artifact_revision +
         "\nruntime_path=" + kit.runtime.path + "\nvariant_id=" + variant_id +
         "\ntemplate_path=" + kit.template_path +
         "\nrecipe_id=" + record.recipe_id + "\nrecipe_version=" + record.recipe_version + "\n";
}

std::string StageMarker(const RuntimeInstall& record, const VerifiedKitView& kit,
                        const std::string& kind) {
  return OwnerMarker(record, kit, kind.c_str());
}

bool MarkerEquals(const fs::path& path, const std::string& expected) {
  const auto bytes = ReadBounded(path, 4096);
  return bytes && *bytes == expected;
}

// Whether a marker holds every wanted line.
bool MarkerHasLines(const fs::path& path, const std::vector<std::string>& wanted) {
  const auto bytes = ReadBounded(path, 4096);
  if (!bytes) return false;
  std::vector<bool> seen(wanted.size());
  std::size_t start = 0;
  while (start < bytes->size()) {
    auto end = bytes->find('\n', start);
    if (end == std::string::npos) end = bytes->size();
    const auto line = bytes->substr(start, end - start);
    for (std::size_t i = 0; i < wanted.size(); ++i) seen[i] = seen[i] || line == wanted[i];
    start = end + 1;
  }
  return std::find(seen.begin(), seen.end(), false) == seen.end();
}

// Whether a marker names this install: its schema, kind, install id and title id.
// The kit, runtime and recipe lines say which kit made the folder; they decide
// whether the title needs Update (TitleCurrent), not whose folder it is.
bool MarkerIdentifies(const fs::path& path, const RuntimeInstall& record, const char* kind) {
  return MarkerHasLines(path, {"schema=1", std::string("kind=") + kind, "install_id=" + record.install_id,
                               "title_id=" + record.title_id});
}

// Whether a staging folder's marker was written by an earlier install of this game.
// The folder is named after the install id; the title id, kit and recipe can change
// between installs (a reinstall can get another title), so they are not compared.
bool StageMarkerNamesInstall(const fs::path& path, const RuntimeInstall& record, const std::string& kind) {
  // Strict: a marker with a repeated or malformed line names no install.
  const auto bytes = ReadBounded(path, 4096);
  if (!bytes) return false;
  const auto values = ParseMarker(*bytes);
  const auto value = [&](const char* key) {
    const auto found = values.find(key);
    return found == values.end() ? std::string() : found->second;
  };
  return value("schema") == "1" && value("kind") == kind && value("install_id") == record.install_id;
}

const playden::steam::json::Value* Required(
    const playden::steam::json::Value& value, const char* name,
    playden::steam::json::Value::Type type) {
  const auto* member = value.Find(name);
  return member && member->type() == type ? member : nullptr;
}

bool DescriptorMatches(const RuntimeInstall& record, std::string_view bytes) {
  if (bytes.empty() || bytes.size() > kMaxPublicationBytes) return false;
  auto parsed = playden::steam::json::Parse(
      bytes, {kMaxPublicationBytes, 4, 32, kMaxPublicationBytes});
  if (!parsed || !parsed->is_object()) return false;
  using Type = playden::steam::json::Value::Type;
  const auto* schema = Required(*parsed, "schema_version", Type::kNumber);
  // Schema 1 infers the historical per-title root; schema 2 records the actual
  // download root, which may be an existing launcher path or a selected volume.
  if (!schema) return false;
  const auto version = schema->AsUint64();
  if (version == 1) {
    if (parsed->object().size() != 11 ||
        record.install_path != "/data/homebrew/" + record.title_id + "/games/" + std::to_string(record.runtime_number))
      return false;
  } else if (version == 2 || version == 3) {
    const auto* game_root = Required(*parsed, "game_root", Type::kString);
    if (parsed->object().size() != 12 || !game_root ||
        game_root->text() != (version == 3 ? platform::WithoutUsbMountNumber(record.install_path) : record.install_path) ||
        (version == 3 && !platform::IsUsbSearchPath(game_root->text())))
      return false;
  } else {
    return false;
  }
  const auto* install = Required(*parsed, "install_id", Type::kString);
  const auto* title = Required(*parsed, "title_id", Type::kString);
  const auto* app = Required(*parsed, "app_id", Type::kNumber);
  const auto* root = Required(*parsed, "data_root", Type::kString);
  const auto* profile = Required(*parsed, "default_profile_id", Type::kString);
  const auto* revision = Required(*parsed, "settings_revision", Type::kNumber);
  const auto* runtime = Required(*parsed, "runtime_bundle_id", Type::kString);
  const auto* recipe = Required(*parsed, "recipe_id", Type::kString);
  const auto* recipe_version = Required(*parsed, "recipe_version", Type::kString);
  const auto* exit_policy = Required(*parsed, "exit_policy", Type::kString);
  return install && install->text() == record.install_id &&
         title && title->text() == record.title_id && app && app->AsUint64() == record.runtime_number &&
         root && root->text() == record.data_root && profile &&
         profile->text() == record.default_profile_id && revision &&
         revision->AsUint64() == record.settings_revision && runtime &&
         runtime->text() == record.runtime_bundle_id && recipe &&
         recipe->text() == record.recipe_id && recipe_version &&
         recipe_version->text() == record.recipe_version && exit_policy &&
         exit_policy->text() == record.exit_policy;
}

bool PublicationIdentityMatches(const RuntimeInstall& record,
                                const ProfilePublication& publication) {
  if (!(publication.install_id == record.install_id &&
         publication.title_id == record.title_id &&
         publication.data_root == record.data_root &&
         publication.profile_id == record.default_profile_id &&
         publication.runtime_bundle_id == record.runtime_bundle_id &&
         publication.recipe_id == record.recipe_id &&
         publication.recipe_version == record.recipe_version &&
         publication.settings_revision == record.settings_revision &&
         !publication.profile_bytes.empty() &&
         publication.profile_bytes.size() <= kProsperoMaxLongProfileBytes &&
         publication.profile_references_validated &&
         DescriptorMatches(record, publication.descriptor_bytes)))
    return false;
  std::set<std::string> names;
  for (const auto& preset : publication.input_presets) {
    if (!IsSafeRelative(preset.filename) ||
        fs::path(preset.filename).parent_path() != fs::path{} ||
        fs::path(preset.filename).extension() != ".input" || preset.bytes.empty() ||
        preset.bytes.size() > kMaxPublicationBytes || !names.insert(preset.filename).second)
      return false;
  }
  std::set<std::string> required;
  for (const auto& name : publication.required_input_presets)
    if (!IsSafeRelative(name) || fs::path(name).parent_path() != fs::path{} ||
        fs::path(name).extension() != ".input" || !required.insert(name).second)
      return false;
  return names == required;
}

}  // namespace

const KitTitleVariant* KitVariantFor(const VerifiedKitView& kit, const std::string& title_id) {
  const KitTitleVariant* any = nullptr;
  for (const auto& variant : kit.variants) {
    if (variant.any_title) any = &variant;
    else if (variant.title_id == title_id) return &variant;
  }
  // The any-title shell serves every managed title except its own template ID.
  return any && IsManagedTitle(title_id) && title_id != any->title_id ? any : nullptr;
}

std::vector<std::string> KitTitleCandidates(const VerifiedKitView& kit) {
  std::vector<std::string> titles;
  bool any_title = false;
  for (const auto& variant : kit.variants) {
    if (!variant.any_title) titles.push_back(variant.title_id);
    any_title |= variant.any_title;
  }
  if (any_title)
    for (int number = 1; number <= 999; ++number) {
      char title[16];
      std::snprintf(title, sizeof(title), "%s%03d", kTitleRulePrefix, number);
      if (std::find(titles.begin(), titles.end(), title) == titles.end() && KitVariantFor(kit, title))
        titles.push_back(title);
    }
  return titles;
}

std::string UnmetRecipeRequirements(const std::map<std::string, std::string>& requirements, const VerifiedKitView& kit) {
  std::string unmet;
  for (const auto& [name, value] : requirements) {
    if (name == "audio" && value == "ps5" && kit.template_audio_ps5) continue;
    unmet += (unmet.empty() ? "" : ", ") + (name == "audio" && value == "ps5" ? std::string("PS5 audio") : name + " " + value);
  }
  return unmet;
}

FilesystemPackageInstaller::FilesystemPackageInstaller(
    VerifiedKitView kit, PackageInstallPaths paths,
    PackageInstallerOperations operations)
    : kit_(std::move(kit)), paths_(std::move(paths)),
      operations_(std::move(operations)), view_consistent_(ViewConsistent()) {}

const KitTitleVariant* FilesystemPackageInstaller::Variant(
    const RuntimeInstall& record) const {
  return KitVariantFor(kit_, record.title_id);
}

// The kit view and paths never change after construction: their checks (a pass over every kit file) run once, and
// each call checks only the kit folder on disk. Resolve runs for every status query of every title.
bool FilesystemPackageInstaller::ValidView() const {
  if (!view_consistent_) return false;
  std::error_code root_error;
  const auto root_status = fs::symlink_status(kit_.root, root_error);
  return !root_error && fs::is_directory(root_status) && !fs::is_symlink(root_status);
}

bool FilesystemPackageInstaller::ViewConsistent() {
  ++kit_list_passes_;
  if (paths_.console_data_root != "/data" || paths_.host_data_root.empty() ||
      kit_.root.empty() || kit_.kit_id.empty() || !IsHexDigest(kit_.files_sha256) ||
      kit_.runtime.bundle_id.empty() || kit_.runtime.artifact_revision.empty() ||
      !IsSafeRelative(kit_.runtime.path) || !IsSafeRelative(kit_.template_path) ||
      !IsSafeRelative(kit_.template_drive_table) || !IsSafeRelative(kit_.recipe.path) ||
      kit_.recipe.id.empty() || kit_.recipe.version.empty() ||
      !IsHexDigest(kit_.recipe.sha256) || kit_.files.empty() || kit_.variants.empty() ||
      !operations_.hash_file || !operations_.hash_bytes ||
      (!operations_.free_bytes && !operations_.free_space_unverifiable) ||
      !operations_.validate_bottle || !paths_.host_data_root.is_absolute() ||
      paths_.host_data_root != paths_.host_data_root.lexically_normal() || paths_.host_data_root.filename() != "data")
    return false;
  std::set<std::string> files;
  for (const auto& file : kit_.files) {
    if (!IsSafeRelative(file.path) || !IsHexDigest(file.sha256) || file.mode > 07777 ||
        !files.insert(file.path).second)
      return false;
  }
  std::set<std::string> variant_ids;
  std::set<std::string> title_ids;
  for (const auto& variant : kit_.variants)
    if (variant.id.empty() || !IsManagedTitle(variant.title_id) ||
        !IsSafeRelative(variant.path) || !variant_ids.insert(variant.id).second ||
        !title_ids.insert(variant.title_id).second)
      return false;
  for (const auto& artifact : kit_.artifacts)
    if (artifact.artifact_id.empty() || artifact.identity.empty() ||
        !IsHexDigest(artifact.sha256) || !IsSafeRelative(artifact.path))
      return false;
  return true;
}

void FilesystemPackageInstaller::AcceptShippedRecipes(std::vector<std::string> recipe_ids) {
  shipped_recipe_ids_ = std::move(recipe_ids);
}

// The kit's own recipe at the kit's version, a recipe Playden ships (AcceptShippedRecipes)
// or the one Playden generated for this game from Steam's launch options
// (playden::GeneratedRecipeId: "steam-<app id>-auto", "gog-<id>-auto", "epic-<id>-auto", "ea-<id>-auto", "local-<uuid>-auto"). The kit's runtime and template
// run any of them; only the launch entries and bottle values differ.
bool FilesystemPackageInstaller::RecipeAccepted(const RuntimeInstall& record) const {
  if (record.recipe_id == kit_.recipe.id) return record.recipe_version == kit_.recipe.version;
  if (record.recipe_version.empty()) return false;
  if (std::find(shipped_recipe_ids_.begin(), shipped_recipe_ids_.end(), record.recipe_id) != shipped_recipe_ids_.end())
    return true;
  if (accept_recipe_ && accept_recipe_(record)) return true;
  if (record.runtime_number == 0) return false;
  if (record.game != GameId{}) return record.game.valid() && record.recipe_id == playden::GeneratedRecipeId(record.game);
  // A copy that doesn't carry its game (read back from a journal): the Steam game its number names,
  // or, for a number from the allocator's range, another store's (Local, GOG, Epic, EA) generated recipe.
  if (record.recipe_id == playden::GeneratedRecipeId(GameId::Steam(record.runtime_number))) return true;
  constexpr std::string_view kSuffix = "-auto";
  const std::string_view id = record.recipe_id;
  if (record.runtime_number < kFirstRuntimeNumber || record.runtime_number > kLastRuntimeNumber ||
      id.size() <= kSuffix.size() || id.substr(id.size() - kSuffix.size()) != kSuffix)
    return false;
  const auto game = playden::ParseInstallId(id.substr(0, id.size() - kSuffix.size()));
  return game && game->store != Store::kSteam;
}

std::optional<FilesystemPackageInstaller::ResolvedPaths>
FilesystemPackageInstaller::Resolve(const RuntimeInstall& record) const {
  if (!ValidView() || !Variant(record) ||
      record.data_root != "/data/playden/games/" + record.install_id ||
      record.install_id.empty() || record.install_id.find('/') != std::string::npos ||
      !IsManagedTitle(record.title_id) || record.default_profile_id.empty() ||
      record.default_profile_id.find('/') != std::string::npos ||
      record.runtime_bundle_id != kit_.runtime.bundle_id ||
      !RecipeAccepted(record))
    return std::nullopt;
  const fs::path game = paths_.host_data_root / "playden/games" / record.install_id;
  const fs::path title = paths_.host_data_root / "homebrew" / record.title_id;
  const fs::path library = game / "library";
  ResolvedPaths resolved;
  resolved.title = title;
  resolved.game = game;
  resolved.library = library;
  resolved.bottle = library / "prefixes/game";
  resolved.title_staging = paths_.host_data_root / "playden/staging" /
                           ("title-" + record.install_id);
  resolved.bottle_staging = paths_.host_data_root / "playden/staging" /
                            ("bottle-" + record.install_id);
  resolved.publication.profile = library / "profiles" /
                                 (record.default_profile_id + ".profile");
  resolved.publication.catalog = library / "profiles/profiles.lst";
  resolved.publication.input_directory = library / "input";
  resolved.publication.descriptor = title / "game-launch.json";
  resolved.publication.metadata = library / "profiles/.playden-publication";
  std::error_code root_error;
  const auto root_status = fs::symlink_status(paths_.host_data_root, root_error);
  if (root_error && root_error != std::errc::no_such_file_or_directory) return std::nullopt;
  if (!root_error && root_status.type() != fs::file_type::not_found &&
      (!fs::is_directory(root_status) || fs::is_symlink(root_status)))
    return std::nullopt;
  const auto safe_target = [&](const fs::path& target) {
    const auto relative = target.lexically_relative(paths_.host_data_root);
    return !relative.empty() && PathComponentsHaveNoSymlink(
                                    paths_.host_data_root, relative, true);
  };
  if (!safe_target(resolved.title) || !safe_target(resolved.publication.descriptor) ||
      !safe_target(resolved.game) || !safe_target(resolved.library) ||
      !safe_target(resolved.bottle) ||
      !safe_target(resolved.publication.profile.parent_path()) ||
      !safe_target(resolved.publication.profile) ||
      !safe_target(resolved.publication.catalog) ||
      !safe_target(resolved.publication.input_directory) ||
      !safe_target(resolved.publication.metadata) ||
      !safe_target(resolved.title_staging) || !safe_target(resolved.bottle_staging))
    return std::nullopt;
  return resolved;
}

std::vector<FilesystemPackageInstaller::Mapping>
FilesystemPackageInstaller::TitleMappings(const RuntimeInstall& record, bool shared_runtime) const {
  std::vector<Mapping> mappings;
  const auto* variant = Variant(record);
  if (!variant) return mappings;
  ++kit_list_passes_;
  std::set<std::string> destinations;
  for (const auto& file : kit_.files) {
    std::string relative;
    std::string destination;
    if (HasPrefix(file.path, variant->path, &relative)) {
      destination = relative;
    } else if (HasPrefix(file.path, kit_.runtime.path, &relative)) {
      destination = "win/wine/" + relative;
    } else {
      continue;
    }
    if (!IsSafeRelative(relative) || !IsSafeRelative(destination) ||
        !destinations.insert(destination).second)
      return {};
    // A title that shares the runtime loads win/ from the shared folder (SharedRuntime).
    if (shared_runtime && HasPrefix(destination, "win")) continue;
    Mapping mapping{&file, file.path, destination, kit_.root / file.path, nullptr};
    const auto describe = [&](const fs::path& own) {
      std::error_code error;
      const auto size = fs::file_size(own, error);
      const auto digest = operations_.hash_file(own);
      if (error || !digest) return false;
      auto described = std::make_shared<KitFile>(KitFile{own.string(), size, *digest, file.mode});
      mapping.file = described.get();
      mapping.owned = std::move(described);
      mapping.source = own;
      return true;
    };
    const bool metadata = destination == kTitleMetadataFiles[0] || destination == kTitleMetadataFiles[1];
    if (metadata) {
      const auto own = TitleMetadataPath(record, destination);
      if (!own.empty() && IsRegularNoSymlink(own) && !describe(own)) return {};
    }
    // The any-title shell's own param.json names its template ID: a game title only ever
    // gets the parameters Playden wrote for it.
    if (variant->any_title && destination == kTitleMetadataFiles[0] && !mapping.owned) return {};
    if (metadata) {
      const auto paths = Resolve(record);
      if (!paths) return {};
      if (const auto player = PlayerArtSource(record, *paths, destination, mapping.file->sha256))
        if (!describe(*player)) return {};
    }
    mappings.push_back(std::move(mapping));
  }
  return mappings;
}

std::filesystem::path FilesystemPackageInstaller::TitleMetadataPath(const RuntimeInstall& record,
                                                                    const std::string& relative) const {
  const auto paths = Resolve(record);
  if (!paths) return {};
  return relative.empty() ? paths->game / "title-metadata" : paths->game / "title-metadata" / relative;
}

bool FilesystemPackageInstaller::TitleMetadataCurrent(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths || !IsRegularNoSymlink(TitleMetadataPath(record, kTitleMetadataMarker))) return false;
  for (const auto& mapping : TitleMappings(record)) {
    if (!mapping.owned) continue;
    const auto installed = paths->title / mapping.destination_relative;
    const auto digest = IsRegularNoSymlink(installed) ? operations_.hash_file(installed) : std::nullopt;
    if (!digest || *digest != mapping.file->sha256) return false;
  }
  return true;
}

namespace {
using JsonValue = playden::steam::json::Value;

std::optional<JsonValue> ParseTitleParameters(const std::string& text) {
  auto parsed = playden::steam::json::Parse(text, {kMaxParamBytes, 8, 1024, kMaxParamBytes});
  if (!parsed || !parsed->is_object()) return std::nullopt;
  return parsed;
}

// The name the home screen shows for a param.json: its default language's titleName, else the
// first language's, else a top-level titleName (Playden's tests and older kits).
std::optional<std::string> TitleNameIn(const JsonValue& parameters) {
  const auto string_at = [](const JsonValue* object, std::string_view key) -> std::optional<std::string> {
    const auto* value = object && object->is_object() ? object->Find(key) : nullptr;
    if (!value || !value->is_string()) return std::nullopt;
    return value->text();
  };
  if (const auto* languages = parameters.Find("localizedParameters"); languages && languages->is_object()) {
    if (const auto language = string_at(languages, "defaultLanguage"))
      if (auto name = string_at(languages->Find(*language), "titleName")) return name;
    for (const auto& [key, value] : languages->object())
      if (auto name = string_at(&value, "titleName")) return name;
  }
  return string_at(&parameters, "titleName");
}

// Equal but for titleName values, wherever they are (ArtSwap sets every language's) and however the
// text is laid out (ArtSwap prints the file again).
bool SameExceptTitleNames(const JsonValue& a, const JsonValue& b) {
  if (a.type() != b.type()) return false;
  switch (a.type()) {
    case JsonValue::Type::kNull: return true;
    case JsonValue::Type::kBool: return a.boolean() == b.boolean();
    case JsonValue::Type::kNumber:
    case JsonValue::Type::kString: return a.text() == b.text();
    case JsonValue::Type::kArray:
      if (a.array().size() != b.array().size()) return false;
      for (std::size_t i = 0; i < a.array().size(); ++i)
        if (!SameExceptTitleNames(a.array()[i], b.array()[i])) return false;
      return true;
    case JsonValue::Type::kObject: {
      std::size_t a_keys = 0, b_keys = 0;
      for (const auto& [key, value] : a.object()) {
        if (key == "titleName") continue;
        ++a_keys;
        const auto* other = b.Find(key);
        if (!other || !SameExceptTitleNames(value, *other)) return false;
      }
      for (const auto& [key, value] : b.object()) b_keys += key == "titleName" ? 0 : 1;
      return a_keys == b_keys;
    }
  }
  return false;
}

struct InstalledTitleArt {
  std::string icon_sha256;   // empty: the title had no icon0.png
  std::string param_sha256;
};

std::optional<InstalledTitleArt> ReadInstalledTitleArt(const fs::path& path) {
  const auto text = path.empty() ? std::nullopt : ReadBounded(path, 512);
  if (!text) return std::nullopt;
  InstalledTitleArt art;
  bool icon = false, param = false;
  std::size_t start = 0;
  while (start < text->size()) {
    const auto end = text->find('\n', start);
    if (end == std::string::npos) return std::nullopt;
    const auto line = text->substr(start, end - start);
    if (line.rfind("icon_sha256=", 0) == 0) { art.icon_sha256 = line.substr(12); icon = true; }
    else if (line.rfind("param_sha256=", 0) == 0) { art.param_sha256 = line.substr(13); param = true; }
    start = end + 1;
  }
  if (!icon || !param || (!art.icon_sha256.empty() && !IsHexDigest(art.icon_sha256)) || !IsHexDigest(art.param_sha256))
    return std::nullopt;
  return art;
}

// Copies a regular file (never through a link) beside `to` and renames it over `to`, synced.
bool CopyFileReplacing(const fs::path& from, const fs::path& to, mode_t mode, std::uint64_t limit) {
  const auto temporary = to.parent_path() / ("." + to.filename().string() + ".adopt");
  ::unlink(temporary.c_str());
  const int input = ::open(from.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  struct stat info{};
  if (input < 0) return false;
  if (::fstat(input, &info) != 0 || !S_ISREG(info.st_mode) || static_cast<std::uint64_t>(info.st_size) > limit) {
    ::close(input);
    return false;
  }
  const int output = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
  bool ok = output >= 0 && ::fchmod(output, mode) == 0;
  std::vector<char> buffer(256 * 1024);  // heap: console worker stacks are small
  std::uint64_t copied = 0;
  while (ok) {
    const auto count = ::read(input, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) { ok = count == 0; break; }
    // Another app may still be writing the file: it never grows past the bound here.
    copied += static_cast<std::uint64_t>(count);
    if (copied > limit) { ok = false; break; }
    for (ssize_t offset = 0; ok && offset < count;) {
      const auto written = ::write(output, buffer.data() + offset, static_cast<std::size_t>(count - offset));
      if (written < 0 && errno == EINTR) continue;
      ok = written > 0;
      offset += written > 0 ? written : 0;
    }
  }
  ::close(input);
  if (output >= 0) {
    ok = ::fsync(output) == 0 && ok;
    ok = ::close(output) == 0 && ok;
  }
  if (!ok || ::rename(temporary.c_str(), to.c_str()) != 0) {
    ::unlink(temporary.c_str());
    return false;
  }
  return NativeSync(to.parent_path(), true);
}

// The regular files directly in a title's (or the adopted) sce_sys folder, by name, but for hidden
// ones (Playden's and other apps' temporaries).
std::optional<std::vector<std::string>> ListArtFiles(const fs::path& folder) {
  std::vector<std::string> names;
  if (!IsDirectoryNoSymlink(folder)) return names;
  std::error_code error;
  for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
    const auto name = it->path().filename().string();
    if (name.empty() || name[0] == '.' || !IsRegularNoSymlink(it->path())) continue;
    names.push_back(name);
  }
  if (error) return std::nullopt;
  std::sort(names.begin(), names.end());
  return names;
}
}  // namespace

std::optional<fs::path> FilesystemPackageInstaller::PlayerArtSource(const RuntimeInstall& record,
                                                                    const ResolvedPaths& paths,
                                                                    const std::string& destination,
                                                                    const std::string& expected_sha256) const {
  const auto installed = paths.title / destination;
  const bool icon = destination == kTitleMetadataFiles[1];
  const auto adopted_icon = TitleMetadataPath(record, kCustomIcon);
  // The adopted icon, for a title that has no icon of the player's in it (staged again after a move).
  const auto adopted_or_ours = [&]() -> std::optional<fs::path> {
    if (icon && IsRegularNoSymlink(adopted_icon)) return adopted_icon;
    return std::nullopt;
  };
  std::error_code error;
  if (!PathComponentsHaveNoSymlink(paths.title, destination, true) || !IsRegularNoSymlink(installed)) return adopted_or_ours();
  const auto size = fs::file_size(installed, error);
  if (error || size > kMaxCustomFileBytes) return adopted_or_ours();
  const auto digest = operations_.hash_file(installed);
  if (!digest) return adopted_or_ours();
  // The title has Playden's own file (ArtSwap's Restore puts it back): the adopted icon is dropped
  // at the next adoption.
  if (*digest == expected_sha256) return std::nullopt;
  const auto last = ReadInstalledTitleArt(TitleMetadataPath(record, kInstalledTitleArt));
  // What Playden last put there, out of date: its current file goes in again. A title an older
  // Playden made has no record; there the original another app kept beside its change
  // (ArtSwap's <file>.old) tells it apart.
  const auto playden_copy = [&](const std::string& recorded) {
    return last ? *digest == recorded : !IsRegularNoSymlink(paths.title / (destination + ".old"));
  };
  if (icon) {
    if (IsRegularNoSymlink(adopted_icon) && operations_.hash_file(adopted_icon) == digest) return adopted_icon;
    if (playden_copy(last ? last->icon_sha256 : std::string())) return adopted_or_ours();
    return installed;
  }
  // A name the player gave the title: its parameters must otherwise be Playden's (the title ID,
  // the VRR bit, anything a kit changes), or Playden's are written again with that name.
  const auto ours = TitleMetadataPath(record, destination);
  const auto expected_text = ReadBounded(IsRegularNoSymlink(ours) ? ours : kit_.root / Variant(record)->path / destination,
                                         kMaxParamBytes);
  const auto title_text = ReadBounded(installed, kMaxParamBytes);
  const auto expected = expected_text ? ParseTitleParameters(*expected_text) : std::nullopt;
  const auto title = title_text ? ParseTitleParameters(*title_text) : std::nullopt;
  const auto name = title ? TitleNameIn(*title) : std::nullopt;
  if (!expected || !name || !SameExceptTitleNames(*expected, *title)) return std::nullopt;
  const auto adopted = ReadBounded(TitleMetadataPath(record, kCustomTitleName), 2048);
  if (adopted && *adopted == *name + "\n") return installed;
  if (playden_copy(last ? last->param_sha256 : std::string())) return std::nullopt;
  return installed;
}

void FilesystemPackageInstaller::RecordInstalledTitleArt(const RuntimeInstall& record, const ResolvedPaths& paths) {
  const auto path = TitleMetadataPath(record, kInstalledTitleArt);
  const auto icon_path = paths.title / kTitleMetadataFiles[1];
  const auto icon = IsRegularNoSymlink(icon_path) ? operations_.hash_file(icon_path) : std::optional<std::string>(std::string());
  const auto param = operations_.hash_file(paths.title / kTitleMetadataFiles[0]);
  std::string detail;
  bool ok = icon && param && !path.empty() &&
            EnsureBottleDirectories(record, paths, path.parent_path(), &detail);
  if (ok) {
    const auto temporary = path.parent_path() / (std::string(kInstalledTitleArt) + ".new");
    ::unlink(temporary.c_str());
    ok = WriteFile(temporary, "icon_sha256=" + *icon + "\nparam_sha256=" + *param + "\n", 0600) &&
         SyncPath(temporary, false) && ::rename(temporary.c_str(), path.c_str()) == 0 && SyncPath(path.parent_path(), true);
    if (!ok) ::unlink(temporary.c_str());
  }
  if (!ok) {
    // Without a record nothing in the title reads as the player's: the next refresh puts Playden's back.
    if (!path.empty()) ::unlink(path.c_str());
    if (operations_.log) operations_.log("title art record failed install=" + record.install_id + " " + detail);
  }
}

PackageActionResult FilesystemPackageInstaller::AdoptCustomTitleArt(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  // A title already removed (a move that stopped part way) has nothing left to adopt.
  if (!IsDirectoryNoSymlink(paths->title)) return Complete();
  const auto mappings = TitleMappings(record);
  if (mappings.empty()) return Failed("kit-invalid", "the title's files are not known");
  const auto root = TitleMetadataPath(record, {});
  const auto failed = [&](const std::string& what) {
    if (operations_.log) operations_.log("title art adopt failed install=" + record.install_id + " " + what);
    return Failed("title-art", "The game's custom title art could not be kept (" + what + ").");
  };
  const auto ensure = [&](const fs::path& folder) {
    std::string detail;
    return EnsureBottleDirectories(record, *paths, folder, &detail);
  };
  std::vector<std::string> adopted;
  std::set<std::string> shell_files;
  for (const auto& mapping : mappings) {
    std::string name;
    if (HasPrefix(mapping.destination_relative, "sce_sys", &name) && name.find('/') == std::string::npos)
      shell_files.insert(name);
    const auto installed = paths->title / mapping.destination_relative;
    if (mapping.destination_relative == kTitleMetadataFiles[1]) {
      const auto custom = root / kCustomIcon;
      if (mapping.source == installed) {
        if (!ensure(custom.parent_path()) || !CopyFileReplacing(installed, custom, 0600, kMaxCustomFileBytes))
          return failed("icon0.png");
        adopted.push_back("icon0.png");
      } else if (mapping.source != custom && IsRegularNoSymlink(custom) && IsRegularNoSymlink(installed) &&
                 operations_.hash_file(installed) == mapping.file->sha256) {
        // The title has Playden's icon again (ArtSwap's Restore): the adopted one goes.
        if (::unlink(custom.c_str()) != 0 && errno != ENOENT) return failed("icon0.png");
        adopted.push_back("-icon0.png");
      }
    } else if (mapping.destination_relative == kTitleMetadataFiles[0] && mapping.source != installed) {
      // The title has Playden's parameters again (ArtSwap's Restore) while Playden's still carry the game's
      // name: the adopted name goes, or the next metadata write would bring it back.
      const auto custom = root / kCustomTitleName;
      const auto adopted_name = CustomTitleName(record);
      if (!adopted_name || !IsRegularNoSymlink(installed) || operations_.hash_file(installed) != mapping.file->sha256)
        continue;
      const auto ours = ReadBounded(mapping.source, kMaxParamBytes);
      const auto parameters = ours ? ParseTitleParameters(*ours) : std::nullopt;
      if (!parameters || TitleNameIn(*parameters) == adopted_name) continue;
      if (::unlink(custom.c_str()) != 0 && errno != ENOENT) return failed("title name");
      adopted.push_back("-title-name");
    } else if (mapping.destination_relative == kTitleMetadataFiles[0] && mapping.source == installed) {
      const auto text = ReadBounded(installed, kMaxParamBytes);
      const auto parameters = text ? ParseTitleParameters(*text) : std::nullopt;
      const auto name = parameters ? TitleNameIn(*parameters) : std::nullopt;
      if (!name || name->empty() || name->size() > 1024 || name->find_first_of("\r\n") != std::string::npos ||
          name->find('\0') != std::string::npos)
        continue;
      const auto custom = root / kCustomTitleName;
      if (ReadBounded(custom, 2048) == *name + "\n") continue;
      const auto temporary = custom.parent_path() / ".title-name.new";
      ::unlink(temporary.c_str());
      if (!ensure(custom.parent_path()) || !WriteFile(temporary, *name + "\n", 0600) || !SyncPath(temporary, false) ||
          ::rename(temporary.c_str(), custom.c_str()) != 0 || !SyncPath(custom.parent_path(), true)) {
        ::unlink(temporary.c_str());
        return failed("title name");
      }
      adopted.push_back("title-name");
    }
  }
  // The files the shell doesn't ship (pic0.dds, logo.png, ArtSwap's .old files): the adopted copy
  // follows the title, added, changed and removed.
  const auto title_files = paths->title / "sce_sys";
  const auto kept = root / kCustomFiles;
  const auto listed = ListArtFiles(title_files);
  const auto kept_listed = ListArtFiles(kept);
  if (!listed || !kept_listed) return failed("sce_sys listing");
  std::set<std::string> extras;
  for (const auto& name : *listed) {
    if (shell_files.count(name)) continue;
    std::error_code error;
    const auto size = fs::file_size(title_files / name, error);
    if (error || size > kMaxCustomFileBytes || extras.size() >= kMaxCustomFiles) {
      if (operations_.log) operations_.log("title art skips install=" + record.install_id + " file=" + name);
      continue;
    }
    extras.insert(name);
    std::error_code kept_error;
    if (IsRegularNoSymlink(kept / name) && fs::file_size(kept / name, kept_error) == size && !kept_error &&
        operations_.hash_file(kept / name) == operations_.hash_file(title_files / name))
      continue;
    if (!ensure(kept) || !CopyFileReplacing(title_files / name, kept / name, 0600, kMaxCustomFileBytes))
      return failed("sce_sys/" + name);
    adopted.push_back("sce_sys/" + name);
  }
  // Files gone from the title leave the adopted copy only once Playden finished putting the title in place
  // (its record): a title staged part way lacks them because they were not restored yet.
  const bool complete = ReadInstalledTitleArt(root / kInstalledTitleArt).has_value();
  for (const auto& name : *kept_listed) {
    if (extras.count(name) || !complete) continue;
    if (::unlink((kept / name).c_str()) != 0 && errno != ENOENT) return failed("sce_sys/" + name);
    adopted.push_back("-sce_sys/" + name);
  }
  if (!adopted.empty() && operations_.log) {
    std::string line = "title art adopted install=" + record.install_id;
    for (const auto& item : adopted) line += " " + item;
    operations_.log(line);
  }
  return Complete();
}

PackageActionResult FilesystemPackageInstaller::ImportCustomTitleArt(const RuntimeInstall& record, const fs::path& kept_game) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  const auto from = kept_game / "title-metadata";
  const auto root = TitleMetadataPath(record, {});
  if (!IsDirectoryNoSymlink(from / "custom") || IsDirectoryNoSymlink(root / "custom")) return Complete();
  std::string detail;
  const auto ensure = [&](const fs::path& folder) {
    return EnsureBottleDirectories(record, *paths, folder, &detail);
  };
  const auto failed = [&](const std::string& what) {
    if (operations_.log) operations_.log("title art import failed install=" + record.install_id + " " + what + " " + detail);
    return Failed("title-art", "The game's custom title art could not be brought back (" + what + ").");
  };
  // Into custom.import first, renamed into place at the end: a stop part way leaves no custom/ to
  // stand for the whole.
  const auto staging = root / "custom.import";
  if (!RemoveTreeNoFollow(staging.string()) || !ensure(staging / "sce_sys")) return failed("folder");
  std::vector<std::string> names;
  for (const char* file : {"icon0.png", "title-name"})
    if (IsRegularNoSymlink(from / "custom" / file)) names.emplace_back(file);
  const auto files = ListArtFiles(from / kCustomFiles);
  if (!files) return failed("listing");
  for (const auto& name : *files) names.push_back("sce_sys/" + name);
  for (const auto& name : names)
    if (!CopyFileReplacing(from / "custom" / name, staging / name, 0600, kMaxCustomFileBytes)) return failed(name);
  if (::rename(staging.c_str(), (root / "custom").c_str()) != 0 || !SyncPath(root, true)) return failed("rename");
  if (operations_.log) operations_.log("title art imported install=" + record.install_id + " files=" + std::to_string(names.size()));
  return Complete();
}

PackageActionResult FilesystemPackageInstaller::SeedCustomTitleArt(
    const RuntimeInstall& record, const std::function<std::optional<TitleArtSeed>()>& make) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  const auto root = TitleMetadataPath(record, {});
  // Only for the game's first title: a title, art already kept (the player's, or brought back from kept data) or a
  // record of what Playden put into a title means it had one.
  bool title_known = false;
  const bool title_exists = ExistsNoThrow(paths->title, &title_known);
  if (!title_known) return Failed("title-unavailable", "native title state is unavailable");
  if (title_exists || ExistsNoThrow(root / "custom") || ExistsNoThrow(root / kInstalledTitleArt)) return Complete();
  const auto seed = make ? make() : std::nullopt;
  if (!seed || (!seed->icon_png && seed->sce_sys_files.empty())) return Complete();
  std::string detail;
  const auto failed = [&](const std::string& what) {
    if (operations_.log) operations_.log("title art seed failed install=" + record.install_id + " " + what + " " + detail);
    return Failed("title-art", "The game's title art could not be kept (" + what + ").");
  };
  std::vector<std::pair<std::string, const std::string*>> files;
  if (seed->icon_png) files.emplace_back("icon0.png", &*seed->icon_png);
  for (const auto& [name, bytes] : seed->sce_sys_files) {
    if (name.empty() || name[0] == '.' || name.find_first_of("/\\") != std::string::npos || name == "param.json" ||
        name == "icon0.png" || files.size() > kMaxCustomFiles)
      return failed("file name " + name);
    files.emplace_back("sce_sys/" + name, &bytes);
  }
  // Into custom.seed first, renamed into place at the end: a stop part way leaves no custom/ to stand for the whole.
  const auto staging = root / "custom.seed";
  if (!RemoveTreeNoFollow(staging.string())) return failed("folder");
  if (!EnsureBottleDirectories(record, *paths, staging / "sce_sys", &detail))
    return failed("folder");
  std::string names;
  for (const auto& [name, bytes] : files) {
    if (bytes->empty() || bytes->size() > kMaxCustomFileBytes) return failed(name);
    if (!WriteFile(staging / name, *bytes, 0600) || !SyncPath(staging / name, false)) return failed(name);
    names += " " + name;
  }
  if (!SyncPath(staging / "sce_sys", true) || ::rename(staging.c_str(), (root / "custom").c_str()) != 0 ||
      !SyncPath(root, true))
    return failed("rename");
  if (operations_.log) operations_.log("title art seeded install=" + record.install_id + names);
  return Complete();
}

std::optional<std::string> FilesystemPackageInstaller::CustomTitleName(const RuntimeInstall& record) {
  const auto text = ReadBounded(TitleMetadataPath(record, kCustomTitleName), 2048);
  if (!text || text->size() < 2 || text->back() != '\n') return std::nullopt;
  auto name = text->substr(0, text->size() - 1);
  if (name.find_first_of("\r\n") != std::string::npos || name.find('\0') != std::string::npos) return std::nullopt;
  return name;
}

bool FilesystemPackageInstaller::RestoreCustomTitleFiles(const RuntimeInstall& record, const ResolvedPaths& paths) {
  const auto kept = TitleMetadataPath(record, kCustomFiles);
  const auto files = ListArtFiles(kept);
  if (!files) return false;
  for (const auto& name : *files) {
    const auto to = paths.title / "sce_sys" / name;
    // The shell's own files stay the kit's.
    if (ExistsNoThrow(to)) continue;
    if (!CopyFileReplacing(kept / name, to, 0644, kMaxCustomFileBytes)) return false;
  }
  if (!files->empty() && operations_.log)
    operations_.log("title art restored install=" + record.install_id + " files=" + std::to_string(files->size()));
  return true;
}

std::optional<std::string> FilesystemPackageInstaller::TitleIconSource(const RuntimeInstall& record) {
  const auto path = TitleMetadataPath(record, kTitleMetadataMarker);
  const auto marker = path.empty() ? std::nullopt : ReadBounded(path, 4096);
  if (!marker) return std::nullopt;
  if (*marker == "1\n") return std::string();
  // "2\n<source>\n"
  if (marker->size() < 3 || marker->compare(0, 2, "2\n") != 0 || marker->back() != '\n') return std::nullopt;
  auto source = marker->substr(2, marker->size() - 3);
  if (source.find('\n') != std::string::npos) return std::nullopt;
  return source;
}

PackageActionResult FilesystemPackageInstaller::WriteTitleMetadata(const RuntimeInstall& record,
                                                                   const std::string& param_json,
                                                                   const std::optional<std::string>& icon_png,
                                                                   const std::string& icon_source) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  if (icon_source.find_first_of("\r\n") != std::string::npos || icon_source.find('\0') != std::string::npos ||
      icon_source.size() > 1024)
    return Failed("title-metadata", "the game's title icon source is not one line");
  // The parameters name this title, whichever kit title they were made from.
  const auto parameters = playden::steam::json::Parse(param_json, {64 * 1024, 8, 1024, 64 * 1024});
  const auto* title = parameters && parameters->is_object()
                          ? Required(*parameters, "titleId", playden::steam::json::Value::Type::kString)
                          : nullptr;
  if (!title || title->text() != record.title_id)
    return Failed("title-metadata", "the title parameters do not name this title");
  const auto root = TitleMetadataPath(record, {});
  std::string detail;
  if (!EnsureBottleDirectories(record, *paths, root / "sce_sys", &detail))
    return Failed("private-directory", detail);
  // Each file is written beside its final name, synced, then moved over it.
  const auto replace = [&](const fs::path& path, const std::string& bytes) {
    const auto temporary = path.parent_path() / ("." + path.filename().string() + ".new");
    ::unlink(temporary.c_str());
    if (!WriteFile(temporary, bytes, 0600) || !SyncPath(temporary, false) ||
        ::rename(temporary.c_str(), path.c_str()) != 0 || !SyncPath(path.parent_path(), true)) {
      ::unlink(temporary.c_str());
      return false;
    }
    return true;
  };
  if (!replace(root / kTitleMetadataFiles[0], param_json))
    return Failed("title-metadata", "the game's title name could not be written");
  const auto icon = root / kTitleMetadataFiles[1];
  if (icon_png ? !replace(icon, *icon_png) : (::unlink(icon.c_str()) != 0 && errno != ENOENT))
    return Failed("title-metadata", "the game's title icon could not be written");
  if (!replace(root / kTitleMetadataMarker, "2\n" + icon_source + "\n"))
    return Failed("title-metadata", "the game's title metadata could not be recorded");
  return Complete();
}

std::vector<FilesystemPackageInstaller::Mapping>
FilesystemPackageInstaller::TemplateMappings() const {
  std::vector<Mapping> mappings;
  ++kit_list_passes_;
  for (const auto& file : kit_.files) {
    std::string relative;
    if (HasPrefix(file.path, kit_.template_path, &relative) && IsSafeRelative(relative))
      mappings.push_back({&file, file.path, relative, kit_.root / file.path, nullptr});
  }
  return mappings;
}

namespace {
bool TitleDirectoriesPublished(const fs::path& title);

// The folders of a bottle that wineboot makes on a PC and the kit (which lists files only) never brings, as all
// of them are empty in the template. Under drive_c/users/prospero: Unity's persistent data path needs
// AppData/LocalLow (Caves of Qud stops at startup without it), and TEMP and TMP name AppData/Local/Temp.
constexpr const char* kProfileFolders[] = {"AppData/LocalLow", "AppData/Local", "AppData/Local/Temp", "AppData/Roaming",
                                           "Documents", "Saved Games", "Desktop", "Downloads",
                                           "Music", "Pictures", "Videos"};
// Under drive_c: C:\ProgramData (Common AppData; the GeForce NOW SDK that Unreal games ship stops Dead by Daylight
// without it, and Cloud saves map WinProgramData there) and the public Documents folder. They stay private to the
// app: only Wine opens them.
constexpr const char* kDriveFolders[] = {"ProgramData", "users/Public/Documents"};

// Creates the missing folders of path with an explicit mode, whatever the umask
// (console titles run with umask 0). Existing folders are left as they are.
void CreateDirectoriesWithMode(const fs::path& path, mode_t mode, std::error_code& error) {
  error.clear();
  std::vector<fs::path> missing;
  for (auto current = path; !current.empty() && current != current.root_path(); current = current.parent_path()) {
    struct stat info{};
    if (::lstat(current.c_str(), &info) == 0) {
      if (!S_ISDIR(info.st_mode)) { error = std::make_error_code(std::errc::not_a_directory); return; }
      break;
    }
    missing.push_back(current);
  }
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
    if (::mkdir(it->c_str(), mode) != 0 && errno != EEXIST) { error = std::error_code(errno, std::generic_category()); return; }
    struct stat info{};
    if (::lstat(it->c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() ||
        ((info.st_mode & 07777) != mode && ::chmod(it->c_str(), mode) != 0)) {
      error = std::make_error_code(std::errc::permission_denied);
      return;
    }
  }
}
}  // namespace

namespace {
// Copies source beside destination (temp, fsync), checks it against sha256, then renames it over destination: a
// program that has the old file open keeps it.
bool ReplaceFromSource(const fs::path& source, const fs::path& destination, unsigned mode, const std::string& sha256,
                       std::vector<char>& buffer,
                       const std::function<std::optional<std::string>(const fs::path&)>& hash,
                       const std::function<void(std::uint64_t)>& report) {
  const auto temporary = destination.parent_path() / ("." + destination.filename().string() + ".refresh");
  ::unlink(temporary.c_str());
  const int input = ::open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  const int output = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  bool ok = input >= 0 && output >= 0 && ::fchmod(output, mode) == 0;
  while (ok) {
    const auto count = ::read(input, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) { ok = count == 0; break; }
    for (ssize_t offset = 0; ok && offset < count;) {
      const auto written = ::write(output, buffer.data() + offset, static_cast<std::size_t>(count - offset));
      if (written < 0 && errno == EINTR) continue;
      ok = written > 0; offset += written > 0 ? written : 0;
    }
    if (ok && report) report(static_cast<std::uint64_t>(count));
  }
  ok = ok && ::fsync(output) == 0;
  if (input >= 0) ::close(input);
  if (output >= 0) ok = ::close(output) == 0 && ok;
  const auto copied = ok ? hash(temporary) : std::nullopt;
  if (!copied || *copied != sha256 || ::rename(temporary.c_str(), destination.c_str()) != 0) {
    ::unlink(temporary.c_str());
    return false;
  }
  return true;
}
}  // namespace

const FilesystemPackageInstaller::SharedRuntimeFolder* FilesystemPackageInstaller::SharedRuntime(
    const RuntimeInstall& record) const {
  const auto* variant = Variant(record);
  if (!variant || !ValidView()) return nullptr;
  if (const auto found = shared_runtimes_.find(variant->id); found != shared_runtimes_.end()) return found->second.get();
  ++kit_list_passes_;
  auto runtime = std::make_shared<SharedRuntimeFolder>();
  for (const auto& file : kit_.files) {
    std::string relative, destination;
    if (HasPrefix(file.path, variant->path, &relative)) destination = relative;
    else if (HasPrefix(file.path, kit_.runtime.path, &relative)) destination = "win/wine/" + relative;
    else continue;
    if (!HasPrefix(destination, "win")) continue;
    if (!IsSafeRelative(destination)) return nullptr;
    runtime->mappings.push_back({&file, file.path, destination, kit_.root / file.path, nullptr});
    runtime->bytes += file.size;
  }
  std::sort(runtime->mappings.begin(), runtime->mappings.end(),
            [](const Mapping& left, const Mapping& right) { return left.destination_relative < right.destination_relative; });
  std::string listing;
  for (std::size_t i = 0; i < runtime->mappings.size(); ++i) {
    const auto& mapping = runtime->mappings[i];
    if (i > 0 && mapping.destination_relative == runtime->mappings[i - 1].destination_relative) return nullptr;
    char mode[16];
    std::snprintf(mode, sizeof(mode), "%04o", mapping.file->mode);
    listing += mapping.destination_relative + "\t" + mapping.file->sha256 + "\t" + mode + "\n";
  }
  const auto digest = runtime->mappings.empty() ? std::nullopt : operations_.hash_bytes(listing);
  if (!digest || !IsHexDigest(*digest)) return nullptr;
  runtime->digest = *digest;
  runtime->host = paths_.host_data_root / kRuntimeFolders / *digest;
  runtime->pointer = paths_.console_data_root + "/" + kRuntimeFolders + "/" + *digest + "\n";
  runtime->folder = runtime->pointer.substr(0, runtime->pointer.size() - 1);
  runtime->stage_text = "schema=1\nkind=runtime\ndigest=" + *digest + "\n";
  runtime->owner_text = runtime->stage_text + "kit_id=" + kit_.kit_id + "\nfiles_sha256=" + kit_.files_sha256 +
                        "\nruntime_revision=" + kit_.runtime.artifact_revision + "\n";
  return shared_runtimes_.emplace(variant->id, std::move(runtime)).first->second.get();
}

bool FilesystemPackageInstaller::TitleSharesRuntime(const ResolvedPaths& paths) const {
  return ExistsNoThrow(paths.title / kRuntimePointer);
}

PackageActionResult FilesystemPackageInstaller::EnsureRuntime(const RuntimeInstall& record,
                                                              const SharedRuntimeFolder& runtime, bool hash) {
  const auto started = PartTimes::Clock::now();
  const auto relative = runtime.host.lexically_relative(paths_.host_data_root);
  if (relative.empty() || !PathComponentsHaveNoSymlink(paths_.host_data_root, relative, true))
    return Failed("runtime-invalid", "the shared runtime folder's path contains a symbolic link");
  bool known = false;
  const bool existed = ExistsNoThrow(runtime.host, &known);
  if (!known) return Failed("runtime-unavailable", "the shared runtime folder can't be read");
  if (!existed) {
    const auto staging = paths_.host_data_root / "playden/staging" / ("runtime-" + runtime.digest);
    // A stopped first copy of this runtime holds up to its whole size: it goes before the free-space check.
    if (MarkerEquals(staging / kStageOwner, runtime.stage_text)) RemoveTreeNoFollow(staging.string());
    const auto copied = CopyMappings(record, runtime.mappings, staging, runtime.host, "runtime", kRuntimeOwner,
                                     runtime.stage_text, runtime.owner_text);
    if (copied.state != PackageActionState::kComplete) return copied;
  }
  struct stat info{};
  // A folder FTP made or moved belongs to root, and Playden could not replace a file in it.
  if (!IsDirectoryNoSymlink(runtime.host) || ::lstat(runtime.host.c_str(), &info) != 0 || info.st_uid != ::geteuid() ||
      !MarkerHasLines(runtime.host / kRuntimeOwner, {"schema=1", "kind=runtime", "digest=" + runtime.digest}))
    return Failed("runtime-foreign", "the shared runtime folder is not Playden's");
  std::vector<char> buffer(kCopyBufferBytes);  // heap: console worker stacks are small
  std::size_t replaced = 0;
  for (const auto& mapping : runtime.mappings) {
    if (operations_.canceled && operations_.canceled()) return Canceled();
    const auto destination = runtime.host / mapping.destination_relative;
    bool mode_ok = false;
    std::error_code size_error;
    bool same = PathComponentsHaveNoSymlink(runtime.host, mapping.destination_relative, true) &&
                IsRegularNoSymlink(destination) && fs::file_size(destination, size_error) == mapping.file->size &&
                !size_error && (FileMode(destination, &mode_ok) & mapping.file->mode) == mapping.file->mode && mode_ok;
    // A folder made just now is hashed once: it replaces a title's own copy, which then goes.
    if (same && (hash || !existed)) {
      const auto digest = operations_.hash_file(destination);
      same = digest && *digest == mapping.file->sha256;
    }
    if (same) continue;
    if (!PathComponentsHaveNoSymlink(runtime.host, mapping.destination_relative, false))
      return Failed("runtime-invalid", "the shared runtime folder contains a symbolic link");
    if (!IsDirectoryNoSymlink(destination.parent_path())) {
      std::error_code created;
      CreateDirectoriesWithMode(destination.parent_path(), 0777, created);
      if (created || !IsDirectoryNoSymlink(destination.parent_path()))
        return Failed("runtime-copy", "a shared runtime folder could not be made");
    }
    ::unlink((destination.parent_path() / ("." + destination.filename().string() + ".refresh")).c_str());
    if (ExistsNoThrow(destination) && !IsRegularNoSymlink(destination))
      return Failed("runtime-copy", "a shared runtime file is not a regular file");
    if (!ReplaceFromSource(mapping.source, destination, mapping.file->mode, mapping.file->sha256, buffer,
                           operations_.hash_file, {}))
      return Failed("runtime-copy", "a shared runtime file could not be replaced");
    ++replaced;
  }
  if (replaced > 0 && !SyncTree(runtime.host, false))
    return Failed("sync-failed", "the shared runtime folder was not durably synced");
  if (operations_.log)
    operations_.log("runtime ensure install=" + record.install_id + " digest=" + runtime.digest.substr(0, 12) +
                    " created=" + std::to_string(!existed) + " hashed=" + std::to_string(hash) +
                    " replaced=" + std::to_string(replaced) + " " + PartTimes{}.Summary(started));
  return Complete();
}

bool FilesystemPackageInstaller::WriteRuntimePointer(const ResolvedPaths& paths,
                                                     const SharedRuntimeFolder& runtime) const {
  const auto path = paths.title / kRuntimePointer;
  if (ReadBounded(path, 512) == runtime.pointer) return SyncPath(path, false) && SyncPath(paths.title, true);
  const auto temporary = paths.title / (std::string(".") + kRuntimePointer + ".new");
  ::unlink(temporary.c_str());
  if (!WriteFile(temporary, runtime.pointer, 0666) || !SyncPath(temporary, false) ||
      ::rename(temporary.c_str(), path.c_str()) != 0 || !SyncPath(paths.title, true)) {
    ::unlink(temporary.c_str());
    return false;
  }
  return true;
}

std::uint64_t FilesystemPackageInstaller::TitleRuntimeCopyBytes(const RuntimeInstall& record, std::string* folder,
                                                                bool* folder_present) {
  if (!share_runtime_) return 0;
  const auto paths = Resolve(record);
  const auto* runtime = paths ? SharedRuntime(record) : nullptr;
  if (!runtime || !IsDirectoryNoSymlink(paths->title / "win") || !TitleCurrent(record)) return 0;
  if (folder) *folder = runtime->folder;
  if (folder_present) *folder_present = IsDirectoryNoSymlink(runtime->host);
  return runtime->bytes;
}

PackageActionResult FilesystemPackageInstaller::ShareTitleRuntime(const RuntimeInstall& record,
                                                                  const std::function<bool()>& stopped) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  if (!share_runtime_)
    return Failed("runtime-share-unavailable", "The installed runtime kit can't share its files between games.");
  if (!IsDirectoryNoSymlink(paths->title) || !TitleOwned(record, *paths))
    return Failed("title-unavailable", "The game's PS5 title is not in place; Repair it first.");
  // The title's shell must read the pointer: only a title made or updated from this kit has it.
  if (!TitleCurrent(record)) return Failed("title-not-current", "Update the game first: press Update on the game page.");
  const auto* runtime = SharedRuntime(record);
  if (!runtime) return Failed("kit-invalid", "the runtime kit's files are not known");
  const auto win = paths->title / "win";
  bool known = false;
  const bool own_copy = ExistsNoThrow(win, &known);
  if (!known) return Failed("title-unavailable", "native title state is unavailable");
  if (!own_copy && TitleSharesRuntime(*paths) && TitleFilesMatch(record, *paths)) return Complete();
  const auto ensured = EnsureRuntime(record, *runtime, false);
  if (ensured.state != PackageActionState::kComplete) return ensured;
  // A game started from Home while the folder was made reads the title as it was: it is left alone.
  if (stopped && !stopped()) return Failed("title-running", "The game is running: close it and try again.");
  // Pointer first, then win/ goes: a stop between them leaves a title that runs and still has win/ to free.
  if (!WriteRuntimePointer(*paths, *runtime))
    return Failed("runtime-pointer", "the title's runtime-root file could not be written");
  if (own_copy && (!IsDirectoryNoSymlink(win) || !RemoveTreeNoFollow(win.string()) || !SyncPath(paths->title, true)))
    return Failed("runtime-copy-remove", "the title's own copy of the runtime kit could not be removed");
  if (!TitleFilesMatch(record, *paths))
    return Failed("runtime-share-verify", "the title does not match the runtime kit after sharing its files");
  if (operations_.log)
    operations_.log("runtime shared install=" + record.install_id + " title=" + record.title_id +
                    " digest=" + runtime->digest.substr(0, 12) + " freed=" + std::to_string(own_copy ? runtime->bytes : 0));
  return Complete();
}

PackageActionResult FilesystemPackageInstaller::SweepRuntimes() {
  const auto folders = paths_.host_data_root / kRuntimeFolders;
  // A runtime staged by a stopped install, before the runtimes folder may even exist. All host work runs on one
  // worker, so no copy is under way here.
  std::size_t stages_removed = 0;
  const auto staging = paths_.host_data_root / "playden/staging";
  if (DIR* listing = IsDirectoryNoSymlink(staging) ? ::opendir(staging.c_str()) : nullptr) {
    std::vector<std::string> stages;
    while (const dirent* entry = ::readdir(listing)) {
      const std::string name = entry->d_name;
      if (name.rfind("runtime-", 0) == 0 && IsHexDigest(name.substr(8))) stages.push_back(name);
    }
    ::closedir(listing);
    for (const auto& name : stages)
      if (MarkerEquals(staging / name / kStageOwner, "schema=1\nkind=runtime\ndigest=" + name.substr(8) + "\n") &&
          RemoveTreeNoFollow((staging / name).string()))
        ++stages_removed;
  }
  if (operations_.log && stages_removed > 0) operations_.log("runtime sweep stages removed=" + std::to_string(stages_removed));
  bool known = false;
  if (!ExistsNoThrow(folders, &known)) return known ? Complete() : Failed("runtime-sweep", "runtimes folder unreadable");
  if (!IsDirectoryNoSymlink(folders)) return Failed("runtime-sweep", "runtimes folder is not a folder");
  // Every folder that could name a runtime: each title in /data/homebrew (whatever its owner: a title FTP copied in
  // runs too) and each title being staged. Anything unreadable stops the pass.
  std::set<std::string> named;
  const auto collect = [&](const fs::path& parent, const std::string& prefix) {
    if (!ExistsNoThrow(parent, &known)) return known;
    DIR* listing = ::opendir(parent.c_str());
    if (!listing) return false;
    bool ok = true;
    errno = 0;
    while (const dirent* entry = ::readdir(listing)) {
      const std::string name = entry->d_name;
      if (name == "." || name == ".." || name.compare(0, prefix.size(), prefix) != 0) { errno = 0; continue; }
      // Only a folder can be a title (/data/homebrew also holds files, such as a homebrew app's dev.conf).
      struct stat entry_info{};
      if (::lstat((parent / name).c_str(), &entry_info) != 0) { ok = false; break; }
      if (!S_ISDIR(entry_info.st_mode)) { errno = 0; continue; }
      const auto pointer = parent / name / kRuntimePointer;
      bool pointer_known = false;
      if (ExistsNoThrow(pointer, &pointer_known)) {
        const auto text = ReadRuntimePointer(pointer);
        if (!text) { ok = false; break; }
        if (!text->empty()) named.insert(*text);
      } else if (!pointer_known) {
        ok = false;
        break;
      }
      errno = 0;
    }
    if (errno != 0) ok = false;
    ::closedir(listing);
    return ok;
  };
  if (!collect(paths_.host_data_root / "homebrew", "") || !collect(paths_.host_data_root / "playden/staging", "title-")) {
    if (operations_.log) operations_.log("runtime sweep stopped: a title could not be read");
    return Failed("runtime-sweep", "a title could not be read");
  }
  std::vector<std::string> unused;
  std::size_t kept = 0;
  {
    DIR* listing = ::opendir(folders.c_str());
    if (!listing) return Failed("runtime-sweep", "runtimes folder unreadable");
    errno = 0;
    bool ok = true;
    while (const dirent* entry = ::readdir(listing)) {
      const std::string name = entry->d_name;
      if (name.rfind(".remove-", 0) == 0 && IsHexDigest(name.substr(8))) unused.push_back(name);
      else if (IsHexDigest(name)) {
        if (named.count(paths_.console_data_root + "/" + kRuntimeFolders + "/" + name)) ++kept;
        else unused.push_back(name);
      }
      errno = 0;
    }
    if (errno != 0) ok = false;
    ::closedir(listing);
    if (!ok) return Failed("runtime-sweep", "runtimes folder unreadable");
  }
  std::size_t removed = 0, left = 0;
  // Only Playden's own runtime folders go, retired ones (".remove-<digest>") included: owned by the app and marked.
  const auto ours = [&](const fs::path& path, const std::string& digest) {
    struct stat info{};
    return ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid() &&
           MarkerHasLines(path / kRuntimeOwner, {"schema=1", "kind=runtime", "digest=" + digest});
  };
  for (const auto& name : unused) {
    auto path = folders / name;
    const bool retired_name = name.rfind(".remove-", 0) == 0;
    const auto digest = retired_name ? name.substr(8) : name;
    if (!ours(path, digest)) { ++left; continue; }
    if (!retired_name) {
      // Renamed first, so a stop while deleting leaves nothing any title could name.
      const auto retired = folders / (".remove-" + name);
      bool retired_known = false;
      if (ExistsNoThrow(retired, &retired_known) && (!ours(retired, digest) || !RemoveTreeNoFollow(retired.string()))) {
        ++left;
        continue;
      }
      if (!retired_known || ::rename(path.c_str(), retired.c_str()) != 0) { ++left; continue; }
      SyncPath(folders, true);
      path = retired;
    }
    if (RemoveTreeNoFollow(path.string())) ++removed;
    else ++left;
  }
  SyncPath(folders, true);
  if (operations_.log && (removed > 0 || left > 0))
    operations_.log("runtime sweep kept=" + std::to_string(kept) + " removed=" + std::to_string(removed) +
                    " left=" + std::to_string(left));
  return Complete();
}

bool FilesystemPackageInstaller::TitleMatches(
    const RuntimeInstall& record, const ResolvedPaths& paths) const {
  return IsDirectoryNoSymlink(paths.title) &&
         MarkerEquals(paths.title / kTitleOwner, OwnerMarker(record, kit_, "title")) &&
         TitleFilesMatch(record, paths) && TitleDirectoriesPublished(paths.title);
}

bool FilesystemPackageInstaller::TitleOwned(
    const RuntimeInstall& record, const ResolvedPaths& paths) const {
  return IsDirectoryNoSymlink(paths.title) && MarkerIdentifies(paths.title / kTitleOwner, record, "title");
}

bool FilesystemPackageInstaller::TitleFilesMatch(
    const RuntimeInstall& record, const ResolvedPaths& paths) const {
  if (!IsDirectoryNoSymlink(paths.title)) return false;
  const bool shared = TitleSharesRuntime(paths);
  const auto mappings = TitleMappings(record, shared);
  if (mappings.empty()) return false;
  if (shared) {
    // The pointer names this kit's runtime folder, and the folder is Playden's. Its files are checked when Playden
    // writes (install, Update, Repair, sharing): a change there never stops a game here, nor every game that shares it.
    // The pointer is read as the shell reads it (the newline optional) and the folder is there; its marker and
    // files are checked when Playden writes.
    const auto* runtime = SharedRuntime(record);
    if (!runtime || ReadRuntimePointer(paths.title / kRuntimePointer) != runtime->folder ||
        !IsDirectoryNoSymlink(runtime->host))
      return false;
  }
  const auto started = PartTimes::Clock::now();
  PartTimes times;
  for (const auto& mapping : mappings) {
    const auto path = paths.title / mapping.destination_relative;
    bool mode_ok = false;
    std::error_code size_error;
    auto since = PartTimes::Clock::now();
    const auto size = fs::file_size(path, size_error);
    // The kit's mode, or more: a title opened to FTP (a recursive chmod, or Playden 0.12's first open pass) is
    // still current; the title shell checks no title file's mode. A file missing a bit (execute) is not.
    const auto mode = FileMode(path, &mode_ok);
    if (!PathComponentsHaveNoSymlink(paths.title, mapping.destination_relative, true) ||
        !IsRegularNoSymlink(path) || size_error || size != mapping.file->size ||
        !mode_ok || (mode & mapping.file->mode) != mapping.file->mode)
      return false;
    times.Add("checks", since);
  }
  if (operations_.log)
    operations_.log("title check files=" + std::to_string(mappings.size()) + " " + times.Summary(started));
  return true;
}

bool FilesystemPackageInstaller::OpenModes(const RuntimeInstall& record, const ResolvedPaths& paths) const {
  // A title keeps the shell it was made with after a kit swap, and an older shell wants 0700/0600.
  return open_modes_ && MarkerEquals(paths.title / kTitleOwner, OwnerMarker(record, kit_, "title"));
}

bool FilesystemPackageInstaller::OpenModes(const RuntimeInstall& record) const {
  const auto paths = Resolve(record);
  return paths && OpenModes(record, *paths);
}

PrivateTraversal FilesystemPackageInstaller::BottleTraversal(const ResolvedPaths& paths) const {
  return {{paths.game, paths.library, paths.library / "prefixes", paths.bottle}, 0700};
}

bool FilesystemPackageInstaller::BottleTreeAdmitted(const ResolvedPaths& paths, const fs::path& directory) const {
  // With the capability a bottle may be open whatever its title (one made from an older kit is put back to 0700 by
  // HealBottle before it starts); that title's start check, which Playden runs too, still has the last word.
  return open_modes_ ? IsOwnedDirectoryTree(paths.game, directory)
                     : IsPrivateDirectoryTree(paths.game, directory, BottleTraversal(paths));
}

bool FilesystemPackageInstaller::EnsureBottleDirectories(const RuntimeInstall& record, const ResolvedPaths& paths,
                                                         const fs::path& directory, std::string* detail) const {
  if (!open_modes_)
    return EnsurePrivateDirectories(paths_.host_data_root, paths.game, directory, detail, BottleTraversal(paths));
  return EnsureOpenDirectories(paths_.host_data_root, paths.game, directory, detail,
                               OpenModes(record, paths) ? 0777 : 0700);
}

bool FilesystemPackageInstaller::BottleOwned(
    const RuntimeInstall& record, const ResolvedPaths& paths) const {
  return BottleTreeAdmitted(paths, paths.bottle) &&
         MarkerIdentifies(paths.bottle / kTemplateOwner, record, "template") &&
         operations_.validate_bottle(paths.bottle);
}

bool FilesystemPackageInstaller::ArtifactsMatch(
    const RuntimeInstall& record, const ResolvedPaths& paths) const {
  if (record.artifacts.size() != kit_.artifacts.size()) return false;
  std::set<std::string> matched;
  for (const auto& artifact : record.artifacts) {
    const auto found = std::find_if(
        kit_.artifacts.begin(), kit_.artifacts.end(), [&](const KitArtifact& expected) {
          return expected.artifact_id == artifact.artifact_id &&
                 expected.identity == artifact.identity && expected.sha256 == artifact.sha256;
        });
    if (found == kit_.artifacts.end() || !matched.insert(found->artifact_id).second)
      return false;
    // A title that shares the runtime has its win/ artifacts in the shared folder.
    const auto* runtime = found->location == ImmutableArtifactLocation::kStagedTitle && HasPrefix(found->path, "win") &&
                                  TitleSharesRuntime(paths)
                              ? SharedRuntime(record)
                              : nullptr;
    if (found->location == ImmutableArtifactLocation::kStagedTitle && HasPrefix(found->path, "win") &&
        TitleSharesRuntime(paths) && !runtime)
      return false;
    const fs::path root = found->location == ImmutableArtifactLocation::kKit ? kit_.root
                          : runtime                                          ? runtime->host
                                                                             : paths.title;
    const fs::path path = root / found->path;
    if (!PathComponentsHaveNoSymlink(root, found->path, true) ||
        !IsRegularNoSymlink(path))
      return false;
    const auto hash = operations_.hash_file(path);
    if (!hash || *hash != found->sha256) return false;
  }
  return matched.size() == kit_.artifacts.size();
}

std::string FilesystemPackageInstaller::AdmissionDiagnostic(const RuntimeInstall& record) {
  const auto prefix = paths_.host_data_root == fs::path("/data") ? std::string{} : paths_.host_data_root.parent_path().string();
  PwTitlePublicationPlatform platform{};
  platform.host_root = prefix.empty() ? nullptr : prefix.c_str(); platform.owner_uid = ::geteuid();
  // The pinned shell's check, with the modes the title's own shell wants.
  platform.strict_modes = OpenModes(record) ? 0 : 1;
  platform.try_lock_shared = [](void*, int descriptor) {
#if defined(__PROSPERO__) || (defined(PLAYDEN_PLATFORM_PS5) && PLAYDEN_PLATFORM_PS5)
    return playden_ps5_file_lock(descriptor, LOCK_SH | LOCK_NB);
#else
    return ::flock(descriptor, LOCK_SH | LOCK_NB);
#endif
  };
  const auto canonical = "/data/homebrew/" + record.title_id + "/game-launch.json";
  PwTitlePublicationDescriptor descriptor{}; char error[256]{};
  if (pw_title_publication_read_descriptor(canonical.c_str(), record.title_id.c_str(), &platform,
      &descriptor, error, sizeof(error)) != PW_OK) return std::string("descriptor: ") + error;
  PwTitlePublicationLease lease{}; pw_title_publication_lease_init(&lease);
  const int status = pw_title_publication_open(&descriptor, &platform, &lease, error, sizeof(error));
  // Nothing is wrong with the title: Repair can't help, and the game's page says what is.
  if (status == PW_TITLE_PUBLICATION_ADMISSION_DRIVE_MISSING) return kAdmissionDriveMissing;
  if (status == PW_TITLE_PUBLICATION_ADMISSION_DRIVE_AMBIGUOUS) return kAdmissionDriveAmbiguous;
  if (status != PW_OK) return "admission status=" + std::to_string(status) + ": " + error;
  pw_title_publication_close(&lease);
  return "ok";
}

std::string FilesystemPackageInstaller::QuickAdmission(const RuntimeInstall& record) {
  // The title reads user.reg at its start check (stage 7) as an app-owned, single-link
  // regular file, in mode 0600 or 0644 unless its shell has publication-open-modes. Wine saving
  // it with umask 0 leaves 0666, which RepairBottle fixes; the rest of the check runs at Play and Update.
  const auto paths = Resolve(record);
  if (!paths) return "kit or record is invalid";
  struct stat info{};
  const auto path = paths->bottle / "user.reg";
  if (::lstat(path.c_str(), &info) != 0) return "stage 7: user.reg is missing";
  const auto mode = info.st_mode & 07777;
  const bool mode_admitted = OpenModes(record, *paths) || mode == 0600 || mode == 0644;
  if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1 || !mode_admitted) {
    char octal[8]; std::snprintf(octal, sizeof(octal), "%04o", static_cast<unsigned>(mode));
    return std::string("stage 7: user.reg mode ") + octal + " is not admitted";
  }
  return "ok";
}

PackageActionResult FilesystemPackageInstaller::RepairBottle(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  if (!BottleTreeAdmitted(*paths, paths->bottle))
    return Failed("repair-ownership", "the bottle is not this install's private directory");
  // Wine saves registry hives with the process umask; earlier per-game titles
  // ran with umask 0 and left them 0666. Only app-owned regular files change.
  // The change goes through a descriptor opened without following a link and checked to be the hive: an open
  // bottle's folder can be written over FTP between a look and a chmod by path.
  for (const char* name : {"user.reg", "system.reg", "userdef.reg"}) {
    const auto path = paths->bottle / name;
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) continue;
    if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1)
      return Failed("repair-ownership", std::string(name) + " is not an app-owned regular file");
    if ((info.st_mode & 07777) == 0600) continue;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat opened{};
    const bool same = fd >= 0 && ::fstat(fd, &opened) == 0 && S_ISREG(opened.st_mode) && opened.st_dev == info.st_dev &&
                      opened.st_ino == info.st_ino && opened.st_uid == ::geteuid() && opened.st_nlink == 1;
    const bool changed = same && ::fchmod(fd, 0600) == 0;
    if (fd >= 0) ::close(fd);
    if (!same) return Failed("repair-ownership", std::string(name) + " changed while it was repaired");
    if (!changed || !SyncPath(path, false))
      return Failed("repair-mode", std::string(name) + " permissions could not be restored");
  }
  AddMissingBottleFolders(record, *paths);
  // A title that shares the runtime: every file of the shared folder is checked against the kit and a changed one put
  // back, for every game that shares it (#1001). A folder of another kit's runtime is left for Update.
  if (share_runtime_ && TitleSharesRuntime(*paths))
    if (const auto* runtime = SharedRuntime(record);
        runtime && ReadRuntimePointer(paths->title / kRuntimePointer) == runtime->folder)
      if (const auto ensured = EnsureRuntime(record, *runtime, true); ensured.state != PackageActionState::kComplete)
        return ensured;
  return SettleBottleModes(record);
}

void FilesystemPackageInstaller::AddMissingBottleFolders(const RuntimeInstall& record, const ResolvedPaths& paths) {
  // A bottle made before a folder joined the lists gets it here. Folders already there are left as they are, whatever
  // their mode (FTP or a kit downgrade may have opened them), and the missing ones below are made: 0777 in an open
  // bottle (SettleBottleModes then opens what is in them), else 0700. One that can't be made is logged, never a
  // failure of the repair.
  const mode_t mode = OpenModes(record, paths) ? 0777 : 0700;
  const auto drive = paths.bottle / "drive_c";
  std::vector<std::string> added, failed;
  const auto ensure = [&](const fs::path& relative, mode_t mode) {
    struct stat info{};
    if (::lstat((drive / relative).c_str(), &info) == 0 || errno != ENOENT) return;
    auto current = platform::ManagedDirectory::Open(drive, platform::DirectoryPolicy::kApprovedTree);
    for (const auto& part : relative) {
      auto next = current ? current->OpenChild(part.string(), platform::DirectoryPolicy::kApprovedTree, true, mode)
                          : std::nullopt;
      if (!next || !next->Sync() || !current->Sync()) {
        failed.push_back(relative.string());
        return;
      }
      current = std::move(next);
    }
    added.push_back(relative.string());
  };
  for (const char* folder : kDriveFolders) ensure(folder, mode);
  for (const char* folder : kProfileFolders) ensure(fs::path("users/prospero") / folder, mode);
  if (operations_.log && (!added.empty() || !failed.empty())) {
    std::string line = "bottle folders install=" + record.install_id;
    for (const auto& folder : added) line += " added=" + folder;
    for (const auto& folder : failed) line += " failed=" + folder;
    operations_.log(line);
  }
}

namespace {
// The entry of `folder` that equals `name` but for ASCII case: Wine finds a folder whatever its case, so a second one
// differing only in case would split what the game reads and writes. Ambiguous (two such entries) or unlisted: refused.
enum class CaseMatch { kNone, kOne, kRefused };
CaseMatch SameNameOtherCase(const fs::path& folder, const std::string& name, std::string* found) {
  const auto lower = [](std::string text) {
    for (auto& value : text) value = static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
    return text;
  };
  const auto wanted = lower(name);
  std::size_t matches = 0;
  DIR* listing = ::opendir(folder.c_str());
  if (!listing) return CaseMatch::kRefused;
  errno = 0;
  while (const dirent* entry = ::readdir(listing)) {
    const std::string candidate = entry->d_name;
    if (candidate != "." && candidate != ".." && lower(candidate) == wanted && ++matches == 1) *found = candidate;
    errno = 0;
  }
  const bool failed = errno != 0;
  ::closedir(listing);
  if (failed || matches > 1) return CaseMatch::kRefused;
  return matches == 1 ? CaseMatch::kOne : CaseMatch::kNone;
}
}  // namespace

void FilesystemPackageInstaller::AddProfileFolders(const RuntimeInstall& record, const std::vector<std::string>& folders,
                                                   std::vector<std::string>* added, std::vector<std::string>* failed) {
  if (folders.empty()) return;
  const auto paths = Resolve(record);
  if (!paths) {
    if (failed) failed->insert(failed->end(), folders.begin(), folders.end());
    return;
  }
  const auto user = paths->bottle / "drive_c/users/prospero";
  struct stat info{};
  if (::lstat(user.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return;  // the bottle is not made yet
  const mode_t mode = OpenModes(record, *paths) ? 0777 : 0700;
  for (const auto& folder : folders) {
    bool made = false, ok = IsProfileSaveFolder(folder);
    auto current = ok ? platform::ManagedDirectory::Open(user, platform::DirectoryPolicy::kApprovedTree) : std::nullopt;
    ok = ok && current.has_value();
    fs::path at = user;
    std::size_t start = 0;
    while (ok && start <= folder.size()) {
      const auto end = std::min(folder.find('/', start), folder.size());
      std::string name = folder.substr(start, end - start);
      start = end + 1;
      struct stat child{};
      bool exists = current->InspectChild(name, &child);
      if (!exists && errno != ENOENT) { ok = false; break; }
      if (!exists) {
        std::string other;
        const auto match = SameNameOtherCase(at, name, &other);
        if (match == CaseMatch::kRefused) { ok = false; break; }
        if (match == CaseMatch::kOne) {
          name = std::move(other);
          exists = current->InspectChild(name, &child);
          if (!exists) { ok = false; break; }
        }
      }
      if (exists && !S_ISDIR(child.st_mode)) { ok = false; break; }
      auto next = current->OpenChild(name, platform::DirectoryPolicy::kApprovedTree, !exists, mode);
      if (!next || (!exists && (!next->Sync() || !current->Sync()))) { ok = false; break; }
      made = made || !exists;
      at /= name;
      current = std::move(next);
    }
    if (!ok) {
      if (failed) failed->push_back(folder);
    } else if (made && added) {
      added->push_back(folder);
    }
  }
}

PackageActionResult FilesystemPackageInstaller::SettleBottleModes(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  if (OpenModes(record, *paths)) return OpenBottle(record, *paths);
  const auto traversal = BottleTraversal(*paths);
  if (!IsPrivateDirectoryTree(paths->game, paths->bottle, traversal))
    return Failed("repair-ownership", "the bottle is not this install's private directory");
  // A title made by an older kit admits only 0700 there until Update refreshes it; 0711 (a bottle-profile-shared
  // development kit's) goes back. The profile itself is left as it is: no kit checks below the bottle.
  auto folders = traversal.folders;
  folders.push_back(paths->bottle / "drive_c");
  folders.push_back(paths->bottle / "drive_c/users");
  for (const auto& folder : folders)
    if (!SetTraversableMode(folder, 0700))
      return Failed("repair-mode", "the permissions of " + folder.string() + " could not be set: " + strerror(errno));
  if (operations_.log)
    operations_.log("bottle modes install=" + record.install_id + " way=0700" +
                    (open_modes_ ? " title-not-current" : "") + " profile=unchanged");
  return Complete();
}

PackageActionResult FilesystemPackageInstaller::OpenBottle(const RuntimeInstall& record, const ResolvedPaths& paths) {
  if (!IsOwnedDirectoryTree(paths.game, paths.bottle))
    return Failed("repair-ownership", "the bottle is not this install's directory");
  // Every folder of the bottle 0777: FTP runs as root, which has no permission bypass on /data, and deleting needs
  // write permission on the folder. Wine (umask 077) makes 0700 folders and 0600 files wherever a game writes.
  // Files are opened only where Windows programs keep their saves and settings (the user profile and
  // ProgramData, and Steam's userdata, where the web Files tab puts them too), so a walk doesn't visit the thousands of
  // files of C:\windows; and the title's logs (its session reports in library/logs and its helper's log, which an older
  // title shell wrote 0600) and Playden's note on restored saves (#868). Playden's publication
  // files keep their 0600 (their folders decide what FTP deletes), and launcher sign-ins stay 0600 in 0777 folders.
  const auto drive = paths.bottle.lexically_relative(paths.game) / "drive_c";
  const auto profile = drive / "users/prospero";
  const auto within = [](const fs::path& relative, const fs::path& folder) {
    return std::mismatch(folder.begin(), folder.end(), relative.begin(), relative.end()).first == folder.end();
  };
  SharedTreeOptions options;
  options.private_paths.clear();
  for (const auto& path : operations_.private_profile_paths) options.private_paths.push_back(profile / path);
  options.open_private_folders = true;
  options.visit_file = [&](const fs::path& relative) {
    return within(relative, drive / "users") || within(relative, drive / "ProgramData") ||
           within(relative, drive / "Program Files (x86)/Steam/userdata") || within(relative, "library/logs") ||
           relative == fs::path("library/helper-wine.log") || relative == fs::path(".playden-saves-restored") ||
           relative == fs::path(".playden-saves-partly-restored");
  };
  const auto started = PartTimes::Clock::now();
  const auto opened = OpenTreeToEveryone(paths.game, options);
  // The startup pass looks again only once a session has run since, or after a walk that didn't finish.
  if (opened.ok && !opened.truncated) MarkBottleOpened(paths.game);
  // Only FTP is held back by what can't be opened: logged, never a failure of the game.
  if (operations_.log)
    operations_.log("bottle modes install=" + record.install_id + " open opened=" + std::to_string(opened.changed) +
                    " skipped=" + std::to_string(opened.skipped) + " linked=" + std::to_string(opened.linked) +
                    " walked=" + std::to_string(opened.ok) + " truncated=" + std::to_string(opened.truncated) + " " +
                    PartTimes{}.Summary(started));
  return Complete();
}

bool FilesystemPackageInstaller::PublicationMatches(
    const RuntimeInstall& record, const ResolvedPaths& paths,
    std::uint64_t* revision) const {
  const auto prefix = paths_.host_data_root == fs::path("/data") ? std::string{} : paths_.host_data_root.parent_path().string();
  PwTitlePublicationPlatform platform{};
  platform.host_root = prefix.empty() ? nullptr : prefix.c_str(); platform.owner_uid = ::geteuid();
  platform.strict_modes = OpenModes(record, paths) ? 0 : 1;
  platform.try_lock_shared = [](void*, int descriptor) {
#if defined(__PROSPERO__) || (defined(PLAYDEN_PLATFORM_PS5) && PLAYDEN_PLATFORM_PS5)
    return playden_ps5_file_lock(descriptor, LOCK_SH | LOCK_NB);
#else
    return ::flock(descriptor, LOCK_SH | LOCK_NB);
#endif
  };
  const auto canonical = "/data/homebrew/" + record.title_id + "/game-launch.json";
  PwTitlePublicationDescriptor descriptor{}; char error[256]{};
  if (pw_title_publication_read_descriptor(canonical.c_str(), record.title_id.c_str(), &platform,
      &descriptor, error, sizeof(error)) != PW_OK) return false;
  // The record says where the game is; a copy on another drive doesn't change what was published.
  const auto mount = platform::UsbMountOf(record.install_path);
  platform.known_game_mount = mount.empty() ? nullptr : mount.c_str();
  const auto& launch = descriptor.launch;
  if (launch.install_id != record.install_id || launch.title_id != record.title_id || launch.app_id != record.runtime_number ||
      launch.data_root != record.data_root || launch.default_profile_id != record.default_profile_id ||
      launch.runtime_bundle_id != record.runtime_bundle_id || launch.recipe_id != record.recipe_id ||
      launch.recipe_version != record.recipe_version || launch.settings_revision != record.settings_revision ||
      launch.exit_policy != record.exit_policy) return false;
  // Same canonical file semantics and qualified shared lease as Wine admission.
  // Inspector retains the lease through the independent current-kit binding.
  PwTitlePublicationLease lease{}; pw_title_publication_lease_init(&lease);
  if (pw_title_publication_open(&descriptor, &platform, &lease, error, sizeof(error)) != PW_OK) return false;
  struct LeaseScope {
    PwTitlePublicationLease* lease;
    ~LeaseScope() { pw_title_publication_close(lease); }
  } held{&lease};
  // An open bottle's control folder may have any mode, and FTP may have opened the receipt too: its owner,
  // single link and content decide (the title's own start check ran above, with its shell's modes).
  auto control = platform::ManagedDirectory::Open(
      paths.game / ".playden-control", open_modes_ ? platform::DirectoryPolicy::kOpenTree : platform::DirectoryPolicy::kPrivate);
  if (!control) return false;
  const int fd = open_modes_ ? control->OpenRegularFile("publication-state.v1", true)
                             : control->OpenRegularFile("publication-state.v1", true, 0600);
  if (fd < 0) return false;
  struct stat before{}, after{}, named{};
  bool valid = ::fstat(fd, &before) == 0 && before.st_nlink == 1 && before.st_size > 0 &&
      before.st_size <= PW_TITLE_PUBLICATION_MAX_BYTES;
  std::string bytes(valid ? static_cast<std::size_t>(before.st_size) : 0, '\0');
  std::size_t offset = 0;
  while (valid && offset < bytes.size()) {
    const auto count = ::read(fd, bytes.data() + offset, bytes.size() - offset);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) { valid = false; break; }
    offset += static_cast<std::size_t>(count);
  }
  valid = valid && ::fstat(fd, &after) == 0 && control->InspectChild("publication-state.v1", &named) &&
      before.st_dev == after.st_dev && before.st_ino == after.st_ino && before.st_size == after.st_size &&
      before.st_mode == after.st_mode && before.st_uid == after.st_uid && after.st_nlink == 1 &&
      after.st_dev == named.st_dev && after.st_ino == named.st_ino && after.st_size == named.st_size &&
      after.st_mode == named.st_mode && after.st_uid == named.st_uid && named.st_nlink == 1;
  const bool closed = ::close(fd) == 0;
  PwTitlePublication receipt{};
  if (!valid || !closed || pw_title_publication_parse(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &receipt) != PW_OK ||
      receipt.phase != PW_TITLE_PUBLICATION_COMMITTED ||
      (receipt.kit_id != kit_.kit_id && !KitIdRenamedTo(receipt.kit_id, kit_.kit_id)) ||
      receipt.install_id != record.install_id || receipt.title_id != record.title_id ||
      receipt.runtime_bundle_id != record.runtime_bundle_id || receipt.recipe_id != record.recipe_id ||
      receipt.recipe_version != record.recipe_version || receipt.settings_revision != record.settings_revision)
    return false;
  if (revision) *revision = receipt.settings_revision;
  return true;
}

bool FilesystemPackageInstaller::SyncPath(const fs::path& path, bool directory) const {
  return operations_.sync_path ? operations_.sync_path(path, directory)
                               : NativeSync(path, directory);
}

bool FilesystemPackageInstaller::SyncTree(const fs::path& root, bool sync_files) const {
  if (!IsDirectoryNoSymlink(root)) return false;
  std::vector<fs::path> files;
  std::vector<fs::path> directories{root};
  std::error_code error;
  fs::recursive_directory_iterator iterator(root, fs::directory_options::none, error);
  const fs::recursive_directory_iterator end;
  while (!error && iterator != end) {
    const auto path = iterator->path();
    const auto status = iterator->symlink_status(error);
    if (error || fs::is_symlink(status)) return false;
    if (fs::is_directory(status)) {
      directories.push_back(path);
    } else if (fs::is_regular_file(status)) {
      files.push_back(path);
    } else {
      return false;
    }
    iterator.increment(error);
  }
  if (error) return false;
  if (sync_files)
    for (const auto& file : files)
      if (!SyncPath(file, false)) return false;
  std::sort(directories.begin(), directories.end(), [](const fs::path& left,
                                                        const fs::path& right) {
    return std::distance(left.begin(), left.end()) >
           std::distance(right.begin(), right.end());
  });
  for (const auto& directory : directories)
    if (!SyncPath(directory, true)) return false;
  return true;
}

bool FilesystemPackageInstaller::SyncAncestors(const fs::path& directory) const {
  auto current = directory;
  while (true) {
    const auto relative = current.lexically_relative(paths_.host_data_root);
    if ((relative.empty() && current != paths_.host_data_root) ||
        (!relative.empty() && *relative.begin() == ".."))
      return false;
    if (!IsDirectoryNoSymlink(current) || !SyncPath(current, true)) return false;
    if (current == paths_.host_data_root) return true;
    const auto parent = current.parent_path();
    if (parent == current) return false;
    current = parent;
  }
}

bool FilesystemPackageInstaller::PublicationPathsSafe(
    const ProfilePublication& publication, const PublicationPaths& paths) const {
  const std::array<fs::path, 5> fixed = {paths.profile, paths.catalog,
                                         paths.input_directory, paths.descriptor,
                                         paths.metadata};
  for (const auto& path : fixed) {
    const auto relative = path.lexically_relative(paths_.host_data_root);
    if (relative.empty() || *relative.begin() == ".." ||
        !PathComponentsHaveNoSymlink(paths_.host_data_root, relative, true))
      return false;
  }
  for (const auto& preset : publication.input_presets) {
    const auto path = paths.input_directory / preset.filename;
    const auto relative = path.lexically_relative(paths_.host_data_root);
    if (relative.empty() || *relative.begin() == ".." ||
        !PathComponentsHaveNoSymlink(paths_.host_data_root, relative, true))
      return false;
  }
  return true;
}

PackageStatus FilesystemPackageInstaller::Inspect(const RuntimeInstall& record) {
  return InspectWith(record, true);
}

PackageStatus FilesystemPackageInstaller::InspectOwnership(const RuntimeInstall& record) {
  return InspectWith(record, false);
}

PackageStatus FilesystemPackageInstaller::InspectWith(const RuntimeInstall& record, bool walk_title) {
  PackageStatus status;
  try {
    const auto paths = Resolve(record);
    if (!paths) return status;
    status.title_source_path = paths->title.string();
    bool title_known = false;
    bool bottle_known = false;
    status.title_staged = ExistsNoThrow(paths->title, &title_known);
    status.mutable_bottle_present = ExistsNoThrow(paths->bottle, &bottle_known);
    if (!title_known || !bottle_known) return status;
    status.known = true;
    const auto started = PartTimes::Clock::now();
    PartTimes times;
    auto since = PartTimes::Clock::now();
    status.manifest_matches = status.title_staged &&
                              (walk_title ? TitleMatches(record, *paths) : TitleOwned(record, *paths));
    times.Add("title", since); since = PartTimes::Clock::now();
    status.template_owned = status.mutable_bottle_present && BottleOwned(record, *paths);
    status.mutable_bottle_owned = status.template_owned;
    times.Add("bottle", since); since = PartTimes::Clock::now();
    // Ownership needs no kit artifacts: after a kit change they differ until Update,
    // which TitleCurrent and the full inspection (launch) report.
    status.artifacts_valid = walk_title && status.manifest_matches && ArtifactsMatch(record, *paths);
    times.Add("artifacts", since); since = PartTimes::Clock::now();
    // Whether the settings are published is a launch question; applies prove it from
    // their own committed receipt.
    status.profile_published =
        walk_title && status.manifest_matches && PublicationMatches(record, *paths,
                                                                    &status.profile_settings_revision);
    times.Add("publication", since);
    if (operations_.log)
      operations_.log(std::string(walk_title ? "package inspect " : "package inspect ownership ") +
                      times.Summary(started));
  } catch (const fs::filesystem_error&) {
    return PackageStatus{};
  }
  return status;
}

PackageActionResult FilesystemPackageInstaller::CopyMappings(
    const RuntimeInstall& record, const std::vector<Mapping>& mappings,
    const fs::path& staging, const fs::path& final,
    const std::string& stage_kind, const std::string& final_marker,
    const std::string& stage_text, const std::string& owner_text,
    const std::vector<std::pair<std::string, std::string>>& extra_files) {
  if (mappings.empty()) return Failed("kit-invalid", "kit mapping is empty or ambiguous");
  const auto started = PartTimes::Clock::now();
  PartTimes times;
  std::uint64_t required = 0;
  for (const auto& mapping : mappings)
    if (mapping.file && mapping.file->size <= std::numeric_limits<std::uint64_t>::max() / 4 - required)
      required += mapping.file->size;
  // Progress: the bytes copied. Sources are not hashed again here: kit admission
  // hashed every kit file when Playden started.
  const std::uint64_t work_total = required;
  std::uint64_t work_done = 0;
  const auto report = [&](std::uint64_t amount) {
    work_done += amount;
    if (operations_.progress && work_total > 0) operations_.progress(std::min(work_done, work_total), work_total);
  };
  report(0);
  required = 0;
  auto since = PartTimes::Clock::now();
  for (const auto& mapping : mappings) {
    if (!mapping.file || mapping.file->size > std::numeric_limits<std::uint64_t>::max() - required)
      return Failed("kit-invalid", "kit file sizes overflow");
    required += mapping.file->size;
    const auto& source = mapping.source;
    bool mode_ok = false;
    std::error_code error;
    // A game's own metadata file is private (0600); the title copy takes the kit mode.
    if ((mapping.owned ? false : !PathComponentsHaveNoSymlink(kit_.root, mapping.source_relative, true)) ||
        !IsRegularNoSymlink(source) || fs::file_size(source, error) != mapping.file->size || error ||
        (!mapping.owned && (FileMode(source, &mode_ok) != mapping.file->mode || !mode_ok))) {
      return Failed("kit-source-invalid", "kit source is missing, linked, or has wrong mode");
    }
  }
  times.Add("source_check", since);
  since = PartTimes::Clock::now();
  const auto overhead = std::max(kCopyOverheadFloor, required / 10);
  if (required > std::numeric_limits<std::uint64_t>::max() - overhead)
    return Failed("kit-invalid", "space requirement overflows");
  std::error_code error;
  const auto staging_parent_relative = staging.parent_path().lexically_relative(paths_.host_data_root);
  if (staging_parent_relative.empty() ||
      !PathComponentsHaveNoSymlink(paths_.host_data_root, staging_parent_relative, true))
    return Failed("staging-unavailable", "owned staging root is unavailable");
  // /data/playden and its staging folder are shared parents: 01777 when created here.
  CreateDirectoriesWithMode(staging.parent_path(), 01777, error);
  if (error)
    return Failed("staging-unavailable", "owned staging root is unavailable");
  if (!SyncAncestors(staging.parent_path()))
    return Failed("sync-failed", "created staging ancestors were not durably synced");
  const auto available = operations_.free_bytes ? operations_.free_bytes(staging.parent_path())
                                                : std::optional<std::uint64_t>{};
  if (available ? *available < required + overhead : !operations_.free_space_unverifiable)
    return Failed("space-unavailable", "insufficient verified free space for package copy");

  const auto expected_stage = stage_text.empty() ? StageMarker(record, kit_, stage_kind) : stage_text;
  bool staging_known = false;
  const bool staging_exists = ExistsNoThrow(staging, &staging_known);
  if (!staging_known)
    return Failed("staging-unavailable", "staging state is unavailable");
  if (staging_exists) {
    // A stop between creating the staging folder and writing its owner marker
    // leaves an empty folder of ours: it holds nothing and is reclaimed.
    struct stat existing{};
    std::error_code listing;
    if (::lstat(staging.c_str(), &existing) == 0 && S_ISDIR(existing.st_mode) && existing.st_uid == ::geteuid() &&
        fs::is_empty(staging, listing) && !listing && ::rmdir(staging.c_str()) == 0)
      return CopyMappings(record, mappings, staging, final, stage_kind, final_marker, stage_text, owner_text,
                          extra_files);
  }
  if (staging_exists) {
    if (stage_kind == "template" && !IsPrivateDirectory(staging, true))
      return Failed("staging-collision", "existing bottle staging has wrong owner or permissions");
    // An earlier install of this game (another kit, title or recipe) can leave its
    // incomplete staging behind; it is ours and holds nothing published.
    const bool current = MarkerEquals(staging / kStageOwner, expected_stage);
    if (!current && !StageMarkerNamesInstall(staging / kStageOwner, record, stage_kind))
      return Failed("staging-collision", "staging path is not owned by this install");
    if (!current && operations_.log)
      operations_.log("package stage=" + stage_kind + " reclaims staging left by an earlier install");
    // RuntimeInstallService has already established stopped activity. Only our
    // identity-marked incomplete staging directory is eligible for cleanup.
    if (!RemoveTreeNoFollow(staging.string()))
      return Failed("staging-cleanup", "owned incomplete staging could not be cleaned");
  }
  // A bottle's staging tree is private to the app user (an older title shell wants it so); an open
  // bottle is opened once it is in place (SettleBottleModes, #868). A title's staging tree is open (0777)
  // so FTP can delete it; title files keep their kit modes.
  const bool template_stage = stage_kind == "template";
  PrivateTraversal staging_traversal;
  if (template_stage) staging_traversal = {{staging, staging / "drive_c", staging / "drive_c/users"}, 0700};
  const fs::path profile_relative = "drive_c/users/prospero";
  {
    std::string detail;
    if (template_stage ? !EnsurePrivateDirectories(paths_.host_data_root, staging, staging, &detail, staging_traversal)
                       : !EnsureOpenDirectories(paths_.host_data_root, staging, staging, &detail))
      return Failed("private-directory", detail);
  }
  struct stat created_stage{};
  if (error || ::lstat(staging.c_str(), &created_stage) != 0)
    return Failed("staging-unavailable", "owned staging could not be initialized");
  if (!WriteFile(staging / kStageOwner, expected_stage, MarkerMode(stage_kind))) {
    CleanInitialStage(staging, created_stage);
    return Failed("staging-unavailable", "owned staging could not be initialized");
  }
  if (!SyncPath(staging / kStageOwner, false) || !SyncPath(staging, true))
    return Failed("sync-failed", "owned staging identity was not durably synced");
  if (operations_.canceled && operations_.canceled()) return Canceled();
  times.Add("setup", since);

  std::vector<char> buffer(kCopyBufferBytes);  // heap: console worker stacks are small
  std::set<fs::path> copied_directories;
  std::set<fs::path> checked_directories;  // folders created and checked once per copy
  for (const auto& mapping : mappings) {
    if (operations_.canceled && operations_.canceled()) return Canceled();
    const auto& source = mapping.source;
    const auto destination = staging / mapping.destination_relative;
    since = PartTimes::Clock::now();
    if (!checked_directories.count(destination.parent_path())) {
      if (!PathComponentsHaveNoSymlink(staging, mapping.destination_relative, false))
        return Failed("destination-invalid", "staging destination contains a symbolic link");
      std::string detail;
      if (template_stage ? !EnsurePrivateDirectories(paths_.host_data_root, staging, destination.parent_path(), &detail,
                                                     staging_traversal)
                         : !EnsureOpenDirectories(paths_.host_data_root, staging, destination.parent_path(), &detail))
        return Failed("private-directory", detail);
      checked_directories.insert(destination.parent_path());
    }
    if (error) return Failed("copy-failed", "staging directory could not be created");
    times.Add("dirs", since);
    since = PartTimes::Clock::now();
    const int input = ::open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const unsigned mode = template_stage ? (0600 | (mapping.file->mode & 0100)) : mapping.file->mode;
    const int output = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
    if (input < 0 || output < 0) {
      if (input >= 0) ::close(input);
      if (output >= 0) ::close(output);
      return Failed("copy-failed", "package file could not be opened exclusively");
    }
    struct stat destination_info{};
    if (::fchmod(output, mode) != 0 || ::fstat(output, &destination_info) != 0 ||
        !S_ISREG(destination_info.st_mode) || destination_info.st_uid != ::geteuid() ||
        (destination_info.st_mode & 07777) != mode) {
      ::close(input); ::close(output); return Failed("copy-failed", "package file mode could not be set before copying");
    }
    bool wrote = true, read_ok = true;
    std::uint64_t copied_bytes = 0;
    for (;;) {
      const auto count = ::read(input, buffer.data(), buffer.size());
      if (count < 0 && errno == EINTR) continue;
      if (count < 0) { read_ok = false; break; }
      if (count == 0) break;
      ssize_t offset = 0;
      while (offset < count) {
        const auto written = ::write(output, buffer.data() + offset, static_cast<std::size_t>(count - offset));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { wrote = false; break; }
        offset += written;
      }
      if (!wrote) break;
      copied_bytes += static_cast<std::uint64_t>(count);
      report(static_cast<std::uint64_t>(count));
      if (operations_.canceled && operations_.canceled()) {
        ::close(input); ::close(output);
        return Canceled();
      }
    }
    ::close(input);
    const bool closed = ::close(output) == 0;
    if (!read_ok || !wrote || !closed)
      return Failed("copy-failed", "package file copy or mode publication failed");
    if (copied_bytes != mapping.file->size)
      return Failed("copy-verification", "copied package file size does not match");
    times.Add("copy", since);
    since = PartTimes::Clock::now();
    if (!SyncPath(destination, false))
      return Failed("sync-failed", "copied package file was not durably synced");
    times.Add("file_sync", since);
    for (auto directory = destination.parent_path(); directory != staging.parent_path();
         directory = directory.parent_path()) {
      copied_directories.insert(directory);
      if (directory == staging) break;
    }
  }
  since = PartTimes::Clock::now();
  // The kit lists files only, so the profile's empty folders never arrive (the kit has no file
  // under users/prospero at all), and wineboot (which makes them on a PC) cannot run on the
  // console. Without AppData/LocalLow, SHGetKnownFolderPath fails and Unity has no persistent
  // data path: Caves of Qud stops at startup and other Unity games save beside their program,
  // where Cloud saves cannot see them.
  if (template_stage) {
    const fs::path user = staging / profile_relative;
    for (const char* folder : kProfileFolders) {
      std::string detail;
      if (!EnsurePrivateDirectories(paths_.host_data_root, staging, user / folder, &detail))
        return Failed("private-directory", detail);
      for (auto directory = user / folder; directory != staging; directory = directory.parent_path())
        copied_directories.insert(directory);
    }
    for (const char* folder : kDriveFolders) {
      std::string detail;
      if (!EnsurePrivateDirectories(paths_.host_data_root, staging, staging / "drive_c" / folder, &detail,
                                    staging_traversal))
        return Failed("private-directory", detail);
      for (auto directory = staging / "drive_c" / folder; directory != staging; directory = directory.parent_path())
        copied_directories.insert(directory);
    }
  }
  if (stage_kind == "template" && !operations_.validate_bottle(staging))
    return Failed("template-validation", "staged bottle failed semantic validation");
  // Files Playden writes itself (a title's runtime-root): open like the title's other files.
  for (const auto& [relative, bytes] : extra_files)
    if (!IsSafeRelative(relative) || fs::path(relative).parent_path() != fs::path{} ||
        !WriteFile(staging / relative, bytes, 0666) || !SyncPath(staging / relative, false))
      return Failed("copy-failed", "a title file could not be written");
  if (!WriteFile(staging / final_marker, owner_text.empty() ? OwnerMarker(record, kit_, stage_kind.c_str()) : owner_text,
                 MarkerMode(stage_kind)))
    return Failed("ownership-write", "package ownership marker could not be written");
  if (!SyncPath(staging / final_marker, false))
    return Failed("sync-failed", "package ownership marker was not durably synced");
  std::vector<fs::path> directories(copied_directories.begin(), copied_directories.end());
  std::sort(directories.begin(), directories.end(), [](const fs::path& left,
                                                        const fs::path& right) {
    return std::distance(left.begin(), left.end()) >
           std::distance(right.begin(), right.end());
  });
  for (const auto& directory : directories)
    if (!SyncPath(directory, true))
      return Failed("sync-failed", "staged package directory was not durably synced");
  if (!SyncPath(staging, true) || !SyncAncestors(staging.parent_path()))
    return Failed("sync-failed", "staging parent was not durably synced");
  const auto final_parent_relative = final.parent_path().lexically_relative(paths_.host_data_root);
  if (final_parent_relative.empty() ||
      !PathComponentsHaveNoSymlink(paths_.host_data_root, final_parent_relative, true))
    return Failed("destination-invalid", "final destination contains a symbolic link");
  if (stage_kind == "template") {
    std::string detail;
    const auto game = paths_.host_data_root / "playden/games" / record.install_id;
    const PrivateTraversal parents{{game, game / "library", game / "library/prefixes"}, 0700};
    // The data root may be open already (the title metadata made it first).
    const auto resolved = open_modes_ ? Resolve(record) : std::nullopt;
    if (open_modes_ ? !resolved || !EnsureBottleDirectories(record, *resolved, final.parent_path(), &detail)
                    : !EnsurePrivateDirectories(paths_.host_data_root, game, final.parent_path(), &detail, parents))
      return Failed("private-directory", detail);
  } else {
    CreateDirectoriesWithMode(final.parent_path(), 0777, error);
  }
  if (error)
    return Failed("destination-unwritable", "Playden can't create " + final.parent_path().string() +
                                                " (errno=" + std::to_string(error.value()) +
                                                " message=" + error.message() + ")");
  bool final_known = false;
  const bool final_exists = ExistsNoThrow(final, &final_known);
  if (!final_known || final_exists)
    return Failed("destination-collision", "final package path already exists");
  if (!SyncAncestors(final.parent_path()))
    return Failed("sync-failed", "destination parent was not durably synced before rename");
  // Retry brief filesystem contention without recopying the durable staging tree.
  // Cross-volume moves must still fail: copying into the watched title is not atomic.
  constexpr int kRenameAttempts = 4;
  for (int attempt = 1; attempt <= kRenameAttempts; ++attempt) {
    if (operations_.canceled && operations_.canceled()) return Canceled();
    if (attempt > 1) {
      if (!PathComponentsHaveNoSymlink(paths_.host_data_root, final_parent_relative, true))
        return Failed("destination-invalid", "final destination contains a symbolic link");
      if (ExistsNoThrow(final, &final_known) || !final_known)
        return Failed("destination-collision", "final package path appeared or became unavailable during rename retry");
    }
    error.clear();
    if (operations_.rename_path) operations_.rename_path(staging, final, error);
    else fs::rename(staging, final, error);
    if (!error) break;
    const std::string detail = "errno=" + std::to_string(error.value()) + " category=" + error.category().name() +
                               " message=" + error.message();
    if (operations_.log)
      operations_.log("package rename stage=" + stage_kind + " install=" + record.install_id +
                      " attempt=" + std::to_string(attempt) + " from=" + staging.string() +
                      " to=" + final.string() + " " + detail);
    const bool transient = error == std::errc::device_or_resource_busy || error == std::errc::interrupted ||
                           error == std::errc::resource_unavailable_try_again;
    const bool denied = error == std::errc::permission_denied || error == std::errc::operation_not_permitted;
    if (!transient || attempt == kRenameAttempts)
      return Failed("atomic-rename-failed",
                    std::string(error == std::errc::cross_device_link
                                    ? "package staging and destination must be on the same filesystem"
                                    : denied ? "Playden can't write to " + final.parent_path().string() +
                                                   " (permission denied)"
                                             : "package staging rename into " + final.parent_path().string() +
                                                   " failed") + " (" + detail + ")");
    std::this_thread::sleep_for(std::chrono::milliseconds(100 * attempt));
  }
  if (!SyncTree(final, false) || !SyncAncestors(final.parent_path()) ||
      !SyncAncestors(staging.parent_path()))
    return Failed("sync-failed", "atomic package rename was not durably synced");
  times.Add("final_sync", since);
  if (operations_.log)
    operations_.log("package copy stage=" + stage_kind + " files=" + std::to_string(mappings.size()) +
                    " bytes=" + std::to_string(required) + " " + times.Summary(started));
  return Complete();
}

namespace {
// ShadowMount registers a title by reading its folder, and it cannot read a
// 0700 folder owned by the app user. Owned title directories are 0777: readable
// by ShadowMount and deletable over FTP (root has no permission bypass on /data,
// #868). Only directories owned by this user are changed; links and foreign
// entries refuse. The title shell checks nothing in the folder but game-launch.json.
// Every folder of the title is an owned 0777 directory (0755 from Playden 0.11 and
// earlier is accepted: the next publish opens it).
bool TitleDirectoriesPublished(const fs::path& title) {
  std::vector<fs::path> pending{title};
  while (!pending.empty()) {
    const auto directory = pending.back(); pending.pop_back();
    struct stat info{};
    if (::lstat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() ||
        ((info.st_mode & 07777) != 0777 && (info.st_mode & 07777) != 0755))
      return false;
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
      struct stat child{};
      if (::lstat(it->path().c_str(), &child) != 0 || S_ISLNK(child.st_mode)) return false;
      if (S_ISDIR(child.st_mode)) pending.push_back(it->path());
    }
    if (error) return false;
  }
  return true;
}

bool PublishTitleDirectories(const fs::path& title) {
  struct stat info{};
  if (::lstat(title.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()) return false;
  std::vector<fs::path> pending{title};
  while (!pending.empty()) {
    const auto directory = pending.back(); pending.pop_back();
    if (::lstat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()) return false;
    if ((info.st_mode & 07777) != 0777 && ::chmod(directory.c_str(), 0777) != 0) return false;
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
      struct stat child{};
      if (::lstat(it->path().c_str(), &child) != 0 || S_ISLNK(child.st_mode)) return false;
      if (S_ISDIR(child.st_mode)) pending.push_back(it->path());
    }
    if (error) return false;
  }
  return true;
}
}  // namespace

PackageActionResult FilesystemPackageInstaller::StageTitle(
    const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  // An owned title with the right files is (re)published: a stop between the
  // move into place and publishing can leave its folders private.
  if (IsDirectoryNoSymlink(paths->title) &&
      MarkerEquals(paths->title / kTitleOwner, OwnerMarker(record, kit_, "title")) &&
      TitleFilesMatch(record, *paths)) {
    // Art the player added since, kept; art a stop before publishing left out, put back.
    if (const auto adopted = AdoptCustomTitleArt(record); adopted.state != PackageActionState::kComplete) return adopted;
    if (!RestoreCustomTitleFiles(record, *paths))
      return Failed("title-art", "The game's custom title art could not be put back.");
    const auto started = PartTimes::Clock::now();
    const bool durable = PublishTitleDirectories(paths->title) && SyncTree(paths->title) &&
                         SyncAncestors(paths->title.parent_path());
    if (operations_.log) operations_.log("title republish " + PartTimes{}.Summary(started));
    if (!durable) return Failed("sync-failed", "owned native title durability could not be established");
    RecordInstalledTitleArt(record, *paths);
    return Complete();
  }
  bool title_known = false;
  const bool title_exists = ExistsNoThrow(paths->title, &title_known);
  if (!title_known) return Failed("title-unavailable", "native title state is unavailable");
  if (title_exists)
    return Failed("title-collision", "native title source already exists and is not owned");
  // Until the new title is complete, nothing records what Playden put into it (AdoptCustomTitleArt).
  if (const auto record_path = TitleMetadataPath(record, kInstalledTitleArt); !record_path.empty())
    ::unlink(record_path.c_str());
  // A kit that shares the runtime: the new title names the shared folder (made now if missing) instead of carrying
  // win/. A folder that can't be made or used gives this title its own copy, as before.
  const SharedRuntimeFolder* runtime = share_runtime_ ? SharedRuntime(record) : nullptr;
  if (runtime) {
    const auto ensured = EnsureRuntime(record, *runtime, false);
    if (ensured.state == PackageActionState::kCanceled) return ensured;
    if (ensured.state != PackageActionState::kComplete) {
      if (operations_.log)
        operations_.log("runtime share skipped install=" + record.install_id + " code=" + ensured.code + " " + ensured.message);
      runtime = nullptr;
    }
  }
  std::vector<std::pair<std::string, std::string>> written;
  if (runtime) written.emplace_back(kRuntimePointer, runtime->pointer);
  if (operations_.before_title_published) operations_.before_title_published(record.title_id);
  const auto copied = CopyMappings(record, TitleMappings(record, runtime != nullptr), paths->title_staging, paths->title,
                                  "title", kTitleOwner, {}, {}, written);
  if (copied.state != PackageActionState::kComplete) return copied;
  // A game that moved, or came back after an uninstall, gets the art the player gave its title.
  if (!RestoreCustomTitleFiles(record, *paths))
    return Failed("title-art", "The game's custom title art could not be put back.");
  const auto started = PartTimes::Clock::now();
  const bool published = PublishTitleDirectories(paths->title) && SyncTree(paths->title, false);
  if (operations_.log) operations_.log("title publish " + PartTimes{}.Summary(started));
  if (!published)
    return Failed("title-modes", "owned native title directories could not be made readable to registration");
  RecordInstalledTitleArt(record, *paths);
  return copied;
}

namespace {
// Marker text without the lines a respin of the same kit may change (its file
// inventory, a rebuilt runtime's revision and path, and the kit title the game's
// title is made from: a fixed one, or the one shell for every game), for
// comparing identity. A kit id the kit `kit_id` was renamed from counts as it.
std::string RespinIdentity(const std::string& marker, const std::string& kit_id) {
  std::string kept;
  std::size_t start = 0;
  while (start < marker.size()) {
    auto end = marker.find('\n', start);
    if (end == std::string::npos) end = marker.size();
    const auto line = marker.substr(start, end - start);
    if (line.rfind("kit_id=", 0) == 0 && KitIdRenamedTo(line.substr(7), kit_id))
      kept += "kit_id=" + kit_id + "\n";
    else if (line.rfind("files_sha256=", 0) != 0 && line.rfind("runtime_revision=", 0) != 0 &&
             line.rfind("runtime_path=", 0) != 0 && line.rfind("variant_id=", 0) != 0)
      kept += line + "\n";
    start = end + 1;
  }
  return kept;
}

// Marker text with its files_sha256 line replaced, for comparing two kits that
// differ only in their file inventory.
std::optional<std::string> WithFilesDigest(const std::string& marker, const std::string& digest) {
  const auto at = marker.find("\nfiles_sha256=");
  if (at == std::string::npos) return std::nullopt;
  const auto end = marker.find('\n', at + 1);
  if (end == std::string::npos) return std::nullopt;
  return marker.substr(0, at) + "\nfiles_sha256=" + digest + marker.substr(end);
}

// Marker text with its recipe_id and recipe_version lines replaced by the record's; nothing when
// the marker doesn't carry each exactly once.
std::optional<std::string> WithRecipeLines(const std::string& marker, const RuntimeInstall& record) {
  std::string rebuilt;
  unsigned ids = 0, versions = 0;
  std::size_t start = 0;
  while (start < marker.size()) {
    auto end = marker.find('\n', start);
    if (end == std::string::npos) end = marker.size();
    const auto line = marker.substr(start, end - start);
    if (line.rfind("recipe_id=", 0) == 0) { rebuilt += "recipe_id=" + record.recipe_id; ++ids; }
    else if (line.rfind("recipe_version=", 0) == 0) { rebuilt += "recipe_version=" + record.recipe_version; ++versions; }
    else rebuilt += line;
    if (end < marker.size()) rebuilt += '\n';
    start = end + 1;
  }
  if (ids != 1 || versions != 1) return std::nullopt;
  return rebuilt;
}
}  // namespace

PackageActionResult FilesystemPackageInstaller::RebindRecipe(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  struct Marker { fs::path folder; const char* name; const char* kind; };
  for (const Marker& marker : {Marker{paths->title, kTitleOwner, "title"}, Marker{paths->bottle, kTemplateOwner, "template"}}) {
    const auto path = marker.folder / marker.name;
    // A marker that is missing, malformed or another install's is left for the inspection and start
    // checks to report, whose refusals say more than this one could.
    const auto current = ReadBounded(path, 4096);
    if (!current) continue;
    const auto wanted = WithRecipeLines(*current, record);
    if (!wanted || *wanted == *current) continue;
    // Only this install's marker, and only its recipe lines, are rewritten.
    if (!MarkerIdentifies(path, record, marker.kind)) continue;
    const auto temporary = marker.folder / (std::string(marker.name) + ".rebind");
    ::unlink(temporary.c_str());
    const bool written = WriteFile(temporary, *wanted, MarkerMode(marker.kind)) && SyncPath(temporary, false) &&
                         ::rename(temporary.c_str(), path.c_str()) == 0 && SyncPath(marker.folder, true);
    if (!written) {
      ::unlink(temporary.c_str());
      return Failed("rebind-write", std::string("the ") + marker.kind + " owner marker could not be rewritten");
    }
    if (operations_.log) operations_.log(std::string("owner marker rebound kind=") + marker.kind + " install=" + record.install_id +
                                         " recipe=" + record.recipe_id + ":" + record.recipe_version);
  }
  return Complete();
}

std::optional<std::string> FilesystemPackageInstaller::TitleRuntimeRevision(const RuntimeInstall& record) const {
  const auto paths = Resolve(record);
  if (!paths) return std::nullopt;
  const auto path = paths->title / kTitleOwner;
  const auto marker = ReadBounded(path, 4096);
  if (!marker || !MarkerIdentifies(path, record, "title")) return std::nullopt;
  std::size_t start = 0;
  while (start < marker->size()) {
    auto end = marker->find('\n', start);
    if (end == std::string::npos) end = marker->size();
    const auto line = marker->substr(start, end - start);
    if (line.rfind("runtime_revision=", 0) == 0) return line.substr(std::strlen("runtime_revision="));
    start = end + 1;
  }
  return std::nullopt;
}

bool FilesystemPackageInstaller::TitleCurrent(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  return paths && MarkerEquals(paths->title / kTitleOwner, OwnerMarker(record, kit_, "title")) &&
         MarkerEquals(paths->bottle / kTemplateOwner, OwnerMarker(record, kit_, "template"));
}

bool FilesystemPackageInstaller::SetupFromOtherKit(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return false;
  // Only folders whose markers name this install count; another owner's folder is a collision, not this.
  const auto other_kit = [&](const fs::path& folder, const char* marker, const char* kind) {
    return IsDirectoryNoSymlink(folder) && MarkerIdentifies(folder / marker, record, kind) &&
           !MarkerEquals(folder / marker, OwnerMarker(record, kit_, kind));
  };
  return other_kit(paths->title, kTitleOwner, "title") || other_kit(paths->bottle, kTemplateOwner, "template");
}

PackageActionResult FilesystemPackageInstaller::RefreshTitle(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  if (record.artifacts.size() != kit_.artifacts.size())
    return Failed("refresh-artifacts", "runtime or recipe artifacts differ; a full upgrade is required");
  for (const auto& artifact : kit_.artifacts) {
    bool found = false;
    for (const auto& bound : record.artifacts)
      found |= bound.artifact_id == artifact.artifact_id && bound.identity == artifact.identity &&
               bound.sha256 == artifact.sha256;
    if (!found) return Failed("refresh-artifacts", "runtime or recipe artifacts differ; a full upgrade is required");
  }
  const auto title_marker = ReadBounded(paths->title / kTitleOwner, 4096);
  const auto bottle_marker = ReadBounded(paths->bottle / kTemplateOwner, 4096);
  const auto new_title = OwnerMarker(record, kit_, "title");
  const auto new_bottle = OwnerMarker(record, kit_, "template");
  auto old_digest = [](const std::optional<std::string>& marker) -> std::string {
    if (!marker) return {};
    const auto at = marker->find("\nfiles_sha256=");
    if (at == std::string::npos) return {};
    const auto start = at + std::strlen("\nfiles_sha256=");
    return marker->substr(start, marker->find('\n', start) - start);
  };
  const auto title_digest = old_digest(title_marker);
  // One refusal for the player; the log names the check (#1584).
  const char* refused = !IsDirectoryNoSymlink(paths->title)              ? "title-folder"
                        : !BottleTreeAdmitted(*paths, paths->bottle)     ? "bottle-folders"
                        : !title_marker                                  ? "title-marker"
                        : !bottle_marker                                 ? "bottle-marker"
                        : !IsHexDigest(title_digest)                     ? "title-marker-digest"
                        : old_digest(bottle_marker) != title_digest      ? "marker-digests-differ"
                        : !WithFilesDigest(new_title, title_digest) || !WithFilesDigest(new_bottle, title_digest)
                            ? "kit-marker"
                        : RespinIdentity(new_title, kit_.kit_id) != RespinIdentity(*title_marker, kit_.kit_id)
                            ? "title-marker-identity"
                        : RespinIdentity(new_bottle, kit_.kit_id) != RespinIdentity(*bottle_marker, kit_.kit_id)
                            ? "bottle-marker-identity"
                            : nullptr;
  if (refused) {
    if (operations_.log) operations_.log("title refresh refused install=" + record.install_id + " check=" + refused);
    return Failed("refresh-ownership", "installed title and bottle are not this install's from a compatible kit");
  }
  // The player's art in the title is kept first: the files below then leave it as it is.
  if (const auto adopted = AdoptCustomTitleArt(record); adopted.state != PackageActionState::kComplete) return adopted;
  // Update keeps the title's layout (#1001): a title that shares the runtime gets this kit's shared folder and names
  // it; one whose folder can't be made or used, or a kit that can't share, gets its own win/ back.
  const bool was_shared = TitleSharesRuntime(*paths);
  const SharedRuntimeFolder* runtime = was_shared && share_runtime_ ? SharedRuntime(record) : nullptr;
  if (runtime) {
    const auto ensured = EnsureRuntime(record, *runtime, false);
    if (ensured.state == PackageActionState::kCanceled) return ensured;
    if (ensured.state != PackageActionState::kComplete) {
      if (operations_.log)
        operations_.log("runtime share dropped install=" + record.install_id + " code=" + ensured.code + " " + ensured.message);
      runtime = nullptr;
    }
  }
  const auto win = paths->title / "win";
  // TitleMatches checks sizes and modes only: new metadata of the same size (an attribute3 bit) still needs copying.
  if (title_digest == kit_.files_sha256 && was_shared == (runtime != nullptr) && TitleMatches(record, *paths) &&
      TitleMetadataCurrent(record)) {
    RecordInstalledTitleArt(record, *paths);
    return Complete();
  }
  std::vector<char> buffer(kCopyBufferBytes);  // heap: console worker stacks are small
  const auto mappings = TitleMappings(record, runtime != nullptr);
  // Progress: the title's bytes, checked or copied; a file already current counts as done.
  std::uint64_t work_total = 0;
  for (const auto& mapping : mappings)
    if (mapping.file) work_total += mapping.file->size;
  std::uint64_t work_done = 0;
  const auto report = [&](std::uint64_t amount) {
    work_done += amount;
    if (operations_.progress && work_total > 0) operations_.progress(std::min(work_done, work_total), work_total);
  };
  report(0);
  for (const auto& mapping : mappings) {
    if (operations_.canceled && operations_.canceled()) return Canceled();
    const auto destination = paths->title / mapping.destination_relative;
    bool mode_ok = false;
    std::error_code size_error;
    if (IsRegularNoSymlink(destination) && fs::file_size(destination, size_error) == mapping.file->size &&
        !size_error && FileMode(destination, &mode_ok) == mapping.file->mode && mode_ok) {
      const auto digest = operations_.hash_file(destination);
      if (digest && *digest == mapping.file->sha256) { report(mapping.file->size); continue; }
    }
    if (!PathComponentsHaveNoSymlink(paths->title, mapping.destination_relative, false))
      return Failed("destination-invalid", "title destination contains a symbolic link");
    std::string detail;
    // A kit may add folders to the title (kit G's win/mesa-zink): make them as a full install does.
    if (!IsDirectoryNoSymlink(destination.parent_path())) {
      std::error_code created;
      CreateDirectoriesWithMode(destination.parent_path(), 0777, created);
      if (created || !IsDirectoryNoSymlink(destination.parent_path()))
        return Failed("refresh-layout", "title directory layout changed; a full upgrade is required");
    }
    if (!ReplaceFromSource(mapping.source, destination, mapping.file->mode, mapping.file->sha256, buffer,
                           operations_.hash_file, report))
      return Failed("refresh-copy", "a title file could not be replaced");
  }
  // The files are in place: the pointer now names this kit's folder and the title's own win/ goes, or (back to its
  // own copy) win/ is complete and the pointer goes.
  if (runtime) {
    if (!WriteRuntimePointer(*paths, *runtime))
      return Failed("refresh-copy", "the title's runtime-root file could not be written");
    bool known = false;
    if (ExistsNoThrow(win, &known) && (!IsDirectoryNoSymlink(win) || !RemoveTreeNoFollow(win.string())))
      return Failed("refresh-copy", "the title's own copy of the runtime kit could not be removed");
    if (!known) return Failed("refresh-copy", "native title state is unavailable");
  } else if (was_shared) {
    // The title's own copy is durable, every folder of it, before the pointer it would fall back from goes.
    if (!SyncTree(win, false) || !SyncPath(paths->title, true))
      return Failed("sync-failed", "the title's own copy of the runtime kit was not durably synced");
    if (::unlink((paths->title / kRuntimePointer).c_str()) != 0 && errno != ENOENT)
      return Failed("refresh-copy", "the title's runtime-root file could not be removed");
    if (!SyncPath(paths->title, true)) return Failed("sync-failed", "the title folder was not durably synced");
  }
  // The replaced files are durable, published and verified before the markers
  // change: until then the title is not considered current, and a stop anywhere
  // before this point leaves a refresh that runs again.
  if (!PublishTitleDirectories(paths->title) || !SyncTree(paths->title) || !TitleFilesMatch(record, *paths))
    return Failed("refresh-verify", "the refreshed title does not match the kit");
  for (const auto& [path, text, kind] : {std::tuple{paths->title / kTitleOwner, new_title, "title"},
                                         std::tuple{paths->bottle / kTemplateOwner, new_bottle, "template"}}) {
    const auto temporary = path.parent_path() / (path.filename().string() + ".refresh");
    ::unlink(temporary.c_str());
    if (!WriteFile(temporary, text, MarkerMode(kind)) || !SyncPath(temporary, false) ||
        ::rename(temporary.c_str(), path.c_str()) != 0 || !SyncPath(path.parent_path(), true))
      return Failed("refresh-marker", "an owner marker could not be rewritten");
  }
  if (!PublishTitleDirectories(paths->title) || !SyncTree(paths->title) || !TitleMatches(record, *paths))
    return Failed("refresh-verify", "the refreshed title does not match the kit");
  RecordInstalledTitleArt(record, *paths);
  return Complete();
}

PackageActionResult FilesystemPackageInstaller::CopyTemplate(
    const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  const auto table = ReadBounded(kit_.root / kit_.template_drive_table, 1024);
  if (!table || *table != "c:\t../drive_c\nz:\t/\n")
    return Failed("template-links-invalid", "verified template drive table is not exact");
  bool bottle_known = false;
  const bool bottle_exists = ExistsNoThrow(paths->bottle, &bottle_known);
  if (!bottle_known) return Failed("bottle-unavailable", "mutable bottle state is unavailable");
  if (bottle_exists) {
    if (!BottleOwned(record, *paths)) return Failed("bottle-collision", "mutable bottle exists without matching ownership");
    if (!SyncTree(paths->bottle) || !SyncAncestors(paths->bottle.parent_path()))
      return Failed("sync-failed", "owned mutable bottle durability could not be established");
    return open_modes_ ? SettleBottleModes(record) : Complete();
  }
  auto result = CopyMappings(record, TemplateMappings(), paths->bottle_staging,
                             paths->bottle, "template", kTemplateOwner);
  if (result.state != PackageActionState::kComplete) return result;
  const auto started = PartTimes::Clock::now();
  const bool owned = BottleOwned(record, *paths);
  if (operations_.log) operations_.log("template check " + PartTimes{}.Summary(started));
  if (!owned) return Failed("template-validation", "published bottle failed semantic validation");
  // An open bottle is opened now it is in place, with the folders made before it (its data root for the title
  // metadata); one made private for an older title keeps 0700.
  return open_modes_ ? SettleBottleModes(record) : result;
}

PackageActionResult FilesystemPackageInstaller::ValidateArtifacts(
    const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  const auto started = PartTimes::Clock::now();
  PartTimes times;
  auto since = PartTimes::Clock::now();
  bool valid = TitleMatches(record, *paths);
  times.Add("title", since); since = PartTimes::Clock::now();
  valid = valid && BottleOwned(record, *paths);
  times.Add("bottle", since); since = PartTimes::Clock::now();
  valid = valid && ArtifactsMatch(record, *paths);
  times.Add("artifacts", since);
  if (operations_.log) operations_.log("package validate " + times.Summary(started));
  if (!valid)
    return Failed("artifact-invalid", "immutable artifacts or template provenance do not match");
  return Complete();
}

PackageActionResult FilesystemPackageInstaller::PublishProfile(const RuntimeInstall& record) {
  const auto paths = Resolve(record);
  if (!paths) return Failed("kit-invalid", "record or verified kit view is invalid");
  const auto started = PartTimes::Clock::now();
  PartTimes times;
  auto since = PartTimes::Clock::now();
  if (!TitleMatches(record, *paths) || !BottleOwned(record, *paths) || !ArtifactsMatch(record, *paths))
    return Failed("publication-prerequisite", "immutable title, artifacts, and bottle ownership must validate first");
  times.Add("prerequisites", since); since = PartTimes::Clock::now();
  if (!operations_.provide_publication || !operations_.publish_owned)
    return Failed("publication-unavailable", "complete OWNER publication driver is unavailable");
  const auto publication = operations_.provide_publication(record);
  if (!publication || !PublicationIdentityMatches(record, *publication))
    return Failed("publication-invalid", "owner publication bytes do not match install identity");
  if (!PublicationPathsSafe(*publication, paths->publication))
    return Failed("managed-path-invalid", "managed publication path changed or contains a symbolic link");
  // Always hand off to the full driver, including committed retries: a receipt
  // alone cannot bypass durable OWNER/native reconciliation. No directory or
  // live settings effects may precede the driver's pending receipt protocol.
  times.Add("provide", since); since = PartTimes::Clock::now();
  const auto result = operations_.publish_owned(record, paths->publication, *publication);
  times.Add("publish", since); since = PartTimes::Clock::now();
  if (result.state != PackageActionState::kComplete) {
    if (operations_.log) operations_.log("package publish " + times.Summary(started));
    return result;
  }
  const auto observed = Resolve(record);
  const bool verified = observed && PublicationMatches(record, *observed, nullptr);
  times.Add("verify", since);
  if (operations_.log) operations_.log("package publish " + times.Summary(started));
  if (!verified)
    return Failed("publication-verification", "complete committed settings publication failed independent admission");
  // The publication makes its folders 0700; an open bottle's are opened now (their files keep 0600).
  if (OpenModes(record, *observed)) {
    SharedTreeOptions folders_only;
    folders_only.private_paths.clear();
    folders_only.visit_file = [](const fs::path&) { return false; };
    for (const char* folder : {".playden-control", "library/profiles", "library/input"})
      if (!OpenTreeToEveryone(observed->game / folder, folders_only).ok && operations_.log)
        operations_.log("package publish install=" + record.install_id + " could not open " + folder);
  }
  return Complete();
}

}  // namespace playden::runtime
