#include <algorithm>
#include "runtime/package_installer.h"
#include "runtime/private_directories.h"
#include "runtime/publication_contract.h"
#include "pw_publication_sha256.h"
#include <array>
#include <cstring>
#include <sys/file.h>
#include <fcntl.h>
#ifdef PLAYDEN_TEST_SETTINGS_OWNER_INTEGRATION
#include "runtime/settings_publication_owner.h"
#include "open_modes_walk.h"
#include <memory>
#endif

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/resource.h>
#include <csignal>
#include <unistd.h>
#include <vector>

#ifdef PLAYDEN_TEST_AT_UNAVAILABLE
extern "C" int playden_ps5_file_lock(int fd, int operation) { return ::flock(fd, operation); }
#include <cerrno>
extern "C" int openat(int, const char*, int, ...) { errno = EINVAL; return -1; }
extern "C" int mkdirat(int, const char*, mode_t) { errno = EINVAL; return -1; }
extern "C" int fstatat(int, const char*, struct stat*, int) { errno = EINVAL; return -1; }
extern "C" int unlinkat(int, const char*, int) { errno = EINVAL; return -1; }
#endif

using namespace playden::runtime;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

struct TemporaryDirectory {
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "playden-package-installer-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    const char* made = ::mkdtemp(writable.data());
    CHECK(made != nullptr);
    // macOS temp_directory_path may use the /var symlink alias. The managed
    // contract rejects every supplied symlink component; use the real fixture.
    path = std::filesystem::canonical(made);
  }
  ~TemporaryDirectory() { std::filesystem::remove_all(path); }
  std::filesystem::path path;
};

void Write(const std::filesystem::path& path, const std::string& bytes,
           unsigned mode = 0644) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << bytes;
  stream.close();
  CHECK(::chmod(path.c_str(), mode) == 0);
}

std::string Read(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

std::string RealHashBytes(const std::string& bytes) {
  std::array<uint8_t, 32> digest{}; CHECK(pw_publication_sha256_bytes(bytes.data(), bytes.size(), digest.data()) == 0);
  constexpr char hex[] = "0123456789abcdef"; std::string result(64, '0');
  for (std::size_t i = 0; i < digest.size(); ++i) { result[2 * i] = hex[digest[i] >> 4]; result[2 * i + 1] = hex[digest[i] & 15]; }
  return result;
}
// Both immutable kit fixtures and completion metadata use the pinned real SHA.
std::optional<std::string> TestHash(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary); if (!file) return std::nullopt;
  const std::string bytes{std::istreambuf_iterator<char>(file), {}}; return RealHashBytes(bytes);
}
std::optional<std::string> TestHashBytes(std::string_view bytes) { return RealHashBytes(std::string(bytes)); }

template<std::size_t N> void Copy(char (&out)[N], const std::string& value) {
  CHECK(value.size() < N); std::memcpy(out, value.c_str(), value.size() + 1);
}
// Test-only complete publication fixture, not a production transaction driver.
// Real pending/durable/OWNER interruption coverage lives in the coordinator suite.
PackageActionResult WriteCompleteFixture(const std::filesystem::path& host_data, const std::string& kit_id,
    const RuntimeInstall& record, const PublicationPaths& output, const ProfilePublication& value, bool public_profile = false) {
  const auto game = host_data / std::filesystem::path(record.data_root).lexically_relative("/data");
  const auto control = game / ".playden-control";
  if (std::filesystem::exists(output.descriptor) && !std::filesystem::exists(output.metadata))
    return {PackageActionState::kFailed, "publication-collision", "foreign fixture descriptor"};
  for (const auto& directory : {output.profile.parent_path(), output.input_directory, control}) {
    if (std::filesystem::exists(directory) && !IsPrivateDirectory(directory))
      return {PackageActionState::kFailed, "private-directory", "foreign fixture publication directory"};
    std::filesystem::create_directories(directory); CHECK(chmod(directory.c_str(), 0700) == 0);
  }
  if (!std::filesystem::exists(control / "publication.lock")) Write(control / "publication.lock", "", 0600);
  Write(game / "library/prefixes/game/user.reg", "WINE REGISTRY Version 2\n", 0600);
  // The game root is the recorded download path, mapped into the same host namespace as /data.
  std::filesystem::create_directories(host_data.parent_path() / std::filesystem::path(record.install_path).relative_path());
  Write(output.profile, value.profile_bytes, public_profile ? 0644 : 0600);
  const auto catalog = value.profile_id + ".profile\n"; Write(output.catalog, catalog, 0600);
  for (const auto& preset : value.input_presets) Write(output.input_directory / preset.filename, preset.bytes, 0600);
  Write(output.descriptor, value.descriptor_bytes, 0600);
  PwTitlePublicationMetadata metadata{}; metadata.schema_version = 2;
  Copy(metadata.install_id, record.install_id); Copy(metadata.title_id, record.title_id); Copy(metadata.data_root, record.data_root);
  Copy(metadata.profile_id, value.profile_id); Copy(metadata.runtime_bundle_id, record.runtime_bundle_id);
  Copy(metadata.recipe_id, record.recipe_id); Copy(metadata.recipe_version, record.recipe_version); Copy(metadata.kit_id, kit_id);
  metadata.settings_revision = record.settings_revision;
  Copy(metadata.profile_sha256, RealHashBytes(value.profile_bytes)); Copy(metadata.descriptor_sha256, RealHashBytes(value.descriptor_bytes));
  Copy(metadata.catalog_sha256, RealHashBytes(catalog)); metadata.input_count = value.input_presets.size();
  for (std::size_t i = 0; i < value.input_presets.size(); ++i) {
    Copy(metadata.inputs[i].name, value.input_presets[i].filename); Copy(metadata.inputs[i].sha256, RealHashBytes(value.input_presets[i].bytes));
  }
  Copy(metadata.dxvk_path, record.install_path + "/dxvk.conf"); metadata.registry_count = 2;
  Copy(metadata.registry[0].key, "Software\\Wine\\AppDefaults\\hl2.exe"); Copy(metadata.registry[0].name, "Version");
  Copy(metadata.registry[1].key, "Control Panel\\Desktop"); Copy(metadata.registry[1].name, "LogPixels");
  metadata.registry[0].kind = metadata.registry[1].kind = PW_TITLE_PUBLICATION_REGISTRY_ABSENT;
  auto bytes = SerializePublicationMetadata(metadata); CHECK(bytes); Write(output.metadata, *bytes, 0600);
  PwTitlePublication receipt{}; receipt.schema_version = 1; receipt.phase = PW_TITLE_PUBLICATION_COMMITTED;
  Copy(receipt.transaction_id, "00000000-0000-7000-8000-000000000001"); Copy(receipt.install_id, record.install_id);
  Copy(receipt.title_id, record.title_id); Copy(receipt.kit_id, kit_id); Copy(receipt.runtime_bundle_id, record.runtime_bundle_id);
  Copy(receipt.recipe_id, record.recipe_id); Copy(receipt.recipe_version, record.recipe_version);
  receipt.settings_revision = record.settings_revision; Copy(receipt.plan_sha256, std::string(64, 'c'));
  Copy(receipt.publication_sha256, RealHashBytes(*bytes)); auto state = SerializePublicationReceipt(receipt); CHECK(state);
  Write(control / "publication-state.v1", *state, 0600);
  return {PackageActionState::kComplete, {}, {}};
}

RuntimeInstall Record() {
  RuntimeInstall record;
  record.install_id = "install-hl2";
  record.title_id = "FAKE78001";
  record.runtime_number = 220;
  record.data_root = "/data/playden/games/install-hl2";
  record.default_profile_id = "game";
  record.runtime_bundle_id = "wine-wow64";
  record.recipe_id = "steam-220-hl2-v1";
  record.recipe_version = "1";
  record.settings_revision = std::numeric_limits<std::uint64_t>::max();
  record.exit_policy = "exit-title";
  record.launch_entry_id = "0";
  record.launch_path = "hl2.exe";
  record.install_path = "/mnt/games/220";
  record.volume_id = "internal";
  return record;
}

struct Fixture {
  TemporaryDirectory temporary;
  std::filesystem::path kit = temporary.path / "kit";
  std::filesystem::path host_data = temporary.path / "data";
  VerifiedKitView view;
  PackageInstallPaths paths;
  bool canceled = false;
  int cancel_after_checks = -1;
  int cancel_checks = 0;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> progress;  // (done, total) reports
  std::uint64_t free_bytes = 1ULL << 30;
  int writes = 0;
  int sync_calls = 0;
  int fail_sync_call = -1;
  bool fail_title_post_rename_once = false;
  bool fail_bottle_post_rename_once = false;
  bool publish_public_profile = false;
  bool fail_publication = false;
  bool legacy_descriptor = false;
  std::function<void(const std::filesystem::path&, const std::filesystem::path&, std::error_code&)> rename_path;
  std::function<void(const std::string&)> before_title_published;
  std::vector<std::string> logs;
  std::vector<std::filesystem::path> private_profile_paths;

  Fixture() {
    Write(kit / "titles/variant/eboot.bin", "native", 0755);
    Write(kit / "titles/variant/sce_sys/param.json", "title", 0644);
    Write(kit / "runtime/wine/rev/lib/core.prx", "runtime", 0755);
    Write(kit / "template/bottle/drive_c/windows/system.reg", "registry", 0644);
    Write(kit / "template/bottle/dosdevices/.pw-symlinks",
          "c:\t../drive_c\nz:\t/\n", 0644);
    Write(kit / "recipes/hl2.json", "recipe", 0644);

    view.root = kit;
    view.kit_id = "kit-1";
    view.files_sha256 = std::string(64, 'a');
    view.runtime = {"wine-wow64", "rev", "runtime/wine/rev"};
    view.template_path = "template/bottle";
    view.template_drive_table = "template/bottle/dosdevices/.pw-symlinks";
    view.recipe = {"steam-220-hl2-v1", "1", "recipes/hl2.json",
                   *TestHash(kit / "recipes/hl2.json")};
    view.variants.push_back({"variant", "FAKE78001", "titles/variant"});
    for (const auto& entry : std::vector<std::pair<std::string, unsigned>>{
             {"titles/variant/eboot.bin", 0755},
             {"titles/variant/sce_sys/param.json", 0644},
             {"runtime/wine/rev/lib/core.prx", 0755},
             {"template/bottle/drive_c/windows/system.reg", 0644},
             {"template/bottle/dosdevices/.pw-symlinks", 0644},
             {"recipes/hl2.json", 0644}}) {
      const auto path = kit / entry.first;
      view.files.push_back(
          {entry.first, std::filesystem::file_size(path), *TestHash(path), entry.second});
    }
    view.artifacts = {
        {"runtime", "rev", *TestHash(kit / "runtime/wine/rev/lib/core.prx"),
         ImmutableArtifactLocation::kStagedTitle, "win/wine/lib/core.prx"},
        {"recipe", "steam-220-hl2-v1-1", *TestHash(kit / "recipes/hl2.json"),
         ImmutableArtifactLocation::kKit, "recipes/hl2.json"}};
    paths.console_data_root = "/data";
    paths.host_data_root = host_data;
  }

  ProfilePublication Publication(const RuntimeInstall& record) const {
    ProfilePublication publication;
    publication.install_id = record.install_id;
    publication.title_id = record.title_id;
    publication.data_root = record.data_root;
    publication.profile_id = record.default_profile_id;
    publication.runtime_bundle_id = record.runtime_bundle_id;
    publication.recipe_id = record.recipe_id;
    publication.recipe_version = record.recipe_version;
    publication.settings_revision = record.settings_revision;
    std::string windows_root = "Z:" + record.install_path;
    std::replace(windows_root.begin(), windows_root.end(), '/', '\\');
    publication.profile_bytes = "[application]\nid = game\nname = Half-Life 2\nprefix = game\n"
        "executable = " + windows_root + "\\hl2.exe\n"
        "working_directory = " + windows_root + "\n"
        "runtime = wine-wow64\narchitecture = pe64\ngraphics = dxvk\n";
    publication.profile_references_validated = true;
    publication.descriptor_bytes =
        "{\"schema_version\":2,\"install_id\":\"install-hl2\","
        "\"title_id\":\"FAKE78001\",\"app_id\":220,"
        "\"data_root\":\"/data/playden/games/install-hl2\","
        "\"default_profile_id\":\"game\","
        "\"settings_revision\":18446744073709551615,"
        "\"runtime_bundle_id\":\"wine-wow64\","
        "\"recipe_id\":\"steam-220-hl2-v1\",\"recipe_version\":\"1\","
        "\"exit_policy\":\"exit-title\",\"game_root\":\"" + record.install_path + "\"}";
    return publication;
  }

  FilesystemPackageInstaller Installer(bool inject_sync = true) {
    PackageInstallerOperations operations;
    operations.private_profile_paths = private_profile_paths;
    operations.rename_path = rename_path;
    operations.before_title_published = before_title_published;
    operations.log = [&](const std::string& message) { logs.push_back(message); };
    operations.hash_file = TestHash;
    operations.hash_bytes = TestHashBytes;
    operations.free_bytes = [&](const std::filesystem::path&) {
      return std::optional<std::uint64_t>(free_bytes);
    };
    operations.canceled = [&] {
      ++cancel_checks;
      return canceled ||
             (cancel_after_checks >= 0 && cancel_checks > cancel_after_checks);
    };
    if (inject_sync) {
      operations.sync_path = [&](const std::filesystem::path& path, bool) {
        ++sync_calls;
        if (fail_title_post_rename_once &&
            std::filesystem::exists(host_data / "homebrew/FAKE78001") &&
            path == host_data / "homebrew") {
          fail_title_post_rename_once = false;
          return false;
        }
        if (fail_bottle_post_rename_once &&
            std::filesystem::exists(host_data /
                                    "playden/games/install-hl2/library/prefixes/game") &&
            path == host_data / "playden/games/install-hl2/library/prefixes") {
          fail_bottle_post_rename_once = false;
          return false;
        }
        return fail_sync_call < 0 || sync_calls != fail_sync_call;
      };
    }
    operations.progress = [&](std::uint64_t done, std::uint64_t total) { progress.emplace_back(done, total); };
    operations.validate_bottle = [](const std::filesystem::path& bottle) {
      return std::filesystem::is_regular_file(bottle / "drive_c/windows/system.reg");
    };
    operations.provide_publication = [&](const RuntimeInstall& record) {
      auto publication = Publication(record);
      if (legacy_descriptor) {  // Schema 1: no explicit root, historical per-title root inferred.
        auto& bytes = publication.descriptor_bytes;
        bytes.replace(bytes.find("\"schema_version\":2"), 18, "\"schema_version\":1");
        bytes.erase(bytes.find(",\"game_root\""), std::string::npos); bytes += "}";
      }
      return std::optional<ProfilePublication>(publication);
    };
    operations.publish_owned = [&](const RuntimeInstall& record, const PublicationPaths& output,
                                   const ProfilePublication& publication) {
      ++writes;
      if (fail_publication) return PackageActionResult{PackageActionState::kFailed, "publisher-fault", "injected driver failure"};
      return WriteCompleteFixture(host_data, view.kit_id, record, output, publication, publish_public_profile);
    };
    return FilesystemPackageInstaller(view, paths, std::move(operations));
  }
};

void TransientRenameFailuresKeepTheStagedPackage() {
  for (const auto failure : {std::errc::device_or_resource_busy, std::errc::interrupted,
                            std::errc::resource_unavailable_try_again}) {
    for (const bool bottle : {false, true}) {
      Fixture fixture;
      int attempts = 0;
      std::uintmax_t stage_inode = 0;
      fixture.rename_path = [&](const auto& source, const auto& destination, std::error_code& error) {
        struct stat info{};
        CHECK(::stat(source.c_str(), &info) == 0);
        if (++attempts == 1) stage_inode = info.st_ino;
        CHECK(stage_inode == info.st_ino);
        if (attempts < 3) error = std::make_error_code(failure);
        else std::filesystem::rename(source, destination, error);
      };
      auto installer = fixture.Installer();
      const auto result = bottle ? installer.CopyTemplate(Record()) : installer.StageTitle(Record());
      CHECK(result.state == PackageActionState::kComplete);
      const auto final = fixture.host_data / (bottle ? "playden/games/install-hl2/library/prefixes/game" : "homebrew/FAKE78001");
      CHECK(std::filesystem::is_regular_file(final / (bottle ? "drive_c/windows/system.reg" : "eboot.bin")));
      CHECK(attempts == 3);
      CHECK(std::any_of(fixture.logs.begin(), fixture.logs.end(), [&](const auto& line) {
        return line.find("errno=" + std::to_string(static_cast<int>(failure))) != std::string::npos;
      }));
    }
  }
}

void RenameFailuresReportTheActualCondition() {
  for (const auto failure : {std::errc::cross_device_link, std::errc::no_space_on_device,
                            std::errc::permission_denied, std::errc::file_exists,
                            std::errc::no_such_file_or_directory, std::errc::device_or_resource_busy}) {
    Fixture fixture;
    int attempts = 0;
    fixture.rename_path = [&](const auto&, const auto&, std::error_code& error) {
      ++attempts;
      error = std::make_error_code(failure);
    };
    auto installer = fixture.Installer();
    const auto result = installer.StageTitle(Record());
    CHECK(result.state == PackageActionState::kFailed);
    CHECK(result.code == "atomic-rename-failed");
    CHECK(result.message.find("errno=" + std::to_string(static_cast<int>(failure))) != std::string::npos);
    CHECK(result.message.find(std::make_error_code(failure).message()) != std::string::npos);
    CHECK((result.message.find("same filesystem") != std::string::npos) == (failure == std::errc::cross_device_link));
    CHECK(attempts == (failure == std::errc::device_or_resource_busy ? 4 : 1));
    CHECK(!std::filesystem::exists(fixture.host_data / "homebrew/FAKE78001"));
    CHECK(std::filesystem::is_regular_file(fixture.host_data / "playden/staging/title-install-hl2/eboot.bin"));
  }
}

