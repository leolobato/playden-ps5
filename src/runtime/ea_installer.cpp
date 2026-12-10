// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/ea_installer.h"

#include "ea/manifest_text.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

// Mass Effect 2's is 3.5 MB; as ea::kMaxInstallManifestBytes.
constexpr std::size_t kMaxInstallerXmlBytes = 8 * 1024 * 1024;
constexpr int kMaxWalkDepth = 8;

bool Fail(std::string* reason, std::string message) {
  if (reason) *reason = std::move(message);
  return false;
}

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
  return text;
}

std::string Trim(std::string_view text) {
  std::size_t start = 0;
  while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) ++start;
  std::size_t end = text.size();
  while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
  return std::string(text.substr(start, end - start));
}

std::string UnescapeXml(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '&') {
      const auto rest = text.substr(i);
      if (rest.rfind("&amp;", 0) == 0) { out.push_back('&'); i += 4; continue; }
      if (rest.rfind("&lt;", 0) == 0) { out.push_back('<'); i += 3; continue; }
      if (rest.rfind("&gt;", 0) == 0) { out.push_back('>'); i += 3; continue; }
      if (rest.rfind("&quot;", 0) == 0) { out.push_back('"'); i += 5; continue; }
      if (rest.rfind("&apos;", 0) == 0) { out.push_back('\''); i += 5; continue; }
    }
    out.push_back(text[i]);
  }
  return out;
}

