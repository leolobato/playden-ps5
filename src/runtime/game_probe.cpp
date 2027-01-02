#include "runtime/game_probe.h"

#include "runtime/controller_layout.h"
#include "runtime/pe_architecture.h"
#include "runtime/prospero_profile.h"
#include "runtime/steam_stub.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

namespace fs = std::filesystem;

std::string Lower(std::string text) {
  for (auto& value : text)
    if (value >= 'A' && value <= 'Z') value = static_cast<char>(value - 'A' + 'a');
  return text;
}

bool EndsWith(const std::string& text, std::string_view suffix) {
  return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// A program file opened without following links. Reads are positioned, so the import
// table is found through the section table wherever it sits in a large program.
class Program {
 public:
  explicit Program(const std::string& path) : file_(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) {}
  ~Program() { if (file_ >= 0) ::close(file_); }
  Program(const Program&) = delete;
  Program& operator=(const Program&) = delete;

  bool ReadAt(std::uint64_t offset, void* buffer, std::size_t size) const {
    if (file_ < 0) return false;
    auto* bytes = static_cast<unsigned char*>(buffer);
    std::size_t done = 0;
    while (done < size) {
      const auto count = ::pread(file_, bytes + done, size - done, static_cast<off_t>(offset + done));
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) return false;
      done += static_cast<std::size_t>(count);
    }
    return true;
  }
  // Up to size bytes at offset; returns how many were read.
  std::size_t ReadSome(std::uint64_t offset, unsigned char* buffer, std::size_t size) const {
    if (file_ < 0) return 0;
    for (;;) {
      const auto count = ::pread(file_, buffer, size, static_cast<off_t>(offset));
      if (count < 0 && errno == EINTR) continue;
      return count < 0 ? 0 : static_cast<std::size_t>(count);
    }
  }
  // The file's size; nullopt when it isn't open or isn't a regular file.
  std::optional<std::uint64_t> Size() const {
    struct stat info {};
    if (file_ < 0 || ::fstat(file_, &info) != 0 || !S_ISREG(info.st_mode)) return std::nullopt;
    return static_cast<std::uint64_t>(info.st_size);
  }

 private:
  int file_;
};

std::uint32_t U32(const unsigned char* bytes) {
  return bytes[0] | (bytes[1] << 8) | (bytes[2] << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}
std::uint16_t U16(const unsigned char* bytes) { return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8)); }

struct Section {
  std::string name;
  std::uint32_t address = 0;
  std::uint32_t size = 0;
  std::uint32_t raw = 0;
  std::uint32_t raw_size = 0;  // bytes the file holds for it (SizeOfRawData)
  std::uint32_t virtual_size = 0;  // bytes the image maps for it (VirtualSize), 0 when the linker left it out
  std::uint32_t flags = 0;
};

// The console's memory pages are 16 KB; Windows lays sections out on 4 KB ones.
constexpr std::uint32_t kConsolePage = 0x4000;
constexpr std::uint32_t kSharedWritable = 0x10000000u | 0x80000000u;  // IMAGE_SCN_MEM_SHARED | _WRITE

struct PeFacts {
  bool valid = false;
  bool clr = false;
  std::string entry_section;
  std::uint32_t entry_raw = 0;       // the entry point's section: its file offset...
  std::uint32_t entry_raw_size = 0;  // ...and the bytes the file holds for it, within what the image maps
  // A writable section shared between processes that doesn't fill whole console pages.
  bool unaligned_shared = false;
  bool pe64 = false;                 // PE32+ (x64), otherwise PE32 (x86)
  bool watcom = false;               // linked by Watcom (its BEGTEXT or DGROUP section, or its banner at the entry)
  bool console_program = false;      // IMAGE_SUBSYSTEM_WINDOWS_CUI: a command-line program
  std::uint64_t resource_offset = 0;  // file offset of the resource directory, 0 when there is none
  std::uint32_t resource_size = 0;
  std::vector<std::string> imports;  // lower case
  std::vector<std::string> delay_imports;  // lower case; read only when asked
};

PeFacts ReadPe(const std::string& path, bool delay_imports = false) {
  PeFacts facts;
  Program program(path);
  unsigned char dos[64];
  if (!program.ReadAt(0, dos, sizeof(dos)) || dos[0] != 'M' || dos[1] != 'Z') return facts;
  const std::uint32_t pe = U32(dos + 0x3c);
  if (pe > 64u * 1024u * 1024u) return facts;
  unsigned char header[24];
  if (!program.ReadAt(pe, header, sizeof(header)) || std::memcmp(header, "PE\0\0", 4) != 0) return facts;
  const unsigned sections = U16(header + 6);
  const unsigned optional_size = U16(header + 20);
  if (sections == 0 || sections > 96 || optional_size < 96 || optional_size > 1024) return facts;
  std::vector<unsigned char> optional(optional_size);
  if (!program.ReadAt(pe + 24, optional.data(), optional.size())) return facts;
  const unsigned magic = U16(optional.data());
  if (magic != 0x10b && magic != 0x20b) return facts;
  const std::uint32_t entry = U32(optional.data() + 16);
  const std::size_t directories = magic == 0x20b ? 112 : 96;
  const auto directory = [&](unsigned index) -> std::uint32_t {
    const auto at = directories + index * 8;
    return at + 8 <= optional.size() ? U32(optional.data() + at) : 0;
  };
  const std::uint32_t import_rva = directory(1);
  const std::uint32_t delay_rva = directory(13);
  facts.clr = directory(14) != 0;
  facts.pe64 = magic == 0x20b;
  facts.console_program = U16(optional.data() + 68) == 3;  // Subsystem, at the same place in PE32 and PE32+

  std::vector<unsigned char> table(sections * 40u);
  if (!program.ReadAt(pe + 24 + optional_size, table.data(), table.size())) return facts;
  std::vector<Section> list;
  for (unsigned i = 0; i < sections; ++i) {
    const auto* row = table.data() + i * 40;
    Section section;
    section.name.assign(reinterpret_cast<const char*>(row), strnlen(reinterpret_cast<const char*>(row), 8));
    section.address = U32(row + 12);
    section.size = std::max(U32(row + 8), U32(row + 16));
    section.raw = U32(row + 20);
    section.raw_size = U32(row + 16);
    section.virtual_size = U32(row + 8);
    section.flags = U32(row + 36);
    const auto mapped = (U32(row + 8) + 0xfffu) & ~0xfffu;
    if ((section.flags & kSharedWritable) == kSharedWritable &&
        (section.address % kConsolePage != 0 || mapped % kConsolePage != 0))
      facts.unaligned_shared = true;
    if (section.name == "BEGTEXT" || section.name == "DGROUP") facts.watcom = true;
    list.push_back(section);
  }
  const auto file_offset = [&](std::uint32_t rva) -> std::optional<std::uint64_t> {
    for (const auto& section : list)
      if (rva >= section.address && rva - section.address < section.size)
        return static_cast<std::uint64_t>(section.raw) + (rva - section.address);
    return std::nullopt;
  };
  for (const auto& section : list)
    if (entry >= section.address && entry - section.address < section.size) {
      facts.entry_section = section.name;
      facts.entry_raw = section.raw;
      // Only the part the image maps: the file may pad the section with zeros past it.
      facts.entry_raw_size = section.virtual_size ? std::min(section.raw_size, section.virtual_size) : section.raw_size;
    }
  // Watcom's startup jumps over its banner, so a program linked with other section names (NFS3's Modern Patch has
  // .code and .data) still carries "WATCOM C/C++32 Run-Time system" a few bytes after its entry point.
  // Only the entry section's own file bytes count: past them is another section, or memory the file doesn't hold.
  for (const auto& section : list) {
    if (facts.watcom || !entry || entry < section.address || entry - section.address >= section.raw_size) continue;
    static constexpr std::string_view kBanner = "WATCOM C/C++32 Run-Time system";
    unsigned char near_entry[64] = {};
    const auto left = section.raw_size - (entry - section.address);
    const auto count = program.ReadSome(static_cast<std::uint64_t>(section.raw) + (entry - section.address), near_entry,
                                        std::min<std::size_t>(sizeof(near_entry), left));
    const std::string_view window(reinterpret_cast<const char*>(near_entry), count);
    facts.watcom = window.find(kBanner) != std::string_view::npos;
  }
  facts.valid = true;
  if (const auto resource_rva = directory(2))
    if (const auto at = file_offset(resource_rva)) {
      facts.resource_offset = *at;
      facts.resource_size = directories + 2 * 8 + 8 <= optional.size() ? U32(optional.data() + directories + 2 * 8 + 4) : 0;
    }

  auto descriptor = import_rva ? file_offset(import_rva) : std::nullopt;
  for (unsigned count = 0; descriptor && count < 512; ++count, *descriptor += 20) {
    unsigned char row[20];
    if (!program.ReadAt(*descriptor, row, sizeof(row))) break;
    const std::uint32_t name_rva = U32(row + 12);
    if (name_rva == 0) break;
    const auto name_at = file_offset(name_rva);
    if (!name_at) break;
    char name[128] = {};
    const auto got = program.ReadSome(*name_at, reinterpret_cast<unsigned char*>(name), sizeof(name) - 1);
    facts.imports.push_back(Lower(std::string(name, strnlen(name, got))));
  }
  // Delay-load descriptors (32 bytes each): the DLL's name at +4, an address relative to the image when
  // bit 0 of the attributes is set (the only form linkers have written since Visual C++ 7).
  auto delay = delay_imports && delay_rva ? file_offset(delay_rva) : std::nullopt;
  for (unsigned count = 0; delay && count < 512; ++count, *delay += 32) {
    unsigned char row[32];
    if (!program.ReadAt(*delay, row, sizeof(row))) break;
    const std::uint32_t name_rva = U32(row + 4);
    if (name_rva == 0) break;
    if (!(U32(row) & 1)) continue;
    const auto name_at = file_offset(name_rva);
    if (!name_at) continue;
    char name[128] = {};
    const auto got = program.ReadSome(*name_at, reinterpret_cast<unsigned char*>(name), sizeof(name) - 1);
    facts.delay_imports.push_back(Lower(std::string(name, strnlen(name, got))));
  }
  return facts;
}

// A library's version from its version resource: the "FileVersion" string, else the fixed file version.
// Empty when it carries neither (or only 0.0.0.0). Only letters, digits, '.' and '-' are kept.
std::string ResourceVersion(const std::string& path) {
  const auto pe = ReadPe(path);
  if (!pe.valid || pe.resource_size == 0) return {};
  std::vector<unsigned char> data(std::min(pe.resource_size, kVersionScanBytes));
  data.resize(Program(path).ReadSome(pe.resource_offset, data.data(), data.size()));
  const auto clean = [](std::string text) {
    std::string out;
    for (char value : text) {
      if (!std::isalnum(static_cast<unsigned char>(value)) && value != '.' && value != '-') break;
      if (out.size() == 32) break;
      out += value;
    }
    return out;
  };
  // A String entry: wLength, wValueLength (characters, with the terminating null), wType, the key, padding to
  // 4 bytes from the entry's start, then the value.
  static const std::string key = [] {
    std::string wide;
    for (char value : std::string_view("FileVersion")) wide += value, wide += '\0';
    return wide + std::string(2, '\0');
  }();
  for (auto at = std::search(data.begin(), data.end(), key.begin(), key.end()); at != data.end();
       at = std::search(at + 2, data.end(), key.begin(), key.end())) {
    const auto start = static_cast<std::size_t>(at - data.begin());
    if (start < 6) continue;
    const std::size_t characters = U16(data.data() + start - 4);
    std::size_t value = start + key.size();
    value += (4 - (value - (start - 6)) % 4) % 4;
    if (characters < 2 || value + characters * 2 > data.size()) continue;
    std::string text;
    for (std::size_t i = 0; i + 1 < characters; ++i)
      text += data[value + i * 2 + 1] == 0 ? static_cast<char>(data[value + i * 2]) : '?';
    if (auto version = clean(text); !version.empty()) return version;
  }
  // VS_FIXEDFILEINFO: the signature, the structure version, then the file version as two 32-bit halves.
  static const unsigned char signature[] = {0xbd, 0x04, 0xef, 0xfe};
  const auto fixed = std::search(data.begin(), data.end(), std::begin(signature), std::end(signature));
  if (fixed == data.end() || data.end() - fixed < 16) return {};
  const auto major = U32(&*fixed + 8), minor = U32(&*fixed + 12);
  if (major == 0 && minor == 0) return {};
  auto version = std::to_string(major >> 16) + '.' + std::to_string(major & 0xffff) + '.' + std::to_string(minor >> 16);
  if (minor & 0xffff) version += '.' + std::to_string(minor & 0xffff);
  return version;
}

