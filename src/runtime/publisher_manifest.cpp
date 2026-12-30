#include "runtime/publisher_manifest.h"

#include "library/store.h"
#include "steam/backend/json.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <iterator>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

namespace json = steam::json;
using json::Value;

constexpr std::size_t kMaxPathBytes = 512;
constexpr std::size_t kMaxFiles = 64;
constexpr std::size_t kMaxFieldNames = 16;
constexpr std::size_t kMaxBlobLimit = 64 * 1024;
constexpr std::size_t kMaxTitleVars = 16;
constexpr std::size_t kMaxTitleVarBytes = 256;

bool Fail(std::string* reason, std::string text) {
  if (reason) *reason = "stage.json: " + std::move(text);
  return false;
}

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
  return text;
}

bool HasControl(std::string_view text) {
  return std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

// The publisher pack's path rules (publisher_pack.cpp SafeArchivePath): relative, '/' separators,
// no drive, backslash, control characters, or empty, "." and ".." parts. Hidden parts are allowed:
// the manifest itself is the list of the ones a publisher needs.
bool StagePath(std::string_view path) {
  if (path.empty() || path.size() > kMaxPathBytes || path.front() == '/' || HasControl(path)) return false;
  if (path.find(':') != std::string_view::npos || path.find('\\') != std::string_view::npos) return false;
  std::size_t begin = 0;
  for (;;) {
    const auto end = path.find('/', begin);
    const auto part = path.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin);
    if (part.empty() || part == "." || part == "..") return false;
    if (end == std::string_view::npos) return true;
    begin = end + 1;
  }
}

bool UniqueKeys(const Value& object) {
  std::set<std::string_view> keys;
  for (const auto& entry : object.object())
    if (!keys.insert(entry.first).second) return false;
  return true;
}

// An object member that must be an object without repeated keys (nullptr when absent).
bool Object(const Value& parent, const char* key, bool required, const Value** out, const std::string& where,
            std::string* reason) {
  *out = parent.Find(key);
  if (!*out) return !required || Fail(reason, where + key + " is missing");
  if (!(*out)->is_object() || !UniqueKeys(**out)) return Fail(reason, where + key + " must be an object");
  return true;
}

bool String(const Value& parent, const char* key, bool required, std::string* out, const std::string& where,
            std::string* reason) {
  const auto* value = parent.Find(key);
  if (!value) return !required || Fail(reason, where + key + " is missing");
  if (!value->is_string()) return Fail(reason, where + key + " must be a string");
  *out = value->text();
  return true;
}

bool Path(const Value& parent, const char* key, bool required, std::string* out, const std::string& where,
          std::string* reason) {
  if (!String(parent, key, required, out, where, reason)) return false;
  if (parent.Find(key) && !StagePath(*out)) return Fail(reason, where + key + " is not a safe relative path");
  return true;
}

bool Size(const Value& parent, const char* key, std::size_t* out, const std::string& where, std::string* reason) {
  const auto* value = parent.Find(key);
  if (!value) return Fail(reason, where + key + " is missing");
  const auto number = value->AsUint64();
  if (!number || *number > kMaxBlobLimit) return Fail(reason, where + key + " must be a whole number up to 65536");
  *out = static_cast<std::size_t>(*number);
  return true;
}

bool Names(const Value& parent, const char* key, std::size_t minimum, std::vector<std::string>* out,
           const std::string& where, std::string* reason) {
  const auto* value = parent.Find(key);
  if (!value) return Fail(reason, where + key + " is missing");
  if (!value->is_array() || value->array().size() < minimum || value->array().size() > kMaxFieldNames)
    return Fail(reason, where + key + " must be a list of 1 to 16 names");
  for (const auto& name : value->array()) {
    if (!name.is_string() || name.text().empty() || HasControl(name.text()))
      return Fail(reason, where + key + " must hold non-empty names");
    out->push_back(name.text());
  }
  return true;
}

bool Arch(const Value& parent, const char* key, std::optional<StageArch>* out, bool required,
          const std::string& where, std::string* reason) {
  std::string text;
  if (!String(parent, key, required, &text, where, reason)) return false;
  if (!parent.Find(key)) return true;
  if (text == "x86") *out = StageArch::kX86;
  else if (text == "x64") *out = StageArch::kX64;
  else return Fail(reason, where + key + " must be x86 or x64");
  return true;
}

bool ParseAccount(const Value& root, PublisherAccountSpec* account, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "account", false, &object, "", reason)) return false;
  if (!object) return true;  // a publisher without sign-in
  const std::string at = "account.";
  if (!String(*object, "name", true, &account->name, at, reason)) return false;
  if (account->name.empty() || HasControl(account->name)) return Fail(reason, "account.name must be a name");
  if (!Names(*object, "display_fields", 0, &account->display_fields, at, reason) ||
      !Names(*object, "stage_fields", 1, &account->stage_fields, at, reason) ||
      (object->Find("stage_extra_fields") &&
       !Names(*object, "stage_extra_fields", 1, &account->stage_extra_fields, at, reason)) ||
      !Size(*object, "max_bytes", &account->max_bytes, at, reason))
    return false;
  const Value* pattern = nullptr;
  if (!Object(*object, "stage_pattern", true, &pattern, at, reason)) return false;
  std::string charset;
  const std::string pattern_at = "account.stage_pattern.";
  if (!String(*pattern, "charset", true, &charset, pattern_at, reason)) return false;
  if (charset == "base64") account->stage_charset = StageCharset::kBase64;
  else if (charset == "token") account->stage_charset = StageCharset::kToken;
  else return Fail(reason, "account.stage_pattern.charset must be base64 or token");
  if (!Size(*pattern, "min", &account->stage_min, pattern_at, reason) ||
      !Size(*pattern, "max", &account->stage_max, pattern_at, reason))
    return false;
  if (account->stage_min == 0 || account->stage_max < account->stage_min)
    return Fail(reason, "account.stage_pattern needs 1 <= min <= max");
  if (account->max_bytes == 0 || account->stage_max > account->max_bytes)
    return Fail(reason, "account.max_bytes must hold the longest stage value");
  return true;
}

