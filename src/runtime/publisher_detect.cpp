#include "runtime/publisher_detect.h"

#include "runtime/ea_installer.h"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
  return text;
}

struct Listing {
  std::vector<std::string> files;    // regular files
  std::vector<std::string> folders;  // directories, not links
};

Listing List(const std::string& directory) {
  Listing listing;
  DIR* dir = ::opendir(directory.c_str());
  if (!dir) return listing;
  while (const dirent* entry = ::readdir(dir)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") continue;
    struct stat info {};
    if (::lstat((directory + "/" + name).c_str(), &info) != 0) continue;
    if (S_ISREG(info.st_mode)) listing.files.push_back(name);
    else if (S_ISDIR(info.st_mode)) listing.folders.push_back(name);
  }
  ::closedir(dir);
  return listing;
}

// The real name of a regular file in listing whose name matches without case.
std::optional<std::string> FindFile(const Listing& listing, const std::string& name) {
  const auto wanted = Lower(name);
  for (const auto& file : listing.files)
    if (Lower(file) == wanted) return file;
  return std::nullopt;
}

bool StartsWithMagic(const std::string& path, const char* magic, std::size_t size) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  char head[8] = {};
  ssize_t got;
  do got = ::read(fd, head, size);
  while (got < 0 && errno == EINTR);
  ::close(fd);
  return got == static_cast<ssize_t>(size) && std::equal(head, head + size, magic);
}

bool StartsWithNoCase(const std::string& text, const std::string& prefix) {
  return text.size() >= prefix.size() && Lower(text.substr(0, prefix.size())) == prefix;
}

// The folder of a relative launch target ("bin\\Game.exe" -> "bin"), each part matched without case and never through
// a link; nullopt when a part is missing, "..", or the target is not a relative path.
std::optional<std::string> TargetFolder(const std::string& install_root, std::string target) {
  std::replace(target.begin(), target.end(), '\\', '/');
  if (target.empty() || target.front() == '/' || target.find("://") != std::string::npos || target.find(':') != std::string::npos)
    return std::nullopt;
  const auto slash = target.rfind('/');
  if (slash == std::string::npos) return std::string();
  std::string folder;
  std::size_t begin = 0;
  const auto parent = target.substr(0, slash);
  for (;;) {
    const auto end = parent.find('/', begin);
    const auto part = parent.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
    if (part == "..") return std::nullopt;
    if (!part.empty() && part != ".") {
      const auto listing = List(folder.empty() ? install_root : install_root + "/" + folder);
      const auto wanted = Lower(part);
      const auto match = std::find_if(listing.folders.begin(), listing.folders.end(),
                                      [&](const std::string& name) { return Lower(name) == wanted; });
      if (match == listing.folders.end()) return std::nullopt;
      folder += (folder.empty() ? "" : "/") + *match;
    }
    if (end == std::string::npos) return folder;
    begin = end + 1;
  }
}

// Finds every non-symlink directory under install_root (up to max_depth) that has a Core/ subfolder holding
// Activation64.dll or Activation.dll, excluding primary_dir. Used for multi-executable EA collections
// (e.g. Mass Effect Legendary Edition: Game/Launcher + Game/ME1..3/Binaries/Win64) so every executable gets
// the staged stand-in DLL, pdea.ini and pdea.token automatically.
void WalkEAActivationDirs(const std::string& install_root, const std::string& rel, int depth,
                          const std::string& primary_lower, std::vector<std::string>* out) {
  constexpr int kMaxDepth = 5;
  const std::string abs = rel.empty() ? install_root : install_root + "/" + rel;
  const auto listing = List(abs);
  bool matched = FindFile(listing, ".playden-publisher-stage").has_value();
  for (const auto& folder : listing.folders) {
    if (!folder.empty() && folder.front() == '.') continue;
    if (Lower(folder) == "core") {
      const auto core = List(abs + "/" + folder);
      if (FindFile(core, "Activation64.dll") || FindFile(core, "Activation.dll")) matched = true;
      continue;
    }
    if (depth < kMaxDepth && Lower(folder) != "__installer") {
      WalkEAActivationDirs(install_root, rel.empty() ? folder : rel + "/" + folder, depth + 1, primary_lower, out);
    }
  }
  if (matched && Lower(rel) != primary_lower) out->push_back(rel);
}

std::vector<std::string> FindEAExtraDirectories(const std::string& install_root, const std::string& primary_dir) {
  std::vector<std::string> found;
  WalkEAActivationDirs(install_root, "", 0, Lower(primary_dir), &found);
  std::sort(found.begin(), found.end());
  found.erase(std::unique(found.begin(), found.end()), found.end());
  return found;
}

// The loaders Ubisoft Connect's SDK ships beside a game's program (the macOS PublisherPreparation list).
constexpr const char* kUbisoftLoaders[] = {"upc_r2_loader64.dll", "upc_r2_loader.dll",    "upc_r1_loader.dll",
                                           "uplay_r1_loader64.dll", "uplay_r1_loader.dll", "ubiorbitapi_r2_loader.dll"};

}  // namespace