void RenameRetryRespectsCancellationAndCollisions() {
  for (const bool cancel : {false, true}) {
    Fixture fixture;
    int attempts = 0;
    fixture.rename_path = [&](const auto&, const auto& destination, std::error_code& error) {
      ++attempts;
      if (cancel) fixture.canceled = true;
      else Write(destination / "foreign", "keep me");
      error = std::make_error_code(std::errc::device_or_resource_busy);
    };
    auto installer = fixture.Installer();
    const auto result = installer.StageTitle(Record());
    CHECK(result.state == (cancel ? PackageActionState::kCanceled : PackageActionState::kFailed));
    CHECK(result.code == (cancel ? "canceled" : "destination-collision"));
    CHECK(attempts == 1);
    if (!cancel) CHECK(Read(fixture.host_data / "homebrew/FAKE78001/foreign") == "keep me");
  }
}

// The mounter is told about a new title before its folder appears in /data/homebrew (Kraken Mount turns its overlay off
// then, before a scan can list the title); a title already in place is not asked about again.
void NewTitleIsAnnouncedBeforeItsFolderAppears() {
  Fixture fixture;
  std::vector<std::string> told;
  fixture.before_title_published = [&](const std::string& title) {
    CHECK(!std::filesystem::exists(fixture.host_data / "homebrew" / title));
    told.push_back(title);
  };
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  CHECK(told == std::vector<std::string>{"FAKE78001"});
  CHECK(std::filesystem::is_directory(fixture.host_data / "homebrew/FAKE78001"));
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  CHECK(told.size() == 1);
}

void LegacyDescriptorOnlyBindsHistoricalRoot() {
  for (const auto* root : {"/mnt/games/220", "/data/homebrew/FAKE78001/games/220"}) {
    Fixture fixture; auto record = Record(); record.install_path = root;
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    fixture.legacy_descriptor = true;
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    const bool historical = std::string(root) == "/data/homebrew/FAKE78001/games/220";
    CHECK((installer.PublishProfile(record).state == PackageActionState::kComplete) == historical);
    CHECK(fixture.writes == (historical ? 1 : 0));
  }
}

void TemplateCopyReportsProgress() {
  Fixture fixture; auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  fixture.progress.clear();
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  // From nothing to all of it, never backwards, against one total: hash, copy and verify.
  CHECK(fixture.progress.size() >= 3);
  const auto total = fixture.progress.front().second;
  CHECK(total > 0 && fixture.progress.front().first == 0);
  for (std::size_t index = 1; index < fixture.progress.size(); ++index)
    CHECK(fixture.progress[index].second == total && fixture.progress[index].first >= fixture.progress[index - 1].first);
  CHECK(fixture.progress.back().first == total);
}

void CommittedReceiptIsRequired() {
  Fixture fixture; auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
  std::filesystem::remove(fixture.host_data / "playden/games/install-hl2/.playden-control/publication-state.v1");
  CHECK(!installer.Inspect(record).profile_published);
}

void FailedDriverCreatesNoPublicationDirectories() {
  Fixture fixture; auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  fixture.fail_publication = true;
  CHECK(installer.PublishProfile(record).code == "publisher-fault" && fixture.writes == 1);
  const auto library = fixture.host_data / "playden/games/install-hl2/library";
  CHECK(!std::filesystem::exists(library / "profiles") && !std::filesystem::exists(library / "input"));
  CHECK(!std::filesystem::exists(fixture.host_data / "homebrew/FAKE78001/game-launch.json"));
  CHECK(!std::filesystem::exists(library.parent_path() / ".playden-control"));
}
void CompleteInspectorRefusesMixedSettingsAndBusyPublisher() {
  for (unsigned damage = 0; damage < 9; ++damage) {
    Fixture fixture; auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete && installer.Inspect(record).profile_published);
    const auto game = fixture.host_data / "playden/games/install-hl2";
    const auto control = game / ".playden-control"; const auto state_path = control / "publication-state.v1";
    const auto metadata_path = game / "library/profiles/.playden-publication";
    const auto receipt_bytes = Read(state_path); PwTitlePublication receipt{};
    CHECK(pw_title_publication_parse(reinterpret_cast<const uint8_t*>(receipt_bytes.data()), receipt_bytes.size(), &receipt) == PW_OK);
    if (damage == 0) { receipt.phase = PW_TITLE_PUBLICATION_PENDING; receipt.publication_sha256[0] = 0; }
    if (damage == 1) Write(state_path, "corrupt", 0600);
    if (damage == 2) Write(game / "library/prefixes/game/user.reg", "WINE REGISTRY Version 2\n\n[Control Panel\\\\Desktop] 0\n\"LogPixels\"=dword:00000078\n", 0600);
    if (damage == 3) Write(fixture.host_data.parent_path() / std::filesystem::path(record.install_path).relative_path() / "dxvk.conf", "foreign", 0644);
    if (damage == 4) { const auto metadata = Read(metadata_path); auto legacy = metadata; CHECK(legacy.find("schema=2") == 0); legacy[7] = '1'; Write(metadata_path, legacy, 0600); Copy(receipt.publication_sha256, RealHashBytes(legacy)); }
    if (damage == 5) {
      const auto bytes = Read(metadata_path); PwTitlePublicationMetadata metadata{};
      CHECK(pw_title_publication_metadata_parse(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &metadata) == PW_OK);
      Copy(metadata.kit_id, "foreign-kit"); Copy(receipt.kit_id, "foreign-kit");
      auto changed = SerializePublicationMetadata(metadata); CHECK(changed); Write(metadata_path, *changed, 0600); Copy(receipt.publication_sha256, RealHashBytes(*changed));
    }
    if (damage == 6) CHECK(chmod((control / "publication.lock").c_str(), 0644) == 0);
    if (damage == 7) CHECK(link(state_path.c_str(), (fixture.temporary.path / "foreign-link").c_str()) == 0);
    if (damage == 8) Write(game / "library/profiles/profiles.lst", "game.profile\nforeign.profile\n", 0600);
    if (damage == 0 || damage == 4 || damage == 5) { auto changed = SerializePublicationReceipt(receipt); CHECK(changed); Write(state_path, *changed, 0600); }
    CHECK(!installer.Inspect(record).profile_published);
  }
  Fixture fixture; auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer(); CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
  const auto game = fixture.host_data / "playden/games/install-hl2";
  // Unrelated Wine registry rewrites are accepted by semantic admission.
  Write(game / "library/prefixes/game/user.reg", "WINE REGISTRY Version 2\n\n[Software\\\\Unrelated] 42\n\"Keep\"=\"value\"\n", 0600);
  CHECK(installer.Inspect(record).profile_published);
  const int fd = open((game / ".playden-control/publication.lock").c_str(), O_RDONLY); CHECK(fd >= 0);
  CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0); CHECK(!installer.Inspect(record).profile_published);
  CHECK(flock(fd, LOCK_SH | LOCK_NB) == 0); CHECK(installer.Inspect(record).profile_published);
  CHECK(close(fd) == 0 && installer.Inspect(record).profile_published);
}

#ifdef PLAYDEN_TEST_SETTINGS_OWNER_INTEGRATION
void RealFilesystemInstallerAndOwnerRecoverPendingPublication() {
  Fixture fixture; auto record = Record(); record.install_path = "/data/homebrew/FAKE78001/games/220";
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  const auto owner_root = fixture.temporary.path / "owner"; std::filesystem::create_directory(owner_root); CHECK(chmod(owner_root.c_str(), 0700) == 0);
  playden::Storage storage(owner_root.string());
  auto availability = [](const std::string&) { return NativeTitleAvailability{TitleAvailability::kFree, TitleAvailability::kFree}; };
  RuntimeInstallRepository repository(storage, "installs.json", availability); CHECK(repository.Load().ok());
  ReserveRequest request; request.install_id = record.install_id; request.runtime_number = record.runtime_number;
  request.default_profile_id = record.default_profile_id; request.runtime_bundle_id = record.runtime_bundle_id;
  request.recipe_id = record.recipe_id; request.recipe_version = record.recipe_version; request.settings_revision = record.settings_revision;
  request.launch_entry_id = record.launch_entry_id; request.launch_path = record.launch_path;
  request.install_path = record.install_path; request.volume_id = record.volume_id; request.kit_title_variants = {record.title_id};
  CHECK(repository.Reserve(request).ok() && repository.Update(record).ok()); RepositoryInstallRecordStore records(repository);
  struct Native final : NativeCoordinator {
    bool installed = false; unsigned submissions = 0;
    NativeActivity Activity(const std::string&) override { return NativeActivity::kStopped; }
    NativeStatus Query(const RuntimeInstall&) override { return {true, installed, true, true, false, false}; }
    RegistrationResult Register(const RuntimeInstall&) override { installed = true; ++submissions; return {RegistrationResultState::kAccepted, {}, {}}; }
  } native;
  std::unique_ptr<SettingsPublicationOwner> owner; unsigned publications = 0;
  PackageInstallerOperations operations; operations.hash_file = TestHash; operations.hash_bytes = TestHashBytes;
  operations.free_bytes = [](const std::filesystem::path&) { return std::optional<std::uint64_t>(1ULL << 30); };
  operations.validate_bottle = [](const std::filesystem::path& bottle) { return std::filesystem::is_regular_file(bottle / "drive_c/windows/system.reg"); };
  operations.provide_publication = [&](const RuntimeInstall& r) { return std::optional<ProfilePublication>(fixture.Publication(r)); };
  operations.publish_owned = [&](const RuntimeInstall& r, const PublicationPaths& paths, const ProfilePublication& publication) {
    ++publications;
    CHECK(!std::filesystem::exists(paths.profile.parent_path()) && !std::filesystem::exists(paths.input_directory));
    SettingsLaunchPlan plan; plan.app_id = r.runtime_number; plan.recipe_id = r.recipe_id; plan.recipe_version = r.recipe_version;
    plan.profile_id = r.default_profile_id; plan.profile_bytes = publication.profile_bytes; plan.settings_revision = r.settings_revision;
    plan.launch_entry_id = r.launch_entry_id; plan.launch_entry = {r.launch_entry_id, "Play", r.launch_path, r.launch_arguments};
    auto prepared = owner->Prepare(r, plan, fixture.view.kit_id, "00000000-0000-7000-8000-000000000001", 1760000000, fixture.temporary.path);
    if (!prepared.ok()) std::fprintf(stderr, "Filesystem Prepare: %s\n", prepared.message().c_str()); CHECK(prepared.ok());
    auto dependencies = owner->Dependencies(fixture.temporary.path);
    dependencies.after_step = [](PublicationStep step) { return step != PublicationStep::kPendingDurable; };
    return PublishSettingsOperation(prepared.value(), paths, dependencies);
  };
  FilesystemPackageInstaller installer(fixture.view, fixture.paths, std::move(operations));
  owner = std::make_unique<SettingsPublicationOwner>(records, installer, native);
  RuntimeInstallService service(records, installer, native, [](const RuntimeInstall&) { return CompatibilityResult{true, {}}; }, {},
      [&](const RuntimeInstall& r) { return r.journal->operation == "prepare" ? installer.PublishProfile(r) : owner->Resume(r, fixture.temporary.path); });
  CHECK(service.Prepare(record.install_id).ok()); CHECK(service.Step(record.install_id).ok());
  // Downloaded game data follows completed title staging and precedes settings.
  std::filesystem::create_directories(fixture.host_data / "homebrew/FAKE78001/games/220");
  CHECK(service.Step(record.install_id).ok()); CHECK(service.Step(record.install_id).ok());
  const auto bottle = fixture.host_data / "playden/games/install-hl2/library/prefixes/game";
  Write(bottle / "user.reg", "WINE REGISTRY Version 2\n", 0600); Write(bottle / "drive_c/save.dat", "player-save", 0600);
  CHECK(!service.Step(record.install_id).ok() && publications == 1 && native.submissions == 0);
  auto blocked = records.Find(record.install_id); CHECK(blocked && blocked->journal && blocked->journal->operation == "settings-publication");
  CHECK(!installer.Inspect(*blocked).profile_published);
  // Cold repository/OWNER/service recovery uses the same real filesystem
  // installer and shared admission; it does not call PublishProfile again.
  RuntimeInstallRepository restart(storage, "installs.json", availability); CHECK(restart.Load().ok());
  RepositoryInstallRecordStore restarted_records(restart); SettingsPublicationOwner resumed(restarted_records, installer, native);
  RuntimeInstallService restarted(restarted_records, installer, native, {}, {},
      [&](const RuntimeInstall& r) { return resumed.Resume(r, fixture.temporary.path); });
  CHECK(restarted.Step(record.install_id).ok() && publications == 1 && native.submissions == 1);
  auto ready = restarted_records.Find(record.install_id);
  CHECK(ready && ready->state == PreparationState::kReady && !ready->journal && installer.Inspect(*ready).profile_published);
  CHECK(Read(bottle / "drive_c/save.dat") == "player-save" && Read(bottle / "user.reg") == "WINE REGISTRY Version 2\n");
}
#endif

void CompletePublicationAndFreshInspection() {
  Fixture fixture;
  auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  const auto title = fixture.host_data / "homebrew/FAKE78001";
  CHECK(Read(title / "eboot.bin") == "native");
  CHECK(Read(title / "win/wine/lib/core.prx") == "runtime");
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  const auto bottle = fixture.host_data /
                      "playden/games/install-hl2/library/prefixes/game";
  CHECK(Read(bottle / "dosdevices/.pw-symlinks") == "c:\t../drive_c\nz:\t/\n");
  CHECK(!std::filesystem::is_symlink(bottle / "dosdevices/c:"));
  for (const auto& path : {bottle, bottle / "drive_c", bottle / "drive_c/windows", bottle / "dosdevices",
                           bottle / "drive_c/users", bottle.parent_path(), bottle.parent_path().parent_path(),
                           bottle.parent_path().parent_path().parent_path()}) {
    struct stat info{};
    CHECK(::lstat(path.c_str(), &info) == 0);
    CHECK(info.st_uid == ::geteuid());
    CHECK((info.st_mode & 0777) == 0700);
  }
  struct stat registry{};
  CHECK(::lstat((bottle / "drive_c/windows/system.reg").c_str(), &registry) == 0);
  CHECK(registry.st_uid == ::geteuid());
  CHECK((registry.st_mode & 0777) == 0600);
  // The profile's empty folders exist although the kit has no file under users/ (Unity needs LocalLow).
  for (const char* folder : {"AppData/LocalLow", "AppData/Roaming", "AppData/Local/Temp", "Documents", "Saved Games"}) {
    struct stat profile{};
    CHECK(::lstat((bottle / "drive_c/users/prospero" / folder).c_str(), &profile) == 0 && S_ISDIR(profile.st_mode));
    CHECK((profile.st_mode & 0777) == 0700);
  }
  // So do C:\ProgramData and the public Documents, which wineboot makes on a PC.
  for (const char* folder : {"ProgramData", "users/Public", "users/Public/Documents"}) {
    struct stat made{};
    CHECK(::lstat((bottle / "drive_c" / folder).c_str(), &made) == 0 && S_ISDIR(made.st_mode));
    CHECK(made.st_uid == ::geteuid() && (made.st_mode & 0777) == 0700);
  }
  CHECK(installer.ValidateArtifacts(record).state == PackageActionState::kComplete);
  CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
  const auto status = installer.Inspect(record);
  CHECK(status.known && status.title_staged && status.manifest_matches);
  CHECK(status.template_owned && status.mutable_bottle_present && status.mutable_bottle_owned);
  CHECK(status.artifacts_valid && status.profile_published);
  CHECK(status.profile_settings_revision == std::numeric_limits<std::uint64_t>::max());

  // Inspection is evidence-based rather than cached.
  Write(title / "win/wine/lib/core.prx", "corrupt", 0755);
  CHECK(!installer.Inspect(record).artifacts_valid);
  Write(title / "win/wine/lib/core.prx", "runtime", 0644);
  CHECK(!installer.Inspect(record).manifest_matches);

  // Settings updates check ownership only: the owner markers name this install, so
  // drift in the title's files, folder modes or kit is left to the full inspection.
  CHECK(::chmod(title.c_str(), 0700) == 0);
  auto owned = installer.InspectOwnership(record);
  CHECK(owned.known && owned.title_staged && owned.manifest_matches && !owned.artifacts_valid);
  CHECK(owned.template_owned && !owned.profile_published);  // applies prove it from their receipt
  CHECK(::chmod(title.c_str(), 0755) == 0);
  const auto marker = Read(title / ".playden-title-owner");
  Write(title / ".playden-title-owner", marker + "kit_id=other\n", 0644);
  owned = installer.InspectOwnership(record);
  CHECK(owned.known && owned.manifest_matches && !installer.TitleCurrent(record));
  // This install's title from another kit: a setup stopped before Ready can't finish over it.
  CHECK(installer.SetupFromOtherKit(record));
  auto other = record; other.install_id = "another-install";
  CHECK(!installer.SetupFromOtherKit(other));  // someone else's title is a collision, not this
  Write(title / ".playden-title-owner", marker, 0644);
  CHECK(!installer.InspectOwnership(other).manifest_matches);
  CHECK(!installer.SetupFromOtherKit(record));
  // The bottle alone from another kit counts too.
  const auto template_marker = Read(bottle / ".playden-template-owner");
  Write(bottle / ".playden-template-owner", template_marker + "kit_id=other\n", 0600);
  CHECK(installer.SetupFromOtherKit(record));
  Write(bottle / ".playden-template-owner", template_marker, 0600);
  CHECK(!installer.SetupFromOtherKit(record));
  std::filesystem::remove(title / ".playden-title-owner");
  CHECK(!installer.InspectOwnership(record).manifest_matches);
  CHECK(!installer.SetupFromOtherKit(record));
}

unsigned ModeOf(const std::filesystem::path& path) {
  struct stat info{};
  CHECK(::lstat(path.c_str(), &info) == 0);
  return static_cast<unsigned>(info.st_mode & 07777);
}