// Graphics library names a program loads at run time (Unity, GameMaker and others call
// LoadLibrary instead of importing). ASCII and UTF-16, any case.
const std::array<std::pair<const char*, const char*>, 9>& Libraries() {
  static const std::array<std::pair<const char*, const char*>, 9> list = {{
      {"d3d8.dll", "d3d8"}, {"d3d9.dll", "d3d9"}, {"d3d10.dll", "d3d10"}, {"d3d10_1.dll", "d3d10"},
      {"d3d11.dll", "d3d11"}, {"dxgi.dll", "dxgi"}, {"d3d12.dll", "d3d12"}, {"opengl32.dll", "opengl"},
      {"vulkan-1.dll", "vulkan"}}};
  return list;
}

void AddImports(const PeFacts& facts, std::set<std::string>* apis) {
  for (const auto& name : facts.imports) {
    for (const auto& [library, api] : Libraries())
      if (name == library) apis->insert(api);
    if (name == "ddraw.dll") apis->insert("ddraw");
  }
}

// Engines known only by a name inside the program: SIL (FTL) reads SIL_WINDOWS_* settings.
// An XNA game names XNA's game or graphics parts: the Microsoft.Xna.Framework.Game assembly, the
// Microsoft.Xna.Framework.Graphics namespace or GraphicsDeviceManager (FEZ, built on FNA, names the last two). Wine
// Mono runs it on FNA, which draws through SDL and OpenGL (Celeste). The framework's name alone is not a game:
// Borderlands 2's 2K launcher reads the pad through Microsoft.Xna.Framework.Input and draws nothing with XNA.
constexpr std::pair<const char*, const char*> kEngineMarks[] = {{"sil_windows_use_", "sil"},
                                                                {"microsoft.xna.framework.game", "xna"},
                                                                {"microsoft.xna.framework.graphics", "xna"},
                                                                {"graphicsdevicemanager", "xna"}};

// An installer the game ships beside Unreal's Engine folder (VC_redist.x64.exe) is not the game.
constexpr const char* kInstallerWords[] = {"redist", "dxsetup", "uninst", "prereq"};

// Unreal Engine 5 names Nanite's console variables (as UTF-16, scanned in lower case); Unreal 4 has no Nanite.
constexpr char kUnreal5Mark[] = "r\0.\0n\0a\0n\0i\0t\0e\0";

// Unreal's Direct3D shader formats, as a cooked project's packages name them (ShaderArchive-<Project>-PCD3D_SM6-...):
// Direct3D 11 draws with Shader Model 5's, Direct3D 12 with Shader Model 6's.
constexpr const char* kUnrealShaderFormats[] = {"PCD3D_SM5", "PCD3D_SM6"};

// Steam's DRM handshake with the client, lower case as the scan sees it: the depot's CEG programs open this mapping at
// their entry point and wait 30 s for Steam to answer (DeathSpank, Aliens vs. Predator).
constexpr std::string_view kSteamDrmIpcMark = "steam_drm_ipc";

// What a program that signs in to Epic names, lower case as the scan sees it, as text and as UTF-16 (Unreal's TEXT()):
// the arguments Epic's launcher passes (-AUTH_PASSWORD=<exchange code>, -epicapp=<app>) and the SDK's own library.
constexpr std::string_view kEpicMarks[] = {"auth_password", "epicapp", "eossdk-win"};

void ScanNames(const std::string& path, std::set<std::string>* apis, std::string* engine = nullptr,
               bool* unreal5 = nullptr, bool* steam_drm_ipc = nullptr, bool* epic_marks = nullptr) {
  Program program(path);
  std::vector<std::string> needles;
  std::vector<const char*> found_as;
  for (const auto& [library, api] : Libraries()) {
    needles.emplace_back(library);
    found_as.push_back(api);
    std::string wide;
    for (const char* at = library; *at; ++at) wide += *at, wide += '\0';
    needles.push_back(wide);
    found_as.push_back(api);
  }
  const std::string_view unreal5_mark(kUnreal5Mark, sizeof(kUnreal5Mark) - 1);
  std::vector<std::string> epic_needles;
  if (epic_marks)
    for (const auto mark : kEpicMarks) {
      epic_needles.emplace_back(mark);
      std::string wide;
      for (const char c : mark) wide += c, wide += '\0';
      epic_needles.push_back(std::move(wide));
    }
  constexpr std::size_t kChunk = 1 << 20;
  constexpr std::size_t kOverlap = 32;
  std::vector<unsigned char> buffer(kChunk + kOverlap);  // heap: console worker stacks are small
  std::size_t kept = 0;
  for (std::uint64_t offset = 0; offset < kProbeScanBytes;) {
    const auto count = program.ReadSome(offset, buffer.data() + kept, kChunk);
    if (count == 0) break;
    const auto size = kept + count;
    for (std::size_t i = kept; i < size; ++i)
      if (buffer[i] >= 'A' && buffer[i] <= 'Z') buffer[i] = static_cast<unsigned char>(buffer[i] - 'A' + 'a');
    const std::string_view text(reinterpret_cast<const char*>(buffer.data()), size);
    for (std::size_t n = 0; n < needles.size(); ++n)
      if (text.find(needles[n]) != std::string_view::npos) apis->insert(found_as[n]);
    if (engine && engine->empty())
      for (const auto& [mark, name] : kEngineMarks)
        if (text.find(mark) != std::string_view::npos) *engine = name;
    if (unreal5 && !*unreal5 && text.find(unreal5_mark) != std::string_view::npos) *unreal5 = true;
    if (steam_drm_ipc && !*steam_drm_ipc && text.find(kSteamDrmIpcMark) != std::string_view::npos) *steam_drm_ipc = true;
    if (epic_marks && !*epic_marks)
      for (const auto& needle : epic_needles)
        if (text.find(needle) != std::string_view::npos) *epic_marks = true;
    offset += count;
    kept = std::min(kOverlap, size);
    std::memmove(buffer.data(), buffer.data() + size - kept, kept);
  }
}

// The major version of the Unity that built a game, from the start of its data folder's first serialized file
// (globalgamemanagers from Unity 5, mainData before): the header holds the version as text ("5.6.2f1") at offset
// 20 from Unity 3.5 on. 0 when it can't be read.
int UnityMajorVersion(const fs::path& data) {
  for (const char* name : {"globalgamemanagers", "mainData"}) {
    Program file((data / name).string());
    unsigned char head[64] = {};
    const auto count = file.ReadSome(0, head, sizeof(head));
    if (count <= 20) continue;
    // digits '.' digits '.' digits, a release letter, digits and the string's end (5.6.2f1, 4.7.2p3).
    std::size_t at = 20;
    int major = 0;
    while (at < count && head[at] >= '0' && head[at] <= '9' && major < 10000) major = major * 10 + (head[at++] - '0');
    if (at == 20 || at >= count || head[at++] != '.') continue;
    const auto digits = [&] {
      const auto start = at;
      while (at < count && head[at] >= '0' && head[at] <= '9') ++at;
      return at > start;
    };
    if (!digits() || at >= count || head[at++] != '.' || !digits() || at >= count ||
        std::string_view("abfpx").find(static_cast<char>(head[at++])) == std::string_view::npos || !digits() ||
        at >= count || head[at] != '\0')
      continue;
    return major;
  }
  return 0;
}

// Entries of a folder, without following links: name as spelled -> is a directory. At most kMostEntries.
constexpr std::size_t kMostEntries = 4096;
std::vector<std::pair<std::string, bool>> Entries(const fs::path& folder) {
  std::vector<std::pair<std::string, bool>> out;
  std::error_code error;
  for (fs::directory_iterator it(folder, error), last; !error && it != last && out.size() < kMostEntries;
       it.increment(error)) {
    const auto status = it->symlink_status(error);
    if (error) { error.clear(); continue; }
    if (fs::is_symlink(status)) continue;
    out.emplace_back(it->path().filename().string(), fs::is_directory(status));
  }
  return out;
}

std::optional<std::string> Find(const std::vector<std::pair<std::string, bool>>& entries, std::string_view wanted,
                                bool directory) {
  for (const auto& [name, is_directory] : entries)
    if (is_directory == directory && Lower(name) == wanted) return name;
  return std::nullopt;
}

// Whether the file at path carries Steam's DRM handshake (kSteamDrmIpcMark).
bool CarriesSteamDrmIpc(const std::string& path) {
  std::set<std::string> ignored_apis;
  bool steam_drm_ipc = false;
  ScanNames(path, &ignored_apis, nullptr, nullptr, &steam_drm_ipc);
  return steam_drm_ipc;
}

// The libraries a program imports from its own folder (imports in lower case) that carry Steam's DRM handshake,
// relative to root with '/' separators, sorted case-insensitively. A CEG game can leave the handshake to one of them:
// Duke Nukem Forever's System/DukeForever.exe has none, the System/Engine.dll it imports opens STEAM_DRM_IPC and
// waits 30 s for Steam, then the game quits (#117).
// scanned, when given, remembers each library's answer by lower-case relative path, so a walk reads a library that
// several programs import only once.
std::vector<std::string> SteamDrmLibraries(const fs::path& root, const std::string& folder,
                                           const std::vector<std::string>& imports,
                                           std::map<std::string, bool>* scanned = nullptr) {
  std::vector<std::string> found;
  if (imports.empty()) return found;
  auto entries = Entries(folder.empty() ? root : root / folder);
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return Lower(a.first) < Lower(b.first); });
  for (const auto& [name, directory] : entries) {
    const auto lower = Lower(name);
    if (directory || !EndsWith(lower, ".dll") || std::find(imports.begin(), imports.end(), lower) == imports.end())
      continue;
    const auto relative = folder.empty() ? name : folder + "/" + name;
    if (!scanned) {
      if (CarriesSteamDrmIpc((root / relative).string())) found.push_back(relative);
      continue;
    }
    auto [known, inserted] = scanned->emplace(Lower(relative), false);
    if (inserted) known->second = CarriesSteamDrmIpc((root / relative).string());
    if (known->second) found.push_back(relative);
  }
  return found;
}

// Whether a program is a 32-bit one that runs Watcom's runtime: linked by Watcom itself, or loading a library of its own
// folder that is, directly or through another one there. Each library brings its own copy of the runtime, which reloads
// FS for the whole thread: JediKnight.EXE is Microsoft's, but the smackw32.DLL it imports is Watcom's (#1162). Only
// headers and import tables are read.
bool RunsWatcomRuntime(const fs::path& folder, const PeFacts& program) {
  if (!program.valid || program.pe64) return false;
  if (program.watcom) return true;
  std::map<std::string, std::string> libraries;  // lower case -> as spelled on disk; taken out once wanted
  for (const auto& [name, directory] : Entries(folder))
    if (!directory && EndsWith(Lower(name), ".dll")) libraries.emplace(Lower(name), name);
  std::vector<std::string> wanted;
  const auto want = [&](const PeFacts& facts) {
    for (const auto* list : {&facts.imports, &facts.delay_imports})
      for (const auto& name : *list)
        if (const auto found = libraries.find(name); found != libraries.end()) {
          wanted.push_back(std::move(found->second));
          libraries.erase(found);
        }
  };
  want(program);
  while (!wanted.empty()) {
    const auto library = ReadPe((folder / wanted.back()).string(), true);
    wanted.pop_back();
    if (!library.valid || library.pe64) continue;
    if (library.watcom) return true;
    want(library);
  }
  return false;
}

// Unreal's own tools beside the game in <Project>/Binaries/Win64: never the game. Its build tools neither (#934).
constexpr const char* kUnrealToolWords[] = {"crashreport", "cefsubprocess", "epicwebhelper", "-cmd.exe",
                                            "unreallightmass", "swarmagent", "shadercompileworker"};

bool UnrealTool(const std::string& lower) {
  return std::any_of(std::begin(kInstallerWords), std::end(kInstallerWords),
                     [&](const char* word) { return lower.find(word) != std::string::npos; }) ||
         std::any_of(std::begin(kUnrealToolWords), std::end(kUnrealToolWords),
                     [&](const char* word) { return lower.find(word) != std::string::npos; });
}

