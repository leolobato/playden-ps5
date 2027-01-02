#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// What a Windows game's files say about how to start it on the console. Read only and
// bounded: symbolic links are never followed, folders are walked a few levels deep and at
// most kProbeScanBytes of a program are scanned.
struct GameProbe {
  std::string engine;  // "unity", "unreal", "source", "goldsrc", "gamemaker", "godot", "love", "nwjs", "sil",
                       // "idtech3", "hashlink", "xna", "java", "renpy", "monogame", "scummvm", or empty
  // NW.js: nw.dll's version ("0.94.0"), empty when its version resource carries none (2017 builds such as OMORI's)
  // and for node-webkit before NW.js 0.13 (no nw.dll). Logs and the settings sheet show it.
  std::string engine_version;
  bool x64 = false;     // the program is PE32+ (x64)
  bool console_program = false;  // a command-line program (Windows' console subsystem), not one with its own window
  bool il2cpp = false;  // Unity with GameAssembly.dll
  bool legacy_unity = false;  // Unity before 2017.2: the player is built into the program
  int unity_major = 0;  // for legacy_unity, the Unity version from the data folder (4, 5); 0 when unknown
  // Graphics libraries the program or its engine imports or names: "d3d8", "d3d9", "d3d10",
  // "d3d11", "dxgi", "d3d12", "opengl", "vulkan", "ddraw".
  std::set<std::string> apis;
  bool dotnet = false;      // a .NET program (needs Wine Mono, which only some kits carry)
  // The program's own import table names a graphics library (above, the libraries beside it count too). A mixed-mode
  // program (C++/CLI: Unreal 3's ENSLAVED.exe) is .NET and imports Direct3D itself; a .NET launcher imports only
  // mscoree.dll.
  bool imports_graphics = false;
  // An "xna" game that is MonoGame's WindowsDX build: it names XNA's parts, but draws with Direct3D 11 through SharpDX.
  bool monogame_directx = false;
  // "xna" only because FNA.dll sits beside the program, which names nothing of XNA itself: it may be the game or a .NET
  // launcher in front of it.
  bool xna_from_folder = false;
  bool steam_stub = false;  // SteamStub DRM: the entry point is in a ".bind" section
  bool steam_stub_supported = false;  // ...in a variant Playden unpacks (runtime/steam_stub.h)
  std::string steam_stub_detail;      // for logs: the variant, or why it is not unpacked
  // The program was wrapped in SteamStub and Playden unpacked it: the original it kept beside it (<program>.orig, from
  // UnpackSteamStubPrograms) starts in ".bind". Only for the details page's notices (#1418), which name what the game
  // came with.
  bool steam_stub_unpacked = false;
  // Steam CEG: the program carries Steam's DRM handshake (STEAM_DRM_IPC). Needs the 32-bit Steam CEG host
  // (steam-ceg.exe) to complete the binary on first launch and answer STEAM_DRM_IPC on every launch (#864).
  bool steam_ceg = false;
  // A writable section shared between processes whose pages the console can't map
  // (16 KB pages; GameMaker's runner has one, ".mydata").
  bool shared_section = false;
  bool anticheat = false;   // an EasyAntiCheat or BattlEye folder in the game (either of the two below)
  bool easy_anticheat = false;  // an EasyAntiCheat folder
  bool battleye = false;        // a BattlEye folder
  // For an Unreal game started through its root program (which starts the real one as a
  // child process, which the console cannot do): the program to start instead (the
  // *-Shipping.exe, or the one program in <Project>/Binaries/Win64), relative to the install
  // root, as spelled on disk.
  std::string unreal_program;
  // For a Unity game started through a program beside UnityPlayer.dll that isn't the player (no <stem>_Data folder:
  // SUPERHOT.exe in front of SH.exe), which starts the player as a child process: the one program there with a
  // <stem>_Data folder, relative to the install root, as spelled on disk.
  std::string unity_program;
  // For a Source game started through its 32-bit program (cstrike.exe) beside <stem>_win64.exe and a 64-bit engine
  // (bin/x64/engine.dll): since the Source SDK 2013 64-bit update the 32-bit program only starts the 64-bit one as a
  // child process, which the console cannot do. That program, relative to the install root, as spelled on disk (#791).
  std::string source_program;
  bool unreal5 = false;  // Unreal Engine 5 (its Shipping program names Nanite's settings)
  // An Unreal 5 project cooked with Shader Model 5's shaders and none of Shader Model 6's (UnrealShaderFormats). Direct3D
  // 11 draws with those, and so may Direct3D 12, but only if the project allows it: one that doesn't stops on -dx12
  // ("Unable to launch with RHI 'D3D12' since the project is not configured to support it": Drunken Goddess Reflux,
  // #1526), and one that does may leave Direct3D 11 out (Mark of the Deep plays on -dx12). The packages don't say which,
  // so the game picks. False when the packages can't tell.
  bool unreal_sm5_only = false;
  // A 32-bit program linked by Watcom, or loading a library of its folder that is (smackw32.dll): Watcom's runtime
  // reloads FS.
  bool watcom = false;
  // The program imports a Qt web view (Qt5WebKit, QtWebEngine): with nothing it draws itself, a launcher showing a
  // web page in front of the game (Aspyr's, which starts the game as a child process).
  bool web_view = false;
  // A Godot 4 project on the Compatibility renderer (OpenGL), read from its .pck (GodotRenderingMethod). False for
  // Forward+ and Mobile, and when the pack can't be read.
  bool godot_compatibility = false;
};