// An open bottle (#868): launcher sign-ins the kit ships stay 0600 in folders FTP can delete, through every copy,
// settle and repair; links are never followed and a file with another link is left alone; folders Repair adds and a
// game's Cloud save folders are open. A kit without publication-open-modes refuses the open bottle until it is put
// back to 0700 (HealBottle), and a link on the way is refused.
void OpenBottleKeepsSignInsAndLinks() {
  Fixture fixture;
  fixture.private_profile_paths = {"AppData/Launcher", "token.txt"};
  for (const char* relative : {"AppData/Launcher/auth/token.txt", "token.txt"}) {
    const auto path = std::string("template/bottle/drive_c/users/prospero/") + relative;
    Write(fixture.kit / path, "token", 0644);
    fixture.view.files.push_back({path, 5, *TestHash(fixture.kit / path), 0644});
  }
  Write(fixture.kit / "template/bottle/drive_c/users/prospero/Documents/kit.ini", "kit", 0644);
  fixture.view.files.push_back({"template/bottle/drive_c/users/prospero/Documents/kit.ini", 3,
                                *TestHash(fixture.kit / "template/bottle/drive_c/users/prospero/Documents/kit.ini"), 0644});
  auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer();
  installer.AdmitOpenModes(true);
  const auto game = fixture.host_data / "playden/games/install-hl2";
  const auto bottle = game / "library/prefixes/game";
  const auto profile = bottle / "drive_c/users/prospero";
  // The title metadata makes the data root first, before there is a title: 0700, until the bottle (made after the
  // title) opens it.
  std::filesystem::create_directories(fixture.host_data);
  CHECK(installer.WriteTitleMetadata(record, R"({"titleId":"FAKE78001"})", std::nullopt).state ==
        PackageActionState::kComplete);
  CHECK(ModeOf(game) == 0700 && ModeOf(game / "title-metadata") == 0700);
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  for (const auto& path : {game, game / "title-metadata", game / "library", game / "library/prefixes", bottle,
                           bottle / "drive_c", bottle / "drive_c/users", bottle / "drive_c/windows", bottle / "dosdevices",
                           bottle / "drive_c/ProgramData", bottle / "drive_c/users/Public/Documents"})
    CHECK(ModeOf(path) == 0777);
  for (const char* folder : {"", "AppData", "AppData/LocalLow", "AppData/Local/Temp", "AppData/Roaming", "Documents",
                             "Saved Games", "AppData/Launcher", "AppData/Launcher/auth"})
    CHECK(ModeOf(profile / folder) == 0777);
  // Files outside the profile and ProgramData keep the kit's copy modes: their folders decide what FTP deletes.
  CHECK(ModeOf(bottle / "drive_c/windows/system.reg") == 0600);
  CHECK(ModeOf(profile / "Documents/kit.ini") == 0666 && Read(profile / "Documents/kit.ini") == "kit");
  CHECK(installer.ValidateArtifacts(record).state == PackageActionState::kComplete);
  CHECK(installer.Inspect(record).mutable_bottle_owned);
  CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
  CHECK(installer.AdmissionDiagnostic(record) == "ok");
  for (const auto& path : {game / ".playden-control", game / "library/profiles", game / "library/input"})
    CHECK(ModeOf(path) == 0777);

  // Credentials stay private through repeat copy, settling and repair.
  for (unsigned pass = 0; pass < 3; ++pass) {
    CHECK(ModeOf(profile / "AppData/Launcher") == 0777);
    CHECK(ModeOf(profile / "AppData/Launcher/auth/token.txt") == 0600);
    CHECK(ModeOf(profile / "token.txt") == 0600);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
    CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  }
  // Repair adds the missing folders open.
  std::filesystem::remove_all(profile / "AppData/Local/Temp");
  std::filesystem::remove_all(bottle / "drive_c/ProgramData");
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(profile / "AppData/Local/Temp") == 0777 && ModeOf(bottle / "drive_c/ProgramData") == 0777);
  // A game's Cloud save folders (#714) are open like the rest.
  std::vector<std::string> added, failed;
  installer.AddProfileFolders(record, {"AppData/LocalLow/Eternity/Leaf it Alone/Saves"}, &added, &failed);
  CHECK(added.size() == 1 && failed.empty());
  for (const char* folder : {"AppData/LocalLow/Eternity", "AppData/LocalLow/Eternity/Leaf it Alone",
                             "AppData/LocalLow/Eternity/Leaf it Alone/Saves"})
    CHECK(ModeOf(profile / folder) == 0777);

  // Wine (umask 077) saves 0600 in 0700 folders; settling opens them again. Links are never followed, a file with
  // another link (a private one linked in) is left alone, and the registry stays private.
  Write(profile / "AppData/Roaming/Game/save.dat", "save", 0600);
  CHECK(::chmod((profile / "AppData/Roaming/Game").c_str(), 0700) == 0);
  Write(profile / "AppData/Roaming/Game/tool.exe", "tool", 0700);
  Write(bottle / "drive_c/ProgramData/Game/settings.ini", "settings", 0600);
  Write(fixture.temporary.path / "outside/secret", "secret", 0600);
  CHECK(::chmod((fixture.temporary.path / "outside").c_str(), 0700) == 0);
  std::filesystem::create_directory_symlink(fixture.temporary.path / "outside", profile / "Desktop/outside");
  std::filesystem::create_symlink(fixture.temporary.path / "outside/secret", profile / "Desktop/secret");
  CHECK(::chmod((bottle / "user.reg").c_str(), 0600) == 0);
  CHECK(::link((bottle / "user.reg").c_str(), (profile / "Documents/user.reg").c_str()) == 0);
  fixture.logs.clear();
  CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(profile / "Documents/user.reg") == 0600);
  CHECK(std::any_of(fixture.logs.begin(), fixture.logs.end(),
                    [](const std::string& line) { return line.find(" linked=1 ") != std::string::npos; }));
  CHECK(::unlink((profile / "Documents/user.reg").c_str()) == 0);
  CHECK(ModeOf(profile / "AppData/Roaming/Game") == 0777);
  CHECK(ModeOf(profile / "AppData/Roaming/Game/save.dat") == 0666);
  CHECK(ModeOf(profile / "AppData/Roaming/Game/tool.exe") == 0766);  // execute bits kept
  CHECK(ModeOf(bottle / "drive_c/ProgramData/Game/settings.ini") == 0666);
  CHECK(ModeOf(fixture.temporary.path / "outside") == 0700 && ModeOf(fixture.temporary.path / "outside/secret") == 0600);
  CHECK(ModeOf(bottle / "user.reg") == 0600);

  // A kit without the capability: its title shell wants 0700, and Playden refuses the open bottle until HealBottle
  // has put the way back (as here). The profile is left as the player had it.
  auto strict = fixture.Installer();
  CHECK(!strict.Inspect(record).mutable_bottle_owned);
  CHECK(strict.RepairBottle(record).code == "repair-ownership");
  for (const auto& path : {game, game / "library", game / "library/prefixes", bottle})
    CHECK(::chmod(path.c_str(), 0700) == 0);
  CHECK(strict.Inspect(record).mutable_bottle_owned);
  CHECK(strict.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(bottle / "drive_c") == 0777 && ModeOf(profile / "AppData/Roaming/Game/save.dat") == 0666);
  // Back on a capable kit, Repair opens it again.
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(game) == 0777 && ModeOf(bottle) == 0777);
  // A link on the way to the bottle is refused, never followed.
  for (const auto& ancestor : {game / "library/prefixes", game / "library"}) {
    const auto saved = ancestor.parent_path() / "saved-chain";
    std::filesystem::rename(ancestor, saved);
    std::filesystem::create_directory_symlink(saved, ancestor);
    CHECK(installer.SettleBottleModes(record).state == PackageActionState::kFailed);
    CHECK(!installer.Inspect(record).mutable_bottle_owned);
    std::filesystem::remove(ancestor);
    std::filesystem::rename(saved, ancestor);
  }
  // Links inside the bottle are not entered: the chain stays as it was.
  const auto drive = bottle / "drive_c";
  std::filesystem::rename(drive, bottle / "saved-drive");
  std::filesystem::create_directory_symlink(fixture.temporary.path / "outside", drive);
  CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(fixture.temporary.path / "outside") == 0700);
  std::filesystem::remove(drive);
  std::filesystem::rename(bottle / "saved-drive", drive);
}

// Opens a tree the way the console owner's FTP chmod would: folders 0777, files 0666 (execute bits kept).
void OpenEverything(const std::filesystem::path& root) {
  CHECK(::chmod(root.c_str(), 0777) == 0);
  for (auto it = std::filesystem::recursive_directory_iterator(root); it != std::filesystem::recursive_directory_iterator(); ++it) {
    if (it->is_symlink()) continue;
    const auto mode = ModeOf(it->path());
    CHECK(::chmod(it->path().c_str(), it->is_directory() ? 0777 : (0666 | (mode & 0111))) == 0);
  }
}

// #868: a title made from a kit with publication-open-modes gets a bottle the console owner can delete over FTP:
// every folder 0777. Saves and the profile are 0666 (launcher sign-ins 0600); Playden's publication files keep
// 0600 (their folders decide what FTP deletes). A bottle opened further (FTP chmod) is still one Playden works with.
void OpenModesBottleIsOpenAndUsable() {
  Fixture fixture;
  fixture.private_profile_paths = PrivateProfilePaths();
  std::filesystem::create_directories(fixture.host_data);
  auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto installer = fixture.Installer();
  installer.AdmitOpenModes(true);
  const auto game = fixture.host_data / "playden/games/install-hl2";
  const auto bottle = game / "library/prefixes/game";
  const auto profile = bottle / "drive_c/users/prospero";
  CHECK(installer.WriteTitleMetadata(record, R"({"titleId":"FAKE78001"})", std::nullopt).state ==
        PackageActionState::kComplete);
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
  CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
  const auto rules = playden::test::OpenModesRules{
      {}, [](const std::filesystem::path& relative) {
        // Files outside the profile and ProgramData (Playden's publication files, the registry hives, the kit's
        // copy) keep 0600: their folders decide what FTP deletes. Saves must be readable.
        const auto text = relative.generic_string();
        return text.rfind("library/prefixes/game/drive_c/users/", 0) != 0 &&
               text.rfind("library/prefixes/game/drive_c/ProgramData/", 0) != 0;
      }};
  auto problems = playden::test::OpenModesProblems(game, rules);
  for (const auto& problem : problems) std::fprintf(stderr, "open bottle: %s\n", problem.c_str());
  CHECK(problems.empty());
  CHECK(ModeOf(game.parent_path()) == 0777 || ModeOf(game.parent_path()) == 01777);
  CHECK(installer.Inspect(record).mutable_bottle_owned && installer.Inspect(record).profile_published);
  CHECK(installer.AdmissionDiagnostic(record) == "ok");

  // A game session leaves Wine's 0600 saves in a 0700 folder: settling opens them; a sign-in stays private.
  Write(profile / "AppData/Roaming/Game/save.dat", "save", 0600);
  CHECK(::chmod((profile / "AppData/Roaming/Game").c_str(), 0700) == 0);
  Write(profile / "AppData/Local/Steam/local.vdf", "token", 0600);
  CHECK(::chmod((profile / "AppData/Local/Steam").c_str(), 0700) == 0);
  std::filesystem::create_directories(bottle / "drive_c/windows/temp/new");
  CHECK(::chmod((bottle / "drive_c/windows/temp/new").c_str(), 0700) == 0);
  CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(profile / "AppData/Roaming/Game") == 0777 && ModeOf(profile / "AppData/Roaming/Game/save.dat") == 0666);
  CHECK(ModeOf(profile / "AppData/Local/Steam") == 0777 && ModeOf(profile / "AppData/Local/Steam/local.vdf") == 0600);
  CHECK(ModeOf(bottle / "drive_c/windows/temp/new") == 0777);

  // Everything opened further over FTP: Playden still reads, repairs and republishes it.
  OpenEverything(game);
  CHECK(installer.Inspect(record).mutable_bottle_owned);
  CHECK(installer.Inspect(record).profile_published);
  CHECK(installer.QuickAdmission(record) == "ok");
  CHECK(installer.AdmissionDiagnostic(record) == "ok");
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
  CHECK(installer.WriteTitleMetadata(record, R"({"titleId":"FAKE78001"})", std::nullopt).state ==
        PackageActionState::kComplete);
  CHECK(installer.AdoptCustomTitleArt(record).state == PackageActionState::kComplete);
  CHECK(installer.AdmissionDiagnostic(record) == "ok");
  CHECK(ModeOf(profile / "AppData/Local/Steam/local.vdf") == 0600);  // a sign-in is made private again
}

// The profile walk keeps using the opened directory when its name is swapped.
void SharedTreeWalksByPath() {
  TemporaryDirectory temporary;
  // Wine finds Steam's folder whatever its case: a sign-in there is private too.
  CHECK(IsPrivateProfilePath("AppData/local/STEAM/local.vdf", PrivateProfilePaths()));
  CHECK(IsPrivateProfilePath("appdata/Local/steam", PrivateProfilePaths()));
  CHECK(!IsPrivateProfilePath("AppData/Local/SteamApps/save.dat", PrivateProfilePaths()));
  const auto root = temporary.path / "profile";
  Write(temporary.path / "outside/users/prospero/secret", "secret", 0600);
  std::filesystem::create_directory_symlink(temporary.path / "outside", temporary.path / "drive_c");
  CHECK(!OpenTreeToEveryone(temporary.path / "drive_c/users/prospero").ok);
  CHECK(ModeOf(temporary.path / "outside/users/prospero/secret") == 0600);
  Write(root / "AppData/Roaming/Game/save.dat", "save", 0600);
  Write(root / "Documents/notes.txt", "notes", 0600);
  Write(temporary.path / "private/secret", "secret", 0600);
  CHECK(::link((temporary.path / "private/secret").c_str(), (root / "Documents/secret").c_str()) == 0);
  // Valve's Steam client saves its sign-in (a token) in AppData/Local/Steam: that stays the owner's.
  Write(root / "AppData/Local/Steam/local.vdf", "token", 0644);
  CHECK(::chmod((root / "AppData/Local/Steam").c_str(), 0755) == 0);
  SharedTreeOptions options;

  auto opened = OpenTreeToEveryone(root, options);
  CHECK(opened.ok && !opened.changed_under && opened.linked == 1);
  CHECK(ModeOf(root / "AppData/Roaming/Game") == 0777 && ModeOf(root / "AppData/Roaming/Game/save.dat") == 0666);
  CHECK(ModeOf(root / "AppData/Local") == 0777 && ModeOf(root / "AppData/Local/Steam") == 0700 &&
        ModeOf(root / "AppData/Local/Steam/local.vdf") == 0600);
  CHECK(ModeOf(root / "Documents/notes.txt") == 0666 && ModeOf(temporary.path / "private/secret") == 0600);

  // Documents is moved away (and an outside folder put in its place) while the walk is in it.
  Write(root / "Documents/later.txt", "later", 0600);
  Write(temporary.path / "outside/inside.txt", "outside", 0600);
  for (const auto& folder : {root / "Documents", temporary.path / "outside"}) CHECK(::chmod(folder.c_str(), 0700) == 0);
  bool swapped = false;
  options.before_open = [&](const std::filesystem::path& entry) {
    if (swapped || entry.parent_path() != root / "Documents") return;
    swapped = true;
    std::filesystem::rename(root / "Documents", temporary.path / "moved-documents");
    std::filesystem::rename(temporary.path / "outside", root / "Documents");
  };
  opened = OpenTreeToEveryone(root, options);
  CHECK(swapped && opened.ok && !opened.changed_under);
  CHECK(ModeOf(root / "Documents") == 0700 && ModeOf(root / "Documents/inside.txt") == 0600);

  // Folder by folder (OpenGameFolders): a link component is refused, whatever it points at.
  std::filesystem::create_directories(temporary.path / "game/bin");
  std::filesystem::create_directory_symlink(temporary.path / "game/bin", temporary.path / "game/link");
  const int game = OpenFolderNoFollow(temporary.path / "game");
  CHECK(game >= 0);
  for (const bool by_path : {true, false}) {
    if (!by_path && !DescriptorRelativeOpens()) continue;  // the console's build has no *at calls
    errno = 0;
    CHECK(OpenChildFolderNoFollow(game, temporary.path / "game", "link", by_path) < 0 && errno == ELOOP);
    const int bin = OpenChildFolderNoFollow(game, temporary.path / "game", "bin", by_path);
    CHECK(bin >= 0);
    if (bin >= 0) ::close(bin);
  }
  if (game >= 0) ::close(game);
  errno = 0;
  CHECK(OpenFolderNoFollow(temporary.path / "game/link") < 0 && errno == ELOOP);
}