bool ParseRuntime(const Value& root, std::optional<PublisherRuntimeSpec>* runtime, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "runtime", false, &object, "", reason)) return false;
  if (!object) return true;
  PublisherRuntimeSpec spec;
  const std::string at = "runtime.";
  if (!String(*object, "label", true, &spec.label, at, reason)) return false;
  if (spec.label.empty() || HasControl(spec.label)) return Fail(reason, "runtime.label must be a name");
  std::vector<std::string> installers;
  if (!Names(*object, "installers", 1, &installers, at, reason)) return false;
  for (const auto& path : installers)
    if (!StagePath(path)) return Fail(reason, "runtime.installers holds an unsafe path: " + path);
  spec.installers = std::move(installers);
  if (!Path(*object, "version_file", true, &spec.version_file, at, reason)) return false;
  const Value* folders = nullptr;
  if (!Object(*object, "folders", true, &folders, at, reason)) return false;
  if (folders->object().empty()) return Fail(reason, "runtime.folders is empty");
  for (const auto& [from, to] : folders->object()) {
    if (!StagePath(from) || from.find('/') != std::string::npos)
      return Fail(reason, "runtime.folders keys must be single folder names: " + from);
    if (!to.is_string() || !StagePath(to.text()))
      return Fail(reason, "runtime.folders." + from + " is not a safe relative path");
    spec.folders[from] = to.text();
  }
  const Value* depot = nullptr;
  if (!Object(*object, "steam_depot", false, &depot, at, reason)) return false;
  if (depot) {
    // Unknown keys here are ignored on purpose, unlike the rest of the manifest: a later pack may add to the pin
    // (another file, a branch) and this build still uses what it knows, or the game's own installer.
    const std::string dep_at = "runtime.steam_depot.";
    PublisherRuntimeDepotPin pin;
    const auto* depot_id = depot->Find("depot_id");
    const auto id_num = depot_id ? depot_id->AsUint64() : std::nullopt;
    if (!id_num || *id_num == 0 || *id_num > UINT32_MAX)
      return Fail(reason, dep_at + "depot_id must be a positive 32-bit integer");
    pin.depot_id = static_cast<std::uint32_t>(*id_num);
    std::string manifest_text;
    if (!String(*depot, "manifest_id", true, &manifest_text, dep_at, reason)) return false;
    if (manifest_text.empty() || manifest_text.size() > 20 ||
        !std::all_of(manifest_text.begin(), manifest_text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
      return Fail(reason, dep_at + "manifest_id must be a decimal integer string");
    char* end = nullptr;
    errno = 0;
    const unsigned long long manifest_num = std::strtoull(manifest_text.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || manifest_num == 0)
      return Fail(reason, dep_at + "manifest_id must be a positive 64-bit integer");
    pin.manifest_id = static_cast<std::uint64_t>(manifest_num);
    if (!Path(*depot, "file", true, &pin.file, dep_at, reason)) return false;
    if (!String(*depot, "sha256", true, &pin.sha256, dep_at, reason)) return false;
    if (pin.sha256.size() != 64 || !std::all_of(pin.sha256.begin(), pin.sha256.end(), [](unsigned char c) {
          return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }))
      return Fail(reason, dep_at + "sha256 must be 64 lowercase hex characters");
    if (!String(*depot, "version", true, &pin.version, dep_at, reason)) return false;
    if (pin.version.empty() || pin.version.size() > 32 ||
        !std::all_of(pin.version.begin(), pin.version.end(),
                     [](unsigned char c) { return (c >= '0' && c <= '9') || c == '.'; }) ||
        pin.version.front() == '.' || pin.version.back() == '.' || pin.version.find("..") != std::string::npos)
      return Fail(reason, dep_at + "version must be a dotted numeric version");
    spec.steam_depot = std::move(pin);
  }
  *runtime = std::move(spec);
  return true;
}

// One title object. A default title (default_title) has no arch or program: Playden starts the program it would
// start anyway, and the program's own PE header gives the architecture; its program_args go on that program's command
// line.
bool ValidDllOverrides(std::string_view value) {
  if (value.empty() || value.size() > 256) return false;
  std::size_t start = 0;
  while (start <= value.size()) {
    const auto end = std::min(value.find(';', start), value.size());
    const auto entry = value.substr(start, end - start);
    const auto equals = entry.find('=');
    if (equals == std::string_view::npos || equals == 0) return false;
    const auto names = entry.substr(0, equals);
    const auto mode = entry.substr(equals + 1);
    if (names.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789,._*-") !=
            std::string_view::npos ||
        names.front() == ',' || names.back() == ',' || names.find(",,") != std::string_view::npos)
      return false;
    if (!(mode.empty() || mode == "n" || mode == "b" || mode == "d" || mode == "n,b" || mode == "b,n")) return false;
    start = end + 1;
  }
  return true;
}

bool ParseDllOverrides(const Value& root, std::vector<PublisherDllOverride>* out, std::string* reason) {
  const auto* list = root.Find("dll_overrides");
  if (!list) return true;
  if (!list->is_array() || list->array().size() > kMaxFieldNames)
    return Fail(reason, "dll_overrides must be a list of up to 16 entries");
  for (std::size_t i = 0; i < list->array().size(); ++i) {
    const auto& entry = list->array()[i];
    const std::string at = "dll_overrides[" + std::to_string(i) + "].";
    if (!entry.is_object() || !UniqueKeys(entry))
      return Fail(reason, "dll_overrides[" + std::to_string(i) + "] must be an object");
    for (const auto& kv : entry.object())
      if (kv.first != "value" && kv.first != "arch") return Fail(reason, "unknown key " + at + kv.first);
    PublisherDllOverride item;
    if (!String(entry, "value", true, &item.value, at, reason) ||
        !Arch(entry, "arch", &item.arch, false, at, reason))
      return false;
    if (!ValidDllOverrides(item.value)) return Fail(reason, at + "value is not a valid DLL override list");
    out->push_back(std::move(item));
  }
  return true;
}

bool ParseTitle(const Value& value, const std::string& at, bool default_title, PublisherTitleSpec* out,
                std::string* reason) {
  std::optional<StageArch> arch;
  PublisherTitleSpec title;
  if (default_title) {
    if (value.Find("arch") || value.Find("program"))
      return Fail(reason, at + "arch and program come from the game's own program");
  } else if (!Arch(value, "arch", &arch, true, at, reason)) {
    return false;
  }
  if (!String(value, "args", true, &title.args, at, reason)) return false;
  if (HasControl(title.args)) return Fail(reason, at + "args holds a control character");
  if (!default_title && !Path(value, "program", false, &title.program, at, reason)) return false;
  if (!String(value, "program_args", false, &title.program_args, at, reason)) return false;
  if (HasControl(title.program_args) || title.program_args.size() > kMaxTitleVarBytes)
    return Fail(reason, at + "program_args must be a single line of up to 256 bytes");
  if (!default_title && value.Find("program_args") && title.program.empty())
    return Fail(reason, at + "program_args needs program");
  if (const auto* status = value.Find("status")) {
    if (!status->is_string() || status->text() != "untested") return Fail(reason, at + "status must be \"untested\"");
    title.untested = true;
  }
  if (!String(value, "dll_overrides", false, &title.dll_overrides, at, reason)) return false;
  if (!title.dll_overrides.empty() && !ValidDllOverrides(title.dll_overrides))
    return Fail(reason, at + "dll_overrides is not a valid DLL override list");
  const Value* vars = nullptr;
  if (!Object(value, "vars", false, &vars, at, reason)) return false;
  if (vars) {
    if (vars->object().size() > kMaxTitleVars) return Fail(reason, at + "vars holds more than 16 values");
    for (const auto& [key, text] : vars->object()) {
      const bool name = !key.empty() && key.size() <= 32 && key != "args" &&
                        std::all_of(key.begin(), key.end(),
                                    [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
      if (!name) return Fail(reason, at + "vars keys must be 1 to 32 of a-z, 0-9 and _ (not args): " + key);
      if (!text.is_string() || text.text().size() > kMaxTitleVarBytes || HasControl(text.text()))
        return Fail(reason, at + "vars." + key + " must be a single-line string of up to 256 bytes");
      title.vars[key] = text.text();
    }
  }
  title.arch = arch.value_or(StageArch::kX86);
  *out = std::move(title);
  return true;
}

bool ParseTitles(const Value& root, std::map<std::string, PublisherTitleSpec>* titles,
                 std::optional<PublisherTitleSpec>* default_title, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "titles", true, &object, "", reason)) return false;
  for (const auto& [id, value] : object->object()) {
    const bool digits = !id.empty() && id.size() <= 10 && id[0] != '0' &&
                        std::all_of(id.begin(), id.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
                        std::stoull(id) <= 0xffffffffull;  // Playden's runtime numbers are 32-bit
    if (!digits) return Fail(reason, "titles keys must be Steam app ids: " + id);
    if (!value.is_object() || !UniqueKeys(value)) return Fail(reason, "titles." + id + " must be an object");
    PublisherTitleSpec title;
    if (!ParseTitle(value, "titles." + id + ".", false, &title, reason)) return false;
    (*titles)[id] = std::move(title);
  }
  const Value* fallback = nullptr;
  if (!Object(root, "default_title", false, &fallback, "", reason)) return false;
  if (fallback) {
    PublisherTitleSpec title;
    if (!ParseTitle(*fallback, "default_title.", true, &title, reason)) return false;
    *default_title = std::move(title);
  }
  return true;
}

bool ParseFiles(const Value& root, std::vector<PublisherStageFile>* files, std::string* reason) {
  const auto* value = root.Find("files");
  if (!value) return Fail(reason, "files is missing");
  if (!value->is_array() || value->array().size() > kMaxFiles) return Fail(reason, "files must be a list of up to 64 entries");
  for (std::size_t index = 0; index < value->array().size(); ++index) {
    const auto& entry = value->array()[index];
    const std::string at = "files[" + std::to_string(index) + "].";
    if (!entry.is_object() || !UniqueKeys(entry)) return Fail(reason, "files[" + std::to_string(index) + "] must be an object");
    PublisherStageFile file;
    std::string text;
    if (entry.Find("source")) {
      file.source.emplace();
      if (!Path(entry, "source", true, &*file.source, at, reason)) return false;
    }
    if (entry.Find("text")) {
      if (!String(entry, "text", true, &text, at, reason)) return false;
      file.text = std::move(text);
    }
    if (entry.Find("vendor")) {
      file.vendor.emplace();
      if (!String(entry, "vendor", true, &*file.vendor, at, reason)) return false;
    }
    if (file.source.has_value() + file.text.has_value() + file.vendor.has_value() != 1)
      return Fail(reason, at + "needs exactly one of source, text and vendor");
    if (!Path(entry, "target", true, &file.target, at, reason) ||
        !Path(entry, "keep_original", false, &file.keep_original, at, reason) ||
        !Arch(entry, "arch", &file.arch, false, at, reason))
      return false;
    files->push_back(std::move(file));
  }
  return true;
}

// Replaces ${title.args}, ${title.<key>}, ${app}, ${locale} and ${runtime} in one line.
bool ExpandLine(const std::string& line, const std::string& args, const std::map<std::string, std::string>& vars,
                const std::string& runtime, bool has_runtime, const std::string& app, const std::string& locale,
                std::string* out, std::string* reason) {
  out->clear();
  std::size_t at = 0;
  for (;;) {
    const auto open = line.find("${", at);
    out->append(line, at, open == std::string::npos ? std::string::npos : open - at);
    if (open == std::string::npos) return true;
    const auto close = line.find('}', open + 2);
    if (close == std::string::npos) return Fail(reason, "ini line has an unfinished variable: " + line);
    const auto name = line.substr(open + 2, close - open - 2);
    const auto var = name.rfind("title.", 0) == 0 ? vars.find(name.substr(6)) : vars.end();
    if (name == "title.args") {
      out->append(args);
    } else if (var != vars.end()) {
      out->append(var->second);
    } else if (name == "app") {
      out->append(app);
    } else if (name == "locale") {
      out->append(locale);
    } else if (name == "runtime") {
      if (!has_runtime) return Fail(reason, "ini uses ${runtime} without a runtime");
      out->append(runtime);
    } else {
      return Fail(reason, "ini uses an unknown variable: ${" + name + "}");
    }
    at = close + 1;
  }
}

bool ParseIni(const Value& root, const PublisherStageManifest& manifest, std::optional<PublisherStageIni>* ini,
              std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "ini", false, &object, "", reason)) return false;
  if (!object) return true;
  PublisherStageIni spec;
  if (!Path(*object, "target", true, &spec.target, "ini.", reason)) return false;
  const auto* lines = object->Find("lines");
  if (!lines || !lines->is_array()) return Fail(reason, "ini.lines must be a list");
  // A ${title.<key>} every title defines (the default title too), so no title meets an unknown variable.
  std::vector<const PublisherTitleSpec*> every;
  for (const auto& [id, title] : manifest.titles) every.push_back(&title);
  if (manifest.default_title) every.push_back(&*manifest.default_title);
  std::map<std::string, std::string> shared;
  for (std::size_t index = 0; index < every.size(); ++index) {
    if (index == 0) {
      shared = every[index]->vars;
      continue;
    }
    for (auto key = shared.begin(); key != shared.end();)
      key = every[index]->vars.count(key->first) ? std::next(key) : shared.erase(key);
  }
  for (const auto& line : lines->array()) {
    if (!line.is_string() || HasControl(line.text())) return Fail(reason, "ini.lines must hold single-line strings");
    std::string expanded;
    if (!ExpandLine(line.text(), "", shared, "", manifest.runtime.has_value(), "", "", &expanded, reason)) {
      if (reason && line.text().find("${title.") != std::string::npos) *reason += " (a ${title.<key>} needs the key in every title's vars)";
      return false;
    }
    spec.lines.push_back(line.text());
  }
  *ini = std::move(spec);
  return true;
}