// The Direct3D shader formats an Unreal project was cooked for, "PCD3D_SM5" (Direct3D 11) and "PCD3D_SM6" (Direct3D 12),
// as its packages in paks (<Project>/Content/Paks, a host path) name them: each IoStore container's (.utoc) names and
// each .pak's index. Empty when they can't tell: no packages, a folder in paks or more than kUnrealScanPackages
// packages, an encrypted index or container, one without names (but global.utoc, which holds none), names taking more
// than kUnrealScanBytes in all, or a file that can't be read.
inline constexpr std::size_t kUnrealScanPackages = 64;
inline constexpr std::uint64_t kUnrealScanBytes = 256ull * 1024ull * 1024ull;
std::set<std::string> UnrealShaderFormats(const std::string& paks);

// rendering/renderer/rendering_method of the Godot 4 project in a standalone .pck: "gl_compatibility", "forward_plus"
// (also when the project leaves it unset) or "mobile". Empty when it can't be told: Godot 3's pack, an encrypted
// directory or project file, a pack split over files, a format this doesn't know or a file cut short.
std::string GodotRenderingMethod(const std::string& pck);

inline constexpr unsigned long long kProbeScanBytes = 256ull * 1024ull * 1024ull;
// At most this much of a library's resources is read for its version.
inline constexpr std::uint32_t kVersionScanBytes = 8u * 1024u * 1024u;

// executable is relative to install_root with '/' separators, as spelled on disk.
// read_packages false leaves an Unreal 5 game's packages unread (unreal_sm5_only stays false), for a caller that only
// sorts programs.
GameProbe ProbeGame(const std::string& install_root, const std::string& executable, bool read_packages = true);
// The Windows executables under install_root that carry Steam's CEG DRM handshake (STEAM_DRM_IPC), and the libraries
// such a program imports from its own folder that carry it in its place (Duke Nukem Forever's System/Engine.dll),
// relative to install_root with '/' separators: in walk order, each program's libraries after it, each file once.
// Bounded walk; skips symlinks and redistributable folders.
std::vector<std::string> FindSteamCegExecutables(const std::string& install_root);
// A program's path relative to the install root as LibrariesBesidePrograms keys it: lower case, '/' separators.
std::string ProgramLibrariesKey(std::string_view program);
// The libraries in each program's own folder, for programs relative to install_root ('/' or '\\' separated, folders
// as spelled on disk): ProgramLibrariesKey of the program -> the names of the .dll files beside it, lower case,
// without the extension. A program outside the game folder is left out, and a folder that can't be read gives none.
// Reads folder listings only.
std::map<std::string, std::vector<std::string>> LibrariesBesidePrograms(const std::string& install_root,
                                                                        const std::vector<std::string>& programs);