// Titles keep the shell they were made with after a kit swap: an older shell admits only a 0700 bottle, so a capable
// kit keeps the bottle of a title it did not make at 0700 (0711 goes back), and opens it once Update made the title
// its own.
void OpenBottleWaitsForCurrentTitle() {
  Fixture fixture;
  std::filesystem::create_directories(fixture.host_data);
  auto record = Record();
  for (const auto& artifact : fixture.view.artifacts)
    record.artifacts.push_back({artifact.artifact_id, artifact.identity, artifact.sha256});
  const auto game = fixture.host_data / "playden/games/install-hl2";
  const auto bottle = game / "library/prefixes/game";
  const auto way = {game, game / "library", game / "library/prefixes", bottle, bottle / "drive_c", bottle / "drive_c/users"};
  {
    auto installer = fixture.Installer();
    CHECK(installer.WriteTitleMetadata(record, R"({"titleId":"FAKE78001"})", std::nullopt).state ==
          PackageActionState::kComplete);
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  }
  for (const auto& path : way) CHECK(ModeOf(path) == 0700);
  Write(bottle / "drive_c/users/prospero/Documents/save.dat", "save", 0600);
  // The respun kit has publication-open-modes; the title is the old kit's.
  Write(fixture.kit / "titles/variant/eboot.bin", "open-modes-shell", 0755);
  for (auto& file : fixture.view.files)
    if (file.path == "titles/variant/eboot.bin") {
      file.size = std::string("open-modes-shell").size();
      file.sha256 = *TestHash(fixture.kit / file.path);
    }
  fixture.view.files_sha256 = std::string(64, 'b');
  auto capable = fixture.Installer();
  capable.AdmitOpenModes(true);
  CHECK(!capable.TitleCurrent(record) && !capable.OpensBottle(record));
  CHECK(capable.SettleBottleModes(record).state == PackageActionState::kComplete);
  CHECK(capable.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(capable.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(capable.WriteTitleMetadata(record, R"({"titleId":"FAKE78001"})", std::nullopt).state ==
        PackageActionState::kComplete);
  for (const auto& path : way) CHECK(ModeOf(path) == 0700);
  CHECK(ModeOf(game / "title-metadata") == 0700);
  CHECK(ModeOf(bottle / "drive_c/users/prospero/Documents/save.dat") == 0600);
  // A 0711 way left by a bottle-profile-shared development kit goes back to 0700 for the old shell.
  CHECK(::chmod(game.c_str(), 0711) == 0);
  CHECK(capable.SettleBottleModes(record).state == PackageActionState::kComplete && ModeOf(game) == 0700);
  // Update refreshes the title from this kit; the next settle opens the bottle and the saves.
  const auto refreshed = capable.RefreshTitle(record);
  if (refreshed.state != PackageActionState::kComplete) std::fprintf(stderr, "refresh: %s\n", refreshed.message.c_str());
  CHECK(refreshed.state == PackageActionState::kComplete && capable.TitleCurrent(record) && capable.OpensBottle(record));
  // The session reports and the helper's log an older title shell wrote owner-only (#868): the player reads them over
  // FTP. A profile beside them is a publication file and keeps its 0600.
  std::filesystem::create_directories(game / "library/logs");
  CHECK(::chmod((game / "library/logs").c_str(), 0700) == 0);
  Write(game / "library/logs/session-0.log", "PW_REPORT/1\n", 0600);
  Write(game / "library/logs/next.txt", "1\n", 0600);
  Write(game / "library/helper-wine.log", "helper\n", 0600);
  Write(game / "library/profiles/kept.ini", "[game]\n", 0600);
  // A save the web Files tab put in Steam's userdata, and Playden's note on restored saves, from before #868 reached them.
  Write(bottle / "drive_c/Program Files (x86)/Steam/userdata/0/220/remote/save.dat", "save", 0600);
  Write(game / ".playden-saves-restored", "", 0600);
  CHECK(capable.SettleBottleModes(record).state == PackageActionState::kComplete);
  for (const auto& path : way) CHECK(ModeOf(path) == 0777);
  CHECK(ModeOf(game / "title-metadata") == 0777);
  CHECK(ModeOf(bottle / "drive_c/users/prospero/Documents/save.dat") == 0666);
  CHECK(ModeOf(game / "library/logs") == 0777 && ModeOf(game / "library/logs/session-0.log") == 0666 &&
        ModeOf(game / "library/logs/next.txt") == 0666 && ModeOf(game / "library/helper-wine.log") == 0666);
  CHECK(ModeOf(game / "library/profiles/kept.ini") == 0600);
  CHECK(ModeOf(bottle / "drive_c/Program Files (x86)/Steam/userdata/0/220/remote/save.dat") == 0666 &&
        ModeOf(game / ".playden-saves-restored") == 0666);
}

// Without the capability every folder Playden makes in the bottle is 0700, as before.
void UnsharedBottleStaysPrivate() {
  Fixture fixture;
  auto installer = fixture.Installer();
  const auto record = Record();
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  const auto game = fixture.host_data / "playden/games/install-hl2";
  const auto bottle = game / "library/prefixes/game";
  for (const auto& path : {game, game / "library", game / "library/prefixes", bottle, bottle / "drive_c",
                           bottle / "drive_c/users", bottle / "drive_c/users/prospero",
                           bottle / "drive_c/users/prospero/AppData/Roaming"})
    CHECK(ModeOf(path) == 0700);
  Write(bottle / "drive_c/users/prospero/Documents/save.dat", "save", 0600);
  CHECK(installer.SettleBottleModes(record).state == PackageActionState::kComplete);
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(bottle / "drive_c/users/prospero/Documents/save.dat") == 0600 && ModeOf(game) == 0700);
  // A bottle made before these folders were: Repair adds them, private, and leaves one FTP opened as it is.
  std::filesystem::remove_all(bottle / "drive_c/ProgramData");
  std::filesystem::remove_all(bottle / "drive_c/users/Public");
  std::filesystem::remove_all(bottle / "drive_c/users/prospero/AppData/Local");
  CHECK(::chmod((bottle / "drive_c/users/prospero/Saved Games").c_str(), 0777) == 0);
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  for (const auto& path : {bottle / "drive_c/ProgramData", bottle / "drive_c/users/Public/Documents",
                           bottle / "drive_c/users/prospero/AppData/Local/Temp"})
    CHECK(ModeOf(path) == 0700);
  CHECK(ModeOf(bottle / "drive_c/users/prospero/Saved Games") == 0777);
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  // Under a folder FTP opened (or a kit downgrade left open), the missing one is still made, private.
  std::filesystem::remove_all(bottle / "drive_c/users/prospero/AppData/Local/Temp");
  CHECK(::chmod((bottle / "drive_c/users/prospero/AppData/Local").c_str(), 0777) == 0);
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  CHECK(ModeOf(bottle / "drive_c/users/prospero/AppData/Local/Temp") == 0700);
  CHECK(ModeOf(bottle / "drive_c/users/prospero/AppData/Local") == 0777);
  // A bottle without its profile at all gets it back.
  std::filesystem::remove_all(bottle / "drive_c/users/prospero");
  CHECK(installer.RepairBottle(record).state == PackageActionState::kComplete);
  for (const char* folder : {"", "AppData/LocalLow", "AppData/Local/Temp", "Documents", "Saved Games"})
    CHECK(ModeOf(bottle / "drive_c/users/prospero" / folder) == 0700);
}

// #714: Leaf It Alone watches its Saves folder at start-up and stops when it isn't there. The folders of a game's Cloud
// saves are made in the bottle's Windows user folder, and nowhere else.
void CloudSaveFoldersAreMadeInTheProfile() {
  Fixture fixture;
  auto installer = fixture.Installer();
  const auto record = Record();
  const auto bottle = fixture.host_data / "playden/games/install-hl2/library/prefixes/game";
  const auto profile = bottle / "drive_c/users/prospero";
  const std::string saves = "AppData/LocalLow/Eternity/Leaf it Alone/Saves";
  std::vector<std::string> added, failed;
  // No bottle yet: nothing is made, nothing fails (the next preparation step makes them).
  installer.AddProfileFolders(record, {saves}, &added, &failed);
  CHECK(added.empty() && failed.empty() && !std::filesystem::exists(bottle));
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(!std::filesystem::exists(profile / saves));
  installer.AddProfileFolders(record, {saves}, &added, &failed);
  CHECK((added == std::vector<std::string>{saves}) && failed.empty());
  for (const char* folder : {"AppData/LocalLow/Eternity", "AppData/LocalLow/Eternity/Leaf it Alone",
                             "AppData/LocalLow/Eternity/Leaf it Alone/Saves"})
    CHECK(std::filesystem::is_directory(profile / folder) && ModeOf(profile / folder) == 0700);
  // Made once: a second pass adds nothing and leaves what the game wrote there.
  Write(profile / saves / "slot1.sav", "save", 0600);
  added.clear();
  installer.AddProfileFolders(record, {saves}, &added, &failed);
  CHECK(added.empty() && failed.empty() && Read(profile / saves / "slot1.sav") == "save");
  // A folder the game made in another case is the one used: Wine would see two otherwise.
  CHECK(std::filesystem::create_directories(profile / "Documents/MY GAMES"));
  installer.AddProfileFolders(record, {"Documents/My Games/Game/Saves"}, &added, &failed);
  CHECK((added == std::vector<std::string>{"Documents/My Games/Game/Saves"}) && failed.empty());
  CHECK(std::filesystem::is_directory(profile / "Documents/MY GAMES/Game/Saves"));
  std::vector<std::string> documents;
  for (const auto& entry : std::filesystem::directory_iterator(profile / "Documents"))
    documents.push_back(entry.path().filename().string());
  CHECK((documents == std::vector<std::string>{"MY GAMES"}));
  // Never outside the profile: a path that climbs out or is absolute, a link (to a folder outside, or to the profile's
  // own Documents), and a file in the way all fail, and nothing is made.
  const auto outside = fixture.temporary.path / "outside";
  CHECK(std::filesystem::create_directories(outside));
  std::filesystem::create_directory_symlink(outside, profile / "AppData/Roaming/Link");
  std::filesystem::create_directory_symlink(profile / "Documents", profile / "AppData/Roaming/Docs");
  Write(profile / "Desktop/file", "file", 0600);
  added.clear();
  failed.clear();
  const std::vector<std::string> refused = {"../../../../../escape",  "AppData/../../escape", "/escape",
                                            "AppData/Roaming/Link/Saves", "AppData/Roaming/Docs/Saves",
                                            "Desktop/file/Saves",     "AppData\\Escape",     ""};
  installer.AddProfileFolders(record, refused, &added, &failed);
  CHECK(added.empty() && failed == refused);
  CHECK(std::filesystem::is_empty(outside) && !std::filesystem::exists(profile / "Documents/Saves"));
  CHECK(!std::filesystem::exists(fixture.temporary.path / "escape") && !std::filesystem::exists(bottle / "escape") &&
        !std::filesystem::exists(fixture.host_data / "escape") && !std::filesystem::exists("/escape"));
  CHECK(!std::filesystem::exists(profile / "AppData/Escape"));
  // The other folders of the same call are still made.
  installer.AddProfileFolders(record, {"../escape", "Saved Games/Game"}, &added, &failed);
  CHECK((added == std::vector<std::string>{"Saved Games/Game"}) && std::filesystem::is_directory(profile / "Saved Games/Game"));
}

void CancelAndSpaceFailuresAreBounded() {
  Fixture fixture;
  auto record = Record();
  auto installer = fixture.Installer();
  fixture.free_bytes = 1;
  const auto no_space = installer.StageTitle(record);
  CHECK(no_space.state == PackageActionState::kFailed && no_space.code == "space-unavailable");
  CHECK(!std::filesystem::exists(fixture.host_data / "homebrew/FAKE78001"));
  fixture.free_bytes = 1ULL << 30;
  fixture.cancel_after_checks = 2;
  const auto canceled = installer.StageTitle(record);
  CHECK(canceled.state == PackageActionState::kCanceled);
  CHECK(!std::filesystem::exists(fixture.host_data / "homebrew/FAKE78001"));
  CHECK(std::filesystem::exists(fixture.host_data /
                                "playden/staging/title-install-hl2/.playden-stage-owner"));
  CHECK(!std::filesystem::exists(record.install_path));
  fixture.cancel_after_checks = -1;
  fixture.cancel_checks = 0;
  auto restarted = fixture.Installer();
  CHECK(restarted.StageTitle(record).state == PackageActionState::kComplete);
}

// Where free space cannot be read, only an explicit unverifiable mode copies.
void UnreadableFreeSpaceRequiresExplicitMode() {
  for (const bool unverifiable : {false, true}) {
    Fixture fixture;
    auto record = Record();
    auto operations = PackageInstallerOperations{};
    operations.hash_file = TestHash; operations.hash_bytes = TestHashBytes;
    operations.validate_bottle = [](const std::filesystem::path&) { return true; };
    operations.free_bytes = [](const std::filesystem::path&) { return std::optional<std::uint64_t>{}; };
    operations.free_space_unverifiable = unverifiable;
    FilesystemPackageInstaller installer(fixture.view, fixture.paths, operations);
    const auto staged = installer.StageTitle(record);
    CHECK((staged.state == PackageActionState::kComplete) == unverifiable);
    if (!unverifiable) CHECK(staged.code == "space-unavailable");
  }
}

void SyncFailureNeverPublishesWatchedTitle() {
  Fixture fixture;
  fixture.fail_sync_call = 5;
  auto installer = fixture.Installer();
  const auto failed = installer.StageTitle(Record());
  CHECK(failed.state == PackageActionState::kFailed && failed.code == "sync-failed");
  CHECK(!std::filesystem::exists(fixture.host_data / "homebrew/FAKE78001"));
  CHECK(std::filesystem::exists(fixture.host_data /
                                "playden/staging/title-install-hl2/.playden-stage-owner"));
  fixture.fail_sync_call = -1;
  fixture.sync_calls = 0;
  auto restarted = fixture.Installer();
  CHECK(restarted.StageTitle(Record()).state == PackageActionState::kComplete);
}

void NativeFsyncFallbackPublishesAtomically() {
  Fixture fixture;
  auto installer = fixture.Installer(false);
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(Record()).state == PackageActionState::kComplete);
}

// A stop between moving the title into place and publishing its folders leaves
// them private. Inspection reports the title unmatched and staging republishes it
// instead of refusing it as a collision.
// One shell for every game: any managed title but the template's uses it, and a game title
// only ever gets the parameters Playden wrote for it, naming its own ID.
void AnyTitleVariantServesEveryTitle() {
  Fixture fixture;
  const std::string template_param = "{\"titleId\": \"FAKE78000\", \"titleName\": \"Prospero Win\"}\n";
  Write(fixture.kit / "titles/variant/sce_sys/param.json", template_param, 0644);
  for (auto& file : fixture.view.files)
    if (file.path == "titles/variant/sce_sys/param.json") {
      file.size = template_param.size();
      file.sha256 = *TestHash(fixture.kit / file.path);
    }
  fixture.view.variants = {{"any", "FAKE78000", "titles/variant", true}};

  const auto& view = fixture.view;
  CHECK(KitVariantFor(view, "FAKE78001") == &view.variants[0]);
  CHECK(KitVariantFor(view, "FAKE78999") == &view.variants[0]);
  CHECK(KitVariantFor(view, "FAKE78000") == nullptr);  // the template is never a game title
  CHECK(KitVariantFor(view, "PPSA99995") == nullptr && KitVariantFor(view, "FAKE7801") == nullptr);
  auto candidates = KitTitleCandidates(view);
  CHECK(candidates.size() == 999 && candidates.front() == "FAKE78001" && candidates.back() == "FAKE78999");
  CHECK(std::find(candidates.begin(), candidates.end(), "FAKE78000") == candidates.end());

  // A fixed variant keeps its title and is offered first; the any-title shell serves the rest.
  auto mixed = view;
  mixed.variants.push_back({"fixed", "FAKE78005", "titles/variant"});
  CHECK(KitVariantFor(mixed, "FAKE78005") == &mixed.variants[1]);
  CHECK(KitVariantFor(mixed, "FAKE78006") == &mixed.variants[0]);
  candidates = KitTitleCandidates(mixed);
  CHECK(candidates.size() == 999 && candidates[0] == "FAKE78005" && candidates[1] == "FAKE78001");
  // Fixed variants only: exactly their titles, as before.
  auto fixed = view;
  fixed.variants = {{"fixed", "FAKE78005", "titles/variant"}};
  CHECK(KitTitleCandidates(fixed) == std::vector<std::string>{"FAKE78005"});
  CHECK(KitVariantFor(fixed, "FAKE78006") == nullptr);

  auto record = Record();
  record.title_id = "FAKE78012";
  std::filesystem::create_directories(fixture.host_data);
  auto installer = fixture.Installer();
  // Without the game's own parameters the template's would name the wrong title.
  CHECK(installer.StageTitle(record).state != PackageActionState::kComplete);
  CHECK(!std::filesystem::exists(fixture.host_data / "homebrew/FAKE78012"));
  CHECK(installer.WriteTitleMetadata(record, template_param, std::nullopt).state != PackageActionState::kComplete);
  CHECK(installer.WriteTitleMetadata(record, "not json", std::nullopt).state != PackageActionState::kComplete);
  const std::string own = "{\"titleId\": \"FAKE78012\", \"titleName\": \"Half-Life 2\"}\n";
  CHECK(installer.WriteTitleMetadata(record, own, std::nullopt).state == PackageActionState::kComplete);
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(Read(fixture.host_data / "homebrew/FAKE78012/sce_sys/param.json") == own);
  CHECK(Read(fixture.host_data / "homebrew/FAKE78012/eboot.bin") == "native");
  CHECK(installer.TitleMetadataCurrent(record) && installer.Inspect(record).manifest_matches);

  // The marker records where the icon came from; metadata written before sources were recorded ("1\n") has none.
  const auto marker = fixture.host_data / "playden/games" / record.install_id / "title-metadata/.generated";
  CHECK(Read(marker) == "2\n\n" && installer.TitleIconSource(record) == std::string());
  CHECK(installer.WriteTitleMetadata(record, own, std::string("icon"), "file:goggame-1.ico").state == PackageActionState::kComplete);
  CHECK(Read(marker) == "2\nfile:goggame-1.ico\n" && installer.TitleIconSource(record) == std::string("file:goggame-1.ico"));
  CHECK(installer.WriteTitleMetadata(record, own, std::nullopt, "two\nlines").state != PackageActionState::kComplete);
  CHECK(installer.TitleIconSource(record) == std::string("file:goggame-1.ico"));
  CHECK(::chmod(marker.c_str(), 0600) == 0);
  for (const auto& [text, source] : std::vector<std::pair<std::string, std::optional<std::string>>>{
           {"1\n", std::string()}, {"2\nfile:a.ico\n", std::string("file:a.ico")}, {"2\n", std::nullopt},
           {"2\na\nb\n", std::nullopt}, {"2\nno end", std::nullopt}, {"3\nx\n", std::nullopt}, {"", std::nullopt}}) {
    Write(marker, text, 0600);
    CHECK(installer.TitleIconSource(record) == source);
  }
  std::filesystem::remove(marker);
  CHECK(!installer.TitleIconSource(record) && !installer.TitleMetadataCurrent(record));
}