bool ParseStatus(const Value& root, std::optional<PublisherStatusSpec>* status, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "status", false, &object, "", reason)) return false;
  if (!object) return true;
  PublisherStatusSpec spec;
  if (!Path(*object, "file", true, &spec.file, "status.", reason) ||
      !String(*object, "expired", true, &spec.expired, "status.", reason) ||
      !String(*object, "missing", false, &spec.missing, "status.", reason) ||
      !String(*object, "refused", false, &spec.refused, "status.", reason) ||
      !Path(*object, "detail", false, &spec.detail, "status.", reason))
    return false;
  const auto trimmed_line = [](const std::string& value) {
    return !value.empty() && !HasControl(value) && value.front() != ' ' && value.back() != ' ';
  };
  if (!trimmed_line(spec.expired)) return Fail(reason, "status.expired must be a single trimmed line");
  if (object->Find("missing") && !trimmed_line(spec.missing))
    return Fail(reason, "status.missing must be a single trimmed line");
  if (spec.missing == spec.expired) return Fail(reason, "status.missing must differ from status.expired");
  if (object->Find("refused") && !trimmed_line(spec.refused))
    return Fail(reason, "status.refused must be a single trimmed line");
  if (!spec.refused.empty() && (spec.refused == spec.expired || spec.refused == spec.missing))
    return Fail(reason, "status.refused must differ from status.expired and status.missing");
  if (!spec.detail.empty() && spec.detail == spec.file) return Fail(reason, "status.detail must differ from status.file");
  *status = std::move(spec);
  return true;
}

// A credential field: "Name" or "Object.Name", each part [A-Za-z0-9_] (1-64 characters).
bool BlobField(std::string_view field) {
  const auto part = [](std::string_view text) {
    return !text.empty() && text.size() <= 64 &&
           std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
  };
  const auto dot = field.find('.');
  if (dot == std::string_view::npos) return part(field);
  return part(field.substr(0, dot)) && part(field.substr(dot + 1));
}

// An HTTP header or cookie name: a token (RFC 9110), 1-64 characters.
bool TokenName(std::string_view name) {
  static constexpr std::string_view kExtra = "!#$%&'*+-.^_`|~";
  return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return std::isalnum(c) || kExtra.find(static_cast<char>(c)) != std::string_view::npos;
  });
}