// Whether a Windows program is laid out the way Denuvo's protector leaves it: at least 4 of the section names it draws
// from and an entry point outside ".text", or sections without names that the program starts in, after the compiler's
// own, with its import and exception tables moved to new ones. Reads only the program's headers. path is a host path.
bool HasDenuvoLayout(const std::string& path);
// Which HasDenuvoLayout read a program: raised when it learns another layout, so what an earlier one missed is read again
// (RuntimeInstall::store_drm_rule).
inline constexpr unsigned kDenuvoLayoutRule = 2;
// The Windows programs under install_root that HasDenuvoLayout picks, walked like FindSteamCegExecutables. complete,
// when given, is false when the walk left programs unread (more than 64, or one that can't be read).
std::vector<std::string> FindDenuvoExecutables(const std::string& install_root, bool* complete = nullptr);

// Whether a game's program may sign in to Epic (Epic Online Services), so it should get the arguments Epic's launcher
// passes: the program names them (AUTH_PASSWORD, epicapp) or the SDK's library (EOSSDK-Win64-Shipping.dll), or the
// SDK's library is in the game folder (kEpicScanDepth folders deep). A walk longer than kEpicScanFolders folders, or
// a folder with more entries than are listed, counts as one, as does a program that can't be read or is larger than
// kProbeScanBytes: true keeps Epic's arguments. executable is relative to
// install_root, '/' separators.
inline constexpr int kEpicScanDepth = 8;
inline constexpr std::size_t kEpicScanFolders = 4096;
bool UsesEpicServices(const std::string& install_root, const std::string& executable);

// Whether a program itself draws with OpenGL and nothing else: of the graphics libraries, it imports only OpenGL's.
// Unlike GameProbe::apis, the libraries beside it don't count, so a launcher next to the game's DLLs is not one.
bool ProgramDrawsWithOpenGLOnly(const std::string& install_root, const std::string& executable);

// Whether a program loads PhysX through NVIDIA's loader, which finds the engine the PhysX System Software installs: it
// imports (directly or delay-loaded) PhysXLoader.dll, or a PhysX 2 SDK library that goes with it (PhysXExtensions.dll,
// NxCooking.dll, PhysXCooking.dll; a program may load the loader itself). executable is relative to install_root, '/'
// separators.
bool ProgramUsesPhysx(const std::string& install_root, const std::string& executable);

// The program a game's last run couldn't start, from the note the title's Wine leaves in the bottle: what a launcher
// without launcher mode asked for. Relative to host_root, as spelled in the note, when it's a program in the game's
// folder (console_root on the console, host_root as seen here) that draws or has an engine, so a crash reporter or an
// updater isn't taken for the game. The note names one run: this removes it. A title with [steam] shows the game in
// the bottle's steamapps\common through the links it wrote there (any of their names: the bottle is the game's own),
// so a program named there counts too. The program the title starts itself (own_program, relative to host_root) is not
// a launcher's next one: Path of Exile 2 starts itself again to upload crash reports and keeps running.
std::string TakeRefusedGameProgram(const std::string& prefix_dir, const std::string& console_root,
                                   const std::string& host_root, const std::string& own_program = {});

// The program that starts an Unreal game when executable (relative to install_root, '/' separators) is its root
// launcher, which only starts that one as a child process, which the console cannot do; relative to install_root,
// as spelled on disk. Empty for any other program. GameProbe::unreal_program, without reading the programs.
std::string UnrealGameProgram(const std::string& install_root, const std::string& executable);