// A game prepared on a fixed kit title moves to the any-title shell when its kit is respun:
// same title, same bottle, the new shell's files.
void FixedTitleRefreshesToAnyTitleShell() {
  Fixture fixture;
  std::filesystem::create_directories(fixture.host_data);
  auto record = Record();
  for (const auto& artifact : fixture.view.artifacts)
    record.artifacts.push_back({artifact.artifact_id, artifact.identity, artifact.sha256});
  const std::string own = "{\"titleId\": \"FAKE78001\", \"titleName\": \"Half-Life 2\"}\n";
  {
    auto installer = fixture.Installer();
    CHECK(installer.WriteTitleMetadata(record, own, std::nullopt).state == PackageActionState::kComplete);
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    CHECK(installer.TitleCurrent(record) && !installer.SetupFromOtherKit(record));
  }
  Write(fixture.kit / "titles/variant/eboot.bin", "any-title-shell", 0755);
  for (auto& file : fixture.view.files)
    if (file.path == "titles/variant/eboot.bin") {
      file.size = std::string("any-title-shell").size();
      file.sha256 = *TestHash(fixture.kit / file.path);
    }
  // The new shell also brings a folder the title did not have.
  const std::string zink = "titles/variant/win/mesa-zink/i386-windows/opengl32.dll";
  Write(fixture.kit / zink, "MZ zink", 0644);
  fixture.view.files.push_back({zink, std::string("MZ zink").size(), *TestHash(fixture.kit / zink), 0644});
  fixture.view.files_sha256 = std::string(64, 'b');
  fixture.view.variants = {{"any-title", "FAKE78000", "titles/variant", true}};
  auto respun = fixture.Installer();
  CHECK(!respun.TitleCurrent(record) && respun.SetupFromOtherKit(record));
  // The new kit does not make the title someone else's: settings still apply to it,
  // while the full inspection (launch) waits for Update (#5).
  const auto owned = respun.InspectOwnership(record);
  CHECK(owned.known && owned.manifest_matches && owned.template_owned && owned.mutable_bottle_owned);
  CHECK(!respun.Inspect(record).manifest_matches);
  fixture.progress.clear();
  const auto refreshed = respun.RefreshTitle(record);
  // Update shows how far the refresh is: it reports up to the title's whole size.
  CHECK(fixture.progress.size() >= 2 && fixture.progress.front().first == 0 &&
        fixture.progress.back().first == fixture.progress.back().second && fixture.progress.back().second > 0);
  if (refreshed.state != PackageActionState::kComplete) std::fprintf(stderr, "refresh: %s %s\n", refreshed.code.c_str(), refreshed.message.c_str());
  CHECK(refreshed.state == PackageActionState::kComplete);
  CHECK(respun.TitleCurrent(record) && !respun.SetupFromOtherKit(record));
  CHECK(Read(fixture.host_data / "homebrew/FAKE78001/eboot.bin") == "any-title-shell");
  CHECK(Read(fixture.host_data / "homebrew/FAKE78001/sce_sys/param.json") == own);
  CHECK(Read(fixture.host_data / "homebrew/FAKE78001/win/mesa-zink/i386-windows/opengl32.dll") == "MZ zink");
  struct stat folder{};
  CHECK(::stat((fixture.host_data / "homebrew/FAKE78001/win/mesa-zink").c_str(), &folder) == 0 &&
        (folder.st_mode & 07777) == 0777);
}

// A kit renamed since a game was prepared (hl2-fw1360-dev1 became playden-kit with kit 0.13): Update refreshes
// the title and bottle as the same kit's, and the publication made under the earlier id still starts the game.
// A kit with any other id stays another kit.
void RenamedKitRefreshesItsTitles() {
  for (const bool renamed : {true, false}) {
    Fixture fixture;
    fixture.view.kit_id = renamed ? "hl2-fw1360-dev1" : "other-kit";
    auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    {
      auto installer = fixture.Installer();
      CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
      CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
      CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete && installer.Inspect(record).profile_published);
    }
    fixture.view.kit_id = "playden-kit";
    fixture.view.files_sha256 = std::string(64, 'b');
    auto installer = fixture.Installer();
    CHECK(!installer.TitleCurrent(record) && installer.SetupFromOtherKit(record));
    const auto refreshed = installer.RefreshTitle(record);
    if (!renamed) {
      CHECK(refreshed.state == PackageActionState::kFailed && refreshed.code == "refresh-ownership");
      // The log names the check that failed; a title folder deleted outside Playden is one of them (#1584).
      const auto logged = [&](const std::string& check) {
        return std::count(fixture.logs.begin(), fixture.logs.end(),
                          "title refresh refused install=" + record.install_id + " check=" + check) == 1;
      };
      CHECK(logged("title-marker-identity") && !logged("title-folder"));
      std::filesystem::remove_all(fixture.host_data / "homebrew/FAKE78001");
      CHECK(installer.RefreshTitle(record).code == "refresh-ownership" && logged("title-folder"));
      continue;
    }
    if (refreshed.state != PackageActionState::kComplete) std::fprintf(stderr, "refresh: %s %s\n", refreshed.code.c_str(), refreshed.message.c_str());
    CHECK(refreshed.state == PackageActionState::kComplete);
    CHECK(installer.TitleCurrent(record) && !installer.SetupFromOtherKit(record));
    const auto title_marker = Read(fixture.host_data / "homebrew/FAKE78001/.playden-title-owner");
    CHECK(title_marker.find("\nkit_id=playden-kit\n") != std::string::npos);
    CHECK(Read(fixture.host_data / "playden/games/install-hl2/library/prefixes/game/.playden-template-owner")
              .find("\nkit_id=playden-kit\n") != std::string::npos);
    CHECK(installer.Inspect(record).profile_published);
  }
}

void PrivateTitleFoldersAreRepublished() {
  Fixture fixture;
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  const auto title = fixture.host_data / "homebrew/FAKE78001";
  CHECK(::chmod(title.c_str(), 0700) == 0);
  CHECK(!installer.Inspect(Record()).manifest_matches);
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  struct stat info{};
  CHECK(::stat(title.c_str(), &info) == 0 && (info.st_mode & 07777) == 0777);
  CHECK(installer.Inspect(Record()).manifest_matches);
  // A title Playden 0.11 published (0755) still matches; the next stage opens it.
  CHECK(::chmod(title.c_str(), 0755) == 0);
  CHECK(installer.Inspect(Record()).manifest_matches);
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  CHECK(::stat(title.c_str(), &info) == 0 && (info.st_mode & 07777) == 0777);
  // Its files opened to FTP (a recursive chmod) keep it current; a file missing a bit of its kit mode doesn't.
  for (const auto& entry : std::filesystem::recursive_directory_iterator(title))
    if (entry.is_regular_file() && entry.path().filename() != "game-launch.json")
      CHECK(::chmod(entry.path().c_str(), 0777) == 0);
  CHECK(installer.Inspect(Record()).manifest_matches);
  CHECK(::chmod((title / "eboot.bin").c_str(), 0666) == 0);
  CHECK(!installer.Inspect(Record()).manifest_matches);
}

// Folders the installer creates get an explicit mode whatever the umask: the
// shared staging parents are 01777, the title 0777 (FTP can delete it, #868).
void CreatedFoldersIgnoreUmask() {
  for (const mode_t mask : {mode_t{0}, mode_t{077}}) {
    const auto previous = ::umask(mask);
    Fixture fixture;
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
    ::umask(previous);
    struct stat info{};
    for (const auto* shared : {"playden", "playden/staging"})
      CHECK(::stat((fixture.host_data / shared).c_str(), &info) == 0 && (info.st_mode & 07777) == 01777);
    CHECK(::stat((fixture.host_data / "homebrew/FAKE78001").c_str(), &info) == 0 && (info.st_mode & 07777) == 0777);
    for (const auto* marker : {".playden-title-owner", ".playden-stage-owner"})
      CHECK(::stat((fixture.host_data / "homebrew/FAKE78001" / marker).c_str(), &info) == 0 &&
            (info.st_mode & 07777) == 0666);
  }
}

// A rename refused by the title's parent names the folder and the errno.
void RenameFailureReportsErrno() {
  if (::geteuid() == 0) return;  // root ignores folder modes
  Fixture fixture;
  const auto homebrew = fixture.host_data / "homebrew";
  std::filesystem::create_directories(homebrew);
  CHECK(::chmod(homebrew.c_str(), 0555) == 0);
  auto installer = fixture.Installer();
  const auto result = installer.StageTitle(Record());
  CHECK(::chmod(homebrew.c_str(), 0755) == 0);
  CHECK(result.state == PackageActionState::kFailed);
  CHECK(result.code == "atomic-rename-failed");
  CHECK(result.message.find("Playden can't write to " + homebrew.string() + " (permission denied)") != std::string::npos);
  CHECK(result.message.find("errno=" + std::to_string(EACCES)) != std::string::npos);
  CHECK(result.message.find(std::make_error_code(std::errc::permission_denied).message()) != std::string::npos);
  CHECK(!std::filesystem::exists(homebrew / "FAKE78001"));
}

// A title parent that cannot be created is reported as unwritable, not as a collision.
void UnwritableParentIsNotACollision() {
  if (::geteuid() == 0) return;  // root ignores folder modes
  Fixture fixture;
  std::filesystem::create_directories(fixture.host_data / "playden/staging");
  CHECK(::chmod(fixture.host_data.c_str(), 0555) == 0);
  auto installer = fixture.Installer();
  const auto result = installer.StageTitle(Record());
  CHECK(::chmod(fixture.host_data.c_str(), 0755) == 0);
  CHECK(result.state == PackageActionState::kFailed);
  CHECK(result.code == "destination-unwritable");
  CHECK(result.message.find((fixture.host_data / "homebrew").string()) != std::string::npos);
  CHECK(result.message.find("errno=" + std::to_string(EACCES)) != std::string::npos);
}

// A staging folder left empty by a stop before its owner marker is reclaimed; one
// with content and no marker is still refused.
void EmptyUnmarkedStagingIsReclaimed() {
  Fixture fixture;
  auto installer = fixture.Installer();
  const auto staging = fixture.host_data / ("playden/staging/title-" + Record().install_id);
  std::filesystem::create_directories(staging);
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);

  Fixture stray;
  auto refusing = stray.Installer();
  const auto stray_staging = stray.host_data / ("playden/staging/title-" + Record().install_id);
  Write(stray_staging / "unknown", "not ours", 0600);
  CHECK(refusing.StageTitle(Record()).code == "staging-collision");
  CHECK(std::filesystem::exists(stray_staging / "unknown"));
}

// Staging left by an earlier install of the same game (another kit and title) is
// reclaimed; staging marked for another install is still refused.
void EarlierInstallStagingIsReclaimed() {
  Fixture fixture;
  auto installer = fixture.Installer();
  const auto staging = fixture.host_data / ("playden/staging/title-" + Record().install_id);
  Write(staging / ".playden-stage-owner",
        "schema=1\nkind=title\ninstall_id=" + Record().install_id + "\ntitle_id=FAKE78002\nkit_id=old-kit\n", 0600);
  Write(staging / "eboot.bin", "old shell", 0600);
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);
  CHECK(!std::filesystem::exists(staging));
  CHECK(Read(fixture.host_data / "homebrew/FAKE78001/eboot.bin") != "old shell");

  Fixture other;
  auto refusing = other.Installer();
  const auto other_staging = other.host_data / ("playden/staging/title-" + Record().install_id);
  Write(other_staging / ".playden-stage-owner",
        "schema=1\nkind=title\ninstall_id=install-other\ntitle_id=FAKE78001\n", 0600);
  Write(other_staging / "eboot.bin", "keep", 0600);
  CHECK(refusing.StageTitle(Record()).code == "staging-collision");
  CHECK(Read(other_staging / "eboot.bin") == "keep");

  // A marker that names two installs (a repeated install_id line) names neither.
  Fixture twice;
  auto strict = twice.Installer();
  const auto twice_staging = twice.host_data / ("playden/staging/title-" + Record().install_id);
  Write(twice_staging / ".playden-stage-owner",
        "schema=1\nkind=title\ninstall_id=install-other\ninstall_id=" + Record().install_id + "\n", 0600);
  Write(twice_staging / "eboot.bin", "keep", 0600);
  CHECK(strict.StageTitle(Record()).code == "staging-collision");
  CHECK(Read(twice_staging / "eboot.bin") == "keep");

  Fixture bottle;
  auto copier = bottle.Installer();
  const auto bottle_staging = bottle.host_data / ("playden/staging/bottle-" + Record().install_id);
  Write(bottle_staging / ".playden-stage-owner",
        "schema=1\nkind=template\ninstall_id=" + Record().install_id + "\nkit_id=old-kit\n", 0600);
  CHECK(::chmod(bottle_staging.c_str(), 0700) == 0);
  CHECK(copier.StageTitle(Record()).state == PackageActionState::kComplete);
  CHECK(copier.CopyTemplate(Record()).state == PackageActionState::kComplete);
  CHECK(!std::filesystem::exists(bottle_staging));
}

void LateSyncFailureIsReestablishedOnRetry() {
  Fixture fixture;
  fixture.fail_title_post_rename_once = true;
  auto installer = fixture.Installer();
  CHECK(installer.StageTitle(Record()).code == "sync-failed");
  CHECK(std::filesystem::is_directory(fixture.host_data / "homebrew/FAKE78001"));
  CHECK(installer.StageTitle(Record()).state == PackageActionState::kComplete);

  fixture.fail_bottle_post_rename_once = true;
  CHECK(installer.CopyTemplate(Record()).code == "sync-failed");
  CHECK(std::filesystem::is_directory(
      fixture.host_data / "playden/games/install-hl2/library/prefixes/game"));
  CHECK(installer.CopyTemplate(Record()).state == PackageActionState::kComplete);
}

void CollisionsTraversalSymlinksAndModesFailClosed() {
  {
    Fixture fixture;
    auto installer = fixture.Installer();
    Write(fixture.host_data / "homebrew/FAKE78001/foreign.txt", "keep");
    CHECK(installer.StageTitle(Record()).code == "title-collision");
    CHECK(Read(fixture.host_data / "homebrew/FAKE78001/foreign.txt") == "keep");
  }
  {
    Fixture fixture;
    fixture.view.files[0].path = "titles/variant/../escape";
    auto installer = fixture.Installer();
    CHECK(!installer.Inspect(Record()).known);
    CHECK(installer.StageTitle(Record()).code == "kit-invalid");
  }
  {
    Fixture fixture;
    std::filesystem::remove(fixture.kit / "titles/variant/eboot.bin");
    std::filesystem::create_symlink("/etc/passwd",
                                    fixture.kit / "titles/variant/eboot.bin");
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(Record()).code == "kit-source-invalid");
  }
  {
    Fixture fixture;
    ::chmod((fixture.kit / "titles/variant/eboot.bin").c_str(), 0644);
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(Record()).code == "kit-source-invalid");
  }
  {
    Fixture fixture;
    std::filesystem::create_directories(fixture.host_data / "homebrew");
    std::filesystem::create_directories(fixture.temporary.path / "foreign-title");
    Write(fixture.temporary.path / "foreign-title/keep", "foreign");
    std::filesystem::create_directory_symlink(fixture.temporary.path / "foreign-title",
                                              fixture.host_data / "homebrew/FAKE78001");
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(Record()).code == "kit-invalid");
    CHECK(Read(fixture.temporary.path / "foreign-title/keep") == "foreign");
  }
}