bool ParseRefresh(const Value& root, const PublisherAccountSpec& account, std::optional<PublisherRefreshSpec>* refresh,
                  std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "refresh", false, &object, "", reason)) return false;
  if (!object) return true;
  static const std::set<std::string_view> kKeys = {"url",         "headers",       "header_fields", "cookies",
                                                   "form",        "form_fields",   "json_body",     "fields",
                                                   "ok_field",    "expired_statuses", "every_hours",
                                                   "before_launch_minutes"};
  for (const auto& entry : object->object())
    if (!kKeys.count(entry.first)) return Fail(reason, "refresh." + entry.first + " is not a refresh setting");
  PublisherRefreshSpec spec;
  if (!String(*object, "url", true, &spec.url, "refresh.", reason)) return false;
  if (spec.url.size() > 2048 || spec.url.rfind("https://", 0) != 0 || spec.url.size() == 8 || HasControl(spec.url) ||
      spec.url.find(' ') != std::string::npos)
    return Fail(reason, "refresh.url must be an https:// address without spaces");

  std::set<std::string> header_keys;
  const Value* headers = nullptr;
  if (!Object(*object, "headers", false, &headers, "refresh.", reason)) return false;
  if (headers) {
    if (headers->object().size() > kMaxFieldNames) return Fail(reason, "refresh.headers holds more than 16 headers");
    for (const auto& [name, value] : headers->object()) {
      const auto lower = Lower(name);
      if (!TokenName(name) || lower == "cookie" || lower == "host" || lower == "content-length")
        return Fail(reason, "refresh.headers can't hold " + name);
      if (!value.is_string() || value.text().size() > 1024 || HasControl(value.text()))
        return Fail(reason, "refresh.headers." + name + " must be a single line");
      header_keys.insert(lower);
      spec.headers.emplace_back(name, value.text());
    }
  }

  const Value* header_fields = nullptr;
  if (!Object(*object, "header_fields", false, &header_fields, "refresh.", reason)) return false;
  if (header_fields) {
    if (header_fields->object().size() > kMaxFieldNames)
      return Fail(reason, "refresh.header_fields holds more than 16 headers");
    for (const auto& [name, value] : header_fields->object()) {
      const auto lower = Lower(name);
      if (!TokenName(name) || lower == "cookie" || lower == "host" || lower == "content-length")
        return Fail(reason, "refresh.header_fields can't hold " + name);
      if (header_keys.count(lower))
        return Fail(reason, "refresh.header_fields duplicates refresh.headers." + name);
      const std::string hf_at = "refresh.header_fields." + name + ".";
      if (!value.is_object() || !UniqueKeys(value))
        return Fail(reason, "refresh.header_fields." + name + " must be an object");
      for (const auto& kv : value.object())
        if (kv.first != "field" && kv.first != "prefix") return Fail(reason, "unknown key " + hf_at + kv.first);
      PublisherHeaderField hf;
      hf.header = name;
      if (!String(value, "field", true, &hf.field, hf_at, reason) ||
          !String(value, "prefix", false, &hf.prefix, hf_at, reason))
        return false;
      if (!BlobField(hf.field))
        return Fail(reason, hf_at + "field must name a sign-in field (Name or Object.Name)");
      if (hf.prefix.size() > 128 || HasControl(hf.prefix))
        return Fail(reason, hf_at + "prefix must be a single line of up to 128 bytes");
      header_keys.insert(lower);
      spec.header_fields.push_back(std::move(hf));
    }
  }

  const Value* cookies = nullptr;
  if (!Object(*object, "cookies", false, &cookies, "refresh.", reason)) return false;
  if (cookies) {
    if (cookies->object().size() > kMaxFieldNames) return Fail(reason, "refresh.cookies holds more than 16 cookies");
    for (const auto& [name, field] : cookies->object()) {
      if (!TokenName(name)) return Fail(reason, "refresh.cookies has a cookie name the runtime refuses: " + name);
      if (!field.is_string() || !BlobField(field.text()))
        return Fail(reason, "refresh.cookies." + name + " must name a sign-in field (Name or Object.Name)");
      spec.cookies.emplace_back(name, field.text());
    }
  }

  std::set<std::string> form_keys;
  const Value* form = nullptr;
  if (!Object(*object, "form", false, &form, "refresh.", reason)) return false;
  if (form) {
    if (form->object().size() > kMaxFieldNames) return Fail(reason, "refresh.form holds more than 16 parameters");
    for (const auto& [name, value] : form->object()) {
      if (!TokenName(name)) return Fail(reason, "refresh.form has a parameter name the runtime refuses: " + name);
      if (!value.is_string() || value.text().size() > 1024 || HasControl(value.text()))
        return Fail(reason, "refresh.form." + name + " must be a single line");
      form_keys.insert(name);
      spec.form.emplace_back(name, value.text());
    }
  }

  const Value* form_fields = nullptr;
  if (!Object(*object, "form_fields", false, &form_fields, "refresh.", reason)) return false;
  if (form_fields) {
    if (form_fields->object().size() > kMaxFieldNames)
      return Fail(reason, "refresh.form_fields holds more than 16 parameters");
    for (const auto& [name, field] : form_fields->object()) {
      if (!TokenName(name))
        return Fail(reason, "refresh.form_fields has a parameter name the runtime refuses: " + name);
      if (form_keys.count(name)) return Fail(reason, "refresh.form_fields duplicates refresh.form." + name);
      if (!field.is_string() || !BlobField(field.text()))
        return Fail(reason, "refresh.form_fields." + name + " must name a sign-in field (Name or Object.Name)");
      spec.form_fields.emplace_back(name, field.text());
    }
  }

  if (!String(*object, "json_body", false, &spec.json_body, "refresh.", reason)) return false;
  if (object->Find("json_body")) {
    if (spec.json_body.empty() || spec.json_body.size() > 1024 || HasControl(spec.json_body))
      return Fail(reason, "refresh.json_body must be a non-empty single line of up to 1024 bytes");
    if (!spec.form.empty() || !spec.form_fields.empty())
      return Fail(reason, "refresh.json_body can't be combined with form or form_fields");
  }

  if (!Names(*object, "fields", 1, &spec.fields, "refresh.", reason)) return false;
  for (const auto& field : spec.fields)
    if (field.find('.') != std::string::npos || !BlobField(field))
      return Fail(reason, "refresh.fields must name top-level answer fields");
  // The credential Playden places comes from the answer, so it is checked like a sign-in.
  if (std::none_of(account.stage_fields.begin(), account.stage_fields.end(), [&](const std::string& stage) {
        return std::find(spec.fields.begin(), spec.fields.end(), stage) != spec.fields.end();
      }))
    return Fail(reason, "refresh.fields must hold one of account.stage_fields");

  if (!String(*object, "ok_field", false, &spec.ok_field, "refresh.", reason)) return false;
  if (object->Find("ok_field") && (spec.ok_field.find('.') != std::string::npos || !BlobField(spec.ok_field)))
    return Fail(reason, "refresh.ok_field must name a top-level answer field");

  const auto* statuses = object->Find("expired_statuses");
  if (!statuses || !statuses->is_array() || statuses->array().empty() || statuses->array().size() > kMaxFieldNames)
    return Fail(reason, "refresh.expired_statuses must be a list of 1 to 16 HTTP statuses");
  for (const auto& status : statuses->array()) {
    const auto code = status.AsUint64();
    if (!code || *code < 400 || *code > 599) return Fail(reason, "refresh.expired_statuses holds a status outside 400-599");
    spec.expired_statuses.push_back(static_cast<long>(*code));
  }

  const auto bounded = [&](const char* key, std::uint64_t low, std::uint64_t high, std::uint32_t* out, bool required) {
    const auto* value = object->Find(key);
    if (!value) return !required || Fail(reason, std::string("refresh.") + key + " is missing");
    const auto number = value->AsUint64();
    if (!number || *number < low || *number > high)
      return Fail(reason, std::string("refresh.") + key + " must be " + std::to_string(low) + "-" + std::to_string(high));
    *out = static_cast<std::uint32_t>(*number);
    return true;
  };
  if (!bounded("every_hours", 1, 168, &spec.every_hours, true) ||
      !bounded("before_launch_minutes", 0, 1440, &spec.before_launch_minutes, false))
    return false;
  *refresh = std::move(spec);
  return true;
}