// Whether executable sits beside an "engine" folder that isn't Unreal's (no UnrealLayout): a program Playden took for an
// Unreal launcher before DefaultsRevision 1 (Cyberpunk 2077's REDprelauncher.exe, #1163). Not for a *-Shipping.exe.
bool TakenForUnrealBefore(const std::string& install_root, const std::string& executable);

// The same for a Unity game: GameProbe::unity_program, without reading the programs.
std::string UnityGameProgram(const std::string& install_root, const std::string& executable);

// The same for a Source game: GameProbe::source_program, without reading the engine.
std::string SourceGameProgram(const std::string& install_root, const std::string& executable);

// UnrealGameProgram, else UnityGameProgram, else SourceGameProgram: the program to start in place of executable, or
// empty to keep it.
std::string GameProgramInstead(const std::string& install_root, const std::string& executable);

// Which of a game's programs and libraries import Microsoft's MFC library (mfc<version>*.dll, mfcm<version>*.dll,
// directly or delay-loaded, for Visual C++ 2005's MFC 8 to 2015-2022's MFC 14), which Wine doesn't provide: Playden
// installs Microsoft's own into the game's bottle. Every .exe and .dll of the game folder is read, kMfcScanDepth
// folders deep, at most kMfcScanPrograms of them (headers only) in at most kMfcScanFolders folders, without following
// links; the walk ends once every kind is found. The first program found per kind, relative to the root.
struct MfcImports {
  // By kind, "<architecture>-<version>": "x86-140" for a PE32 program importing mfc140u.dll, "x64-100" for a PE32+
  // one importing mfc100.dll.
  std::map<std::string, std::string> programs;
  std::size_t programs_read = 0;  // programs read
  std::size_t folders = 0;        // folders listed
  bool truncated = false;         // stopped at kMfcScanPrograms or kMfcScanFolders
};
// The MFC version a library name is ("mfc100u.dll", "MFCM140.dll" → "100", "140"), of those Playden installs; empty
// for any other.
std::string MfcLibraryVersion(const std::string& name);
inline constexpr int kMfcScanDepth = 6;
inline constexpr std::size_t kMfcScanPrograms = 4096;
inline constexpr std::size_t kMfcScanFolders = 4096;
MfcImports FindMfcImports(const std::string& install_root);

// How a game without a shipped recipe starts, from its probe.
struct GameDefaults {
  std::string graphics = "auto";  // auto, dxvk or opengl
  std::string arguments;          // recipe arguments; may hold "{resolution}"
  std::string resolution_arguments;
  std::string environment;  // "NAME=value;..." the engine needs, for the Environment variables setting
  std::string d3d12;        // the Direct3D 12 setting the game needs ("vkd3d-proton"), empty for the default
  std::string cpu;          // the 32-bit code setting the game needs ("translator"), empty for the default
  bool steam_ceg = false;   // Steam CEG: needs Online mode, the Steam library folder and steam-ceg.exe
  // The controls the engine needs, for the Controller and Controller layout settings; empty for Playden's default.
  std::string controller;
  std::string controller_layout;
  std::string refusal;  // non-empty: the console cannot run this program; a sentence for the player
  // The refusal comes from a broad detection (.NET, a shared section) that a run could get
  // past, so the player may "Try anyway"; graphics and arguments are still filled in.
  // Steam CEG (on a kit without helper_process), SteamStub forms Playden can't unpack, Direct3D 12 only (on a kit
  // without vkd3d-proton) and NW.js (on a kit without driver threads) are never soft.
  bool refusal_soft = false;
  std::string summary;  // e.g. "unity,d3d11 graphics=dxvk", for logs and the settings sheet
};
// What the installed kit's runtime can do beyond the baseline, as far as starting a game is concerned.
struct RuntimeAbilities {
  bool shared_sections = false;  // maps a shared section the console's pages can't hold as a private copy
  bool wine_mono = false;        // carries Wine Mono, so .NET programs start
  bool vkd3d_proton = false;     // carries vkd3d-proton, so Direct3D 12 programs draw
  bool driver_threads = false;      // hosted driver threads skip the game's thread attach, so NW.js gets past its start
  bool helper_process = false;      // starts a helper program beside the game ([helper]), needed for Steam online & CEG
  bool steam_library_path = false;  // maps the game into steamapps\common ([steam]), required for Steam CEG
};
GameDefaults DefaultsFor(const GameProbe& probe, const RuntimeAbilities& runtime = {});
// Which DefaultsFor an engine's games were set up with. Raise an engine's number when what DefaultsFor gives its games
// changes: their saved recipes then take the new defaults on the next Play or kit update, without a Recreate bottle.
// An engine not listed is 0. `engine` may be a GameDefaults::summary, whose first word is the engine.
int DefaultsRevision(std::string_view engine);
// Whether the program at `path` is a 32-bit one that runs Watcom's runtime (as ProbeGame's watcom), from its PE headers and
// those of the libraries it loads from its folder, without the rest of ProbeGame.
bool WatcomProgram(const std::string& path);
// Whether the program at `executable` (relative to install_root) is a GoldSrc engine's (Half-Life and the games built
// on it): it sits beside hw.dll and a valve folder, as ProbeGame's goldsrc.
bool GoldSrcProgram(const std::string& install_root, const std::string& executable);
// GoldSrc's controls (GameDefaults::controller_layout): its menus take only a mouse and the game no Xbox controller, so
// the DualSense plays it as a keyboard and mouse. The WASD and mouse layout matches GoldSrc's default keys; the
// touchpad's right half sends B, Counter-Strike's buy menu.
std::string GoldSrcControllerLayout();