// The Unreal program under root: <Project>/Binaries/Win64/<Project>-Win64-Shipping.exe, searched a few levels
// deep. With shipping false, a game that ships it under another name (TS2Prototype/Binaries/Win64/WondersOfSodor.exe)
// is found instead, as the only program in a Binaries/Win64 folder or the one named like the root program
// (launcher_stem, lower case) or the project. Returns the path relative to root, or empty.
std::string FindUnrealProgram(const fs::path& root, const std::string& relative, int depth, bool shipping,
                              const std::string& launcher_stem, std::size_t launcher_folder) {
  if (depth > 4) return {};
  const auto entries = Entries(root / relative);
  const auto lower_relative = Lower(relative);
  const auto path_of = [&](const std::string& name) { return relative.empty() ? name : relative + "/" + name; };
  if (shipping) {
    for (const auto& [name, directory] : entries)
      if (!directory && EndsWith(Lower(name), "-shipping.exe") && lower_relative.find("binaries/win64") != std::string::npos)
        return path_of(name);
  } else if (EndsWith(lower_relative, "binaries/win64")) {
    // The project is the folder above Binaries, below the launcher's folder.
    std::string project;
    const fs::path parts(lower_relative.substr(std::min(launcher_folder, lower_relative.size())));
    for (auto at = parts.begin(); at != parts.end(); ++at)
      if (std::next(at) != parts.end() && *std::next(at) == "binaries") project = at->string();
    std::vector<std::string> programs;
    for (const auto& [name, directory] : entries) {
      const auto lower = Lower(name);
      if (!directory && EndsWith(lower, ".exe") && !UnrealTool(lower)) programs.push_back(name);
    }
    // Only in a project's folder: Unreal 3 keeps its own program in a Binaries/Win64 at the root.
    if (!project.empty() && programs.size() == 1) return path_of(programs.front());
    for (const auto& name : programs) {
      const auto stem = Lower(name.substr(0, name.size() - 4));
      if (!project.empty() && (stem == launcher_stem || stem == project)) return path_of(name);
    }
  }
  for (const auto& [name, directory] : entries) {
    if (!directory) continue;
    const auto lower = Lower(name);
    if (lower == "engine" || lower == "content" || lower == "saved" || lower == "plugins") continue;
    const auto found = FindUnrealProgram(root, path_of(name), depth + 1, shipping, launcher_stem, launcher_folder);
    if (!found.empty()) return found;
  }
  return {};
}

// A *-Shipping.exe anywhere first, then a program named otherwise.
std::string FindShipping(const fs::path& root, const std::string& relative, const std::string& launcher_stem) {
  const auto launcher_folder = relative.empty() ? 0 : relative.size() + 1;
  auto found = FindUnrealProgram(root, relative, 0, true, launcher_stem, launcher_folder);
  return found.empty() ? FindUnrealProgram(root, relative, 0, false, launcher_stem, launcher_folder) : found;
}

// Unreal's own folders beside an Engine folder in directory: Engine/Binaries (a packaged Unreal 4 or 5 keeps its
// ThirdParty libraries and tools there), Binaries beside Engine (Unreal 3), a project folder with Binaries or
// Content/Paks (<Project>/Binaries/Win64, <Project>/Content/Paks/<Project>-WindowsNoEditor.pak), or a *-Shipping.exe
// in a Binaries/Win64 further down. Another engine may name a folder "engine" too: Cyberpunk 2077 (REDengine 4, #1163)
// keeps engine/config and shader caches beside REDprelauncher.exe, and none of these.
bool UnrealLayout(const fs::path& directory, const std::vector<std::pair<std::string, bool>>& here) {
  const auto engine = Find(here, "engine", true);
  if (!engine) return false;
  if (Find(here, "binaries", true) || Find(Entries(directory / *engine), "binaries", true)) return true;
  for (const auto& [name, is_directory] : here) {
    if (!is_directory || Lower(name) == "engine") continue;
    const auto project = Entries(directory / name);
    if (Find(project, "binaries", true)) return true;
    if (const auto content = Find(project, "content", true); content && Find(Entries(directory / name / *content), "paks", true))
      return true;
  }
  return !FindUnrealProgram(directory, std::string(), 0, true, std::string(), 0).empty();
}

// An Unreal root program: <Game>.exe beside Unreal's Engine folder, not an installer the game ships there.
bool UnrealLauncher(const fs::path& directory, const std::vector<std::pair<std::string, bool>>& here,
                    const std::string& lower_file) {
  return !EndsWith(lower_file, "-shipping.exe") &&
         std::none_of(std::begin(kInstallerWords), std::end(kInstallerWords),
                      [&](const char* word) { return lower_file.find(word) != std::string::npos; }) &&
         UnrealLayout(directory, here);
}

std::string LowerStem(const std::string& lower_file) {
  return EndsWith(lower_file, ".exe") ? lower_file.substr(0, lower_file.size() - 4) : lower_file;
}

// The Unity player beside a program that isn't one: a player needs its <stem>_Data folder, so a program beside
// UnityPlayer.dll without one is a bootstrap or launcher (SUPERHOT.exe in front of SH.exe). It starts the player as a
// child process, which the console cannot do. The one program here with a <stem>_Data folder, relative to root as
// spelled on disk; empty when the program is a player, when no UnityPlayer.dll is here, or when there isn't exactly one.
// A candidate counts only when it loads UnityPlayer.dll itself, so an unrelated tool with a <name>_Data folder doesn't.
std::string UnityPlayerBeside(const fs::path& directory_path, const std::vector<std::pair<std::string, bool>>& here,
                              const std::string& folder, const std::string& lower_file) {
  if (!EndsWith(lower_file, ".exe") || Find(here, LowerStem(lower_file) + "_data", true) ||
      !Find(here, "unityplayer.dll", false))
    return {};
  std::vector<std::string> players;
  for (const auto& [name, directory] : here) {
    const auto lower = Lower(name);
    if (directory || !EndsWith(lower, ".exe") || !Find(here, LowerStem(lower) + "_data", true)) continue;
    const auto facts = ReadPe((directory_path / name).string(), true);
    const auto loads = [](const std::vector<std::string>& list) {
      return std::find(list.begin(), list.end(), "unityplayer.dll") != list.end();
    };
    if (facts.valid && (loads(facts.imports) || loads(facts.delay_imports))) players.push_back(name);
  }
  if (players.size() != 1) return {};
  return folder.empty() ? players.front() : folder + "/" + players.front();
}

// The 64-bit Source program beside a 32-bit one: <stem>_win64.exe next to it and a 64-bit engine in bin/x64, the
// layout of the Source SDK 2013 64-bit update (Counter-Strike: Source's cstrike.exe and cstrike_win64.exe, #791). The
// 32-bit program then only starts the 64-bit one as a child process, which the console cannot do. Relative to root as
// spelled on disk; empty when the program is already the 64-bit one or the layout isn't there (Half-Life 2 has no
// hl2_win64.exe), and unless the program is a 32-bit x86 one and the candidate a 64-bit x86-64 one.
std::string SourceWin64Beside(const fs::path& directory_path, const std::vector<std::pair<std::string, bool>>& here,
                              const std::string& folder, const std::string& lower_file) {
  if (!EndsWith(lower_file, ".exe") || EndsWith(lower_file, "_win64.exe")) return {};
  const auto program = Find(here, LowerStem(lower_file) + "_win64.exe", false);
  const auto bin = Find(here, "bin", true);
  if (!program || !bin) return {};
  const auto bin_entries = Entries(directory_path / *bin);
  const auto x64 = Find(bin_entries, "x64", true);
  if (!x64 || !Find(Entries(directory_path / *bin / *x64), "engine.dll", false)) return {};
  const auto self = Find(here, lower_file, false);
  if (!self || ExecutableArchitecture((directory_path / *self).string()) != "pe32" ||
      ExecutableArchitecture((directory_path / *program).string()) != "pe64")
    return {};
  return folder.empty() ? *program : folder + "/" + *program;
}

// Adds to found the shader formats (kUnrealShaderFormats) named in bytes [offset, end) of file, as text or as UTF-16.
// False when the file is cut short.
bool ScanShaderFormats(const Program& file, std::uint64_t offset, std::uint64_t end, std::set<std::string>* found) {
  std::vector<std::string> needles;
  std::vector<const char*> found_as;
  for (const char* format : kUnrealShaderFormats) {
    needles.emplace_back(format);
    found_as.push_back(format);
    std::string wide;
    for (const char* at = format; *at; ++at) wide += *at, wide += '\0';
    needles.push_back(std::move(wide));
    found_as.push_back(format);
  }
  constexpr std::size_t kChunk = 1 << 20;
  constexpr std::size_t kOverlap = 32;
  std::vector<unsigned char> buffer(kChunk + kOverlap);  // heap: console worker stacks are small
  std::size_t kept = 0;
  while (offset < end) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(kChunk, end - offset));
    const auto count = file.ReadSome(offset, buffer.data() + kept, want);
    if (count == 0) return false;
    const auto size = kept + count;
    const std::string_view text(reinterpret_cast<const char*>(buffer.data()), size);
    for (std::size_t n = 0; n < needles.size(); ++n)
      if (text.find(needles[n]) != std::string_view::npos) found->insert(found_as[n]);
    offset += count;
    kept = std::min(kOverlap, size);
    std::memmove(buffer.data(), buffer.data() + size - kept, kept);
  }
  return true;
}

// Where an IoStore container's (.utoc) names are: its header starts with this, and its container flags say whether
// the directory index is encrypted.
constexpr unsigned char kIoStoreTocMagic[16] = {'-', '=', '=', '-', '-', '=', '=', '-',
                                                '-', '=', '=', '-', '-', '=', '=', '-'};
constexpr std::size_t kIoStoreHeaderSizeAt = 20;
constexpr std::size_t kIoStoreDirectorySizeAt = 48;
constexpr std::size_t kIoStoreFlagsAt = 80;
constexpr unsigned char kIoStoreEncrypted = 0x02;
constexpr unsigned char kIoStoreIndexed = 0x08;
// A .pak ends with a footer: (from version 4) whether its index is encrypted, then this magic, the version, and the
// index's offset and size. The index and the directories after it (to the footer) hold the file names.
constexpr std::uint32_t kPakMagic = 0x5A6F12E1;
constexpr std::uint64_t kPakFooterSearch = 1024;
constexpr std::size_t kPakFooterAfterMagic = 4 + 4 + 8 + 8 + 20;  // magic, version, index offset and size, hash

// The bytes of a package that name its files, or nullopt when they can't be read or are encrypted.
std::optional<std::pair<std::uint64_t, std::uint64_t>> PackageNames(const Program& file, bool toc, bool global) {
  const auto size = file.Size();
  if (!size) return std::nullopt;
  if (toc) {
    unsigned char head[kIoStoreFlagsAt + 1] = {};
    if (!file.ReadAt(0, head, sizeof(head)) || std::memcmp(head, kIoStoreTocMagic, sizeof(kIoStoreTocMagic)) != 0 ||
        (head[kIoStoreFlagsAt] & kIoStoreEncrypted))
      return std::nullopt;
    // The header's own size, and the directory index (the names) that follows the tables: one the file can't hold is
    // cut short. A container without one hides its names, unless it holds none (global.utoc).
    const auto header_size = U32(head + kIoStoreHeaderSizeAt);
    const auto directory_size = U32(head + kIoStoreDirectorySizeAt);
    if (header_size <= kIoStoreFlagsAt || header_size > *size || directory_size > *size - header_size)
      return std::nullopt;
    if (!(head[kIoStoreFlagsAt] & kIoStoreIndexed) || directory_size == 0)
      return global ? std::make_optional(std::make_pair(std::uint64_t{0}, std::uint64_t{0})) : std::nullopt;
    return std::make_pair(std::uint64_t{0}, *size);
  }
  const auto tail_size = static_cast<std::size_t>(std::min(*size, kPakFooterSearch));
  std::vector<unsigned char> tail(tail_size);
  if (tail_size < kPakFooterAfterMagic || !file.ReadAt(*size - tail_size, tail.data(), tail_size)) return std::nullopt;
  // The last magic with a whole footer after it (version, index offset and size, hash) and an index inside the file.
  for (std::size_t at = tail_size - kPakFooterAfterMagic + 1; at-- > 0;) {
    if (U32(tail.data() + at) != kPakMagic) continue;
    const auto version = U32(tail.data() + at + 4);
    const auto index = U32(tail.data() + at + 8) | (static_cast<std::uint64_t>(U32(tail.data() + at + 12)) << 32);
    const auto index_size = U32(tail.data() + at + 16) | (static_cast<std::uint64_t>(U32(tail.data() + at + 20)) << 32);
    const auto footer = *size - tail_size + at;
    if (version < 1 || version > 64 || index_size == 0 || index > footer || index_size > footer - index) continue;
    if (version >= 4 && (at == 0 || tail[at - 1] != 0)) return std::nullopt;  // an encrypted index (or none to tell)
    return std::make_pair(index, footer);
  }
  return std::nullopt;
}