bool HttpsUrl(const std::string& url) {
  return url.size() <= 2048 && url.rfind("https://", 0) == 0 && url.size() > 8 && !HasControl(url) &&
         url.find(' ') == std::string::npos;
}

// A required object of form parameters: up to 16 token names with single-line values of at most 1024 bytes.
bool FormPairs(const Value& parent, const char* key, const std::string& where,
               std::vector<std::pair<std::string, std::string>>* out, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(parent, key, true, &object, where, reason)) return false;
  if (object->object().size() > kMaxFieldNames) return Fail(reason, where + key + " holds more than 16 parameters");
  for (const auto& [name, value] : object->object()) {
    if (!TokenName(name)) return Fail(reason, where + key + " has a parameter name the runtime refuses: " + name);
    if (!value.is_string() || value.text().size() > 1024 || HasControl(value.text()))
      return Fail(reason, where + key + "." + name + " must be a single line");
    out->emplace_back(name, value.text());
  }
  return true;
}

bool ParseSignInDisplay(const Value& exchange, std::optional<PublisherSignInDisplaySpec>* display,
                        std::string* reason) {
  const Value* object = nullptr;
  const std::string at = "signin.exchange.display.";
  if (!Object(exchange, "display", false, &object, "signin.exchange.", reason)) return false;
  if (!object) return true;
  for (const auto& entry : object->object())
    if (entry.first != "url" && entry.first != "headers" && entry.first != "list" && entry.first != "where" &&
        entry.first != "field")
      return Fail(reason, "unknown key " + at + entry.first);
  PublisherSignInDisplaySpec spec;
  if (!String(*object, "url", true, &spec.url, at, reason)) return false;
  if (!HttpsUrl(spec.url)) return Fail(reason, at + "url must be an https:// address without spaces");
  const Value* headers = nullptr;
  if (!Object(*object, "headers", false, &headers, at, reason)) return false;
  if (headers) {
    if (headers->object().size() > kMaxFieldNames) return Fail(reason, at + "headers holds more than 16 headers");
    for (const auto& [name, value] : headers->object()) {
      const auto lower = Lower(name);
      if (!TokenName(name) || lower == "authorization" || lower == "cookie" || lower == "host" ||
          lower == "content-length")
        return Fail(reason, at + "headers can't hold " + name);
      if (!value.is_string() || value.text().size() > 1024 || HasControl(value.text()))
        return Fail(reason, at + "headers." + name + " must be a single line");
      spec.headers.emplace_back(name, value.text());
    }
  }
  if (!String(*object, "list", true, &spec.list, at, reason) || !String(*object, "field", true, &spec.field, at, reason))
    return false;
  if (!BlobField(spec.list)) return Fail(reason, at + "list must name an answer array (Name or Object.Name)");
  if (spec.field.find('.') != std::string::npos || !BlobField(spec.field))
    return Fail(reason, at + "field must name a member of the list's objects");
  const Value* where = nullptr;
  if (!Object(*object, "where", false, &where, at, reason)) return false;
  if (where) {
    if (where->object().size() != 1) return Fail(reason, at + "where must hold one member");
    const auto& [name, value] = where->object().front();
    if (name.find('.') != std::string::npos || !BlobField(name) || !value.is_string() || value.text().size() > 256 ||
        HasControl(value.text()))
      return Fail(reason, at + "where must map a member name to a single-line value");
    spec.where_field = name;
    spec.where_value = value.text();
  }
  *display = std::move(spec);
  return true;
}

bool ParseSignIn(const Value& root, const PublisherAccountSpec& account, PublisherStageManifest* result,
                 std::string* reason) {
  const Value* signin = nullptr;
  if (!Object(root, "signin", false, &signin, "", reason)) return false;
  if (!signin) return true;
  for (const auto& entry : signin->object())
    if (entry.first != "page" && entry.first != "exchange") return Fail(reason, "unknown key signin." + entry.first);
  if (!Path(*signin, "page", true, &result->signin_page, "signin.", reason)) return false;
  const Value* object = nullptr;
  if (!Object(*signin, "exchange", false, &object, "signin.", reason)) return false;
  if (!object) return true;
  const std::string at = "signin.exchange.";
  static const std::set<std::string_view> kKeys = {"token_field",    "auth_url",        "auth_form",
                                                   "token_url",      "token_form",      "token_header",
                                                   "token_prefix",   "token_headers",   "token_json_body",
                                                   "fields",         "display"};
  for (const auto& entry : object->object())
    if (!kKeys.count(entry.first)) return Fail(reason, "unknown key " + at + entry.first);
  PublisherSignInExchangeSpec spec;
  if (!String(*object, "token_field", true, &spec.token_field, at, reason)) return false;
  if (spec.token_field.find('.') != std::string::npos || !BlobField(spec.token_field))
    return Fail(reason, at + "token_field must name a top-level field");
  if (!String(*object, "token_url", true, &spec.token_url, at, reason)) return false;
  if (!HttpsUrl(spec.token_url))
    return Fail(reason, at + "token_url must be an https:// address without spaces");
  if (!String(*object, "token_header", false, &spec.token_header, at, reason)) return false;
  if (!spec.token_header.empty()) {
    const auto lower_hdr = Lower(spec.token_header);
    if (!TokenName(spec.token_header) || lower_hdr == "cookie" || lower_hdr == "host" || lower_hdr == "content-length")
      return Fail(reason, at + "token_header can't hold " + spec.token_header);
    if (object->Find("auth_url") || object->Find("auth_form") || object->Find("token_form"))
      return Fail(reason, at + "token_header can't be combined with auth_url, auth_form or token_form");
    const Value* headers = nullptr;
    if (!Object(*object, "token_headers", false, &headers, at, reason)) return false;
    if (headers) {
      if (headers->object().size() > kMaxFieldNames) return Fail(reason, at + "token_headers holds more than 16 headers");
      for (const auto& [name, value] : headers->object()) {
        const auto lower = Lower(name);
        if (!TokenName(name) || lower == "cookie" || lower == "host" || lower == "content-length" ||
            lower == lower_hdr)
          return Fail(reason, at + "token_headers can't hold " + name);
        if (!value.is_string() || value.text().size() > 1024 || HasControl(value.text()))
          return Fail(reason, at + "token_headers." + name + " must be a single line");
        spec.token_headers.emplace_back(name, value.text());
      }
    }
    if (!String(*object, "token_prefix", false, &spec.token_prefix, at, reason)) return false;
    if (spec.token_prefix.size() > 128 || HasControl(spec.token_prefix))
      return Fail(reason, at + "token_prefix must be a single line of up to 128 bytes");
    if (!String(*object, "token_json_body", false, &spec.token_json_body, at, reason)) return false;
    if (object->Find("token_json_body") &&
        (spec.token_json_body.empty() || spec.token_json_body.size() > 1024 || HasControl(spec.token_json_body)))
      return Fail(reason, at + "token_json_body must be a non-empty single line of up to 1024 bytes");
  } else {
    if (object->Find("token_headers") || object->Find("token_prefix") || object->Find("token_json_body"))
      return Fail(reason, at + "token_headers, token_prefix and token_json_body need token_header");
    if (!String(*object, "auth_url", true, &spec.auth_url, at, reason)) return false;
    if (!HttpsUrl(spec.auth_url))
      return Fail(reason, at + "auth_url and token_url must be https:// addresses without spaces");
    if (!FormPairs(*object, "auth_form", at, &spec.auth_form, reason) ||
        !FormPairs(*object, "token_form", at, &spec.token_form, reason))
      return false;
    // Playden adds these two itself.
    for (const auto& [name, value] : spec.auth_form)
      if (name == spec.token_field) return Fail(reason, at + "auth_form can't hold " + name);
    for (const auto& [name, value] : spec.token_form)
      if (name == "code") return Fail(reason, at + "token_form can't hold code");
  }
  if (!Names(*object, "fields", 1, &spec.fields, at, reason)) return false;
  for (const auto& field : spec.fields)
    if (field.find('.') != std::string::npos || !BlobField(field))
      return Fail(reason, at + "fields must name top-level answer fields");
  const auto holds_one_of = [&](const std::vector<std::string>& names) {
    return std::any_of(names.begin(), names.end(), [&](const std::string& name) {
      return std::find(spec.fields.begin(), spec.fields.end(), name) != spec.fields.end();
    });
  };
  // The sign-in it makes is placed and renewed like any other, and a paste holding a stage extra field skips it.
  if (!holds_one_of(account.stage_fields) || !holds_one_of(account.stage_extra_fields))
    return Fail(reason, at + "fields must hold one of account.stage_fields and one of account.stage_extra_fields");
  if (!ParseSignInDisplay(*object, &spec.display, reason)) return false;
  result->signin_exchange = std::move(spec);
  return true;
}