// The player's words for a GameDefaults::summary: "Unity · Direct3D 11", "OpenGL"; empty
// when nothing was recognised.
std::string DetectedLabel(const std::string& summary);
// Whether a summary (GameDefaults::summary) lists `fact` among its facts, before " graphics=".
bool SummaryHasFact(std::string_view summary, std::string_view fact);
// The copy protection and anti-cheat a GameDefaults::summary names, for the player, in this order and joined with
// " · ": "Steam CEG", "SteamStub", "Easy Anti-Cheat", "BattlEye". A summary written before the two anti-cheats had
// their own facts names only "anticheat": "Easy Anti-Cheat or BattlEye". Empty when it names none.
std::string ProtectionLabel(std::string_view summary);

// The DLL overrides that make a game use the bottle's DXVK instead of Wine's Direct3D.
inline constexpr const char* kDxvkOverrides = "d3d8,d3d9,d3d10core,d3d11,dxgi=n";
// The Direct3D 12 setting set to vkd3d-proton adds these after the DXVK ones (vkd3d-proton needs DXVK's dxgi).
inline constexpr const char* kVkd3dProtonOverrides = "d3d12,d3d12core=n";
// The same when the list does not already load a dxgi of its own choice.
inline constexpr const char* kVkd3dProtonDxgiOverrides = "d3d12,d3d12core,dxgi=n";
// The DLL override an XNA game drawn with OpenGL gets in its profile, so FNA3D draws with OpenGL, not Wine's Direct3D 11.
inline constexpr const char* kXnaOpenGlOverrides = "d3d11=d";
// The DLL override AMD GPU Services = Runtime kit's puts in the profile: the runtime's built-in amd_ags_x64.dll before
// the game's own, which loads instead where the runtime has none.
inline constexpr const char* kAmdAgsBuiltinOverride = "amd_ags_x64=b,n";
// The DLL override Steam features = Online puts in the profile: Steam's overlay libraries stay out of the game. With the
// overlay loaded, a game that reads its pad through Steam Input no longer sees the pad through XInput, and the Steam
// host has no Steam Input controller to give it instead (Sonic Racing: CrossWorlds, compat #107).
inline constexpr const char* kSteamOverlayOffOverrides = "gameoverlayrenderer64,gameoverlayrenderer=d";

}  // namespace playden::runtime