// Normalizes a relative executable path to forward slashes; returns nullopt if empty, absolute,
// drive-qualified, or containing "..".
std::optional<std::string> NormalizeExecutable(std::string_view raw) {
  std::string value = Trim(raw);
  if (value.empty()) return std::nullopt;
  std::replace(value.begin(), value.end(), '\\', '/');
  while (!value.empty() && value.front() == '/') value.erase(value.begin());
  while (!value.empty() && value.back() == '/') value.pop_back();
  if (value.empty() || value.find(':') != std::string::npos) return std::nullopt;
  std::string clean;
  std::size_t pos = 0;
  while (pos < value.size()) {
    const auto slash = value.find('/', pos);
    const auto part = value.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
    if (part == "..") return std::nullopt;
    if (!part.empty() && part != ".") {
      if (!clean.empty()) clean.push_back('/');
      clean += part;
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return clean.empty() ? std::nullopt : std::optional<std::string>(std::move(clean));
}

bool EndsWithNoCase(std::string_view text, std::string_view suffix) {
  if (text.size() < suffix.size()) return false;
  return Lower(std::string(text.substr(text.size() - suffix.size()))) == Lower(std::string(suffix));
}

bool IsToolExecutable(std::string_view name) {
  const auto lowered = Lower(std::string(name));
  static constexpr const char* kTools[] = {"install", "setup", "unins", "crash",
                                           "activation", "touchup", "cleanup", "redist"};
  for (const char* tool : kTools)
    if (lowered.find(tool) != std::string::npos) return true;
  return false;
}

struct DirListing {
  std::vector<std::string> files;
  std::vector<std::string> folders;
};

DirListing ListDir(const std::string& path) {
  DirListing out;
  DIR* dir = ::opendir(path.c_str());
  if (!dir) return out;
  while (const dirent* entry = ::readdir(dir)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") continue;
    struct stat st {};
    if (::lstat((path + "/" + name).c_str(), &st) != 0) continue;
    if (S_ISREG(st.st_mode)) out.files.push_back(name);
    else if (S_ISDIR(st.st_mode)) out.folders.push_back(name);
  }
  ::closedir(dir);
  return out;
}

std::optional<std::string> FindNoCase(const std::vector<std::string>& items, std::string_view wanted) {
  const auto target = Lower(std::string(wanted));
  for (const auto& item : items)
    if (Lower(item) == target) return item;
  return std::nullopt;
}

// Resolves a normalized relative path under install_root without following any symlink.
// Returns the on-disk relative path when it points to a regular file.
enum class LookupStatus { kOk, kMissing, kUnsafe };

LookupStatus ResolveExistingRegular(const std::string& install_root, const std::string& relative, std::string* actual) {
  std::string current_abs = install_root;
  std::string current_rel;
  std::size_t pos = 0;
  while (pos < relative.size()) {
    const auto slash = relative.find('/', pos);
    const bool last = slash == std::string::npos;
    const auto part = relative.substr(pos, last ? std::string::npos : slash - pos);
    const auto listing = ListDir(current_abs);
    if (last) {
      if (const auto match = FindNoCase(listing.files, part)) {
        if (actual) *actual = current_rel.empty() ? *match : current_rel + "/" + *match;
        return LookupStatus::kOk;
      }
      // Check if it exists as a symlink or directory.
      struct stat st {};
      if (::lstat((current_abs + "/" + part).c_str(), &st) == 0) return LookupStatus::kUnsafe;
      return LookupStatus::kMissing;
    }
    if (const auto match = FindNoCase(listing.folders, part)) {
      current_abs += "/" + *match;
      current_rel += (current_rel.empty() ? "" : "/") + *match;
      pos = slash + 1;
      continue;
    }
    struct stat st {};
    if (::lstat((current_abs + "/" + part).c_str(), &st) == 0) return LookupStatus::kUnsafe;
    return LookupStatus::kMissing;
  }
  return LookupStatus::kMissing;
}

void CollectExecutables(const std::string& abs_dir, const std::string& rel_dir, int depth,
                        std::vector<std::string>* out) {
  if (depth > kMaxWalkDepth) return;
  const auto listing = ListDir(abs_dir);
  for (const auto& file : listing.files) {
    if (!file.empty() && file[0] == '.') continue;
    if (EndsWithNoCase(file, ".exe")) out->push_back(rel_dir.empty() ? file : rel_dir + "/" + file);
  }
  for (const auto& folder : listing.folders) {
    if (!folder.empty() && folder[0] == '.') continue;
    const auto low = Lower(folder);
    if (low == "__installer" || low == "__overlay") continue;
    CollectExecutables(abs_dir + "/" + folder, rel_dir.empty() ? folder : rel_dir + "/" + folder, depth + 1, out);
  }
}

struct LauncherEntry {
  std::string file_path;
  bool trial = false;
};

std::optional<std::string> PickLauncherExecutable(const std::vector<LauncherEntry>& launchers) {
  std::vector<std::string> unique;
  for (const auto& entry : launchers) {
    if (entry.trial) continue;
    std::string path = Trim(entry.file_path);
    if (!path.empty() && path.front() == '[') {
      const auto close = path.find(']');
      if (close != std::string::npos) path = path.substr(close + 1);
    }
    const auto norm = NormalizeExecutable(path);
    if (!norm) continue;
    const auto low = Lower(*norm);
    const bool seen = std::any_of(unique.begin(), unique.end(),
                                  [&](const std::string& existing) { return Lower(existing) == low; });
    if (!seen) unique.push_back(*norm);
  }
  return unique.size() == 1 ? std::optional<std::string>(unique.front()) : std::nullopt;
}

}  // namespace

bool ParseEAInstallerMetadata(std::string_view bytes, EAInstallerMetadata* out, std::string* reason) {
  if (!out) return Fail(reason, "missing output");
  if (bytes.empty() || bytes.size() > kMaxInstallerXmlBytes)
    return Fail(reason, "installerdata.xml is empty or too large");
  // UTF-16 (Bejeweled 3, Dead Space 2) or UTF-8, read as UTF-8.
  std::string utf8;
  if (!ea::text::ToUtf8(bytes, &utf8)) return Fail(reason, "installerdata.xml is not valid UTF-16");
  const std::string_view xml = utf8;

  bool saw_root = false;
  std::string title, en_title, version, executable;
  std::vector<std::string> content_ids;
  std::vector<LauncherEntry> launchers;
  bool in_launcher = false;
  LauncherEntry current_launcher;
  std::vector<std::string> tag_stack;
  std::string current_tag;
  std::string current_locale;
  std::string text;

  std::size_t i = 0;
  while (i < xml.size()) {
    const auto lt = xml.find('<', i);
    if (lt == std::string_view::npos) break;
    if (lt > i && !tag_stack.empty()) text.append(xml.substr(i, lt - i));

    if (xml.substr(lt, 4) == "<!--") {
      const auto end = xml.find("-->", lt + 4);
      if (end == std::string_view::npos) return Fail(reason, "unterminated XML comment");
      i = end + 3;
      continue;
    }
    if (xml.substr(lt, 9) == "<![CDATA[") {
      const auto end = xml.find("]]>", lt + 9);
      if (end == std::string_view::npos) return Fail(reason, "unterminated CDATA");
      if (!tag_stack.empty()) text.append(xml.substr(lt + 9, end - (lt + 9)));
      i = end + 3;
      continue;
    }
    if (xml.substr(lt, 2) == "<?" || xml.substr(lt, 2) == "<!") {
      const auto end = xml.find('>', lt + 2);
      if (end == std::string_view::npos) return Fail(reason, "unterminated XML declaration");
      i = end + 1;
      continue;
    }

    const auto gt = xml.find('>', lt + 1);
    if (gt == std::string_view::npos) return Fail(reason, "unterminated XML tag");
    std::string tag = Trim(xml.substr(lt + 1, gt - lt - 1));
    i = gt + 1;
    if (tag.empty()) return Fail(reason, "empty XML tag");

    if (tag.front() == '/') {
      const std::string close_name = Lower(Trim(std::string_view(tag).substr(1)));
      if (tag_stack.empty() || tag_stack.back() != close_name)
        return Fail(reason, "mismatched closing tag </" + close_name + ">");
      const std::string value = Trim(UnescapeXml(text));
      if (close_name == "contentid" && !value.empty()) {
        if (std::find(content_ids.begin(), content_ids.end(), value) == content_ids.end())
          content_ids.push_back(value);
      } else if (close_name == "gametitle" && !value.empty()) {
        if (title.empty()) title = value;
        if (Lower(current_locale) == "en_us" && en_title.empty()) en_title = value;
      } else if (close_name == "gameversion" && !value.empty()) {
        version = value;
      } else if ((close_name == "gameexecutable" || close_name == "executablepath" || close_name == "executable") &&
                 !value.empty()) {
        executable = value;
      } else if (close_name == "filepath" && in_launcher && !value.empty()) {
        current_launcher.file_path = value;
      } else if (close_name == "trial" && in_launcher) {
        current_launcher.trial = (value == "1" || Lower(value) == "true");
      } else if (close_name == "launcher" && in_launcher) {
        if (!current_launcher.file_path.empty()) launchers.push_back(current_launcher);
        in_launcher = false;
        current_launcher = {};
      }
      tag_stack.pop_back();
      current_tag.clear();
      current_locale.clear();
      text.clear();
      continue;
    }

    const bool self_closing = tag.back() == '/';
    if (self_closing) tag.pop_back();

    const auto sp = tag.find_first_of(" \t\r\n");
    const std::string name = Lower(tag.substr(0, sp));
    std::map<std::string, std::string> attrs;
    std::size_t p = sp;
    while (p != std::string::npos && p < tag.size()) {
      const auto eq = tag.find('=', p);
      if (eq == std::string::npos) break;
      const std::string k = Lower(Trim(std::string_view(tag).substr(p, eq - p)));
      const auto q1 = tag.find_first_of("\"'", eq + 1);
      if (q1 == std::string::npos) break;
      const auto q2 = tag.find(tag[q1], q1 + 1);
      if (q2 == std::string::npos) return Fail(reason, "unterminated attribute quote");
      attrs[k] = UnescapeXml(std::string_view(tag).substr(q1 + 1, q2 - q1 - 1));
      p = q2 + 1;
    }

    saw_root = true;
    if (name == "gameversion") {
      if (const auto it = attrs.find("version"); it != attrs.end() && !it->second.empty()) version = it->second;
    }
    if (executable.empty() && name.find("executable") != std::string::npos) {
      for (const char* key : {"path", "executable", "file"}) {
        if (const auto it = attrs.find(key); it != attrs.end() && !it->second.empty()) {
          executable = it->second;
          break;
        }
      }
    }
    if (!self_closing) {
      tag_stack.push_back(name);
      current_tag = name;
      current_locale = attrs.count("locale") ? attrs["locale"] : "";
      text.clear();
      if (name == "launcher") {
        in_launcher = true;
        current_launcher = {};
      }
    }
  }

  if (!saw_root || !tag_stack.empty()) return Fail(reason, "malformed installerdata.xml");
  if (content_ids.empty()) return Fail(reason, "installerdata.xml lists no content IDs");

  EAInstallerMetadata result;
  result.title = !en_title.empty() ? en_title : title;
  result.version = version.empty() ? "1.0.0.0" : version;
  result.content_ids = std::move(content_ids);
  result.executable_relative_path = NormalizeExecutable(executable);
  if (!result.executable_relative_path) result.executable_relative_path = PickLauncherExecutable(launchers);
  *out = std::move(result);
  return true;
}

bool HasEAInstallerData(const std::string& install_root) {
  const auto installer_dir = FindNoCase(ListDir(install_root).folders, "__installer");
  return installer_dir && FindNoCase(ListDir(install_root + "/" + *installer_dir).files, "installerdata.xml");
}

bool LoadEAInstallerMetadata(const std::string& install_root, EAInstallerMetadata* out, std::string* reason) {
  struct stat st {};
  if (::lstat(install_root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
    return Fail(reason, "game install folder is missing");
  const auto root = ListDir(install_root);
  const auto installer_dir = FindNoCase(root.folders, "__installer");
  if (!installer_dir) return Fail(reason, "__Installer folder is missing");
  const std::string sub = install_root + "/" + *installer_dir;
  const auto xml_name = FindNoCase(ListDir(sub).files, "installerdata.xml");
  if (!xml_name) return Fail(reason, "__Installer/installerdata.xml is missing");
  const std::string path = sub + "/" + *xml_name;
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return Fail(reason, "could not open installerdata.xml");
  std::string bytes;
  char buf[8192];
  for (;;) {
    ssize_t got;
    do got = ::read(fd, buf, sizeof buf);
    while (got < 0 && errno == EINTR);
    if (got < 0) {
      ::close(fd);
      return Fail(reason, "could not read installerdata.xml");
    }
    if (got == 0) break;
    if (bytes.size() + static_cast<std::size_t>(got) > kMaxInstallerXmlBytes) {
      ::close(fd);
      return Fail(reason, "installerdata.xml is too large");
    }
    bytes.append(buf, static_cast<std::size_t>(got));
  }
  ::close(fd);
  return ParseEAInstallerMetadata(bytes, out, reason);
}

bool ResolveEAExecutable(const EAInstallerMetadata& metadata, const std::string& install_root,
                         std::string* executable, std::string* reason) {
  if (!executable) return Fail(reason, "missing output");
  struct stat st {};
  if (::lstat(install_root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
    return Fail(reason, "game install folder is missing");

  if (metadata.executable_relative_path) {
    const auto norm = NormalizeExecutable(*metadata.executable_relative_path);
    if (!norm) return Fail(reason, "EA metadata executable path is unsafe");
    std::string actual;
    const auto status = ResolveExistingRegular(install_root, *norm, &actual);
    if (status == LookupStatus::kOk) {
      *executable = std::move(actual);
      return true;
    }
    return Fail(reason, status == LookupStatus::kUnsafe ? "EA metadata executable path is unsafe"
                                                        : "EA metadata executable is missing");
  }

  std::vector<std::string> candidates;
  CollectExecutables(install_root, "", 0, &candidates);
  if (candidates.empty()) return Fail(reason, "no executable found in game folder");
  if (candidates.size() == 1) {
    *executable = candidates.front();
    return true;
  }

  std::vector<std::string> root_games;
  for (const auto& candidate : candidates) {
    if (candidate.find('/') == std::string::npos && !IsToolExecutable(candidate))
      root_games.push_back(candidate);
  }
  if (root_games.size() == 1) {
    *executable = root_games.front();
    return true;
  }
  return Fail(reason, "EA game executable is ambiguous");
}

}  // namespace playden::runtime