bool ParseHelper(const Value& root, std::optional<PublisherHelperSpec>* helper, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "helper", false, &object, "", reason)) return false;
  if (!object) return true;
  for (const auto& entry : object->object())
    if (entry.first != "program" && entry.first != "ready" && entry.first != "wait" && entry.first != "identity")
      return Fail(reason, "unknown key helper." + entry.first);
  PublisherHelperSpec spec;
  if (!Path(*object, "program", true, &spec.program, "helper.", reason) ||
      !Path(*object, "ready", true, &spec.ready, "helper.", reason))
    return false;
  const auto lower = Lower(spec.program);
  if (lower.size() < 5 || lower.compare(lower.size() - 4, 4, ".exe") != 0) return Fail(reason, "helper.program must be an .exe");
  for (const unsigned char c : spec.ready)
    if (!std::isalnum(c) && c != '.' && c != '-' && c != '_' && c != '/') return Fail(reason, "helper.ready holds a character the runtime refuses");
  if (const auto* wait = object->Find("wait")) {
    const auto seconds = wait->AsUint64();
    if (!seconds || *seconds < 1 || *seconds > 120) return Fail(reason, "helper.wait must be 1-120");
    spec.wait = static_cast<std::uint32_t>(*seconds);
  }
  if (const auto* identity = object->Find("identity")) {
    if (!identity->is_string() || identity->text() != "launcher") return Fail(reason, "helper.identity must be \"launcher\"");
    spec.identity = identity->text();
  }
  *helper = std::move(spec);
  return true;
}

// A registry value's text with ${title_folder} replaced; any other ${...} is an error.
bool ExpandRegistryText(const std::string& text, const std::string& title_folder, std::string* out, std::string* reason) {
  out->clear();
  std::size_t at = 0;
  for (;;) {
    const auto open = text.find("${", at);
    out->append(text, at, open == std::string::npos ? std::string::npos : open - at);
    if (open == std::string::npos) return true;
    const auto close = text.find('}', open + 2);
    if (close == std::string::npos || text.compare(open + 2, close - open - 2, "title_folder") != 0)
      return Fail(reason, "registry values may only use ${title_folder}: " + text);
    out->append(title_folder);
    at = close + 1;
  }
}

bool ParseRegistry(const Value& root, std::vector<PublisherRegistryValue>* registry, std::string* reason) {
  const auto* list = root.Find("registry");
  if (!list) return true;
  if (!list->is_array() || list->array().empty() || list->array().size() > kMaxFieldNames)
    return Fail(reason, "registry must be a list of 1 to 16 values");
  for (std::size_t index = 0; index < list->array().size(); ++index) {
    const auto& entry = list->array()[index];
    const std::string at = "registry[" + std::to_string(index) + "].";
    if (!entry.is_object() || !UniqueKeys(entry)) return Fail(reason, "registry[" + std::to_string(index) + "] must be an object");
    for (const auto& member : entry.object())
      if (member.first != "key" && member.first != "name" && member.first != "value")
        return Fail(reason, "unknown key " + at + member.first);
    PublisherRegistryValue value;
    if (!String(entry, "key", true, &value.key, at, reason) || !String(entry, "name", true, &value.name, at, reason) ||
        !String(entry, "value", true, &value.value, at, reason))
      return false;
    // Machine keys below Software only, each part named: "Software\\Publisher\\Launcher".
    bool parts = value.key.size() <= 256 && !HasControl(value.key) && value.key.find('/') == std::string::npos &&
                 Lower(value.key).rfind("software\\", 0) == 0 && value.key.back() != '\\';
    for (std::size_t i = 1; parts && i < value.key.size(); ++i)
      if (value.key[i] == '\\' && value.key[i - 1] == '\\') parts = false;
    if (!parts) return Fail(reason, at + "key must be a key below Software\\");
    if (value.name.empty() || value.name.size() > 64 || HasControl(value.name))
      return Fail(reason, at + "name must be a name of up to 64 bytes");
    std::string expanded;
    if (value.value.size() > 512 || HasControl(value.value)) return Fail(reason, at + "value must be a single line of up to 512 bytes");
    if (!ExpandRegistryText(value.value, "", &expanded, reason)) return false;
    registry->push_back(std::move(value));
  }
  return true;
}

bool Sha256Hex(std::string_view text) {
  return text.size() == 64 &&
         std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool ParseVendor(const Value& root, std::optional<PublisherVendorSpec>* vendor, std::string* reason) {
  const Value* object = nullptr;
  if (!Object(root, "vendor", false, &object, "", reason)) return false;
  if (!object) return true;
  for (const auto& entry : object->object())
    if (entry.first != "label" && entry.first != "url" && entry.first != "max_bytes" && entry.first != "format" &&
        entry.first != "files")
      return Fail(reason, "unknown key vendor." + entry.first);
  PublisherVendorSpec spec;
  std::string format;
  if (!String(*object, "label", true, &spec.label, "vendor.", reason) ||
      !String(*object, "url", true, &spec.url, "vendor.", reason) ||
      !String(*object, "format", true, &format, "vendor.", reason))
    return false;
  if (spec.label.empty() || HasControl(spec.label)) return Fail(reason, "vendor.label must be a name");
  if (spec.url.size() > 2048 || spec.url.rfind("https://", 0) != 0 || spec.url.size() == 8 || HasControl(spec.url) ||
      spec.url.find(' ') != std::string::npos)
    return Fail(reason, "vendor.url must be an https:// address without spaces");
  if (format != "nsis") return Fail(reason, "vendor.format must be nsis");
  const auto* max = object->Find("max_bytes");
  const auto bytes = max ? max->AsUint64() : std::nullopt;
  if (!bytes || *bytes == 0 || *bytes > (1ull << 30)) return Fail(reason, "vendor.max_bytes must be 1 to 1073741824");
  spec.max_bytes = *bytes;
  const Value* files = nullptr;
  if (!Object(*object, "files", true, &files, "vendor.", reason)) return false;
  if (files->object().empty() || files->object().size() > kMaxFieldNames)
    return Fail(reason, "vendor.files must name 1 to 16 files");
  for (const auto& [name, hashes] : files->object()) {
    const bool plain = !name.empty() && name.size() <= 64 && name != "." && name != ".." &&
                       std::all_of(name.begin(), name.end(), [](unsigned char c) {
                         return std::isalnum(c) || c == '.' || c == '_' || c == '-';
                       });
    if (!plain) return Fail(reason, "vendor.files keys must be plain file names: " + name);
    if (!hashes.is_array() || hashes.array().empty() || hashes.array().size() > kMaxFieldNames)
      return Fail(reason, "vendor.files." + name + " must list 1 to 16 SHA-256 values");
    auto& accepted = spec.files[name];
    for (const auto& hash : hashes.array()) {
      if (!hash.is_string() || !Sha256Hex(hash.text()))
        return Fail(reason, "vendor.files." + name + " must hold lowercase hex SHA-256 values");
      accepted.push_back(hash.text());
    }
  }
  // A block of the installer becomes the file whose list holds its hash: one hash can't name two files.
  std::set<std::string> seen;
  for (const auto& [name, accepted] : spec.files)
    for (const auto& hash : accepted)
      if (!seen.insert(hash).second) return Fail(reason, "vendor.files lists a SHA-256 twice");
  *vendor = std::move(spec);
  return true;
}

}  // namespace