// The Content/Paks folder of the Unreal project whose program is relative (<Project>/Binaries/Win64/<program>), as a
// host path; empty when the program isn't laid out so.
std::string UnrealPaks(const fs::path& root, const std::string& relative) {
  const fs::path program(relative);
  const auto win64 = program.parent_path();
  const auto binaries = win64.parent_path();
  if (Lower(win64.filename().string()) != "win64" || Lower(binaries.filename().string()) != "binaries") return {};
  const auto project = root / binaries.parent_path();
  const auto content = Find(Entries(project), "content", true);
  if (!content) return {};
  const auto paks = Find(Entries(project / *content), "paks", true);
  return paks ? (project / *content / *paks).string() : std::string();
}

}  // namespace

std::set<std::string> UnrealShaderFormats(const std::string& paks) {
  std::set<std::string> found;
  std::size_t packages = 0;
  std::uint64_t scanned = 0;
  const auto entries = Entries(paks);
  if (entries.size() >= kMostEntries) return {};  // listed in part
  for (const auto& [name, directory] : entries) {
    // A folder may hold more packages (optional or downloadable chunks, mods), which aren't read.
    if (directory) return {};
    const auto lower = Lower(name);
    const bool toc = EndsWith(lower, ".utoc");
    if (!toc && !EndsWith(lower, ".pak")) continue;
    if (++packages > kUnrealScanPackages) return {};
    Program file((fs::path(paks) / name).string());
    const auto names = PackageNames(file, toc, lower == "global.utoc");
    if (!names) return {};
    scanned += names->second - names->first;
    if (scanned > kUnrealScanBytes || !ScanShaderFormats(file, names->first, names->second, &found)) return {};
  }
  return found;
}

std::string MfcLibraryVersion(const std::string& name) {
  const auto lower = Lower(name);
  if (!EndsWith(lower, ".dll")) return {};
  std::string_view rest(lower);
  if (rest.rfind("mfcm", 0) == 0) rest.remove_prefix(4);
  else if (rest.rfind("mfc", 0) == 0) rest.remove_prefix(3);
  else return {};
  // The version's digits, then "u" (Unicode) or nothing before ".dll": mfc140u.dll, mfcm80.dll. mfc100enu.dll and
  // the like are resources a program doesn't import; the debug builds (mfc100ud.dll) aren't in any redistributable.
  for (const char* version : {"140", "120", "110", "100", "90", "80"}) {
    const std::string_view digits(version);
    if (rest.rfind(digits, 0) != 0) continue;
    const auto tail = rest.substr(digits.size());
    if (tail == ".dll" || tail == "u.dll") return version;
  }
  return {};
}

namespace {

constexpr std::size_t kMfcKinds = 12;  // two architectures, six versions

bool MfcScanDone(const MfcImports& out) { return out.truncated || out.programs.size() >= kMfcKinds; }

void ScanMfc(const fs::path& root, const std::string& relative, int depth, MfcImports* out, std::size_t* seen) {
  if (out->folders >= kMfcScanFolders) {
    out->truncated = true;
    return;
  }
  ++out->folders;
  const auto entries = Entries(relative.empty() ? root : root / relative);
  for (const auto& [name, directory] : entries) {
    if (MfcScanDone(*out)) return;
    if (directory) continue;
    const auto lower = Lower(name);
    if (!EndsWith(lower, ".exe") && !EndsWith(lower, ".dll")) continue;
    if (*seen >= kMfcScanPrograms) {
      out->truncated = true;
      return;
    }
    ++*seen;
    const auto path = relative.empty() ? name : relative + "/" + name;
    const auto facts = ReadPe((root / path).string(), true);
    if (!facts.valid) continue;
    // Each version is looked for on its own: a program importing two of them counts for both.
    for (const auto* list : {&facts.imports, &facts.delay_imports})
      for (const auto& library : *list)
        if (const auto version = MfcLibraryVersion(library); !version.empty())
          out->programs.emplace(std::string(facts.pe64 ? "x64-" : "x86-") + version, path);
  }
  if (depth >= kMfcScanDepth) return;
  for (const auto& [name, directory] : entries)
    if (directory && !MfcScanDone(*out)) ScanMfc(root, relative.empty() ? name : relative + "/" + name, depth + 1, out, seen);
}

// A folder in a Ren'Py game's lib/ that holds its Windows Python: windows-i686 (Ren'Py 7.3 and earlier),
// py2-windows-i686 or py3-windows-x86_64 (7.4 and later).
bool RenpyWindowsFolder(const std::string& name) {
  const auto lower = Lower(name);
  return lower.rfind("windows-", 0) == 0 || (lower.rfind("py", 0) == 0 && lower.find("-windows-") != std::string::npos);
}

// Ren'Py: a renpy folder beside the program, and a lib/ Windows folder with its Python in it. Or a program inside that
// lib/ folder, whose game is two folders up (Doki Doki Literature Club's lib/windows-i686/DDLC.exe: the program at the
// top only starts it, which a PS5 title can't). folder is the program's, relative to root ('/' separators); nothing
// above root is read.
bool RenpyLayout(const fs::path& root, const std::string& folder, const std::vector<std::pair<std::string, bool>>& here) {
  const auto directory = root / folder;
  if (Find(here, "renpy", true)) {
    const auto lib = Find(here, "lib", true);
    if (!lib) return false;
    for (const auto& [name, is_directory] : Entries(directory / *lib)) {
      if (!is_directory || !RenpyWindowsFolder(name)) continue;
      for (const auto& [file, file_is_directory] : Entries(directory / *lib / name)) {
        const auto lower = Lower(file);
        if (!file_is_directory && (lower == "librenpython.dll" || (lower.rfind("python", 0) == 0 && EndsWith(lower, ".dll"))))
          return true;
      }
    }
    return false;
  }
  const auto slash = folder.rfind('/');
  if (slash == std::string::npos || !RenpyWindowsFolder(folder.substr(slash + 1))) return false;
  const auto lib = folder.substr(0, slash);
  const auto above = lib.rfind('/');
  if (Lower(above == std::string::npos ? lib : lib.substr(above + 1)) != "lib") return false;
  // The lib folder and the one in it are the game's own, not links to elsewhere.
  std::error_code error;
  for (const auto& part : {root / lib, root / folder})
    if (!fs::is_directory(fs::symlink_status(part, error)) || error) return false;
  return Find(Entries(above == std::string::npos ? root : root / lib.substr(0, above)), "renpy", true).has_value();
}

// MonoGame's WindowsDX build: MonoGame.Framework.dll with SharpDX's Direct3D 11 library beside it, which it draws
// through (Star Singularity, #1521). Another SharpDX library alone says nothing about drawing: TowerFall, an XNA game,
// ships SharpDX.DirectInput.dll.
bool MonoGameWindowsDX(const std::vector<std::pair<std::string, bool>>& here) {
  return Find(here, "monogame.framework.dll", false) && Find(here, "sharpdx.direct3d11.dll", false);
}

// MonoGame's DesktopGL build: MonoGame.Framework.dll with SDL2.dll, which it draws through with OpenGL (Stardew Valley,
// a .NET 6 app host whose program names nothing of the framework). SDL2.dll is beside it, or in the x64 or x86 folder
// MonoGame loads it from by the process's architecture (Quaver, #1607). A 32-bit .NET program may run as either.
bool MonoGameDesktopGL(const fs::path& directory, const std::vector<std::pair<std::string, bool>>& here,
                       const GameProbe& probe) {
  if (!Find(here, "monogame.framework.dll", false) || MonoGameWindowsDX(here)) return false;
  if (Find(here, "sdl2.dll", false)) return true;
  const auto in = [&](const char* folder) {
    const auto name = Find(here, folder, true);
    return name && Find(Entries(directory / *name), "sdl2.dll", false);
  };
  return ((probe.x64 || probe.dotnet) && in("x64")) || (!probe.x64 && in("x86"));
}

// Godot's pack reader (core/io/file_access_pack.cpp), read back from a positioned file: a chunk at a time, so a
// directory of many thousand files never sits in memory at once.
class PackCursor {
 public:
  PackCursor(const Program& file, std::uint64_t at) : file_(file), at_(at) {}
  bool Bytes(void* out, std::size_t size) {
    if (size > kChunk) return false;
    if (at_ < start_ || at_ + size > start_ + chunk_.size()) {
      chunk_.resize(kChunk);  // heap: console worker stacks are small
      chunk_.resize(file_.ReadSome(at_, chunk_.data(), kChunk));
      start_ = at_;
      if (chunk_.size() < size) return false;
    }
    std::memcpy(out, chunk_.data() + (at_ - start_), size);
    at_ += size;
    read_ += size;
    return true;
  }
  bool U32(std::uint32_t* out) {
    unsigned char bytes[4];
    if (!Bytes(bytes, sizeof(bytes))) return false;
    *out = runtime::U32(bytes);
    return true;
  }
  bool U64(std::uint64_t* out) {
    std::uint32_t low = 0, high = 0;
    if (!U32(&low) || !U32(&high)) return false;
    *out = low | (static_cast<std::uint64_t>(high) << 32);
    return true;
  }
  std::uint64_t read() const { return read_; }

 private:
  static constexpr std::size_t kChunk = 256 * 1024;
  const Program& file_;
  std::uint64_t at_;
  std::uint64_t start_ = 0;
  std::uint64_t read_ = 0;
  std::vector<unsigned char> chunk_;
};

// rendering/renderer/rendering_method from a Godot project's project.binary (ConfigFile's binary form: "ECFG", a
// count, then each key and its value as an encoded Variant). A project that doesn't set it uses Godot's default,
// Forward+. Empty when the file can't be read or holds another kind of value.
std::string ProjectRenderingMethod(const std::vector<unsigned char>& data) {
  constexpr std::string_view kKey = "rendering/renderer/rendering_method";
  constexpr std::uint32_t kVariantString = 4;  // Variant::STRING, in the low byte of the value's header
  if (data.size() < 8 || std::memcmp(data.data(), "ECFG", 4) != 0) return {};
  const auto count = U32(data.data() + 4);
  std::size_t at = 8;
  const auto field = [&](std::string_view* out) {
    if (data.size() - at < 4) return false;
    const auto size = U32(data.data() + at);
    at += 4;
    if (size > data.size() - at) return false;
    *out = std::string_view(reinterpret_cast<const char*>(data.data() + at), size);
    at += size;
    return true;
  };
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string_view key, value;
    if (!field(&key) || !field(&value)) return {};
    if (key != kKey) continue;
    if (value.size() < 8 || (U32(reinterpret_cast<const unsigned char*>(value.data())) & 0xFF) != kVariantString)
      return {};
    const auto size = U32(reinterpret_cast<const unsigned char*>(value.data()) + 4);
    if (size > value.size() - 8) return {};
    const std::string method(value.substr(8, size));
    return method == "forward_plus" || method == "mobile" || method == "gl_compatibility" ? method : std::string();
  }
  return "forward_plus";
}

}  // namespace

