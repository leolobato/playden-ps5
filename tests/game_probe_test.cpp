#include "runtime/game_probe.h"
#include "runtime/controller_layout.h"
#include "runtime/redist_install.h"
#include "runtime/game_settings.h"

#include "steam_stub_fixture.h"
#include "runtime/steam_stub.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

#define CHECK(cond)                                                                     \
  do {                                                                                  \
    if (!(cond)) {                                                                      \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);     \
      std::exit(1);                                                                     \
    }                                                                                   \
  } while (0)

using namespace playden::runtime;
namespace fs = std::filesystem;

namespace {

struct PeSpec {
  bool pe64 = true;
  std::vector<std::string> imports;
  bool clr = false;
  bool bind_entry = false;   // entry point inside a ".bind" section (SteamStub)
  std::string text;          // bytes placed in the code section (names loaded at run time)
  std::size_t data_at = 0x1400;  // file offset of the section holding the import table
  bool shared_data = false;  // the data section is writable and shared, on 4 KB pages
  std::vector<std::string> delay_imports;  // delay-loaded DLLs (descriptors at RVA 0x2a00)
  std::string resource;      // the resource directory's bytes, at RVA 0x2c00 (at most 0x400)
  std::string code_section = ".text";  // the first section's name (Watcom's linker calls it BEGTEXT)
  std::uint32_t code_raw_size = 0x1000;  // the first section's SizeOfRawData
  std::uint32_t code_virtual_size = 0x1000;  // the first section's VirtualSize
  std::uint16_t subsystem = 2;  // IMAGE_SUBSYSTEM_WINDOWS_GUI; 3 is a command-line program
};

// Watcom's startup at a program's entry: a near jump over its banner (NFS3's Modern Patch, 0x4f7fa0).
const std::string kWatcomEntry =
    std::string("\xe9\xfb\xd8\x01\x00\x03\x10\x40\x00", 9) + "WATCOM C/C++32 Run-Time system. (c) Copyright";

void Put32(std::string* bytes, std::size_t at, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) (*bytes)[at + i] = static_cast<char>((value >> (8 * i)) & 0xff);
}
void Put16(std::string* bytes, std::size_t at, std::uint16_t value) {
  (*bytes)[at] = static_cast<char>(value & 0xff);
  (*bytes)[at + 1] = static_cast<char>(value >> 8);
}

void WritePe(const fs::path& path, const PeSpec& spec) {
  fs::create_directories(path.parent_path());
  const std::size_t optional_size = spec.pe64 ? 0xf0 : 0xe0;
  std::string bytes(spec.data_at + 0x1000, '\0');
  bytes[0] = 'M'; bytes[1] = 'Z'; Put32(&bytes, 0x3c, 0x40);
  bytes[0x40] = 'P'; bytes[0x41] = 'E';
  Put16(&bytes, 0x44, spec.pe64 ? 0x8664 : 0x014c);
  Put16(&bytes, 0x46, 2);
  Put16(&bytes, 0x54, static_cast<std::uint16_t>(optional_size));
  const std::size_t optional = 0x58;
  Put16(&bytes, optional, spec.pe64 ? 0x20b : 0x10b);
  Put32(&bytes, optional + 16, 0x1010);  // entry point, in the first section
  Put16(&bytes, optional + 68, spec.subsystem);
  const std::size_t directories = optional + (spec.pe64 ? 112 : 96);
  if (!spec.imports.empty()) Put32(&bytes, directories + 8, 0x2000);
  if (spec.clr) Put32(&bytes, directories + 14 * 8, 0x2800);
  const std::size_t table = optional + optional_size;
  const auto section = [&](std::size_t row, const char* name, std::uint32_t address, std::uint32_t raw) {
    for (std::size_t i = 0; name[i]; ++i) bytes[table + row * 40 + i] = name[i];
    Put32(&bytes, table + row * 40 + 8, 0x1000);
    Put32(&bytes, table + row * 40 + 12, address);
    Put32(&bytes, table + row * 40 + 16, 0x1000);
    Put32(&bytes, table + row * 40 + 20, raw);
  };
  section(0, spec.bind_entry ? ".bind" : spec.code_section.c_str(), 0x1000, 0x400);
  Put32(&bytes, table + 16, spec.code_raw_size);
  Put32(&bytes, table + 8, spec.code_virtual_size);
  section(1, ".rdata", 0x2000, static_cast<std::uint32_t>(spec.data_at));
  if (spec.shared_data) Put32(&bytes, table + 40 + 36, 0xd0000040);
  bytes.replace(0x400, spec.text.size(), spec.text);
  std::uint32_t name_rva = 0x2400;
  for (std::size_t i = 0; i < spec.imports.size(); ++i) {
    Put32(&bytes, spec.data_at + i * 20 + 12, name_rva);
    bytes.replace(spec.data_at + (name_rva - 0x2000), spec.imports[i].size(), spec.imports[i]);
    name_rva += static_cast<std::uint32_t>(spec.imports[i].size() + 1);
  }
  if (!spec.delay_imports.empty()) Put32(&bytes, directories + 13 * 8, 0x2a00);
  for (std::size_t i = 0; i < spec.delay_imports.size(); ++i) {
    const auto row = spec.data_at + 0xa00 + i * 32;
    Put32(&bytes, row, 1);  // addresses are relative to the image
    Put32(&bytes, row + 4, name_rva);
    bytes.replace(spec.data_at + (name_rva - 0x2000), spec.delay_imports[i].size(), spec.delay_imports[i]);
    name_rva += static_cast<std::uint32_t>(spec.delay_imports[i].size() + 1);
  }
  if (!spec.resource.empty()) {
    Put32(&bytes, directories + 2 * 8, 0x2c00);
    Put32(&bytes, directories + 2 * 8 + 4, static_cast<std::uint32_t>(spec.resource.size()));
    bytes.replace(spec.data_at + 0xc00, spec.resource.size(), spec.resource);
  }
  std::ofstream(path, std::ios::binary) << bytes;
}

// A 64-bit program with only these sections (4 KB each, one after the other from 0x1000), starting in the one at
// entry_index.
// imports and exceptions, when given, are the sections the import and exception tables start in.
void WriteSectionsPe(const fs::path& path, const std::vector<std::string>& names, std::size_t entry_index,
                     int imports = -1, int exceptions = -1, std::uint32_t flags = 0x60000020,
                     std::uint32_t directories = 16) {
  fs::create_directories(path.parent_path());
  std::string bytes(0x1000, '\0');
  bytes[0] = 'M'; bytes[1] = 'Z'; Put32(&bytes, 0x3c, 0x40);
  bytes[0x40] = 'P'; bytes[0x41] = 'E';
  Put16(&bytes, 0x44, 0x8664);
  Put16(&bytes, 0x46, static_cast<std::uint16_t>(names.size()));
  Put16(&bytes, 0x54, 0xf0);
  Put16(&bytes, 0x58, 0x20b);
  Put32(&bytes, 0x58 + 16, static_cast<std::uint32_t>(0x1000 * (entry_index + 1) + 0x10));
  Put32(&bytes, 0x58 + 108, directories);
  for (std::size_t i = 0; i < names.size(); ++i) {
    const std::size_t row = 0x58 + 0xf0 + i * 40;
    bytes.replace(row, names[i].size(), names[i]);
    Put32(&bytes, row + 8, 0x1000);
    Put32(&bytes, row + 12, static_cast<std::uint32_t>(0x1000 * (i + 1)));
    Put32(&bytes, row + 36, flags);
  }
  if (imports >= 0) Put32(&bytes, 0x58 + 112 + 1 * 8, static_cast<std::uint32_t>(0x1000 * (imports + 1) + 0x20));
  if (exceptions >= 0) Put32(&bytes, 0x58 + 112 + 3 * 8, static_cast<std::uint32_t>(0x1000 * (exceptions + 1)));
  std::ofstream(path, std::ios::binary) << bytes;
}

std::string Wide(const std::string& text) {
  std::string out;
  for (char value : text) out += value, out += '\0';
  return out;
}

void Write(const fs::path& path, const std::string& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

// A version resource's FileVersion String entry (key, padding, value), and its VS_FIXEDFILEINFO.
std::string FileVersionString(const std::string& value) {
  std::string entry(6, '\0');
  entry += Wide("FileVersion") + std::string(2, '\0');
  entry.resize((entry.size() + 3) / 4 * 4, '\0');
  entry += Wide(value) + std::string(2, '\0');
  Put16(&entry, 0, static_cast<std::uint16_t>(entry.size()));
  Put16(&entry, 2, static_cast<std::uint16_t>(value.size() + 1));
  Put16(&entry, 4, 1);
  return std::string(10, 'x') + entry;  // anywhere in the resources
}
std::string FixedFileInfo(std::uint32_t major, std::uint32_t minor) {
  std::string info(52, '\0');
  Put32(&info, 0, 0xfeef04bd);
  Put32(&info, 4, 0x10000);
  Put32(&info, 8, major);
  Put32(&info, 12, minor);
  return std::string(4, 'x') + info;
}

void Touch(const fs::path& path) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << "x";
}

// A Godot project.binary: "ECFG", a count, then each key and its value as an encoded Variant (a String's, or an int's).
std::string ProjectBinary(const std::vector<std::pair<std::string, std::string>>& strings, bool with_int = true) {
  std::string out = "ECFG" + std::string(4, '\0');
  const auto add = [&](const std::string& key, const std::string& value) {
    std::string field(4, '\0');
    Put32(&field, 0, static_cast<std::uint32_t>(key.size()));
    out += field + key;
    Put32(&field, 0, static_cast<std::uint32_t>(value.size()));
    out += field + value;
  };
  std::uint32_t count = 0;
  if (with_int) {
    std::string value(8, '\0');
    Put32(&value, 0, 2);  // Variant::INT
    Put32(&value, 4, 1280);
    add("display/window/size/viewport_width", value), ++count;
  }
  for (const auto& [key, text] : strings) {
    std::string value(8, '\0');
    Put32(&value, 0, 4);  // Variant::STRING
    Put32(&value, 4, static_cast<std::uint32_t>(text.size()));
    value += text;
    value.resize((value.size() + 3) / 4 * 4, '\0');
    add(key, value), ++count;
  }
  Put32(&out, 4, count);
  return out;
}

// A standalone Godot pack (core/io/pck_packer.cpp): format 2 has its directory right after the header, 3 and 4 after
// the files. Godot 3 (format 1) has neither flags nor a file base.
std::string GodotPack(std::uint32_t format, std::uint32_t major, const std::vector<std::pair<std::string, std::string>>& files,
                      std::uint32_t pack_flags = 2, std::uint32_t file_flags = 0) {
  const std::size_t header = format == 2 ? 96 : 104;
  std::string data, directory(4, '\0');
  Put32(&directory, 0, static_cast<std::uint32_t>(files.size()));
  for (const auto& [name, bytes] : files) {
    auto path = (format == 2 ? "res://" : "") + name;
    path.resize((path.size() + 3) / 4 * 4, '\0');
    std::string entry(4, '\0');
    Put32(&entry, 0, static_cast<std::uint32_t>(path.size()));
    entry += path;
    std::string numbers(36, '\0');
    Put32(&numbers, 0, static_cast<std::uint32_t>(data.size()));  // offset from the file base, then the size
    Put32(&numbers, 8, static_cast<std::uint32_t>(bytes.size()));
    Put32(&numbers, 32, file_flags);
    directory += entry + numbers;
    data += bytes;
  }
  std::string out(header, '\0');
  Put32(&out, 0, 0x43504447);
  Put32(&out, 4, format);
  Put32(&out, 8, major);
  Put32(&out, 20, pack_flags);
  if (format == 2) {
    Put32(&out, 24, static_cast<std::uint32_t>(header + directory.size()));
    return out + directory + data;
  }
  Put32(&out, 24, static_cast<std::uint32_t>(header));
  Put32(&out, 32, static_cast<std::uint32_t>(header + data.size()));
  return out + data + directory;
}

// An IoStore container's table of contents (.utoc): the header (magic, container flags at 80), then names.
// A .utoc: its 144-byte header (version 8; flags 0x01 compressed, 0x02 encrypted, 0x08 indexed), then the directory
// index (names). directory_size, when given, is what the header says the index takes.
std::string IoStoreToc(const std::string& names, unsigned char flags = 0x09, long directory_size = -1) {
  std::string out = "-==--==--==--==-" + std::string(144 - 16, '\0');
  out[16] = 8;
  Put32(&out, 20, 144);
  Put32(&out, 48, static_cast<std::uint32_t>(directory_size < 0 ? names.size() : directory_size));
  out[80] = static_cast<char>(flags);
  return out + names;
}
// A .pak: data, then its index (names), then the footer: whether the index is encrypted, the magic, version 11, the
// index's offset and size, its hash and the compression methods' names.
std::string Pak(const std::string& data, const std::string& names, bool encrypted = false) {
  std::string footer(1 + 4 + 4 + 8 + 8 + 20 + 160, '\0');
  footer[0] = encrypted ? 1 : 0;
  Put32(&footer, 1, 0x5A6F12E1);
  Put32(&footer, 5, 11);
  Put32(&footer, 9, static_cast<std::uint32_t>(data.size()));
  Put32(&footer, 17, static_cast<std::uint32_t>(names.size()));
  return data + names + std::string(16, '\0') + footer;  // the encryption key's GUID before the footer
}

}  // namespace