bool ParsePublisherStageManifest(std::string_view text, PublisherStageManifest* manifest, std::string* reason) {
  if (text.size() > kMaxPublisherStageManifestBytes) return Fail(reason, "larger than 64 KiB");
  json::Limits limits;
  limits.max_bytes = kMaxPublisherStageManifestBytes;
  const auto parsed = json::Parse(text, limits);
  if (!parsed) return Fail(reason, "not valid JSON");
  if (!parsed->is_object() || !UniqueKeys(*parsed)) return Fail(reason, "must be a JSON object");
  static const std::set<std::string_view> kKeys = {"version", "account", "signin", "refresh", "runtime", "titles",
                                                   "files", "ini", "credential_file", "status",
                                                   "covered_installers", "helper", "registry", "vendor",
                                                   "default_title", "dll_overrides"};
  for (const auto& entry : parsed->object())
    if (!kKeys.count(entry.first)) return Fail(reason, "unknown key " + entry.first);
  const auto* version = parsed->Find("version");
  if (!version || version->AsUint64() != std::optional<std::uint64_t>(1)) return Fail(reason, "version must be 1");

  PublisherStageManifest result;
  if (!ParseAccount(*parsed, &result.account, reason)) return false;
  if (!ParseSignIn(*parsed, result.account, &result, reason)) return false;
  const bool signin = parsed->Find("signin") != nullptr;
  if (!ParseRefresh(*parsed, result.account, &result.refresh, reason)) return false;
  if (!ParseRuntime(*parsed, &result.runtime, reason) || !ParseTitles(*parsed, &result.titles, &result.default_title, reason) ||
      !ParseFiles(*parsed, &result.files, reason) || !ParseIni(*parsed, result, &result.ini, reason) ||
      !Path(*parsed, "credential_file", false, &result.credential_file, "", reason) ||
      !ParseStatus(*parsed, &result.status, reason) || !ParseHelper(*parsed, &result.helper, reason) ||
      !ParseRegistry(*parsed, &result.registry, reason) || !ParseVendor(*parsed, &result.vendor, reason) ||
      !ParseDllOverrides(*parsed, &result.dll_overrides, reason))
    return false;
  // Sign-in: an account and the file its credential goes to, or neither (and then nothing that needs a sign-in).
  const bool account = parsed->Find("account") != nullptr;
  if (account != (parsed->Find("credential_file") != nullptr))
    return Fail(reason, account ? "credential_file is missing" : "account is missing");
  if (!account && (signin || result.refresh || result.status))
    return Fail(reason, "signin, refresh and status need an account");
  for (const auto& file : result.files)
    if (file.vendor && (!result.vendor || !result.vendor->files.count(*file.vendor)))
      return Fail(reason, "files names a vendor file the vendor section doesn't list: " + *file.vendor);
  if (const auto* covered = parsed->Find("covered_installers")) {
    if (!covered->is_array() || covered->array().size() > kMaxFieldNames)
      return Fail(reason, "covered_installers must be a list of up to 16 paths");
    for (const auto& path : covered->array()) {
      if (!path.is_string() || !StagePath(path.text()))
        return Fail(reason, "covered_installers holds an unsafe path");
      result.covered_installers.push_back(path.text());
    }
  }

  // Every path Playden writes in the title folder is distinct (names compared without case), per
  // architecture: a files entry for x86 titles and one for x64 titles may share a path, as at most
  // one of them applies to a title.
  std::map<std::string, std::set<StageArch>> written;
  const auto claim = [&](const std::string& path, std::optional<StageArch> arch = std::nullopt) {
    auto& taken = written[Lower(path)];
    const std::set<StageArch> wanted = arch ? std::set<StageArch>{*arch} : std::set<StageArch>{StageArch::kX86, StageArch::kX64};
    for (const auto one : wanted)
      if (!taken.insert(one).second) return false;
    return true;
  };
  for (const auto& file : result.files) {
    if (!claim(file.target, file.arch)) return Fail(reason, "the title folder path " + file.target + " is used twice");
    if (!file.keep_original.empty() && !claim(file.keep_original, file.arch))
      return Fail(reason, "the title folder path " + file.keep_original + " is used twice");
  }
  if (result.ini && !claim(result.ini->target)) return Fail(reason, "the title folder path " + result.ini->target + " is used twice");
  if (!result.credential_file.empty() && !claim(result.credential_file))
    return Fail(reason, "the title folder path " + result.credential_file + " is used twice");
  if (result.status && !claim(result.status->file)) return Fail(reason, "the title folder path " + result.status->file + " is used twice");
  if (result.status && !result.status->detail.empty() && !claim(result.status->detail))
    return Fail(reason, "the title folder path " + result.status->detail + " is used twice");
  *manifest = std::move(result);
  return true;
}

bool LoadPublisherStageManifest(const std::string& directory, PublisherStageManifest* manifest, std::string* reason) {
  const auto path = directory + "/" + kPublisherStageManifestName;
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return Fail(reason, "cannot open " + path);
  struct stat info {};
  std::string bytes;
  bool ok = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
  if (ok && static_cast<std::uint64_t>(info.st_size) > kMaxPublisherStageManifestBytes) {
    ::close(fd);
    return Fail(reason, "larger than 64 KiB");
  }
  if (ok) {
    bytes.resize(static_cast<std::size_t>(info.st_size));
    std::size_t at = 0;
    while (at < bytes.size()) {
      const auto count = ::read(fd, bytes.data() + at, bytes.size() - at);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      at += static_cast<std::size_t>(count);
    }
    ok = at == bytes.size();
  }
  ::close(fd);
  if (!ok) return Fail(reason, "cannot read " + path);
  return ParsePublisherStageManifest(bytes, manifest, reason);
}

bool ExpandPublisherRegistry(const PublisherStageManifest& manifest, const std::string& title_folder,
                             std::vector<PublisherRegistryValue>* values, std::string* reason) {
  values->clear();
  if (HasControl(title_folder)) return Fail(reason, "the title folder holds a line break");
  for (const auto& value : manifest.registry) {
    PublisherRegistryValue expanded = value;
    if (!ExpandRegistryText(value.value, title_folder, &expanded.value, reason)) {
      values->clear();
      return false;
    }
    values->push_back(std::move(expanded));
  }
  return true;
}