std::string GodotRenderingMethod(const std::string& pck) {
  constexpr std::uint32_t kMagic = 0x43504447;  // "GDPC"
  constexpr std::uint32_t kDirectoryEncrypted = 1u << 0, kSparseBundle = 1u << 2;
  constexpr std::uint32_t kFileEncrypted = 1u << 0, kFileRemoved = 1u << 1;
  constexpr std::uint32_t kMostFiles = 1000000;
  constexpr std::uint64_t kMostDirectoryBytes = 64ull * 1024 * 1024;
  constexpr std::uint64_t kMostProjectBytes = 4ull * 1024 * 1024;
  Program file(pck);
  unsigned char head[40] = {};
  if (!file.ReadAt(0, head, sizeof(head)) || U32(head) != kMagic) return {};
  // Pack format 2 is Godot 4.0 to 4.3 (the directory right after the header), 3 and 4 are Godot 4.4 on (the header
  // says where the directory is). Godot 3's format 1 has no --rendering-driver to choose.
  const auto version = U32(head + 4);
  if (version < 2 || version > 4 || U32(head + 8) != 4) return {};
  const auto flags = U32(head + 20);
  if (flags & (kDirectoryEncrypted | kSparseBundle)) return {};
  // Offsets relative to the pack or to the file are the same in a standalone pack, which starts at 0.
  const auto file_base = U32(head + 24) | (static_cast<std::uint64_t>(U32(head + 28)) << 32);
  const auto directory = version == 2 ? 32 + 16 * 4 : U32(head + 32) | (static_cast<std::uint64_t>(U32(head + 36)) << 32);
  PackCursor cursor(file, directory);
  std::uint32_t count = 0;
  if (!cursor.U32(&count) || count > kMostFiles) return {};
  for (std::uint32_t i = 0; i < count && cursor.read() < kMostDirectoryBytes; ++i) {
    std::uint32_t length = 0, entry_flags = 0;
    std::uint64_t offset = 0, size = 0;
    unsigned char md5[16];
    if (!cursor.U32(&length) || length > 4096) return {};
    std::string path(length, '\0');
    if (!cursor.Bytes(path.data(), length) || !cursor.U64(&offset) || !cursor.U64(&size) || !cursor.Bytes(md5, 16) ||
        !cursor.U32(&entry_flags))
      return {};
    path.erase(path.find_last_not_of('\0') + 1);  // padded to 4 bytes
    if (path != "res://project.binary" && path != "project.binary") continue;
    if (entry_flags & kFileRemoved) continue;
    if ((entry_flags & kFileEncrypted) || size > kMostProjectBytes) return {};
    std::vector<unsigned char> data(static_cast<std::size_t>(size));
    if (!file.ReadAt(file_base + offset, data.data(), data.size())) return {};
    return ProjectRenderingMethod(data);
  }
  return {};
}

MfcImports FindMfcImports(const std::string& install_root) {
  MfcImports out;
  std::size_t seen = 0;
  ScanMfc(fs::path(install_root), std::string(), 0, &out, &seen);
  out.programs_read = seen;
  return out;
}

std::string UnityGameProgram(const std::string& install_root, const std::string& executable) {
  const auto slash = executable.rfind('/');
  const std::string folder = slash == std::string::npos ? std::string() : executable.substr(0, slash);
  const auto file = slash == std::string::npos ? executable : executable.substr(slash + 1);
  const auto directory = fs::path(install_root) / folder;
  return UnityPlayerBeside(directory, Entries(directory), folder, Lower(file));
}

std::string SourceGameProgram(const std::string& install_root, const std::string& executable) {
  const auto slash = executable.rfind('/');
  const std::string folder = slash == std::string::npos ? std::string() : executable.substr(0, slash);
  const auto file = slash == std::string::npos ? executable : executable.substr(slash + 1);
  const auto directory = fs::path(install_root) / folder;
  const auto here = Entries(directory);
  // As ProbeGame decides: a Unity program, an Unreal one or one without bin/engine.dll beside it is no Source game.
  const auto lower_file = Lower(file);
  if (Find(here, "unityplayer.dll", false) || Find(here, LowerStem(lower_file) + "_data", true) ||
      EndsWith(lower_file, "-shipping.exe") || UnrealLauncher(directory, here, lower_file))
    return {};
  const auto bin = Find(here, "bin", true);
  if (!bin || !Find(Entries(directory / *bin), "engine.dll", false)) return {};
  return SourceWin64Beside(directory, here, folder, lower_file);
}

std::string GameProgramInstead(const std::string& install_root, const std::string& executable) {
  auto program = UnrealGameProgram(install_root, executable);
  if (program.empty()) program = UnityGameProgram(install_root, executable);
  return program.empty() ? SourceGameProgram(install_root, executable) : program;
}

std::string UnrealGameProgram(const std::string& install_root, const std::string& executable) {
  const fs::path root(install_root);
  const auto slash = executable.rfind('/');
  const std::string folder = slash == std::string::npos ? std::string() : executable.substr(0, slash);
  const auto file = slash == std::string::npos ? executable : executable.substr(slash + 1);
  const auto lower_file = Lower(file);
  const auto here = Entries(root / folder);
  // As ProbeGame decides: a Unity program beside an Engine folder is Unity's.
  if (Find(here, "unityplayer.dll", false) || Find(here, LowerStem(lower_file) + "_data", true)) return {};
  if (!UnrealLauncher(root / folder, here, lower_file)) return {};
  return FindShipping(root, folder, LowerStem(lower_file));
}

bool TakenForUnrealBefore(const std::string& install_root, const std::string& executable) {
  const fs::path root(install_root);
  const auto slash = executable.rfind('/');
  const std::string folder = slash == std::string::npos ? std::string() : executable.substr(0, slash);
  const auto lower_file = Lower(slash == std::string::npos ? executable : executable.substr(slash + 1));
  const auto here = Entries(root / folder);
  // The rule before: any program but an installer or a Shipping program beside an Engine folder, Unity's aside.
  if (EndsWith(lower_file, "-shipping.exe") || !Find(here, "engine", true) ||
      std::any_of(std::begin(kInstallerWords), std::end(kInstallerWords),
                  [&](const char* word) { return lower_file.find(word) != std::string::npos; }) ||
      Find(here, "unityplayer.dll", false) || Find(here, LowerStem(lower_file) + "_data", true))
    return false;
  return !UnrealLayout(root / folder, here);
}

bool ProgramUsesPhysx(const std::string& install_root, const std::string& executable) {
  const auto facts = ReadPe((fs::path(install_root) / executable).string(), true);
  if (!facts.valid) return false;
  // The loader, or one of the PhysX 2 SDK's libraries that only a program using the loader links (Singularity imports
  // PhysXExtensions.dll and loads PhysXLoader.dll itself, at run time).
  for (const auto* list : {&facts.imports, &facts.delay_imports})
    for (const char* library : {"physxloader.dll", "physxextensions.dll", "nxcooking.dll", "physxcooking.dll"})
      if (std::find(list->begin(), list->end(), library) != list->end()) return true;
  return false;
}

bool ProgramDrawsWithOpenGLOnly(const std::string& install_root, const std::string& executable) {
  const auto facts = ReadPe((fs::path(install_root) / executable).string());
  if (!facts.valid) return false;
  std::set<std::string> apis;
  AddImports(facts, &apis);
  return apis == std::set<std::string>{"opengl"};
}

namespace {

// Whether a program itself looks like a game: what it imports or names, not the libraries beside it (a crash reporter
// sits next to the game's DLLs). A game may load its graphics at run time, so the names inside it count too.
bool ProgramLooksLikeGame(const fs::path& root, const std::string& relative, const PeFacts& facts) {
  const auto path = root / relative;
  std::set<std::string> apis;
  AddImports(facts, &apis);
  for (const auto& name : facts.delay_imports) {
    for (const auto& [library, api] : Libraries())
      if (name == library) apis.insert(api);
    if (name == "ddraw.dll") apis.insert("ddraw");
  }
  std::string engine;
  ScanNames(path.string(), &apis, &engine);
  if (!apis.empty() || !engine.empty()) return true;
  const auto has = [](const std::vector<std::string>& list, const char* name) {
    return std::find(list.begin(), list.end(), name) != list.end();
  };
  if (has(facts.imports, "unityplayer.dll") || has(facts.delay_imports, "unityplayer.dll")) return true;
  const auto stem = LowerStem(Lower(path.filename().string()));
  if (stem == "java" || stem == "javaw" || EndsWith(stem, "-shipping")) return true;
  // Ren'Py 7.3 and earlier: the program at the top starts lib/windows-i686/<game>.exe, which only imports its Python.
  // Only that program: another one beside the game's renpy folder is a helper.
  const auto slash = relative.rfind('/');
  const auto folder = slash == std::string::npos ? std::string() : relative.substr(0, slash);
  const auto here = Entries(root / folder);
  return !Find(here, "renpy", true) && RenpyLayout(root, folder, here);
}

}  // namespace

// The folder names the title linked in the bottle's steamapps\common (prospero-win src/pw_steam_view.h): what Wine
// named the game by. Empty without a readable table.
static std::vector<std::string> SteamLibraryLinks(const std::string& prefix_dir) {
  std::vector<std::string> names;
  const auto table = fs::path(prefix_dir) / "drive_c/Program Files (x86)/Steam/steamapps/common/.pw-symlinks";
  std::error_code error;
  if (!fs::is_regular_file(fs::symlink_status(table, error))) return names;
  std::FILE* file = std::fopen(table.c_str(), "rb");
  if (!file) return names;
  char buffer[4096];
  const std::string text(buffer, std::fread(buffer, 1, sizeof(buffer), file));
  std::fclose(file);
  std::size_t at = 0;
  while (at < text.size()) {
    const auto end = std::min(text.find('\n', at), text.size());
    const auto line = text.substr(at, end - at);
    const auto tab = line.find('\t');
    if (tab != std::string::npos && IsProsperoSteamInstallDir(line.substr(0, tab))) names.push_back(line.substr(0, tab));
    at = end + 1;
  }
  return names;
}

// A path relative to the install root in one spelling: '/' separators, no "." or empty parts, lower case.
static std::string SameProgramKey(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  std::string key;
  std::size_t at = 0;
  while (at <= path.size()) {
    const auto end = std::min(path.find('/', at), path.size());
    const auto part = path.substr(at, end - at);
    if (!part.empty() && part != ".") key += (key.empty() ? "" : "/") + Lower(part);
    at = end + 1;
  }
  return key;
}

std::string TakeRefusedGameProgram(const std::string& prefix_dir, const std::string& console_root,
                                   const std::string& host_root, const std::string& own_program) {
  const auto note = fs::path(prefix_dir) / ".pw-exec-refused";
  std::error_code error;
  if (!fs::is_regular_file(fs::symlink_status(note, error))) return {};
  std::FILE* file = std::fopen(note.c_str(), "rb");
  if (!file) return {};  // stays, for a start that can read it
  char buffer[2048];
  std::string text(buffer, std::fread(buffer, 1, sizeof(buffer), file));
  const bool read_failed = std::ferror(file) != 0;
  std::fclose(file);
  if (read_failed) return {};
  // The program named, in the game's folder; empty for anything else.
  const auto named = [&]() -> std::string {
    static constexpr std::string_view kHeader = "pw-exec-refused 1\nimage=";
    if (text.rfind(kHeader, 0) != 0 || text.back() != '\n') return {};
    auto image = text.substr(kHeader.size(), text.size() - kHeader.size() - 1);
    if (image.find('\n') != std::string::npos) return {};
    // A title with [steam] shows the game to Wine in steamapps\common: the program is named there.
    auto root = console_root;
    while (!root.empty() && root.back() == '/') root.pop_back();
    for (const auto& name : SteamLibraryLinks(prefix_dir)) {
      const auto view = Lower(std::string(kProsperoSteamCommon) + "\\" + name + "\\");
      if (image.size() > view.size() && Lower(image.substr(0, view.size())) == view) {
        image = "Z:" + root + "/" + image.substr(view.size());
        break;
      }
    }
    std::replace(image.begin(), image.end(), '\\', '/');
    if (image.size() < 3 || Lower(image.substr(0, 3)) != "z:/") return {};
    image.erase(0, 2);  // Z:
    if (root.empty() || image.size() <= root.size() + 1 || image[root.size()] != '/' ||
        Lower(image.substr(0, root.size())) != Lower(root))
      return {};
    auto relative = image.substr(root.size() + 1);
    if (relative.empty() || relative.front() == '/' || relative.find("..") != std::string::npos) return {};
    if (!fs::is_regular_file(fs::symlink_status(fs::path(host_root) / relative, error))) return {};
    return relative;
  }();
  std::string program;
  if (!named.empty()) {
    const auto path = fs::path(host_root) / named;
    const auto facts = ReadPe(path.string(), true);
    if (!facts.valid) return {};  // stays: the drive may answer at a later start
    if (ProgramLooksLikeGame(host_root, named, facts)) program = named;
    // The game starting its own program again: a helper run of it, not a launcher handing over.
    if (!own_program.empty() && SameProgramKey(named) == SameProgramKey(own_program)) program.clear();
  }
  // One that can't be removed would say the same at every start, without another failed run.
  if (!fs::remove(note, error) || error) return {};
  return program;
}

