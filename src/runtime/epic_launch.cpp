// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/epic_launch.h"

#include "library/store.h"
#include "platform/managed_directory.h"
#include "runtime/artifact_hash.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <memory>

namespace playden::runtime {
namespace {

using platform::DirectoryPolicy;
using platform::ManagedDirectory;

constexpr const char* kConfigTemporaryName = "epic-launch.txt.playden-tmp";
// The config a publication carries: written before it, made epic-launch.txt only once it commits.
constexpr const char* kConfigStagedName = "epic-launch.txt.next";
constexpr const char* kLauncherTemporaryName = "epic-launch.exe.playden-tmp";
constexpr std::size_t kCopyBufferBytes = 64 * 1024;

bool NoControl(std::string_view s, std::size_t max_bytes) {
  if (s.size() > max_bytes) return false;
  for (const char c : s) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return false;
  }
  return true;
}

bool NormalizeWindowsRelative(std::string_view raw, bool allow_empty, std::string* out) {
  out->clear();
  while (!raw.empty() && (raw.front() == '/' || raw.front() == '\\')) raw.remove_prefix(1);
  if (raw.empty()) return allow_empty;
  if (raw.size() >= 259) return false;
  if (raw.size() >= 2 && raw[1] == ':') return false;

  std::size_t start = 0;
  while (start <= raw.size()) {
    std::size_t sep = start;
    while (sep < raw.size() && raw[sep] != '/' && raw[sep] != '\\') {
      const auto u = static_cast<unsigned char>(raw[sep]);
      if (u < 0x20 || u == 0x7f || raw[sep] == '"') return false;
      ++sep;
    }
    const std::string_view seg = raw.substr(start, sep - start);
    if (seg.empty() || seg == "." || seg == "..") return false;
    if (!out->empty()) out->push_back('\\');
    out->append(seg.data(), seg.size());
    if (sep == raw.size()) break;
    start = sep + 1;
  }
  return allow_empty || (!out->empty() && out->size() < 260);
}

std::optional<ManagedDirectory> OpenPlaydenBottleDir(const std::filesystem::path& prefix, bool create) {
  const auto drive = ManagedDirectory::Open(prefix / "drive_c", DirectoryPolicy::kApprovedTree);
  if (!drive) return std::nullopt;
  return drive->OpenChild("playden", DirectoryPolicy::kApprovedTree, create, 0700);
}

bool RemoveBottleFiles(const std::filesystem::path& prefix, std::initializer_list<const char*> names) {
  const auto drive = ManagedDirectory::Open(prefix / "drive_c", DirectoryPolicy::kApprovedTree);
  if (!drive) return errno == ENOENT;
  struct stat st {};
  if (!drive->InspectChild("playden", &st)) return errno == ENOENT;
  const auto folder = drive->OpenChild("playden", DirectoryPolicy::kApprovedTree);
  if (!folder) return false;
  bool ok = true;
  for (const char* name : names) {
    struct stat fst {};
    if (folder->InspectChild(name, &fst)) {
      ok = folder->RemoveRegularFile(name) && ok;
    } else {
      ok = (errno == ENOENT) && ok;
    }
  }
  return ok && folder->Sync();
}

bool WriteAllFd(int fd, const char* data, std::size_t size) {
  std::size_t off = 0;
  while (off < size) {
    const ssize_t n = ::write(fd, data + off, size - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    off += static_cast<std::size_t>(n);
  }
  return true;
}

}  // namespace

bool EpicSignInGiven(std::string_view sign_in, bool player_program, bool game_instead, bool can_run_offline,
                     bool ownership_token, const std::function<bool()>& uses_epic_services) {
  if (sign_in == "on") return true;
  if (sign_in == "off" || player_program) return false;
  if (!game_instead || !can_run_offline || ownership_token) return true;
  return !uses_epic_services || uses_epic_services();
}

const char* EpicLocaleForSteamLanguage(std::string_view steam_language) {
  if (steam_language == "arabic") return "ar";
  if (steam_language == "german") return "de";
  if (steam_language == "spanish" || steam_language == "latam") return "es-ES";
  if (steam_language == "french") return "fr";
  if (steam_language == "italian") return "it";
  if (steam_language == "japanese") return "ja";
  if (steam_language == "koreana" || steam_language == "korean") return "ko";
  if (steam_language == "polish") return "pl";
  if (steam_language == "brazilian" || steam_language == "portuguese") return "pt-BR";
  if (steam_language == "russian") return "ru";
  if (steam_language == "thai") return "th";
  if (steam_language == "turkish") return "tr";
  if (steam_language == "schinese") return "zh-CN";
  if (steam_language == "tchinese") return "zh-Hant";
  return "en";
}

// The bytes `AppendWindowsArgValue` (tools/epic-launch/core/elc.c) writes for `value`: quoted when empty or when it
// holds a blank or a quote, with backslashes doubled before a quote or the closing quote.
std::size_t WindowsArgBytes(std::string_view value) {
  bool quote = value.empty();
  for (const char c : value) quote = quote || c == ' ' || c == '\t' || c == '"';
  if (!quote) return value.size();
  std::size_t bytes = 2, slashes = 0;
  for (const char c : value) {
    if (c == '\\') {
      ++slashes;
    } else if (c == '"') {
      bytes += slashes * 2 + 2;
      slashes = 0;
    } else {
      bytes += slashes + 1;
      slashes = 0;
    }
  }
  return bytes + slashes * 2;
}

std::size_t EpicLaunchFlagsBytes(const EpicLaunchSpec& spec) {
  constexpr std::size_t kExchangeCode = 32, kAccountId = 32;
  // The limit counts from the first byte after the executable's blank, so the game's arguments plus these.
  std::size_t bytes = std::string_view(" -AUTH_LOGIN=unused -AUTH_PASSWORD=").size() + kExchangeCode;
  bytes += std::string_view(" -AUTH_TYPE=exchangecode").size();
  bytes += std::string_view(" -epicapp=").size() + WindowsArgBytes(spec.app_name);
  bytes += std::string_view(" -epicenv=Prod").size();
  if (spec.ownership_token)
    bytes += std::string_view(" -epicovt=").size() + WindowsArgBytes("C:\\playden\\") + std::strlen(kEpicOwnershipTokenFile);
  bytes += std::string_view(" -EpicPortal").size();
  bytes += std::string_view(" -epicusername=").size() + WindowsArgBytes("");
  bytes += std::string_view(" -epicuserid=").size() + kAccountId;
  bytes += std::string_view(" -epiclocale=").size() + WindowsArgBytes(spec.locale.empty() ? "en" : spec.locale);
  bytes += std::string_view(" -epicsandboxid=").size() + WindowsArgBytes(spec.namespace_id);
  if (!spec.deployment_id.empty())
    bytes += std::string_view(" -epicdeploymentid=").size() + WindowsArgBytes(spec.deployment_id);
  return bytes;
}

bool RenderEpicLaunchConfig(const EpicLaunchSpec& spec, std::string* out, std::string* reason) {
  const auto fail = [&](const char* msg) {
    if (reason) *reason = msg;
    return false;
  };
  std::string exe_rel;
  std::string cwd_rel;
  if (!NormalizeWindowsRelative(spec.executable_rel, /*allow_empty=*/false, &exe_rel))
    return fail("Epic launch executable path is invalid");
  if (!NormalizeWindowsRelative(spec.working_directory_rel, /*allow_empty=*/true, &cwd_rel))
    return fail("Epic launch working folder is invalid");
  if (!NoControl(spec.arguments, 511)) return fail("Epic launch arguments are too long or invalid");
  if (spec.app_name.empty() || !NoControl(spec.app_name, 128)) return fail("Epic app name is invalid");
  if (spec.namespace_id.empty() || !NoControl(spec.namespace_id, 128)) return fail("Epic namespace is invalid");
  if (!IsEpicValue(spec.catalog_item_id)) return fail("Epic catalog item ID is invalid");
  if (!NoControl(spec.deployment_id, 128)) return fail("Epic deployment ID is invalid");
  const std::string_view locale = spec.locale.empty() ? std::string_view("en") : std::string_view(spec.locale);
  if (!NoControl(locale, 31)) return fail("Epic locale is invalid");
  if (spec.session_path.empty() || !NoControl(spec.session_path, 259)) return fail("Epic session path is invalid");
  if (!NoControl(spec.config_path, 259)) return fail("Epic client config path is invalid");

  if (!spec.installed_account_id.empty() && !IsEpicValue(spec.installed_account_id)) {
    return fail("Epic installed account ID is invalid");
  }

  std::string dlc_csv;
  std::size_t dlc_count = 0;
  for (const auto& d : spec.selected_dlc) {
    if (!IsEpicValue(d)) return fail("Epic selected DLC ID is invalid");
    if (dlc_count >= 64) break;
    if (!dlc_csv.empty()) dlc_csv.push_back(',');
    dlc_csv.append(d);
    ++dlc_count;
  }

  // The online command line after "<exe>" must fit prospero-win's 512-byte exec-chain limit. epic-launch.exe adds
  // the flags counted here (ElcFormatOnlineCommandLine) and shortens the display name, down to "", to fit.
  if (spec.arguments.size() + EpicLaunchFlagsBytes(spec) > kEpicChainArgumentsMax) {
    return fail("Game launch arguments are too long for Epic's launcher chain");
  }

  std::string text = "format=1\n";
  text += "executable_rel=" + exe_rel + "\n";
  if (!cwd_rel.empty()) text += "working_directory_rel=" + cwd_rel + "\n";
  if (!spec.arguments.empty()) text += "arguments=" + spec.arguments + "\n";
  text += "app_name=" + spec.app_name + "\n";
  text += "namespace_id=" + spec.namespace_id + "\n";
  text += "catalog_item_id=" + spec.catalog_item_id + "\n";
  if (!spec.deployment_id.empty()) text += "deployment_id=" + spec.deployment_id + "\n";
  text += "locale=" + std::string(locale) + "\n";
  text += "session_path=" + spec.session_path + "\n";
  if (!spec.config_path.empty()) text += "config_path=" + spec.config_path + "\n";
  if (!spec.installed_account_id.empty()) text += "installed_account_id=" + spec.installed_account_id + "\n";
  if (!dlc_csv.empty()) text += "selected_dlc=" + dlc_csv + "\n";
  text += std::string("can_run_offline=") + (spec.can_run_offline ? "1\n" : "0\n");
  text += std::string("ownership_token=") + (spec.ownership_token ? "1\n" : "0\n");
  *out = std::move(text);
  return true;
}

namespace {

// Writes `text` durably as <prefix>/drive_c/playden/<name> (through a temporary file and a rename).
bool WriteConfigAs(const std::filesystem::path& prefix, const std::string& text, const char* name, std::string* reason) {
  const auto folder = OpenPlaydenBottleDir(prefix, /*create=*/true);
  if (!folder) {
    if (reason) *reason = "cannot open the bottle's playden folder";
    return false;
  }
  (void)folder->RemoveRegularFile(kConfigTemporaryName);
  const int fd = folder->CreateExclusiveFile(kConfigTemporaryName, 0600);
  if (fd < 0) {
    if (reason) *reason = "cannot create temporary Epic launch config";
    return false;
  }
  bool ok = WriteAllFd(fd, text.data(), text.size()) && ::fsync(fd) == 0;
  ok = ::close(fd) == 0 && ok;
  ok = ok && folder->RenameChild(kConfigTemporaryName, *folder, name) && folder->Sync();
  if (!ok) {
    (void)folder->RemoveRegularFile(kConfigTemporaryName);
    if (reason) *reason = "cannot commit Epic launch config";
    return false;
  }
  return true;
}

}  // namespace

bool WriteEpicLaunchConfig(const std::filesystem::path& prefix, const EpicLaunchSpec& spec, std::string* reason) {
  std::string text;
  if (!RenderEpicLaunchConfig(spec, &text, reason)) return false;
  if (!WriteConfigAs(prefix, text, kEpicLaunchConfigFile, reason)) return false;
  // A config staged for a publication that never committed is outdated now.
  (void)DropStagedEpicLaunchConfig(prefix);
  return true;
}

bool StageEpicLaunchConfig(const std::filesystem::path& prefix, const EpicLaunchSpec& spec, std::string* reason) {
  std::string text;
  if (!RenderEpicLaunchConfig(spec, &text, reason)) return false;
  return WriteConfigAs(prefix, text, kConfigStagedName, reason);
}

EpicLaunchCommit CommitStagedEpicLaunchConfig(const std::filesystem::path& prefix, std::string* reason) {
  const auto folder = OpenPlaydenBottleDir(prefix, /*create=*/false);
  struct stat staged {};
  if (!folder || !folder->InspectChild(kConfigStagedName, &staged) || !S_ISREG(staged.st_mode)) {
    if (reason) *reason = "no staged Epic launch config";
    return EpicLaunchCommit::kNothingStaged;
  }
  if (!folder->RenameChild(kConfigStagedName, *folder, kEpicLaunchConfigFile)) {
    if (reason) *reason = "cannot rename the staged Epic launch config";
    return EpicLaunchCommit::kFailed;
  }
  if (!folder->Sync()) {
    if (reason) *reason = "cannot sync the Epic launch config's folder";
    return EpicLaunchCommit::kFailed;
  }
  return EpicLaunchCommit::kCommitted;
}

bool DropStagedEpicLaunchConfig(const std::filesystem::path& prefix) {
  return RemoveBottleFiles(prefix, {kConfigStagedName});
}

bool RemoveEpicLaunchFiles(const std::filesystem::path& prefix) {
  return RemoveBottleFiles(prefix,
                           {kEpicLaunchConfigFile, kConfigTemporaryName, kConfigStagedName, kEpicOwnershipTokenFile,
                            kEpicOwnershipTokenTemporary});
}

bool RemoveEpicOwnershipToken(const std::filesystem::path& prefix) {
  return RemoveBottleFiles(prefix, {kEpicOwnershipTokenFile, kEpicOwnershipTokenTemporary});
}

bool StageEpicLauncher(const std::filesystem::path& source_exe, const std::filesystem::path& game_root,
                       std::string* reason, std::string_view expected_sha256) {
  const auto fail = [&](std::string msg) {
    if (reason) *reason = std::move(msg);
    return false;
  };
  if (expected_sha256.size() != 64) return fail("invalid expected epic-launch.exe hash");
  const auto source_hash = HashArtifactFile(source_exe);
  if (!source_hash || *source_hash != expected_sha256) {
    return fail("bundled epic-launch.exe is missing or failed hash verification");
  }

  const auto root_dir = ManagedDirectory::Open(game_root, DirectoryPolicy::kUnownedTree);
  if (!root_dir) return fail("game folder is not a safe directory");
  const auto epic_dir = root_dir->OpenChild(".playden-epic", DirectoryPolicy::kUnownedTree, /*create=*/true, 0777);
  if (!epic_dir) return fail("cannot open .playden-epic in the game folder");

  const std::filesystem::path staged_path = game_root / ".playden-epic" / "epic-launch.exe";
  struct stat st {};
  if (epic_dir->InspectChild("epic-launch.exe", &st) && S_ISREG(st.st_mode)) {
    if (const auto existing = HashArtifactFile(staged_path); existing && *existing == expected_sha256) {
      return true;
    }
  }

  const int in_fd = ::open(source_exe.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (in_fd < 0) return fail("cannot open bundled epic-launch.exe");

  (void)epic_dir->RemoveRegularFile(kLauncherTemporaryName);
  const int out_fd = epic_dir->CreateExclusiveFile(kLauncherTemporaryName, 0755);
  if (out_fd < 0) {
    ::close(in_fd);
    return fail("cannot create temporary epic-launch.exe in the game folder");
  }

  std::unique_ptr<char[]> buf(new char[kCopyBufferBytes]);
  bool ok = true;
  for (;;) {
    const ssize_t n = ::read(in_fd, buf.get(), kCopyBufferBytes);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (n == 0) break;
    if (!WriteAllFd(out_fd, buf.get(), static_cast<std::size_t>(n))) {
      ok = false;
      break;
    }
  }
  ::close(in_fd);
  ok = ok && ::fsync(out_fd) == 0;
  ok = ::close(out_fd) == 0 && ok;
  ok = ok && epic_dir->RenameChild(kLauncherTemporaryName, *epic_dir, "epic-launch.exe") && epic_dir->Sync() &&
       root_dir->Sync();
  if (!ok) {
    (void)epic_dir->RemoveRegularFile(kLauncherTemporaryName);
    return fail("cannot write epic-launch.exe into the game folder");
  }

  const auto staged_hash = HashArtifactFile(staged_path);
  if (!staged_hash || *staged_hash != expected_sha256) {
    (void)epic_dir->RemoveRegularFile("epic-launch.exe");
    return fail("staged epic-launch.exe failed readback hash verification");
  }
  return true;
}

}  // namespace playden::runtime