bool ExpandPublisherStageIni(const PublisherStageManifest& manifest, const PublisherTitleSpec& title,
                             const std::string& runtime_path, std::vector<std::string>* lines, std::string* reason,
                             const std::string& app_id, const std::string& locale) {
  lines->clear();
  if (!manifest.ini) return true;
  // ${locale} is a language code such as fr_FR: letters, digits, '_' and '-', so an ini line stays one line.
  if (locale.size() > 16 || !std::all_of(locale.begin(), locale.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
      }))
    return Fail(reason, "ini ${locale} is not a language code");
  if (HasControl(title.args) || HasControl(runtime_path) ||
      std::any_of(title.vars.begin(), title.vars.end(), [](const auto& var) { return HasControl(var.second); }))
    return Fail(reason, "an ini value holds a line break");
  const bool has_runtime = manifest.runtime.has_value() && !runtime_path.empty();
  for (const auto& line : manifest.ini->lines) {
    std::string expanded;
    // ${app} is a Steam app id: decimal digits, so an ini line stays one line.
    if (line.find("${app}") != std::string::npos &&
        (app_id.empty() || app_id.size() > 10 ||
         !std::all_of(app_id.begin(), app_id.end(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; }))) {
      lines->clear();
      return Fail(reason, "ini uses ${app} without a Steam app id");
    }
    if (!ExpandLine(line, title.args, title.vars, runtime_path, has_runtime, app_id, locale, &expanded, reason)) {
      lines->clear();
      return false;
    }
    lines->push_back(std::move(expanded));
  }
  return true;
}

PublisherChoice PublisherChoiceFromSetting(std::string_view value) {
  if (value == "on") return PublisherChoice::kOn;
  if (value == "off") return PublisherChoice::kOff;
  return PublisherChoice::kAuto;
}

std::optional<PublisherTitleSpec> PublisherTitleFor(const PublisherStageManifest& manifest, const std::string& app_id,
                                                    PublisherChoice choice, std::optional<StageArch> program_arch,
                                                    bool store_names) {
  if (choice == PublisherChoice::kOff) return std::nullopt;
  if (const auto listed = manifest.titles.find(app_id); listed != manifest.titles.end()) return listed->second;
  const bool on = choice == PublisherChoice::kOn || (choice == PublisherChoice::kAuto && store_names);
  if (!on || !manifest.default_title || !program_arch) return std::nullopt;
  auto title = *manifest.default_title;
  title.arch = *program_arch;
  return title;
}

namespace {

// The IDs of a comma-separated list, without the spaces around them.
std::vector<std::string> SplitContentIds(const std::string& list) {
  std::vector<std::string> ids;
  std::size_t start = 0;
  while (start <= list.size()) {
    const auto end = std::min(list.find(',', start), list.size());
    auto first = start, last = end;
    while (first < last && list[first] == ' ') ++first;
    while (last > first && list[last - 1] == ' ') --last;
    if (last > first) ids.push_back(list.substr(first, last - first));
    start = end + 1;
  }
  return ids;
}

}  // namespace

std::optional<PublisherTitleSpec> PublisherTitleForContentIds(const PublisherStageManifest& manifest,
                                                              const std::vector<std::string>& content_ids,
                                                              std::string* app_id) {
  const auto names = [&](const std::string& list) {
    const auto ids = SplitContentIds(list);
    return std::any_of(ids.begin(), ids.end(), [&](const std::string& id) {
      return std::find(content_ids.begin(), content_ids.end(), id) != content_ids.end();
    });
  };
  const std::pair<const std::string, PublisherTitleSpec>* found = nullptr;
  for (const auto& entry : manifest.titles) {
    const auto list = entry.second.vars.find("content_ids");
    if (list == entry.second.vars.end() || !names(list->second)) continue;
    if (found) return std::nullopt;  // two titles name the game: neither is chosen
    found = &entry;
  }
  if (!found) return std::nullopt;
  if (app_id) *app_id = found->first;
  return found->second;
}

namespace {

// text as one title var: control characters as spaces, cut to 256 bytes on a UTF-8 character boundary.
std::string TitleVarText(std::string text) {
  for (auto& ch : text)
    if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) ch = ' ';
  if (text.size() > kMaxTitleVarBytes) {
    auto end = kMaxTitleVarBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    text.resize(end);
  }
  return text;
}

// ids as one title var, separated by commas: as many as fit, without those that can't be written there.
std::string ContentIdsVar(const std::vector<std::string>& ids) {
  std::string out;
  for (const auto& id : ids) {
    if (id.empty() || HasControl(id) || id.find(',') != std::string::npos) continue;
    if (out.size() + (out.empty() ? 0 : 1) + id.size() > kMaxTitleVarBytes) break;
    out += (out.empty() ? "" : ",") + id;
  }
  return out;
}

}  // namespace

std::optional<PublisherTitleSpec> EAPublisherTitleFor(const PublisherStageManifest& manifest, const std::string& app_id,
                                                      const std::vector<std::string>& content_ids,
                                                      const std::string& name, PublisherChoice choice,
                                                      std::optional<StageArch> program_arch, bool activation,
                                                      std::string* listed_as, bool* unlisted,
                                                      const std::string& owned) {
  if (listed_as) listed_as->clear();
  if (unlisted) *unlisted = false;
  if (choice == PublisherChoice::kOff) return std::nullopt;
  if (!app_id.empty())
    if (const auto listed = manifest.titles.find(app_id); listed != manifest.titles.end()) return listed->second;
  // The ID the player owns, as the game spells it.
  const auto own = owned.empty() ? content_ids.end()
                                 : std::find_if(content_ids.begin(), content_ids.end(), [&](const std::string& id) {
                                     return EaValueFromContentId(id) == owned;
                                   });
  const auto own_first = [&](std::vector<std::string> ids) {
    if (own != content_ids.end()) {
      ids.erase(std::remove(ids.begin(), ids.end(), *own), ids.end());
      ids.insert(ids.begin(), *own);
    }
    return ContentIdsVar(ids);
  };
  if (auto listed = PublisherTitleForContentIds(manifest, content_ids, listed_as)) {
    // Found by its content_ids, so it has them.
    if (own != content_ids.end()) {
      auto& ids = listed->vars.at("content_ids");
      ids = own_first(SplitContentIds(ids));
    }
    return listed;
  }
  if (listed_as) listed_as->clear();
  const bool on = choice == PublisherChoice::kOn || (choice == PublisherChoice::kAuto && activation);
  if (!on || !manifest.default_title || !program_arch) return std::nullopt;
  // The stand-in answers for the content IDs it is given: as many of the game's as fit in one var.
  const auto ids = own_first(content_ids);
  if (ids.empty()) return std::nullopt;
  auto title = *manifest.default_title;
  title.arch = *program_arch;
  title.vars["content_ids"] = ids;
  title.vars["title"] = TitleVarText(name);
  if (unlisted) *unlisted = true;
  return title;
}

std::string PublisherDllOverridesFor(const PublisherStageManifest& manifest, const PublisherTitleSpec& title) {
  std::string out;
  auto append = [&](const std::string& entry) {
    if (entry.empty()) return;
    if (!out.empty()) out.push_back(';');
    out += entry;
  };
  for (const auto& item : manifest.dll_overrides)
    if (!item.arch || *item.arch == title.arch) append(item.value);
  append(title.dll_overrides);
  return out;
}

}  // namespace playden::runtime