GameProbe ProbeGame(const std::string& install_root, const std::string& executable, bool read_packages) {
  GameProbe probe;
  const fs::path root(install_root);
  const auto slash = executable.rfind('/');
  const std::string folder = slash == std::string::npos ? std::string() : executable.substr(0, slash);
  const std::string file = slash == std::string::npos ? executable : executable.substr(slash + 1);
  const auto lower_file = Lower(file);
  const std::string stem = EndsWith(lower_file, ".exe") ? file.substr(0, file.size() - 4) : file;
  const auto here = Entries(root / folder);
  const auto top = Entries(root);

  const auto program = ReadPe((root / executable).string());
  probe.dotnet = program.clr || std::count(program.imports.begin(), program.imports.end(), "mscoree.dll") > 0;
  probe.steam_stub = Lower(program.entry_section) == ".bind";
  if (probe.steam_stub) {
    const auto stub = InspectSteamStub((root / executable).string());
    probe.steam_stub_supported = stub.kind == SteamStubKind::kSupported;
    probe.steam_stub_detail = stub.detail;
  }
  // Unpacked earlier: the program no longer starts in ".bind", but the original Playden kept beside it does.
  else if (std::error_code error; fs::is_regular_file(fs::symlink_status(root / (executable + ".orig"), error)))
    probe.steam_stub_unpacked = Lower(ReadPe((root / (executable + ".orig")).string()).entry_section) == ".bind";
  probe.shared_section = program.unaligned_shared;
  probe.x64 = program.pe64;
  probe.console_program = program.console_program;
  probe.watcom = !program.pe64 && RunsWatcomRuntime(root / folder, ReadPe((root / executable).string(), true));
  for (const auto* list : {&program.imports, &program.delay_imports})
    for (const auto& name : *list)
      if (name.rfind("qt5webkit", 0) == 0 || name.rfind("qt5webengine", 0) == 0 || name.rfind("qt6webengine", 0) == 0)
        probe.web_view = true;
  AddImports(program, &probe.apis);
  probe.imports_graphics = !probe.apis.empty();
  for (const auto& [name, directory] : here)
    if (!directory && EndsWith(Lower(name), ".dll")) AddImports(ReadPe((root / folder / name).string()), &probe.apis);
  std::string marked_engine;
  bool steam_drm_ipc = false;
  ScanNames((root / executable).string(), &probe.apis, &marked_engine, &probe.unreal5, &steam_drm_ipc);
  // Both stripped and completed CEG binaries carry STEAM_DRM_IPC and need steam-ceg.exe at launch, also when the
  // handshake is in a library the program imports.
  probe.steam_ceg = steam_drm_ipc || !SteamDrmLibraries(root, folder, program.imports).empty();

  if (marked_engine.empty() && lower_file == "scummvm.exe") {
    // ScummVM (Myst: Masterpiece Edition and other packaged releases) draws with OpenGL through SDL, which loads
    // opengl32 at run time, so the program names no graphics library (#440). Its own name says more than the files
    // beside it.
    probe.engine = "scummvm";
  } else if (const auto unity = Find(here, "unityplayer.dll", false); unity || Find(here, Lower(stem) + "_data", true)) {
    probe.engine = "unity";
    probe.il2cpp = Find(here, "gameassembly.dll", false).has_value();
    probe.legacy_unity = !unity;
    if (probe.legacy_unity)
      if (const auto data = Find(here, Lower(stem) + "_data", true)) probe.unity_major = UnityMajorVersion(root / folder / *data);
    if (unity) ScanNames((root / folder / *unity).string(), &probe.apis);
    probe.unity_program = UnityPlayerBeside(root / folder, here, folder, lower_file);
  } else if (EndsWith(lower_file, "-shipping.exe") || UnrealLauncher(root / folder, here, lower_file)) {
    probe.engine = "unreal";
    if (!EndsWith(lower_file, "-shipping.exe")) {
      probe.unreal_program = FindShipping(root, folder, LowerStem(lower_file));
      // The root program is only a launcher: the engine version is in the Shipping program.
      std::set<std::string> shipping_apis;
      if (!probe.unreal_program.empty())
        ScanNames((root / probe.unreal_program).string(), &shipping_apis, nullptr, &probe.unreal5);
    }
  } else if (const auto bin = Find(here, "bin", true); bin && Find(Entries(root / folder / *bin), "engine.dll", false)) {
    probe.engine = "source";
    probe.source_program = SourceWin64Beside(root / folder, here, folder, lower_file);
  } else if (Find(here, "hw.dll", false) && Find(here, "valve", true)) {
    // GoldSrc (Half-Life and the games on its engine: Counter-Strike, Condition Zero, Team Fortress Classic): hl.exe
    // beside the engine's hw.dll and Half-Life's valve folder, which every one of them loads first.
    probe.engine = "goldsrc";
  } else if (Find(here, "data.win", false)) {
    probe.engine = "gamemaker";
  } else if (const auto pck = Find(here, Lower(stem) + ".pck", false)) {
    probe.engine = "godot";
    probe.godot_compatibility = GodotRenderingMethod((root / folder / *pck).string()) == "gl_compatibility";
  } else if (Find(here, "libhl.dll", false) || Find(here, "hlboot.dat", false)) {
    // HashLink (Heaps: Dead Cells) loads its graphics library at run time, from a .hdll next to the program.
    probe.engine = "hashlink";
    if (Find(here, "directx.hdll", false)) probe.apis.insert("d3d11");
    if (Find(here, "sdl.hdll", false)) probe.apis.insert("opengl");
  } else if (lower_file == "java.exe" || lower_file == "javaw.exe" ||
             (Find(here, "jre", true) && std::none_of(probe.apis.begin(), probe.apis.end(), [](const std::string& api) {
                return api.rfind("d3d", 0) == 0 || api == "dxgi";
              }))) {
    // Java (a bundled JRE, or a packr launcher beside one): LWJGL and libGDX load OpenGL at run time (Slay the Spire).
    // A program beside a JRE that names Direct3D itself is a native game with a Java side tool.
    probe.engine = "java";
  } else if (Find(here, "love.dll", false)) {
    probe.engine = "love";  // LÖVE draws with OpenGL through SDL, which it loads at run time
  } else if (const auto nw = Find(here, "nw.dll", false)) {
    probe.engine = "nwjs";  // NW.js (RPG Maker MV and MZ): Chromium with Node
    probe.engine_version = ResourceVersion((root / folder / *nw).string());
  } else if (Find(here, "nw.pak", false)) {
    probe.engine = "nwjs";  // node-webkit before NW.js 0.13 (CrossCode's demo): Chromium built into the program
  } else if (std::any_of(here.begin(), here.end(), [&](const auto& entry) {
               if (!entry.second) return false;
               const auto inside = Entries(root / folder / entry.first);
               return std::any_of(inside.begin(), inside.end(),
                                  [](const auto& file) { return !file.second && EndsWith(Lower(file.first), ".pk3"); });
             })) {
    probe.engine = "idtech3";  // Quake III Arena's engine and its heirs: data in .pk3 files one folder down
  } else if (RenpyLayout(root, folder, here)) {
    probe.engine = "renpy";  // Ren'Py draws with OpenGL through SDL, which its Python loads at run time
  } else if (marked_engine.empty() && !probe.imports_graphics && MonoGameDesktopGL(root / folder, here, probe)) {
    // A .NET Framework program that names XNA's parts stays "xna": it is the game, not a .NET launcher.
    probe.engine = "monogame";
  } else if (marked_engine.empty() && probe.dotnet && !probe.imports_graphics && Find(here, "fna.dll", false)) {
    // FNA is XNA's reimplementation. A program that leaves the game to a library of its own names nothing of it
    // (Amorous.Game.Windows.exe, whose game is in Amorous.Game.dll, #1564).
    probe.engine = "xna";
    probe.xna_from_folder = true;
  } else {
    probe.engine = marked_engine;
    if (marked_engine == "xna" && MonoGameWindowsDX(here)) {
      probe.monogame_directx = true;
      probe.apis.insert("d3d11");
    }
  }
  if (probe.engine != "unreal") probe.unreal5 = false;  // the mark only means Unreal 5 in an Unreal game
  if (probe.unreal5 && read_packages) {
    const auto paks = UnrealPaks(root, probe.unreal_program.empty() ? executable : probe.unreal_program);
    const auto formats = paks.empty() ? std::set<std::string>() : UnrealShaderFormats(paks);
    probe.unreal_sm5_only = formats.count("PCD3D_SM5") && !formats.count("PCD3D_SM6");
  }
  for (const auto* entries : {&here, &top}) {
    if (Find(*entries, "easyanticheat", true)) probe.easy_anticheat = true;
    if (Find(*entries, "battleye", true)) probe.battleye = true;
  }
  probe.anticheat = probe.easy_anticheat || probe.battleye;
  return probe;
}

namespace {
// A Unity before 2017.2 that starts on Direct3D 9: Unity 4 and earlier, or a version that can't be read.
bool LegacyDirect3D9(const GameProbe& probe) { return probe.legacy_unity && probe.unity_major < 5; }
}  // namespace

bool GoldSrcProgram(const std::string& install_root, const std::string& executable) {
  const auto slash = executable.rfind('/');
  const auto here = Entries(fs::path(install_root) / (slash == std::string::npos ? std::string() : executable.substr(0, slash)));
  return Find(here, "hw.dll", false) && Find(here, "valve", true);
}

std::string GoldSrcControllerLayout() {
  const auto* wasd = FindControllerLayoutTemplate("wasd-mouse");
  ControllerLayout layout;
  if (!wasd || !ParseControllerLayout(wasd->text, &layout, nullptr)) return {};
  auto& buy = layout[LayoutInput::kTouchpadRight];
  buy.set = true;
  buy.target = KeyTarget({"b"});
  return SerializeControllerLayout(layout);
}

bool WatcomProgram(const std::string& path) {
  return RunsWatcomRuntime(fs::path(path).parent_path(), ReadPe(path, true));
}

int DefaultsRevision(std::string_view engine) {
  engine = engine.substr(0, engine.find_first_of(", "));
  if (engine == "nwjs") return 2;  // 1: low-end device mode and a larger V8 heap. 2: low-end device mode gone
  // 1: XNA's name alone no longer makes a .NET launcher the game (Borderlands 2). 2: the profile turns Wine's d3d11 off
  // (ProfileDllOverrides), so an XNA game set up before is published again. 3: MonoGame's WindowsDX build, which names
  // XNA's parts too, gets DXVK (Star Singularity, #1521).
  if (engine == "xna") return 3;
  // 1: Unreal needs Unreal's own folders beside Engine (UnrealLayout), so a game set up before is read again: another
  // engine's root program beside an "engine" folder (Cyberpunk 2077's REDprelauncher.exe, #1163) is not Unreal's.
  // 2 (Unreal 5): one cooked with Shader Model 5 only on vkd3d-proton starts without -dx12, on the renderer its
  // project picks (#1526).
  if (engine == "unreal5") return 2;
  if (engine == "unreal") return 1;
  // 1: a Godot 4 project on the Compatibility renderer is told apart (godot-compatibility), so it stays on OpenGL
  // instead of being sent to Vulkan, which makes Godot use Forward+ and quit (MONOMOON, #1328).
  if (engine == "godot") return 1;
  // 1: a program that draws nothing and imports a Qt web view only starts the game (Fahrenheit Remastered, #1197), so a
  // game set up before with no engine is read once for the game's own program. 2: Ren'Py is detected (it names no
  // graphics library, so it got DXVK and stopped with "No matching GL pixel format available": Roadwarden, #960, #1232),
  // so a game set up before with no engine is read once more for it. 3: MonoGame's DesktopGL build is detected (Stardew
  // Valley, #1224); a game set up at 2 (Ren'Py's) had no engine either, so it is read once more for MonoGame. 4: ScummVM
  // is detected by its program (Myst: Masterpiece Edition, #440), so one set up at 3 is read once more for it.
  // 5: MonoGame's DesktopGL build with SDL2.dll in an x64 or x86 folder (Quaver, #1607), and a .NET program with FNA.dll
  // beside it (Amorous, #1564).
  if (engine == "unknown") return 5;
  return 0;
}