bool HasEAActivation(const std::string& install_root, const std::string& title_directory) {
  const auto folder = title_directory.empty() ? install_root : install_root + "/" + title_directory;
  struct stat info {};
  if (::lstat(folder.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return false;
  for (const auto& name : List(folder).folders)
    if (Lower(name) == "core") {
      const auto core = List(folder + "/" + name);
      if (FindFile(core, "Activation64.dll") || FindFile(core, "Activation.dll")) return true;
    }
  return false;
}

PublisherDetection DetectPublisher(const std::string& install_root, const std::vector<std::string>& launch_targets) {
  PublisherDetection detection;
  const auto found = [&](std::string evidence, std::string title) {
    detection.found = true;
    detection.evidence = std::move(evidence);
    detection.title_directory = std::move(title);
    return detection;
  };
  struct stat info {};
  if (::lstat(install_root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return detection;
  const auto root = List(install_root);

  // EA's launcher comes first: a game it starts is EA's, even with Social Club files beside it.
  // Its title folder is the launcher executable's folder (from installerdata.xml or the root .exe),
  // so the staged DLL and pdea.* files sit beside the executable that loads Activation[64].dll.
  const auto ea_title_dir = [&]() -> std::string {
    EAInstallerMetadata meta;
    std::string exe;
    if (!LoadEAInstallerMetadata(install_root, &meta) || !ResolveEAExecutable(meta, install_root, &exe)) return "";
    const auto slash = exe.rfind('/');
    return slash == std::string::npos ? "" : exe.substr(0, slash);
  };
  const auto ea_found = [&](std::string evidence) {
    auto primary = ea_title_dir();
    detection.publisher = Publisher::kEA;
    detection.extra_title_directories = FindEAExtraDirectories(install_root, primary);
    return found(std::move(evidence), std::move(primary));
  };
  for (const auto& target : launch_targets)
    if (StartsWithNoCase(target, "link2ea://") || StartsWithNoCase(target, "steam2ea://"))
      return ea_found("EA: " + target.substr(0, target.find("://") + 3));
  for (const auto& folder : root.folders)
    if (Lower(folder) == "__installer" && FindFile(List(install_root + "/" + folder), "installerdata.xml"))
      return ea_found("EA: __Installer/installerdata.xml");

  // Rockstar: the root, then direct child folders in case-insensitive order.
  std::vector<std::string> candidates{""};
  auto children = root.folders;
  children.erase(std::remove_if(children.begin(), children.end(), [](const std::string& name) { return name[0] == '.'; }),
                 children.end());
  std::sort(children.begin(), children.end(), [](const std::string& a, const std::string& b) {
    const auto la = Lower(a), lb = Lower(b);
    return la != lb ? la < lb : a < b;
  });
  candidates.insert(candidates.end(), children.begin(), children.end());
  for (const auto& candidate : candidates) {
    const auto folder = candidate.empty() ? install_root : install_root + "/" + candidate;
    const auto listing = candidate.empty() ? root : List(folder);
    if (const auto rgl = FindFile(listing, "title.rgl"); rgl && StartsWithMagic(folder + "/" + *rgl, "RGLM", 4))
      return found("title.rgl", candidate);
    for (const char* name : {"socialclub.dll", "socialclub64.dll"})
      if (FindFile(listing, name)) return found(name, candidate);
  }

  // Ubisoft Connect: a loader in the root or beside a launch target. Its files go in the root (title folder "").
  std::vector<std::string> folders{""};
  for (const auto& target : launch_targets)
    if (const auto folder = TargetFolder(install_root, target);
        folder && std::find(folders.begin(), folders.end(), *folder) == folders.end())
      folders.push_back(*folder);
  for (const auto& folder : folders) {
    const auto listing = folder.empty() ? root : List(install_root + "/" + folder);
    for (const char* name : kUbisoftLoaders)
      if (const auto file = FindFile(listing, name)) {
        detection.publisher = Publisher::kUbisoft;
        return found("Ubisoft: " + (folder.empty() ? *file : folder + "/" + *file), "");
      }
  }

  return detection;
}

bool StoreNoticesNamePublisher(Publisher publisher, std::string_view account_notice, std::string_view drm_notice) {
  if (publisher != Publisher::kUbisoft) return false;
  const auto names = [](std::string_view notice) {
    const auto text = Lower(std::string(notice));
    return text.find("ubisoft") != std::string::npos || text.find("uplay") != std::string::npos;
  };
  return names(account_notice) || names(drm_notice);
}

bool StoreNoticeNamesDenuvo(std::string_view drm_notice) {
  return Lower(std::string(drm_notice)).find("denuvo") != std::string::npos;
}

}  // namespace playden::runtime