void RestartDoesNotRecopyOrDestroyMutableFiles() {
  Fixture fixture;
  auto record = Record();
  auto first = fixture.Installer();
  CHECK(first.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(first.CopyTemplate(record).state == PackageActionState::kComplete);
  const auto save = fixture.host_data /
                    "playden/games/install-hl2/library/prefixes/game/drive_c/save.dat";
  Write(save, "player-save");

  auto restarted = fixture.Installer();
  CHECK(restarted.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(restarted.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(Read(save) == "player-save");

  std::filesystem::remove(fixture.host_data /
                          "playden/games/install-hl2/library/prefixes/game/.playden-template-owner");
  CHECK(restarted.CopyTemplate(record).code == "bottle-collision");
  CHECK(Read(save) == "player-save");
}

void CorruptPublicationAndInvalidDriveTableAreRejected() {
  {
    Fixture fixture;
    auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
    Write(fixture.host_data / "playden/games/install-hl2/library/profiles/game.profile",
          "changed");
    CHECK(!installer.Inspect(record).profile_published);
  }
  {
    Fixture fixture;
    auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    Write(fixture.host_data / "homebrew/FAKE78001/game-launch.json", "foreign");
    CHECK(installer.PublishProfile(record).code == "publication-collision");
    CHECK(Read(fixture.host_data / "homebrew/FAKE78001/game-launch.json") == "foreign");
  }
  {
    Fixture fixture;
    Write(fixture.kit / fixture.view.template_drive_table,
          "c:\t../drive_c\nz:\t/\ny:\t../../escape\n");
    fixture.view.files[4].size =
        std::filesystem::file_size(fixture.kit / fixture.view.template_drive_table);
    fixture.view.files[4].sha256 = *TestHash(fixture.kit / fixture.view.template_drive_table);
    auto installer = fixture.Installer();
    CHECK(installer.CopyTemplate(Record()).code == "template-links-invalid");
  }
}

void InputPresetsAreOwnerPublishedAndHashVerified() {
  Fixture fixture;
  auto record = Record();
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  auto publication = fixture.Publication(record);
  publication.input_presets.push_back({"controller.input", "[input]\nmode=xinput\n"});
  publication.required_input_presets.push_back("controller.input");
  for (unsigned i = 0; i < 63; ++i) {
    const auto name = "extra-controller-" + std::to_string(i) + ".input";
    publication.input_presets.push_back({name, "[input]\nmode=keyboard\n"}); publication.required_input_presets.push_back(name);
  }
  PackageInstallerOperations operations;
  operations.hash_file = TestHash;
  operations.hash_bytes = TestHashBytes;
  operations.free_bytes = [](const std::filesystem::path&) {
    return std::optional<std::uint64_t>(1ULL << 30);
  };
  operations.sync_path = [](const std::filesystem::path&, bool) { return true; };
  operations.canceled = [] { return false; };
  operations.validate_bottle = [](const std::filesystem::path& bottle) {
    return std::filesystem::is_regular_file(bottle / "drive_c/windows/system.reg");
  };
  operations.provide_publication = [&](const RuntimeInstall&) {
    return std::optional<ProfilePublication>(publication);
  };
  operations.publish_owned = [&](const RuntimeInstall& r, const PublicationPaths& output, const ProfilePublication& value) {
    return WriteCompleteFixture(fixture.host_data, fixture.view.kit_id, r, output, value);
  };
  FilesystemPackageInstaller installer(fixture.view, fixture.paths, std::move(operations));
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
  const auto preset = fixture.host_data /
                      "playden/games/install-hl2/library/input/controller.input";
  CHECK(Read(preset) == "[input]\nmode=xinput\n");
  CHECK(installer.Inspect(record).profile_published);
  CHECK(Read(fixture.host_data / "playden/games/install-hl2/library/profiles/.playden-publication").size() > 4096);
  Write(preset, "corrupt");
  CHECK(!installer.Inspect(record).profile_published);
}


void MissingReferencedInputAndSymlinkedManagedParentsAreRejected() {
  {
    Fixture fixture;
    auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    auto publication = fixture.Publication(record);
    publication.required_input_presets.push_back("missing.input");
    PackageInstallerOperations operations;
    operations.hash_file = TestHash;
    operations.hash_bytes = TestHashBytes;
    operations.free_bytes = [](const std::filesystem::path&) {
      return std::optional<std::uint64_t>(1ULL << 30);
    };
    operations.sync_path = [](const std::filesystem::path&, bool) { return true; };
    operations.canceled = [] { return false; };
    operations.validate_bottle = [](const std::filesystem::path& bottle) {
      return std::filesystem::is_regular_file(bottle / "drive_c/windows/system.reg");
    };
    operations.provide_publication = [&](const RuntimeInstall&) {
      return std::optional<ProfilePublication>(publication);
    };
    operations.publish_owned = [](const RuntimeInstall&, const PublicationPaths&, const ProfilePublication&) {
      return PackageActionResult{PackageActionState::kComplete, {}, {}};
    };
    FilesystemPackageInstaller installer(fixture.view, fixture.paths, std::move(operations));
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    CHECK(installer.PublishProfile(record).code == "publication-invalid");
  }
  {
    Fixture fixture;
    auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    const auto library = fixture.host_data / "playden/games/install-hl2/library";
    std::filesystem::remove_all(library / "profiles");
    std::filesystem::create_directories(fixture.temporary.path / "outside");
    std::filesystem::create_directory_symlink(fixture.temporary.path / "outside",
                                              library / "profiles");
    CHECK(!installer.Inspect(record).known);
    CHECK(installer.PublishProfile(record).code == "kit-invalid");
    CHECK(std::filesystem::is_empty(fixture.temporary.path / "outside"));
  }
}

// A record prepared with a recipe Playden ships resolves whatever recipe the kit carries;
// the kit's own recipe still has to be at the kit's version, and an unknown one is refused.
void ShippedRecipeResolvesWithAnyKit() {
  Fixture fixture;
  auto installer = fixture.Installer();
  auto record = Record();
  record.runtime_number = 292120; record.recipe_id = "steam-292120-ffxiii-v1"; record.recipe_version = "1";
  record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  CHECK(installer.StageTitle(record).code == "kit-invalid");
  installer.AcceptShippedRecipes({"steam-292120-ffxiii-v1"});
  CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  CHECK(installer.Inspect(record).known);
  auto other = record;
  other.recipe_id = "steam-440-tf2-v1";
  CHECK(installer.StageTitle(other).code == "kit-invalid");
  auto drifted = Record();
  drifted.recipe_version = "2";
  CHECK(installer.StageTitle(drifted).code == "kit-invalid");
  auto generated = Record();
  generated.recipe_id = "steam-220-auto";
  CHECK(!installer.Inspect(generated).title_source_path.empty());
  // Read back from a journal without its game: another store's generated recipe, for a number from the allocator's range.
  auto gog = Record();
  gog.runtime_number = 0xF0000001u;
  gog.recipe_id = "gog-1207658924-auto";
  CHECK(gog.game == playden::GameId{});
  CHECK(!installer.Inspect(gog).title_source_path.empty());
  auto local = gog;
  local.recipe_id = "local-0f8fad5b-d9cb-469f-a165-70867728950e-auto";
  CHECK(!installer.Inspect(local).title_source_path.empty());
  auto epic = gog;
  epic.recipe_id = "epic-0f8fad5bd9cb469fa16570867728950e-auto";
  CHECK(!installer.Inspect(epic).title_source_path.empty());
  auto invalid_gog = gog;
  invalid_gog.recipe_id = "gog-0-auto";
  CHECK(installer.StageTitle(invalid_gog).code == "kit-invalid");
  auto invalid_epic = gog;
  invalid_epic.recipe_id = "epic-1-auto";
  CHECK(installer.StageTitle(invalid_epic).code == "kit-invalid");
  auto out_of_range = gog;
  out_of_range.runtime_number = 220;
  CHECK(installer.StageTitle(out_of_range).code == "kit-invalid");
  auto unknown_store = gog;
  unknown_store.recipe_id = "itch-0f8fad5bd9cb469fa16570867728950e-auto";
  CHECK(installer.StageTitle(unknown_store).code == "kit-invalid");
  Fixture fresh;
  CHECK(fresh.Installer().StageTitle(gog).state == PackageActionState::kComplete);
}

// A shipped recipe's requirements against what the kit's template provides.
void RecipeRequirementsNameWhatTheKitLacks() {
  VerifiedKitView kit;
  CHECK(UnmetRecipeRequirements({}, kit).empty());
  CHECK(UnmetRecipeRequirements({{"audio", "ps5"}}, kit) == "PS5 audio");
  kit.template_audio_ps5 = true;
  CHECK(UnmetRecipeRequirements({{"audio", "ps5"}}, kit).empty());
  // A requirement this build does not know is never met.
  CHECK(UnmetRecipeRequirements({{"audio", "ps5"}, {"gpu", "rdna9"}}, kit) == "gpu rdna9");
  CHECK(UnmetRecipeRequirements({{"audio", "pulse"}}, kit) == "audio pulse");
}

}  // namespace

// Every start asks each installed title's status (TitleCurrent, QuickAdmission, the icon's source) several times. A real kit
// lists thousands of files: checking that list again for each question made a start with 93 games take 18 s on a PS5.
// The list is checked once, when the installer is made; each question still checks the kit folder on disk.
void StatusQueriesDoNotRecheckTheKitList() {
  Fixture fixture;
  for (int i = 0; i < 4000; ++i)
    fixture.view.files.push_back({"extras/file-" + std::to_string(i), 1, std::string(64, 'b'), 0644});
  auto installer = fixture.Installer();
  CHECK(installer.KitListPasses() == 1);
  auto staged = Record();
  staged.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                      {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
  CHECK(installer.StageTitle(staged).state == PackageActionState::kComplete);
  CHECK(installer.CopyTemplate(staged).state == PackageActionState::kComplete);
  Write(fixture.host_data / "playden/games/install-hl2/library/prefixes/game/user.reg", "WINE REGISTRY Version 2\n", 0600);
  const auto passes = installer.KitListPasses();
  std::vector<RuntimeInstall> records{staged};
  for (int i = 0; i < 100; ++i) {
    auto record = Record();
    record.install_id = "install-" + std::to_string(i);
    record.data_root = "/data/playden/games/" + record.install_id;
    records.push_back(record);
  }
  for (int round = 0; round < 3; ++round)
    for (const auto& record : records) {
      CHECK(installer.TitleCurrent(record) == (record.install_id == staged.install_id));
      CHECK(installer.QuickAdmission(record) == (record.install_id == staged.install_id ? "ok" : "stage 7: user.reg is missing"));
      CHECK(!installer.TitleIconSource(record));
      CHECK(!installer.SetupFromOtherKit(record));
    }
  CHECK(installer.KitListPasses() == passes);
  // The kit folder itself is still checked on every question: a kit folder replaced by a link resolves nothing.
  const auto moved = fixture.temporary.path / "kit-moved";
  std::filesystem::rename(fixture.kit, moved);
  std::filesystem::create_directory_symlink(moved, fixture.kit);
  CHECK(!installer.TitleCurrent(staged));
  CHECK(installer.QuickAdmission(staged) == "kit or record is invalid");
}

// Art and a name another app (ArtSwap) put into a title stay (#213): the title reads as current, a refresh to a new
// kit keeps them, and a title staged again (a move) gets them back. Playden's own out-of-date icon is still replaced.
namespace custom_art {
const std::string kOwnParam =
    "{\n  \"attribute3\": 64,\n  \"localizedParameters\": {\n    \"defaultLanguage\": \"en-US\",\n"
    "    \"en-US\": {\n      \"titleName\": \"Borderlands 2\"\n    }\n  },\n  \"titleId\": \"FAKE78001\"\n}\n";
// ArtSwap's rename: every language's titleName, the file printed again by cJSON.
std::string ArtSwapParam(const std::string& name, const std::string& title = "FAKE78001", int attribute3 = 64) {
  return "{\n\t\"attribute3\":\t" + std::to_string(attribute3) + ",\n\t\"localizedParameters\":\t{\n\t\t\"defaultLanguage\":\t\"en-US\",\n"
         "\t\t\"en-US\":\t{\n\t\t\t\"titleName\":\t\"" + name + "\"\n\t\t}\n\t},\n\t\"titleId\":\t\"" + title + "\"\n}";
}

struct Setup {
  Fixture fixture;
  RuntimeInstall record = Record();
  std::filesystem::path title = fixture.host_data / "homebrew/FAKE78001";
  std::filesystem::path metadata = fixture.host_data / "playden/games/install-hl2/title-metadata";
  // `stage` false: the game's metadata is written, and it has no title yet.
  explicit Setup(bool stage = true) {
    Write(fixture.kit / "titles/variant/sce_sys/icon0.png", "kit-icon", 0644);
    fixture.view.files.push_back({"titles/variant/sce_sys/icon0.png", 8, *TestHash(fixture.kit / "titles/variant/sce_sys/icon0.png"), 0644});
    std::filesystem::create_directories(fixture.host_data);
    for (const auto& artifact : fixture.view.artifacts)
      record.artifacts.push_back({artifact.artifact_id, artifact.identity, artifact.sha256});
    auto installer = fixture.Installer();
    CHECK(installer.WriteTitleMetadata(record, kOwnParam, std::string("game-icon"), "").state == PackageActionState::kComplete);
    if (!stage) return;
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    CHECK(Read(title / "sce_sys/icon0.png") == "game-icon" && std::filesystem::exists(metadata / ".installed"));
  }
  // What ArtSwap does to a title: each original kept as <file>.old, a background added, a new name.
  void ArtSwap(bool rename = true) {
    std::filesystem::rename(title / "sce_sys/icon0.png", title / "sce_sys/icon0.png.old");
    Write(title / "sce_sys/icon0.png", "steamgriddb-icon-png", 0666);
    Write(title / "sce_sys/pic0.dds", "steamgriddb-background", 0666);
    if (rename) {
      std::filesystem::rename(title / "sce_sys/param.json", title / "sce_sys/param.json.old");
      Write(title / "sce_sys/param.json", ArtSwapParam("BL2 GOTY"), 0666);
    }
  }
  // A new build of the same kit: a changed shell, so the title needs a refresh.
  void Respin() {
    Write(fixture.kit / "titles/variant/eboot.bin", "native-2", 0755);
    for (auto& file : fixture.view.files)
      if (file.path == "titles/variant/eboot.bin") { file.size = 8; file.sha256 = *TestHash(fixture.kit / file.path); }
    fixture.view.files_sha256 = std::string(64, 'b');
  }
};

void KeptThroughRefreshAndStage() {
  Setup setup;
  setup.ArtSwap();
  {
    auto installer = setup.fixture.Installer();
    // Nothing to update: the art is the player's.
    CHECK(installer.TitleMetadataCurrent(setup.record) && installer.Inspect(setup.record).manifest_matches);
    CHECK(installer.TitleCurrent(setup.record));
  }
  setup.Respin();
  auto installer = setup.fixture.Installer();
  CHECK(!installer.TitleCurrent(setup.record));
  const auto refreshed = installer.RefreshTitle(setup.record);
  if (refreshed.state != PackageActionState::kComplete) std::fprintf(stderr, "refresh: %s %s\n", refreshed.code.c_str(), refreshed.message.c_str());
  CHECK(refreshed.state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "eboot.bin") == "native-2");
  CHECK(Read(setup.title / "sce_sys/icon0.png") == "steamgriddb-icon-png");
  CHECK(Read(setup.title / "sce_sys/param.json") == ArtSwapParam("BL2 GOTY"));
  CHECK(Read(setup.title / "sce_sys/pic0.dds") == "steamgriddb-background");
  CHECK(Read(setup.title / "sce_sys/icon0.png.old") == "game-icon");
  CHECK(installer.TitleCurrent(setup.record) && installer.TitleMetadataCurrent(setup.record));
  // Adopted beside Playden's own metadata.
  CHECK(Read(setup.metadata / "custom/icon0.png") == "steamgriddb-icon-png");
  CHECK(Read(setup.metadata / "custom/title-name") == "BL2 GOTY\n");
  CHECK(installer.CustomTitleName(setup.record) == std::string("BL2 GOTY"));
  CHECK(Read(setup.metadata / "custom/sce_sys/pic0.dds") == "steamgriddb-background");
  CHECK(Read(setup.metadata / "custom/sce_sys/param.json.old") == kOwnParam);
  CHECK(!std::filesystem::exists(setup.metadata / "custom/sce_sys/icon0.png") &&
        !std::filesystem::exists(setup.metadata / "custom/sce_sys/eboot.bin"));
  // The title goes and is staged again (a move): the art comes back with it. Playden's metadata now carries the
  // player's name, as RuntimeHost writes it.
  std::filesystem::remove_all(setup.title);
  CHECK(installer.WriteTitleMetadata(setup.record, ArtSwapParam("BL2 GOTY"), std::string("game-icon"), "").state ==
        PackageActionState::kComplete);
  CHECK(installer.StageTitle(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "sce_sys/icon0.png") == "steamgriddb-icon-png");
  CHECK(Read(setup.title / "sce_sys/pic0.dds") == "steamgriddb-background");
  CHECK(Read(setup.title / "sce_sys/icon0.png.old") == "game-icon");
  CHECK(Read(setup.title / "sce_sys/param.json.old") == kOwnParam);
  struct stat info{};
  CHECK(::stat((setup.title / "sce_sys/pic0.dds").c_str(), &info) == 0 && (info.st_mode & 07777) == 0644);
  CHECK(installer.TitleMetadataCurrent(setup.record) && installer.Inspect(setup.record).manifest_matches);
  // ArtSwap's Restore: the originals come back and the background goes; the adopted copies follow.
  std::filesystem::rename(setup.title / "sce_sys/icon0.png.old", setup.title / "sce_sys/icon0.png");
  std::filesystem::remove(setup.title / "sce_sys/pic0.dds");
  CHECK(installer.TitleMetadataCurrent(setup.record));
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  CHECK(!std::filesystem::exists(setup.metadata / "custom/icon0.png"));
  CHECK(!std::filesystem::exists(setup.metadata / "custom/sce_sys/pic0.dds") &&
        !std::filesystem::exists(setup.metadata / "custom/sce_sys/icon0.png.old"));
  CHECK(installer.TitleMetadataCurrent(setup.record) && installer.Inspect(setup.record).manifest_matches);
}

// Art kept in the data folder a move or uninstall left (<install>.kept) comes back into the new one.
void ImportedFromKeptData() {
  Setup setup;
  setup.ArtSwap();
  auto installer = setup.fixture.Installer();
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  const auto game = setup.fixture.host_data / "playden/games/install-hl2";
  const auto kept = setup.fixture.host_data / "playden/games/install-hl2.kept";
  std::filesystem::remove_all(setup.title);
  std::filesystem::rename(game, kept);
  CHECK(installer.WriteTitleMetadata(setup.record, kOwnParam, std::string("game-icon"), "").state == PackageActionState::kComplete);
  CHECK(installer.ImportCustomTitleArt(setup.record, kept).state == PackageActionState::kComplete);
  CHECK(installer.CustomTitleName(setup.record) == std::string("BL2 GOTY"));
  CHECK(Read(setup.metadata / "custom/icon0.png") == "steamgriddb-icon-png");
  CHECK(Read(setup.metadata / "custom/sce_sys/pic0.dds") == "steamgriddb-background");
  // Once there, a second import leaves it as it is.
  Write(kept / "title-metadata/custom/title-name", "Other\n", 0600);
  CHECK(installer.ImportCustomTitleArt(setup.record, kept).state == PackageActionState::kComplete);
  CHECK(installer.CustomTitleName(setup.record) == std::string("BL2 GOTY"));
  CHECK(installer.StageTitle(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "sce_sys/icon0.png") == "steamgriddb-icon-png");
  CHECK(Read(setup.title / "sce_sys/pic0.dds") == "steamgriddb-background");
}

// Playden's own icon, out of date (the game's icon changed), is replaced and never taken for the player's.
void StalePlaydenIconIsReplaced() {
  Setup setup;
  auto installer = setup.fixture.Installer();
  CHECK(installer.WriteTitleMetadata(setup.record, kOwnParam, std::string("new-game-icon"), "file:new.ico").state ==
        PackageActionState::kComplete);
  CHECK(!installer.TitleMetadataCurrent(setup.record));
  CHECK(installer.RefreshTitle(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "sce_sys/icon0.png") == "new-game-icon");
  CHECK(installer.TitleMetadataCurrent(setup.record) && !std::filesystem::exists(setup.metadata / "custom"));
  // A name Playden changed (the store name added) is Playden's too.
  const std::string suffixed = "{\"attribute3\": 64, \"titleId\": \"FAKE78001\", \"titleName\": \"Borderlands 2 (Steam)\"}\n";
  CHECK(installer.WriteTitleMetadata(setup.record, suffixed, std::string("new-game-icon"), "file:new.ico").state ==
        PackageActionState::kComplete);
  CHECK(!installer.TitleMetadataCurrent(setup.record));
  CHECK(installer.RefreshTitle(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "sce_sys/param.json") == suffixed && !installer.CustomTitleName(setup.record));
}

// A title an older Playden made has no record of what it copied: a changed icon is the player's only when the other
// app kept the original beside it (ArtSwap's .old). Otherwise it is refreshed once, as before.
void TitleWithoutRecord() {
  for (const bool artswap : {true, false}) {
    Setup setup;
    std::filesystem::remove(setup.metadata / ".installed");
    if (artswap) {
      setup.ArtSwap(false);
    } else {
      Write(setup.title / "sce_sys/icon0.png", "other-app-icon", 0666);
    }
    auto installer = setup.fixture.Installer();
    CHECK(installer.TitleMetadataCurrent(setup.record) == artswap);
    CHECK(installer.RefreshTitle(setup.record).state == PackageActionState::kComplete);
    CHECK(Read(setup.title / "sce_sys/icon0.png") == (artswap ? "steamgriddb-icon-png" : "game-icon"));
    CHECK(std::filesystem::exists(setup.metadata / "custom/icon0.png") == artswap);
    // The refresh recorded what is in the title now: the next change by any app is kept.
    Write(setup.title / "sce_sys/icon0.png", "another-icon", 0666);
    CHECK(installer.TitleMetadataCurrent(setup.record));
  }
}

// A param.json another app changed in more than the name (here the title ID) is Playden's to write again; the name
// alone is never enough to keep the rest.
void ParametersStayPlaydens() {
  for (const auto& param : {ArtSwapParam("BL2", "FAKE78002"), ArtSwapParam("BL2", "FAKE78001", 262208)}) {
    Setup setup;
    std::filesystem::rename(setup.title / "sce_sys/param.json", setup.title / "sce_sys/param.json.old");
    Write(setup.title / "sce_sys/param.json", param, 0666);
    auto installer = setup.fixture.Installer();
    CHECK(!installer.TitleMetadataCurrent(setup.record));
    CHECK(installer.RefreshTitle(setup.record).state == PackageActionState::kComplete);
    CHECK(Read(setup.title / "sce_sys/param.json") == kOwnParam && !installer.CustomTitleName(setup.record));
  }
}

// A title staged again stops before its extra files are back (a move): the next adoption keeps the saved copies, and
// the retried stage puts them back.
void InterruptedStageKeepsArt() {
  Setup setup;
  setup.ArtSwap();
  auto installer = setup.fixture.Installer();
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  std::filesystem::remove_all(setup.title);
  CHECK(installer.StageTitle(setup.record).state == PackageActionState::kComplete);
  // As if it stopped right after the shell's files were published.
  std::filesystem::remove(setup.title / "sce_sys/pic0.dds");
  std::filesystem::remove(setup.title / "sce_sys/icon0.png.old");
  std::filesystem::remove(setup.metadata / ".installed");
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.metadata / "custom/sce_sys/pic0.dds") == "steamgriddb-background");
  CHECK(installer.StageTitle(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "sce_sys/pic0.dds") == "steamgriddb-background");
  CHECK(Read(setup.title / "sce_sys/icon0.png.old") == "game-icon");
  CHECK(std::filesystem::exists(setup.metadata / ".installed"));
  // Complete again: a file the player removes now leaves the saved copies too.
  std::filesystem::remove(setup.title / "sce_sys/pic0.dds");
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  CHECK(!std::filesystem::exists(setup.metadata / "custom/sce_sys/pic0.dds"));
}

// ArtSwap's Restore puts Playden's param.json back: the adopted name goes, so a later metadata write keeps the game's.
void RestoredNameIsDropped() {
  Setup setup;
  setup.ArtSwap();
  auto installer = setup.fixture.Installer();
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  CHECK(installer.CustomTitleName(setup.record) == std::string("BL2 GOTY"));
  std::filesystem::rename(setup.title / "sce_sys/param.json.old", setup.title / "sce_sys/param.json");
  CHECK(installer.TitleMetadataCurrent(setup.record));
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  CHECK(!installer.CustomTitleName(setup.record) && !std::filesystem::exists(setup.metadata / "custom/title-name"));
  CHECK(Read(setup.metadata / "custom/icon0.png") == "steamgriddb-icon-png");
}

// A title an older Playden made asks for a download-data area; ArtSwap kept that line when it renamed it. Playden's
// parameters no longer ask for one (#1001): the next metadata write and refresh put them in with the player's name
// and art, so the request goes and nothing the player chose is lost.
void OlderRequestGoesWithThePlayersName() {
  Setup setup;
  const auto with_request = [](std::string text, const std::string& line_after) {
    const auto at = text.find(line_after);
    CHECK(at != std::string::npos);
    return text.insert(at, line_after.substr(0, line_after.find('"')) + "\"downloadDataSize\":" +
                               (line_after[0] == '\t' ? "\t" : " ") + "256,\n");
  };
  const auto old_param = with_request(kOwnParam, "  \"localizedParameters\"");
  Write(setup.title / "sce_sys/param.json", old_param, 0644);
  Write(setup.metadata / "sce_sys/param.json", old_param, 0600);
  std::filesystem::remove(setup.metadata / ".installed");
  setup.ArtSwap();
  Write(setup.title / "sce_sys/param.json", with_request(ArtSwapParam("BL2 GOTY"), "\t\"localizedParameters\""), 0666);
  auto installer = setup.fixture.Installer();
  CHECK(installer.TitleMetadataCurrent(setup.record));
  CHECK(installer.AdoptCustomTitleArt(setup.record).state == PackageActionState::kComplete);
  CHECK(installer.CustomTitleName(setup.record) == std::string("BL2 GOTY"));
  // What RuntimeHost::WriteTitleMetadata now writes: the kit's parameters without the request, the player's name.
  std::string ours = kOwnParam;
  ours.replace(ours.find("Borderlands 2"), std::string("Borderlands 2").size(), "BL2 GOTY");
  CHECK(installer.WriteTitleMetadata(setup.record, ours, std::string("game-icon"), "").state == PackageActionState::kComplete);
  CHECK(!installer.TitleMetadataCurrent(setup.record));
  CHECK(installer.RefreshTitle(setup.record).state == PackageActionState::kComplete);
  CHECK(Read(setup.title / "sce_sys/param.json") == ours);
  CHECK(installer.TitleMetadataCurrent(setup.record) && installer.CustomTitleName(setup.record) == std::string("BL2 GOTY"));
  CHECK(Read(setup.title / "sce_sys/icon0.png") == "steamgriddb-icon-png");
  CHECK(Read(setup.title / "sce_sys/pic0.dds") == "steamgriddb-background");
}

// Art from an imported game's folder (#444) is seeded for its first title only: the title is staged with it, and a
// refresh to a new kit keeps it as the player's art. A game that had a title, or has custom art, is never seeded.
void SeededForTheFirstTitleOnly() {
  const auto seed = [](int* calls) {
    return [calls]() -> std::optional<TitleArtSeed> {
      ++*calls;
      TitleArtSeed art;
      art.icon_png = "folder-icon-png";
      art.sce_sys_files = {{"pic0.dds", "folder-background"}, {"pic1.dds", "folder-background"}};
      return art;
    };
  };
  {
    Setup setup(false);
    auto installer = setup.fixture.Installer();
    int calls = 0;
    CHECK(installer.SeedCustomTitleArt(setup.record, seed(&calls)).state == PackageActionState::kComplete && calls == 1);
    CHECK(Read(setup.metadata / "custom/icon0.png") == "folder-icon-png");
    CHECK(Read(setup.metadata / "custom/sce_sys/pic1.dds") == "folder-background");
    CHECK(!std::filesystem::exists(setup.metadata / "custom.seed"));
    // Asked again before the title is staged (a retried Prepare): the art is there, nothing is made again.
    CHECK(installer.SeedCustomTitleArt(setup.record, seed(&calls)).state == PackageActionState::kComplete && calls == 1);
    CHECK(installer.StageTitle(setup.record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(setup.record).state == PackageActionState::kComplete);
    CHECK(Read(setup.title / "sce_sys/icon0.png") == "folder-icon-png");
    CHECK(Read(setup.title / "sce_sys/pic0.dds") == "folder-background");
    CHECK(Read(setup.title / "sce_sys/pic1.dds") == "folder-background");
    CHECK(installer.TitleMetadataCurrent(setup.record) && installer.Inspect(setup.record).manifest_matches);
    CHECK(installer.TitleCurrent(setup.record));
    setup.Respin();
    auto respun = setup.fixture.Installer();
    CHECK(respun.RefreshTitle(setup.record).state == PackageActionState::kComplete);
    CHECK(Read(setup.title / "eboot.bin") == "native-2");
    CHECK(Read(setup.title / "sce_sys/icon0.png") == "folder-icon-png");
    CHECK(Read(setup.title / "sce_sys/pic0.dds") == "folder-background");
    CHECK(respun.TitleCurrent(setup.record) && respun.TitleMetadataCurrent(setup.record));
    // Its title moved (staged again): the art goes with it, and the folder isn't asked.
    std::filesystem::remove_all(setup.title);
    CHECK(respun.SeedCustomTitleArt(setup.record, seed(&calls)).state == PackageActionState::kComplete && calls == 1);
    CHECK(respun.StageTitle(setup.record).state == PackageActionState::kComplete);
    CHECK(Read(setup.title / "sce_sys/icon0.png") == "folder-icon-png");
    CHECK(Read(setup.title / "sce_sys/pic1.dds") == "folder-background");
  }
  {
    // A game with a title (prepared before the folder had art) keeps Playden's art.
    Setup setup;
    auto installer = setup.fixture.Installer();
    int calls = 0;
    CHECK(installer.SeedCustomTitleArt(setup.record, seed(&calls)).state == PackageActionState::kComplete && calls == 0);
    CHECK(!std::filesystem::exists(setup.metadata / "custom") && Read(setup.title / "sce_sys/icon0.png") == "game-icon");
    // Nor once its title is gone, while the record of what Playden put into it stays.
    std::filesystem::remove_all(setup.title);
    CHECK(installer.SeedCustomTitleArt(setup.record, seed(&calls)).state == PackageActionState::kComplete && calls == 0);
  }
  {
    // Art brought back from kept data (#213) wins over the folder's.
    Setup setup(false);
    Write(setup.metadata / "custom/icon0.png", "kept-icon", 0600);
    auto installer = setup.fixture.Installer();
    int calls = 0;
    CHECK(installer.SeedCustomTitleArt(setup.record, seed(&calls)).state == PackageActionState::kComplete && calls == 0);
    CHECK(Read(setup.metadata / "custom/icon0.png") == "kept-icon");
  }
  {
    // No art in the folder, or a file name that isn't a plain sce_sys file: nothing is kept.
    Setup setup(false);
    auto installer = setup.fixture.Installer();
    CHECK(installer.SeedCustomTitleArt(setup.record, [] { return std::optional<TitleArtSeed>(); }).state ==
          PackageActionState::kComplete);
    CHECK(!std::filesystem::exists(setup.metadata / "custom"));
    for (const char* name : {"../eboot.bin", "param.json", ".hidden"}) {
      const auto refused = installer.SeedCustomTitleArt(setup.record, [name] {
        TitleArtSeed art;
        art.sce_sys_files = {{name, "bytes"}};
        return std::optional<TitleArtSeed>(art);
      });
      CHECK(refused.state == PackageActionState::kFailed && refused.code == "title-art");
      CHECK(!std::filesystem::exists(setup.metadata / "custom"));
    }
    CHECK(installer.StageTitle(setup.record).state == PackageActionState::kComplete);
    CHECK(Read(setup.title / "sce_sys/icon0.png") == "game-icon" && !std::filesystem::exists(setup.title / "sce_sys/pic0.dds"));
  }
}
}  // namespace custom_art

// Shared runtime folders (#1001): with title-shared-runtime, titles name one folder per runtime content instead of
// carrying win/ each.
namespace shared_runtime {
namespace fs = std::filesystem;

RuntimeInstall SecondRecord() {
  auto record = Record();
  record.install_id = "install-portal";
  record.title_id = "FAKE78002";
  record.runtime_number = 400;
  record.data_root = "/data/playden/games/install-portal";
  record.install_path = "/mnt/games/400";
  return record;
}

struct Shared {
  Fixture fixture;
  RuntimeInstall first = Record();
  RuntimeInstall second = SecondRecord();
  Shared() {
    fixture.view.variants.push_back({"variant-2", "FAKE78002", "titles/variant"});
    for (auto* record : {&first, &second})
      for (const auto& artifact : fixture.view.artifacts)
        record->artifacts.push_back({artifact.artifact_id, artifact.identity, artifact.sha256});
    fs::create_directories(fixture.host_data);
  }
  fs::path Title(const RuntimeInstall& record) const { return fixture.host_data / "homebrew" / record.title_id; }
  std::string Pointer(const RuntimeInstall& record) const { return Read(Title(record) / "runtime-root"); }
  fs::path Folder(const RuntimeInstall& record) const {
    auto pointer = Pointer(record);
    CHECK(pointer.size() > 1 && pointer.back() == '\n');
    pointer.pop_back();
    return fixture.host_data / fs::path(pointer).lexically_relative("/data");
  }
  void Prepare(FilesystemPackageInstaller& installer, const RuntimeInstall& record) {
    const auto staged = installer.StageTitle(record);
    if (staged.state != PackageActionState::kComplete) std::fprintf(stderr, "stage: %s %s\n", staged.code.c_str(), staged.message.c_str());
    CHECK(staged.state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
  }
  // The kit gains a file in win/: another runtime content, under the same kit's next respin.
  void Respin() {
    const std::string added = "titles/variant/win/mesa-zink/x86_64-windows/opengl32.dll";
    Write(fixture.kit / added, "MZ zink", 0644);
    fixture.view.files.push_back({added, 7, *TestHash(fixture.kit / added), 0644});
    fixture.view.files_sha256 = std::string(64, 'b');
  }
};

void NewTitlesShareOneFolder() {
  Shared shared;
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  shared.Prepare(installer, shared.first);
  shared.Prepare(installer, shared.second);
  for (const auto* record : {&shared.first, &shared.second}) {
    const auto title = shared.Title(*record);
    CHECK(!fs::exists(title / "win") && Read(title / "eboot.bin") == "native");
    const auto pointer = shared.Pointer(*record);
    CHECK(pointer.rfind("/data/playden/runtimes/", 0) == 0 && pointer.size() == 23 + 64 + 1);
    CHECK(ModeOf(title / "runtime-root") == 0666);
    CHECK(installer.Inspect(*record).manifest_matches && installer.TitleCurrent(*record));
    CHECK(installer.TitleRuntimeCopyBytes(*record) == 0);
  }
  CHECK(shared.Pointer(shared.first) == shared.Pointer(shared.second));
  const auto folder = shared.Folder(shared.first);
  CHECK(Read(folder / "win/wine/lib/core.prx") == "runtime" && ModeOf(folder / "win/wine/lib/core.prx") == 0755);
  CHECK(ModeOf(folder / "win") == 0777);
  const auto marker = Read(folder / ".playden-runtime-owner");
  CHECK(marker.find("kind=runtime\ndigest=" + folder.filename().string() + "\n") != std::string::npos);
  CHECK(marker.find("kit_id=kit-1\n") != std::string::npos && marker.find("runtime_revision=rev\n") != std::string::npos);
  CHECK(std::count_if(shared.fixture.logs.begin(), shared.fixture.logs.end(),
                      [](const std::string& line) { return line.rfind("runtime ensure", 0) == 0 && line.find("created=1") != std::string::npos; }) == 1);
  CHECK(!fs::exists(shared.fixture.host_data / "playden/staging" / ("runtime-" + folder.filename().string())));
  // The win/ artifact is read from the shared folder, and the settings publish as for any title.
  CHECK(installer.ValidateArtifacts(shared.first).state == PackageActionState::kComplete);
  CHECK(installer.PublishProfile(shared.first).state == PackageActionState::kComplete);
  CHECK(installer.Inspect(shared.first).artifacts_valid && installer.Inspect(shared.first).profile_published);
  // A pointer that names another folder is not this kit's title.
  Write(shared.Title(shared.first) / "runtime-root", "/data/playden/runtimes/" + std::string(64, 'f') + "\n", 0666);
  CHECK(!installer.Inspect(shared.first).manifest_matches);
  // The shell takes the pointer without its newline, and a folder whose marker a player moved: so does Play.
  auto bare = shared.Pointer(shared.second);
  bare.pop_back();
  Write(shared.Title(shared.first) / "runtime-root", bare, 0666);
  fs::rename(folder / ".playden-runtime-owner", folder / "owner.moved");
  CHECK(installer.Inspect(shared.first).manifest_matches && installer.Inspect(shared.second).manifest_matches);
  fs::rename(folder / "owner.moved", folder / ".playden-runtime-owner");
  Write(shared.Title(shared.first) / "runtime-root", "", 0666);
  CHECK(!installer.Inspect(shared.first).manifest_matches);
  Write(shared.Title(shared.first) / "runtime-root", shared.Pointer(shared.second), 0666);
  CHECK(installer.Inspect(shared.second).manifest_matches);
  // Without the capability nothing changes: the title carries win/.
  Shared unshared;
  auto plain = unshared.fixture.Installer();
  unshared.Prepare(plain, unshared.first);
  CHECK(fs::exists(unshared.Title(unshared.first) / "win/wine/lib/core.prx"));
  CHECK(!fs::exists(unshared.Title(unshared.first) / "runtime-root"));
  CHECK(!fs::exists(unshared.fixture.host_data / "playden/runtimes"));
}

void UnusableFolderGivesTheTitleItsOwnCopy() {
  Shared shared;
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  shared.Prepare(installer, shared.first);
  const auto folder = shared.Folder(shared.first);
  fs::remove_all(shared.Title(shared.first));
  // The folder is someone else's now (no marker): the next title is made whole, and the folder stays.
  fs::remove(folder / ".playden-runtime-owner");
  shared.Prepare(installer, shared.second);
  CHECK(fs::exists(shared.Title(shared.second) / "win/wine/lib/core.prx"));
  CHECK(!fs::exists(shared.Title(shared.second) / "runtime-root"));
  CHECK(installer.Inspect(shared.second).manifest_matches);
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete && fs::exists(folder));
}

void SweepRemovesOnlyUnnamedFolders() {
  Shared shared;
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  shared.Prepare(installer, shared.first);
  shared.Prepare(installer, shared.second);
  const auto folder = shared.Folder(shared.first);
  const auto runtimes = folder.parent_path();
  const auto foreign = runtimes / std::string(64, 'e');
  fs::create_directories(foreign);
  // Uninstalled: the other title still names the folder.
  fs::remove_all(shared.Title(shared.first));
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete && fs::exists(folder));
  // A title Playden can't read stops the pass before anything goes.
  fs::remove_all(shared.Title(shared.second));
  const auto unreadable = shared.fixture.host_data / "homebrew/FAKE78010";
  fs::create_directories(unreadable / "runtime-root");
  CHECK(installer.SweepRuntimes().state != PackageActionState::kComplete && fs::exists(folder));
  fs::remove_all(unreadable);
  // A title being staged that names it keeps it.
  Write(shared.fixture.host_data / "playden/staging/title-install-x/runtime-root",
        "/data/playden/runtimes/" + folder.filename().string() + "\n", 0666);
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete && fs::exists(folder));
  fs::remove_all(shared.fixture.host_data / "playden/staging/title-install-x");
  // No title left: Playden's folder goes; one without Playden's marker stays.
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete);
  CHECK(!fs::exists(folder) && fs::exists(foreign));
  for (const auto& entry : fs::directory_iterator(runtimes)) CHECK(entry.path() == foreign);
}