GameDefaults DefaultsFor(const GameProbe& probe, const RuntimeAbilities& runtime) {
  GameDefaults out;
  const auto has = [&](const char* api) { return probe.apis.count(api) != 0; };
  // Direct3D 12 also loads dxgi, so dxgi alone doesn't mean an older Direct3D the game can fall back to.
  const bool older_direct3d = has("d3d8") || has("d3d9") || has("d3d10") || has("d3d11");
  const bool direct3d = older_direct3d || has("dxgi");
  // Soft refusals: the detection is broad (a .NET launcher in front of a native game), so the
  // engine defaults below are still worked out for a player who tries anyway.
  std::string soft;
  if (probe.shared_section && !runtime.shared_sections)
    soft = "This game's program needs a shared memory section the PS5 can't map yet.";
  else if (probe.dotnet && !runtime.wine_mono)
    soft = "This game needs .NET, which Playden's runtime kit doesn't include yet.";
  if (probe.steam_ceg && (!runtime.helper_process || !runtime.steam_library_path)) {
    out.refusal = "This game's program has Steam CEG DRM, which needs a newer version of the runtime kit.";
  } else if (probe.steam_stub && !probe.steam_stub_supported) {
    out.refusal = "This game's program has Steam DRM in a form Playden can't unpack yet.";
  } else if (probe.engine == "nwjs") {
    // Chromium starts helper processes, which a PS5 title can't, so everything runs in the game's
    // process. There Chromium reserves 64 GB of address space, which the kit's high area may now hold.
    // ANGLE draws WebGL with Direct3D 11. 64-bit NW.js plays (Look Outside, NW.js 0.94), and so does a recent 32-bit
    // one (Alabaster Dawn's demo, NW.js 0.86). Older 32-bit builds don't play yet (OMORI, from 2017, opens a black
    // window; CrossCode's demo, node-webkit 0.8, crashes at start), but they start like the others. V8 runs out of heap
    // at about 124 MiB without the larger limit in a 32-bit game. A game loading hundreds of files at once needs the
    // kit's direct-memory sections (Wine 0976); --enable-low-end-device-mode in Extra arguments also avoids those failed
    // loads, if a game has to turn them off.
    out.graphics = "dxvk";
    out.arguments = "--single-process --in-process-gpu --no-sandbox --disable-gpu-sandbox --disable-breakpad "
                    "--js-flags=--max-old-space-size=1024";
    // On an older runtime the game hangs before its first frame in the default Xbox controller mode.
    if (!runtime.driver_threads)
      out.refusal = "This game runs on NW.js (a built-in web browser), which this runtime kit can't start yet.";
  } else if (probe.engine == "unity") {
    // Unity also names d3d12 and Vulkan; D3D11 is the path DXVK covers. Unity 4 and earlier (Hexcells,
    // Thomas Was Alone) draw with Direct3D 9, where D3D11 was a player option. Unity 5 builds may leave
    // Direct3D 9 out ("Forced GfxDevice 'Direct3D 9' was not built", I Can't Believe It's Not Gambling, 5.6) and
    // draw on D3D11 (140, 5.3); a Unity before 2017.2 whose version can't be read keeps Direct3D 9.
    out.graphics = "dxvk";
    out.arguments = LegacyDirect3D9(probe) ? "-force-d3d9 {resolution}" : "-force-d3d11 {resolution}";
    out.resolution_arguments = "-screen-width {w} -screen-height {h}";
  } else if (probe.engine == "unreal") {
    // Unreal 4 draws on DXVK. Unreal 5 projects are often Direct3D 12 only ("Unable to launch with RHI 'DirectX
    // 11'"), so they get vkd3d-proton, which turns -dx11 into -dx12 (game_settings.cpp). One cooked with Shader Model 5
    // only may allow either renderer or just one (unreal_sm5_only): it gets no renderer argument, so it starts on the
    // one its project picks, with both DXVK and vkd3d-proton there (Drunken Goddess Reflux, #1526).
    out.graphics = "dxvk";
    // Not for an Unreal 3 program built with C++/CLI that imports Direct3D itself (A Story About My Uncle's
    // ASAMU-Win32-Shipping.exe, #934): with -dx11 it starts UE3ShaderCompileWorker.exe, which the console can't, and quits.
    out.arguments = probe.dotnet && probe.imports_graphics ? "" : "-dx11";
    if (probe.unreal5 && runtime.vkd3d_proton) {
      out.d3d12 = "vkd3d-proton";
      if (probe.unreal_sm5_only && out.arguments == "-dx11") out.arguments.clear();
    }
  } else if (probe.engine == "source") {
    out.graphics = "dxvk";
    out.arguments = "{resolution}";
    out.resolution_arguments = "-w {w} -h {h}";
  } else if (probe.engine == "goldsrc") {
    // GoldSrc draws with OpenGL (hw.dll); its menus take only a mouse and the game no Xbox controller, so neither stick
    // moved the pointer in Counter-Strike's menu with the default controls (#739).
    out.graphics = "opengl";
    out.controller = "keyboard";
    out.controller_layout = GoldSrcControllerLayout();
  } else if (probe.engine == "hashlink") {
    // Dead Cells: Automatic graphics stopped with "Failed to initialize DirectX driver"; DXVK draws it.
    out.graphics = has("d3d11") ? "dxvk" : "opengl";
  } else if (probe.engine == "xna") {
    // Automatic graphics leave FNA without a GL pixel format ("No matching GL pixel format available").
    // Wine Mono's FNA3D would still pick Wine's Direct3D 11: the profile turns it off (ProfileDllOverrides).
    // MonoGame's WindowsDX build draws with Direct3D 11 only: without d3d11.dll it stops at "Failed to create graphics
    // device!" (Star Singularity, #1521), and under DXVK it draws (Rogue Heroes, #706).
    out.graphics = probe.monogame_directx ? "dxvk" : "opengl";
  } else if (probe.engine == "love" || probe.engine == "sil" || probe.engine == "java" || probe.engine == "renpy" ||
             probe.engine == "monogame" || probe.engine == "scummvm") {
    // SIL (FTL) draws with OpenGL though its program also names Direct3D 11; under DXVK it
    // quits right after setting up video. Ren'Py under DXVK gets no GL pixel format (#1232). MonoGame DesktopGL under
    // DXVK stops at "Failed to create graphics device!" (Stardew Valley, #1224). ScummVM under DXVK quits with "Could not
    // load any graphics mode" (#440).
    out.graphics = "opengl";
  } else if (probe.engine == "idtech3") {
    // id Tech 3 copies the OpenGL extension list into a fixed buffer; Mesa's is far longer than any
    // of 2001 and overflows it (Return to Castle Wolfenstein faults reading "rev " as an address).
    out.graphics = "opengl";
    out.environment = "MESA_EXTENSION_MAX_YEAR=2001";
  } else if (probe.engine == "godot") {
    out.graphics = "opengl";
    out.arguments = "--rendering-driver opengl3";
  } else if (has("d3d12") && runtime.vkd3d_proton) {
    // vkd3d-proton presents through DXVK's dxgi, so the game gets DXVK as well. A game that also imports an
    // older Direct3D still asks for Direct3D 12 first (Mina the Hollower with d3d9, Ghosts 'n Goblins with d3d11)
    // and falls back to software rendering or stops on Wine's own; one that picks the older one still gets DXVK.
    out.graphics = "dxvk";
    out.d3d12 = "vkd3d-proton";
  } else if (direct3d || probe.engine == "gamemaker") {
    out.graphics = "dxvk";
  } else if (has("opengl")) {
    out.graphics = "opengl";
  } else if (has("d3d12")) {
    out.refusal = "This game needs Direct3D 12, which this runtime kit can't draw yet.";
  } else if (probe.engine.empty() && probe.apis.empty()) {
    // Nothing names a graphics library: it is loaded at run time (Alan Wake's d3d9). Automatic means Wine's own
    // Direct3D, which can't get an OpenGL context on the console, so DXVK covers the likeliest case.
    out.graphics = "dxvk";
  }
  // Watcom's runtime saves and reloads FS (push fs / pop fs around its allocator). On the native WoW64 CPU the
  // reloaded selector's base is not the thread's TEB, and the next FS access faults (Fallout, at its start; Jedi Knight,
  // at its smackw32.DLL's); the translator keeps FS on the TEB.
  if (probe.watcom) out.cpu = "translator";
  out.steam_ceg = probe.steam_ceg;
  if (out.refusal.empty() && !soft.empty()) {
    out.refusal = std::move(soft);
    out.refusal_soft = true;
  }
  std::string facts = probe.engine;
  if (probe.unreal5) facts += "5";
  if (probe.il2cpp) facts += facts.empty() ? "il2cpp" : "-il2cpp";
  if (LegacyDirect3D9(probe)) facts += "-legacy";
  else if (probe.legacy_unity) facts += "-legacy5";
  if (!probe.engine_version.empty()) facts += "," + probe.engine + "-" + probe.engine_version;
  if (probe.godot_compatibility) facts += ",godot-compatibility";
  for (const auto& api : probe.apis) facts += (facts.empty() ? "" : ",") + api;
  // An Unreal 5 game names both renderers; this says which one it starts on, or that its project picks (dx11-12).
  if (probe.unreal5)
    facts += out.d3d12.empty() ? ",dx11" : probe.unreal_sm5_only && out.arguments.empty() ? ",dx11-12" : ",dx12";
  // Each anti-cheat has its own fact, so the details page can name it (#1418). A summary from before has "anticheat".
  if (probe.easy_anticheat) facts += (facts.empty() ? "" : ",") + std::string("easy-anti-cheat");
  if (probe.battleye) facts += (facts.empty() ? "" : ",") + std::string("battleye");
  if (probe.shared_section) facts += (facts.empty() ? "" : ",") + std::string("shared-section");
  if (probe.watcom) facts += (facts.empty() ? "" : ",") + std::string("watcom");
  if (probe.steam_ceg) facts += (facts.empty() ? "" : ",") + std::string("steam-ceg");
  if (probe.steam_stub || probe.steam_stub_unpacked) facts += (facts.empty() ? "" : ",") + std::string("steam-stub");
  out.summary = (facts.empty() ? "unknown" : facts) + " graphics=" + out.graphics;
  return out;
}

std::string DetectedLabel(const std::string& summary) {
  const auto space = summary.find(" graphics=");
  if (space == std::string::npos) return {};
  const auto graphics = summary.substr(space + 10);
  std::set<std::string> facts;
  for (std::size_t start = 0; start < space;) {
    const auto end = std::min(summary.find(',', start), space);
    facts.insert(summary.substr(start, end - start));
    start = end + 1;
  }
  // Nothing detected: the graphics value is a default, not something the game's files said.
  if (facts.count("unknown")) return {};
  std::string engine;
  for (const auto& [id, name] : std::initializer_list<std::pair<const char*, const char*>>{
           {"unity", "Unity"}, {"unity-il2cpp", "Unity"}, {"unity-legacy", "Unity"}, {"unity-legacy5", "Unity"},
           {"unreal", "Unreal Engine"}, {"unreal5", "Unreal Engine 5"}, {"source", "Source"}, {"goldsrc", "GoldSrc"},
           {"gamemaker", "GameMaker"}, {"godot", "Godot"}, {"love", "L\xC3\x96VE"}, {"nwjs", "NW.js"}, {"sil", "SIL"},
           {"idtech3", "id Tech 3"}, {"hashlink", "HashLink"}, {"xna", "XNA"}, {"java", "Java"}, {"renpy", "Ren'Py"},
           {"monogame", "MonoGame"}, {"scummvm", "ScummVM"}})
    if (facts.count(id)) engine = name;
  for (const auto& fact : facts)
    if (engine == "NW.js" && fact.rfind("nwjs-", 0) == 0) engine += " " + fact.substr(5);
  std::string api;
  if (graphics == "opengl") api = "OpenGL";
  else if (graphics == "dxvk" && engine == "Unreal Engine 5")
    api = facts.count("dx11-12") ? "Direct3D 11 and 12" : facts.count("dx12") ? "Direct3D 12" : "Direct3D 11";
  else if (graphics == "dxvk" && facts.count("d3d12") && engine != "Unity" && engine != "Unreal Engine")
    // Direct3D 12 also loads dxgi; a game that names both 11 and 12 can draw with either.
    api = facts.count("d3d11") ? "Direct3D 11 and 12" : "Direct3D 12";
  else if (graphics == "dxvk")
    api = facts.count("unity-legacy") ? "Direct3D 9"
              : facts.count("d3d11") || facts.count("dxgi") || engine == "Unity" || engine == "Unreal Engine" ||
                  engine == "GameMaker"
              ? "Direct3D 11"
              : facts.count("d3d10") ? "Direct3D 10" : facts.count("d3d9") ? "Direct3D 9"
              : facts.count("d3d8") ? "Direct3D 8" : "Direct3D";
  // DXVK without an engine or a Direct3D library named (only anti-cheat, DRM or shared-section facts) is the default
  // too.
  if (engine.empty()) return api == "Direct3D" ? std::string() : api;
  return api.empty() ? engine : engine + " · " + api;
}