int main() {
  const auto base = fs::temp_directory_path() / ("playden-game-probe-" + std::to_string(::getpid()));
  fs::remove_all(base);
  int case_number = 0;
  const auto fresh = [&] { return base / std::to_string(++case_number); };

  {  // Imported Direct3D 9, with the import table far into a large program.
    const auto root = fresh();
    WritePe(root / "Game.exe", {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "", 9u * 1024u * 1024u});
    const auto probe = ProbeGame(root.string(), "Game.exe");
    CHECK(probe.apis.count("d3d9") && probe.engine.empty() && !probe.dotnet && !probe.steam_stub);
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.graphics == "dxvk" && defaults.arguments.empty() && defaults.refusal.empty());
    CHECK(defaults.summary == "d3d9 graphics=dxvk");
  }
  {  // Unity loads Direct3D at run time (wide strings); D3D11 is forced.
    const auto root = fresh();
    WritePe(root / "Balls.exe", {true, {"UnityPlayer.dll", "KERNEL32.dll"}});
    WritePe(root / "UnityPlayer.dll", {true, {"KERNEL32.dll"}, false, false, Wide("d3d11.dll") + Wide("D3D12.dll")});
    WritePe(root / "GameAssembly.dll", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "Balls_Data");
    const auto probe = ProbeGame(root.string(), "Balls.exe");
    CHECK(probe.engine == "unity" && probe.il2cpp && probe.apis.count("d3d11") && probe.apis.count("d3d12"));
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.graphics == "dxvk" && defaults.arguments == "-force-d3d11 {resolution}");
    CHECK(defaults.resolution_arguments == "-screen-width {w} -screen-height {h}");
    CHECK(defaults.summary == "unity-il2cpp,d3d11,d3d12 graphics=dxvk");
  }
  {  // Unity before 2017.2: the player is in the program. Without a version to read, Direct3D 9 is forced.
    const auto root = fresh();
    WritePe(root / "Old.exe", {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "d3d11.dll"});
    fs::create_directories(root / "Old_Data/Managed");
    const auto probe = ProbeGame(root.string(), "Old.exe");
    CHECK(probe.engine == "unity" && probe.legacy_unity && !probe.il2cpp && probe.unity_major == 0);
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.graphics == "dxvk" && defaults.arguments == "-force-d3d9 {resolution}");
    CHECK(defaults.summary == "unity-legacy,d3d11,d3d9 graphics=dxvk");
    CHECK(DetectedLabel(defaults.summary) == "Unity \xC2\xB7 Direct3D 9");
    // The data folder's first serialized file names the Unity version 20 bytes in (big-endian header first).
    const auto serialized = [](const std::string& version) {
      std::string bytes(20, '\0');
      bytes[11] = 15;  // format version
      return bytes + version + std::string(1, '\0') + std::string(40, '\x05');
    };
    // Unity 4 (Hexcells, Thomas Was Alone): Direct3D 9.
    Write(root / "Old_Data/mainData", serialized("4.6.1f1"));
    const auto unity4 = ProbeGame(root.string(), "Old.exe");
    CHECK(unity4.unity_major == 4 && DefaultsFor(unity4).arguments == "-force-d3d9 {resolution}");
    // Unity 5 (I Can't Believe It's Not Gambling, 5.6.2f1, built without Direct3D 9; 140, 5.3): Direct3D 11.
    Write(root / "Old_Data/globalgamemanagers", serialized("5.6.2f1"));
    const auto unity5 = ProbeGame(root.string(), "Old.exe");
    CHECK(unity5.unity_major == 5);
    const auto unity5_defaults = DefaultsFor(unity5);
    CHECK(unity5_defaults.arguments == "-force-d3d11 {resolution}");
    CHECK(unity5_defaults.summary == "unity-legacy5,d3d11,d3d9 graphics=dxvk");
    CHECK(DetectedLabel(unity5_defaults.summary) == "Unity \xC2\xB7 Direct3D 11");
    // Text that isn't a version is no version; mainData is read next (Unity 5.0 has no globalgamemanagers).
    Write(root / "Old_Data/globalgamemanagers", serialized("5.6.x"));
    Write(root / "Old_Data/mainData", serialized("5.0.4f1"));
    CHECK(ProbeGame(root.string(), "Old.exe").unity_major == 5);
    fs::remove(root / "Old_Data/mainData");
    CHECK(ProbeGame(root.string(), "Old.exe").unity_major == 0);
    Write(root / "Old_Data/globalgamemanagers", serialized("5.6.2f1garbage"));
    CHECK(ProbeGame(root.string(), "Old.exe").unity_major == 0);
    Write(root / "Old_Data/globalgamemanagers", serialized("5.6.2f1").substr(0, 26));  // cut short
    CHECK(ProbeGame(root.string(), "Old.exe").unity_major == 0);
    // A linked data file is not followed.
    fs::remove(root / "Old_Data/globalgamemanagers");
    Write(base / "unity5-elsewhere", serialized("5.6.2f1"));
    fs::create_symlink(base / "unity5-elsewhere", root / "Old_Data/globalgamemanagers");
    CHECK(ProbeGame(root.string(), "Old.exe").unity_major == 0);
  }
  {  // A linked UnityPlayer.dll is not followed.
    const auto root = fresh();
    WritePe(root / "Game.exe", {true, {"KERNEL32.dll"}});
    WritePe(base / "elsewhere.dll", {true, {}, false, false, "d3d11.dll"});
    fs::create_symlink(base / "elsewhere.dll", root / "UnityPlayer.dll");
    const auto probe = ProbeGame(root.string(), "Game.exe");
    CHECK(probe.engine.empty() && probe.apis.empty() && DefaultsFor(probe).graphics == "dxvk");
  }
  {  // No graphics library named anywhere (Alan Wake loads d3d9 at run time): DXVK, as Wine's own Direct3D can't draw
     // on the console. The label claims nothing.
    const auto root = fresh();
    WritePe(root / "AlanWake.exe", {false, {"KERNEL32.dll", "USER32.dll"}});
    const auto probe = ProbeGame(root.string(), "AlanWake.exe");
    CHECK(probe.engine.empty() && probe.apis.empty());
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.graphics == "dxvk" && defaults.summary == "unknown graphics=dxvk" && defaults.refusal.empty());
    CHECK(DetectedLabel(defaults.summary).empty());
    CHECK(DetectedLabel("anticheat graphics=dxvk").empty() && DetectedLabel("shared-section graphics=dxvk").empty());
    // The DRM and anti-cheat facts (#1418) say nothing about the engine or graphics either.
    for (const char* fact : {"easy-anti-cheat", "battleye", "steam-stub", "steam-ceg"})
      CHECK(DetectedLabel(std::string(fact) + " graphics=dxvk").empty());
    CHECK(DetectedLabel("unity,d3d11,battleye,steam-stub graphics=dxvk") == "Unity \xC2\xB7 Direct3D 11");
    // .NET without Wine Mono: still refused softly, with DXVK for a player who tries anyway.
    auto dotnet = probe;
    dotnet.dotnet = true;
    const auto soft = DefaultsFor(dotnet);
    CHECK(soft.refusal_soft && !soft.refusal.empty() && soft.graphics == "dxvk");
    // A library beside the program that imports Direct3D 9 says so.
    WritePe(root / "renderer.dll", {false, {"d3d9.dll", "KERNEL32.dll"}});
    const auto sibling = DefaultsFor(ProbeGame(root.string(), "AlanWake.exe"));
    CHECK(sibling.graphics == "dxvk" && sibling.summary == "d3d9 graphics=dxvk");
    CHECK(DetectedLabel(sibling.summary) == "Direct3D 9");
    // One that imports OpenGL keeps the game on OpenGL.
    fs::remove(root / "renderer.dll");
    WritePe(root / "gl.dll", {false, {"OPENGL32.dll", "KERNEL32.dll"}});
    const auto opengl = DefaultsFor(ProbeGame(root.string(), "AlanWake.exe"));
    CHECK(opengl.graphics == "opengl" && opengl.summary == "opengl graphics=opengl");
    // Vulkan alone needs no translation: Automatic.
    fs::remove(root / "gl.dll");
    WritePe(root / "vk.dll", {false, {"vulkan-1.dll", "KERNEL32.dll"}});
    const auto vulkan = ProbeGame(root.string(), "AlanWake.exe");
    CHECK(vulkan.apis.count("vulkan") && DefaultsFor(vulkan).graphics == "auto");
  }
  {  // GameMaker names D3D11 in upper case.
    const auto root = fresh();
    WritePe(root / "Risk.exe", {true, {"KERNEL32.dll"}, false, false, "D3D11.DLL"});
    Touch(root / "data.win");
    const auto probe = ProbeGame(root.string(), "Risk.exe");
    CHECK(probe.engine == "gamemaker" && probe.apis.count("d3d11") && !probe.shared_section);
    CHECK(DefaultsFor(probe).graphics == "dxvk");
  }
  {  // A shared writable section on 4 KB pages (GameMaker's ".mydata", Pizza Tower) can't be mapped.
    const auto root = fresh();
    WritePe(root / "PizzaTower.exe", {true, {"KERNEL32.dll"}, false, false, "D3D11.DLL", 0x1400, true});
    Touch(root / "data.win");
    const auto probe = ProbeGame(root.string(), "PizzaTower.exe");
    CHECK(probe.engine == "gamemaker" && probe.shared_section);
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.refusal.find("shared memory section") != std::string::npos);
    CHECK(defaults.refusal_soft && defaults.summary == "gamemaker,d3d11,shared-section graphics=dxvk");
    // A kit whose Wine maps the section as a private copy starts it like any other game.
    RuntimeAbilities runtime;
    runtime.shared_sections = true;
    CHECK(DefaultsFor(probe, runtime).refusal.empty());
    GameRecipe recipe;
    std::string reason;
    CHECK(!GenerateGameRecipe(2231450, "Pizza Tower", {{"", "", "PizzaTower.exe", "", ""}}, root.string(), &recipe, &reason));
    KitCapabilities kit;
    kit.shared_sections = true;
    CHECK(GenerateGameRecipe(2231450, "Pizza Tower", {{"", "", "PizzaTower.exe", "", ""}}, root.string(), &recipe, &reason, kit));
    CHECK(KitCapabilitiesFromManifest({"dxvk", kKitSharedSections}, false).shared_sections);
  }
  {  // Programs the console cannot run are refused with a reason.
    const auto root = fresh();
    WritePe(root / "Stub.exe", {false, {"d3d9.dll"}, false, true});
    WritePe(root / "Net.exe", {false, {"mscoree.dll"}});
    WritePe(root / "Clr.exe", {true, {"KERNEL32.dll"}, true});
    WritePe(root / "Twelve.exe", {true, {"d3d12.dll"}});
    WritePe(root / "TwelveDxgi.exe", {true, {"dxgi.dll", "d3d12.dll"}});
    CHECK(DefaultsFor(ProbeGame(root.string(), "Stub.exe")).refusal.find("Steam DRM") != std::string::npos);
    CHECK(DefaultsFor(ProbeGame(root.string(), "Net.exe")).refusal.find(".NET") != std::string::npos);
    CHECK(DefaultsFor(ProbeGame(root.string(), "Clr.exe")).refusal.find(".NET") != std::string::npos);
    // A kit with Wine Mono starts .NET programs; the other refusals stay.
    RuntimeAbilities mono;
    mono.wine_mono = true;
    CHECK(DefaultsFor(ProbeGame(root.string(), "Net.exe"), mono).refusal.empty());
    CHECK(DefaultsFor(ProbeGame(root.string(), "Clr.exe"), mono).refusal.empty());
    CHECK(DefaultsFor(ProbeGame(root.string(), "Stub.exe"), mono).refusal.find("Steam DRM") != std::string::npos);
    CHECK(KitCapabilitiesFromManifest({"dxvk", kKitWineMono}, false).wine_mono);
    CHECK(!KitCapabilitiesFromManifest({"dxvk"}, false).wine_mono);
    KitCapabilities kit;
    kit.wine_mono = true;
    CHECK(GameProgramRefusal(root.string(), "Net.exe", kit, false).empty());
    CHECK(GameProgramRefusal(root.string(), "Net.exe", KitCapabilities{}, false).find(".NET") != std::string::npos);
    CHECK(DefaultsFor(ProbeGame(root.string(), "Twelve.exe")).refusal.find("Direct3D 12") != std::string::npos);
    // A kit with vkd3d-proton draws it: DXVK for dxgi, and the Direct3D 12 setting on vkd3d-proton.
    RuntimeAbilities vkd3d;
    vkd3d.vkd3d_proton = true;
    const auto twelve = DefaultsFor(ProbeGame(root.string(), "Twelve.exe"), vkd3d);
    CHECK(twelve.refusal.empty() && twelve.graphics == "dxvk" && twelve.d3d12 == "vkd3d-proton");
    // Direct3D 12 games load dxgi too; that doesn't make them Direct3D 11 games.
    const auto twelve_dxgi = DefaultsFor(ProbeGame(root.string(), "TwelveDxgi.exe"), vkd3d);
    CHECK(twelve_dxgi.refusal.empty() && twelve_dxgi.graphics == "dxvk" && twelve_dxgi.d3d12 == "vkd3d-proton");
    // An older Direct3D next to it is a fallback: the game still asks for Direct3D 12 first.
    WritePe(root / "TwelveNine.exe", {true, {"d3d9.dll", "dxgi.dll", "d3d12.dll"}});
    const auto twelve_nine = DefaultsFor(ProbeGame(root.string(), "TwelveNine.exe"), vkd3d);
    CHECK(twelve_nine.refusal.empty() && twelve_nine.graphics == "dxvk" && twelve_nine.d3d12 == "vkd3d-proton");
    CHECK(DefaultsFor(ProbeGame(root.string(), "TwelveNine.exe")).d3d12.empty());
    KitCapabilities vkd3d_kit;
    vkd3d_kit.vkd3d_proton = true;
    CHECK(GameProgramRefusal(root.string(), "Twelve.exe", vkd3d_kit, false).empty());
    GameRecipe twelve_recipe;
    std::string twelve_reason;
    CHECK(GenerateGameRecipe(1091500, "Twelve", {{"", "", "Twelve.exe", "", ""}}, root.string(), &twelve_recipe,
                             &twelve_reason, vkd3d_kit));
    CHECK(twelve_recipe.graphics == "dxvk" && twelve_recipe.defaults.at("d3d12") == "vkd3d-proton");
    EffectiveSettings twelve_settings;
    SettingsError twelve_error;
    CHECK(BuildEffectiveSettings(twelve_recipe, nullptr, {}, vkd3d_kit, &twelve_settings, &twelve_error));
    CHECK(twelve_settings.vkd3d_proton);
  }
  {  // A SteamStub variant Playden unpacks (BALL x PIT) is no reason to refuse; the recipe is made.
    const auto root = fresh();
    fs::create_directories(root);
    std::ofstream(root / "Balls.exe", std::ios::binary) << steam_stub_fixture::Build();
    WritePe(root / "UnityPlayer.dll", {true, {"KERNEL32.dll"}, false, false, Wide("d3d11.dll")});
    fs::create_directories(root / "Balls_Data");
    const auto probe = ProbeGame(root.string(), "Balls.exe");
    CHECK(probe.steam_stub && probe.steam_stub_supported && probe.engine == "unity");
    CHECK(DefaultsFor(probe).refusal.empty() && DefaultsFor(probe).graphics == "dxvk");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(2062430, "BALL x PIT", {{"", "", "Balls.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Balls.exe");
    // The summary names SteamStub, so the details page can say it was found in the game's files (#1418).
    CHECK(SummaryHasFact(recipe.detected, "steam-stub") && ProtectionLabel(recipe.detected) == "SteamStub");
    {
      // Once Playden has unpacked it, the program starts outside ".bind"; the original it kept still names SteamStub,
      // so a later probe (a refreshed recipe) keeps the notice without treating the program as wrapped.
      std::string bytes = steam_stub_fixture::Build(), why;
      CHECK(UnpackSteamStub(&bytes, &why));
      fs::copy_file(root / "Balls.exe", root / "Balls.exe.orig");
      std::ofstream(root / "Balls.exe", std::ios::binary | std::ios::trunc) << bytes;
      const auto unpacked = ProbeGame(root.string(), "Balls.exe");
      CHECK(!unpacked.steam_stub && unpacked.steam_stub_unpacked);
      CHECK(ProtectionLabel(DefaultsFor(unpacked).summary) == "SteamStub" && DefaultsFor(unpacked).refusal.empty());
      // An unwrapped program with no original beside it was never wrapped.
      fs::remove(root / "Balls.exe.orig");
      CHECK(!ProbeGame(root.string(), "Balls.exe").steam_stub_unpacked);
      std::ofstream(root / "Balls.exe", std::ios::binary | std::ios::trunc) << steam_stub_fixture::Build();
    }
    // Unsupported options are still refused.
    steam_stub_fixture::Spec unsupported;
    unsupported.flags = 0x100;
    std::ofstream(root / "Balls.exe", std::ios::binary | std::ios::trunc) << steam_stub_fixture::Build(unsupported);
    CHECK(DefaultsFor(ProbeGame(root.string(), "Balls.exe")).refusal.find("can't unpack") != std::string::npos);
  }
  {  // Steam CEG (DeathSpank, #864): both stripped depot programs and Steam-completed programs carry STEAM_DRM_IPC.
    // On an older runtime kit without helper_process they are refused; with helper_process they default to
    // Online + Steam library folder and run steam-ceg.exe.
    const auto root = fresh();
    const auto program = [](std::size_t pages, const std::string& code) {
      PeSpec spec{false, {"d3d9.dll"}};
      spec.text = code;
      spec.code_raw_size = static_cast<std::uint32_t>(pages * 0x1000);
      spec.code_virtual_size = spec.code_raw_size;
      spec.data_at = 0x400 + pages * 0x1000;
      return spec;
    };
    const std::string handshake = std::string("\x55\x8b\xec", 3) + "STEAM_DRM_IPC";
    const std::string refusal = "This game's program has Steam CEG DRM, which needs a newer version of the runtime kit.";
    WritePe(root / "DeathSpank.exe", program(5, handshake));
    const auto ceg = ProbeGame(root.string(), "DeathSpank.exe");
    CHECK(ceg.steam_ceg && !ceg.steam_stub);
    CHECK(ProtectionLabel(DefaultsFor(ceg).summary) == "Steam CEG");
    const auto older = DefaultsFor(ceg);
    CHECK(older.refusal == refusal && !older.refusal_soft && older.steam_ceg);
    // Try anyway can't get past an older kit, and no recipe is made.
    CHECK(GameProgramRefusal(root.string(), "DeathSpank.exe", {}, true) == refusal);
    GameRecipe recipe;
    std::string reason;
    CHECK(!GenerateGameRecipe(18040, "DeathSpank", {{"", "", "DeathSpank.exe", "", ""}}, root.string(), &recipe,
                              &reason));
    CHECK(reason == refusal);
    const auto listed = ListGamePrograms(root.string());
    CHECK(listed.size() == 1 && listed[0].refusal == refusal && !listed[0].refusal_soft);

    // A 0.24 kit (helper_process without steam_library_path) still refuses CEG.
    RuntimeAbilities kit024;
    kit024.helper_process = true;
    CHECK(DefaultsFor(ceg, kit024).refusal == refusal);

    // With helper_process + steam_library_path on the kit, CEG is accepted and defaults to DXVK + Online + Steam library folder.
    RuntimeAbilities with_helper;
    with_helper.helper_process = true;
    with_helper.steam_library_path = true;
    const auto ready = DefaultsFor(ceg, with_helper);
    CHECK(ready.refusal.empty() && ready.steam_ceg && ready.graphics == "dxvk");
    CHECK(SummaryHasFact(ready.summary, "steam-ceg"));
    KitCapabilities kit;
    kit.helper_process = true;
    kit.steam_library_path = true;
    CHECK(GenerateGameRecipe(18040, "DeathSpank", {{"", "", "DeathSpank.exe", "", ""}}, root.string(), &recipe,
                             &reason, kit));
    CHECK(recipe.defaults.at("steam_features") == "online");
    CHECK(recipe.defaults.at("steam_library_path") == "steam");
    CHECK(SummaryHasFact(recipe.detected, "steam-ceg"));
    // RenderProsperoProfile chooses steam-ceg.exe and the coordinated 90 s wait for a CEG recipe.
    const bool was_online = OnlineSteamEnabled();
    SetOnlineSteamEnabled(true);
    EffectiveSettings settings;
    SettingsError err;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, kit, &settings, &err));
    ProfileTarget target;
    target.id = "18040";
    target.install_root = "/data/playden-games/DeathSpank";
    target.steam_install_dir = "DeathSpank";
    ProsperoProfile profile;
    CHECK(RenderProsperoProfile(recipe, settings, target, &profile, &reason));
    SetOnlineSteamEnabled(was_online);
    CHECK(profile.text.find("program = Z:\\data\\playden\\steam-client\\client\\steam-ceg.exe") != std::string::npos);
    CHECK(profile.text.find("wait = 90\n") != std::string::npos);

    // A CEG program Steam already completed still carries STEAM_DRM_IPC and still needs steam-ceg.exe.
    WritePe(root / "Completed.exe", program(5, handshake + std::string(5 * 0x1000 - 32, '\xcc')));
    CHECK(ProbeGame(root.string(), "Completed.exe").steam_ceg);

    // Multi-entry game where entry 0 is a non-CEG launcher and entry 1 is CEG (Aliens vs. Predator):
    // the recipe still gets steam-ceg, Online and the Steam library folder.
    const auto avp_root = fresh();
    WritePe(avp_root / "AvP_Launcher.exe", program(2, "\x55\x8b\xec"));
    WritePe(avp_root / "AvP.exe", program(5, handshake));
    GameRecipe avp;
    CHECK(GenerateGameRecipe(10680, "Aliens vs. Predator",
                             {{"", "", "AvP_Launcher.exe", "", ""}, {"", "", "AvP.exe", "", ""}},
                             avp_root.string(), &avp, &reason, kit));
    CHECK(SummaryHasFact(avp.detected, "steam-ceg"));
    CHECK(avp.defaults.at("steam_features") == "online");
    CHECK(avp.defaults.at("steam_library_path") == "steam");
    // FindSteamCegExecutables returns only the actual CEG binary, not the launcher.
    const auto ceg_exes = FindSteamCegExecutables(avp_root.string());
    CHECK(ceg_exes.size() == 1 && ceg_exes[0] == "AvP.exe");

    // Pre-change generated recipes (completed CEG or launcher-only) upgrade on RefreshRecipeDefaults.
    GameRecipe legacy = avp;
    legacy.detected = "d3d9 graphics=dxvk";
    legacy.defaults["steam_features"] = "emulate";
    legacy.defaults.erase("steam_library_path");
    legacy.launch_entries.resize(1);  // only AvP_Launcher.exe
    CHECK(RefreshRecipeDefaults(avp_root.string(), kit, &legacy));
    CHECK(SummaryHasFact(legacy.detected, "steam-ceg"));
    CHECK(legacy.defaults.at("steam_features") == "online");
    CHECK(legacy.defaults.at("steam_library_path") == "steam");
    CHECK(!RefreshRecipeDefaults(avp_root.string(), kit, &legacy));

    // The handshake in a library the program imports from its own folder (Duke Nukem Forever, #117): the game's
    // System/DukeForever.exe has none, the System/Engine.dll it imports opens STEAM_DRM_IPC and waits for Steam. A
    // library with the handshake that no program imports isn't one of the game's.
    const auto dnf_root = fresh();
    const auto importing = [&](std::vector<std::string> imports) {
      auto spec = program(1, "\x55\x8b\xec");  // one page: a longer code section would cover the import table's RVA
      spec.imports = std::move(imports);
      return spec;
    };
    WritePe(dnf_root / "System/DukeForever.exe", importing({"KERNEL32.dll", "Engine.dll", "dnCommon.dll"}));
    WritePe(dnf_root / "System/Engine.dll", program(5, handshake));
    WritePe(dnf_root / "System/dnCommon.dll", program(2, "\x55\x8b\xec"));
    WritePe(dnf_root / "System/Editor.dll", program(5, handshake));
    CHECK(ProbeGame(dnf_root.string(), "System/DukeForever.exe").steam_ceg);
    const auto dnf_files = FindSteamCegExecutables(dnf_root.string());
    CHECK(dnf_files == std::vector<std::string>{"System/Engine.dll"});
    GameRecipe dnf;
    CHECK(GenerateGameRecipe(57900, "Duke Nukem Forever", {{"", "", "System/DukeForever.exe", "", ""}},
                             dnf_root.string(), &dnf, &reason, kit));
    CHECK(SummaryHasFact(dnf.detected, "steam-ceg"));
    CHECK(dnf.defaults.at("steam_features") == "online");
    CHECK(dnf.defaults.at("steam_library_path") == "steam");
    // A recipe made before (Offline emulation, no steam-ceg) moves to Online at its next refresh.
    GameRecipe dnf_before = dnf;
    dnf_before.detected = "d3d9,ddraw graphics=dxvk";
    dnf_before.defaults["steam_features"] = "emulate";
    dnf_before.defaults.erase("steam_library_path");
    CHECK(RefreshRecipeDefaults(dnf_root.string(), kit, &dnf_before));
    CHECK(SummaryHasFact(dnf_before.detected, "steam-ceg"));
    CHECK(dnf_before.defaults.at("steam_features") == "online");
    // Two programs importing the same library name it once; a program without the library beside it has none.
    WritePe(dnf_root / "System/DukeForeverServer.exe", importing({"Engine.dll"}));
    WritePe(dnf_root / "Tools/Viewer.exe", importing({"Engine.dll"}));
    CHECK(FindSteamCegExecutables(dnf_root.string()) == std::vector<std::string>{"System/Engine.dll"});
    CHECK(!ProbeGame(dnf_root.string(), "Tools/Viewer.exe").steam_ceg);

    // The libraries beside each program, for the Game's own libraries row: lower case, without .dll, in name order;
    // a folder two programs share is theirs both, and other files and folders are not libraries.
    std::ofstream(dnf_root / "System/D3DCompiler_43.DLL") << "x";
    std::ofstream(dnf_root / "System/readme.txt") << "x";
    fs::create_directories(dnf_root / "System/plugins.dll");
    const auto beside = LibrariesBesidePrograms(
        dnf_root.string(), {"System\\DukeForever.exe", "System/DukeForeverServer.exe", "Tools/Viewer.exe", "Setup.exe",
                            "../outside.exe", "Missing/Game.exe"});
    const std::vector<std::string> system_libraries = {"d3dcompiler_43", "dncommon", "editor", "engine"};
    CHECK(beside.size() == 5);
    CHECK(beside.at("system/dukeforever.exe") == system_libraries);
    CHECK(beside.at(ProgramLibrariesKey("System\\DukeForeverServer.exe")) == system_libraries);
    CHECK(beside.at("tools/viewer.exe").empty() && beside.at("setup.exe").empty() && beside.at("missing/game.exe").empty());

    // Denuvo's protector renames and shuffles a program's sections (Maneater's game program below, read from the Epic
    // copy) and moves its entry point out of ".text". FindDenuvoExecutables finds that program under the game's folders
    // and not the launcher beside it.
    const auto denuvo_root = fresh();
    WritePe(denuvo_root / "Maneater.exe", program(2, "\x55\x8b\xec"));
    const std::vector<std::string> maneater = {".link", ".bss", ".sxdata", ".ecode", ".text", ".sbss", ".rdata",
                                               ".reloc", ".didata", ".data1", ".arch", ".idata", ".debug$P",
                                               ".xdata", ".tls", ".data", ".edata"};
    WriteSectionsPe(denuvo_root / "Maneater/Binaries/Win64/Maneater-Win64-Shipping.exe", maneater, 12);
    CHECK(HasDenuvoLayout((denuvo_root / "Maneater/Binaries/Win64/Maneater-Win64-Shipping.exe").string()));
    const auto denuvo_exes = FindDenuvoExecutables(denuvo_root.string());
    CHECK(denuvo_exes.size() == 1 && denuvo_exes[0] == "Maneater/Binaries/Win64/Maneater-Win64-Shipping.exe");
    // The same names with the program starting in ".text" aren't Denuvo's; nor are fewer than 4 of its names (Mad Max
    // has exactly 4), or an ordinary program's sections.
    WriteSectionsPe(denuvo_root / "Text.exe", maneater, 4);
    CHECK(!HasDenuvoLayout((denuvo_root / "Text.exe").string()));
    WriteSectionsPe(denuvo_root / "MadMax.exe", {".bss", ".data1", ".data", ".pdata", ".reloc", ".trace", ".xcode",
                                                 ".sbss", ".xpdata", ".xtext"}, 6);
    CHECK(HasDenuvoLayout((denuvo_root / "MadMax.exe").string()));
    WriteSectionsPe(denuvo_root / "Three.exe", {".text", ".arch", ".xtext", ".xtls", ".rdata"}, 1);
    CHECK(!HasDenuvoLayout((denuvo_root / "Three.exe").string()));
    WriteSectionsPe(denuvo_root / "Plain.exe", {".text", ".rdata", ".data", ".pdata", "_RDATA", ".rsrc", ".reloc"}, 0);
    CHECK(!HasDenuvoLayout((denuvo_root / "Plain.exe").string()));
    CHECK(!HasDenuvoLayout((denuvo_root / "Missing.exe").string()));
    CHECK(FindDenuvoExecutables(denuvo_root.string()).size() == 2);  // Maneater's program and MadMax.exe
    CHECK(FindDenuvoExecutables(avp_root.string()).empty());
    // An entry point outside every section, or an optional header that isn't a PE32 or PE32+ one, isn't Denuvo's.
    WriteSectionsPe(denuvo_root / "Lost.exe", maneater, 40);
    CHECK(!HasDenuvoLayout((denuvo_root / "Lost.exe").string()));
    {
      WriteSectionsPe(denuvo_root / "Magic.exe", maneater, 12);
      std::fstream file(denuvo_root / "Magic.exe", std::ios::in | std::ios::out | std::ios::binary);
      file.seekp(0x58);
      file.put('\x07');
    }
    CHECK(!HasDenuvoLayout((denuvo_root / "Magic.exe").string()));
    // DEATHLOOP's (#1571, read from the Epic copy): the protector's sections have no names. The program starts in one,
    // and its import and exception tables are in a second ".rdata" and ".pdata". Without any one of those it isn't.
    const std::vector<std::string> deathloop = {".text", ".rdata", ".data", ".pdata", "_RDATA", ".mydata", "", "", "",
                                                "", "", "", ".rdata", ".pdata", ".rsrc", ".reloc"};
    const auto blank_root = fresh();
    const auto layout = [&](const char* name, const std::vector<std::string>& sections, std::size_t entry, int imports,
                            int exceptions, std::uint32_t flags = 0x60000020) {
      WriteSectionsPe(blank_root / name, sections, entry, imports, exceptions, flags);
      return HasDenuvoLayout((blank_root / name).string());
    };
    CHECK(layout("Deathloop.exe", deathloop, 10, 12, 13));
    CHECK(!layout("Entry.exe", deathloop, 0, 12, 13));             // starts in the compiler's code
    CHECK(!layout("Data.exe", deathloop, 10, 12, 13, 0x40000040)); // in a section that isn't code
    CHECK(!layout("Imports.exe", deathloop, 10, 1, 13));           // the compiler's import table
    CHECK(!layout("Exceptions.exe", deathloop, 10, 12, 3));        // the compiler's exception table
    CHECK(!layout("Packed.exe", {"", "", "", "", ".rsrc", ".rdata", ".pdata"}, 1, 5, 6));  // another packer's
    CHECK(!layout("Few.exe", {".text", ".rdata", ".pdata", "", "", "", ".rdata", ".pdata"}, 3, 6, 7));
    // Its header declares no tables: what is at their place isn't one.
    WriteSectionsPe(blank_root / "Undeclared.exe", deathloop, 10, 12, 13, 0x60000020, 0);
    CHECK(!HasDenuvoLayout((blank_root / "Undeclared.exe").string()));
    CHECK(FindDenuvoExecutables(blank_root.string()) == std::vector<std::string>{"Deathloop.exe"});
    // A walk that leaves programs unread says so: past 64 of them, a Denuvo one may be among the rest.
    const auto many_root = fresh();
    for (int i = 0; i < 64; ++i) WritePe(many_root / ("A" + std::to_string(100 + i) + ".exe"), program(2, "\x55"));
    WriteSectionsPe(many_root / "Z/Game.exe", maneater, 12);
    bool complete = true;
    CHECK(FindDenuvoExecutables(many_root.string(), &complete).empty() && !complete);
    fs::remove(many_root / "A100.exe");
    CHECK(FindDenuvoExecutables(many_root.string(), &complete).size() == 1 && complete);
    // So does one it can't read; an empty file is read.
    const auto unread_root = fresh();
    WritePe(unread_root / "Game.exe", program(2, "\x55"));
    std::ofstream(unread_root / "Empty.exe").close();
    CHECK(FindDenuvoExecutables(unread_root.string(), &complete).empty() && complete);
    fs::permissions(unread_root / "Game.exe", fs::perms::none);
    CHECK(FindDenuvoExecutables(unread_root.string(), &complete).empty() && !complete);

    // Zero-filled pages without Steam's handshake are not CEG.
    WritePe(root / "Plain.exe", program(5, "\x55\x8b\xec"));
    const auto plain = ProbeGame(root.string(), "Plain.exe");
    CHECK(!plain.steam_ceg && DefaultsFor(plain).refusal.empty());
  }
  {  // OpenGL and plain Windows programs.
    const auto root = fresh();
    WritePe(root / "Gl.exe", {false, {"OPENGL32.dll"}});
    WritePe(root / "Plain.exe", {false, {"USER32.dll", "ddraw.dll"}});
    CHECK(DefaultsFor(ProbeGame(root.string(), "Gl.exe")).graphics == "opengl");
    const auto plain = ProbeGame(root.string(), "Plain.exe");
    CHECK(plain.apis.count("ddraw") && DefaultsFor(plain).graphics == "auto");
    CHECK(!plain.watcom && DefaultsFor(plain).cpu.empty());
  }
  {  // A 32-bit program linked by Watcom (Fallout) runs on the translator: its runtime reloads FS.
    const auto root = fresh();
    PeSpec fallout{false, {"USER32.dll", "ddraw.dll"}};
    fallout.code_section = "BEGTEXT";
    WritePe(root / "falloutw.exe", fallout);
    const auto probe = ProbeGame(root.string(), "falloutw.exe");
    CHECK(probe.watcom);
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.cpu == "translator" && defaults.summary.find(",watcom ") != std::string::npos);
    CHECK(DetectedLabel(defaults.summary).empty());
    PeSpec x64{true, {"USER32.dll"}};
    x64.code_section = "BEGTEXT";
    WritePe(root / "w64.exe", x64);
    CHECK(!ProbeGame(root.string(), "w64.exe").watcom && DefaultsFor(ProbeGame(root.string(), "w64.exe")).cpu.empty());
    // NFS3's Modern Patch is linked by Watcom with .code and .data sections; its entry jumps over Watcom's banner.
    PeSpec nfs3{false, {"USER32.dll", "DDRAW.dll"}};
    nfs3.code_section = ".code";
    nfs3.text = std::string(0x10, '\x90') + kWatcomEntry;
    WritePe(root / "nfs3.exe", nfs3);
    const auto modern = ProbeGame(root.string(), "nfs3.exe");
    CHECK(modern.watcom && DefaultsFor(modern).cpu == "translator");
    // The banner elsewhere in a program (a string in its data) says nothing; nor does a 64-bit program's.
    PeSpec quoted{false, {"USER32.dll"}};
    quoted.text = std::string(0x100, '\x90') + kWatcomEntry;
    WritePe(root / "quoted.exe", quoted);
    CHECK(!ProbeGame(root.string(), "quoted.exe").watcom);
    PeSpec banner64{true, {"USER32.dll"}};
    banner64.text = nfs3.text;
    WritePe(root / "b64.exe", banner64);
    CHECK(!ProbeGame(root.string(), "b64.exe").watcom);
    // Only the entry section's file bytes count: a banner past them is in another section or not in the file.
    PeSpec short_raw = nfs3;
    short_raw.code_raw_size = 0x20;
    WritePe(root / "short.exe", short_raw);
    CHECK(!ProbeGame(root.string(), "short.exe").watcom);
  }
  {  // Another compiler's program that loads a Watcom library from its folder (Jedi Knight's and GTA's smackw32.dll, #1162).
    const auto root = fresh();
    // smackw32.DLL's layout: BEGTEXT, with Watcom's banner at the entry.
    PeSpec smacker{false, {"WINMM.dll", "KERNEL32.dll"}};
    smacker.code_section = "BEGTEXT";
    smacker.text = std::string(0x10, '\x90') + kWatcomEntry;
    WritePe(root / "SMACKW32.DLL", smacker);
    WritePe(root / "JediKnight.EXE", {false, {"DDRAW.dll", "smackw32.DLL", "KERNEL32.dll"}});
    const auto jedi = ProbeGame(root.string(), "JediKnight.EXE");
    CHECK(jedi.watcom && DefaultsFor(jedi).cpu == "translator");
    CHECK(DefaultsFor(jedi).summary == "ddraw,watcom graphics=auto");
    // A program that doesn't load it stays on Native, beside it or in another folder.
    WritePe(root / "Setup.exe", {false, {"KERNEL32.dll"}});
    WritePe(root / "bin/Other.exe", {false, {"smackw32.dll"}});
    CHECK(!ProbeGame(root.string(), "Setup.exe").watcom && !ProbeGame(root.string(), "bin/Other.exe").watcom);
    // Loaded when first called, or by another library of the folder; two libraries that load each other are read once.
    PeSpec delayed{false, {"KERNEL32.dll"}};
    delayed.delay_imports = {"smackw32.dll"};
    WritePe(root / "Delayed.exe", delayed);
    WritePe(root / "video.dll", {false, {"engine.dll", "SmackW32.dll"}});
    WritePe(root / "engine.dll", {false, {"video.dll"}});
    WritePe(root / "Engine.exe", {false, {"engine.dll"}});
    CHECK(ProbeGame(root.string(), "Delayed.exe").watcom && ProbeGame(root.string(), "Engine.exe").watcom);
    PeSpec player{false, {"KERNEL32.dll"}};
    player.delay_imports = {"smackw32.dll"};
    WritePe(root / "player.dll", player);
    WritePe(root / "Player.exe", {false, {"player.dll"}});
    CHECK(ProbeGame(root.string(), "Player.exe").watcom);
    WritePe(root / "a/x.dll", {false, {"y.dll"}});
    WritePe(root / "a/y.dll", {false, {"x.dll"}});
    WritePe(root / "a/Loop.exe", {false, {"x.dll"}});
    CHECK(!ProbeGame(root.string(), "a/Loop.exe").watcom);
    // Not a 64-bit program, nor a 64-bit library, which a 32-bit program can't load.
    WritePe(root / "x64.exe", {true, {"smackw32.dll"}});
    CHECK(!ProbeGame(root.string(), "x64.exe").watcom);
    PeSpec wide = smacker;
    wide.pe64 = true;
    WritePe(root / "b/smackw32.dll", wide);
    WritePe(root / "b/Game.exe", {false, {"smackw32.dll"}});
    CHECK(!ProbeGame(root.string(), "b/Game.exe").watcom);
  }
  {  // Godot and Source.
    const auto root = fresh();
    WritePe(root / "win/garagerally.exe", {true, {"KERNEL32.dll"}, false, false, "vulkan-1.dll"});
    Touch(root / "win/garagerally.pck");
    const auto godot = DefaultsFor(ProbeGame(root.string(), "win/garagerally.exe"));
    CHECK(godot.graphics == "opengl" && godot.arguments == "--rendering-driver opengl3");
    CHECK(godot.summary.find("godot-compatibility") == std::string::npos);  // a pack that can't be read: Vulkan, as before
    WritePe(root / "hl2.exe", {false, {"KERNEL32.dll"}});
    WritePe(root / "bin/engine.dll", {false, {"d3d9.dll"}});
    const auto source = DefaultsFor(ProbeGame(root.string(), "hl2.exe"));
    CHECK(source.graphics == "dxvk" && source.resolution_arguments == "-w {w} -h {h}");
  }
  {  // ScummVM (Myst: Masterpiece Edition, #440): SDL loads opengl32 at run time, so the program names no graphics
    // library. Under DXVK it quits with "Could not load any graphics mode"; it is known by its program's name.
    const auto root = fresh();
    WritePe(root / "ScummVM/scummvm.exe", {true, {"KERNEL32.dll", "SDL2.dll"}});
    WritePe(root / "ScummVM/SDL2.dll", {true, {"KERNEL32.dll", "USER32.dll"}});
    auto defaults = DefaultsFor(ProbeGame(root.string(), "ScummVM/scummvm.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.summary == "scummvm graphics=opengl" && defaults.arguments.empty());
    CHECK(DetectedLabel(defaults.summary) == "ScummVM \xC2\xB7 OpenGL");
    // Another program beside the same SDL2.dll that names nothing is no ScummVM (an N64 recompilation draws with
    // Direct3D 12 or Vulkan through SDL): DXVK, as before.
    WritePe(root / "ScummVM/Recomp.exe", {true, {"KERNEL32.dll", "SDL2.dll"}});
    defaults = DefaultsFor(ProbeGame(root.string(), "ScummVM/Recomp.exe"));
    CHECK(defaults.graphics == "dxvk" && defaults.summary == "unknown graphics=dxvk");
    // Its own name wins over a file beside it that marks another engine.
    Touch(root / "ScummVM/data.win");
    CHECK(ProbeGame(root.string(), "ScummVM/scummvm.exe").engine == "scummvm");
  }
  {  // GoldSrc (Counter-Strike, #739): hl.exe beside hw.dll and Half-Life's valve folder. Its menus take only a mouse
    // and the game no Xbox controller, so it starts as a keyboard and mouse with the WASD and mouse layout, and B
    // (the buy menu) on the touchpad's right half.
    const auto root = fresh();
    WritePe(root / "hl.exe", {false, {"KERNEL32.dll", "USER32.dll"}});
    WritePe(root / "hw.dll", {false, {"KERNEL32.dll", "OPENGL32.dll", "DDRAW.dll"}});
    fs::create_directories(root / "valve");
    fs::create_directories(root / "cstrike");
    const auto probe = ProbeGame(root.string(), "hl.exe");
    CHECK(probe.engine == "goldsrc");
    CHECK(GoldSrcProgram(root.string(), "hl.exe"));
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.graphics == "opengl" && defaults.summary == "goldsrc,ddraw,opengl graphics=opengl");
    CHECK(DetectedLabel(defaults.summary) == "GoldSrc \xC2\xB7 OpenGL");
    CHECK(defaults.controller == "keyboard" && defaults.controller_layout == GoldSrcControllerLayout());
    ControllerLayout layout;
    std::string why;
    CHECK(ParseControllerLayout(defaults.controller_layout, &layout, &why));
    CHECK(layout[LayoutInput::kTouchpadRight].target == KeyTarget({"b"}));
    CHECK(layout[LayoutInput::kCross].target == KeyTarget({"space"}));
    CHECK(layout[LayoutInput::kR2].target == MouseTarget("left"));
    CHECK(layout[LayoutInput::kRightStick].stick.mode == StickMode::kMouse);
    CHECK(layout[LayoutInput::kLeftStick].stick.mode == StickMode::kKeys);
    // Every other input sends what WASD and mouse sends.
    ControllerLayout wasd;
    CHECK(ParseControllerLayout(FindControllerLayoutTemplate("wasd-mouse")->text, &wasd, nullptr));
    for (const auto input : LayoutInputs())
      if (input != LayoutInput::kTouchpadRight) CHECK(layout[input].target == wasd[input].target);
    // Without Half-Life's valve folder it is no GoldSrc game, and keeps Playden's controls.
    fs::remove_all(root / "valve");
    const auto other = DefaultsFor(ProbeGame(root.string(), "hl.exe"));
    CHECK(other.summary == "ddraw,opengl graphics=opengl" && other.controller.empty() && other.controller_layout.empty());
    CHECK(!GoldSrcProgram(root.string(), "hl.exe"));
  }
  {  // A Godot 4 project's renderer, from project.binary in its pack (MONOMOON, #1328). Only the Compatibility renderer
    // keeps OpenGL; anything Playden can't read stays as before.
    const auto root = fresh();
    const auto pck = (root / "Game.pck").string();
    const std::string monomoon_files = "x";
    const auto compatibility = ProjectBinary({{"application/config/name", "MONOMOON"},
                                              {"rendering/renderer/rendering_method", "gl_compatibility"}});
    for (const std::uint32_t format : {2u, 3u, 4u}) {
      Write(pck, GodotPack(format, 4, {{"icon.png", monomoon_files}, {"project.binary", compatibility}}));
      CHECK(GodotRenderingMethod(pck) == "gl_compatibility");
    }
    WritePe(root / "Game.exe", {true, {"KERNEL32.dll", "d3d12.dll", "dxgi.dll", "OPENGL32.dll"}, false, false, "vulkan-1.dll"});
    auto probe = ProbeGame(root.string(), "Game.exe");
    CHECK(probe.engine == "godot" && probe.godot_compatibility);
    auto defaults = DefaultsFor(probe);
    CHECK(defaults.graphics == "opengl" && defaults.arguments == "--rendering-driver opengl3" &&
          defaults.summary.rfind("godot,godot-compatibility,", 0) == 0);
    CHECK(DetectedLabel(defaults.summary) == "Godot \xC2\xB7 OpenGL");
    // Forward+ (Slay the Spire 2), also when only the mobile override names the Compatibility renderer, and Mobile.
    Write(pck, GodotPack(4, 4, {{"project.binary", ProjectBinary({{"rendering/renderer/rendering_method.mobile",
                                                                    "gl_compatibility"},
                                                                   {"rendering/renderer/rendering_method", "forward_plus"}})}}));
    CHECK(GodotRenderingMethod(pck) == "forward_plus" && !ProbeGame(root.string(), "Game.exe").godot_compatibility);
    Write(pck, GodotPack(2, 4, {{"project.binary", ProjectBinary({{"rendering/renderer/rendering_method.mobile",
                                                                    "gl_compatibility"}})}}));
    CHECK(GodotRenderingMethod(pck) == "forward_plus");  // not set: Godot's default
    Write(pck, GodotPack(3, 4, {{"project.binary", ProjectBinary({{"rendering/renderer/rendering_method", "mobile"}})}}));
    CHECK(GodotRenderingMethod(pck) == "mobile");
    // What can't be read stays on Vulkan: an encrypted directory or project file, a pack split over files, Godot 3's
    // pack, an unknown format, a file cut short, a value that isn't a renderer's name.
    const auto unread = [&](const std::string& bytes) {
      Write(pck, bytes);
      return GodotRenderingMethod(pck).empty() && !ProbeGame(root.string(), "Game.exe").godot_compatibility;
    };
    CHECK(unread(GodotPack(4, 4, {{"project.binary", compatibility}}, 2 | 1)));
    CHECK(unread(GodotPack(4, 4, {{"project.binary", compatibility}}, 2 | 4)));
    CHECK(unread(GodotPack(4, 4, {{"project.binary", compatibility}}, 2, 1)));
    CHECK(unread(GodotPack(1, 3, {{"project.binary", compatibility}})));
    CHECK(unread(GodotPack(5, 4, {{"project.binary", compatibility}})));
    const auto whole = GodotPack(4, 4, {{"project.binary", compatibility}});
    CHECK(unread(whole.substr(0, whole.size() - 10)));
    CHECK(unread(GodotPack(4, 4, {{"project.binary", compatibility.substr(0, compatibility.size() - 4)}})));
    CHECK(unread(GodotPack(4, 4, {{"project.binary", ProjectBinary({{"rendering/renderer/rendering_method", "vulkan"}})}})));
    CHECK(unread(GodotPack(4, 4, {{"other.binary", compatibility}})));
    CHECK(unread("x"));
  }
  {  // HashLink (Dead Cells): the graphics library is a .hdll beside the program, loaded at run time.
    const auto root = fresh();
    WritePe(root / "deadcells.exe", {true, {"libhl.dll", "KERNEL32.dll"}});
    Touch(root / "libhl.dll");
    Touch(root / "directx.hdll");
    Touch(root / "sdl.hdll");
    const auto hashlink = DefaultsFor(ProbeGame(root.string(), "deadcells.exe"));
    CHECK(hashlink.graphics == "dxvk" && hashlink.summary == "hashlink,d3d11,opengl graphics=dxvk");
    CHECK(DetectedLabel(hashlink.summary) == "HashLink \xC2\xB7 Direct3D 11");
    fs::remove(root / "directx.hdll");
    CHECK(DefaultsFor(ProbeGame(root.string(), "deadcells.exe")).graphics == "opengl");
  }
  {  // Java (Slay the Spire): the Steam entry runs the bundled JRE; LWJGL draws with OpenGL.
    const auto root = fresh();
    WritePe(root / "jre/bin/javaw.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "SlayTheSpire.exe", {true, {"KERNEL32.dll"}});
    const auto java = DefaultsFor(ProbeGame(root.string(), "jre/bin/javaw.exe"));
    CHECK(java.graphics == "opengl" && DetectedLabel(java.summary) == "Java \xC2\xB7 OpenGL");
    CHECK(DefaultsFor(ProbeGame(root.string(), "SlayTheSpire.exe")).graphics == "opengl");
    WritePe(root / "Native.exe", {true, {"d3d11.dll", "KERNEL32.dll"}});
    CHECK(DefaultsFor(ProbeGame(root.string(), "Native.exe")).graphics == "dxvk");
  }
  {  // XNA (Celeste): a .NET program naming the framework runs on Wine Mono's FNA, which draws with OpenGL.
    const auto root = fresh();
    WritePe(root / "Celeste.exe", {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework.Game"});
    RuntimeAbilities mono;
    mono.wine_mono = true;
    const auto xna = DefaultsFor(ProbeGame(root.string(), "Celeste.exe"), mono);
    CHECK(xna.refusal.empty() && xna.graphics == "opengl" && DetectedLabel(xna.summary) == "XNA \xC2\xB7 OpenGL");
    // FNA builds have no Microsoft.Xna.Framework.Game assembly; FEZ.exe names the graphics namespace and
    // GraphicsDeviceManager.
    WritePe(root / "FEZ.exe", {false, {"mscoree.dll"}, true, false,
                               "Microsoft.Xna.Framework Microsoft.Xna.Framework.Graphics GraphicsDeviceManager"});
    CHECK(ProbeGame(root.string(), "FEZ.exe").engine == "xna");
    // The framework's name alone is not an XNA game: Borderlands 2's 2K launcher reads the pad through XNA's input.
    WritePe(root / "Launcher.exe",
            {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework Microsoft.Xna.Framework.Input"});
    const auto launcher = ProbeGame(root.string(), "Launcher.exe");
    CHECK(launcher.dotnet && launcher.engine.empty());
  }
  {  // LÖVE (Balatro): OpenGL, found through love.dll beside the program.
    const auto root = fresh();
    WritePe(root / "Balatro.exe", {true, {"love.dll", "lua51.dll", "KERNEL32.dll"}});
    WritePe(root / "love.dll", {true, {"SDL2.dll", "KERNEL32.dll"}});
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "Balatro.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.summary == "love graphics=opengl");
    CHECK(DetectedLabel(defaults.summary) == "L\xC3\x96VE \xC2\xB7 OpenGL");
  }
  {  // Ren'Py: its Python loads SDL and OpenGL at run time, so the program names no graphics library (#1232, #960).
    // Under DXVK it stops at its presplash with "No matching GL pixel format available".
    const auto root = fresh();
    // Ren'Py 8 (City Lights and Love Bites): a 64-bit program, lib/py3-windows-x86_64/librenpython.dll.
    WritePe(root / "CityLights.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "renpy");
    fs::create_directories(root / "game");
    Touch(root / "lib/py3-windows-x86_64/librenpython.dll");
    auto defaults = DefaultsFor(ProbeGame(root.string(), "CityLights.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.summary == "renpy graphics=opengl");
    CHECK(DetectedLabel(defaults.summary) == "Ren'Py \xC2\xB7 OpenGL");
    // Without its renpy folder it is no Ren'Py game, and nothing names a graphics library: DXVK, as before.
    fs::remove_all(root / "renpy");
    defaults = DefaultsFor(ProbeGame(root.string(), "CityLights.exe"));
    CHECK(defaults.graphics == "dxvk" && defaults.summary == "unknown graphics=dxvk");
    // Nor with a lib folder that holds no Ren'Py Python.
    fs::create_directories(root / "renpy");
    fs::remove(root / "lib/py3-windows-x86_64/librenpython.dll");
    Touch(root / "lib/py3-windows-x86_64/readme.txt");
    CHECK(ProbeGame(root.string(), "CityLights.exe").engine.empty());
  }
  {  // Ren'Py 7 (Roadwarden): a 32-bit program, lib/py2-windows-i686/librenpython.dll, in a folder of its own.
    const auto root = fresh();
    WritePe(root / "Roadwarden/Roadwarden.exe", {false, {"KERNEL32.dll"}});
    fs::create_directories(root / "Roadwarden/renpy");
    Touch(root / "Roadwarden/lib/py2-windows-i686/librenpython.dll");
    Touch(root / "Roadwarden/lib/py2-windows-x86_64/librenpython.dll");
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "Roadwarden/Roadwarden.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.summary == "renpy graphics=opengl");
  }
  {  // Ren'Py 6 (Doki Doki Literature Club): the program at the top only starts lib/windows-i686/DDLC.exe, the game.
    const auto root = fresh();
    WritePe(root / "DDLC.exe", {false, {"KERNEL32.dll"}});
    fs::create_directories(root / "renpy");
    WritePe(root / "lib/windows-i686/DDLC.exe", {false, {"python27.dll", "KERNEL32.dll"}});
    Touch(root / "lib/windows-i686/python27.dll");
    CHECK(DefaultsFor(ProbeGame(root.string(), "lib/windows-i686/DDLC.exe")).summary == "renpy graphics=opengl");
    CHECK(DefaultsFor(ProbeGame(root.string(), "DDLC.exe")).summary == "renpy graphics=opengl");
    // A lib folder that is a link to elsewhere isn't the game's.
    fs::create_directories(root / "elsewhere/windows-i686");
    WritePe(root / "elsewhere/windows-i686/Other.exe", {false, {"python27.dll", "KERNEL32.dll"}});
    fs::create_directory_symlink(root / "elsewhere", root / "lib2");
    fs::rename(root / "lib", root / "lib-real");
    fs::rename(root / "lib2", root / "lib");
    CHECK(ProbeGame(root.string(), "lib/windows-i686/Other.exe").engine.empty());
    fs::remove(root / "lib");
    fs::rename(root / "lib-real", root / "lib");
    // Nothing above the game's folder counts: a game installed in a folder that happens to be lib/windows-i686.
    CHECK(ProbeGame((root / "lib/windows-i686").string(), "DDLC.exe").engine.empty());
    // A lib/windows-* program with no renpy folder two levels up is some other game's.
    fs::remove_all(root / "renpy");
    CHECK(ProbeGame(root.string(), "lib/windows-i686/DDLC.exe").engine.empty());
  }
  {  // MonoGame DesktopGL (Stardew Valley, #1224): a .NET 6 app host that names nothing of the framework. Under DXVK it
    // stops at "Failed to create graphics device!"; MonoGame.Framework.dll with SDL2.dll beside it draws with OpenGL.
    const auto root = fresh();
    WritePe(root / "Stardew Valley.exe", {true, {"KERNEL32.dll"}});
    Touch(root / "Stardew Valley.dll");
    Touch(root / "MonoGame.Framework.dll");
    Touch(root / "SDL2.dll");
    auto defaults = DefaultsFor(ProbeGame(root.string(), "Stardew Valley.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.summary == "monogame graphics=opengl");
    CHECK(DetectedLabel(defaults.summary) == "MonoGame \xC2\xB7 OpenGL");
    // The WindowsDX build ships the same MonoGame.Framework.dll with SharpDX for Direct3D 11: DXVK, as before.
    Touch(root / "SharpDX.Direct3D11.dll");
    defaults = DefaultsFor(ProbeGame(root.string(), "Stardew Valley.exe"));
    CHECK(defaults.graphics == "dxvk" && defaults.summary == "unknown graphics=dxvk");
    // Without SDL2.dll it is no DesktopGL build either.
    fs::remove(root / "SharpDX.Direct3D11.dll");
    // SharpDX for the controller alone draws nothing.
    Touch(root / "SharpDX.dll");
    Touch(root / "SharpDX.XInput.dll");
    CHECK(ProbeGame(root.string(), "Stardew Valley.exe").engine == "monogame");
    fs::remove(root / "SDL2.dll");
    CHECK(ProbeGame(root.string(), "Stardew Valley.exe").engine.empty());
    // A .NET Framework program that names XNA's parts stays XNA's, beside the same DesktopGL files: it is the game.
    Touch(root / "SDL2.dll");
    WritePe(root / "Game.exe", {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework GraphicsDeviceManager"});
    CHECK(ProbeGame(root.string(), "Game.exe").engine == "xna");
  }
  {  // MonoGame DesktopGL with SDL2.dll in the folder of the process's architecture (Quaver, #1607).
    const auto root = fresh();
    WritePe(root / "Quaver.exe", {true, {"KERNEL32.dll"}});
    Touch(root / "Quaver.dll");
    Touch(root / "MonoGame.Framework.dll");
    CHECK(ProbeGame(root.string(), "Quaver.exe").engine.empty());
    fs::create_directories(root / "x64");
    Touch(root / "x64/soft_oal.dll");
    CHECK(ProbeGame(root.string(), "Quaver.exe").engine.empty());
    Touch(root / "x64/SDL2.dll");
    CHECK(DefaultsFor(ProbeGame(root.string(), "Quaver.exe")).summary == "monogame graphics=opengl");
    // A native program beside it that imports Direct3D itself draws with that.
    WritePe(root / "Editor.exe", {true, {"d3d11.dll", "KERNEL32.dll"}});
    CHECK(DefaultsFor(ProbeGame(root.string(), "Editor.exe")).graphics == "dxvk");
    // A 32-bit .NET program may run as 64-bit; a 32-bit native one can't load the 64-bit SDL2.dll, nor the reverse.
    WritePe(root / "Any.exe", {false, {"mscoree.dll"}, true});
    WritePe(root / "Quaver32.exe", {false, {"KERNEL32.dll"}});
    CHECK(ProbeGame(root.string(), "Any.exe").engine == "monogame");
    CHECK(ProbeGame(root.string(), "Quaver32.exe").engine.empty());
    fs::rename(root / "x64", root / "x86");
    CHECK(ProbeGame(root.string(), "Any.exe").engine == "monogame");
    CHECK(ProbeGame(root.string(), "Quaver32.exe").engine == "monogame");
    CHECK(ProbeGame(root.string(), "Quaver.exe").engine.empty());
    // The same folder without MonoGame is some other SDL game's.
    fs::remove(root / "MonoGame.Framework.dll");
    CHECK(ProbeGame(root.string(), "Quaver.exe").engine.empty());
  }
  {  // MonoGame's WindowsDX build whose program names XNA's parts (Star Singularity, #1521): it draws with Direct3D 11
    // only, so it gets DXVK, and it is still the game rather than a .NET launcher.
    const auto root = fresh();
    WritePe(root / "StarSingularity.exe",
            {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework.Graphics GraphicsDeviceManager"});
    Touch(root / "MonoGame.Framework.dll");
    Touch(root / "SharpDX.dll");
    Touch(root / "SharpDX.Direct3D11.dll");
    Touch(root / "SharpDX.DXGI.dll");
    Touch(root / "SharpDX.XAudio2.dll");
    RuntimeAbilities mono;
    mono.wine_mono = true;
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "StarSingularity.exe"), mono);
    CHECK(defaults.graphics == "dxvk" && defaults.summary == "xna,d3d11 graphics=dxvk");
    CHECK(DetectedLabel(defaults.summary) == "XNA \xC2\xB7 Direct3D 11");
    // TowerFall is an XNA game that reads controllers through SharpDX, without MonoGame: OpenGL, as before (#1151).
    const auto towerfall = fresh();
    WritePe(towerfall / "TowerFall.exe", {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework.Game"});
    Touch(towerfall / "SharpDX.dll");
    Touch(towerfall / "SharpDX.DirectInput.dll");
    CHECK(DefaultsFor(ProbeGame(towerfall.string(), "TowerFall.exe"), mono).summary == "xna graphics=opengl");
  }
  {  // FNA beside a .NET program that names nothing of XNA (Amorous, #1564: its game is in Amorous.Game.dll).
    const auto root = fresh();
    WritePe(root / "Amorous.Game.Windows.exe", {false, {"mscoree.dll"}, true});
    Touch(root / "Amorous.Game.dll");
    RuntimeAbilities mono;
    mono.wine_mono = true;
    CHECK(DefaultsFor(ProbeGame(root.string(), "Amorous.Game.Windows.exe"), mono).summary == "unknown graphics=dxvk");
    Touch(root / "FNA.dll");
    fs::create_directories(root / "x64");
    Touch(root / "x64/SDL2.dll");
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "Amorous.Game.Windows.exe"), mono);
    CHECK(defaults.graphics == "opengl" && defaults.summary == "xna graphics=opengl");
    // A native program beside it is not .NET's, and one that imports a graphics library draws with that.
    WritePe(root / "Native.exe", {false, {"KERNEL32.dll"}});
    CHECK(ProbeGame(root.string(), "Native.exe").engine.empty());
    WritePe(root / "Mixed.exe", {false, {"mscoree.dll", "d3d9.dll"}, true});
    CHECK(DefaultsFor(ProbeGame(root.string(), "Mixed.exe"), mono).graphics == "dxvk");
  }
  {  // SIL (FTL): OpenGL, though the program also imports Direct3D 11; known by its settings names.
    const auto root = fresh();
    PeSpec ftl{false, {"OPENGL32.dll", "d3d11.dll", "KERNEL32.dll"}};
    ftl.text = "SIL_WINDOWS_USE_RAWINPUT";
    WritePe(root / "FTLGame.exe", ftl);
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "FTLGame.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.summary.rfind("sil,", 0) == 0);
    CHECK(DetectedLabel(defaults.summary) == "SIL \xC2\xB7 OpenGL");
  }
  {  // 64-bit NW.js (Look Outside, RPG Maker MZ) runs Chromium in one process on DXVK.
    const auto root = fresh();
    WritePe(root / "Game.exe", {true, {"nw.dll", "KERNEL32.dll"}});
    WritePe(root / "nw.dll", {true, {"dxgi.dll", "KERNEL32.dll"}});
    RuntimeAbilities abilities;
    abilities.driver_threads = true;
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "Game.exe"), abilities);
    CHECK(defaults.refusal.empty());
    CHECK(defaults.summary.rfind("nwjs,", 0) == 0 && defaults.graphics == "dxvk");
    CHECK(defaults.arguments.find("--single-process") != std::string::npos);
    CHECK(defaults.arguments.find("--enable-low-end-device-mode") == std::string::npos);
    CHECK(defaults.arguments.find("--js-flags=--max-old-space-size=1024") != std::string::npos);
    // On a kit without it the game would hang in Xbox controller mode, so it stays refused.
    const auto older_kit = DefaultsFor(ProbeGame(root.string(), "Game.exe"));
    CHECK(older_kit.refusal.find("this runtime kit can't start") != std::string::npos && !older_kit.refusal_soft);
    CHECK(KitCapabilitiesFromManifest({"dxvk", kKitDriverThreads}, false).driver_threads);
    CHECK(!KitCapabilitiesFromManifest({"dxvk"}, false).driver_threads);
  }
  {  // 32-bit NW.js starts like 64-bit, on a kit with driver threads and with no "Try anyway". Older builds don't play yet.
    const auto root = fresh();
    WritePe(root / "OMORI.exe", {false, {"nw.dll", "KERNEL32.dll"}});
    WritePe(root / "nw.dll", {false, {"d3d11.dll", "dxgi.dll", "KERNEL32.dll"}});
    RuntimeAbilities abilities;
    abilities.driver_threads = true;
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "OMORI.exe"), abilities);
    CHECK(defaults.refusal.empty() && !defaults.refusal_soft);
    CHECK(defaults.graphics == "dxvk" && defaults.arguments.find("--single-process") != std::string::npos);
    const auto older_kit = DefaultsFor(ProbeGame(root.string(), "OMORI.exe"));
    CHECK(older_kit.refusal.find("this runtime kit can't start") != std::string::npos && !older_kit.refusal_soft);
  }
  {  // A saved recipe set up with older defaults for its engine takes the current ones, and keeps what it is.
    const auto root = fresh();
    WritePe(root / "Game.exe", {true, {"nw.dll", "KERNEL32.dll"}});
    WritePe(root / "nw.dll", {true, {"dxgi.dll", "KERNEL32.dll"}});
    KitCapabilities kit;
    kit.driver_threads = true;
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(3373660, "Look Outside", {{"", "", "Game.exe", "", ""}}, root.string(), &recipe, &reason, kit));
    // Changed these arguments? Raise DefaultsRevision("nwjs") too, so games already set up take them.
    CHECK(DefaultsRevision("nwjs") == 2);
    CHECK(recipe.arguments == "--single-process --in-process-gpu --no-sandbox --disable-gpu-sandbox --disable-breakpad "
                              "--js-flags=--max-old-space-size=1024");
    CHECK(recipe.defaults_revision == 2 && !RefreshRecipeDefaults(root.string(), kit, &recipe));
    GameRecipe saved;
    CHECK(ParseGameRecipe(SerializeGameRecipe(recipe), &saved, &reason) && saved.defaults_revision == 2);

    // As a recipe from before the revisions reads: no number, the old arguments.
    auto old = recipe;
    old.defaults_revision = 0;
    old.arguments = "--single-process";
    CHECK(ParseGameRecipe(SerializeGameRecipe(old), &saved, &reason) && saved.defaults_revision == 0);
    CHECK(SerializeGameRecipe(old).find("defaults_revision") == std::string::npos);
    auto missing = old;
    CHECK(!RefreshRecipeDefaults((root / "not-plugged-in").string(), kit, &missing) && missing.arguments == old.arguments);
    CHECK(RefreshRecipeDefaults(root.string(), kit, &old));
    CHECK(old.arguments == recipe.arguments && old.defaults_revision == 2);
    CHECK(old.id == recipe.id && old.version == recipe.version && old.launch_entries.size() == recipe.launch_entries.size());
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &old));

    // A recipe Playden didn't generate, and an engine whose defaults never changed, stay as they are.
    auto shipped = recipe;
    shipped.id = "steam-3373660-shipped-v1";
    shipped.defaults_revision = 0;
    shipped.arguments = "--mine";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &shipped) && shipped.arguments == "--mine");
    auto unity = recipe;
    unity.detected = "unity,d3d11 graphics=dxvk";
    unity.defaults_revision = 0;
    unity.arguments = "-force-d3d11";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &unity) && unity.arguments == "-force-d3d11");
    CHECK(DefaultsRevision("unity,d3d11 graphics=dxvk") == 0 && DefaultsRevision("nwjs,nwjs-0.86,d3d11") == 2);
  }
  {  // A Watcom program set up before Watcom got Translator: the next Play adds only that default.
    const auto root = fresh();
    PeSpec fallout{false, {"USER32.dll", "ddraw.dll"}};
    fallout.code_section = "BEGTEXT";
    WritePe(root / "falloutwHR.exe", fallout);
    WritePe(root / "Plain.exe", {false, {"USER32.dll", "ddraw.dll"}});
    KitCapabilities kit;
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(38400, "Fallout", {{"", "", "falloutwHR.exe", "", ""}}, root.string(), &recipe, &reason, kit));
    CHECK(recipe.defaults.at("cpu") == "translator" && !RefreshRecipeDefaults(root.string(), kit, &recipe));
    // As it was saved before: no cpu default, no watcom fact, a graphics value of its own.
    auto old = recipe;
    old.defaults.erase("cpu");
    old.detected = "ddraw graphics=auto";
    old.graphics = "dxvk";
    CHECK(WatcomProgram((root / "falloutwHR.exe").string()) && !WatcomProgram((root / "Plain.exe").string()));
    auto missing = old;
    CHECK(!RefreshRecipeDefaults((root / "not-plugged-in").string(), kit, &missing) && !missing.defaults.count("cpu"));
    CHECK(RefreshRecipeDefaults(root.string(), kit, &old));
    CHECK(old.defaults.at("cpu") == "translator" && old.detected == "ddraw,watcom graphics=auto" && old.graphics == "dxvk");
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &old));
    // A Native the recipe already says, a 32-bit program that isn't Watcom's and a 64-bit recipe stay as they are.
    // One linked with other section names (NFS3's Modern Patch), saved before as an unknown engine.
    PeSpec nfs3{false, {"USER32.dll", "DDRAW.dll"}};
    nfs3.code_section = ".code";
    nfs3.text = std::string(0x10, '\x90') + kWatcomEntry;
    WritePe(root / "nfs3.exe", nfs3);
    GameRecipe modern;
    CHECK(GenerateGameRecipe(4026531863u, "NFS3", {{"", "", "nfs3.exe", "", ""}}, root.string(), &modern, &reason, kit));
    CHECK(modern.defaults.at("cpu") == "translator");
    modern.defaults.erase("cpu");
    modern.detected = "unknown graphics=dxvk";
    CHECK(RefreshRecipeDefaults(root.string(), kit, &modern));
    CHECK(modern.defaults.at("cpu") == "translator" && modern.detected == "watcom graphics=dxvk");
    auto native = recipe;
    native.defaults["cpu"] = "native";
    native.detected = "ddraw graphics=auto";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &native) && native.defaults.at("cpu") == "native");
    auto plain = old;
    plain.defaults.erase("cpu");
    plain.detected = "unknown graphics=auto";
    plain.launch_entries.front().executable = "Plain.exe";
    // It takes "unknown"'s revision 5 once (no launcher in front of it, no Ren'Py, MonoGame, ScummVM or FNA), and nothing else.
    CHECK(RefreshRecipeDefaults(root.string(), kit, &plain) && !plain.defaults.count("cpu") && plain.defaults_revision == 5);
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &plain));
    // Grand Theft Auto as its reports have it: Microsoft's program in WINO, importing the Watcom library beside it (#1162).
    PeSpec smacker{false, {"KERNEL32.dll"}};
    smacker.code_section = "BEGTEXT";
    WritePe(root / "WINO/smackw32.dll", smacker);
    WritePe(root / "WINO/Grand Theft Auto.exe", {false, {"mss32.dll", "smackw32.DLL"}});
    auto gta = plain;
    gta.launch_entries.front().executable = "WINO/Grand Theft Auto.exe";
    gta.detected = "unknown graphics=dxvk";
    gta.graphics = "dxvk";
    CHECK(RefreshRecipeDefaults(root.string(), kit, &gta) && gta.defaults.at("cpu") == "translator");
    CHECK(gta.detected == "watcom graphics=dxvk" && !RefreshRecipeDefaults(root.string(), kit, &gta));
    auto x64 = plain;
    x64.launch_entries.front().executable = "falloutwHR.exe";
    x64.architecture = "pe64";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &x64) && !x64.defaults.count("cpu"));
    auto unknown = plain;
    unknown.launch_entries.front().executable = "falloutwHR.exe";
    CHECK(RefreshRecipeDefaults(root.string(), kit, &unknown) && unknown.detected == "watcom graphics=auto");
  }
  {  // node-webkit before NW.js 0.13 (CrossCode's demo): Chromium in the program, nw.pak beside it, no nw.dll.
    const auto root = fresh();
    WritePe(root / "crosscode-beta.exe", {false, {"KERNEL32.dll"}});
    Touch(root / "nw.pak");
    Touch(root / "libGLESv2.dll");
    const auto probe = ProbeGame(root.string(), "crosscode-beta.exe");
    CHECK(probe.engine == "nwjs" && probe.engine_version.empty() && !probe.x64);
    RuntimeAbilities abilities;
    abilities.driver_threads = true;
    CHECK(DefaultsFor(probe, abilities).refusal.empty());
  }
  {  // NW.js's version comes from nw.dll's FileVersion string (Look Outside: 0.94.0) and shows on the settings sheet.
    const auto root = fresh();
    WritePe(root / "Game.exe", {true, {"nw.dll", "KERNEL32.dll"}});
    PeSpec nw{true, {"dxgi.dll", "KERNEL32.dll"}};
    nw.resource = FixedFileInfo(0, 0) + FileVersionString("0.94.0");
    WritePe(root / "nw.dll", nw);
    const auto probe = ProbeGame(root.string(), "Game.exe");
    CHECK(probe.engine == "nwjs" && probe.engine_version == "0.94.0");
    const auto defaults = DefaultsFor(probe);
    CHECK(defaults.summary == "nwjs,nwjs-0.94.0,dxgi graphics=dxvk");
    CHECK(DetectedLabel(defaults.summary) == "NW.js 0.94.0 \xC2\xB7 Direct3D 11");
  }
  {  // Without a FileVersion string, the fixed file version; a build with neither (OMORI's) has no version.
    const auto root = fresh();
    WritePe(root / "Game.exe", {false, {"nw.dll", "KERNEL32.dll"}});
    PeSpec nw{false, {"dxgi.dll", "KERNEL32.dll"}};
    nw.resource = FixedFileInfo(29, 4u << 16);
    WritePe(root / "nw.dll", nw);
    CHECK(ProbeGame(root.string(), "Game.exe").engine_version == "0.29.4");
    nw.resource = FixedFileInfo(0, 0) + FileVersionString("");
    WritePe(root / "nw.dll", nw);
    const auto probe = ProbeGame(root.string(), "Game.exe");
    CHECK(probe.engine == "nwjs" && probe.engine_version.empty());
    CHECK(DefaultsFor(probe).summary == "nwjs,dxgi graphics=dxvk");
    CHECK(DetectedLabel(DefaultsFor(probe).summary) == "NW.js \xC2\xB7 Direct3D 11");
  }
  {  // Each anti-cheat folder has its own fact (#1418): BattlEye beside the program, Easy Anti-Cheat at the top.
    const auto root = fresh();
    WritePe(root / "Bin/Game.exe", {true, {"d3d11.dll"}});
    fs::create_directories(root / "Bin/BattlEye");
    auto probe = ProbeGame(root.string(), "Bin/Game.exe");
    CHECK(probe.battleye && !probe.easy_anticheat && probe.anticheat);
    CHECK(DefaultsFor(probe).summary == "d3d11,battleye graphics=dxvk");
    fs::create_directories(root / "EasyAntiCheat");
    probe = ProbeGame(root.string(), "Bin/Game.exe");
    CHECK(probe.battleye && probe.easy_anticheat && probe.anticheat);
    CHECK(DefaultsFor(probe).summary == "d3d11,easy-anti-cheat,battleye graphics=dxvk");
    CHECK(ProtectionLabel(DefaultsFor(probe).summary) == "Easy Anti-Cheat \xC2\xB7 BattlEye");
    // No folder, no fact.
    fs::remove_all(root / "EasyAntiCheat");
    fs::remove_all(root / "Bin/BattlEye");
    probe = ProbeGame(root.string(), "Bin/Game.exe");
    CHECK(!probe.anticheat && !probe.easy_anticheat && !probe.battleye && DefaultsFor(probe).summary == "d3d11 graphics=dxvk");
  }
  {  // A later launch entry's anti-cheat is in the game's files too: its facts join the recipe's summary (#1418).
    const auto root = fresh();
    WritePe(root / "Single.exe", {true, {"d3d11.dll"}});
    WritePe(root / "Multi/Multi.exe", {true, {"d3d11.dll"}});
    fs::create_directories(root / "Multi/BattlEye");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(9002, "Two modes", {{"sp", "Campaign", "Single.exe", "", ""}, {"mp", "Multiplayer", "Multi/Multi.exe", "Multi", ""}},
                             root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries.size() == 2 && recipe.detected == "d3d11,battleye graphics=dxvk");
    CHECK(ProtectionLabel(recipe.detected) == "BattlEye" && DetectedLabel(recipe.detected) == "Direct3D 11");
  }
  {  // A refresh reads the first program again; what the other programs had stays in the summary (#1418).
    const auto root = fresh();
    WritePe(root / "Game.exe", {true, {"nw.dll", "KERNEL32.dll"}});
    WritePe(root / "nw.dll", {true, {"dxgi.dll", "KERNEL32.dll"}});
    WritePe(root / "Online/Online.exe", {true, {"d3d11.dll"}});
    fs::create_directories(root / "Online/EasyAntiCheat");
    KitCapabilities kit;
    kit.driver_threads = true;
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(9003, "Web game", {{"game", "Play", "Game.exe", "", ""}, {"online", "Online", "Online/Online.exe", "Online", ""}},
                             root.string(), &recipe, &reason, kit));
    CHECK(SummaryHasFact(recipe.detected, "easy-anti-cheat") && SummaryHasFact(recipe.detected, "nwjs"));
    recipe.defaults_revision = 0;  // set up with older NW.js defaults: the next Play reads Game.exe again
    CHECK(RefreshRecipeDefaults(root.string(), kit, &recipe) && recipe.defaults_revision == DefaultsRevision("nwjs"));
    CHECK(ProtectionLabel(recipe.detected) == "Easy Anti-Cheat");
  }
  {  // The player's words for the DRM and anti-cheat a summary names, in a fixed order whatever the facts' order.
    CHECK(ProtectionLabel("").empty() && ProtectionLabel("unknown graphics=dxvk").empty());
    CHECK(ProtectionLabel("unity,d3d11 graphics=dxvk").empty());
    CHECK(ProtectionLabel("battleye,steam-stub,easy-anti-cheat,steam-ceg graphics=dxvk") ==
          "Steam CEG \xC2\xB7 SteamStub \xC2\xB7 Easy Anti-Cheat \xC2\xB7 BattlEye");
    // A summary written by an older Playden has only "anticheat": which one is not known.
    CHECK(ProtectionLabel("unreal,anticheat graphics=dxvk") == "Easy Anti-Cheat or BattlEye");
    CHECK(ProtectionLabel("unreal,anticheat,steam-ceg graphics=dxvk") == "Steam CEG \xC2\xB7 Easy Anti-Cheat or BattlEye");
    CHECK(ProtectionLabel("anticheat,battleye graphics=dxvk") == "BattlEye");
    // Facts after " graphics=" are not facts; a fact is a whole word.
    CHECK(ProtectionLabel("unity graphics=steam-ceg").empty() && ProtectionLabel("steam-ceg-x graphics=dxvk").empty());
    // A summary without " graphics=" (a shared recipe's detected) still has its facts.
    CHECK(ProtectionLabel("unity,steam-stub") == "SteamStub");
  }
  {  // An Unreal root program is replaced by its Shipping program, which starts in its own folder.
    const auto root = fresh();
    WritePe(root / "Game.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "Engine/Binaries/Win64");
    WritePe(root / "Game/Binaries/Win64/Game-Win64-Shipping.exe", {true, {"d3d11.dll", "d3d12.dll"}});
    Touch(root / "EasyAntiCheat/settings.json");
    const auto probe = ProbeGame(root.string(), "Game.exe");
    CHECK(probe.engine == "unreal" && probe.unreal_program == "Game/Binaries/Win64/Game-Win64-Shipping.exe");
    CHECK(probe.anticheat && probe.easy_anticheat && !probe.battleye && DefaultsFor(probe).arguments == "-dx11");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(9001, "Unreal", {{"", "", "Game.exe", "", "-nosplash"}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries[0].executable == "Game/Binaries/Win64/Game-Win64-Shipping.exe");
    CHECK(recipe.launch_entries[0].working_directory == "Game/Binaries/Win64");
    CHECK(recipe.launch_entries[0].arguments == "-nosplash" && recipe.arguments == "-dx11" && recipe.graphics == "dxvk");
    CHECK(recipe.detected == "unreal,easy-anti-cheat graphics=dxvk");
    CHECK(ProtectionLabel(recipe.detected) == "Easy Anti-Cheat" && DetectedLabel(recipe.detected) == "Unreal Engine \xC2\xB7 Direct3D 11");
    // Unreal 4 stays on Direct3D 11 with vkd3d-proton in the kit.
    RuntimeAbilities vkd3d;
    vkd3d.vkd3d_proton = true;
    CHECK(!probe.unreal5 && DefaultsFor(probe, vkd3d).d3d12.empty());
  }
  {  // Unreal 5 (Nanite's settings in the Shipping program, behind the root launcher) gets vkd3d-proton.
    const auto root = fresh();
    WritePe(root / "Hellraiser.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "Engine/Binaries/Win64");
    PeSpec shipping{true, {"d3d11.dll", "d3d12.dll"}};
    shipping.text = std::string("r\0.\0N\0a\0n\0i\0t\0e\0.\0", 18);
    WritePe(root / "Hellraiser/Binaries/Win64/Hellraiser-Win64-Shipping.exe", shipping);
    const auto probe = ProbeGame(root.string(), "Hellraiser.exe");
    CHECK(probe.engine == "unreal" && probe.unreal5);
    RuntimeAbilities vkd3d;
    vkd3d.vkd3d_proton = true;
    const auto defaults = DefaultsFor(probe, vkd3d);
    CHECK(defaults.d3d12 == "vkd3d-proton" && defaults.arguments == "-dx11" && defaults.graphics == "dxvk");
    CHECK(defaults.summary == "unreal5,dx12 graphics=dxvk");
    CHECK(DetectedLabel(defaults.summary) == "Unreal Engine 5 \xC2\xB7 Direct3D 12");
    // Without vkd3d-proton it starts on Direct3D 11, as before.
    const auto older = DefaultsFor(probe);
    CHECK(older.d3d12.empty() && older.arguments == "-dx11");
    CHECK(DetectedLabel(older.summary) == "Unreal Engine 5 \xC2\xB7 Direct3D 11");
    // Started as the Shipping program itself (which imports d3d12), the same, label included.
    // A redistributable installer beside the Engine folder is not the game (the Program picker labelled it Unreal 5).
    WritePe(root / "VC_redist.x64.exe", {false, {"KERNEL32.dll"}});
    const auto redist = ProbeGame(root.string(), "VC_redist.x64.exe");
    CHECK(redist.engine.empty() && !redist.unreal5 && redist.unreal_program.empty());
    const auto direct = ProbeGame(root.string(), "Hellraiser/Binaries/Win64/Hellraiser-Win64-Shipping.exe");
    CHECK(direct.unreal5 && DefaultsFor(direct, vkd3d).d3d12 == "vkd3d-proton");
    CHECK(DetectedLabel(DefaultsFor(direct).summary) == "Unreal Engine 5 \xC2\xB7 Direct3D 11");
    CHECK(DetectedLabel(DefaultsFor(direct, vkd3d).summary) == "Unreal Engine 5 \xC2\xB7 Direct3D 12");
    // The generated recipe starts it with -dx12 on a kit with vkd3d-proton.
    KitCapabilities vkd3d_kit;
    vkd3d_kit.vkd3d_proton = true;
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(5184670, "Hellraiser", {{"", "", "Hellraiser.exe", "", ""}}, root.string(), &recipe,
                             &reason, vkd3d_kit));
    CHECK(recipe.defaults.at("d3d12") == "vkd3d-proton" && recipe.arguments == "-dx11");
    EffectiveSettings settings;
    SettingsError error;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, vkd3d_kit, &settings, &error));
    CHECK(settings.vkd3d_proton && settings.values.at("arguments").value == "-dx12");
  }
  {  // An Unreal 5 project cooked with Shader Model 5's shaders only (none of 6's) may leave Direct3D 12 out: -dx12
     // stopped Drunken Goddess Reflux before its first frame (#1526). It may also leave Direct3D 11 out (Mark of the
     // Deep, on -dx12). It starts with no renderer argument, on the one its project picks, with vkd3d-proton there.
    const auto root = fresh();
    WritePe(root / "Goddess.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "Engine/Binaries/Win64");
    PeSpec shipping{true, {"d3d11.dll", "d3d12.dll"}};
    shipping.text = std::string("r\0.\0N\0a\0n\0i\0t\0e\0.\0", 18);
    const std::string program = "Goddess/Binaries/Win64/Goddess-Win64-Shipping.exe";
    WritePe(root / program, shipping);
    const auto paks = root / "Goddess/Content/Paks";
    // global.utoc holds no names.
    Write(paks / "global.utoc", IoStoreToc("", 0));
    Write(paks / "Goddess-Windows.utoc",
          IoStoreToc("ShaderArchive-Global-PCD3D_SM5-PCD3D_SM5.ushaderbytecode"
                     "ShaderArchive-Goddess-PCD3D_SM5-PCD3D_SM5.ushaderbytecode"));
    // A name in the pak's data, not its index, doesn't count.
    Write(paks / "Goddess-Windows.pak", Pak("PCD3D_SM6 in a file's bytes", "GlobalShaderCache-PCD3D_SM5.bin"));
    CHECK(UnrealShaderFormats(paks.string()) == std::set<std::string>{"PCD3D_SM5"});
    RuntimeAbilities vkd3d;
    vkd3d.vkd3d_proton = true;
    for (const char* started : {"Goddess.exe", program.c_str()}) {
      const auto probe = ProbeGame(root.string(), started);
      CHECK(probe.unreal5 && probe.unreal_sm5_only);
      const auto defaults = DefaultsFor(probe, vkd3d);
      CHECK(defaults.d3d12 == "vkd3d-proton" && defaults.arguments.empty() && defaults.graphics == "dxvk");
      CHECK(SummaryHasFact(defaults.summary, "dx11-12") && !SummaryHasFact(defaults.summary, "dx12"));
      CHECK(DetectedLabel(defaults.summary) == "Unreal Engine 5 \xC2\xB7 Direct3D 11 and 12");
      // Without vkd3d-proton, Direct3D 11 as before.
      const auto older = DefaultsFor(probe);
      CHECK(older.d3d12.empty() && older.arguments == "-dx11");
      CHECK(DetectedLabel(older.summary) == "Unreal Engine 5 \xC2\xB7 Direct3D 11");
      // Sorting programs leaves the packages unread.
      CHECK(!ProbeGame(root.string(), started, false).unreal_sm5_only);
    }
    KitCapabilities vkd3d_kit;
    vkd3d_kit.vkd3d_proton = true;
    vkd3d_kit.opengl_zink = true;  // the profile's [debug] env lines
    vkd3d_kit.system_memory_video = true;
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(4242, "Example", {{"", "", "Goddess.exe", "", ""}}, root.string(),
                             &recipe, &reason, vkd3d_kit));
    CHECK(recipe.defaults.at("d3d12") == "vkd3d-proton" && recipe.arguments.empty() && recipe.defaults_revision == 2);
    EffectiveSettings settings;
    SettingsError error;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, vkd3d_kit, &settings, &error));
    CHECK(settings.vkd3d_proton && settings.values.at("arguments").value.empty());

    CHECK(!recipe.defaults.count("video_decoding") && !ApplyGameDefaults(&recipe));  // only for a game known to need it
    {  // Drunken Goddess Reflux draws with Direct3D 11, where the decoder's shared textures came out green (#1560): its
       // videos are decoded to system memory, which needs vkd3d-proton out of the way.
      GameRecipe goddess;
      CHECK(GenerateGameRecipe(4150720, "Drunken Goddess Reflux", {{"", "", "Goddess.exe", "", ""}}, root.string(),
                               &goddess, &reason, vkd3d_kit));
      CHECK(goddess.defaults.count("video_decoding") && goddess.defaults.at("video_decoding") == "memory");
      CHECK(goddess.arguments.empty() && goddess.graphics == "dxvk" && goddess.detected == recipe.detected);
      CHECK(!ApplyGameDefaults(&goddess));
      CHECK(BuildEffectiveSettings(goddess, nullptr, {}, vkd3d_kit, &settings, &error));
      CHECK(!settings.vkd3d_proton && settings.dll_overrides == kDxvkOverrides && settings.values.at("arguments").value.empty());
      ProsperoProfile profile;
      CHECK(RenderProsperoProfile(goddess, settings, {"playden-steam-4150720", "/data/playden-games/4150720"}, &profile, &reason));
      CHECK(profile.text.find("env = PW_MEDIA_NO_D3D11=1\n") != std::string::npos);
      // The player's own choice wins.
      CHECK(BuildEffectiveSettings(goddess, nullptr, {{"video_decoding", "kit"}}, vkd3d_kit, &settings, &error));
      CHECK(settings.vkd3d_proton);
      // Set up before, on either of the earlier defaults: it takes them once.
      auto second = recipe;
      second.app_id = 4150720;
      second.id = GeneratedRecipeId(4150720);
      auto first = second;
      first.arguments = "-dx11";
      first.detected = "unreal5,dx12 graphics=dxvk";
      first.defaults_revision = 1;
      CHECK(RefreshRecipeDefaults(root.string(), vkd3d_kit, &first));
      for (auto* earlier : {&first, &second}) {
        CHECK(ApplyGameDefaults(earlier) && earlier->defaults == goddess.defaults);
        CHECK(earlier->arguments.empty() && earlier->detected == goddess.detected);
        CHECK(!RefreshRecipeDefaults(root.string(), vkd3d_kit, earlier) && !ApplyGameDefaults(earlier));
      }
      // An update that moves it to Direct3D 12, whose player needs the decoder's textures, leaves it alone, and so
      // does a file that isn't Unreal 5's.
      auto twelve = second;
      twelve.defaults = {{"d3d12", "vkd3d-proton"}, {"steam_features", "emulate"}};
      twelve.detected = "unreal5,dx12 graphics=dxvk";
      CHECK(!ApplyGameDefaults(&twelve) && twelve.defaults.at("d3d12") == "vkd3d-proton");
      twelve.detected = "unknown graphics=dxvk";
      CHECK(!ApplyGameDefaults(&twelve) && !twelve.defaults.count("environment"));
    }

    // Set up before with -dx12: the next Play drops it, once.
    auto before = recipe;
    before.arguments = "-dx11";
    before.detected = "unreal5,dx12,steam-stub graphics=dxvk";
    before.defaults_revision = 1;
    CHECK(BuildEffectiveSettings(before, nullptr, {}, vkd3d_kit, &settings, &error));
    CHECK(settings.values.at("arguments").value == "-dx12");
    CHECK(RefreshRecipeDefaults(root.string(), vkd3d_kit, &before));
    CHECK(before.defaults.at("d3d12") == "vkd3d-proton" && before.arguments.empty() &&
          before.detected == "unreal5,dx11-12,steam-stub graphics=dxvk" && before.defaults_revision == 2);
    CHECK(!RefreshRecipeDefaults(root.string(), vkd3d_kit, &before));
    // One the player set to Direct3D 12 = Wine (DXVK, -dx11) keeps that: the player's value wins over defaults.
    CHECK(BuildEffectiveSettings(before, nullptr, {{"d3d12", "wine"}}, vkd3d_kit, &settings, &error));
    CHECK(!settings.vkd3d_proton);

    // Shader Model 6's shaders too: -dx12, as before. Set up before, it keeps -dx12 and takes the revision.
    Write(paks / "pakchunk1-Windows.utoc", IoStoreToc("ShaderArchive-Goddess_Chunk1-PCD3D_SM6-PCD3D_SM6.ushaderbytecode"));
    CHECK(UnrealShaderFormats(paks.string()) == (std::set<std::string>{"PCD3D_SM5", "PCD3D_SM6"}));
    CHECK(!ProbeGame(root.string(), program).unreal_sm5_only);
    CHECK(DefaultsFor(ProbeGame(root.string(), program), vkd3d).arguments == "-dx11");
    auto twelve = recipe;
    twelve.arguments = "-dx11";
    twelve.detected = "unreal5,dx12 graphics=dxvk";
    twelve.defaults_revision = 1;
    CHECK(RefreshRecipeDefaults(root.string(), vkd3d_kit, &twelve));
    CHECK(twelve.arguments == "-dx11" && twelve.detected == "unreal5,dx12 graphics=dxvk" && twelve.defaults_revision == 2);
    fs::remove(paks / "pakchunk1-Windows.utoc");
    // Named as UTF-16 (a project name outside ASCII), Shader Model 6 counts the same.
    Write(paks / "pakchunk1-Windows.pak", Pak("", std::string("P\0C\0D\0003\0D\0_\0S\0M\0006\0", 18)));
    CHECK(UnrealShaderFormats(paks.string()) == (std::set<std::string>{"PCD3D_SM5", "PCD3D_SM6"}));
    fs::remove(paks / "pakchunk1-Windows.pak");
    CHECK(ProbeGame(root.string(), program).unreal_sm5_only);
    // Packages that can't tell leave it on -dx12.
    const auto unknown = [&](const std::string& name, const std::string& bytes) {
      Write(paks / name, bytes);
      const bool out = UnrealShaderFormats(paks.string()).empty() && !ProbeGame(root.string(), program).unreal_sm5_only;
      fs::remove(paks / name);
      return out;
    };
    CHECK(unknown("pakchunk2-Windows.utoc", IoStoreToc("", 0x0b)));  // encrypted
    CHECK(unknown("pakchunk2-Windows.utoc", IoStoreToc("names", 0x01)));  // not indexed
    CHECK(unknown("pakchunk2-Windows.utoc", IoStoreToc("", 0x09)));  // indexed, with no names
    CHECK(unknown("pakchunk2-Windows.utoc", IoStoreToc("cut", 0x09, 4096)));  // cut short
    CHECK(unknown("pakchunk2-Windows.utoc", IoStoreToc("", 0x09).substr(0, 100)));
    CHECK(unknown("pakchunk2-Windows.pak", Pak("", "", true)));  // encrypted index
    CHECK(unknown("pakchunk2-Windows.pak", Pak("data", "")));  // no index
    CHECK(unknown("pakchunk2-Windows.pak", std::string(4096, 'x')));  // no footer
    CHECK(unknown("pakchunk2-Windows.pak", Pak("", "names").substr(0, 1 + 4 + 4 + 8 + 8 + 4)));  // footer cut short
    // A folder (optional or downloadable chunks, mods) may hold Shader Model 6's.
    fs::create_directories(paks / "Optional");
    CHECK(UnrealShaderFormats(paks.string()).empty() && !ProbeGame(root.string(), program).unreal_sm5_only);
    fs::remove_all(paks / "Optional");
    // More packages than are read.
    for (std::size_t i = 0; i + 3 < kUnrealScanPackages; ++i)  // with the 3 there
      Write(paks / ("pakchunk" + std::to_string(10 + i) + "-Windows.pak"), Pak("", "GlobalShaderCache-PCD3D_SM5.bin"));
    CHECK(UnrealShaderFormats(paks.string()) == std::set<std::string>{"PCD3D_SM5"});  // 64
    Write(paks / "pakchunk9-Windows.pak", Pak("", "GlobalShaderCache-PCD3D_SM5.bin"));
    CHECK(UnrealShaderFormats(paks.string()).empty());  // 65
    // A name across the 1 MiB read boundary is found.
    fs::remove_all(paks);
    Write(paks / "Goddess-Windows.utoc", IoStoreToc(std::string(1024 * 1024 - 144 - 4, 'n') + "PCD3D_SM6"));
    CHECK(UnrealShaderFormats(paks.string()) == std::set<std::string>{"PCD3D_SM6"});
    // No packages, or none named: -dx12.
    CHECK(UnrealShaderFormats((root / "Goddess/Content").string()).empty());
    fs::remove_all(paks);
    fs::create_directories(paks);
    Write(paks / "global.utoc", IoStoreToc("", 0));
    CHECK(UnrealShaderFormats(paks.string()).empty() && !ProbeGame(root.string(), program).unreal_sm5_only);
  }
  {  // Nanite's name in a game that isn't Unreal, or no Shipping program behind the launcher: no Unreal 5.
    const auto root = fresh();
    PeSpec named{true, {"d3d11.dll"}};
    named.text = std::string("r\0.\0N\0a\0n\0i\0t\0e\0", 16);
    WritePe(root / "Other.exe", named);
    const auto other = ProbeGame(root.string(), "Other.exe");
    CHECK(other.engine.empty() && !other.unreal5 && DefaultsFor(other).summary == "d3d11 graphics=dxvk");
    const auto bare = fresh();
    WritePe(bare / "Game.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(bare / "Engine/Binaries/Win64");
    const auto launcher = ProbeGame(bare.string(), "Game.exe");
    CHECK(launcher.engine == "unreal" && launcher.unreal_program.empty() && !launcher.unreal5);
  }
  {  // An Unreal program not named *-Shipping.exe (Thomas & Friends: Wonders of Sodor): the only program in
     // <Project>/Binaries/Win64 replaces the root launcher, past Unreal's own tools there.
    const auto root = fresh();
    WritePe(root / "WindowsNoEditor/WondersOfSodor.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "WindowsNoEditor/Engine/Binaries/Win64");
    WritePe(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/WondersOfSodor.exe", {true, {"d3d11.dll"}});
    WritePe(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/CrashReportClient.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/TS2Prototype-Cmd.exe", {true, {"KERNEL32.dll"}});
    const auto probe = ProbeGame(root.string(), "WindowsNoEditor/WondersOfSodor.exe");
    CHECK(probe.engine == "unreal" &&
          probe.unreal_program == "WindowsNoEditor/TS2Prototype/Binaries/Win64/WondersOfSodor.exe");
    CHECK(UnrealGameProgram(root.string(), "WindowsNoEditor/WondersOfSodor.exe") == probe.unreal_program);
    {  // ...and past Unreal's build tools (Lightmass, #934), with a root program named like neither.
      const auto tools = fresh();
      WritePe(tools / "Play.exe", {true, {"KERNEL32.dll"}});
      fs::create_directories(tools / "Engine/Binaries/Win64");
      WritePe(tools / "TS2Prototype/Binaries/Win64/Sodor.exe", {true, {"d3d11.dll"}});
      WritePe(tools / "TS2Prototype/Binaries/Win64/UnrealLightmass.exe", {true, {"KERNEL32.dll", "d3d11.dll"}});
      CHECK(ProbeGame(tools.string(), "Play.exe").unreal_program == "TS2Prototype/Binaries/Win64/Sodor.exe");
    }
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(9002, "Sodor", {{"", "", "WindowsNoEditor/WondersOfSodor.exe", "", ""}}, root.string(),
                             &recipe, &reason));
    CHECK(recipe.launch_entries[0].executable == "WindowsNoEditor/TS2Prototype/Binaries/Win64/WondersOfSodor.exe");
    CHECK(recipe.launch_entries[0].working_directory == "WindowsNoEditor/TS2Prototype/Binaries/Win64");
    // Two programs: the one named like the project.
    WritePe(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/Editor.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/TS2Prototype.exe", {true, {"KERNEL32.dll"}});
    fs::remove(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/WondersOfSodor.exe");
    CHECK(UnrealGameProgram(root.string(), "WindowsNoEditor/WondersOfSodor.exe") ==
          "WindowsNoEditor/TS2Prototype/Binaries/Win64/TS2Prototype.exe");
    // Two programs named like neither: none is guessed, the launcher stays.
    fs::remove(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/TS2Prototype.exe");
    WritePe(root / "WindowsNoEditor/TS2Prototype/Binaries/Win64/Other.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnrealGameProgram(root.string(), "WindowsNoEditor/WondersOfSodor.exe").empty());
    // A Shipping program anywhere wins over a program named otherwise.
    WritePe(root / "WindowsNoEditor/Other/Binaries/Win64/Other-Win64-Shipping.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnrealGameProgram(root.string(), "WindowsNoEditor/WondersOfSodor.exe") ==
          "WindowsNoEditor/Other/Binaries/Win64/Other-Win64-Shipping.exe");
    // The Shipping program itself and an installer beside Engine are not launchers.
    CHECK(UnrealGameProgram(root.string(), "WindowsNoEditor/Other/Binaries/Win64/Other-Win64-Shipping.exe").empty());
    WritePe(root / "WindowsNoEditor/UE4PrereqSetup_x64.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnrealGameProgram(root.string(), "WindowsNoEditor/UE4PrereqSetup_x64.exe").empty());
  }
  {  // SUPERHOT (#755): Steam starts SUPERHOT.exe, a bootstrap beside UnityPlayer.dll that starts the launcher as a child
     // process; the console refuses that and the bootstrap stops. The player is SH.exe, the one with a <stem>_Data folder.
    const auto root = fresh();
    // A 32-bit .NET bootstrap with SteamStub (both refused when it is the program) in front of a 64-bit native player:
    // the player's own files decide.
    WritePe(root / "SUPERHOT.exe", {false, {"mscoree.dll"}, true, true});
    WritePe(root / "SH.exe", {true, {"UnityPlayer.dll", "KERNEL32.dll"}});
    WritePe(root / "UnityPlayer.dll", {true, {"KERNEL32.dll"}, false, false, Wide("d3d11.dll")});
    WritePe(root / "UnityCrashHandler64.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "SH_Data");
    const auto probe = ProbeGame(root.string(), "SUPERHOT.exe");
    CHECK(probe.engine == "unity" && probe.unity_program == "SH.exe" && probe.unreal_program.empty());
    CHECK(UnityGameProgram(root.string(), "SUPERHOT.exe") == "SH.exe");
    CHECK(GameProgramInstead(root.string(), "SUPERHOT.exe") == "SH.exe");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(322500, "SUPERHOT", {{"", "", "SUPERHOT.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries[0].executable == "SH.exe" && recipe.graphics == "dxvk" && recipe.architecture == "pe64");
    CHECK(recipe.arguments.find("-force-d3d11") != std::string::npos);
    // The player itself, and a program with no UnityPlayer.dll beside it, are started as they are.
    CHECK(ProbeGame(root.string(), "SH.exe").unity_program.empty());
    CHECK(UnityGameProgram(root.string(), "SH.exe").empty());
    // A recipe generated before this (SUPERHOT.exe, current defaults) starts the player from the next Play on.
    GameRecipe old = recipe;
    old.launch_entries[0].executable = "SUPERHOT.exe";
    old.architecture = "pe32";
    KitCapabilities kit;
    CHECK(RefreshRecipeDefaults(root.string(), kit, &old));
    CHECK(old.launch_entries[0].executable == "SH.exe" && old.launch_entries[0].working_directory.empty() &&
          old.arguments == recipe.arguments && old.architecture == "pe64");
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &old));  // nothing more to do
    // A program the player chose is kept as chosen.
    GameRecipe picked = recipe;
    picked.launch_entries[0].id = kProgramEntryId;
    picked.launch_entries[0].executable = "SUPERHOT.exe";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &picked) && picked.launch_entries[0].executable == "SUPERHOT.exe");
    // A program with a <name>_Data folder that doesn't load UnityPlayer.dll is not a player.
    WritePe(root / "Editor.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(root / "Editor_Data");
    CHECK(UnityGameProgram(root.string(), "SUPERHOT.exe") == "SH.exe");
    // Two players: none is guessed.
    WritePe(root / "Other.exe", {true, {"UnityPlayer.dll"}});
    fs::create_directories(root / "Other_Data");
    CHECK(UnityGameProgram(root.string(), "SUPERHOT.exe").empty());
    // In a subfolder, the path keeps it.
    const auto nested = fresh();
    WritePe(nested / "Game/Start.exe", {true, {"KERNEL32.dll"}});
    WritePe(nested / "Game/Player.exe", {true, {"UnityPlayer.dll"}});
    WritePe(nested / "Game/UnityPlayer.dll", {true, {"KERNEL32.dll"}});
    fs::create_directories(nested / "Game/Player_Data");
    CHECK(UnityGameProgram(nested.string(), "Game/Start.exe") == "Game/Player.exe");
    WritePe(nested / "Lonely.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnityGameProgram(nested.string(), "Lonely.exe").empty());
  }
  {  // Counter-Strike: Source (#791): since the Source SDK 2013 64-bit update Steam starts cstrike.exe, which only starts
     // cstrike_win64.exe as a child process; the console refuses that and the game never draws. The 64-bit program
     // beside it, with its engine in bin/x64, starts instead, with Steam's arguments.
    const auto root = fresh();
    WritePe(root / "cstrike.exe", {false, {"KERNEL32.dll"}});
    WritePe(root / "cstrike_win64.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "bin/engine.dll", {false, {"d3d9.dll"}});
    WritePe(root / "bin/x64/engine.dll", {true, {"d3d9.dll"}});
    const auto probe = ProbeGame(root.string(), "cstrike.exe");
    CHECK(probe.engine == "source" && probe.source_program == "cstrike_win64.exe");
    CHECK(SourceGameProgram(root.string(), "cstrike.exe") == "cstrike_win64.exe");
    CHECK(GameProgramInstead(root.string(), "cstrike.exe") == "cstrike_win64.exe");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(240, "Counter-Strike: Source", {{"", "", "cstrike.exe", "", "-game cstrike"}},
                             root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "cstrike_win64.exe" &&
          recipe.launch_entries[0].arguments == "-game cstrike" && recipe.launch_entries[0].working_directory.empty());
    CHECK(recipe.architecture == "pe64" && recipe.graphics == "dxvk" && recipe.resolution_arguments == "-w {w} -h {h}");
    // Steam listing both programs (Team Fortress 2's tf_win64.exe and tf.exe), in either order, gets one entry.
    for (const auto& launches : std::vector<std::vector<LaunchEntry>>{
             {{"", "", "cstrike_win64.exe", "", "-game cstrike"}, {"", "", "cstrike.exe", "", "-game cstrike"}},
             {{"", "", "cstrike.exe", "", "-game cstrike"}, {"", "", "cstrike_win64.exe", "", "-game cstrike"}}}) {
      GameRecipe both;
      CHECK(GenerateGameRecipe(240, "Counter-Strike: Source", launches, root.string(), &both, &reason));
      CHECK(both.launch_entries.size() == 1 && both.launch_entries[0].executable == "cstrike_win64.exe");
    }
    // With other arguments, both stay.
    GameRecipe options;
    CHECK(GenerateGameRecipe(240, "Counter-Strike: Source",
                             {{"", "", "cstrike.exe", "", "-game cstrike"}, {"", "", "cstrike.exe", "", "-dxlevel 90"}},
                             root.string(), &options, &reason));
    CHECK(options.launch_entries.size() == 2 && options.launch_entries[1].executable == "cstrike_win64.exe" &&
          options.launch_entries[1].arguments == "-dxlevel 90");
    // The 64-bit program itself starts as it is.
    CHECK(ProbeGame(root.string(), "cstrike_win64.exe").source_program.empty());
    CHECK(SourceGameProgram(root.string(), "cstrike_win64.exe").empty());
    // A recipe generated before this (cstrike.exe) starts the 64-bit program from the next Play on, in the same folder.
    GameRecipe old = recipe;
    old.launch_entries[0].executable = "cstrike.exe";
    old.launch_entries[0].in_install_root = true;
    old.architecture = "pe32";
    KitCapabilities kit;
    CHECK(RefreshRecipeDefaults(root.string(), kit, &old));
    CHECK(old.launch_entries[0].executable == "cstrike_win64.exe" && old.launch_entries[0].in_install_root &&
          old.launch_entries[0].arguments == "-game cstrike" && old.architecture == "pe64");
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &old));  // nothing more to do
    // A program the player chose is kept as chosen, at setup and later.
    CHECK(GenerateGameRecipe(240, "Counter-Strike: Source", {{"", "", "cstrike.exe", "", "-game cstrike"}},
                             root.string(), &recipe, &reason, {}, RecipeChoices{"cstrike.exe"}));
    CHECK(recipe.launch_entries[0].executable == "cstrike.exe");
    GameRecipe picked = recipe;
    picked.launch_entries[0].id = kProgramEntryId;
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &picked) && picked.launch_entries[0].executable == "cstrike.exe");
    // So is a publisher's program.
    GameRecipe published = old;
    published.launch_entries[0].id = kPublisherEntryId;
    published.launch_entries[0].executable = "cstrike.exe";
    published.architecture = "pe32";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &published) &&
          published.launch_entries[0].executable == "cstrike.exe");
    // Every Steam entry with a 64-bit program beside it moves, so the recipe stays one architecture.
    GameRecipe two = old;
    two.launch_entries[0].executable = "cstrike.exe";
    two.architecture = "pe32";
    auto second = two.launch_entries[0];
    second.id = "launch-2";
    second.arguments = "-game cstrike -dxlevel 90";
    two.launch_entries.push_back(second);
    CHECK(RefreshRecipeDefaults(root.string(), kit, &two));
    CHECK(two.launch_entries[0].executable == "cstrike_win64.exe" &&
          two.launch_entries[1].executable == "cstrike_win64.exe" && two.launch_entries[1].id == "launch-2" &&
          two.launch_entries[1].arguments == "-game cstrike -dxlevel 90" && two.architecture == "pe64");
    // One whose other entry is a 32-bit program with no 64-bit one beside it stays as it is.
    WritePe(root / "bin/hammer.exe", {false, {"KERNEL32.dll"}});
    GameRecipe mixed = two;
    mixed.launch_entries[0].executable = "cstrike.exe";
    mixed.launch_entries[1].executable = "bin/hammer.exe";
    mixed.architecture = "pe32";
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &mixed) && mixed.launch_entries[0].executable == "cstrike.exe" &&
          mixed.architecture == "pe32");
    // A 64-bit program that would be refused (a SteamStub it can't start) isn't moved to.
    const auto refused = fresh();
    WritePe(refused / "cstrike.exe", {false, {"KERNEL32.dll"}});
    WritePe(refused / "bin/engine.dll", {false, {"d3d9.dll"}});
    WritePe(refused / "bin/x64/engine.dll", {true, {"d3d9.dll"}});
    WritePe(refused / "cstrike_win64.exe", {true, {"KERNEL32.dll"}, false, true});
    GameRecipe stub = old;
    stub.launch_entries.resize(1);
    stub.launch_entries[0].executable = "cstrike.exe";
    stub.architecture = "pe32";
    CHECK(SourceGameProgram(refused.string(), "cstrike.exe") == "cstrike_win64.exe");
    CHECK(!RefreshRecipeDefaults(refused.string(), kit, &stub) && stub.launch_entries[0].executable == "cstrike.exe");
    // A <stem>_win64.exe that is no 64-bit program, or no 64-bit engine in bin/x64: the program starts as it is.
    const auto partial = fresh();
    WritePe(partial / "cstrike.exe", {false, {"KERNEL32.dll"}});
    WritePe(partial / "cstrike_win64.exe", {false, {"KERNEL32.dll"}});
    WritePe(partial / "bin/engine.dll", {false, {"d3d9.dll"}});
    WritePe(partial / "bin/x64/engine.dll", {true, {"d3d9.dll"}});
    CHECK(SourceGameProgram(partial.string(), "cstrike.exe").empty());
    WritePe(partial / "cstrike_win64.exe", {true, {"KERNEL32.dll"}});
    fs::remove(partial / "bin/x64/engine.dll");
    CHECK(SourceGameProgram(partial.string(), "cstrike.exe").empty());
    CHECK(ProbeGame(partial.string(), "cstrike.exe").source_program.empty());
    // A program that is 64-bit already starts as it is.
    WritePe(partial / "bin/x64/engine.dll", {true, {"d3d9.dll"}});
    CHECK(SourceGameProgram(partial.string(), "cstrike.exe") == "cstrike_win64.exe");
    WritePe(partial / "cstrike.exe", {true, {"KERNEL32.dll"}});
    CHECK(SourceGameProgram(partial.string(), "cstrike.exe").empty());
    // Spelled in another case on disk: found, and named as spelled.
    const auto spelled = fresh();
    WritePe(spelled / "NMRiH.exe", {false, {"KERNEL32.dll"}});
    WritePe(spelled / "nmrih_win64.exe", {true, {"KERNEL32.dll"}});
    WritePe(spelled / "Bin/engine.dll", {false, {"d3d9.dll"}});
    WritePe(spelled / "Bin/X64/engine.dll", {true, {"d3d9.dll"}});
    CHECK(SourceGameProgram(spelled.string(), "NMRiH.exe") == "nmrih_win64.exe");
    CHECK(ProbeGame(spelled.string(), "NMRiH.exe").source_program == "nmrih_win64.exe");
  }
  {  // Half-Life 2 has no hl2_win64.exe (its 64-bit engine is in bin/x64 all the same): hl2.exe starts as it is.
    const auto root = fresh();
    WritePe(root / "hl2.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "bin/engine.dll", {false, {"d3d9.dll"}});
    WritePe(root / "bin/x64/engine.dll", {true, {"d3d9.dll"}});
    CHECK(ProbeGame(root.string(), "hl2.exe").source_program.empty());
    CHECK(GameProgramInstead(root.string(), "hl2.exe").empty());
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(220, "Half-Life 2", {{"", "", "hl2.exe", "", "-game hl2"}}, root.string(), &recipe,
                             &reason));
    CHECK(recipe.launch_entries[0].executable == "hl2.exe" && recipe.architecture == "pe64");
    KitCapabilities kit;
    CHECK(!RefreshRecipeDefaults(root.string(), kit, &recipe));
  }
  {  // Satisfactory (Epic): the root FactoryGameEGS.exe starts FactoryGame/Binaries/Win64/*-Shipping.exe.
    const auto root = fresh();
    WritePe(root / "FactoryGameEGS.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "Engine/Binaries/Win64/CrashReportClient.exe", {true, {"KERNEL32.dll"}});
    WritePe(root / "FactoryGame/Binaries/Win64/FactoryGameEGS-Win64-Shipping.exe", {true, {"d3d11.dll", "d3d12.dll"}});
    CHECK(UnrealGameProgram(root.string(), "FactoryGameEGS.exe") ==
          "FactoryGame/Binaries/Win64/FactoryGameEGS-Win64-Shipping.exe");
    // Unreal 3 keeps its own program in Binaries/Win64 at the root: it is not a project folder.
    const auto udk = fresh();
    WritePe(udk / "Launcher.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(udk / "Engine");
    WritePe(udk / "Binaries/Win64/UDK.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnrealGameProgram(udk.string(), "Launcher.exe").empty());
    // The same under a folder of its own: that folder is not a project either.
    const auto wrapped = fresh();
    WritePe(wrapped / "Package/Launcher.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(wrapped / "Package/Engine");
    WritePe(wrapped / "Package/Binaries/Win64/UDK.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnrealGameProgram(wrapped.string(), "Package/Launcher.exe").empty());
    // A Unity game beside an Engine folder is Unity's, as ProbeGame decides.
    const auto unity = fresh();
    WritePe(unity / "Game.exe", {true, {"KERNEL32.dll"}});
    fs::create_directories(unity / "Game_Data");
    fs::create_directories(unity / "Engine");
    WritePe(unity / "Bonus/Binaries/Win64/Bonus-Win64-Shipping.exe", {true, {"KERNEL32.dll"}});
    CHECK(UnrealGameProgram(unity.string(), "Game.exe").empty() && ProbeGame(unity.string(), "Game.exe").engine == "unity");
  }
  {  // Cyberpunk 2077 (REDengine 4, #1163): Steam starts REDprelauncher.exe, beside an "engine" folder with only the
     // engine's config and tools. It is not Unreal's: the game's own bin/x64/Cyberpunk2077.exe starts on vkd3d-proton,
     // without -dx11.
    const auto root = fresh();
    WritePe(root / "REDprelauncher.exe", {true, {"KERNEL32.dll", "USER32.dll", "SHELL32.dll"}});
    fs::create_directories(root / "engine/config/base");
    fs::create_directories(root / "engine/tools");
    fs::create_directories(root / "archive/pc/content");
    fs::create_directories(root / "r6/config");
    WritePe(root / "bin/x64/Cyberpunk2077.exe", {true, {"KERNEL32.dll", "d3d12.dll", "dxgi.dll"}, false, false, "", 0x40000});
    WritePe(root / "bin/x64/steam_api64.dll", {true, {"KERNEL32.dll"}});
    // REDmod's command-line tools: the shader compiler names Direct3D 12 and is larger than the game.
    PeSpec scc{true, {"KERNEL32.dll", "d3d12.dll", "dxgi.dll"}, false, false, "", 0x80000};
    scc.subsystem = 3;
    WritePe(root / "tools/redmod/bin/scc.exe", scc);
    PeSpec redmod{true, {"KERNEL32.dll"}};
    redmod.subsystem = 3;
    WritePe(root / "tools/redmod/bin/redMod.exe", redmod);
    const auto launcher = ProbeGame(root.string(), "REDprelauncher.exe");
    CHECK(launcher.engine.empty() && launcher.unreal_program.empty() && !launcher.unreal5);
    CHECK(UnrealGameProgram(root.string(), "REDprelauncher.exe").empty());
    KitCapabilities vkd3d_kit;
    vkd3d_kit.vkd3d_proton = true;
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(1091500, "Cyberpunk 2077", {{"", "", "REDprelauncher.exe", "", ""}}, root.string(), &recipe,
                             &reason, vkd3d_kit));
    CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].id == "game" &&
          recipe.launch_entries[0].executable == "bin/x64/Cyberpunk2077.exe" &&
          recipe.launch_entries[1].executable == "REDprelauncher.exe");
    CHECK(recipe.arguments.empty() && recipe.graphics == "dxvk" && recipe.defaults.at("d3d12") == "vkd3d-proton");
    CHECK(recipe.detected.rfind("unreal", 0) != 0 && recipe.defaults_revision == 0);
    // Nearness to the launcher still comes first: a command-line game beside a launcher in bin/ beats a program with a
    // window elsewhere.
    {
      const auto near = fresh();
      WritePe(near / "bin/Updater.exe", {true, {"KERNEL32.dll"}});
      PeSpec cli{true, {"KERNEL32.dll", "d3d11.dll"}};
      cli.subsystem = 3;
      WritePe(near / "bin/Game.exe", cli);
      WritePe(near / "Tools/Viewer.exe", {true, {"KERNEL32.dll", "d3d11.dll"}, false, false, "", 0x40000});
      GameRecipe picked;
      CHECK(GenerateGameRecipe(9004, "Near", {{"", "", "bin/Updater.exe", "", ""}}, near.string(), &picked, &reason));
      CHECK(picked.launch_entries[0].executable == "bin/Game.exe");
    }
    // Started as the player's Program, the game itself is not Unreal's either.
    const auto game = ProbeGame(root.string(), "bin/x64/Cyberpunk2077.exe");
    CHECK(game.engine.empty() && DefaultsFor(game, RuntimeAbilities{false, false, true}).d3d12 == "vkd3d-proton");

    // A copy set up while it counted as Unreal starts REDprelauncher.exe with -dx11 and Wine's Direct3D 12. Its recipe
    // is made again at the next Play, as this setup made it.
    CHECK(DefaultsRevision("unreal") == 1 && DefaultsRevision("unreal5") == 2);
    auto old = recipe;
    old.launch_entries = {recipe.launch_entries[1]};
    old.launch_entries[0].id = "launch-1";
    old.arguments = "-dx11";
    old.defaults.erase("d3d12");
    old.detected = "unreal graphics=dxvk";
    old.defaults_revision = 0;
    CHECK(RefreshRecipeDefaults(root.string(), vkd3d_kit, &old));
    CHECK(old.id == recipe.id && old.launch_entries.size() == 2 && old.launch_entries[0].id == "game" &&
          old.launch_entries[0].executable == "bin/x64/Cyberpunk2077.exe" && old.launch_entries[1].id == "launch-1" &&
          old.arguments.empty() && old.defaults.at("d3d12") == "vkd3d-proton" && old.detected == recipe.detected);
    CHECK(!RefreshRecipeDefaults(root.string(), vkd3d_kit, &old));
    // A launcher the player chose keeps its place, and loses -dx11.
    auto chosen = recipe;
    chosen.launch_entries = {recipe.launch_entries[1]};
    chosen.launch_entries[0].id = kProgramEntryId;
    chosen.arguments = "-dx11";
    chosen.detected = "unreal graphics=dxvk";
    chosen.defaults_revision = 0;
    CHECK(RefreshRecipeDefaults(root.string(), vkd3d_kit, &chosen));
    CHECK(chosen.launch_entries.size() == 1 && chosen.launch_entries[0].executable == "REDprelauncher.exe" &&
          chosen.arguments.empty() && chosen.detected.rfind("unreal", 0) != 0);
    CHECK(!RefreshRecipeDefaults(root.string(), vkd3d_kit, &chosen));
  }
  {  // Real Unreal games are still Unreal's, by any of Unreal's folders beside Engine.
    KitCapabilities kit;
    {  // Unreal 4 and 5 packages: Engine/Binaries/ThirdParty (PhysX, Ogg) beside the root program.
      const auto root = fresh();
      WritePe(root / "Game.exe", {true, {"KERNEL32.dll"}});
      fs::create_directories(root / "Engine/Binaries/ThirdParty/PhysX3/Win64");
      fs::create_directories(root / "Engine/Content");
      WritePe(root / "Game/Binaries/Win64/Game-Win64-Shipping.exe", {true, {"d3d11.dll"}});
      const auto probe = ProbeGame(root.string(), "Game.exe");
      CHECK(probe.engine == "unreal" && probe.unreal_program == "Game/Binaries/Win64/Game-Win64-Shipping.exe");
    }
    {  // Engine without Binaries, the project's Binaries or its Content/Paks beside it.
      const auto root = fresh();
      WritePe(root / "Game.exe", {true, {"KERNEL32.dll"}});
      fs::create_directories(root / "Engine/Content");
      fs::create_directories(root / "Game/Content/Paks");
      CHECK(ProbeGame(root.string(), "Game.exe").engine == "unreal");
      fs::remove_all(root / "Game/Content");
      WritePe(root / "Game/Binaries/Win64/Game-Win64-Shipping.exe", {true, {"d3d11.dll"}});
      CHECK(ProbeGame(root.string(), "Game.exe").engine == "unreal");
      // A Shipping program further down (<Bundle>/<Project>/Binaries/Win64) with only Engine/Config beside the program.
      fs::remove_all(root / "Game");
      fs::create_directories(root / "Engine/Config");
      WritePe(root / "Bundle/Game/Binaries/Win64/Game-Win64-Shipping.exe", {true, {"d3d11.dll"}});
      const auto nested = ProbeGame(root.string(), "Game.exe");
      CHECK(nested.engine == "unreal" && nested.unreal_program == "Bundle/Game/Binaries/Win64/Game-Win64-Shipping.exe");
      fs::remove_all(root / "Bundle");
      // Engine alone, or beside folders of another engine's, is not Unreal's.
      fs::remove_all(root / "Game");
      fs::create_directories(root / "Game/Content");
      CHECK(ProbeGame(root.string(), "Game.exe").engine.empty());
    }
    {  // An Unreal game set up before keeps what it was set up with and takes the new revision once: started as its
       // Shipping program, as a program named otherwise (Wonders of Sodor), or as Unreal 5 on Direct3D 11.
      const auto root = fresh();
      WritePe(root / "Game.exe", {true, {"KERNEL32.dll"}});
      fs::create_directories(root / "Engine/Binaries/Win64");
      PeSpec shipping{true, {"d3d11.dll", "d3d12.dll"}};
      shipping.text = std::string("r\0.\0N\0a\0n\0i\0t\0e\0", 16);
      WritePe(root / "Game/Binaries/Win64/Game-Win64-Shipping.exe", shipping);
      WritePe(root / "Sodor/Binaries/Win64/WondersOfSodor.exe", {true, {"d3d11.dll", "d3d12.dll"}});
      KitCapabilities vkd3d_kit;
      vkd3d_kit.vkd3d_proton = true;
      GameRecipe recipe;
      std::string reason;
      CHECK(GenerateGameRecipe(9003, "Unreal", {{"", "", "Game.exe", "", ""}}, root.string(), &recipe, &reason, kit));
      CHECK(recipe.detected == "unreal5,dx11 graphics=dxvk" && recipe.defaults_revision == 2 &&
            recipe.arguments == "-dx11" && !recipe.defaults.count("d3d12"));
      for (const char* program : {"Game/Binaries/Win64/Game-Win64-Shipping.exe", "Sodor/Binaries/Win64/WondersOfSodor.exe"}) {
        auto expected = recipe;
        expected.launch_entries[0].executable = program;
        auto before = expected;
        before.defaults_revision = 0;
        // On a kit with vkd3d-proton now, the Unreal 5 game set up without it stays on Direct3D 11.
        CHECK(RefreshRecipeDefaults(root.string(), vkd3d_kit, &before));
        CHECK(SerializeGameRecipe(before) == SerializeGameRecipe(expected));
        CHECK(!RefreshRecipeDefaults(root.string(), vkd3d_kit, &before));
      }
      // Its root launcher, beside Unreal's Engine folder, also stays.
      auto launcher = recipe;
      launcher.launch_entries[0].executable = "Game.exe";
      launcher.defaults_revision = 0;
      CHECK(RefreshRecipeDefaults(root.string(), kit, &launcher) && launcher.arguments == "-dx11" &&
            launcher.defaults_revision == 2 && launcher.launch_entries[0].executable == "Game.exe");
    }
  }
  {  // Generated recipes: DXVK through overrides that follow the graphics value; graphics is open.
    const auto root = fresh();
    WritePe(root / "Balls.exe", {true, {"UnityPlayer.dll"}});
    WritePe(root / "UnityPlayer.dll", {true, {}, false, false, "d3d11.dll"});
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(2062430, "BALL x PIT", {{"", "", "Balls.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.graphics == "dxvk" && recipe.dll_overrides.empty() && recipe.locked.empty());
    GameRecipe reread;
    CHECK(ParseGameRecipe(SerializeGameRecipe(recipe), &reread, &reason) && reread.detected == recipe.detected);
    EffectiveSettings settings;
    SettingsError error;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"library_overrides", "winmm=n"}}, KitCapabilities{}, &settings, &error));
    CHECK(!settings.values.at("graphics").locked && settings.graphics == "dxvk");
    CHECK(settings.dll_overrides == std::string(kDxvkOverrides) + ";winmm=n");
    CHECK(settings.arguments == "-force-d3d11 -screen-width 1920 -screen-height 1080");
    // Graphics = Automatic is the game's DXVK, with its overrides (#1525); another graphics drops them.
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"graphics", "auto"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.graphics == "dxvk" && settings.dll_overrides == kDxvkOverrides);
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"graphics", "gdi"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.graphics == "gdi" && settings.dll_overrides.empty());
    // Steam features: emulation by default here, and the player may choose the game's own files.
    CHECK(settings.values.at("steam_features").value == "emulate" && !settings.values.at("steam_features").locked);
    CHECK(settings.values.at("steam_input").value == "auto" && settings.values.at("steam_input").available);
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"steam_input", "off"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.values.at("steam_input").value == "off");
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"steam_features", "game"}, {"steam_input", "on"}}, KitCapabilities{},
                                 &settings, &error));
    CHECK(settings.values.at("steam_features").value == "game");
    // Steam Input comes from the emulator: with the game's own files the row is off and back to Automatic.
    CHECK(!settings.values.at("steam_input").available && settings.values.at("steam_input").value == "auto");
    // A shipped recipe that says nothing about Steam features keeps the game's own library, whatever the player asks.
    auto shipped = recipe;
    shipped.id = "steam-2062430-shipped-v1";
    shipped.defaults.erase("steam_features");
    CHECK(BuildEffectiveSettings(shipped, nullptr, {{"steam_features", "emulate"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.values.at("steam_features").value == "game" && settings.values.at("steam_features").locked);
    // A shipped recipe that names its Steam features (Final Fantasy XIII: emulation) is followed, and
    // the player may still choose the game's own files unless the recipe locks the row.
    auto emulated = shipped;
    emulated.defaults["steam_features"] = "emulate";
    CHECK(BuildEffectiveSettings(emulated, nullptr, {}, KitCapabilities{}, &settings, &error));
    CHECK(settings.values.at("steam_features").value == "emulate" && !settings.values.at("steam_features").locked);
    CHECK(BuildEffectiveSettings(emulated, nullptr, {{"steam_features", "game"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.values.at("steam_features").value == "game");
    emulated.locked.insert("steam_features");
    CHECK(BuildEffectiveSettings(emulated, nullptr, {{"steam_features", "game"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.values.at("steam_features").value == "emulate" && settings.values.at("steam_features").locked);
    // Every program refused: the first reason is the player's.
    WritePe(root / "Stub.exe", {false, {"d3d9.dll"}, false, true});
    GameRecipeDiagnostics diagnostics;
    CHECK(!GenerateGameRecipe(1, "Stub", {{"", "", "Stub.exe", "", ""}}, root.string(), &recipe, &reason, {}, {}, nullptr, &diagnostics));
    CHECK(diagnostics.steam_stub_program == "Stub.exe" && !diagnostics.steam_stub_detail.empty());
    CHECK(reason.find("Steam DRM") != std::string::npos);
    // The Program list keeps the SteamStub form of every program and names it in the refusal (#320).
    bool listed = false;
    for (const auto& program : ListGamePrograms(root.string())) {
      if (program.path != "Stub.exe") {
        CHECK(!program.steam_stub && program.steam_stub_detail.empty());
        continue;
      }
      listed = true;
      CHECK(program.steam_stub && !program.steam_stub_supported &&
            program.steam_stub_detail == diagnostics.steam_stub_detail);
      CHECK(program.refusal == "This game's program has Steam DRM in a form Playden can't unpack yet (SteamStub " +
                                   diagnostics.steam_stub_detail + ").");
    }
    CHECK(listed);
    // The recipe comes from Steam's other program, and the skipped one is still named (The Saboteur).
    WritePe(root / "VideoSetup.exe", {false, {"KERNEL32.dll", "d3d9.dll"}});
    GameRecipeDiagnostics skipped;
    CHECK(GenerateGameRecipe(24880, "The Saboteur", {{"", "", "Stub.exe", "", ""}, {"", "Video Setup", "VideoSetup.exe", "", ""}},
                             root.string(), &recipe, &reason, {}, {}, nullptr, &skipped));
    CHECK(recipe.launch_entries[0].executable == "VideoSetup.exe");
    CHECK(skipped.steam_stub_program == "Stub.exe" && skipped.steam_stub_detail == diagnostics.steam_stub_detail);
  }

  {  // Final Fantasy XIII keeps its program four folders deep; the picker reaches it, but not
     // a tree that is deeper than any game ships.
    const auto root = fresh();
    Touch(root / "FFXiiiLauncher.exe");
    Touch(root / "white_data/prog/win/bin/ffxiiiimg.exe");
    Touch(root / "a/b/c/d/e/f/g/too-deep.exe");
    const auto programs = ListGamePrograms(root.string());
    CHECK(programs.size() == 2 && programs[0].path == "FFXiiiLauncher.exe" &&
          programs[1].path == "white_data/prog/win/bin/ffxiiiimg.exe");
  }

  {  // Selaco: Steam lists only .bat files around a .NET helper; the game's own program starts (#1442).
    const auto root = fresh();
    Touch(root / "Launch.bat");
    Touch(root / "LaunchEditor.bat");
    WritePe(root / "SELACO.exe", {true, {"KERNEL32.dll", "OPENGL32.dll"}});
    WritePe(root / "Tools/Editor.exe", {true, {"KERNEL32.dll"}, true});
    WritePe(root / "_CommonRedist/vcredist/vc_redist.x64.exe", {true, {"KERNEL32.dll"}});
    const std::vector<LaunchEntry> steam = {{"", "Play", "Launch.bat", "", ""}, {"", "Editor", "LaunchEditor.bat", "", ""}};
    GameRecipe recipe;
    std::string reason;
    bool soft = false;
    CHECK(GenerateGameRecipe(1592280, "Selaco", steam, root.string(), &recipe, &reason, {}, {}, &soft));
    CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "SELACO.exe" &&
          recipe.launch_entries[0].id == "game" && recipe.graphics == "opengl");
    // Without it, nothing Steam lists can start: choosing a program gets past that.
    fs::rename(root / "SELACO.exe", root / "SELACO.bak");
    CHECK(!GenerateGameRecipe(1592280, "Selaco", steam, root.string(), &recipe, &reason, {}, {}, &soft));
    CHECK(reason.find("no Windows program") != std::string::npos && soft);
    fs::rename(root / "SELACO.bak", root / "SELACO.exe");
    // The Program picker lists the folder's programs, not the redistributables.
    const auto programs = ListGamePrograms(root.string());
    CHECK(programs.size() == 2 && programs[0].path == "SELACO.exe" && programs[1].path == "Tools/Editor.exe");
    CHECK(programs[0].architecture == "pe64" && programs[0].refusal.empty() && programs[0].detected == "opengl graphics=opengl");
    CHECK(programs[1].refusal.find(".NET") != std::string::npos && programs[1].refusal_soft);
    CHECK(GameProgramArchitecture(root.string(), "selaco.EXE") == "pe64" && GameProgramArchitecture(root.string(), "x.exe").empty());
    // "Don't start" holds for a picked program; Try anyway gets past a soft refusal only.
    CHECK(GameProgramRefusal(root.string(), "Tools/Editor.exe", {}, false).find(".NET") != std::string::npos);
    CHECK(GameProgramRefusal(root.string(), "Tools/Editor.exe", {}, true).empty());
    CHECK(GameProgramRefusal(root.string(), "SELACO.exe", {}, false).empty());
    CHECK(!GameProgramRefusal(root.string(), "Missing.exe", {}, true).empty());
    // The player's program makes the recipe: first, with its architecture and engine defaults.
    RecipeChoices choices;
    choices.program = "SELACO.exe";
    CHECK(GenerateGameRecipe(1592280, "Selaco", steam, root.string(), &recipe, &reason, {}, choices));
    CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].id == kProgramEntryId &&
          recipe.launch_entries[0].executable == "SELACO.exe" && recipe.architecture == "pe64" && recipe.graphics == "opengl");
    EffectiveSettings settings;
    SettingsError error;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"program", "SELACO.exe"}}, KitCapabilities{}, &settings, &error));
    CHECK(settings.launch && settings.launch->id == kProgramEntryId && settings.architecture == "pe64");
    // A .NET program is refused softly: "Try anyway" makes the recipe, with the engine's defaults.
    choices.program = "Tools/Editor.exe";
    CHECK(!GenerateGameRecipe(1592280, "Selaco", steam, root.string(), &recipe, &reason, {}, choices, &soft));
    CHECK(reason.find(".NET") != std::string::npos && soft);
    choices.try_anyway = true;
    CHECK(GenerateGameRecipe(1592280, "Selaco", steam, root.string(), &recipe, &reason, {}, choices));
    CHECK(recipe.launch_entries[0].executable == "Tools/Editor.exe" && recipe.launch_entries[0].working_directory.empty());
    GameSettingsRecord record;
    record.overrides = {{"program", "Tools\\Editor.exe"}, {"start_check", "try"}};
    const auto from_record = RecipeChoicesFrom(record);
    CHECK(from_record.program == "Tools/Editor.exe" && from_record.try_anyway);
    // Hard limits stay refused, even when the player tries anyway.
    WritePe(root / "Stub.exe", {false, {"d3d9.dll"}, false, true});
    WritePe(root / "Twelve.exe", {true, {"d3d12.dll"}});
    for (const char* program : {"Stub.exe", "Twelve.exe"}) {
      choices.program = program;
      CHECK(!GenerateGameRecipe(1592280, "Selaco", steam, root.string(), &recipe, &reason, {}, choices, &soft));
      CHECK(!soft);
    }
    WritePe(root / "Both.exe", {true, {"mscoree.dll", "d3d12.dll"}});
    CHECK(!DefaultsFor(ProbeGame(root.string(), "Both.exe")).refusal_soft);
    // Steam's entries stay as suggestions after the player's program, numbered as before.
    WritePe(root / "Other.exe", {true, {"KERNEL32.dll", "d3d11.dll"}});
    choices.program = "SELACO.exe";
    CHECK(GenerateGameRecipe(1592280, "Selaco", {{"", "Other", "Other.exe", "", "-x"}}, root.string(), &recipe, &reason, {}, choices));
    CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[1].id == "launch-1" &&
          recipe.launch_entries[1].arguments == "-x");
  }

  {  // id Tech 3 (Return to Castle Wolfenstein): OpenGL, with Mesa's extension list cut to 2001.
    const auto root = fresh();
    WritePe(root / "WolfSP.exe", {false, {"KERNEL32.dll"}});
    Touch(root / "Main/pak0.pk3");
    const auto defaults = DefaultsFor(ProbeGame(root.string(), "WolfSP.exe"));
    CHECK(defaults.graphics == "opengl" && defaults.environment == "MESA_EXTENSION_MAX_YEAR=2001");
    CHECK(DetectedLabel(defaults.summary) == "id Tech 3 \xC2\xB7 OpenGL");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(9010, "Wolfenstein", {{"", "", "WolfSP.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.graphics == "opengl" && recipe.defaults.at("environment") == "MESA_EXTENSION_MAX_YEAR=2001");
    EffectiveSettings settings;
    SettingsError error;
    KitCapabilities zink;
    zink.opengl_zink = true;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, zink, &settings, &error));
    CHECK(settings.values.at("environment").value == "MESA_EXTENSION_MAX_YEAR=2001");
  }

  {  // Steam's default is a launcher (#70) or a .NET launcher (#46): the game's own program goes first.
    const auto root = fresh();
    WritePe(root / "Launcher.exe", {false, {"KERNEL32.dll", "USER32.dll", "DINPUT8.dll"}});
    WritePe(root / "BulletSoulWin.exe", {false, {"KERNEL32.dll", "d3d9.dll"}});
    WritePe(root / "Tools/Viewer.exe", {false, {"KERNEL32.dll", "d3d9.dll"}});
    WritePe(root / "Mono.exe", {false, {"mscoree.dll", "d3d9.dll"}});
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(544580, "BULLET SOUL", {{"", "Play", "Launcher.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "BulletSoulWin.exe" &&
          recipe.launch_entries[0].id == "game" && recipe.graphics == "dxvk");
    CHECK(recipe.launch_entries[1].executable == "Launcher.exe" && recipe.launch_entries[1].id == "launch-1");
    // In the launcher's folder first: an updater under bin/ picks the game beside it.
    WritePe(root / "bin/Updater.exe", {false, {"KERNEL32.dll"}});
    WritePe(root / "bin/game_d3d11.exe", {false, {"KERNEL32.dll", "d3d11.dll"}});
    CHECK(GenerateGameRecipe(233270, "Updater", {{"", "", "bin/Updater.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries[0].executable == "bin/game_d3d11.exe");
    // A .NET launcher: the native game instead of a refusal.
    WritePe(root / "Hotline.exe", {false, {"mscoree.dll"}, true});
    CHECK(GenerateGameRecipe(219150, "Hotline", {{"", "", "Hotline.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries[0].executable == "BulletSoulWin.exe" && recipe.launch_entries.size() == 1);
    {  // A redistributable installer is never the game, even when it imports Direct3D (Antichamber's UE3Redist.exe).
      const auto udk = fresh();
      WritePe(udk / "Binaries/Windows/UE3Redist.exe", {false, {"KERNEL32.dll", "d3d9.dll"}});
      WritePe(udk / "Binaries/Win32/UDK.exe", {false, {"KERNEL32.dll", "d3d9.dll"}});
      CHECK(GenerateGameRecipe(219890, "Antichamber", {{"", "", "Binaries/Windows/UE3Redist.exe", "", ""}}, udk.string(), &recipe, &reason));
      CHECK(recipe.launch_entries[0].executable == "Binaries/Win32/UDK.exe");
    }
    {  // Never a dedicated server or relay, even the largest (Cry of Fear lists only CoFLaunchApp.exe, #318).
      const auto cof = fresh();
      WritePe(cof / "CoFLaunchApp.exe", {false, {"KERNEL32.dll", "USER32.dll"}});
      WritePe(cof / "cof.exe", {false, {"KERNEL32.dll", "DDRAW.dll"}, false, false, "opengl32.dll"});
      WritePe(cof / "hlds.exe", {false, {"KERNEL32.dll", "DDRAW.dll"}, false, false, "opengl32.dll", 0x40000});
      WritePe(cof / "hltv.exe", {false, {"KERNEL32.dll", "DDRAW.dll"}, false, false, "opengl32.dll", 0x30000});
      CHECK(GenerateGameRecipe(223710, "Cry of Fear", {{"", "Launch with Console", "CoFLaunchApp.exe", "", ""}},
                               cof.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "cof.exe" &&
            recipe.launch_entries[0].id == "game" && recipe.launch_entries[1].executable == "CoFLaunchApp.exe");
      // A server name only ranks last: a game whose own program is named like one is still found.
      const auto side = fresh();
      WritePe(side / "Launcher.exe", {false, {"KERNEL32.dll", "USER32.dll"}});
      WritePe(side / "ServerSide.exe", {false, {"KERNEL32.dll", "d3d9.dll"}});
      CHECK(GenerateGameRecipe(1, "Server Side", {{"", "", "Launcher.exe", "", ""}}, side.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "ServerSide.exe");
    }
    {  // An XNA game's own program is the game, not a .NET launcher: Guncraft starts Guncraft.exe, not the
       // dedicated server beside it (#576).
      const auto guncraft = fresh();
      // Both name the framework and OpenGL ("detected=xna,opengl"); the server is the larger.
      WritePe(guncraft / "Guncraft.exe", {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework.Game opengl32.dll"});
      WritePe(guncraft / "GunCraftServer.exe",
              {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework.Game opengl32.dll", 0x40000});
      KitCapabilities mono;
      mono.wine_mono = true;
      CHECK(GenerateGameRecipe(241720, "Guncraft", {{"", "", "Guncraft.exe", "", ""}}, guncraft.string(), &recipe, &reason,
                               mono));

      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Guncraft.exe" &&
            recipe.graphics == "opengl");
      // A .NET launcher that draws nothing is still one: the XNA game beside it is started, not its server.
      WritePe(guncraft / "Launcher.exe", {false, {"mscoree.dll"}, true});
      CHECK(GenerateGameRecipe(241720, "Guncraft", {{"", "", "Launcher.exe", "", ""}}, guncraft.string(), &recipe,
                               &reason, mono));
      CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "Guncraft.exe" &&
            recipe.launch_entries[0].id == "game");
      // ...even beside a DLL that imports Direct3D: the folder's graphics libraries are not the launcher's.
      WritePe(guncraft / "Render.dll", {false, {"KERNEL32.dll", "d3d9.dll"}});
      CHECK(GenerateGameRecipe(241720, "Guncraft", {{"", "", "Launcher.exe", "", ""}}, guncraft.string(), &recipe,
                               &reason, mono));
      CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "Guncraft.exe");
      // The swap is logged with why, and the game page names the program that starts until the player picks another.
      GameRecipeDiagnostics swap;
      CHECK(GenerateGameRecipe(241720, "Guncraft", {{"", "", "Launcher.exe", "", ""}}, guncraft.string(), &recipe,
                               &reason, mono, {}, nullptr, &swap));
      CHECK(swap.steam_default == "Launcher.exe" && swap.steam_default_skipped_because == "dotnet-launcher" &&
            swap.game_instead == "Guncraft.exe");
      CHECK(ProgramInsteadOfSteamDefault(recipe, nullptr) == std::optional<std::string>("Guncraft.exe"));
      CHECK(ProgramInsteadOfSteamDefault(recipe, &recipe.launch_entries[0]).has_value());
      CHECK(!ProgramInsteadOfSteamDefault(recipe, &recipe.launch_entries[1]));
      GameRecipeDiagnostics none;
      CHECK(GenerateGameRecipe(241720, "Guncraft", {{"", "", "Guncraft.exe", "", ""}}, guncraft.string(), &recipe,
                               &reason, mono, {}, nullptr, &none));
      CHECK(none.steam_default.empty() && !ProgramInsteadOfSteamDefault(recipe, nullptr));
    }
    {  // Wonder Boy The Dragon's Trap on Epic (#1442): Epic's only program is wonderboy.cmd, a batch file that changes to
       // exe64 and starts wb.exe. The console can't start a batch file: the program it starts is the game's, although
       // the OpenGL build beside it is larger.
      const auto wonder = fresh();
      fs::create_directories(wonder);
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary)
          << "@echo off\r\n\r\ncd \"%~dp0exe64\\\"\r\nstart \"(Wonder Boy)\" \"wb.exe\"\r\n";
      WritePe(wonder / "exe64/wb.exe", {true, {"KERNEL32.dll", "d3d11.dll", "dxgi.dll"}, false, false, "", 0x30000});
      WritePe(wonder / "exe64/wb_gl.exe", {true, {"KERNEL32.dll", "opengl32.dll"}, false, false, "", 0x40000});
      WritePe(wonder / "exe64/D3DCompiler_43.dll", {true, {"KERNEL32.dll"}});
      const auto epic = playden::GameId::Epic("e4a02e75905d4d0c982bff50524339ae");
      const std::vector<LaunchEntry> cmd = {{"", "", "wonderboy.cmd", "", ""}};
      GameRecipeDiagnostics swap;
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason,
                               {}, {}, nullptr, &swap));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb.exe" &&
            recipe.launch_entries[0].id == "game" && recipe.launch_entries[0].working_directory.empty() &&
            !recipe.launch_entries[0].in_install_root);
      CHECK(recipe.architecture == "pe64" && recipe.graphics == "dxvk");
      CHECK(swap.steam_default == "wonderboy.cmd" && swap.steam_default_skipped_because == "cannot-start" &&
            swap.game_instead == "exe64/wb.exe");
      // The game page says which program starts and why, as when the default only starts the game.
      CHECK(ProgramInsteadOfSteamDefault(recipe, nullptr) == std::optional<std::string>("exe64/wb.exe"));
      // A batch file naming a program that isn't there: the largest program that draws starts.
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary) << "@echo off\r\nstart missing.exe\r\n";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb_gl.exe" &&
            recipe.launch_entries[0].id == "game" && recipe.graphics == "opengl");
      // One that changes to another folder than its program's starts the program there.
      fs::create_directories(wonder / "bin_pc");
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary)
          << "@ECHO OFF\r\nREM start wb_gl.exe\r\ncd /d \"%~dp0bin_pc\"\r\n\"%~dp0EXE64\\WB.exe\" -windowed\r\n";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb.exe" &&
            recipe.launch_entries[0].working_directory == "bin_pc" && recipe.launch_entries[0].arguments == "-windowed");
      // One that starts its program from the install root starts it there.
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary) << "start \"\" exe64\\wb.exe\r\n";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb.exe" &&
            recipe.launch_entries[0].working_directory.empty() && recipe.launch_entries[0].in_install_root &&
            recipe.launch_entries[0].arguments.empty());
      // Only a program the file runs counts: one it names in a message doesn't, nor an installer it runs first.
      WritePe(wonder / "uninstall.exe", {true, {"KERNEL32.dll", "d3d9.dll"}});
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary)
          << "echo Remove the game with uninstall.exe\r\ncd exe64\r\nstart /b wb.exe\r\n";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb.exe");
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary) << "uninstall.exe /quiet\r\nexe64\\wb.exe\r\n";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb_gl.exe");
      fs::remove(wonder / "uninstall.exe");
      // Words the shell expands, a rooted path or a file over 16 KB: the largest program that draws starts.
      for (const std::string text : {std::string("start \"\" \"%~dp0exe64\\wb.exe\" %*\r\n"),
                                     std::string("\\exe64\\wb.exe\r\n"),
                                     std::string(16385 - 14, ' ') + "exe64\\wb.exe\r\n"}) {
        std::ofstream(wonder / "wonderboy.cmd", std::ios::binary | std::ios::trunc) << text;
        CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy", cmd, wonder.string(), &recipe, &reason));
        CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb_gl.exe");
      }
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary | std::ios::trunc)
          << std::string(16384 - 14, ' ') + "exe64\\wb.exe\r\n";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy", cmd, wonder.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "exe64/wb.exe");
      // The player's program starts as picked.
      RecipeChoices picked;
      picked.program = "exe64/wb_gl.exe";
      CHECK(GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy The Dragons Trap", cmd, wonder.string(), &recipe, &reason,
                               {}, picked));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].id == kProgramEntryId &&
            recipe.launch_entries[0].executable == "exe64/wb_gl.exe");
      // A program Epic lists that is missing still asks for a verify, not another program.
      CHECK(!GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy", {{"", "", "exe64/gone.exe", "", ""}}, wonder.string(),
                                &recipe, &reason));
      CHECK(reason == "The game's program exe64/gone.exe is missing; verify the download.");
      // So does a batch file Epic lists that is gone.
      fs::remove(wonder / "wonderboy.cmd");
      CHECK(!GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy", cmd, wonder.string(), &recipe, &reason));
      CHECK(reason == "The game's program wonderboy.cmd is missing; verify the download.");
      // A folder with no program that draws still refuses, naming Epic.
      std::ofstream(wonder / "wonderboy.cmd", std::ios::binary) << "start wb.exe\r\n";
      fs::remove(wonder / "exe64/wb.exe");
      fs::remove(wonder / "exe64/wb_gl.exe");
      CHECK(!GenerateGameRecipe(epic, 0xF0000049u, "Wonder Boy", cmd, wonder.string(), &recipe, &reason));
      CHECK(reason == "Epic lists no Windows program this console can start for this game.");
    }
    {  // Prison Architect on Epic (#1442): Epic's program is one the console can't start, beside the game, the Paradox
       // launcher (Chromium: it names Direct3D and is far larger), Crashpad and the VC++ installer. The game's own
       // program starts.
      const auto prison = fresh();
      fs::create_directories(prison);
      std::ofstream(prison / "PrisonArchitect.lnk", std::ios::binary) << "not a program";
      WritePe(prison / "Prison Architect64.exe", {true, {"KERNEL32.dll", "opengl32.dll"}, false, false, "", 0x30000});
      WritePe(prison / "Launcher/dowser.exe", {true, {"KERNEL32.dll", "d3d11.dll", "dxgi.dll"}, false, false, "", 0x60000});
      WritePe(prison / "Crashpad_handler64.exe", {true, {"KERNEL32.dll"}});
      WritePe(prison / "VC_redist.x64.exe", {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "", 0x80000});
      const auto epic = playden::GameId::Epic("2562e55bc1f74683ba6b5180103775e1");
      GameRecipeDiagnostics swap;
      CHECK(GenerateGameRecipe(epic, 0xF000004Du, "Prison Architect", {{"", "", "PrisonArchitect.lnk", "", ""}},
                               prison.string(), &recipe, &reason, {}, {}, nullptr, &swap));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Prison Architect64.exe" &&
            recipe.launch_entries[0].id == "game" && recipe.graphics == "opengl");
      CHECK(swap.steam_default_skipped_because == "cannot-start" && swap.game_instead == "Prison Architect64.exe");
      // So with arguments the console can't pass to Epic's program.
      CHECK(GenerateGameRecipe(epic, 0xF000004Du, "Prison Architect",
                               {{"", "", "Launcher/dowser.exe", "", std::string("--epic\x01", 7)}}, prison.string(),
                               &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Prison Architect64.exe");
      // Also when the program Epic lists is the game's own, with arguments the console can't pass: it starts without.
      CHECK(GenerateGameRecipe(epic, 0xF000004Du, "Prison Architect", {{"", "", "Prison Architect64.exe", "", "-x \"open"}},
                               prison.string(), &recipe, &reason));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Prison Architect64.exe" &&
            recipe.launch_entries[0].id == "game" && recipe.launch_entries[0].arguments.empty());
    }
    {  // Borderlands 2: Steam's only program is the 2K launcher, a .NET program that uses XNA for the pad and nothing
       // else. It is a launcher: the game's own program starts, on DXVK, not the launcher on OpenGL.
      const auto bl2 = fresh();
      WritePe(bl2 / "Binaries/Win32/Launcher.exe",
              {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework Microsoft.Xna.Framework.Input"});
      WritePe(bl2 / "Binaries/Win32/Microsoft.Xna.Framework.dll", {false, {"mscoree.dll"}, true});
      WritePe(bl2 / "Binaries/Win32/Borderlands2.exe", {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "", 0x40000});
      KitCapabilities mono;
      mono.wine_mono = true;
      GameRecipeDiagnostics swap;
      CHECK(GenerateGameRecipe(49520, "Borderlands 2", {{"", "", "Binaries/Win32/Launcher.exe", "", ""}}, bl2.string(),
                               &recipe, &reason, mono, {}, nullptr, &swap));
      CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "Binaries/Win32/Borderlands2.exe" &&
            recipe.launch_entries[0].id == "game" && recipe.launch_entries[1].executable == "Binaries/Win32/Launcher.exe");
      CHECK(recipe.graphics == "dxvk" && recipe.architecture == "pe32");
      CHECK(swap.steam_default_skipped_because == "dotnet-launcher" &&
            swap.game_instead == "Binaries/Win32/Borderlands2.exe");

      // A copy set up while the launcher counted as an XNA game starts the launcher on OpenGL. Its recipe is made
      // again at the next Play, as this setup made it.
      auto old = recipe;
      old.launch_entries = {recipe.launch_entries[1]};
      old.launch_entries[0].id = "launch-1";
      old.graphics = "opengl";
      old.arguments.clear();
      old.detected = "xna graphics=opengl";
      old.defaults_revision = 0;
      CHECK(DefaultsRevision("xna") == 3);
      CHECK(RefreshRecipeDefaults(bl2.string(), mono, &old));
      CHECK(old.id == recipe.id && old.launch_entries.size() == 2 &&
            old.launch_entries[0].executable == "Binaries/Win32/Borderlands2.exe" && old.launch_entries[0].id == "game" &&
            old.launch_entries[1].executable == "Binaries/Win32/Launcher.exe" && old.graphics == "dxvk" &&
            old.detected == recipe.detected);
      CHECK(!RefreshRecipeDefaults(bl2.string(), mono, &old));
      // Steam's entries keep their ids (a saved choice names them) and folders; the game's program goes before them.
      auto numbered = old;
      numbered.launch_entries = {recipe.launch_entries[1], recipe.launch_entries[1]};
      numbered.launch_entries[0].id = "launch-1";
      numbered.launch_entries[0].in_install_root = false;
      numbered.launch_entries[1].id = "launch-3";
      numbered.launch_entries[1].arguments = "-safe";
      numbered.launch_entries[1].working_directory = "Binaries";
      numbered.graphics = "opengl";
      numbered.detected = "xna graphics=opengl";
      numbered.defaults_revision = 0;
      CHECK(RefreshRecipeDefaults(bl2.string(), mono, &numbered));
      CHECK(numbered.launch_entries.size() == 3 && numbered.launch_entries[0].id == "game" &&
            numbered.launch_entries[1].id == "launch-1" && !numbered.launch_entries[1].in_install_root &&
            numbered.launch_entries[2].id == "launch-3" && numbered.launch_entries[2].arguments == "-safe" &&
            numbered.launch_entries[2].working_directory == "Binaries" && numbered.graphics == "dxvk");
      // A program the player chose is kept with what it was set up with, and isn't read again at each Play.
      auto chosen = recipe;
      chosen.launch_entries = {recipe.launch_entries[1]};
      chosen.launch_entries[0].id = kProgramEntryId;
      chosen.graphics = "opengl";
      chosen.detected = "xna graphics=opengl";
      chosen.defaults_revision = 0;
      CHECK(RefreshRecipeDefaults(bl2.string(), mono, &chosen));
      CHECK(chosen.launch_entries.size() == 1 && chosen.launch_entries[0].executable == "Binaries/Win32/Launcher.exe" &&
            chosen.graphics == "opengl" && chosen.detected == "xna graphics=opengl" && chosen.defaults_revision == 3);
      CHECK(!RefreshRecipeDefaults(bl2.string(), mono, &chosen));
      // An XNA game set up before keeps its program and takes the new revision once.
      WritePe(bl2 / "Celeste.exe", {false, {"mscoree.dll"}, true, false, "Microsoft.Xna.Framework.Game"});
      CHECK(GenerateGameRecipe(504230, "Celeste", {{"", "", "Celeste.exe", "", ""}}, bl2.string(), &recipe, &reason, mono));
      CHECK(recipe.defaults_revision == 3);
      auto celeste = recipe;
      celeste.defaults_revision = 0;
      CHECK(RefreshRecipeDefaults(bl2.string(), mono, &celeste));
      CHECK(celeste.launch_entries.size() == 1 && celeste.launch_entries[0].executable == "Celeste.exe" &&
            celeste.graphics == "opengl" && celeste.defaults_revision == 3);
      CHECK(!RefreshRecipeDefaults(bl2.string(), mono, &celeste));
      // One set up before its profile turned Wine's d3d11 off (revision 1) is published again once, as it was (#1140).
      celeste.defaults_revision = 1;
      CHECK(RefreshRecipeDefaults(bl2.string(), mono, &celeste));
      CHECK(celeste.defaults_revision == 3 && celeste.graphics == "opengl" && celeste.arguments.empty() &&
            celeste.launch_entries.size() == 1 && celeste.launch_entries[0].executable == "Celeste.exe");
      CHECK(!RefreshRecipeDefaults(bl2.string(), mono, &celeste));
    }
    {  // ENSLAVED (#934): an Unreal 3 program built with C++/CLI is .NET and imports Direct3D itself. It is the game, not a
       // .NET launcher, and Unreal's Lightmass beside it (larger, naming Direct3D) is never started in its place.
      const auto enslaved = fresh();
      fs::create_directories(enslaved / "Engine");
      WritePe(enslaved / "Binaries/Win32/Enslaved.exe", {false, {"mscoree.dll", "KERNEL32.dll", "d3d9.dll"}, true});
      WritePe(enslaved / "Binaries/Win32/UnrealLightmass.exe",
              {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "", 0x40000});
      WritePe(enslaved / "Binaries/Win32/SwarmAgent.exe", {false, {"mscoree.dll"}, true, false, "", 0x40000});
      WritePe(enslaved / "Binaries/Win32/Render.dll", {false, {"KERNEL32.dll", "d3d9.dll"}});
      KitCapabilities mono;
      mono.wine_mono = true;
      CHECK(ProbeGame(enslaved.string(), "Binaries/Win32/Enslaved.exe").imports_graphics);
      CHECK(!ProbeGame(enslaved.string(), "Binaries/Win32/SwarmAgent.exe").imports_graphics);
      GameRecipeDiagnostics swap;
      CHECK(GenerateGameRecipe(245280, "ENSLAVED", {{"", "", "Binaries/Win32/Enslaved.exe", "", ""}}, enslaved.string(),
                               &recipe, &reason, mono, {}, nullptr, &swap));
      CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Binaries/Win32/Enslaved.exe" &&
            recipe.graphics == "dxvk" && recipe.architecture == "pe32" && recipe.arguments.empty());
      CHECK(swap.steam_default.empty() && swap.steam_default_skipped_because.empty());
      const auto fresh_setup = recipe;

      // A real .NET launcher in front of it starts the game, not the larger Lightmass.
      WritePe(enslaved / "Binaries/Win32/Launcher.exe", {false, {"mscoree.dll"}, true});
      CHECK(GenerateGameRecipe(245280, "ENSLAVED", {{"", "", "Binaries/Win32/Launcher.exe", "", ""}}, enslaved.string(),
                               &recipe, &reason, mono, {}, nullptr, &swap));
      CHECK(swap.steam_default_skipped_because == "dotnet-launcher" && swap.game_instead == "Binaries/Win32/Enslaved.exe");
      CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "Binaries/Win32/Enslaved.exe");
      // A Steam default that is Lightmass itself starts the game too (Takedown: Red Sabre, #598).
      CHECK(GenerateGameRecipe(245280, "ENSLAVED", {{"", "", "Binaries/Win32/UnrealLightmass.exe", "", ""}},
                               enslaved.string(), &recipe, &reason, mono, {}, nullptr, &swap));
      CHECK(swap.steam_default_skipped_because == "build-tool" && swap.game_instead == "Binaries/Win32/Enslaved.exe");

      // A copy set up while Enslaved.exe counted as a .NET launcher starts Lightmass. At the next Play Steam's program
      // goes first again, with its id; what the recipe set up for the game stays.
      auto old = fresh_setup;
      old.launch_entries = {fresh_setup.launch_entries[0], fresh_setup.launch_entries[0]};
      old.launch_entries[0].id = "game";
      old.launch_entries[0].executable = "Binaries/Win32/UnrealLightmass.exe";
      old.launch_entries[0].label = "UnrealLightmass.exe";
      old.launch_entries[1].id = "launch-0";
      old.launch_entries[1].in_install_root = true;
      old.detected = "d3d9";
      old.defaults_revision = 0;
      CHECK(RefreshRecipeDefaults(enslaved.string(), mono, &old));
      CHECK(old.id == fresh_setup.id && old.launch_entries.size() == 1 && old.launch_entries[0].id == "launch-0" &&
            old.launch_entries[0].executable == "Binaries/Win32/Enslaved.exe" && old.launch_entries[0].in_install_root &&
            old.graphics == "dxvk" && old.detected == "d3d9" && old.architecture == "pe32");
      CHECK(!RefreshRecipeDefaults(enslaved.string(), mono, &old));

      // A Story About My Uncle: Steam's program is an Unreal 3 *-Shipping.exe, taken for Unreal's, built with C++/CLI. It
      // gets no -dx11, which makes it start a shader compiler and quit. A copy set up with Lightmass first keeps the
      // arguments it had (none), which a player who picked Steam's program by hand starts the game with.
      WritePe(enslaved / "Binaries/Win32/ASAMU-Win32-Shipping.exe",
              {false, {"mscoree.dll", "KERNEL32.dll", "d3d9.dll"}, true});
      CHECK(GenerateGameRecipe(278360, "Uncle", {{"", "", "Binaries/Win32/ASAMU-Win32-Shipping.exe", "", ""}},
                               enslaved.string(), &recipe, &reason, mono));
      CHECK(recipe.launch_entries.size() == 1 && recipe.arguments.empty() && recipe.detected.rfind("unreal", 0) == 0);
      auto uncle = recipe;
      uncle.launch_entries = {recipe.launch_entries[0], recipe.launch_entries[0]};
      uncle.launch_entries[0].id = "game";
      uncle.launch_entries[0].executable = "Binaries/Win32/UnrealLightmass.exe";
      uncle.launch_entries[1].id = "launch-1";
      uncle.arguments.clear();
      uncle.detected = "d3d9";
      uncle.defaults_revision = 0;
      CHECK(RefreshRecipeDefaults(enslaved.string(), mono, &uncle));
      CHECK(uncle.launch_entries.size() == 1 && uncle.launch_entries[0].id == "launch-1" &&
            uncle.launch_entries[0].executable == "Binaries/Win32/ASAMU-Win32-Shipping.exe" && uncle.arguments.empty() &&
            uncle.detected == "d3d9");
      CHECK(!RefreshRecipeDefaults(enslaved.string(), mono, &uncle));
      // Lightmass as the player's own pick is kept.
      auto chosen = fresh_setup;
      chosen.launch_entries[0].id = kProgramEntryId;
      chosen.launch_entries[0].executable = "Binaries/Win32/UnrealLightmass.exe";
      CHECK(!RefreshRecipeDefaults(enslaved.string(), mono, &chosen));
      CHECK(chosen.launch_entries[0].executable == "Binaries/Win32/UnrealLightmass.exe");
    }
    // A program that draws, or the player's choice, is started as listed.
    CHECK(GenerateGameRecipe(1, "Game", {{"", "", "Tools/Viewer.exe", "", ""}}, root.string(), &recipe, &reason));
    CHECK(recipe.launch_entries.size() == 1 && recipe.launch_entries[0].executable == "Tools/Viewer.exe");
    RecipeChoices choices;
    choices.program = "Launcher.exe";
    CHECK(GenerateGameRecipe(544580, "BULLET SOUL", {{"", "", "Launcher.exe", "", ""}}, root.string(), &recipe, &reason, {}, choices));
    CHECK(recipe.launch_entries[0].executable == "Launcher.exe" && recipe.launch_entries[0].id == kProgramEntryId);
  }

  {  // MFC: a Unity plugin deep in the game's data imports mfc140u.dll (Moonlighter); per architecture.
    const auto of = [](const MfcImports& found, const char* kind) {
      const auto at = found.programs.find(kind);
      return at == found.programs.end() ? std::string() : at->second;
    };
    const auto root = fresh();
    WritePe(root / "Moonlighter.exe", {true, {"UnityPlayer.dll", "KERNEL32.dll"}});
    WritePe(root / "Moonlighter_Data/Plugins/UnityNativeChromaSDK.dll", {true, {"KERNEL32.dll", "MFC140U.dll"}});
    fs::create_directories(root / "Moonlighter_Data/Managed");
    auto found = FindMfcImports(root.string());
    CHECK(of(found, "x64-140") == "Moonlighter_Data/Plugins/UnityNativeChromaSDK.dll" && found.programs.size() == 1);
    CHECK(found.programs_read == 2 && !found.truncated);
    // A 32-bit helper that delay-loads mfcm140.dll counts for x86; other DLLs named alike don't.
    WritePe(root / "Tools/Editor.exe", {false, {"KERNEL32.dll"}, false, false, "", 0x1400, false, {"mfcm140.dll"}});
    WritePe(root / "Tools/Other.dll", {false, {"mfc42.dll", "mfc140x.lib", "msvcp140.dll", "mfc100enu.dll"}});
    found = FindMfcImports(root.string());
    CHECK(of(found, "x86-140") == "Tools/Editor.exe" && !of(found, "x64-140").empty() && found.programs.size() == 2);
    // PhysX's loader, imported or delay-loaded (a game may not load it until it needs it); a bare engine DLL doesn't count.
    WritePe(root / "Physx/Direct.exe", {false, {"KERNEL32.dll", "PhysXLoader.dll"}});
    WritePe(root / "Physx/Delayed.exe", {false, {"KERNEL32.dll"}, false, false, "", 0x1400, false, {"PhysXLoader.dll"}});
    WritePe(root / "Physx/None.exe", {false, {"KERNEL32.dll", "PhysXDevice.dll"}});
    CHECK(ProgramUsesPhysx(root.string(), "Physx/Direct.exe") && ProgramUsesPhysx(root.string(), "Physx/Delayed.exe"));
    CHECK(!ProgramUsesPhysx(root.string(), "Physx/None.exe") && !ProgramUsesPhysx(root.string(), "Physx/Missing.exe"));
    // One that links the SDK's extensions and loads the loader itself (Singularity) counts too.
    WritePe(root / "Physx/Extensions.exe", {false, {"KERNEL32.dll", "PhysXExtensions.dll"}});
    WritePe(root / "Physx/Cooking.exe", {false, {"KERNEL32.dll"}, false, false, "", 0x1400, false, {"NxCooking.dll"}});
    CHECK(ProgramUsesPhysx(root.string(), "Physx/Extensions.exe") && ProgramUsesPhysx(root.string(), "Physx/Cooking.exe"));
    // Neither: a game without MFC.
    const auto plain = fresh();
    WritePe(plain / "Game.exe", {true, {"KERNEL32.dll", "VCRUNTIME140.dll", "d3d11.dll"}});
    found = FindMfcImports(plain.string());
    CHECK(found.programs.empty() && found.programs_read == 1);
    // Too deep is not looked into; a link is not followed.
    WritePe(plain / "a/b/c/d/e/f/g/Deep.dll", {true, {"mfc140.dll"}});
    fs::create_directory_symlink(root, plain / "linked");
    found = FindMfcImports(plain.string());
    CHECK(found.programs.empty());
    WritePe(plain / "a/b/c/d/e/f/Six.dll", {true, {"mfc140.dll"}});
    CHECK(of(FindMfcImports(plain.string()), "x64-140") == "a/b/c/d/e/f/Six.dll");
    // Once every kind is found the walk ends: the folder after them isn't listed.
    const auto every = fresh();
    for (const char* version : kMfcVersions) {
      WritePe(every / (std::string("x64-") + version + ".dll"), {true, {"mfc" + std::string(version) + "u.dll"}});
      WritePe(every / (std::string("x86-") + version + ".dll"), {false, {"MFCM" + std::string(version) + ".DLL"}});
    }
    WritePe(every / "later/C.dll", {true, {"KERNEL32.dll"}});
    found = FindMfcImports(every.string());
    CHECK(found.programs.size() == 12 && of(found, "x86-90") == "x86-90.dll" && of(found, "x64-80") == "x64-80.dll");
    CHECK(found.folders == 1 && found.programs_read == 12 && !found.truncated);
  }

  {  // Each version on its own: Fahrenheit Remastered's game program imports MFC80.DLL, Kenshi's mfc100u.dll. A 32-bit
     // program with MFC 14 found first doesn't hide another version, nor does one with two.
    const auto of = [](const MfcImports& found, const char* kind) {
      const auto at = found.programs.find(kind);
      return at == found.programs.end() ? std::string() : at->second;
    };
    CHECK(MfcLibraryVersion("MFC80.DLL") == "80" && MfcLibraryVersion("mfcm90u.dll") == "90" &&
          MfcLibraryVersion("mfc100u.dll") == "100" && MfcLibraryVersion("mfc110.dll") == "110" &&
          MfcLibraryVersion("MFC120U.dll") == "120" && MfcLibraryVersion("mfc140u.dll") == "140");
    CHECK(MfcLibraryVersion("mfc42.dll").empty() && MfcLibraryVersion("mfc70.dll").empty() &&
          MfcLibraryVersion("mfc100enu.dll").empty() && MfcLibraryVersion("mfc140u.lib").empty() &&
          MfcLibraryVersion("mfc1400.dll").empty() && MfcLibraryVersion("msvcr80.dll").empty() &&
          MfcLibraryVersion("mfc100ud.dll").empty() && MfcLibraryVersion("mfcm140d.dll").empty());
    const auto root = fresh();
    WritePe(root / "A.exe", {false, {"KERNEL32.dll", "mfc140.dll"}});
    WritePe(root / "FahrenheitSub.exe", {false, {"stlport_vc745.dll", "MFC80.DLL", "MSVCR80.dll", "d3d9.dll"}});
    WritePe(root / "kenshi_x64.exe", {true, {"mfc100u.dll", "OgreMain_x64.dll"}});
    auto found = FindMfcImports(root.string());
    CHECK(of(found, "x86-140") == "A.exe" && of(found, "x86-80") == "FahrenheitSub.exe" &&
          of(found, "x64-100") == "kenshi_x64.exe" && found.programs.size() == 3);
    const auto one = fresh();
    WritePe(one / "Both.exe", {false, {"mfc140u.dll", "mfcm80.dll"}});
    found = FindMfcImports(one.string());
    CHECK(of(found, "x86-140") == "Both.exe" && of(found, "x86-80") == "Both.exe");
    // Delay-loaded counts too; other DLLs named alike (MFC 4.2, 7.0, the C runtime) don't.
    const auto delayed = fresh();
    WritePe(delayed / "Tool.exe", {false, {"KERNEL32.dll"}, false, false, "", 0x1400, false, {"mfc80u.dll"}});
    WritePe(delayed / "Old.exe", {false, {"mfc42.dll", "mfc70.dll", "msvcr80.dll"}});
    found = FindMfcImports(delayed.string());
    CHECK(of(found, "x86-80") == "Tool.exe" && found.programs.size() == 1);
    // A 64-bit program importing MFC 8 is its own kind: Steam's depot has that package too.
    const auto x64 = fresh();
    WritePe(x64 / "Game64.exe", {true, {"mfc80.dll"}});
    found = FindMfcImports(x64.string());
    CHECK(of(found, "x64-80") == "Game64.exe" && found.programs.size() == 1);
  }

  {  // Fahrenheit Remastered: Steam starts Aspyr's launcher, a Qt web view that draws nothing itself and starts the game
     // as a child process; its Qt and SDL libraries are in a Fahrenheit.exe.local folder. The game's own program starts.
    GameRecipe recipe;
    std::string reason;
    const auto root = fresh();
    WritePe(root / "Fahrenheit.exe", {false, {"SDL2.dll", "steam_api.dll", "libgcc_s_dw2-1.dll", "KERNEL32.dll",
                                              "libstdc++-6.dll", "Qt5Core.dll", "Qt5Gui.dll", "Qt5Network.dll",
                                              "Qt5WebKit.dll", "Qt5WebKitWidgets.dll", "Qt5Widgets.dll"}});
    WritePe(root / "FahrenheitSub.exe",
            {false, {"stlport_vc745.dll", "steam_api.dll", "MFC80.DLL", "MSVCR80.dll", "d3d9.dll", "DINPUT8.dll"},
             false, false, "", 0x40000});
    WritePe(root / "DrvSetup.exe", {false, {"KERNEL32.dll", "SETUPAPI.dll"}});
    WritePe(root / "Fahrenheit.exe.local/Qt5Core.dll", {false, {"KERNEL32.dll"}});
    CHECK(ProbeGame(root.string(), "Fahrenheit.exe").web_view);
    CHECK(!ProbeGame(root.string(), "FahrenheitSub.exe").web_view);
    GameRecipeDiagnostics swap;
    CHECK(GenerateGameRecipe(312840, "Fahrenheit: Indigo Prophecy Remastered", {{"", "", "Fahrenheit.exe", "", ""}},
                             root.string(), &recipe, &reason, {}, {}, nullptr, &swap));
    CHECK(recipe.launch_entries.size() == 2 && recipe.launch_entries[0].executable == "FahrenheitSub.exe" &&
          recipe.launch_entries[0].id == "game" && recipe.launch_entries[1].executable == "Fahrenheit.exe");
    CHECK(recipe.graphics == "dxvk" && recipe.architecture == "pe32");
    CHECK(swap.steam_default == "Fahrenheit.exe" && swap.steam_default_skipped_because == "web-view" &&
          swap.game_instead == "FahrenheitSub.exe");
    // A program the player picked starts as picked.
    RecipeChoices choices;
    choices.program = "Fahrenheit.exe";
    CHECK(GenerateGameRecipe(312840, "Fahrenheit", {{"", "", "Fahrenheit.exe", "", ""}}, root.string(), &recipe, &reason,
                             {}, choices));
    CHECK(recipe.launch_entries[0].executable == "Fahrenheit.exe" && recipe.launch_entries[0].id == kProgramEntryId);

    // A copy set up before the web-view rule: Steam's launcher first, no engine, defaults revision 0. Its next Play
    // starts the game's own program and keeps Steam's after it; then it's left alone.
    const auto picked = recipe;
    CHECK(DefaultsRevision("unknown graphics=auto") == 5);
    CHECK(GenerateGameRecipe(312840, "Fahrenheit: Indigo Prophecy Remastered", {{"", "", "Fahrenheit.exe", "", ""}},
                             root.string(), &recipe, &reason, {}));
    auto old = recipe;
    old.launch_entries.erase(old.launch_entries.begin());
    CHECK(old.launch_entries.size() == 1 && old.launch_entries[0].id.rfind("launch-", 0) == 0);
    old.detected = "unknown graphics=auto";
    old.graphics = "auto";
    old.defaults_revision = 0;
    auto missing = old;
    CHECK(!RefreshRecipeDefaults((root / "not-plugged-in").string(), {}, &missing) && missing.defaults_revision == 0);
    CHECK(RefreshRecipeDefaults(root.string(), {}, &old));
    CHECK(old.launch_entries.size() == 2 && old.launch_entries[0].executable == "FahrenheitSub.exe" &&
          old.launch_entries[0].id == "game" && old.launch_entries[1].executable == "Fahrenheit.exe");
    CHECK(old.id == recipe.id && old.graphics == "dxvk" && old.detected == recipe.detected);
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &old));
    // The player's pick from before stays, and takes the revision once.
    auto mine = picked;
    mine.detected = "unknown graphics=auto";
    mine.defaults_revision = 0;
    CHECK(RefreshRecipeDefaults(root.string(), {}, &mine));
    CHECK(mine.launch_entries[0].executable == "Fahrenheit.exe" && mine.defaults_revision == 5 &&
          mine.detected == "unknown graphics=auto" && mine.graphics == picked.graphics);
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &mine));

    // A game that draws (Direct3D, OpenGL or Vulkan) and shows a Qt web view as well is the game, not a launcher.
    for (const char* graphics : {"d3d9.dll", "OPENGL32.dll", "vulkan-1.dll"}) {
      const auto game = fresh();
      WritePe(game / "Game.exe", {false, {"KERNEL32.dll", "Qt5Core.dll", "Qt5Widgets.dll", "Qt5WebKitWidgets.dll", graphics}});
      WritePe(game / "Other.exe", {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "", 0x40000});
      GameRecipeDiagnostics kept;
      CHECK(GenerateGameRecipe(1, "Game", {{"", "", "Game.exe", "", ""}}, game.string(), &recipe, &reason, {}, {}, nullptr,
                               &kept));
      CHECK(recipe.launch_entries[0].executable == "Game.exe" && kept.steam_default.empty());
    }
    // A Qt program without a web view (a Qt Widgets settings tool named like the game) isn't taken for this launcher.
    const auto widgets = fresh();
    WritePe(widgets / "Tool.exe", {false, {"KERNEL32.dll", "Qt5Core.dll", "Qt5Gui.dll", "Qt5Widgets.dll"}});
    WritePe(widgets / "Game.exe", {false, {"KERNEL32.dll", "d3d9.dll"}, false, false, "", 0x40000});
    GameRecipeDiagnostics plain;
    CHECK(GenerateGameRecipe(2, "Tool", {{"", "", "Tool.exe", "", ""}}, widgets.string(), &recipe, &reason, {}, {}, nullptr,
                             &plain));
    CHECK(recipe.launch_entries[0].executable == "Tool.exe" && plain.steam_default.empty());
    // Set up before as an unknown engine, it keeps what it was set up with (its own arguments too) and takes the revision.
    auto tool = recipe;
    tool.defaults_revision = 0;
    tool.arguments = "-old";
    CHECK(tool.detected.rfind("unknown", 0) == 0);
    CHECK(RefreshRecipeDefaults(widgets.string(), {}, &tool));
    CHECK(tool.launch_entries[0].executable == "Tool.exe" && tool.arguments == "-old" && tool.defaults_revision == 5);
    CHECK(!RefreshRecipeDefaults(widgets.string(), {}, &tool));
    // Set up at revision 1 to 4, it isn't read for a launcher again, and takes revision 5 the same way.
    for (const int revision : {1, 2, 3}) {
      tool.defaults_revision = revision;
      CHECK(RefreshRecipeDefaults(widgets.string(), {}, &tool) && tool.arguments == "-old" && tool.defaults_revision == 5);
    }
  }
  {  // A Ren'Py game set up before Ren'Py was detected (Roadwarden, #960): no engine, DXVK. Its next Play takes OpenGL.
    const auto root = fresh();
    WritePe(root / "Roadwarden.exe", {false, {"KERNEL32.dll"}});
    fs::create_directories(root / "renpy");
    Touch(root / "lib/py2-windows-i686/librenpython.dll");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(1155970, "Roadwarden", {{"", "", "Roadwarden.exe", "", ""}}, root.string(), &recipe,
                             &reason, {}));
    CHECK(recipe.graphics == "opengl" && recipe.detected == "renpy graphics=opengl" && recipe.defaults_revision == 0);
    for (const int revision : {0, 1, 2, 3, 4}) {
      auto old = recipe;
      old.graphics = "dxvk";
      old.detected = "unknown graphics=dxvk";
      old.defaults_revision = revision;
      CHECK(RefreshRecipeDefaults(root.string(), {}, &old));
      CHECK(old.graphics == "opengl" && old.detected == "renpy graphics=opengl" && old.defaults_revision == 0 &&
            old.launch_entries.size() == 1 && old.launch_entries[0].executable == "Roadwarden.exe");
      CHECK(!RefreshRecipeDefaults(root.string(), {}, &old));
    }
    // Set up since revision 5 with no engine, it is left alone: the files said nothing then either.
    auto current = recipe;
    current.graphics = "dxvk";
    current.detected = "unknown graphics=dxvk";
    current.defaults_revision = 5;
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &current) && current.graphics == "dxvk");
  }

  {  // A Godot game on the Compatibility renderer set up before it was told apart (MONOMOON, #1328): its next Play
    // takes the godot-compatibility fact, so it stays on opengl3. A Forward+ one only takes the revision.
    const auto root = fresh();
    WritePe(root / "MONOMOON.exe", {true, {"KERNEL32.dll", "OPENGL32.dll"}, false, false, "vulkan-1.dll"});
    Write(root / "MONOMOON.pck",
          GodotPack(4, 4, {{"project.binary", ProjectBinary({{"rendering/renderer/rendering_method", "gl_compatibility"}})}}));
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(3285880, "MONOMOON", {{"", "", "MONOMOON.exe", "", ""}}, root.string(), &recipe, &reason, {}));
    CHECK(recipe.detected.rfind("godot,godot-compatibility,", 0) == 0 && recipe.defaults_revision == 1);
    CHECK(DefaultsRevision(recipe.detected) == 1);
    auto old = recipe;
    old.detected = "godot,opengl,vulkan graphics=opengl";
    old.defaults_revision = 0;
    CHECK(RefreshRecipeDefaults(root.string(), {}, &old));
    CHECK(old.detected == recipe.detected && old.defaults_revision == 1 && old.arguments == "--rendering-driver opengl3");
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &old));
    Write(root / "MONOMOON.pck",
          GodotPack(4, 4, {{"project.binary", ProjectBinary({{"rendering/renderer/rendering_method", "forward_plus"}})}}));
    auto forward = recipe;
    forward.detected = "godot,opengl,vulkan graphics=opengl";
    forward.defaults_revision = 0;
    CHECK(RefreshRecipeDefaults(root.string(), {}, &forward));
    CHECK(forward.detected == "godot,opengl,vulkan graphics=opengl" && forward.defaults_revision == 1 &&
          forward.arguments == "--rendering-driver opengl3");
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &forward));
  }

  {  // A ScummVM game set up before it was detected (Myst: Masterpiece Edition, #440): no engine, DXVK. Its next Play
    // takes OpenGL, from any revision before 5.
    const auto root = fresh();
    WritePe(root / "scummvm.exe", {true, {"KERNEL32.dll", "SDL2.dll"}});
    GameRecipe recipe;
    std::string reason;
    // Steam starts Myst through one launch option per language, each with its own arguments.
    CHECK(GenerateGameRecipe(63660, "Myst: Masterpiece Edition",
                             {{"", "", "scummvm.exe", "", "-i language-select.ini myst-me-en"},
                              {"", "", "scummvm.exe", "", "-i language-select.ini myst-me-fr"}},
                             root.string(), &recipe, &reason, {}));
    CHECK(recipe.graphics == "opengl" && recipe.detected == "scummvm graphics=opengl" && recipe.defaults_revision == 0 &&
          recipe.launch_entries.size() == 2);
    for (const int revision : {0, 1, 2, 3, 4}) {
      auto old = recipe;
      old.graphics = "dxvk";
      old.detected = "unknown graphics=dxvk";
      old.defaults_revision = revision;
      CHECK(RefreshRecipeDefaults(root.string(), {}, &old));
      CHECK(old.graphics == "opengl" && old.detected == "scummvm graphics=opengl" && old.defaults_revision == 0 &&
            old.launch_entries.size() == 2 && old.launch_entries[0].executable == "scummvm.exe" &&
            old.launch_entries[1].arguments == "-i language-select.ini myst-me-fr");
      CHECK(!RefreshRecipeDefaults(root.string(), {}, &old));
    }
  }

  {  // A MonoGame DesktopGL game set up before it was detected (Stardew Valley, #1224): no engine, DXVK. Its next Play
    // takes OpenGL.
    const auto root = fresh();
    WritePe(root / "Stardew Valley.exe", {true, {"KERNEL32.dll"}});
    Touch(root / "MonoGame.Framework.dll");
    Touch(root / "SDL2.dll");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(413150, "Stardew Valley", {{"", "", "Stardew Valley.exe", "", ""}}, root.string(), &recipe,
                             &reason, {}));
    CHECK(recipe.graphics == "opengl" && recipe.detected == "monogame graphics=opengl" &&
          recipe.defaults_revision == 0);
    for (const int revision : {0, 1, 2, 3, 4}) {
      auto old = recipe;
      old.graphics = "dxvk";
      old.detected = "unknown graphics=dxvk";
      old.defaults_revision = revision;
      CHECK(RefreshRecipeDefaults(root.string(), {}, &old));
      CHECK(old.graphics == "opengl" && old.detected == "monogame graphics=opengl" && old.defaults_revision == 0 &&
            old.launch_entries.size() == 1 && old.launch_entries[0].executable == "Stardew Valley.exe");
      CHECK(!RefreshRecipeDefaults(root.string(), {}, &old));
    }
  }

  {  // .NET games set up with the wrong graphics take the right one at their next Play, once: Quaver (#1607) and Amorous
    // (#1564), which had no engine and DXVK, and Star Singularity (#1521), taken for XNA and given OpenGL.
    KitCapabilities mono;
    mono.wine_mono = true;
    struct Case {
      const char* program;
      PeSpec pe;
      std::vector<const char*> files;
      const char* before;
      int revisions;
      const char* graphics;
      const char* detected;
    };
    const std::vector<Case> cases = {
        {"Quaver.exe", {true, {"KERNEL32.dll"}}, {"MonoGame.Framework.dll", "x64/SDL2.dll"}, "unknown graphics=dxvk", 5,
         "opengl", "monogame graphics=opengl"},
        {"Amorous.Game.Windows.exe", {false, {"mscoree.dll"}, true}, {"FNA.dll", "x64/SDL2.dll"}, "unknown graphics=dxvk",
         5, "opengl", "xna graphics=opengl"},
        {"StarSingularity.exe", {false, {"mscoree.dll"}, true, false, "GraphicsDeviceManager"},
         {"MonoGame.Framework.dll", "SharpDX.dll", "SharpDX.Direct3D11.dll"}, "xna graphics=opengl", 3, "dxvk",
         "xna,d3d11 graphics=dxvk"}};
    for (const auto& game : cases) {
      const auto root = fresh();
      WritePe(root / game.program, game.pe);
      fs::create_directories(root / "x64");
      for (const char* file : game.files) Touch(root / file);
      GameRecipe recipe;
      std::string reason;
      CHECK(GenerateGameRecipe(980610, "Game", {{"", "", game.program, "", ""}}, root.string(), &recipe, &reason, mono));
      CHECK(recipe.graphics == game.graphics && recipe.detected == game.detected);
      for (int revision = 0; revision < game.revisions; ++revision) {
        auto old = recipe;
        old.graphics = recipe.graphics == "dxvk" ? "opengl" : "dxvk";
        old.detected = game.before;
        old.defaults_revision = revision;
        CHECK(RefreshRecipeDefaults(root.string(), mono, &old));
        CHECK(old.graphics == game.graphics && old.detected == game.detected &&
              old.defaults_revision == DefaultsRevision(game.detected) && old.launch_entries.size() == 1 &&
              old.launch_entries[0].executable == game.program && old.launch_entries[0].id == "launch-1");
        CHECK(!RefreshRecipeDefaults(root.string(), mono, &old));
      }
    }
    // A .NET launcher beside FNA.dll that names nothing of XNA is still a launcher: a game that draws starts instead.
    const auto root = fresh();
    WritePe(root / "Start.exe", {false, {"mscoree.dll"}, true});
    WritePe(root / "Game.exe", {false, {"d3d9.dll", "KERNEL32.dll"}});
    Touch(root / "FNA.dll");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(980611, "Game", {{"", "", "Start.exe", "", ""}}, root.string(), &recipe, &reason, mono));
    CHECK(recipe.launch_entries[0].executable == "Game.exe" && recipe.graphics == "dxvk");
    // A MonoGame WindowsDX game that names XNA is the game, though a larger program that draws sits beside it.
    const auto directx = fresh();
    WritePe(directx / "Game.exe", {false, {"mscoree.dll"}, true, false, "GraphicsDeviceManager"});
    WritePe(directx / "Editor.exe", {false, {"d3d9.dll", "KERNEL32.dll"}});
    Touch(directx / "MonoGame.Framework.dll");
    Touch(directx / "SharpDX.Direct3D11.dll");
    CHECK(GenerateGameRecipe(980612, "Game", {{"", "", "Game.exe", "", ""}}, directx.string(), &recipe, &reason, mono));
    CHECK(recipe.launch_entries[0].executable == "Game.exe" && recipe.launch_entries[0].id == "launch-1");
  }

  {  // A GoldSrc game generated now carries its controls; one set up before GoldSrc was detected (Counter-Strike, #739,
    // "ddraw,opengl") takes them at its next Play, once, and keeps everything else it was set up with.
    const auto root = fresh();
    WritePe(root / "hl.exe", {false, {"KERNEL32.dll", "USER32.dll"}});
    WritePe(root / "hw.dll", {false, {"KERNEL32.dll", "OPENGL32.dll", "DDRAW.dll"}});
    fs::create_directories(root / "valve");
    GameRecipe recipe;
    std::string reason;
    CHECK(GenerateGameRecipe(10, "Counter-Strike", {{"", "", "hl.exe", "", "-game cstrike"}}, root.string(), &recipe,
                             &reason, {}));
    CHECK(recipe.graphics == "opengl" && recipe.detected == "goldsrc,ddraw,opengl graphics=opengl");
    CHECK(recipe.defaults.at("controller") == "keyboard" &&
          recipe.defaults.at("controller_layout") == GoldSrcControllerLayout());
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &recipe));
    auto old = recipe;
    old.detected = "ddraw,opengl graphics=opengl";
    old.defaults.erase("controller");
    old.defaults.erase("controller_layout");
    CHECK(RefreshRecipeDefaults(root.string(), {}, &old));
    CHECK(old.detected == "goldsrc,ddraw,opengl graphics=opengl" && old.defaults.at("controller") == "keyboard" &&
          old.defaults.at("controller_layout") == GoldSrcControllerLayout() && old.graphics == "opengl" &&
          old.launch_entries.size() == 1 && old.launch_entries[0].arguments == recipe.launch_entries[0].arguments);
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &old));
    // From "unknown" (revision 5) it takes GoldSrc's revision.
    auto unknown = old;
    unknown.detected = "unknown graphics=opengl";
    unknown.defaults_revision = 5;
    unknown.defaults.erase("controller");
    unknown.defaults.erase("controller_layout");
    CHECK(RefreshRecipeDefaults(root.string(), {}, &unknown));
    CHECK(unknown.detected == "goldsrc graphics=opengl" && unknown.defaults_revision == DefaultsRevision("goldsrc") &&
          unknown.defaults.at("controller") == "keyboard");
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &unknown));
    // A recipe with an engine is left alone, and Source's files come first, as a fresh probe decides.
    auto source = old;
    source.detected = "source,d3d9 graphics=dxvk";
    source.defaults.erase("controller");
    source.defaults.erase("controller_layout");
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &source) && !source.defaults.count("controller_layout"));
    WritePe(root / "bin/engine.dll", {false, {"d3d9.dll"}});
    auto both = source;
    both.detected = "ddraw,opengl graphics=opengl";
    CHECK(!RefreshRecipeDefaults(root.string(), {}, &both) && !both.defaults.count("controller_layout") &&
          both.detected == "ddraw,opengl graphics=opengl");
    fs::remove_all(root / "bin");
    // A game that only borrows the name, with no engine beside it, keeps what it was set up with.
    const auto plain = fresh();
    WritePe(plain / "hl.exe", {false, {"KERNEL32.dll", "OPENGL32.dll"}});
    GameRecipe other;
    CHECK(GenerateGameRecipe(20, "Other", {{"", "", "hl.exe", "", ""}}, plain.string(), &other, &reason, {}));
    CHECK(!other.defaults.count("controller") && !other.defaults.count("controller_layout"));
    CHECK(!RefreshRecipeDefaults(plain.string(), {}, &other));
  }

  {  // A program's own imports decide, not the libraries beside it: Hotline Miami's launcher sits next to cgGL.dll.
    const auto root = fresh();
    WritePe(root / "GL.exe", {false, {"KERNEL32.dll", "OPENGL32.dll"}});
    WritePe(root / "Both.exe", {false, {"OPENGL32.dll", "d3d9.dll"}});
    WritePe(root / "Launcher.exe", {false, {"KERNEL32.dll"}});
    WritePe(root / "cgGL.dll", {false, {"OPENGL32.dll"}});
    CHECK(ProgramDrawsWithOpenGLOnly(root.string(), "GL.exe"));
    CHECK(!ProgramDrawsWithOpenGLOnly(root.string(), "Both.exe"));
    CHECK(!ProgramDrawsWithOpenGLOnly(root.string(), "Launcher.exe"));
    CHECK(!ProgramDrawsWithOpenGLOnly(root.string(), "Missing.exe"));
  }

  {  // A run's note: a program in the game's folder that draws, once; a helper or a path elsewhere is nothing.
    const auto root = fresh();
    const auto prefix = root / "prefix";
    fs::create_directories(prefix);
    WritePe(root / "game/bin/Game.exe", {false, {"KERNEL32.dll", "d3d11.dll"}});
    WritePe(root / "game/Reporter.exe", {false, {"KERNEL32.dll"}});
    const auto note = [&](const std::string& image) {
      std::ofstream(prefix / ".pw-exec-refused", std::ios::binary) << "pw-exec-refused 1\nimage=" << image << "\n";
    };
    const auto take = [&] { return TakeRefusedGameProgram(prefix.string(), "/data/games/1", (root / "game").string()); };
    CHECK(take().empty());
    note("Z:\\data\\games\\1\\bin\\Game.exe");
    CHECK(take() == "bin/Game.exe");
    // A helper beside the game's libraries is still a helper; a program that names its engine is the game.
    WritePe(root / "game/d3d.dll", {false, {"d3d11.dll"}});
    note("Z:\\data\\games\\1\\Reporter.exe");
    CHECK(take().empty());
    WritePe(root / "game/UnityGame.exe", {false, {"UnityPlayer.dll"}});
    note("Z:\\data\\games\\1\\UnityGame.exe");
    CHECK(take() == "UnityGame.exe");
    note("Z:\\data\\games\\1\\\\bin\\Game.exe");
    CHECK(take().empty());
    // Graphics named inside the program count; a folder's name doesn't make a helper the game.
    WritePe(root / "game/Risk.exe", {true, {"KERNEL32.dll"}, false, false, "D3D11.DLL"});
    note("Z:\\data\\games\\1\\Risk.exe");
    CHECK(take() == "Risk.exe");
    WritePe(root / "game/Game-Shipping/Reporter.exe", {false, {"KERNEL32.dll"}});
    note("Z:\\data\\games\\1\\Game-Shipping\\Reporter.exe");
    CHECK(take().empty());
    WritePe(root / "game/Game-Win64-Shipping.exe", {false, {"KERNEL32.dll"}});
    note("Z:\\data\\games\\1\\Game-Win64-Shipping.exe");
    CHECK(take() == "Game-Win64-Shipping.exe");
    // Ren'Py 7.3 and earlier (Sakura Spirit): the top program starts lib/windows-i686/<game>.exe, which imports only its
    // Python. It is the game when a renpy folder sits two levels up.
    WritePe(root / "game/lib/windows-i686/Sakura Spirit.exe", {false, {"python27.dll", "KERNEL32.dll"}});
    note("Z:\\data\\games\\1\\lib\\windows-i686\\Sakura Spirit.exe");
    CHECK(take().empty());
    fs::create_directories(root / "game/renpy");
    note("Z:\\data\\games\\1\\lib\\windows-i686\\Sakura Spirit.exe");
    CHECK(take() == "lib/windows-i686/Sakura Spirit.exe");
    // Another program beside the renpy folder is a helper, not the game the top program starts.
    Touch(root / "game/lib/windows-i686/python27.dll");
    note("Z:\\data\\games\\1\\Reporter.exe");
    CHECK(take().empty());
    fs::remove_all(root / "game/renpy");
    // A title with [steam] shows the game in steamapps\common through links in the bottle: a program named there, in
    // any case and by any of the links' names, counts; with no link there, it doesn't.
    note("C:\\Program Files (x86)\\Steam\\steamapps\\common\\The Game\\bin\\Game.exe");
    CHECK(take().empty());
    const auto common = prefix / "drive_c/Program Files (x86)/Steam/steamapps/common";
    fs::create_directories(common);
    std::ofstream(common / ".pw-symlinks", std::ios::binary) << "1\t/data/games/1\nThe Game\t/data/games/1\n";
    note("C:\\Program Files (x86)\\Steam\\steamapps\\common\\The Game\\bin\\Game.exe");
    CHECK(take() == "bin/Game.exe");
    note("c:\\program files (x86)\\steam\\steamapps\\common\\the game\\bin\\Game.exe");
    CHECK(take() == "bin/Game.exe");
    note("C:\\Program Files (x86)\\Steam\\steamapps\\common\\1\\bin\\Game.exe");
    CHECK(take() == "bin/Game.exe");
    note("Z:\\data\\games\\1\\bin\\Game.exe");
    CHECK(take() == "bin/Game.exe");
    // Another folder there, or the library folder itself: nothing.
    note("C:\\Program Files (x86)\\Steam\\steamapps\\common\\Other\\bin\\Game.exe");
    CHECK(take().empty());
    note("C:\\Program Files (x86)\\Steam\\steamapps\\common\\The Game\\");
    CHECK(take().empty());
    fs::remove_all(prefix / "drive_c");
    // A program that can't be read keeps the note for a later start.
    { std::ofstream(root / "game/Broken.exe", std::ios::binary) << "x"; }
    note("Z:\\data\\games\\1\\Broken.exe");
    CHECK(take().empty() && fs::exists(prefix / ".pw-exec-refused"));
    fs::remove(prefix / ".pw-exec-refused");
    CHECK(!fs::exists(prefix / ".pw-exec-refused") && take().empty());
    note("Z:\\data\\games\\1\\Reporter.exe");
    CHECK(take().empty());
    note("Z:\\data\\games\\12\\bin\\Game.exe");
    CHECK(take().empty());
    note("Z:\\data\\games\\1\\..\\1\\bin\\Game.exe");
    CHECK(take().empty());
    note("C:\\data\\games\\1\\bin\\Game.exe");
    CHECK(take().empty());
    note("Z:\\data\\games\\1\\bin\\Missing.exe");
    CHECK(take().empty());
    std::ofstream(prefix / ".pw-exec-refused", std::ios::binary) << "something else\n";
    CHECK(take().empty() && !fs::exists(prefix / ".pw-exec-refused"));
    // The program the title starts, started again by itself (Path of Exile 2 uploading crash reports), in any spelling:
    // not a launcher's. Another program the game starts still is.
    const auto take_as = [&](const std::string& own) {
      return TakeRefusedGameProgram(prefix.string(), "/data/games/1", (root / "game").string(), own);
    };
    note("Z:\\data\\games\\1\\bin\\Game.exe");
    CHECK(take_as("bin/Game.exe").empty() && !fs::exists(prefix / ".pw-exec-refused"));
    note("Z:\\data\\games\\1\\bin\\Game.exe");
    CHECK(take_as(".\\BIN//./game.exe").empty());
    note("Z:\\data\\games\\1\\bin\\Game.exe");
    CHECK(take_as("Launcher.exe") == "bin/Game.exe");
  }

  // The player's words for what was found.
  CHECK(DetectedLabel("unity-il2cpp,d3d11,d3d12 graphics=dxvk") == "Unity \xC2\xB7 Direct3D 11");
  CHECK(DetectedLabel("d3d9 graphics=dxvk") == "Direct3D 9");
  CHECK(DetectedLabel("d3d12,d3d9,dxgi graphics=dxvk") == "Direct3D 12");
  CHECK(DetectedLabel("d3d11,d3d12,dxgi,vulkan graphics=dxvk") == "Direct3D 11 and 12");
  CHECK(DetectedLabel("godot,opengl,vulkan graphics=opengl") == "Godot \xC2\xB7 OpenGL");
  CHECK(DetectedLabel("unknown graphics=auto").empty() && DetectedLabel("").empty());

  {  // Signs that a game's program may sign in to Epic (#1451): Fallout Tactics' BOS.exe has none.
    const auto tactics = fresh();
    WritePe(tactics / "Fallout Tactics English/BOS.exe", {false, {"KERNEL32.dll", "ddraw.dll"}});
    WritePe(tactics / "Launcher.exe", {true, {"KERNEL32.dll"}});
    CHECK(!UsesEpicServices(tactics.string(), "Fallout Tactics English/BOS.exe"));
    // A program missing or unreadable counts as one that may: Epic's arguments stay.
    CHECK(UsesEpicServices(tactics.string(), "Fallout Tactics English/Missing.exe"));
    const auto with = [&](const std::string& bytes) {
      const auto game = fresh();
      WritePe(game / "Bin/Game.exe", {true, {"KERNEL32.dll", "d3d11.dll"}});
      std::ofstream(game / "Bin/Game.exe", std::ios::binary | std::ios::app) << bytes;
      return UsesEpicServices(game.string(), "Bin/Game.exe");
    };
    CHECK(with("-AUTH_PASSWORD=") && with("-EpicApp=") && with("EOSSDK-Win64-Shipping.dll"));
    CHECK(with(std::string("A\0U\0T\0H\0_\0P\0A\0S\0S\0W\0O\0R\0D\0", 26)));
    CHECK(with(std::string("e\0p\0i\0c\0a\0p\0p\0", 14)));
    CHECK(!with("AUTH_LOGIN epic games"));
    // The SDK's library anywhere in the folder, as Unreal and Unity keep it, but not past kEpicScanDepth folders.
    const auto unreal = fresh();
    WritePe(unreal / "Game/Binaries/Win64/Game-Win64-Shipping.exe", {true, {"KERNEL32.dll", "d3d12.dll"}});
    fs::create_directories(unreal / "Engine/Binaries/ThirdParty/EOSSDK/Win64");
    std::ofstream(unreal / "Engine/Binaries/ThirdParty/EOSSDK/Win64/EOSSDK-Win64-Shipping.dll") << "MZ";
    CHECK(UsesEpicServices(unreal.string(), "Game/Binaries/Win64/Game-Win64-Shipping.exe"));
    const auto deep = fresh();
    WritePe(deep / "Game.exe", {true, {"KERNEL32.dll", "d3d11.dll"}});
    fs::path folder = deep;
    for (int depth = 0; depth <= kEpicScanDepth; ++depth) folder /= "d";
    fs::create_directories(folder);
    std::ofstream(folder / "eossdk-win32-shipping.dll") << "MZ";
    CHECK(!UsesEpicServices(deep.string(), "Game.exe"));
    fs::rename(folder / "eossdk-win32-shipping.dll", folder.parent_path() / "eossdk-win32-shipping.dll");
    CHECK(UsesEpicServices(deep.string(), "Game.exe"));
  }

  fs::remove_all(base);
  std::puts("game probe tests passed");
}