void ExistingTitleSharesOnce() {
  Shared shared;
  {
    auto full = shared.fixture.Installer();
    shared.Prepare(full, shared.first);
    CHECK(full.TitleRuntimeCopyBytes(shared.first) == 0);  // the kit can't share
    CHECK(full.ShareTitleRuntime(shared.first).code == "runtime-share-unavailable");
  }
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  const auto title = shared.Title(shared.first);
  CHECK(installer.TitleRuntimeCopyBytes(shared.first) == 7);
  const auto result = installer.ShareTitleRuntime(shared.first);
  if (result.state != PackageActionState::kComplete) std::fprintf(stderr, "share: %s %s\n", result.code.c_str(), result.message.c_str());
  CHECK(result.state == PackageActionState::kComplete);
  CHECK(!fs::exists(title / "win") && Read(shared.Folder(shared.first) / "win/wine/lib/core.prx") == "runtime");
  CHECK(installer.Inspect(shared.first).manifest_matches && installer.TitleCurrent(shared.first));
  CHECK(installer.TitleRuntimeCopyBytes(shared.first) == 0);
  CHECK(installer.ShareTitleRuntime(shared.first).state == PackageActionState::kComplete);
  // Stopped after the pointer, before win/ went: the copy still counts and goes on the next run.
  Write(title / "win/wine/lib/core.prx", "runtime", 0755);
  CHECK(installer.TitleRuntimeCopyBytes(shared.first) == 7);
  CHECK(installer.ShareTitleRuntime(shared.first).state == PackageActionState::kComplete && !fs::exists(title / "win"));
  // A title from an older kit needs Update first: its shell can't read the pointer.
  auto other = shared.second;
  {
    auto full = shared.fixture.Installer();
    shared.Prepare(full, other);
  }
  shared.Respin();
  auto respun = shared.fixture.Installer();
  respun.ShareRuntime(true);
  CHECK(respun.TitleRuntimeCopyBytes(other) == 0);
  CHECK(respun.ShareTitleRuntime(other).code == "title-not-current" && fs::exists(shared.Title(other) / "win"));
}