bool SummaryHasFact(std::string_view summary, std::string_view fact) {
  summary = summary.substr(0, summary.find(' '));
  for (std::size_t start = 0; start <= summary.size();) {
    const auto end = std::min(summary.find(',', start), summary.size());
    if (summary.substr(start, end - start) == fact) return true;
    start = end + 1;
  }
  return false;
}

std::string ProtectionLabel(std::string_view summary) {
  std::string label;
  const auto add = [&label](const char* name) { label += (label.empty() ? "" : " \xC2\xB7 ") + std::string(name); };
  if (SummaryHasFact(summary, "steam-ceg")) add("Steam CEG");
  if (SummaryHasFact(summary, "steam-stub")) add("SteamStub");
  const bool eac = SummaryHasFact(summary, "easy-anti-cheat"), battleye = SummaryHasFact(summary, "battleye");
  if (eac) add("Easy Anti-Cheat");
  if (battleye) add("BattlEye");
  if (!eac && !battleye && SummaryHasFact(summary, "anticheat")) add("Easy Anti-Cheat or BattlEye");
  return label;
}

namespace {

// The Windows programs under install_root that keep(path, relative) picks, relative to it with '/' separators, in a
// bounded walk sorted case-insensitively: at most 64 programs, 4 folders deep, without symlinks, hidden folders or
// redistributables. complete, when given, says whether every program the walk could reach was read (none left past
// the 64).
template <typename Keep>
std::vector<std::string> FindExecutables(const std::string& install_root, Keep keep, bool* complete = nullptr) {
  if (complete) *complete = true;
  static const std::set<std::string> kSkipped = {"_commonredist", "__installer", "redist", "redistributables",
                                                 "directx", "vcredist", "dotnet", "support", "$pluginsdir"};
  std::vector<std::string> found;
  if (install_root.empty()) return found;
  const fs::path root(install_root);
  std::vector<std::pair<std::string, int>> folders = {{"", 0}};
  std::size_t scanned = 0;
  constexpr int kMaxDepth = 4;
  constexpr std::size_t kMaxPrograms = 64;
  for (std::size_t next = 0; next < folders.size(); ++next) {
    if (scanned >= kMaxPrograms && (!complete || !*complete)) break;
    const auto [folder, depth] = folders[next];
    auto entries = Entries(folder.empty() ? root : root / folder);
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return Lower(a.first) < Lower(b.first); });
    for (const auto& [name, is_dir] : entries) {
      const auto relative = folder.empty() ? name : folder + "/" + name;
      if (is_dir) {
        if (depth < kMaxDepth && !name.empty() && name.front() != '.' && !kSkipped.count(Lower(name)))
          folders.emplace_back(relative, depth + 1);
      } else if (EndsWith(Lower(name), ".exe")) {
        if (scanned >= kMaxPrograms) {
          if (complete) *complete = false;
          continue;
        }
        ++scanned;
        if (keep((root / relative).string(), relative)) found.push_back(relative);
      }
    }
  }
  return found;
}

}  // namespace

std::vector<std::string> FindSteamCegExecutables(const std::string& install_root) {
  const fs::path root(install_root);
  std::vector<std::string> found;
  std::set<std::string> seen;  // lower case: two programs can import the same library
  std::map<std::string, bool> scanned;
  const auto add = [&](const std::string& relative) {
    if (seen.insert(Lower(relative)).second) found.push_back(relative);
  };
  FindExecutables(install_root, [&](const std::string& path, const std::string& relative) {
    if (CarriesSteamDrmIpc(path)) add(relative);
    const auto slash = relative.rfind('/');
    const auto folder = slash == std::string::npos ? std::string() : relative.substr(0, slash);
    for (const auto& library : SteamDrmLibraries(root, folder, ReadPe(path).imports, &scanned)) add(library);
    return false;  // collected above, with the libraries after their program
  });
  return found;
}

std::string ProgramLibrariesKey(std::string_view program) {
  std::string key(program);
  for (auto& letter : key) letter = letter == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
  return key;
}

std::map<std::string, std::vector<std::string>> LibrariesBesidePrograms(const std::string& install_root,
                                                                        const std::vector<std::string>& programs) {
  const fs::path root(install_root);
  std::map<std::string, std::vector<std::string>> found;
  std::map<std::string, std::vector<std::string>> folders;  // a folder two programs share is listed once
  for (const auto& program : programs) {
    std::string relative = program;
    std::replace(relative.begin(), relative.end(), '\\', '/');
    const auto key = ProgramLibrariesKey(relative);
    if (relative.empty() || relative.front() == '/' || ("/" + relative + "/").find("/../") != std::string::npos ||
        found.count(key))
      continue;
    const auto slash = relative.rfind('/');
    const auto folder = slash == std::string::npos ? std::string() : relative.substr(0, slash);
    auto listed = folders.find(folder);
    if (listed == folders.end()) {
      std::vector<std::string> libraries;
      for (const auto& [name, directory] : Entries(folder.empty() ? root : root / folder)) {
        const auto lower = Lower(name);
        if (!directory && EndsWith(lower, ".dll")) libraries.push_back(lower.substr(0, lower.size() - 4));
      }
      std::sort(libraries.begin(), libraries.end());
      listed = folders.emplace(folder, std::move(libraries)).first;
    }
    found.emplace(key, listed->second);
  }
  return found;
}

bool HasDenuvoLayout(const std::string& path) {
  // Section names Denuvo's protector draws from when it rebuilds a program, and that compilers and linkers don't use.
  // It shuffles them, so each program has its own set; read from 10 Denuvo programs (Maneater, Yakuza: Like a Dragon,
  // Sonic Frontiers, Mad Max, both Sonic Generations, both Metal Gear Solid V, SMT V: Vengeance, Sonic Racing
  // CrossWorlds), each of which has at least 4 of them.
  static const std::set<std::string> kDenuvoNames = {".arch",  ".xtext", ".xpdata", ".xtls",  ".xcode",   ".ecode",
                                                     ".sxdata", ".srdata", ".impdata", ".udata", ".debug$P", ".tls$",
                                                     ".text1", ".data2", ".trace",  ".link"};
  Program program(path);
  unsigned char dos[64];
  if (!program.ReadAt(0, dos, sizeof(dos)) || dos[0] != 'M' || dos[1] != 'Z') return false;
  const std::uint32_t pe = U32(dos + 0x3c);
  if (pe > 64u * 1024u * 1024u) return false;
  unsigned char header[24 + 20];
  if (!program.ReadAt(pe, header, sizeof(header)) || std::memcmp(header, "PE\0\0", 4) != 0) return false;
  const unsigned sections = U16(header + 6);
  const unsigned optional_size = U16(header + 20);
  const unsigned magic = U16(header + 24);
  if (sections == 0 || sections > 96 || optional_size < 96 || optional_size > 1024 || (magic != 0x10b && magic != 0x20b))
    return false;
  const std::uint32_t entry = U32(header + 24 + 16);
  std::vector<unsigned char> table(sections * 40u);
  if (!program.ReadAt(pe + 24 + optional_size, table.data(), table.size())) return false;
  // Where the import table (data directory 1) and, in a 64-bit program, the exception table (3) are.
  const unsigned directories = magic == 0x20b ? 112 : 96;
  unsigned char directory[4 * 8] = {};
  unsigned char declared[4] = {};  // NumberOfRvaAndSizes, right before the directories
  const bool has_directories = optional_size >= directories + sizeof(directory) &&
                               program.ReadAt(pe + 24 + directories - 4, declared, sizeof(declared)) &&
                               U32(declared) >= 4 &&
                               program.ReadAt(pe + 24 + directories, directory, sizeof(directory));
  const std::uint32_t imports = U32(directory + 1 * 8), exceptions = U32(directory + 3 * 8);
  std::set<std::string> names;
  std::string entry_section;
  unsigned blank = 0, rdata = 0, pdata = 0;
  bool entry_in_blank = false, imports_moved = false, exceptions_moved = false;
  for (unsigned i = 0; i < sections; ++i) {
    const auto* row = table.data() + i * 40;
    const std::string name(reinterpret_cast<const char*>(row), strnlen(reinterpret_cast<const char*>(row), 8));
    const std::uint32_t address = U32(row + 12), size = std::max(U32(row + 8), U32(row + 16));
    const auto holds = [address, size](std::uint32_t at) { return at >= address && at - address < size; };
    if (holds(entry)) {
      entry_section = name;
      entry_in_blank = name.empty() && (U32(row + 36) & 0x20000000u) != 0;  // IMAGE_SCN_MEM_EXECUTE
    }
    if (name.empty()) ++blank;
    // The ones after the compiler's own, which stay in front.
    if (name == ".rdata" && ++rdata > 1 && holds(imports)) imports_moved = true;
    if (name == ".pdata" && ++pdata > 1 && holds(exceptions)) exceptions_moved = true;
    if (kDenuvoNames.count(name)) names.insert(name);
  }
  // A protector that blanks its sections' names (DEATHLOOP, #1571) keeps the compiler's sections in front, adds its own
  // code without names and starts there, and puts the import and exception tables in a second ".rdata" and ".pdata".
  // All of it is asked for: other packers blank names too.
  if (magic == 0x20b && has_directories && blank >= 4 && entry_in_blank && imports_moved && exceptions_moved) return true;
  // A program that starts in its compiler's ".text", or outside its sections, isn't Denuvo's, whatever its sections are
  // called.
  return names.size() >= 4 && !entry_section.empty() && entry_section != ".text";
}

std::vector<std::string> FindDenuvoExecutables(const std::string& install_root, bool* complete) {
  bool unread = false;  // a program that can't be read may be a Denuvo one: its drive may be failing or going away
  auto found = FindExecutables(install_root, [&unread](const std::string& path, const std::string&) {
    if (unsigned char head[2]; Program(path).ReadSome(0, head, sizeof(head)) == 0 && Program(path).Size() != 0) unread = true;
    return HasDenuvoLayout(path);
  }, complete);
  if (complete && unread) *complete = false;
  return found;
}

bool UsesEpicServices(const std::string& install_root, const std::string& executable) {
  if (install_root.empty() || executable.empty()) return true;
  const fs::path root(install_root);
  if (unsigned char head[2]; Program((root / executable).string()).ReadSome(0, head, sizeof(head)) == 0) return true;
  // The scan reads kProbeScanBytes: a larger program may name Epic past it.
  if (std::error_code error; fs::file_size(root / executable, error) > kProbeScanBytes || error) return true;
  bool marks = false;
  std::set<std::string> ignored_apis;
  ScanNames((root / executable).string(), &ignored_apis, nullptr, nullptr, nullptr, &marks);
  if (marks) return true;
  // The SDK's library anywhere in the game: Unreal keeps it under Engine/Binaries/ThirdParty/EOSSDK, Unity under
  // <game>_Data/Plugins. Folders deeper than kEpicScanDepth aren't read; a walk cut short counts as found.
  std::vector<std::pair<std::string, int>> folders = {{"", 0}};
  for (std::size_t next = 0; next < folders.size(); ++next) {
    if (next >= kEpicScanFolders) return true;
    const auto [folder, depth] = folders[next];
    const auto entries = Entries(folder.empty() ? root : root / folder);
    // Entries lists at most 4096 of a folder's entries: the SDK's library may be past them.
    if (entries.size() >= 4096) return true;
    for (const auto& [name, is_dir] : entries) {
      const auto lower = Lower(name);
      if (is_dir) {
        if (depth < kEpicScanDepth) folders.emplace_back(folder.empty() ? name : folder + "/" + name, depth + 1);
      } else if (lower == "eossdk-win32-shipping.dll" || lower == "eossdk-win64-shipping.dll") {
        return true;
      }
    }
  }
  return false;
}

}  // namespace playden::runtime