void UpdateKeepsTheLayout() {
  Shared shared;
  {
    auto installer = shared.fixture.Installer();
    installer.ShareRuntime(true);
    shared.Prepare(installer, shared.first);
    auto full = shared.fixture.Installer();
    shared.Prepare(full, shared.second);  // made before the kit could share
  }
  const auto old_folder = shared.Folder(shared.first);
  shared.Respin();
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  for (const auto* record : {&shared.first, &shared.second}) {
    const auto refreshed = installer.RefreshTitle(*record);
    if (refreshed.state != PackageActionState::kComplete) std::fprintf(stderr, "refresh: %s %s\n", refreshed.code.c_str(), refreshed.message.c_str());
    CHECK(refreshed.state == PackageActionState::kComplete && installer.TitleCurrent(*record));
    CHECK(installer.Inspect(*record).manifest_matches);
  }
  // The shared title names the new content's folder; the whole one stays whole, with the new file.
  const auto folder = shared.Folder(shared.first);
  CHECK(folder != old_folder && Read(folder / "win/mesa-zink/x86_64-windows/opengl32.dll") == "MZ zink");
  CHECK(!fs::exists(shared.Title(shared.first) / "win"));
  CHECK(Read(shared.Title(shared.second) / "win/mesa-zink/x86_64-windows/opengl32.dll") == "MZ zink");
  CHECK(!fs::exists(shared.Title(shared.second) / "runtime-root"));
  // The old folder is no title's now.
  CHECK(fs::exists(old_folder) && installer.SweepRuntimes().state == PackageActionState::kComplete);
  CHECK(!fs::exists(old_folder) && fs::exists(folder));

  // A kit that can't share (an older one put back): the title gets its own win/ again, and the pointer goes.
  shared.fixture.view.files_sha256 = std::string(64, 'c');
  auto older = shared.fixture.Installer();
  CHECK(older.RefreshTitle(shared.first).state == PackageActionState::kComplete);
  CHECK(Read(shared.Title(shared.first) / "win/wine/lib/core.prx") == "runtime");
  CHECK(!fs::exists(shared.Title(shared.first) / "runtime-root"));
  CHECK(older.Inspect(shared.first).manifest_matches && older.TitleCurrent(shared.first));
}

void RepairPutsBackAChangedFile() {
  Shared shared;
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  shared.Prepare(installer, shared.first);
  const auto file = shared.Folder(shared.first) / "win/wine/lib/core.prx";
  Write(file, "RUNTIME", 0755);  // same size: only a hash tells
  // Start checks don't read the shared files: the game still starts.
  CHECK(installer.Inspect(shared.first).manifest_matches);
  CHECK(installer.RepairBottle(shared.first).state == PackageActionState::kComplete);
  CHECK(Read(file) == "runtime" && ModeOf(file) == 0755);
  // A missing file comes back at the next install that ensures the folder.
  fs::remove(file);
  shared.Prepare(installer, shared.second);
  CHECK(Read(file) == "runtime");
}

void SweepLeavesWhatIsNotPlaydens() {
  Shared shared;
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  // A stopped first copy is reclaimed even before any runtime folder exists.
  const auto stage = shared.fixture.host_data / "playden/staging" / ("runtime-" + std::string(64, 'a'));
  Write(stage / ".playden-stage-owner", "schema=1\nkind=runtime\ndigest=" + std::string(64, 'a') + "\n", 0644);
  Write(stage / "win/wine/lib/core.prx", "runtime", 0755);
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete && !fs::exists(stage));
  shared.Prepare(installer, shared.first);
  const auto runtimes = shared.Folder(shared.first).parent_path();
  // An empty runtime-root names nothing and stops nothing.
  Write(shared.fixture.host_data / "homebrew/FAKE78011/runtime-root", "", 0666);
  // Nor does a file beside the titles.
  Write(shared.fixture.host_data / "homebrew/dev.conf", "app", 0666);
  // A folder that only looks retired, or a retired name over another folder, stays.
  fs::create_directories(runtimes / ".remove-backup");
  fs::create_directories(runtimes / (".remove-" + std::string(64, 'd')));
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete);
  CHECK(fs::exists(shared.Folder(shared.first)) && fs::exists(runtimes / ".remove-backup"));
  CHECK(fs::exists(runtimes / (".remove-" + std::string(64, 'd'))));
  // The game goes; a foreign folder sits where its retired name would be: the runtime is left, nothing deleted.
  const auto folder = shared.Folder(shared.first);
  fs::remove_all(shared.Title(shared.first));
  const auto retired = runtimes / (".remove-" + folder.filename().string());
  Write(retired / "keep", "player", 0644);
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete);
  CHECK(fs::exists(folder) && Read(retired / "keep") == "player");
  fs::remove_all(retired);
  CHECK(installer.SweepRuntimes().state == PackageActionState::kComplete && !fs::exists(folder));
}

void ShareLeavesAGameStartedMeanwhile() {
  Shared shared;
  {
    auto full = shared.fixture.Installer();
    shared.Prepare(full, shared.first);
  }
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  const auto title = shared.Title(shared.first);
  const auto result = installer.ShareTitleRuntime(shared.first, [] { return false; });
  CHECK(result.code == "title-running");
  CHECK(fs::exists(title / "win/wine/lib/core.prx") && !fs::exists(title / "runtime-root"));
  CHECK(installer.Inspect(shared.first).manifest_matches);
}

void FirstFolderIsHashed() {
  Shared shared;
  {
    auto full = shared.fixture.Installer();
    shared.Prepare(full, shared.first);
  }
  // The kit's file changed after admission, same size: the new folder must not take it.
  const auto source = shared.fixture.kit / "runtime/wine/rev/lib/core.prx";
  Write(source, "RUNTIMX", 0755);
  auto installer = shared.fixture.Installer();
  installer.ShareRuntime(true);
  CHECK(installer.ShareTitleRuntime(shared.first).state != PackageActionState::kComplete);
  CHECK(Read(shared.Title(shared.first) / "win/wine/lib/core.prx") == "runtime");
}
}  // namespace shared_runtime

int main() {
  shared_runtime::NewTitlesShareOneFolder();
  shared_runtime::UnusableFolderGivesTheTitleItsOwnCopy();
  shared_runtime::SweepRemovesOnlyUnnamedFolders();
  shared_runtime::ExistingTitleSharesOnce();
  shared_runtime::UpdateKeepsTheLayout();
  shared_runtime::RepairPutsBackAChangedFile();
  shared_runtime::SweepLeavesWhatIsNotPlaydens();
  shared_runtime::ShareLeavesAGameStartedMeanwhile();
  shared_runtime::FirstFolderIsHashed();
  custom_art::KeptThroughRefreshAndStage();
  custom_art::ImportedFromKeptData();
  custom_art::StalePlaydenIconIsReplaced();
  custom_art::TitleWithoutRecord();
  custom_art::ParametersStayPlaydens();
  custom_art::InterruptedStageKeepsArt();
  custom_art::RestoredNameIsDropped();
  custom_art::SeededForTheFirstTitleOnly();
  custom_art::OlderRequestGoesWithThePlayersName();
  StatusQueriesDoNotRecheckTheKitList();
  CloudSaveFoldersAreMadeInTheProfile();
  TemplateCopyReportsProgress();
  ShippedRecipeResolvesWithAnyKit();
  RecipeRequirementsNameWhatTheKitLacks();
  {
    Fixture fixture;
    const auto game = fixture.host_data / "playden/games/install-hl2";
    std::filesystem::create_directories(game);
    CHECK(::chmod(game.c_str(), 0755) == 0);
    Write(game / "existing-save", "keep this save");
    std::string detail;
    CHECK(!EnsurePrivateDirectories(fixture.host_data, game, game / "library/prefixes", &detail));
    CHECK(detail.find("wrong owner or permissions") != std::string::npos);
    CHECK(Read(game / "existing-save") == "keep this save");
    struct stat info{};
    CHECK(::stat(game.c_str(), &info) == 0 && (info.st_mode & 0777) == 0755);
    CHECK(!std::filesystem::exists(game / "library"));
    CHECK(!EnsurePrivateDirectories(fixture.host_data, game, fixture.host_data / "../outside", &detail));
  }
  {
    Fixture fixture;
    const auto game = fixture.host_data / "playden/games/install-hl2";
    std::filesystem::create_directories(game.parent_path());
    std::filesystem::create_directories(fixture.temporary.path / "outside");
    std::filesystem::create_directory_symlink(fixture.temporary.path / "outside", game);
    std::string detail;
    CHECK(!EnsurePrivateDirectories(fixture.host_data, game, game / "library", &detail));
    CHECK(std::filesystem::is_empty(fixture.temporary.path / "outside"));
  }
  for (const auto& relative : {"library", "library/prefixes"}) {
    Fixture fixture;
    auto installer = fixture.Installer();
    const auto record = Record();
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    const auto drifted = fixture.host_data / "playden/games/install-hl2" / relative;
    CHECK(::chmod(drifted.c_str(), 0755) == 0);
    CHECK(!installer.Inspect(record).mutable_bottle_owned);
    CHECK(installer.CopyTemplate(record).code == "bottle-collision");
    CHECK(Read(fixture.host_data / "playden/games/install-hl2/library/prefixes/game/drive_c/windows/system.reg") == "registry");
  }
  {
    Fixture fixture;
    auto installer = fixture.Installer();
    struct rlimit original{}, limited{};
    CHECK(::getrlimit(RLIMIT_FSIZE, &original) == 0);
    limited = original;
    limited.rlim_cur = 8; // Exercise a partial stage marker write, before payload copying.
    const auto previous = std::signal(SIGXFSZ, SIG_IGN);
    CHECK(::setrlimit(RLIMIT_FSIZE, &limited) == 0);
    const auto result = installer.CopyTemplate(Record());
    CHECK(::setrlimit(RLIMIT_FSIZE, &original) == 0);
    std::signal(SIGXFSZ, previous);
    CHECK(result.code == "staging-unavailable");
    CHECK(!std::filesystem::exists(fixture.host_data / "playden/staging/bottle-install-hl2"));
    CHECK(installer.CopyTemplate(Record()).state == PackageActionState::kComplete);
  }
  {
    Fixture fixture;
    auto record = Record();
    record.artifacts = {{"runtime", "rev", fixture.view.artifacts[0].sha256},
                        {"recipe", "steam-220-hl2-v1-1", fixture.view.artifacts[1].sha256}};
    auto installer = fixture.Installer();
    CHECK(installer.StageTitle(record).state == PackageActionState::kComplete);
    CHECK(installer.CopyTemplate(record).state == PackageActionState::kComplete);
    fixture.publish_public_profile = true;
    CHECK(installer.PublishProfile(record).code == "publication-verification");
    CHECK(!installer.Inspect(record).profile_published);
    const auto profiles = fixture.host_data / "playden/games/install-hl2/library/profiles";
    CHECK(IsPrivateDirectory(profiles));
    fixture.publish_public_profile = false;
    CHECK(installer.PublishProfile(record).state == PackageActionState::kComplete);
    CHECK(::chmod(profiles.c_str(), 0755) == 0);
    CHECK(!installer.Inspect(record).profile_published);
    // A title made from a kit with publication-open-modes admits the opened folder and an opened user.reg (#868);
    // Playden checks the older shell's modes for every other title.
    const auto user_reg = fixture.host_data / "playden/games/install-hl2/library/prefixes/game/user.reg";
    CHECK(::chmod(user_reg.c_str(), 0666) == 0);
    CHECK(installer.QuickAdmission(record).rfind("stage 7", 0) == 0);
    installer.AdmitOpenModes(true);
    CHECK(installer.Inspect(record).profile_published);
    CHECK(installer.QuickAdmission(record) == "ok");
    CHECK(installer.AdmissionDiagnostic(record) == "ok");
    installer.AdmitOpenModes(false);
    CHECK(::chmod(user_reg.c_str(), 0600) == 0);
    CHECK(installer.PublishProfile(record).code == "private-directory");
  }
#ifdef PLAYDEN_TEST_SETTINGS_OWNER_INTEGRATION
  RealFilesystemInstallerAndOwnerRecoverPendingPublication();
#endif
  FailedDriverCreatesNoPublicationDirectories();
  CompleteInspectorRefusesMixedSettingsAndBusyPublisher();
  CommittedReceiptIsRequired();
  LegacyDescriptorOnlyBindsHistoricalRoot();
  CompletePublicationAndFreshInspection();
  OpenBottleKeepsSignInsAndLinks();
  OpenModesBottleIsOpenAndUsable();
  UnsharedBottleStaysPrivate();
  SharedTreeWalksByPath();
  OpenBottleWaitsForCurrentTitle();
  CancelAndSpaceFailuresAreBounded();
  UnreadableFreeSpaceRequiresExplicitMode();
  SyncFailureNeverPublishesWatchedTitle();
  NativeFsyncFallbackPublishesAtomically();
  TransientRenameFailuresKeepTheStagedPackage();
  RenameFailuresReportTheActualCondition();
  RenameRetryRespectsCancellationAndCollisions();
  NewTitleIsAnnouncedBeforeItsFolderAppears();
  LateSyncFailureIsReestablishedOnRetry();
  PrivateTitleFoldersAreRepublished();
  AnyTitleVariantServesEveryTitle();
  FixedTitleRefreshesToAnyTitleShell();
  RenamedKitRefreshesItsTitles();
  CreatedFoldersIgnoreUmask();
  RenameFailureReportsErrno();
  UnwritableParentIsNotACollision();
  EmptyUnmarkedStagingIsReclaimed();
  EarlierInstallStagingIsReclaimed();
  CollisionsTraversalSymlinksAndModesFailClosed();
  RestartDoesNotRecopyOrDestroyMutableFiles();
  CorruptPublicationAndInvalidDriveTableAreRejected();
  InputPresetsAreOwnerPublishedAndHashVerified();
  MissingReferencedInputAndSymlinkedManagedParentsAreRejected();
  std::puts("runtime package installer tests passed");
  return 0;
}
