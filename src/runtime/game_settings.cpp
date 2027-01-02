#include "runtime/game_settings.h"

#include "runtime/game_probe.h"
#include "runtime/steam_host.h"
#include "runtime/artifact_hash.h"
#include "runtime/pe_architecture.h"

#include "homebrew/json.hpp"
#include "platform/managed_directory.h"
#include "steam/backend/app_info.h"
#include "steam/backend/json.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <type_traits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace playden::runtime {
namespace {

namespace json = homebrew::json;
namespace storage_json = steam::json;
using platform::DirectoryPolicy;
using platform::ManagedDirectory;

SettingDefinition Choice(std::string id, std::string label, std::string effect, std::string also_called,
                         SettingGroup group, std::vector<SettingChoice> choices, std::string playden_default,
                         int phase = 1, ApplyMode apply = ApplyMode::kNextLaunch) {
  SettingDefinition definition;
  definition.id = std::move(id);
  definition.label = std::move(label);
  definition.effect = std::move(effect);
  definition.also_called = std::move(also_called);
  definition.group = group;
  definition.phase = phase;
  definition.apply = apply;
  definition.choices = std::move(choices);
  definition.playden_default = std::move(playden_default);
  return definition;
}

SettingDefinition Text(std::string id, std::string label, std::string effect, std::string also_called,
                       SettingGroup group) {
  auto definition = Choice(std::move(id), std::move(label), std::move(effect), std::move(also_called), group, {}, "");
  definition.kind = SettingKind::kText;
  return definition;
}

std::vector<SettingDefinition> BuildCatalogue() {
  using G = SettingGroup;
  std::vector<SettingDefinition> list;
  // Game.
  // A new program or folder applies like other settings: applying them switches the prepared
  // title's program (RuntimeHost::RepublishSettings). The picker also lists the game folder's
  // programs, which set "program".
  list.push_back(Choice("launch_option", "Program", "Which program starts when you press Play.",
                        "Steam launch option", G::kGame, {}, "", 1));
  {
    // Not a row of its own: the Program picker sets it to a program from the game folder.
    auto program = Text("program", "Program file", "A program from the game folder instead of a launch option.",
                        "", G::kGame);
    list.push_back(std::move(program));
  }
  list.push_back(Choice("start_through_launcher", "Start through a launcher",
                        "Turn on if this program opens a launcher that starts the game.", "", G::kGame,
                        {{"off", "Off", ""}, {"on", "On", "Starts in launcher mode. Hold the touchpad in game to switch presets."}},
                        "off"));
  list.push_back(Choice("launcher_controller_preset", "Launcher controller preset",
                        "Used until the game starts. Then the game's own controller settings take over.", "", G::kGame,
                        {{"mouse", "Mouse", "Left stick moves the pointer; Cross clicks, Circle right-clicks, Options Enter."},
                         {"gamepad", "Gamepad", "Xbox controller layout; no stick moves the pointer."},
                         {"arrows", "Arrow keys", "D-pad sends the arrows; Cross Z, Circle X, Triangle C, Options Enter."}},
                        "mouse"));
  list.push_back(Text("extra_arguments", "Extra arguments", "Added after the arguments the game needs.",
                      "", G::kGame));
  // Online play: its own section after Game, so a player finds it.
  list.push_back(Choice("steam_features", "Steam features", "What answers the game when it calls Steam.",
                        "steam_api.dll · steam_api64.dll", G::kOnline,
                        {{"emulate", "Offline emulation", "Playden's Steam emulator answers the game."},
                         {"online", "Online (experimental)",
                          "Runs Steam's own client beside the game, signed in as you. Only for games you trust."},
                         {"game", "Game's own files",
                          "The game's Steam library, unchanged. Steam features and DLC are disabled."},
                         // runtime/steamworks.h kSteamClientFeature: for a game that checks its own Steam library file.
                         {"steamclient", "Offline emulation, game's library",
                          "The game's own Steam library, answered by Playden's Steam emulator."}},
                        "game", 1, ApplyMode::kGameClosed));
  // Online's handoff (runtime/online_session.h): read once and deleted by default, or kept so that a start from the
  // PS5 Home screen, without Playden, signs in too.
  list.push_back(Choice("steam_sign_in", "Steam sign-in",
                        "When the game gets your Steam sign-in. Kept, it stays on the console while this is on: any "
                        "program that can read the console's storage can use your Steam account.",
                        "", G::kOnline,
                        {{"play", "At each Play", "From Playden only. Started from the Home screen, it is offline."},
                         {"kept", "Kept for the Home screen", "Online from the Home screen too. Signing out removes it."}},
                        "play", 1, ApplyMode::kGameClosed));
  // What the Steam host does with a friend's invite while the game runs, as online-session.txt's invites= says. Ask and
  // Only show need a title that shows notifications (title-notify); without it both are Off.
  list.push_back(Choice("game_invites", "Game invites", "What happens when a friend invites you while you play.",
                        "", G::kOnline,
                        {{"ask", "Ask with L3 + R3",
                          "The PS5 shows the invite. Press both sticks in within 15 seconds to join. The game does not "
                          "see that press."},
                         {"join", "Join at once", "Every invite is accepted. It can pull you out of a match."},
                         {"show", "Only show",
                          "The PS5 shows the invite and the game is not told. Join later from the game page."},
                         {"off", "Off",
                          "Invites are ignored: no notification, and the game is not told. Friends can still join a "
                          "lobby you open."}},
                        "ask", 1, ApplyMode::kGameClosed));
  // An Epic game's program starts through epic-launch.exe (runtime/epic_launch.h), which adds Epic's sign-in arguments
  // (-AUTH_LOGIN, -AUTH_PASSWORD, -epicapp, -EpicPortal), or on its own without them (EpicSignInGiven). Automatic gives
  // them to Epic's own program, and to the game program Playden starts in place of a launcher (launch entry "game",
  // #1442) only when it may sign in to Epic: Fallout Tactics' BOS.exe stops at its own error with them (#1451). Shown only
  // for an Epic game (Simulation::game_settings_row_shown).
  {
    auto epic = Choice("epic_sign_in", "Epic sign-in", "Whether the game starts with the sign-in Epic's launcher gives it.",
                       "-AUTH_PASSWORD · -epicapp", G::kStore,
                       {{"auto", "Automatic",
                         "Epic's own program gets it. A game program Playden starts instead of a launcher gets it only "
                         "if it uses Epic's online services."},
                        {"on", "Given", "Starts with your Epic sign-in, as Epic's launcher would."},
                        {"off", "Not given",
                         "Starts the program on its own. For a game that stops at its start with Epic's arguments. Epic's "
                         "online features don't work."}},
                       "auto");
    epic.since = "0.13.0";
    list.push_back(std::move(epic));
  }
  // Playden's offline stand-in for Ubisoft Connect (the publisher pack, runtime/publisher_pack.h). Automatic serves the
  // games the pack lists, and those whose Steam page names Ubisoft Connect or Uplay (RuntimeInstall::store_publisher)
  // like On; On serves any game with Ubisoft Connect's loader through the pack's default title; Off
  // serves none. Shown only for a Steam game with the loader, or one the pack lists (Simulation::
  // game_settings_row_shown).
  {
    auto ubisoft = Choice("ubisoft_connect", "Ubisoft Connect",
                          "Whether the game starts with Playden's offline stand-in for Ubisoft Connect.", "Uplay",
                          G::kStore,
                          {{"auto", "Automatic", "On for the games Playden knows need it, and for those whose Steam page names Ubisoft Connect."},
                           {"on", "On",
                            "For a game that says Ubisoft Connect or Uplay isn't installed. No sign-in: online features "
                            "don't work."},
                           {"off", "Off", "The game's own files, as Steam installed them."}},
                          "auto", 1, ApplyMode::kGameClosed);
    ubisoft.since = "0.13.0";
    list.push_back(std::move(ubisoft));
  }
  // Playden's stand-in for the EA app (the EA pack). Automatic serves the games the pack lists (by Steam app ID or
  // by the content IDs in installerdata.xml), and those with EA's licence check (Core/Activation*.dll, which can't
  // start without it) through the pack's default title; On serves any game with EA's installer data through it; Off
  // serves none, a listed game included. Shown only for an EA game (Simulation::game_settings_row_shown).
  {
    auto ea = Choice("ea_app", "EA app", "Whether the game starts with Playden's stand-in for the EA app.", "Origin",
                     G::kStore,
                     {{"auto", "Automatic", "On for the games Playden knows need it, and for those that check their licence with the EA app."},
                      {"on", "On", "For a game that says the EA app isn't installed or running."},
                      {"off", "Off", "The game's own files, as they were installed."}},
                     "auto", 1, ApplyMode::kGameClosed);
    ea.since = "0.14.0";
    list.push_back(std::move(ea));
  }
  // Display.
  list.push_back(Choice("resolution", "Resolution", "Size of the game's screen. Higher is sharper and slower.",
                        "", G::kDisplay,
                        {{"1280x720", "1280×720", "Smoother frame rate in heavy scenes. Softer on a 4K TV."},
                         {"1920x1080", "1920×1080", "Full HD."},
                         {"2560x1440", "2560×1440", "Sharper image. May drop below 60 fps."},
                         {"3840x2160", "3840×2160", "The TV's own size. For light games; heavy ones run slowly."},
                         // After the widescreen sizes, so the default's neighbours stay the same.
                         {"1024x768", "1024×768", "For older games that expect a 4:3 screen.", "4:3 · for older games", "0.13.0"},
                         {"1152x864", "1152×864", "For older games that expect a 4:3 screen.", "4:3 · for older games", "0.13.0"},
                         {"1280x960", "1280×960", "For older games that expect a 4:3 screen.", "4:3 · for older games", "0.13.0"}},
                        "1920x1080"));
  list.push_back(Choice("refresh", "Refresh rate",
                        "How often the TV shows a new frame. Some older games run too fast at 120 Hz: if so, set it "
                        "back to 60 Hz.",
                        "", G::kDisplay,
                        {{"60", "60 Hz", "The TV refreshes 60 times a second."},
                         {"120", "120 Hz", "Needs a TV with 120 Hz and the PS5's 120 Hz output on."}},
                        "60"));
  // With a display-120hz runtime the display paces the cap ([display] frame_rate); otherwise DXVK does.
  list.push_back(Choice("frame_limit", "Frame limit", "Caps the frame rate for steadier motion and less heat.",
                        "dxgi.maxFrameRate · d3d9.maxFrameRate", G::kDisplay,
                        {{"off", "Off", "No cap."}, {"120", "120", ""}, {"60", "60", ""}, {"40", "40", ""},
                         {"30", "30", ""}},
                        "off", 2));
  // MihawkGen in the kit's libvulkan.prx ([display] framegen): the pictures between the game's frames are made up, and
  // the display (FIFO) paces them, so the game runs at the TV's rate divided by the factor.
  list.push_back(Choice("framegen", "Frame generation",
                        "Adds made-up pictures between the game's frames for smoother motion. The game responds about "
                        "one frame later.",
                        "", G::kDisplay,
                        {{"off", "Off", ""},
                         {"2", "2×", "The game runs at half the TV's rate: 30 fps shows as 60."},
                         {"3", "3×", "The game runs at a third of the TV's rate: 20 fps shows as 60."},
                         {"4", "4×", "The game runs at a quarter of the TV's rate: 15 fps shows as 60."}},
                        "off", 2));
  list.push_back(Choice("vsync", "VSync", "Waits for the TV before showing a frame. Stops tearing, adds some delay.",
                        "dxgi.syncInterval · d3d9.presentInterval", G::kDisplay,
                        {{"game", "Game default", "The game's own setting."},
                         {"on", "On", ""},
                         {"off", "Off", ""}},
                        "game", 2));
  list.push_back(Choice("performance_overlay", "Performance overlay", "Frame rate in the corner of the screen.",
                        "DXVK HUD", G::kDisplay,
                        {{"off", "Off", ""}, {"on", "On", "Shows frames per second."}}, "off"));
  list.push_back(Choice("overlay_detail", "Overlay detail", "What the performance overlay shows.", "dxvk.hud",
                        G::kDisplay,
                        {{"fps", "Frame rate", ""},
                         {"frametimes", "Frame rate and frame times", "Adds a graph of how long each frame took."},
                         {"full", "Everything", "Also memory, GPU load and the DXVK version."}},
                        "fps", 2));
  list.push_back(Choice("scaling", "Scaling", "How the game's screen fills the TV.", "",
                        G::kDisplay,
                        {{"fit", "Fit", "Keeps the shape; black bars if needed."},
                         {"integer", "Integer", "Whole-number steps; sharp pixels."},
                         {"stretch", "Stretch", "Fills the screen."}},
                        "fit"));
  list.push_back(Choice("window_view", "Window view", "Show only game windows, or the whole Windows desktop.",
                        "", G::kDisplay,
                        {{"window", "Game windows", ""}, {"desktop", "Entire desktop", ""}}, "window"));
  // Controls.
  list.push_back(Choice("controller", "Controller", "How the game sees your DualSense.", "", G::kControls,
                        {{"xinput", "Xbox controller", "For games with controller support."},
                         {"playstation", "PlayStation controller",
                          "For games that show PlayStation buttons. Games that only read Xbox controllers see none."},
                         {"keyboard", "Keyboard and mouse mapping", "Buttons send keys and mouse clicks."}},
                        "xinput"));
  {
    auto usb = Choice("usb_controllers", "USB controllers",
                      "Connect USB controllers and turn them on before starting the game. Restart after reconnecting. "
                      "Joysticks and other HID devices don’t reach games that only read Xbox controllers (XInput).",
                      "", G::kControls,
                      {{"off", "Off", "Leave USB controllers with the PS5."},
                       {"on", "On", "Read up to four compatible devices. PS5 pads and some third-party gamepads are skipped."}},
                      "off", 1, ApplyMode::kGameClosed);
    usb.since = "0.14.0";
    list.push_back(std::move(usb));
  }
  // What each DualSense input sends (runtime/controller_layout.h): the runtime kit's input-map lines joined by ';'.
  // While one is set and the runtime kit reads it, it replaces the preset, the buttons and the pointer stick; Touchpad
  // hold still swaps to its menu controls and back.
  {
    auto layout = Text("controller_layout", "Controller layout", "What each button and stick sends to the game.", "",
                       G::kControls);
    layout.since = "0.12.0";
    list.push_back(std::move(layout));
  }
  list.push_back(Choice("controller_preset", "Controller preset", "Ready-made button layout for this kind of game.",
                        "", G::kControls,
                        {{"none", "None", "Only the buttons set here."},
                         {"gamepad", "Gamepad", "Xbox controller layout; no stick moves the pointer."},
                         {"mouse", "Mouse", "Left stick moves the pointer; Cross clicks, Circle right-clicks, Options Enter."},
                         {"arrows", "Arrow keys", "D-pad sends the arrows; Cross Z, Circle X, Triangle C, Options Enter."}},
                        "none"));
  // A second preset for menus the controller can't use, a hold away; the [launcher] lines with chain = off.
  list.push_back(Choice("touchpad_hold", "Touchpad hold",
                        "Hold the touchpad for 2 seconds to swap controls, for menus.", "", G::kControls,
                        {{"off", "Off", "The touchpad works as the game's own button."},
                         {"mouse", "Switch to Mouse",
                          "Left stick moves the pointer; Cross clicks, Circle right-clicks, D-pad sends keyboard arrows, "
                          "Triangle Esc. Hold the touchpad again to go back."}},
                        "off"));
  // Touchpad hold › Switch to a template…: the layout the hold swaps to, copied from a template, and how the game sees
  // the controller meanwhile. With Touchpad hold on Switch to Mouse, a runtime kit that reads a [launcher] map plays
  // these instead of the Mouse lines; an older one plays Mouse.
  {
    auto held = Text("touchpad_hold_layout", "Touchpad hold layout", "What the controls swap to while the touchpad is held.",
                     "", G::kControls);
    held.since = "0.12.0";
    list.push_back(std::move(held));
    auto held_mode = Choice("touchpad_hold_controller", "Touchpad hold controller",
                            "How the game sees your DualSense while the touchpad is held.", "", G::kControls,
                            {{"xinput", "Xbox controller", ""}, {"playstation", "PlayStation controller", ""},
                             {"keyboard", "Keyboard and mouse mapping", ""}},
                            "keyboard");
    held_mode.since = "0.12.0";
    list.push_back(std::move(held_mode));
  }
  // Controls › Button mapping.
  static const std::map<std::string, std::string> button_names = {
      {"cross", "Cross"},   {"circle", "Circle"}, {"square", "Square"},   {"triangle", "Triangle"},
      {"l1", "L1"},         {"r1", "R1"},         {"l2", "L2"},           {"r2", "R2"},
      {"l3", "L3"},         {"r3", "R3"},         {"up", "D-pad up"},     {"down", "D-pad down"},
      {"left", "D-pad left"}, {"right", "D-pad right"}, {"options", "Options"}, {"create", "Create"},
      {"touchpad", "Touchpad"}};
  for (const auto& button : ProsperoButtons()) {
    auto definition = Text("button." + button, button_names.at(button), "Key or mouse button this button sends.",
                           "", G::kButtonMapping);
    list.push_back(std::move(definition));
  }
  // Controls › Controller tuning.
  list.push_back(Choice("pointer_stick", "Pointer stick", "Move the mouse pointer with a stick, for menus.",
                        "", G::kControllerTuning,
                        {{"none", "None", ""}, {"left_stick", "Left stick", ""}, {"right_stick", "Right stick", ""}},
                        "none"));
  list.push_back(Choice("pointer_speed", "Pointer speed", "How fast the pointer moves, in pixels per second.",
                        "", G::kControllerTuning,
                        {{"600", "600", ""}, {"900", "900", ""}, {"1200", "1200", ""}, {"1800", "1800", ""},
                         {"2400", "2400", ""}},
                        "1200"));
  list.push_back(Choice("rumble", "Rumble", "How strongly the controller vibrates.", "",
                        G::kControllerTuning,
                        {{"100", "Full", ""}, {"75", "75%", ""}, {"50", "50%", ""}, {"25", "25%", ""},
                         {"0", "Off", ""}},
                        "100", 4));
  // Sound.
  list.push_back(Choice("volume", "Volume", "How loud this game plays, without changing the console's volume.",
                        "", G::kSound,
                        {{"100", "100%", ""}, {"75", "75%", ""}, {"50", "50%", ""}, {"25", "25%", ""},
                         {"0", "Muted", ""}},
                        "100", 4));
  list.push_back(Choice("microphone", "Microphone", "Let this game hear the controller or headset microphone.", "",
                        G::kSound, {{"on", "On", ""}, {"off", "Off", "The game finds no microphone."}}, "on", 4));
  // Compatibility.
  // Shown only for a game whose program Playden refuses for a reason a run could get past.
  list.push_back(Choice("start_check", "Known problems", "What Playden does with a problem it found in the game's program.",
                        "", G::kCompatibility,
                        {{"stop", "Don't start", "Playden stops before a program it expects to fail."},
                         {"try", "Try anyway", "Prepares the game anyway. It may not start."}},
                        "stop", 1));
  // kstuff-ng's syscall dispatch ([debug] env PW_SYSCALL_DISPATCH=1, prospero-win 1053): copy protection that makes its
  // own system calls (Denuvo) closes the game without it, but it hooks every system call the game makes and costs
  // syscall-heavy games most of their frame rate (Cyberpunk 2077's benchmark: 9 fps with it, 35 without). Automatic
  // turns it on for a game whose Steam page names Denuvo, or an Epic game with a program laid out the way Denuvo leaves
  // it (RuntimeInstall::store_drm, ProfileTarget::denuvo).
  {
    auto dispatch = Choice("syscall_dispatch", "DRM system calls",
                           "Lets copy protection such as Denuvo Anti-Tamper make its own system calls. Slows other "
                           "games down a lot.",
                           "", G::kCompatibility,
                           {{"auto", "Automatic", "On for games whose Steam page names Denuvo, and Epic games with a Denuvo program."},
                            {"on", "On", "For a game whose copy protection, such as Denuvo, closes it at start."},
                            {"off", "Off", "Fastest. Games with Denuvo close at start."}},
                           "auto", 1, ApplyMode::kGameClosed);
    dispatch.since = "0.13.0";
    list.push_back(std::move(dispatch));
  }
  // Compatibility › Graphics.
  // "OpenGL worker thread" ([display] opengl_thread) was the PS5 OpenGL SDK's; Zink has none, so the row is gone.
  // Saved values for it are dropped when the record loads (RecordFromValue).
  list.push_back(Choice("graphics", "Graphics", "How Direct3D is drawn on the PS5 GPU.", "",
                        G::kGraphics,
                        {{"auto", "Automatic", ""}, {"gdi", "GDI", "2D only."}, {"dxvk", "DXVK", "Direct3D 9-11 on Vulkan."},
                         {"opengl", "OpenGL", ""}},
                        "auto"));
  list.push_back(Choice("d3d12", "Direct3D 12", "What draws a Direct3D 12 game.", "d3d12.dll · d3d12core.dll",
                        G::kGraphics,
                        {{"wine", "Wine", "Wine's own Direct3D 12."},
                         {"vkd3d-proton", "vkd3d-proton", "Direct3D 12 on Vulkan, as in Proton. Experimental."}},
                        "wine"));
  // The PS5's RADV has no PRT, so vkd3d-proton offers tiled resources tier 1 and stops at feature level 11_1; a game
  // that asks D3D12CreateDevice for more gets nothing (#118, #1297). The row is the level vkd3d-proton reports
  // (VKD3D_FEATURE_LEVEL in the bottle's Environment, RenderBottleEnvironment): each level above 11_1 claims the
  // features it needs whether the GPU has them or not.
  {
    auto level = Choice("d3d12_feature_level", "Reported feature level",
                        "The Direct3D 12 feature level vkd3d-proton tells the game. Above 11_1 it is faked: the PS5's GPU "
                        "lacks some features it claims. Raise it only if a game says your GPU isn't supported.",
                        "VKD3D_FEATURE_LEVEL", G::kGraphics,
                        {{"11_1", "11_1", "What the GPU really supports. Try it if a game draws wrong or crashes at 12_0."},
                         {"12_0", "12_0", "Fakes tiled resources tier 2. Most Unreal Engine 5 games need it to start."},
                         {"12_1", "12_1", "12_0 plus the features the GPU really has for 12_1."},
                         {"12_2", "12_2",
                          "Also fakes variable-rate shading, mesh shaders and sampler feedback. A game can start, then "
                          "crash later."}},
                        "12_0");
    level.since = "0.12.0";
    list.push_back(std::move(level));
  }
  // The PS5's driver can't share Direct3D 11 textures (no VK_KHR_external_memory_win32). A player that takes decoded
  // frames from another device's textures, as Unreal's does on Direct3D 11, then shows green or nothing (Drunken Goddess
  // Reflux, #1560). In system memory the decoder hands out plain frames (PW_MEDIA_NO_D3D11=1, prospero-win 0486). Wine
  // ignores the variable once vkd3d-proton's d3d12core.dll is loaded, and Unreal loads it while it looks for a renderer,
  // so the row takes Direct3D 12 to Wine with it.
  {
    auto video = Choice("video_decoding", "Video decoding", "Where the game gets the pictures of its videos. System memory leaves Direct3D 12 to Wine.",
                        "", G::kGraphics,
                        {{"kit", "Runtime default", ""},
                         {"memory", "System memory",
                          "For Direct3D 11 games with green or missing videos."}},
                        "kit");
    video.since = "0.15.0";
    list.push_back(std::move(video));
  }
  // RADV runs pixel shaders in wave64 on the PS5's GPU by default; some never finish there and the console freezes
  // (Stray). Wave32 ran the same as wave64 in every game tested, so it is the default. A saved "auto" (the earlier
  // Automatic choice) is dropped when the record loads (RecordFromValue).
  list.push_back(Choice("pixel_shader_waves", "Pixel shaders",
                        "How many pixels the GPU shades at once. Change it only if a game freezes or draws wrong.",
                        "RADV_PERFTEST=pswave32", G::kGraphics,
                        {{"wave32", "Wave32", "32 at a time. Works in every game tested so far."},
                         {"wave64", "Wave64",
                          "64 at a time, the older default. Freezes the console in some games: try it only if a game "
                          "draws wrong in Wave32."}},
                        "wave32"));
  list.push_back(Choice("frame_latency", "Frame latency", "How many frames can wait in the queue.",
                        "dxgi.maxFrameLatency · d3d9.maxFrameLatency", G::kGraphics,
                        {{"game", "Game default", ""}, {"1", "1", "Lowest delay."}, {"2", "2", ""}, {"3", "3", ""}},
                        "game", 2));
  list.push_back(Choice("reported_gpu", "Reported graphics card", "Which GPU maker the game is told it runs on.",
                        "dxgi.customVendorId", G::kGraphics,
                        {{"game", "DXVK default", ""}, {"amd", "AMD", ""}, {"nvidia", "NVIDIA", ""},
                         {"intel", "Intel", "An Arc A770."}},
                        "game", 2));
  // A game's own amd_ags_x64.dll asks AMD's Windows driver, which the PS5 doesn't have: RDR2 shows AMD's hardware
  // check box, UNCHARTED: Legacy of Thieves Collection says the GPU can't do Direct3D 12 (#1298). The runtime's
  // built-in (kit capability wine-amd-ags) answers from Vulkan as a recent driver would. Off by default, as in Proton:
  // a game that finds AMD's extensions may take paths it doesn't take without them.
  auto ags = Choice("amd_gpu_services", "AMD GPU Services",
                    "Which library answers when the game asks AMD's driver about the GPU.", "amd_ags_x64.dll",
                    G::kGraphics,
                    {{"game", "Game's own", "The library the game ships. It finds no AMD driver on the PS5."},
                     {"runtime", "Runtime kit's",
                      "Answers as a recent AMD driver would. Try it if a game says your AMD GPU or driver isn't "
                      "supported."}},
                    "game", 2);
  ags.since = "0.12.0";
  list.push_back(std::move(ags));
  list.push_back(Choice("reported_vram", "Reported video memory", "How much VRAM the game is told it has. Does not add memory.",
                        "dxgi.maxDeviceMemory · d3d9.maxAvailableMemory", G::kGraphics,
                        {{"game", "DXVK default", ""}, {"2048", "2 GB", ""}, {"4096", "4 GB", ""}}, "game", 2));
  // Compatibility › Steam.
  // Where Wine shows a Steam game ([steam] install_dir, kit capability steam-library-path). Moving a game that already
  // ran can break it, so a game keeps its own folder unless this Playden installed it: that install's record holds
  // "default.steam_library_path" = steam (kGameDefaultPrefix), which is the game's default, not a change.
  list.push_back(Choice("steam_library_path", "Steam library folder", "Where the game sees itself installed.",
                        "steamapps\\common", G::kSteam,
                        {{"steam", "Steam's folder",
                          "The game runs from C:\\Program Files (x86)\\Steam\\steamapps\\common\\<folder>, where Steam "
                          "installs it. Some games need this to find Steam."},
                         {"playden", "Playden's folder", "The game runs from its own folder on Z:, as before."}},
                        "playden", 1, ApplyMode::kGameClosed));
  // Online by default, as GameNative ships gbe_fork: games that check BLoggedOn() ("Steam is offline") get to their
  // online menus. Offline is for a game that waits on the network when it is told Steam is online.
  list.push_back(Choice("steam_network", "Steam network", "Whether the game is told Steam is online.",
                        "configs.main.ini · offline · disable_networking", G::kSteam,
                        {{"online", "Online",
                          "Steam is online. Lobbies and servers reach only other consoles or PCs running a Steam "
                          "emulator on the same network, not Steam players."},
                         {"offline", "Offline", "Steam is offline and the emulator stays off the network."}},
                        "online", 1, ApplyMode::kGameClosed));
  // A game with a Steam Input map gets it from the emulator, as Steam would give it. Some of those games read the
  // controller themselves too and stop once Steam Input reports one (Euro Truck Simulator 2), so Automatic leaves out a
  // map that would lose a stick or trigger.
  list.push_back(Choice("steam_input", "Steam Input", "Whether the game gets its Steam Input controller layout.",
                        "steam_settings/controller", G::kSteam,
                        {{"auto", "Automatic",
                          "The game's Steam Input layout, unless the game would lose controls with it."},
                         {"on", "Steam Input", "Always the game's Steam Input layout, even when a stick or trigger in it can't work."},
                         {"off", "Game's own", "No Steam Input: the game reads the controller itself, as an Xbox controller."}},
                        "auto", 1, ApplyMode::kGameClosed));
  // Compatibility › Windows.
  list.push_back(Choice("windows_version", "Windows version", "Which Windows the game is told it runs on.",
                        "winver · registry", G::kWindows,
                        {{"win10", "Windows 10", ""}, {"win81", "Windows 8.1", ""}, {"win7", "Windows 7", ""},
                         {"winxp", "Windows XP", ""}},
                        "win10", 3, ApplyMode::kGameClosed));
  list.push_back(Choice("text_scale", "Text scale", "Size of Windows text and dialogs. Shared by every game in the same bottle.",
                        "LogPixels · DPI", G::kWindows,
                        {{"96", "100%", ""}, {"120", "125%", ""}, {"144", "150%", ""}}, "96", 3, ApplyMode::kGameClosed));
  // Windows' user locale and system locale ([runtime] user_locale and system_locale, kit capability windows-locale).
  // Wine takes both once, at start, from the Unix locale (prospero-win Wine patch 1028), so they are not registry
  // values: Wine rewrites Control Panel\International from them. In Wine the user locale sets only the UI language;
  // the formats follow the system locale.
  list.push_back(Choice("locale", "Language and region",
                        "Language the game is told to use.", "user locale", G::kWindows,
                        {{"en-US", "English (United States)", ""}, {"en-GB", "English (United Kingdom)", ""},
                         {"de-DE", "German", ""}, {"fr-FR", "French", ""}, {"es-ES", "Spanish", ""},
                         {"it-IT", "Italian", ""}, {"pt-BR", "Portuguese (Brazil)", ""}, {"pl-PL", "Polish", ""},
                         {"ru-RU", "Russian", ""}, {"ja-JP", "Japanese", ""}, {"ko-KR", "Korean", ""},
                         {"zh-CN", "Chinese (Simplified)", ""}, {"zh-TW", "Chinese (Traditional)", ""}},
                        "en-US", 3, ApplyMode::kGameClosed));
  // The code page programs that are not Unicode use (#1025): one choice per code page, as Western European languages
  // all share 1252.
  list.push_back(Choice("system_locale", "System locale",
                        "How older games read text.", "Language for non-Unicode programs", G::kWindows,
                        {{"en-US", "English", "Code page 1252, as on most PCs."},
                         {"ja-JP", "Japanese", "Shift-JIS (932). For Japanese games that show garbled text or don't start."},
                         {"zh-CN", "Chinese (Simplified)", "GBK (936)."},
                         {"zh-TW", "Chinese (Traditional)", "Big5 (950)."},
                         {"ko-KR", "Korean", "Code page 949."},
                         {"ru-RU", "Russian", "Cyrillic (1251)."},
                         {"pl-PL", "Polish", "Central European (1250)."}},
                        "en-US", 3, ApplyMode::kGameClosed));
  list.push_back(Choice("cpu_topology", "CPU cores", "How many processor cores the game is told about.",
                        "WINE_CPU_TOPOLOGY", G::kWindows,
                        {{"kit", "Runtime default", ""}, {"4", "4 cores", "For games that fail with many cores."},
                         {"8", "8 cores", ""}},
                        "kit", 3, ApplyMode::kGameClosed));
  // A PS5 title's threads keep their CPU until they wait (SCHED_FIFO): once a game spins on all 13 of a title's CPUs,
  // the thread they wait for never runs and the game freezes (DEATHLOOP, #1571). On, they take turns and the game's own
  // thread priorities count ([runtime] thread_scheduling, prospero-win patch 0882). 15 other games ran the same with it
  // (2026-12-27), but a raised thread that never waits could now hold up the others, so it is off by default.
  {
    auto turns = Choice("thread_scheduling", "Thread turn-taking", "How the game's threads share the processor cores.",
                        "", G::kWindows,
                        {{"off", "Off", "A thread keeps its core until it has to wait."},
                         {"on", "On", "Threads take turns, as on Windows. For games that freeze, often while loading."}},
                        "off", 3, ApplyMode::kGameClosed);
    turns.since = "0.15.0";
    list.push_back(std::move(turns));
  }
  list.push_back(Choice("address_space", "Address space", "How much memory a 32-bit program can use.",
                        "WINE_LARGE_ADDRESS_AWARE", G::kWindows,
                        {{"kit", "Runtime default", "2 GB, unless the program asks for more."},
                         {"4gb", "4 GB", "For 32-bit games that run out of memory."}},
                        "kit", 3, ApplyMode::kGameClosed));
  // A 32-bit program runs on the console's processor; the translator is slower but keeps FS on the thread's TEB when
  // the program reloads it (Watcom's runtime does, and Fallout faulted at its start), so DefaultsFor picks it then.
  list.push_back(Choice("cpu", "32-bit code", "How a 32-bit program's code runs.", "", G::kWindows,
                        {{"native", "Native", "On the console's processor. Fastest."},
                         {"translator", "Translator", "Translated as it runs. Slower; for programs that crash on Native."}},
                        "native", 3, ApplyMode::kGameClosed));
  // A 64-bit game hosts nsiproxy, so it can list the console's network adapters; Off is for a game that hangs there.
  // A 32-bit game hosts none either way, so Off changes nothing for it; the row stays open because a game not prepared
  // yet has no architecture to tell.
  list.push_back(Choice("network_adapters", "Network adapters",
                        "Whether a 64-bit game can list the console's network adapters.", "",
                        G::kWindows,
                        {{"kit", "Runtime default", "The game can list them."},
                         {"off", "Off", "For 64-bit games that hang at start or lose the network with them listed."}},
                        "kit", 3, ApplyMode::kGameClosed));
  // Wine's fixes for faults beside a protected page (prospero-win 1033-1035, PW_SUBPAGE_FIXES=1 in [debug] env): a
  // write-watched write is run again only once its 16 KiB host page is writable, one step opens up to four host pages,
  // and an access another thread's protection change already allows runs again. Without them Red Dead Redemption 2
  // freezes in its Story intro, faulting about 170,000 times a second on one write. Off by default until more games
  // ran with them.
  {
    auto fixes = Choice("subpage_fixes", "Memory fault fixes",
                        "Newer handling of memory faults beside a protected page.", "", G::kWindows,
                        {{"off", "Off", ""},
                         {"on", "On",
                          "For games that freeze, often on a loading screen, while their sound keeps playing."}},
                        "off", 3, ApplyMode::kGameClosed);
    fixes.since = "0.12.0";
    list.push_back(std::move(fixes));
  }
  // Advanced.
  list.push_back(Choice("logging", "Logging", "How much detail goes into the game's log file.", "WINEDEBUG",
                        G::kAdvanced,
                        {{"normal", "Normal", "Errors and loaded modules."},
                         {"verbose", "Verbose", "Also warnings and exceptions, for one session; then Normal again."},
                         {"input", "Input", "Also keyboard, mouse and controller calls, for one session; then Normal again."}},
                        "normal"));
  {
    auto environment = Text("environment", "Environment variables",
                            std::string("Extra variables for the game, separated by ';', like WINE_CPU_TOPOLOGY=4:0,1,2,3. ") +
                                kEnvironmentNamesHint,
                            "", G::kAdvanced);
    environment.phase = 2;
    list.push_back(std::move(environment));
  }
  {
    auto folder = Text("program_folder", "Program folder",
                       "Folder the program starts in, inside the game folder; . is the game folder itself. Empty: the program's own folder.",
                       "", G::kAdvanced);
    list.push_back(std::move(folder));
  }
  list.push_back(Text("program_arguments", "Program arguments", "The program's own arguments, as Steam lists them.",
                      "", G::kAdvanced));
  list.push_back(Text("arguments", "Required arguments",
                      "Arguments the game needs, from its recipe. {resolution} adds the Resolution size.",
                      "", G::kAdvanced));
  list.push_back(Choice("architecture", "Program type", "Follows the program: 32-bit or 64-bit Windows.",
                        "", G::kAdvanced,
                        {{"pe32", "32-bit", ""}, {"pe64", "64-bit", ""}}, "pe32"));
  list.push_back(Text("dll_overrides", "Library overrides",
                      "Windows libraries the game loads from its own copy, from the recipe, DXVK and you.",
                      "WINEDLLOVERRIDES", G::kAdvanced));
  // Earlier builds kept only the player's additions here. Still read, never shown: the full
  // list above starts from them, and changing it replaces them.
  list.push_back(Text("library_overrides", "Added library overrides", "Library overrides added after the recipe's.",
                      "", G::kAdvanced));
  // Wine loads its own d3dcompiler and D3DX even when the game brings Microsoft's in its program's folder. Wine's
  // compiler is another implementation: its bytecode declares a pixel shader's outputs before its inputs, which DXVK
  // 2.6.2 mishandles with dual-source blending (Unigine Heaven's sky is bars), and it refuses compute shaders
  // (GravityMark on Direct3D 11). The libraries a game ships are the ones it was tested with, so the profile names the
  // ones found beside the program as native (GameLibraryOverrides).
  {
    auto libraries = Text("game_libraries", "Game's own libraries",
                          "Libraries from the program's folder that the game loads in place of Wine's, like "
                          "d3dcompiler_*,d3dx9_*. off: none.",
                          "", G::kAdvanced);
    libraries.playden_default = kGameLibrariesDefault;
    libraries.since = "0.15.0";
    list.push_back(std::move(libraries));
  }
  {
    auto registry = Text("registry_dll_overrides", "Library load order in the registry",
                         "Library overrides kept in the game's Windows registry, like name=n,b.",
                         "HKCU\\Software\\Wine\\DllOverrides", G::kAdvanced);
    registry.phase = 3;
    registry.apply = ApplyMode::kGameClosed;
    list.push_back(std::move(registry));
  }
  return list;
}

std::string TrimSpaces(std::string text) {
  while (!text.empty() && text.front() == ' ') text.erase(0, 1);
  while (!text.empty() && text.back() == ' ') text.pop_back();
  return text;
}

// The Environment variables with the one Pixel shaders sets, which wins over the player's own:
// - wave32: RADV_PERFTEST gets pswave32 (added to the player's value when there is one) and goes first, so the entry
//   limits never drop it; a RADV_PS5_PS_WAVE64 of the player's is left out.
// - wave64: RADV_PS5_PS_WAVE64=1 goes first; pswave32 is taken out of the player's RADV_PERFTEST, which stays where it
//   was (or is left out when nothing else is in it). A RADV_PERFTEST with "all" fails: it turns pswave32 on.
// - empty (the row is unavailable on this kit): the player's text, unchanged.
// driver_wave32: the title applies the driver's own default, wave32 ([runtime] version 2), so wave32 adds no pswave32;
// the player's RADV_PERFTEST stays as typed and a RADV_PS5_PS_WAVE64 of the player's is still left out.
// debug_env: the variables go to [debug] env lines, whose values are shorter than [environment]'s. Fails with a reason
// when RADV_PERFTEST with pswave32 no longer fits there: the game must not start without it.
// Options are read as PS5_Mesa's parse_debug_string (src/util/u_debug.c) reads them.
bool WithPixelShaderEnvironment(const std::string& entries, const std::string& waves, bool driver_wave32, bool debug_env,
                                std::string* out, std::string* reason) {
  if (waves != "wave32" && waves != "wave64") {
    *out = entries;
    return true;
  }
  const bool wave32 = waves == "wave32";
  std::string perftest;  // wave32: the player's RADV_PERFTEST options, pswave32 added
  bool listed = false;
  std::string rest;
  std::size_t start = 0;
  while (!entries.empty() && start <= entries.size()) {
    const auto end = std::min(entries.find(';', start), entries.size());
    const std::string entry = entries.substr(start, end - start);
    start = end + 1;
    const auto equals = entry.find('=');
    const auto name = TrimSpaces(equals == std::string::npos ? entry : entry.substr(0, equals));
    if (equals != std::string::npos && name == "RADV_PS5_PS_WAVE64") continue;
    if (equals != std::string::npos && name == "RADV_PERFTEST") {
      // Options split as RADV's parse_debug_string splits them: at commas, spaces and newlines. Written back with
      // commas.
      const auto item = entry.substr(equals + 1);
      std::string kept;
      std::size_t at = 0;
      while (at <= item.size()) {
        const auto separator = std::min(item.find_first_of(", \n", at), item.size());
        const auto option = item.substr(at, separator - at);
        at = separator + 1;
        if (option.empty()) continue;
        // parse_debug_string turns on every option for "all", and for any option that "all" starts with ("a", "al").
        if (!wave32 && std::string_view("all").substr(0, option.size()) == option) {
          if (reason)
            *reason = "RADV_PERFTEST=" + option +
                      " in Environment variables turns on wave32 pixel shaders. Remove it, or set Pixel shaders to "
                      "Wave32.";
          return false;
        }
        if (option == "pswave32") {
          if (!wave32 || listed) continue;
          listed = true;
        }
        kept += (kept.empty() ? "" : ",") + option;
      }
      if (wave32) perftest = kept;
      else if (!kept.empty()) rest += (rest.empty() ? "" : ";") + std::string("RADV_PERFTEST=") + kept;
      continue;
    }
    if (!TrimSpaces(entry).empty()) rest += (rest.empty() ? "" : ";") + entry;
  }
  std::string first;
  if (wave32 && driver_wave32) {
    if (!perftest.empty()) first = "RADV_PERFTEST=" + perftest;
  } else if (wave32) {
    if (!listed) perftest += (perftest.empty() ? "" : ",") + std::string("pswave32");
    if (debug_env ? !IsProsperoDebugEnvEntry("RADV_PERFTEST", perftest)
                  : !IsProsperoEnvironmentEntry("RADV_PERFTEST", perftest)) {
      if (reason)
        *reason = "RADV_PERFTEST in Environment variables is too long to add pswave32 for Pixel shaders. Shorten it.";
      return false;
    }
    first = "RADV_PERFTEST=" + perftest;
  } else {
    first = "RADV_PS5_PS_WAVE64=1";
  }
  *out = first.empty() ? rest : rest.empty() ? first : first + ";" + rest;
  return true;
}

constexpr const char* kVerboseWinedebug = "err+all,warn+all,fixme-all,+loaddll,+process,+seh";
// Raw Input, DirectInput, the winmm joystick API and the HID drivers the game hosts: what a game asks for and
// what it finds.
constexpr const char* kInputWinedebug =
    "err+all,warn+all,+loaddll,+process,+rawinput,+dinput,+winmm,+ntoskrnl,+plugplay,+hid,+hidclass";

std::string Backslashes(std::string text) {
  std::replace(text.begin(), text.end(), '/', '\\');
  return text;
}

bool HasControl(std::string_view text) {
  return std::any_of(text.begin(), text.end(), [](char value) {
    const auto byte = static_cast<unsigned char>(value);
    return byte < 0x20 || byte == 0x7f;
  });
}

std::string LowerAscii(std::string text) {
  for (auto& value : text)
    if (value >= 'A' && value <= 'Z') value = static_cast<char>(value - 'A' + 'a');
  return text;
}

void ReplaceAll(std::string* text, std::string_view from, std::string_view to) {
  for (auto at = text->find(from); at != std::string::npos; at = text->find(from, at + to.size()))
    text->replace(at, from.size(), to);
}

std::string CollapseSpaces(const std::string& text) {
  std::string out;
  bool quoted = false;
  for (const char value : text) {
    if (value == ' ' && !quoted && (out.empty() || out.back() == ' ')) continue;
    out.push_back(value);
    if (value == '"') quoted = !quoted;
  }
  while (!out.empty() && out.back() == ' ' && !quoted) out.pop_back();
  return out;
}

const LaunchEntry* FindEntry(const GameRecipe& recipe, std::string_view id) {
  for (const auto& entry : recipe.launch_entries)
    if (entry.id == id) return &entry;
  return nullptr;
}

// The launch entry that starts without a choice: the recipe's first. A recipe generated for a
// program the player chose lists it first; without that choice the next preparation drops it,
// so the default is the first of Steam's entries. A recipe with only the player's program keeps it.
std::string DefaultLaunchEntry(const GameRecipe& recipe) {
  for (const auto& entry : recipe.launch_entries)
    if (entry.id != kProgramEntryId) return entry.id;
  return recipe.launch_entries.empty() ? std::string() : recipe.launch_entries.front().id;
}

// A row that settings built by hand (older callers, tests) may leave out reads as unavailable.
const EffectiveValue& OptionalValue(const EffectiveSettings& settings, const char* id) {
  static const EffectiveValue missing = [] {
    EffectiveValue value;
    value.available = false;
    return value;
  }();
  const auto found = settings.values.find(id);
  return found == settings.values.end() ? missing : found->second;
}

// The Frame limit a software limiter applies (DXVK's maxFrameRate, vkd3d-proton's VKD3D_FRAME_RATE), or empty. That
// is every cap without a display-120hz runtime; with one, the display paces the cap ([display] frame_rate) and only 30
// at 120 Hz output, four vblanks a frame, is left to software. Never both: two pacers at one rate miss vblanks.
std::string SoftwareFrameLimit(const EffectiveSettings& settings) {
  const auto& limit = OptionalValue(settings, "frame_limit");
  if (!limit.available || limit.value == "off") return {};
  if (!settings.display_120hz) return limit.value;
  const auto& refresh = OptionalValue(settings, "refresh");
  return limit.value == "30" && refresh.available && refresh.value == "120" ? limit.value : std::string();
}

// Whether Frame limit owns the game's frame cap: a cap set on a display-120hz runtime. One pacer at a time, so a
// DXVK_FRAME_RATE or VKD3D_FRAME_RATE the player typed in Environment variables is then left out; with Off, or on an
// older runtime, they apply as before.
bool FrameLimitOwnsCap(const EffectiveSettings& settings) {
  const auto& limit = OptionalValue(settings, "frame_limit");
  return settings.display_120hz && limit.available && limit.value != "off";
}

// Whether frame generation applies: a display-framegen runtime, a game that presents through Vulkan (DXVK or Zink) and
// a factor chosen. Frame limit comes before the row in the catalogue, so this reads the value as chosen.
bool FramegenOn(const std::string& graphics, const KitCapabilities& kit,
                const std::map<std::string, EffectiveValue>& values) {
  const auto framegen = values.find("framegen");
  return kit.display_framegen && (graphics == "dxvk" || graphics == "opengl") && framegen != values.end() &&
         framegen->second.value != "off";
}

// Whether the recipe locks Direct3D 12 to vkd3d-proton (a Direct3D 12 game) and the player didn't unlock it.
bool RecipeNeedsVkd3dProton(const std::map<std::string, EffectiveValue>& values) {
  const auto d3d12 = values.find("d3d12");
  return d3d12 != values.end() && d3d12->second.locked && !d3d12->second.unlocked && d3d12->second.value == "vkd3d-proton";
}

// Whether Video decoding = System memory applies. Environment variables that name its variable win, and then leave
// Direct3D 12 alone. Direct3D 12 comes before the row in the catalogue, so this reads the value as chosen.
bool SystemMemoryVideo(const std::string& graphics, const KitCapabilities& kit,
                       const std::map<std::string, EffectiveValue>& values) {
  const auto video = values.find("video_decoding");
  const auto environment = values.find("environment");
  if (RecipeNeedsVkd3dProton(values)) return false;
  return kit.system_memory_video && graphics == "dxvk" && video != values.end() && video->second.value == "memory" &&
         (environment == values.end() || !EnvironmentSetsName(environment->second.value, "PW_MEDIA_NO_D3D11"));
}

std::string Unavailable(const SettingDefinition& definition, const std::string& graphics, const KitCapabilities& kit,
                        const std::map<std::string, EffectiveValue>& values) {
  const auto& id = definition.id;
  const bool dxvk = graphics == "dxvk";
  const bool display_graphics = dxvk || graphics == "opengl";
  // Frame generation's pictures fill every vblank, so it sets the game's pace and always waits for the TV.
  const bool framegen = FramegenOn(graphics, kit, values);
  if (id == "frame_limit" && framegen) return "Frame generation sets the frame rate.";
  if (id == "vsync" && framegen) return "Frame generation always waits for the TV.";
  if (id == "framegen") {
    if (!display_graphics) return "Only with DXVK or OpenGL.";
    if (kit.display_framegen_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.display_framegen) return "Needs a runtime kit with frame generation.";
  }
  // A display-120hz runtime paces the frame limit itself on every Vulkan path (DXVK, vkd3d-proton, Zink).
  if (id == "frame_limit" && kit.display_120hz) {
    if (!display_graphics) return "Only with DXVK or OpenGL.";
  } else if (id == "frame_limit" || id == "vsync" || id == "frame_latency" || id == "reported_vram" ||
             id == "reported_gpu") {
    // The older runtime's OpenGL has no cap at all; the kit's display paces one once the title is updated.
    if (id == "frame_limit" && !dxvk && graphics == "opengl" && kit.display_120hz_needs_update)
      return kAppliesAfterKitUpdate;
    if (!dxvk) return "Only available with DXVK.";
    if (!kit.dxvk_config) return "Needs a runtime kit that reads dxvk.conf.";
    // Checked on the console (results/20261005-dxvk-conf-probe): the cap works, DXVK applies
    // latency and VRAM, VSync off does not change the display's pacing.
    if (id == "vsync" && !kit.dxvk_present) return "The PS5 display always waits for the TV; VSync cannot be turned off yet.";
  }
  if (id == "steam_input") {
    const auto steam = values.find("steam_features");
    if (steam == values.end() || (steam->second.value != "emulate" && steam->second.value != "steamclient"))
      return "Only with Offline emulation.";
  }
  if ((id == "windows_version" || id == "text_scale") && !kit.registry)
    return "Needs a verified runtime kit with access to the game's bottle.";
  // A Zink kit's runtime (upstream prospero-win) reads MESA_, DXVK_, RADV_ and the like as [debug] env.
  // Pixel shaders is an environment variable for the driver, so it goes where Environment variables go.
  if ((id == "environment" || id == "pixel_shader_waves") && !kit.environment && !kit.opengl_zink)
    return "Needs a newer runtime kit that reads [environment].";
  if (id == "volume" && !kit.audio_volume) {
    if (kit.audio_volume_needs_update) return kAppliesAfterKitUpdate;
    return "Needs a newer runtime kit with per-game volume.";
  }
  if (id == "microphone" && !kit.audio_microphone) {
    if (kit.audio_microphone_needs_update) return kAppliesAfterKitUpdate;
    return "Needs a newer runtime kit with microphone support.";
  }
  // Rumble alone (input-rumble) or with the rest of controller tuning.
  if (id == "rumble" && !kit.input_tuning && !kit.input_rumble) {
    if (kit.input_rumble_needs_update) return kAppliesAfterKitUpdate;
    return "Needs a runtime kit with rumble control.";
  }
  if (id == "rumble") {
    const auto controller = values.find("controller");
    const std::string mode = controller == values.end() ? std::string() : controller->second.value;
    // The title scales the game's rumble the same way for both controllers.
    if (mode != "xinput" && mode != "playstation") return "Only with a controller.";
  }
  // Wine sets both locales from the Unix locale at start and only mirrors them into the registry, so the title sets
  // them ([runtime] user_locale and system_locale).
  if (id == "amd_gpu_services" && !kit.amd_ags)
    return kit.amd_ags_needs_update ? kAppliesAfterKitUpdate
                                    : "Needs a newer runtime kit with its own AMD GPU Services.";
  if ((id == "locale" || id == "system_locale") && !kit.windows_locale)
    return kit.windows_locale_needs_update ? kAppliesAfterKitUpdate
                                           : "Needs a newer runtime kit that sets the game's locale.";
  // The title publication carries only the two registry values it owns (Windows version, text scale).
  if (id == "registry_dll_overrides") return "Needs a newer runtime kit that lets Playden write more registry values.";
  // Wine reads WINE_CPU_TOPOLOGY from the [environment] section; [debug] env does not take WINE_ names.
  if (id == "cpu_topology" && !kit.environment) return "Needs a newer runtime kit that reads [environment].";
  if (id == "address_space") {
    if (kit.large_address_aware_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.large_address_aware) return "Needs a newer runtime kit that gives 32-bit games 4 GB.";
    if (const auto program = values.find("architecture"); program != values.end() && program->second.value == "pe64")
      return "Only for 32-bit programs.";
  }
  // [runtime] thread_scheduling is older than profile version 2 (kit 0.13), which every title that reads it has.
  if (id == "thread_scheduling") {
    if (kit.profile_version_2_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.profile_version_2) return "Needs a newer runtime kit.";
  }
  if (id == "subpage_fixes" && !kit.subpage_fixes)
    return kit.subpage_fixes_needs_update ? kAppliesAfterKitUpdate
                                          : "Needs a newer runtime kit with the memory fault fixes.";
  if (id == "usb_controllers" && !kit.usb_hid)
    return kit.usb_hid_needs_update ? kAppliesAfterKitUpdate : "Needs a newer runtime kit.";
  if (id == "syscall_dispatch" && !kit.syscall_dispatch)
    return kit.syscall_dispatch_needs_update ? kAppliesAfterKitUpdate : "Needs a newer runtime kit.";
  if (id == "network_adapters") {
    if (kit.nsiproxy_switch_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.nsiproxy_switch) return "Needs a newer runtime kit that can turn network adapters off.";
  }
  if (id == "cpu") {
    if (const auto program = values.find("architecture"); program != values.end() && program->second.value == "pe64")
      return "Only for 32-bit programs.";
    // [runtime] is read by titles of a runtime kit with profile version 2.
    if (kit.profile_version_2_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.profile_version_2) return "Needs a newer runtime kit.";
  }
  if (id == "start_through_launcher" || id == "launcher_controller_preset") {
    if (kit.launcher_mode_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.launcher_mode) return "Needs a runtime kit with launcher mode.";
    if (id == "launcher_controller_preset" && values.at("start_through_launcher").value != "on")
      return "Turn on Start through a launcher first.";
  }
  if (id == "controller_layout") {
    const auto layout = values.find("controller_layout");
    if (auto why = ControllerLayoutUnsupported(layout == values.end() ? std::string() : layout->second.value, kit);
        !why.empty())
      return why;
  }
  if (id == "touchpad_hold_layout" || id == "touchpad_hold_controller") {
    if (kit.launcher_map_needs_update || (kit.launcher_map && kit.touchpad_switch_needs_update)) return kAppliesAfterKitUpdate;
    if (!kit.launcher_map || !kit.touchpad_switch) return "Needs a newer runtime kit that switches to a layout with the touchpad.";
    if (const auto launcher = values.find("start_through_launcher");
        launcher != values.end() && launcher->second.available && launcher->second.value == "on")
      return "Start through a launcher already switches presets with the touchpad.";
  }
  if (id == "touchpad_hold") {
    if (kit.touchpad_switch_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.touchpad_switch) return "Needs a newer runtime kit that switches presets with the touchpad.";
    if (const auto launcher = values.find("start_through_launcher");
        launcher != values.end() && launcher->second.available && launcher->second.value == "on")
      return "Start through a launcher already switches presets with the touchpad.";
  }
  if (id == "performance_overlay" && graphics == "gdi") return "Only available with DXVK or OpenGL.";
  // DXVK's overlay is drawn by its Direct3D 9-11 presenter, not by vkd3d-proton's swapchain, so a Direct3D 12 game gets
  // the driver's counter, which is only the frame rate, from a runtime that has it. The Direct3D 12 row comes
  // later in the catalogue, so its value here is not checked yet: the same test it gets below.
  const auto d3d12 = values.find("d3d12");
  const bool vkd3d_proton = kit.vkd3d_proton && dxvk && d3d12 != values.end() && d3d12->second.value == "vkd3d-proton" &&
                            !SystemMemoryVideo(graphics, kit, values);
  // The runtime kit's overlay draws on every game that presents with Vulkan (DXVK, vkd3d-proton, Zink), at every level
  // and with frame generation; without it, a game whose title waits for the update gets it then.
  const bool kit_hud = kit.display_hud && display_graphics;
  const bool hud_waits = kit.display_hud_needs_update && display_graphics;
  if (id == "overlay_detail" && kit_hud) {
    const auto overlay = values.find("performance_overlay");
    if (overlay == values.end() || overlay->second.value != "on") return "Turn the performance overlay on first.";
    return {};
  }
  // With frame generation the overlay is its own counter (the game's frames and the pictures shown), on every path.
  if (id == "overlay_detail" && framegen)
    return hud_waits ? kAppliesAfterKitUpdate : "Frame generation shows its own counter.";
  if (id == "performance_overlay" && vkd3d_proton && !framegen && !kit_hud && !kit.display_fps_counter)
    return kit.display_fps_counter_needs_update || hud_waits ? kAppliesAfterKitUpdate : "Not shown for Direct3D 12 games.";
  if (id == "overlay_detail" && vkd3d_proton) {
    if (hud_waits) return kAppliesAfterKitUpdate;
    return kit.display_fps_counter ? "Direct3D 12 games show only the frame rate." : "Not shown for Direct3D 12 games.";
  }
  if (id == "overlay_detail") {
    if (!dxvk) return hud_waits ? kAppliesAfterKitUpdate : "Only available with DXVK.";
    if (!kit.dxvk_config) return "Needs a runtime kit that reads dxvk.conf.";
    const auto overlay = values.find("performance_overlay");
    if (overlay == values.end() || overlay->second.value != "on") return "Turn the performance overlay on first.";
  }
  if (id == "scaling" && dxvk) return "DXVK games always fit the screen and keep their shape.";
  // vkd3d-proton presents through DXVK's dxgi, which only the DXVK overrides load.
  if (id == "d3d12") {
    if (!kit.vkd3d_proton) return "Needs a runtime kit with vkd3d-proton.";
    if (!dxvk) return "Only available with DXVK.";
    if (SystemMemoryVideo(graphics, kit, values)) return "Video decoding = System memory uses Wine's Direct3D 12.";
  }
  if (id == "video_decoding") {
    if (!dxvk) return "Only available with DXVK.";
    if (RecipeNeedsVkd3dProton(values)) return "The recipe needs vkd3d-proton for Direct3D 12.";
    if (!kit.system_memory_video)
      return kit.system_memory_video_needs_update ? kAppliesAfterKitUpdate : "Needs a newer runtime kit.";
  }
  if (id == "d3d12_feature_level" && !vkd3d_proton) return "Needs Direct3D 12 = vkd3d-proton.";
  if (id == "refresh") {
    if (!display_graphics) return "Only with DXVK or OpenGL.";
    if (kit.display_120hz_needs_update) return kAppliesAfterKitUpdate;
    if (!kit.display_120hz) return "Needs a runtime kit with 120 Hz output.";
  }
  if (id == "pointer_speed") {
    const auto stick = values.find("pointer_stick");
    if (stick == values.end() || stick->second.value == "none") return "Choose a pointer stick first.";
  }
  if (id == "steam_sign_in" || id == "game_invites") {
    const auto steam = values.find("steam_features");
    if (steam == values.end() || steam->second.value != "online") return "Only with Steam features = Online.";
  }
  // Another store's game has no Steam folder: the sheet says so for it (Simulation), and the runtime shows only Steam
  // games there whatever the row says.
  if (id == "steam_library_path" && !kit.steam_library_path)
    return kit.steam_library_path_needs_update ? kAppliesAfterKitUpdate
                                               : "Needs a newer runtime kit that shows the game in Steam's folder.";
  if (id == "steam_network") {
    if (!OnlineSteamEnabled()) return "Needs online-steam in features.txt.";
    const auto steam = values.find("steam_features");
    if (steam == values.end() || (steam->second.value != "emulate" && steam->second.value != "steamclient"))
      return "Only with Steam features = Offline emulation.";
  }
  return {};
}
}  // namespace

const std::map<std::string, std::map<std::string, std::string>>& ControllerPresetInputs() {
  // Mirrors the [input] mode, mouse and mouse_speed of runtime/input/*.input (a host test compares them).
  static const std::map<std::string, std::map<std::string, std::string>> inputs = {
      {"arrows", {{"controller", "keyboard"}, {"pointer_stick", "none"}}},
      {"gamepad", {{"controller", "xinput"}, {"pointer_stick", "none"}}},
      {"mouse", {{"controller", "keyboard"}, {"pointer_stick", "left_stick"}, {"pointer_speed", "900"}}},
  };
  return inputs;
}

const std::map<std::string, std::map<std::string, std::string>>& ControllerPresetButtons() {
  // Mirrors the button lines of runtime/input/*.input (a host test compares them).
  static const std::map<std::string, std::map<std::string, std::string>> buttons = {
      {"arrows", {{"up", "up"}, {"down", "down"}, {"left", "left"}, {"right", "right"}, {"cross", "z"},
                  {"circle", "x"}, {"triangle", "c"}, {"square", "shift"}, {"options", "enter"}}},
      {"gamepad", {}},
      {"mouse", {{"cross", "mouse_left"}, {"circle", "mouse_right"}, {"square", "mouse_middle"}, {"r2", "mouse_left"},
                 {"l2", "mouse_right"}, {"options", "enter"}}},
  };
  return buttons;
}

const std::map<std::string, std::string>& TouchpadMenuButtons() {
  static const std::map<std::string, std::string> buttons = {
      {"cross", "mouse_left"}, {"circle", "mouse_right"}, {"square", "mouse_middle"}, {"r2", "mouse_left"},
      {"l2", "mouse_right"},   {"options", "enter"},      {"triangle", "escape"},     {"up", "up"},
      {"down", "down"},        {"left", "left"},          {"right", "right"}};
  return buttons;
}

const std::vector<std::string>& ProsperoButtons() {
  static const std::vector<std::string> buttons = {"cross", "circle", "square", "triangle", "l1",    "r1",
                                                   "l2",    "r2",     "l3",     "r3",       "up",    "down",
                                                   "left",  "right",  "options", "create",  "touchpad"};
  return buttons;
}

const std::vector<SettingDefinition>& SettingsCatalogue() {
  static const std::vector<SettingDefinition> catalogue = BuildCatalogue();
  return catalogue;
}

const SettingDefinition* FindSetting(std::string_view id) {
  for (const auto& definition : SettingsCatalogue())
    if (definition.id == id) return &definition;
  return nullptr;
}

// Rows this build no longer has (RetiredSetting), with the `since` they had: a recipe may still name one, and an older
// Playden still needs to know the row to read it.
// The dead zone, invert and wheel rows were never in a runtime kit: the controller layout (controller_layout) does
// their work.
constexpr std::pair<const char*, const char*> kRetiredSettings[] = {
    {"invert_stick", ""}, {"opengl_thread", ""}, {"stick_deadzone", ""}, {"trigger_deadzone", ""}, {"wheel_stick", ""}};

std::string SettingsSinceJson() {
  std::map<std::string, std::string> rows;
  for (const auto& definition : SettingsCatalogue()) rows[definition.id] = definition.since;
  for (const auto& [retired, since] : kRetiredSettings) rows.emplace(retired, since);
  std::string text = "{\n  \"format_version\": 1,\n  \"settings\": {";
  const char* separator = "\n";
  for (const auto& [id, since] : rows) {
    text += separator + std::string("    \"") + json::escape(id) + "\": \"" + json::escape(since) + "\"";
    separator = ",\n";
  }
  // Values added to a row after it shipped: a recipe that sets one needs that release too.
  std::map<std::string, std::map<std::string, std::string>> choices;
  for (const auto& definition : SettingsCatalogue())
    for (const auto& choice : definition.choices)
      if (!choice.since.empty()) choices[definition.id][choice.value] = choice.since;
  text += "\n  },\n  \"choices\": {";
  separator = "\n";
  for (const auto& [id, values] : choices) {
    text += separator + std::string("    \"") + json::escape(id) + "\": {";
    const char* inner = "\n";
    for (const auto& [value, since] : values) {
      text += inner + std::string("      \"") + json::escape(value) + "\": \"" + json::escape(since) + "\"";
      inner = ",\n";
    }
    text += "\n    }";
    separator = ",\n";
  }
  return text + "\n  }\n}\n";
}

bool SettingShown(const SettingDefinition& definition, const KitCapabilities& kit) {
  if ((definition.id == "start_through_launcher" || definition.id == "launcher_controller_preset") &&
      !kit.launcher_mode && !kit.launcher_mode_needs_update)
    return false;
  if (!OnlineSteamEnabled() &&
      (definition.id == "steam_sign_in" || definition.id == "game_invites" || definition.id == "steam_network"))
    return false;
  return definition.id.rfind("button.", 0) != 0 && definition.id != "program" && definition.id != "library_overrides";
}

namespace {
std::atomic<bool> online_steam_enabled{false};
}  // namespace

void SetOnlineSteamEnabled(bool enabled) { online_steam_enabled = enabled; }

bool OnlineSteamEnabled() { return online_steam_enabled; }

bool SettingChoiceOffered(std::string_view id, std::string_view value) {
  return id != "steam_features" || value != "online" || OnlineSteamEnabled();
}

bool ChoiceFollowsGame(std::string_view id, std::string_view value) { return id == "graphics" && value == "auto"; }

bool IsUnlockKey(std::string_view key) {
  const std::string_view prefix = kUnlockPrefix;
  if (key.size() <= prefix.size() || key.substr(0, prefix.size()) != prefix) return false;
  const auto* definition = FindSetting(key.substr(prefix.size()));
  return definition != nullptr;
}

bool IsGameDefaultKey(std::string_view key) {
  const std::string_view prefix = kGameDefaultPrefix;
  return key.size() > prefix.size() && key.substr(0, prefix.size()) == prefix &&
         key.substr(prefix.size()) == "steam_library_path";
}

std::map<std::string, std::string> GameDefaultOverrides(const std::map<std::string, std::string>& overrides) {
  std::map<std::string, std::string> defaults;
  for (const auto& [key, value] : overrides)
    if (IsGameDefaultKey(key)) defaults.emplace(key, value);
  return defaults;
}

bool HasPlayerOverrides(const std::map<std::string, std::string>& overrides) {
  return std::any_of(overrides.begin(), overrides.end(), [](const auto& entry) { return !IsGameDefaultKey(entry.first); });
}

std::map<std::string, std::string> PresetSettingsFromGame(const GameRecipe& recipe, const EffectiveSettings& settings,
                                                          PresetCapture capture) {
  const bool community = capture == PresetCapture::kSave && IsCommunityRecipeId(recipe.id);
  const auto controller = settings.values.find("controller_preset");
  const auto& inputs = ControllerPresetInputs();
  const auto own_inputs = controller != settings.values.end() && controller->second.source == ValueSource::kUser
                              ? inputs.find(ChosenValue(controller->second)) : inputs.end();
  std::map<std::string, std::string> kept;
  for (const auto& [id, value] : settings.values) {
    // A user-selected controller layout replaces lower-layer input rows with kPreset values.
    // They must move with the layout on Update, or the old preset's explicit inputs win again.
    const bool own_input = value.source == ValueSource::kPreset && own_inputs != inputs.end() && own_inputs->second.count(id);
    const bool chosen = value.source == ValueSource::kUser ||
                        own_input ||
                        (capture == PresetCapture::kSave && value.source == ValueSource::kPreset) ||
                        (community && value.source == ValueSource::kRecipe && id != "graphics");
    if (!chosen || value.locked || (!value.available && !value.waits_for_update)) continue;
    const auto& wanted = ChosenValue(value);
    if (ValidatePresetSetting(id, wanted, nullptr)) kept[id] = wanted;
  }
  return kept;
}

std::string SettingChoiceUnavailable(const EffectiveSettings& settings, std::string_view id, std::string_view value) {
  if (id == "steam_features") {
    if (value != "online" || settings.helper_process || settings.helper_process_needs_update) return {};
    return "Needs a runtime kit that runs Steam beside the game.";
  }
  if (id == "game_invites") {
    if ((value != "ask" && value != "show") || settings.title_notify || settings.title_notify_needs_update) return {};
    return "Needs a runtime kit that shows game invites.";
  }
  if (id == "controller") {
    if (value != "playstation" || settings.input_playstation || settings.input_playstation_needs_update) return {};
    return "Needs a runtime kit with the PlayStation controller.";
  }
  if (id != "frame_limit" || value == "off") return {};
  const bool high = value == "120" || value == "40";
  if (!settings.display_120hz && !settings.display_120hz_needs_update) {
    // Without a runtime that paces it, the cap is DXVK's maxFrameRate: 30 and 60 as before.
    return high ? "Needs a runtime kit with 120 Hz output." : std::string();
  }
  // A title not on the kit's runtime yet is checked against the choices it gets with it: 120 Hz output as saved.
  const auto refresh = settings.values.find("refresh");
  const bool at_120 = refresh != settings.values.end() &&
                      (refresh->second.available || refresh->second.waits_for_update) &&
                      ChosenValue(refresh->second) == "120";
  if (high && !at_120) return "Only with Refresh rate 120 Hz.";
  // 30 at 120 Hz takes four vblanks per frame, which the display cannot pace; DXVK's and vkd3d-proton's limiters can.
  if (value == "30" && at_120 && settings.graphics != "dxvk") return "At 120 Hz, only with DXVK.";
  return {};
}

bool SettingChoiceWaitsForUpdate(const EffectiveSettings& settings, std::string_view id, std::string_view value) {
  if (id == "steam_features") return value == "online" && settings.helper_process_needs_update;
  if (id == "controller") return value == "playstation" && settings.input_playstation_needs_update;
  if (id == "game_invites") return (value == "ask" || value == "show") && settings.title_notify_needs_update;
  if (id != "frame_limit" || value == "off" || !settings.display_120hz_needs_update) return false;
  // The older runtime's OpenGL has no cap; with DXVK it caps 60 and 30 now, and only the display paces 120 and 40.
  return settings.graphics != "dxvk" || value == "120" || value == "40";
}

std::string SettingChoiceExplanation(const EffectiveSettings& settings, std::string_view id, std::string_view value) {
  // The runtime kit's overlay shows more than DXVK's at each level, and the same on every graphics path.
  if (id == "overlay_detail" && settings.display_hud) {
    // One line each in the chooser: what a level adds, and what the overlay can't read yet.
    if (value == "frametimes") return "Adds the lowest, average and highest frame rate and a graph of each frame's time.";
    if (value == "full") return "Also resolution, CPU and memory use. Not yet: temperatures, clocks, GPU load, disk.";
  }
  const auto* definition = FindSetting(id);
  if (!definition) return {};
  for (const auto& choice : definition->choices)
    if (choice.value == value) return choice.explanation;
  return {};
}

bool ControllerLayoutInEffect(const EffectiveSettings& settings) {
  const auto& layout = OptionalValue(settings, "controller_layout");
  return layout.available && !layout.value.empty();
}

bool SetByControllerLayout(std::string_view id) {
  // Touchpad hold isn't one: the runtime swaps from a layout to its [launcher] lines and back.
  return id == "controller_preset" || id == "pointer_stick" || id == "pointer_speed" || id.substr(0, 7) == "button.";
}

// A name as the runtime's switch notice takes it ([launcher] label): letters, digits, spaces and hyphens, up to 31
// bytes. Anything else becomes a space; runs of spaces become one. Nothing left: the fallback.
std::string NoticeLabel(std::string_view name, const std::string& fallback) {
  std::string out;
  for (const char c : name) {
    const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
    if (allowed) out += c;
    else if (!out.empty() && out.back() != ' ') out += ' ';
  }
  if (out.size() > 31) out.resize(31);
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out.empty() ? fallback : out;
}

std::string HeldLayoutMode(std::string_view held_mode, std::string_view game_mode) {
  if (held_mode == "playstation" && game_mode != "playstation") return "xinput";
  return held_mode.empty() ? std::string("keyboard") : std::string(held_mode);
}

std::string ControllerLayoutNameKey(std::string_view mode, std::string_view canonical_layout) {
  return std::string(mode) + "\n" + std::string(canonical_layout);
}

std::string ControllerLayoutUnsupported(std::string_view text, const KitCapabilities& kit) {
  ControllerLayout layout;
  std::vector<std::string> needs;
  if (ParseControllerLayout(text, &layout, nullptr)) needs = ControllerLayoutCapabilities(layout);
  if (needs.empty()) needs.push_back(kKitInputMap);
  for (const auto& capability : needs) {
    if (capability == kKitInputMap) {
      if (kit.input_map) continue;
      if (kit.input_map_needs_update) return kAppliesAfterKitUpdate;
      return "Needs a newer runtime kit with controller layouts.";
    }
    return "Needs a newer runtime kit that reads " + capability + ".";
  }
  return {};
}

ControllerLayoutSeed SeedControllerLayout(const EffectiveSettings& settings) {
  ControllerLayoutSeed seed;
  const auto& controller = OptionalValue(settings, "controller");
  seed.mode = ChosenValue(controller);
  if (seed.mode.empty()) seed.mode = FindSetting("controller")->playden_default;
  // A layout in effect, or one that waits for the title's update, is the one to edit.
  const auto& row = OptionalValue(settings, "controller_layout");
  if (const auto& kept = ChosenValue(row); !kept.empty() && (row.available || row.waits_for_update) &&
                                           CanonicalControllerLayout(kept, &seed.text, nullptr))
    return seed;
  const auto value = [&](const char* id) { return ChosenValue(OptionalValue(settings, id)); };
  const bool keyboard = seed.mode == "keyboard";
  // A binding from a button row, or else from the controller preset: the preset file's lines come first and the
  // profile's button lines override them.
  const auto preset = ControllerPresetButtons().find(value("controller_preset"));
  const auto binding = [&](const std::string& button) -> std::optional<LayoutTarget> {
    std::string bound = value(("button." + button).c_str());
    if (bound.empty() && preset != ControllerPresetButtons().end()) {
      const auto found = preset->second.find(button);
      if (found != preset->second.end()) bound = found->second;
    }
    // An old none sends no key, and the button stays on the game's controller as an unbound one does.
    if (bound.empty() || LayoutTargetFromBinding(bound) == LayoutTarget{}) return std::nullopt;
    return LayoutTargetFromBinding(bound);
  };
  ControllerLayout layout;
  for (const auto input : LayoutInputs()) {
    auto& entry = layout[input];
    entry.set = true;
    if (LayoutInputKindOf(input) == LayoutInputKind::kStick) continue;
    const std::string name(LayoutInputName(input));
    // The old touchpad binding is either half's click.
    const auto bound = binding(input == LayoutInput::kTouchpadLeft || input == LayoutInput::kTouchpadRight
                                   ? std::string("touchpad") : name);
    // An unbound button (or an old none) reaches the game's controller, and keyboard mode has none.
    entry.target = bound ? *bound : keyboard ? LayoutTarget{} : LayoutDefaultTarget(input, seed.mode);
  }
  const auto& pointer = OptionalValue(settings, "pointer_stick");
  const std::string pointer_stick = pointer.available ? pointer.value : std::string("none");
  for (const auto input : {LayoutInput::kLeftStick, LayoutInput::kRightStick}) {
    auto& stick = layout[input].stick;
    if (pointer_stick == LayoutInputName(input)) {
      stick.mode = StickMode::kMouse;
      const auto& speed = OptionalValue(settings, "pointer_speed");
      if (speed.available && !speed.value.empty()) stick.speed = std::atoi(speed.value.c_str());
    } else {
      stick.mode = keyboard ? StickMode::kNone : LayoutDefaultStick(input);
    }
  }
  seed.text = SerializeControllerLayout(layout);
  return seed;
}

void SetControllerLayout(GameSettingsRecord* record, const std::string& text, const std::string& mode) {
  record->overrides["controller_layout"] = text;
  if (!mode.empty()) record->overrides["controller"] = mode;
}

void ResetControllerLayout(GameSettingsRecord* record, const GameRecipe& recipe, const SettingsPreset* preset) {
  const auto sets = [](const std::map<std::string, std::string>& values) {
    const auto found = values.find("controller_layout");
    return found != values.end() && !found->second.empty();
  };
  if (sets(recipe.defaults) || (preset && sets(preset->settings))) record->overrides["controller_layout"] = "";
  else record->overrides.erase("controller_layout");
}

namespace {

std::string EnvironmentNameUpper(std::string_view name) {
  std::string upper(name);
  for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return upper;
}

// The names the runtime's profile sections carry ([environment] and [debug] env, IsProsperoEnvironmentEntry and
// IsProsperoDebugEnvEntry), by name alone and without case: Wine and the drivers read these.
bool IsProfileEnvironmentName(std::string_view name) {
  const auto upper = EnvironmentNameUpper(name);
  const auto starts = [&](std::string_view prefix) { return upper.compare(0, prefix.size(), prefix) == 0; };
  for (const char* prefix : {"DXVK_", "MESA_", "RADV_", "SDL_", "VK_", "ZINK_", "GALLIUM_", "PW_"})
    if (starts(prefix)) return true;
  return upper == "WINE_CPU_TOPOLOGY" || upper == "WINE_LARGE_ADDRESS_AWARE" || upper == "WINE_PS5_PARK_FILES" ||
         upper == "WINE_PS5_CACHED_FILES";
}

// Windows' and Wine's own variables, which the bottle needs as they are.
bool IsReservedWindowsVariable(std::string_view name) {
  static constexpr std::string_view kReserved[] = {
      "ALLUSERSPROFILE", "APPDATA", "COMMONPROGRAMFILES", "COMMONPROGRAMW6432", "COMPUTERNAME", "COMSPEC",
      "DRIVERDATA", "HOMEDRIVE", "HOMEPATH", "LOCALAPPDATA", "NUMBER_OF_PROCESSORS", "OS", "PATH", "PATHEXT",
      "PROCESSOR_ARCHITECTURE", "PROCESSOR_IDENTIFIER", "PROCESSOR_LEVEL", "PROCESSOR_REVISION", "PROGRAMDATA",
      "PROGRAMFILES", "PROGRAMW6432", "PUBLIC", "SYSTEMDRIVE", "SYSTEMROOT", "TEMP", "TMP", "USERDOMAIN", "USERNAME",
      "USERPROFILE", "WINDIR"};
  const auto upper = EnvironmentNameUpper(name);
  for (const auto reserved : kReserved)
    if (upper == reserved) return true;
  return upper.compare(0, 4, "WINE") == 0 && !IsProfileEnvironmentName(upper);
}

bool IsWindowsEnvironmentName(std::string_view name) {
  if (name.empty() || name.size() >= 64 || (name.front() >= '0' && name.front() <= '9')) return false;
  for (const char c : name)
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
  return !IsProfileEnvironmentName(name) && !IsReservedWindowsVariable(name);
}

// Why Environment variables refuses an entry's name.
std::string EnvironmentRefusal(std::string_view name) {
  const auto upper = EnvironmentNameUpper(name);
  if (upper.compare(0, 4, "WINE") == 0 && !IsProfileEnvironmentName(upper))
    return std::string(name) + " can't be set: Wine reads its own variables before the game starts.";
  if (IsReservedWindowsVariable(name)) return std::string(name) + " is Windows' own variable, which the game's bottle needs.";
  return std::string(name) + " is not an allowed variable. " + kEnvironmentNamesHint;
}

}  // namespace

static bool ValidUsbSelection(std::string_view text) {
  if (text == "auto") return true;
  std::set<std::string> seen;
  for (;;) {
    const auto pair = text.substr(0, 9);
    if (pair.size() != 9 || pair[4] != ':' ||
        pair.substr(0, 4).find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos ||
        pair.substr(5).find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos ||
        !seen.insert(EnvironmentNameUpper(pair)).second || seen.size() > 4)
      return false;
    if (text.size() == 9) return true;
    if (text[9] != ',') return false;
    text.remove_prefix(10);
  }
}

bool ValidateSettingValue(const GameRecipe& recipe, std::string_view id, std::string_view value, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  const auto* definition = FindSetting(id);
  if (!definition) return fail("unknown setting");
  if (HasControl(value)) return fail("contains a control character");
  if (id == "launch_option") return FindEntry(recipe, value) ? true : fail("not a launch option of this game");
  if (definition->kind == SettingKind::kChoice) {
    // A saved Online is ignored, not applied, while online-steam is off.
    if (!SettingChoiceOffered(id, value)) return fail("needs online-steam in features.txt");
    for (const auto& choice : definition->choices)
      if (choice.value == value) return true;
    return fail("not one of the choices");
  }
  if (id == "extra_arguments" || id == "program_arguments" || id == "arguments") {
    // Up to what the newest titles take; BuildEffectiveSettings checks the game's own runtime kit.
    if (value.size() > kProsperoMaxLongArgumentBytes) return fail("too long");
    // Required arguments may name where the Resolution size goes; nothing else uses braces.
    std::string rest(value);
    if (id == "arguments") ReplaceAll(&rest, "{resolution}", "");
    if (rest.find_first_of("{}") != std::string::npos) return fail("braces are not allowed");
    if (!SplitProsperoArguments(value, nullptr)) return fail("unclosed quote or too many words");
    return true;
  }
  if (id == "program") {
    const auto relative = steam::RelativeGamePath(value);
    if (!relative || value.size() > 1024 || relative->size() < 5) return fail("not a program in the game folder");
    std::string suffix = relative->substr(relative->size() - 4);
    for (auto& c : suffix) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return suffix == ".exe" ? true : fail("not a Windows program (.exe)");
  }
  if (id == "program_folder") {
    if (value.empty()) return true;
    return value.size() <= 1024 && steam::RelativeGamePath(value, true) ? true : fail("not a folder in the game folder");
  }
  if (id == "environment") {
    if (value.empty()) return true;
    std::size_t count = 0;
    std::set<std::string> names;
    std::size_t start = 0;
    while (start <= value.size()) {
      const auto end = std::min(value.find(';', start), value.size());
      auto entry = value.substr(start, end - start);
      start = end + 1;
      while (!entry.empty() && entry.front() == ' ') entry.remove_prefix(1);
      while (!entry.empty() && entry.back() == ' ') entry.remove_suffix(1);
      if (entry.empty()) continue;
      const auto equals = entry.find('=');
      if (equals == std::string_view::npos) return fail("each entry needs NAME=value");
      auto name = entry.substr(0, equals);
      auto item = entry.substr(equals + 1);
      while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
      while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
      // DXVK_HUD and GALLIUM_HUD reach the game only with the runtime kit's overlay (RenderProsperoProfile).
      if (!IsProsperoEnvironmentEntry(name, item) && !IsProsperoDebugEnvEntry(name, item) &&
          !IsProsperoHudDebugEnvEntry(name, item) && !IsBottleEnvironmentEntry(name, item) &&
          !IsWindowsEnvironmentEntry(name, item))
        return fail(EnvironmentRefusal(name));
      if (EnvironmentNameUpper(name) == "PW_USB_HID" && (name != "PW_USB_HID" || !ValidUsbSelection(item)))
        return fail("Use PW_USB_HID=auto or up to four different VID:PID pairs separated by commas.");
      // Windows compares variable names without case.
      if (!names.insert(EnvironmentNameUpper(name)).second) return fail(std::string(name) + " appears twice");
      if (++count > kProsperoMaxEnvironmentEntries) return fail("at most 8 variables");
    }
    return true;
  }
  if (id == "library_overrides" || id == "dll_overrides" || id == "registry_dll_overrides") {
    if (value.empty()) return true;
    return IsProsperoDllOverrides(value) ? true : fail("not a list like name=n;other=n,b");
  }
  if (id == "game_libraries")
    return IsGameLibraryPatterns(value) ? true : fail("not off or a list of library names like d3dcompiler_*,d3dx9_43");
  if (id.substr(0, 7) == "button.") return IsProsperoBinding(value) ? true : fail("not a key, mouse button or none");
  if (id == "controller_layout" || id == "touchpad_hold_layout") return ParseControllerLayout(value, nullptr, reason);
  return fail("unknown setting");
}

std::vector<std::string> SplitDllOverrides(const std::string& list) {
  std::vector<std::string> entries;
  std::size_t start = 0;
  while (start <= list.size()) {
    const auto end = list.find(';', start);
    auto entry = list.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!entry.empty()) entries.push_back(std::move(entry));
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return entries;
}

bool UsesGeneratedLaunch(const GameRecipe& recipe) { return IsGeneratedRecipeId(recipe.id) || recipe.generated_launch; }

bool IsGraphicsDllOverride(const GameRecipe& recipe, const std::string& entry) {
  return UsesGeneratedLaunch(recipe) && entry == kDxvkOverrides;
}

bool EnvironmentSetsName(std::string_view entries, std::string_view name) {
  std::size_t start = 0;
  while (start <= entries.size()) {
    const auto end = std::min(entries.find(';', start), entries.size());
    auto entry = entries.substr(start, end - start);
    start = end + 1;
    const auto equals = entry.find('=');
    if (equals == std::string_view::npos) continue;
    auto key = entry.substr(0, equals);
    while (!key.empty() && key.front() == ' ') key.remove_prefix(1);
    while (!key.empty() && key.back() == ' ') key.remove_suffix(1);
    if (key == name) return true;
  }
  return false;
}

namespace {
// The value an Environment variables value gives the variable name, trimmed; the last entry wins, as in the bottle
// (RenderBottleEnvironment). Empty when no entry sets it.
std::string EnvironmentValueOf(std::string_view entries, std::string_view name) {
  std::string found;
  std::size_t start = 0;
  while (start <= entries.size()) {
    const auto end = std::min(entries.find(';', start), entries.size());
    auto entry = entries.substr(start, end - start);
    start = end + 1;
    const auto equals = entry.find('=');
    if (equals == std::string_view::npos) continue;
    auto key = entry.substr(0, equals), value = entry.substr(equals + 1);
    while (!key.empty() && key.front() == ' ') key.remove_prefix(1);
    while (!key.empty() && key.back() == ' ') key.remove_suffix(1);
    while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
    while (!value.empty() && value.back() == ' ') value.remove_suffix(1);
    if (key == name) found = std::string(value);
  }
  return found;
}
}  // namespace

namespace {
// Whether a DLL override list names the library (in any case, with or without ".dll" or a leading "*").
bool DllOverridesName(const std::string& list, std::string_view library) {
  for (const auto& entry : SplitDllOverrides(list)) {
    auto names = entry.substr(0, entry.find('='));
    for (auto& c : names) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    std::size_t start = 0;
    while (start <= names.size()) {
      const auto end = std::min(names.find(',', start), names.size());
      auto name = std::string_view(names).substr(start, end - start);
      if (!name.empty() && name.front() == '*') name.remove_prefix(1);
      if (name.size() > 4 && name.substr(name.size() - 4) == ".dll") name.remove_suffix(4);
      if (name == library) return true;
      start = end + 1;
    }
  }
  return false;
}
// Whether the profile adds kXnaOpenGlOverrides: an XNA game drawn with OpenGL.
bool XnaOnOpenGl(const GameRecipe& recipe, const std::string& graphics) {
  const auto engine = std::string_view(recipe.detected).substr(0, recipe.detected.find_first_of(", "));
  return engine == "xna" && graphics == "opengl";
}
}  // namespace

// Use the publication rules when checking a USB choice before saving it.
static bool ProfileEnvironment(const EffectiveSettings& settings, bool denuvo, bool owns_hud,
                               std::string& environment_entries, std::string& lines, std::string* reason) {
  const auto fail = [&](const std::string& why) {
    if (reason) *reason = why;
    return false;
  };
  const auto& environment = settings.values.at("environment");
  if (environment.available) {
    std::string why;
    if (!WithPixelShaderEnvironment(environment.value, settings.pixel_shader_waves, settings.profile_version == 2,
                                    settings.environment_as_debug_env, &environment_entries, &why))
      return fail(why);
  }
  const auto& usb = OptionalValue(settings, "usb_controllers");
  if (!usb.available) environment_entries = WithoutUsbHid(environment_entries);
  // Memory fault fixes On: PW_SUBPAGE_FIXES=1 first in [debug] env, so the entry cap never drops it. The row is
  // unavailable when Environment variables set the name, which then go as typed.
  const auto& subpage_fixes = OptionalValue(settings, "subpage_fixes");
  if (subpage_fixes.available && subpage_fixes.value == "on" && settings.debug_env_lines)
    environment_entries = "PW_SUBPAGE_FIXES=1" + (environment_entries.empty() ? std::string() : ";" + environment_entries);
  // Video decoding = System memory the same way.
  const auto& video = OptionalValue(settings, "video_decoding");
  if (video.available && video.value == "memory" && settings.debug_env_lines)
    environment_entries = "PW_MEDIA_NO_D3D11=1" + (environment_entries.empty() ? std::string() : ";" + environment_entries);
  // DRM system calls On, or Automatic for a game known to use Denuvo (ProfileTarget::denuvo): PW_SYSCALL_DISPATCH=1 first in [debug]
  // env the same way.
  const auto& syscall_dispatch = OptionalValue(settings, "syscall_dispatch");
  if (syscall_dispatch.available && settings.debug_env_lines &&
      (syscall_dispatch.value == "on" || (syscall_dispatch.value == "auto" && denuvo)))
    environment_entries = "PW_SYSCALL_DISPATCH=1" + (environment_entries.empty() ? std::string() : ";" + environment_entries);
  if (usb.available && usb.value == "on")
    environment_entries = "PW_USB_HID=auto" + (environment_entries.empty() ? std::string() : ";" + environment_entries);
  const bool uses_usb = EnvironmentSetsName(environment_entries, "PW_USB_HID");

  if (!environment_entries.empty() && settings.debug_env_lines) {
    // [debug] env = NAME=value, one line per variable; names the runtime does not take are left out, and so are
    // names that go to [environment] on a kit that reads it.

    std::size_t start = 0, count = 0;
    const auto& entries = environment_entries;
    while (start <= entries.size()) {
      const auto end = std::min(entries.find(';', start), entries.size());
      std::string entry = entries.substr(start, end - start);
      start = end + 1;
      const auto equals = entry.find('=');
      if (equals == std::string::npos) continue;
      std::string name = entry.substr(0, equals), item = entry.substr(equals + 1);
      while (!name.empty() && name.front() == ' ') name.erase(0, 1);
      while (!name.empty() && name.back() == ' ') name.pop_back();
      while (!item.empty() && item.front() == ' ') item.erase(0, 1);
      while (!item.empty() && item.back() == ' ') item.pop_back();
      if (!settings.environment_as_debug_env && IsProsperoEnvironmentEntry(name, item)) continue;
      if (name == "DXVK_FRAME_RATE" && FrameLimitOwnsCap(settings)) continue;
      // DXVK's and Mesa's own HUDs, for debugging: only where the runtime kit's overlay keeps show_fps false.
      const bool backend_hud = settings.display_hud && IsProsperoHudDebugEnvEntry(name, item);
      if (!IsProsperoDebugEnvEntry(name, item) && !backend_hud) continue;
      // The title refuses a profile that sets the driver's own variables while [display] sets them.
      if (owns_hud && (name.rfind("PW_FRAMEGEN", 0) == 0 || name == "PW_HUD"))
        continue;
      if (count == kProsperoMaxDebugEnvEntries) {
        if (uses_usb) return fail("USB controllers need a free debug environment entry. Remove an environment variable.");
        continue;
      }
      lines += "env = " + name + "=" + item + "\n";
      ++count;
    }
  }
  return true;
}

bool BuildEffectiveSettings(const GameRecipe& recipe, const SettingsPreset* preset,
                            const std::map<std::string, std::string>& overrides, const KitCapabilities& kit,
                            EffectiveSettings* settings, SettingsError* error) {
  const auto fail = [&](std::string id, std::string message) {
    if (error) *error = {std::move(id), std::move(message)};
    return false;
  };

  EffectiveSettings out;
  for (const auto& definition : SettingsCatalogue()) {
    EffectiveValue value;
    value.value = definition.id == "launch_option" ? DefaultLaunchEntry(recipe) : definition.playden_default;
    // The game's own default (kGameDefaultPrefix) is still Playden's: a recipe, a preset and the player win over it.
    if (const auto own = overrides.find(kGameDefaultPrefix + definition.id);
        own != overrides.end() && IsGameDefaultKey(own->first) && ValidateSettingValue(recipe, definition.id, own->second, nullptr))
      value.value = own->second;
    const auto layer = [&](const std::map<std::string, std::string>& source, ValueSource kind) {
      const auto found = source.find(definition.id);
      if (found == source.end()) return true;
      // Graphics = Automatic from a preset or the player is no choice: the value under it applies (the preset's, else
      // the recipe's), never an auto the title shell would draw with GDI (#1525).
      if (kind != ValueSource::kRecipe && ChoiceFollowsGame(definition.id, found->second)) return true;
      std::string reason;
      // A recipe's Online while online-steam is off is ignored, as a saved one is: the game keeps working.
      if (kind == ValueSource::kRecipe && !SettingChoiceOffered(definition.id, found->second)) return true;
      if (!ValidateSettingValue(recipe, definition.id, found->second, &reason)) return false;
      value.value = found->second;
      value.source = kind;
      return true;
    };
    if (!layer(recipe.defaults, ValueSource::kRecipe)) return fail(definition.id, "a default for this game is invalid");
    // Graphics comes from the recipe; only a recipe that locks it (Half-Life 2) keeps players from changing it.
    if (definition.id == "graphics") value.value = recipe.graphics, value.source = ValueSource::kRecipe;
    if (definition.id == "architecture") value.value = recipe.architecture, value.source = ValueSource::kRecipe;
    // A shipped recipe that says nothing about Steam features was proven with the game's own Steam
    // library, so that stays; one that names them (Half-Life 2, Final Fantasy XIII: emulation) is followed.
    value.locked = recipe.locked.count(definition.id) > 0;
    if (definition.id == "steam_features" && !IsGeneratedRecipeId(recipe.id) && !IsCommunityRecipeId(recipe.id) &&
        !recipe.defaults.count("steam_features"))
      value.value = "game", value.source = ValueSource::kRecipe, value.locked = true;
    // "Change anyway": the player's value wins over the recipe's lock; the row still says so.
    value.unlocked = value.locked && overrides.count(kUnlockPrefix + definition.id) > 0;
    if (value.locked && !value.unlocked) {
      value.reason = "Required by this game";
    } else {
      if (value.unlocked) value.reason = "Changed anyway: the game may not start.";
      if (preset && !layer(preset->settings, ValueSource::kPreset))
        return fail(definition.id, "preset value is invalid");
      // A player value that no longer validates (for example a launch entry the recipe
      // dropped) is ignored rather than blocking the launch.
      layer(overrides, ValueSource::kUser);
    }
    out.values[definition.id] = std::move(value);
  }
  // A layout only the recipe brings (GoldSrc's, #739) gives way, with the controller mode that came with it, to the
  // older control rows the player or a settings preset set above it (Half-Life's Button mapping and Pointer stick):
  // a layout in effect would turn them off. So does one this runtime kit can't read at all, which would leave keyboard
  // mode with nothing mapped. One that waits for the title's update stays (the controller rows below handle it).
  if (auto& layout = out.values["controller_layout"];
      !layout.value.empty() && layout.source == ValueSource::kRecipe && !(layout.locked && !layout.unlocked)) {
    const auto unsupported = ControllerLayoutUnsupported(layout.value, kit);
    bool older_rows = !unsupported.empty() && unsupported != kAppliesAfterKitUpdate;
    for (const auto& [id, row] : out.values)
      if (SetByControllerLayout(id) && row.source > ValueSource::kRecipe &&
          row.value != FindSetting(id)->playden_default)
        older_rows = true;
    if (older_rows) {
      layout.value = FindSetting("controller_layout")->playden_default;
      layout.source = ValueSource::kPlayden;
      if (auto& controller = out.values["controller"];
          controller.source == ValueSource::kRecipe && !(controller.locked && !controller.unlocked)) {
        controller.value = FindSetting("controller")->playden_default;
        controller.source = ValueSource::kPlayden;
      }
    }
  }
  out.graphics = out.values["graphics"].value;
  out.display_hud = kit.display_hud && (out.graphics == "dxvk" || out.graphics == "opengl");
  out.environment_as_debug_env = !kit.environment && kit.opengl_zink;
  out.debug_env_lines = kit.opengl_zink || kit.usb_hid;
  out.environment_section = kit.environment;
  out.profile_version = kit.profile_version_2 ? 2 : 1;
  out.long_profile = kit.launch_arguments_4096;
  out.display_120hz = kit.display_120hz;
  out.display_120hz_needs_update = kit.display_120hz_needs_update;
  out.input_playstation = kit.input_playstation;
  out.input_playstation_needs_update = kit.input_playstation_needs_update;
  out.title_notify = kit.title_notify;
  out.title_notify_needs_update = kit.title_notify_needs_update;
  out.helper_process = kit.helper_process;
  out.helper_process_needs_update = kit.helper_process_needs_update;
  out.helper_launcher_identity = kit.helper_launcher_identity;
  out.helper_launcher_identity_needs_update = kit.helper_launcher_identity_needs_update;
  out.launcher_chain_hops = kit.launcher_chain_hops ? recipe.launcher_chain_hops : 0;
  out.launcher_chain_hops_available = kit.launcher_chain_hops;
  out.launcher_after_available = kit.launcher_after;

  // A controller preset (runtime/input/<name>.input) brings its own mode, pointer stick and speed. Rows set less
  // deliberately than the preset show the preset's values, so the sheet tells the truth and Pointer speed can be tuned.
  {
    const auto& preset_row = out.values["controller_preset"];
    const auto found = ControllerPresetInputs().find(preset_row.value);
    if (found != ControllerPresetInputs().end()) {
      const auto source = std::min(preset_row.source, ValueSource::kPreset);
      for (const auto& [id, preset_value] : found->second) {
        auto& row = out.values[id];
        if (row.locked || row.source >= preset_row.source) continue;
        row.value = preset_value;
        row.source = source;
      }
    }
  }

  // The PlayStation controller needs a kit with it, and a title on that kit's runtime: an older runtime refuses the
  // profile's mode. Until then the controller preset's mode applies, or the Xbox controller, and a choice that waits
  // for the update is kept for it. This runs before the rows that depend on the controller (Rumble).
  {
    auto& value = out.values["controller"];
    std::string fallback = FindSetting("controller")->playden_default;
    // A row the recipe locks takes no preset's mode, as above.
    if (const auto preset = ControllerPresetInputs().find(out.values["controller_preset"].value);
        preset != ControllerPresetInputs().end() && !(value.locked && !value.unlocked))
      fallback = preset->second.at("controller");
    // A controller layout brings its mode. While the layout waits for the title's update the old rows play, so its
    // mode waits with it: WASD and mouse's keyboard mode would leave an Xbox controller game with neither. The old rows
    // keep the mode they had below the layer that set the layout (Playden's, the recipe's, the preset's, a controller
    // preset's).
    const auto& layout_row = out.values["controller_layout"];
    const bool layout_waiting = !layout_row.value.empty() && !(value.locked && !value.unlocked) &&
                                ControllerLayoutUnsupported(layout_row.value, kit) == kAppliesAfterKitUpdate;
    std::string before_layout = FindSetting("controller")->playden_default;
    if (layout_waiting) {
      ValueSource source = ValueSource::kPlayden;
      const auto below = [&](const std::map<std::string, std::string>& layer, const std::string& key, ValueSource kind) {
        const auto found = layer.find(key);
        if ((kind != ValueSource::kPlayden && kind >= layout_row.source) || found == layer.end() ||
            !ValidateSettingValue(recipe, "controller", found->second, nullptr))
          return;
        before_layout = found->second;
        source = kind;
      };
      below(overrides, kGameDefaultPrefix + std::string("controller"), ValueSource::kPlayden);
      below(recipe.defaults, "controller", ValueSource::kRecipe);
      if (preset) below(preset->settings, "controller", ValueSource::kPreset);
      const auto& preset_row = out.values["controller_preset"];
      if (const auto inputs = ControllerPresetInputs().find(preset_row.value);
          inputs != ControllerPresetInputs().end() && source < preset_row.source)
        before_layout = inputs->second.at("controller");
    }
    const bool layout_waits = layout_waiting && value.value != before_layout;
    if (auto reason = SettingChoiceUnavailable(out, "controller", value.value); !reason.empty()) {
      value.value = fallback;
      value.reason = std::move(reason);
    } else if (SettingChoiceWaitsForUpdate(out, "controller", value.value) || layout_waits) {
      value.after_update = value.value;
      // A mode the title can't take yet (the PlayStation controller) falls back as above.
      const bool before_plays = SettingChoiceUnavailable(out, "controller", before_layout).empty() &&
                                !SettingChoiceWaitsForUpdate(out, "controller", before_layout);
      value.value = layout_waits && before_plays ? before_layout : fallback;
      value.reason = kAppliesAfterKitUpdate;
      value.waits_for_update = true;
    }
  }

  // Availability depends on graphics, kit and other values; unavailable rows fall back to
  // the Playden default so a hidden setting never takes effect.
  for (const auto& definition : SettingsCatalogue()) {
    auto& value = out.values[definition.id];
    const auto reason = Unavailable(definition, out.graphics, kit, out.values);
    if (reason.empty()) continue;
    value.available = false;
    value.reason = reason;
    // A row the kit's runtime takes keeps the player's choice for the title's update; until then it is not applied.
    if (reason == kAppliesAfterKitUpdate) {
      value.waits_for_update = true;
      if (value.value != definition.playden_default) value.after_update = value.value;
    }
    value.value = definition.playden_default;
  }
  // A controller layout in effect sends every input itself: the preset, the buttons and the pointer stick don't apply,
  // and say so. Touchpad hold still swaps from it to the menu controls and back. A layout that waits for the title's update leaves them as they are until then.
  if (ControllerLayoutInEffect(out)) {
    for (const auto& definition : SettingsCatalogue()) {
      if (!SetByControllerLayout(definition.id)) continue;
      auto& value = out.values[definition.id];
      value.available = false;
      value.waits_for_update = false;
      value.after_update.clear();
      value.reason = kSetByControllerLayout;
      value.value = definition.playden_default;
    }
  }
  // Without online-steam the emulator stays off the network, as it did before the Steam network row.
  if (!OnlineSteamEnabled()) out.values["steam_network"].value = "offline";
  // A choice that needs other values (Frame limit 120 needs 120 Hz output) falls back to the default, and the row
  // says why. The refresh row comes after Frame limit in the catalogue, so this runs once every row is resolved.
  // A choice that waits for the title's update (Frame limit 120 on an older runtime) is kept for then, and the
  // default applies until the update.
  for (const char* id : {"frame_limit"}) {
    auto& value = out.values[id];
    const auto& fallback = FindSetting(id)->playden_default;
    if (!value.available) {
      if (value.after_update.empty()) continue;
      if (auto reason = SettingChoiceUnavailable(out, id, value.after_update); !reason.empty()) {
        value.after_update.clear();
        value.reason = std::move(reason);
      }
      continue;
    }
    if (auto reason = SettingChoiceUnavailable(out, id, value.value); !reason.empty()) {
      value.value = fallback;
      value.reason = std::move(reason);
    } else if (SettingChoiceWaitsForUpdate(out, id, value.value)) {
      value.after_update = value.value;
      value.value = fallback;
      value.reason = kAppliesAfterKitUpdate;
      value.waits_for_update = true;
    }
  }

  // Online runs Valve's client beside the game (the Steam host): on a title whose runtime kit can't, the game's default
  // applies and the row says why; a title still on an older runtime keeps the choice for its update.
  if (auto& value = out.values["steam_features"]; value.available && value.value == "online") {
    const auto own = recipe.defaults.find("steam_features");
    const std::string fallback = own != recipe.defaults.end() && own->second != "online"
                                     ? own->second : FindSetting("steam_features")->playden_default;
    if (auto reason = SettingChoiceUnavailable(out, "steam_features", value.value); !reason.empty()) {
      value.value = fallback;
      value.reason = std::move(reason);
    } else if (SettingChoiceWaitsForUpdate(out, "steam_features", value.value)) {
      value.after_update = value.value;
      value.value = fallback;
      value.reason = kAppliesAfterKitUpdate;
      value.waits_for_update = true;
    }
  }

  // Game invites Ask and Only show need a title that shows notifications. Without one both are Off, never Join at once
  // (an invite the player wasn't asked about would pull them out of a match), and the row says so; a title still on an
  // older runtime keeps the choice for its update.
  if (auto& value = out.values["game_invites"]; value.available) {
    const std::string fallback = "off";
    if (auto reason = SettingChoiceUnavailable(out, "game_invites", value.value); !reason.empty()) {
      value.value = fallback;
      value.reason = std::move(reason);
    } else if (SettingChoiceWaitsForUpdate(out, "game_invites", value.value)) {
      value.after_update = value.value;
      value.value = fallback;
      value.reason = kAppliesAfterKitUpdate;
      value.waits_for_update = true;
    }
  }

  // Pixel shaders: only where Environment variables can carry it; empty leaves the driver's default.
  if (const auto& waves = out.values["pixel_shader_waves"]; waves.available) out.pixel_shader_waves = waves.value;

  // The program: the chosen launch entry, or a program the player picked in the game folder.
  // The player's folder and arguments apply to either.
  std::optional<LaunchEntry> launch;
  auto& launch_row = out.values["launch_option"];
  if (const auto* entry = FindEntry(recipe, launch_row.value)) launch = *entry;
  auto& architecture_row = out.values["architecture"];
  const auto& program = out.values["program"];
  const auto same_program = [](const LaunchEntry& a, const LaunchEntry& b) {
    const auto left = steam::RelativeGamePath(a.executable);
    const auto right = steam::RelativeGamePath(b.executable);
    return left && right && LowerAscii(*left) == LowerAscii(*right);
  };
  if (!program.value.empty()) {
    const auto same = [&](const LaunchEntry& entry) {
      const auto listed = steam::RelativeGamePath(entry.executable);
      return listed && LowerAscii(*listed) == LowerAscii(*steam::RelativeGamePath(program.value));
    };
    // A recipe generated for this program already knows its architecture from the file.
    const LaunchEntry* listed = nullptr;
    for (const auto& entry : recipe.launch_entries)
      if (entry.id == kProgramEntryId && same(entry)) listed = &entry;
    if (listed) {
      launch = *listed;
    } else {
      LaunchEntry entry;
      entry.id = kProgramEntryId;
      entry.executable = *steam::RelativeGamePath(program.value);
      const auto slash = entry.executable.rfind('/');
      entry.label = slash == std::string::npos ? entry.executable : entry.executable.substr(slash + 1);
      launch = std::move(entry);
    }
    launch_row.value = kProgramEntryId;
    launch_row.source = program.source;
    if (listed) architecture_row.value = recipe.architecture, architecture_row.source = ValueSource::kRecipe;
  } else if (architecture_row.source == ValueSource::kUser) {
    // The architecture follows the program; without a program of the player's it is the recipe's.
    architecture_row.value = recipe.architecture;
    architecture_row.source = ValueSource::kRecipe;
  }
  // The publisher's own program picked by hand, or saved as another launch option for it (before the pack named it),
  // still gets the arguments the publisher pack starts it with (Ubisoft Connect's -upc_session_id): without them its
  // SDK starts its launcher. An entry with arguments of its own keeps them.
  if (launch && launch->id != kPublisherEntryId && launch->arguments.empty())
    for (const auto& entry : recipe.launch_entries)
      if (entry.id == kPublisherEntryId && same_program(entry, *launch)) {
        launch->arguments = entry.arguments;
        break;
      }
  out.architecture = architecture_row.value;
  auto& folder = out.values["program_folder"];
  auto& own_arguments = out.values["program_arguments"];
  if (launch) {
    if (folder.source == ValueSource::kUser) {
      // "." is the game folder itself; empty is the program's own folder.
      const auto relative = steam::RelativeGamePath(folder.value, true);
      launch->working_directory = !relative || *relative == "." ? std::string() : *relative;
      launch->in_install_root = relative && *relative == "." && !folder.value.empty();
    } else {
      folder.value = launch->working_directory.empty() && launch->in_install_root ? "." : launch->working_directory;
      folder.source = folder.value.empty() ? ValueSource::kPlayden : ValueSource::kRecipe;
    }
    if (own_arguments.source == ValueSource::kUser) {
      launch->arguments = own_arguments.value;
    } else {
      own_arguments.value = launch->arguments;
      own_arguments.source = launch->arguments.empty() ? ValueSource::kPlayden : ValueSource::kRecipe;
    }
    out.launch_storage = std::make_shared<const LaunchEntry>(std::move(*launch));
    out.launch = out.launch_storage.get();
  } else if (!launch_row.value.empty()) {
    return fail("launch_option", "launch option not found");
  }

  // Required arguments: the recipe's, unless the player changed them.
  auto& required = out.values["arguments"];
  if (required.source != ValueSource::kUser) {
    required.value = recipe.arguments;
    required.source = recipe.arguments.empty() ? ValueSource::kPlayden : ValueSource::kRecipe;
  }
  // The row shows what the game is started with, so these swaps rewrite the recipe's value itself.
  // A Godot 4 project on Forward+ or Mobile told to use opengl3 runs on the Compatibility renderer instead, which
  // didn't open its window under Mesa's WGL/Zink on the PS5 (Slay the Spire 2); its Vulkan renderer runs on RADV
  // directly, at full rate. Generated recipes for Godot ask for opengl3; on a Zink kit they get Vulkan instead, also
  // in arguments the player typed. A project on the Compatibility renderer keeps opengl3: Vulkan makes Godot use
  // Forward+, and the game quits at once (MONOMOON, #1328). A player's Extra arguments still come last and win.
  if (kit.opengl_zink && recipe.detected.rfind("godot", 0) == 0 &&
      !SummaryHasFact(recipe.detected, "godot-compatibility"))
    ReplaceAll(&required.value, "--rendering-driver opengl3", "--rendering-driver vulkan");
  // Generated recipes ask Unity and Unreal for Direct3D 11, which DXVK draws. With Direct3D 12 on vkd3d-proton they
  // ask for Direct3D 12 instead (CULTIC stays black on 11). Arguments the player typed are left as they are.
  if (UsesGeneratedLaunch(recipe) && required.source != ValueSource::kUser &&
      out.values["d3d12"].value == "vkd3d-proton") {
    ReplaceAll(&required.value, "-force-d3d11", "-force-d3d12");
    ReplaceAll(&required.value, "-dx11", "-dx12");
  }
  std::string arguments = required.value;
  std::string resolution_arguments = recipe.resolution_arguments;
  const auto& resolution = out.values["resolution"].value;
  const auto x = resolution.find('x');
  ReplaceAll(&resolution_arguments, "{w}", resolution.substr(0, x));
  ReplaceAll(&resolution_arguments, "{h}", x == std::string::npos ? "" : resolution.substr(x + 1));
  ReplaceAll(&arguments, "{resolution}", resolution_arguments);
  std::string launch_arguments = out.launch ? out.launch->arguments : std::string();
  // A generated recipe picks the graphics API in Required arguments; a Steam launch option that picks one too is
  // dropped from it, or the engine stops: Severed Steel's "-noraytracing -d3d12" next to "-dx11" ends in "-d3d12,
  // -d3d11, -vulkan, and -opengl are mutually exclusive". Required arguments stay the one place to change it.
  if (UsesGeneratedLaunch(recipe) && !launch_arguments.empty()) {
    static const std::vector<std::vector<std::string>> api_words = {
        {"-d3d11", "-dx11", "-d3d12", "-dx12", "-d3d10", "-dx10", "-vulkan", "-opengl", "-opengl4"},
        {"-force-d3d9", "-force-d3d11", "-force-d3d12", "-force-vulkan", "-force-glcore", "-force-gles",
         "-force-d3d11-no-singlethreaded"}};
    const auto lower = [](std::string word) {
      std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return word;
    };
    // Words split at spaces outside double quotes, so a quoted value stays one word and is never matched.
    const auto words_of = [&](const std::string& text) {
      std::vector<std::string> words;
      std::string word;
      bool quoted = false;
      for (const char c : text) {
        if (c == '"') quoted = !quoted;
        if (c == ' ' && !quoted) {
          if (!word.empty()) words.push_back(std::move(word));
          word.clear();
        } else {
          word += c;
        }
      }
      if (!word.empty()) words.push_back(std::move(word));
      return words;
    };
    const auto required_words = words_of(required.value);
    for (const auto& family : api_words) {
      const auto in_family = [&](const std::string& word) {
        return std::find(family.begin(), family.end(), lower(word)) != family.end();
      };
      if (std::none_of(required_words.begin(), required_words.end(), in_family)) continue;
      std::string kept;
      for (const auto& word : words_of(launch_arguments))
        if (!in_family(word)) kept += (kept.empty() ? "" : " ") + word;
      launch_arguments = kept;
    }
  }
  if (!launch_arguments.empty()) arguments += " " + launch_arguments;
  const auto& extra = out.values["extra_arguments"].value;
  if (!extra.empty()) arguments += " " + extra;
  out.arguments = CollapseSpaces(arguments);
  if (out.arguments.size() > kProsperoMaxLongArgumentBytes || !SplitProsperoArguments(out.arguments, nullptr))
    return fail("extra_arguments", "arguments are too long or have too many words");
  if (out.arguments.size() > kProsperoMaxArgumentBytes && !kit.launch_arguments_4096)
    return fail("extra_arguments", kit.launch_arguments_4096_needs_update
                                       ? "arguments past 512 bytes need the game's runtime kit update"
                                       : "arguments past 512 bytes need a newer runtime kit");
  // Environment variables that only newer titles take in [environment]: an older one refuses the whole profile.
  if (const auto row = out.values.find("environment"); row != out.values.end() && row->second.available) {
    const auto& entries = row->second.value;
    const auto names = [&](std::string_view name) { return EnvironmentSetsName(entries, name); };
    const auto refuse = [&](std::string_view name, bool needs_update) {
      return fail("environment", std::string(name) + (needs_update ? " needs the game's runtime kit update"
                                                                    : " needs a newer runtime kit"));
    };
    if (names("PW_USB_HID")) {
      auto& usb = out.values.at("usb_controllers");
      if (ChosenValue(usb) == "on") return fail("usb_controllers", "Remove PW_USB_HID before turning on USB controllers.");
      usb.shown = "on";
      if (usb.available) usb.reason = "Environment variables set PW_USB_HID. Choose this row to turn it off.";
    }
    if (names("WINE_LARGE_ADDRESS_AWARE") && !kit.large_address_aware)
      return refuse("WINE_LARGE_ADDRESS_AWARE", kit.large_address_aware_needs_update);
    if (names("PW_NSIPROXY_DISABLE") && !kit.nsiproxy_switch)
      return refuse("PW_NSIPROXY_DISABLE", kit.nsiproxy_switch_needs_update);
    for (const char* budget : {"WINE_PS5_PARK_FILES", "WINE_PS5_CACHED_FILES"})
      if (names(budget) && !kit.environment_file_budgets)
        return refuse(budget, kit.environment_file_budgets_needs_update);
  }

  // Library overrides: the recipe's, then the DXVK ones a generated recipe needs, then what an
  // earlier build let the player add; or the player's whole list.
  auto& overrides_row = out.values["dll_overrides"];
  if (overrides_row.source != ValueSource::kUser) {
    std::string list = recipe.dll_overrides;
    const auto append = [&](const std::string& more) {
      if (!more.empty()) list = list.empty() ? more : list + ";" + more;
    };
    // A generated recipe reaches the bottle's DXVK through overrides that follow the graphics value,
    // so a player who changes graphics never keeps DXVK half on.
    if (UsesGeneratedLaunch(recipe) && out.graphics == "dxvk") list = list.empty() ? std::string(kDxvkOverrides)
                                                                                     : kDxvkOverrides + (";" + list);
    append(out.values["library_overrides"].value);
    overrides_row.value = list;
    overrides_row.source = list.empty() ? ValueSource::kPlayden
                         : out.values["library_overrides"].source == ValueSource::kUser ? ValueSource::kUser
                                                                                         : ValueSource::kRecipe;
  } else if (UsesGeneratedLaunch(recipe)) {
    // The player's list never holds the DXVK entry: it follows graphics here as well, so a list
    // saved while DXVK was on does not keep it after the player switches graphics.
    std::string list;
    for (const auto& entry : SplitDllOverrides(overrides_row.value))
      if (entry != kDxvkOverrides) list += (list.empty() ? "" : ";") + entry;
    if (out.graphics == "dxvk") list = list.empty() ? std::string(kDxvkOverrides) : kDxvkOverrides + (";" + list);
    overrides_row.value = list;
  }
  // vkd3d-proton's entry follows the Direct3D 12 row the same way, whoever wrote the list.
  out.vkd3d_proton = out.values["d3d12"].value == "vkd3d-proton";
  // A VKD3D_FEATURE_LEVEL typed in Environment variables is what the bottle gets (RenderBottleEnvironment), so
  // Reported feature level says so rather than show a level the game never sees, and shows that level when it is one
  // of the row's (a recipe from before the row sets 12_2 this way). Only as `shown`: the row's own value stays, so a
  // share, a preset or a later choice in the row compares against what the row really holds.
  if (auto level = out.values.find("d3d12_feature_level"); level != out.values.end() && level->second.available) {
    const auto& environment = out.values["environment"];
    if (environment.available && EnvironmentSetsName(environment.value, "VKD3D_FEATURE_LEVEL")) {
      level->second.available = false;
      level->second.reason = "Environment variables set VKD3D_FEATURE_LEVEL.";
      const auto typed = EnvironmentValueOf(environment.value, "VKD3D_FEATURE_LEVEL");
      if (const auto* definition = FindSetting("d3d12_feature_level"))
        for (const auto& choice : definition->choices)
          if (choice.value == typed) level->second.shown = typed;
    }
  }
  // Memory fault fixes the same way: a PW_SUBPAGE_FIXES typed in Environment variables is the one the title gets.
  if (auto fixes = out.values.find("subpage_fixes"); fixes != out.values.end() && fixes->second.available) {
    const auto& environment = out.values["environment"];
    if (environment.available && EnvironmentSetsName(environment.value, "PW_SUBPAGE_FIXES")) {
      fixes->second.available = false;
      fixes->second.reason = "Environment variables set PW_SUBPAGE_FIXES.";
      fixes->second.shown = EnvironmentValueOf(environment.value, "PW_SUBPAGE_FIXES") == "1" ? "on" : "off";
    }
  }
  // Video decoding the same way, with PW_MEDIA_NO_D3D11.
  if (auto video = out.values.find("video_decoding"); video != out.values.end() && video->second.available) {
    const auto& environment = out.values["environment"];
    if (environment.available && EnvironmentSetsName(environment.value, "PW_MEDIA_NO_D3D11")) {
      video->second.available = false;
      video->second.reason = "Environment variables set PW_MEDIA_NO_D3D11.";
      video->second.shown = EnvironmentValueOf(environment.value, "PW_MEDIA_NO_D3D11") == "1" ? "memory" : "kit";
    }
  }
  // DRM system calls the same way, with PW_SYSCALL_DISPATCH.
  if (auto dispatch = out.values.find("syscall_dispatch"); dispatch != out.values.end() && dispatch->second.available) {
    const auto& environment = out.values["environment"];
    if (environment.available && EnvironmentSetsName(environment.value, "PW_SYSCALL_DISPATCH")) {
      dispatch->second.available = false;
      dispatch->second.reason = "Environment variables set PW_SYSCALL_DISPATCH.";
      dispatch->second.shown = EnvironmentValueOf(environment.value, "PW_SYSCALL_DISPATCH") == "1" ? "on" : "off";
    }
  }
  // It also brings DXVK's dxgi, which it presents through, when no other entry names dxgi.
  if (out.vkd3d_proton || overrides_row.value.find(kVkd3dProtonOverrides) != std::string::npos ||
      overrides_row.value.find(kVkd3dProtonDxgiOverrides) != std::string::npos) {
    std::string list;
    bool dxgi = false;
    for (const auto& entry : SplitDllOverrides(overrides_row.value)) {
      if (entry == kVkd3dProtonOverrides || entry == kVkd3dProtonDxgiOverrides) continue;
      list += (list.empty() ? "" : ";") + entry;
      auto names = "," + entry.substr(0, entry.find('=')) + ",";
      for (auto& c : names) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
      dxgi = dxgi || names.find(",dxgi,") != std::string::npos;
    }
    if (out.vkd3d_proton)
      list += (list.empty() ? "" : ";") + std::string(dxgi ? kVkd3dProtonOverrides : kVkd3dProtonDxgiOverrides);
    overrides_row.value = list;
  }
  out.dll_overrides = overrides_row.value;
  if (!out.dll_overrides.empty() && !IsProsperoDllOverrides(out.dll_overrides))
    return fail("dll_overrides", "library overrides are too long");
  // AMD GPU Services = Runtime kit's adds its entry to the profile's list (ProfileDllOverrides), after the XNA one: the
  // whole line has to fit, or the game would load its own library while the row says the runtime kit's.
  if (const auto ags = out.values.find("amd_gpu_services");
      ags != out.values.end() && ags->second.available && ags->second.value == "runtime" &&
      !DllOverridesName(out.dll_overrides, "amd_ags_x64")) {
    std::size_t size = std::string_view(kAmdAgsBuiltinOverride).size();
    if (!out.dll_overrides.empty()) size += out.dll_overrides.size() + 1;
    if (XnaOnOpenGl(recipe, out.graphics) && !DllOverridesName(out.dll_overrides, "d3d11"))
      size += std::string_view(kXnaOpenGlOverrides).size() + 1;
    if (size > kProsperoMaxDllOverrideBytes)
      return fail("dll_overrides", "library overrides are too long to add AMD GPU Services");
  }

  const auto& usb = out.values.at("usb_controllers");
  if (usb.available && (usb.value == "on" || !usb.shown.empty())) {
    const auto& overlay = out.values.at("performance_overlay");
    const auto& framegen = OptionalValue(out, "framegen");
    const bool owns_hud = (framegen.available && framegen.value != "off") ||
                          (overlay.available && overlay.value == "on" && (out.display_hud || out.vkd3d_proton));
    std::string entries, lines, why;
    // Automatic dispatch can become necessary after executable selection or a store refresh.
    // Reserve its entry while saving. Publication only emits it for a Denuvo launch.
    if (!ProfileEnvironment(out, true, owns_hud, entries, lines, &why)) return fail("usb_controllers", why);
  }
  *settings = std::move(out);
  return true;
}

namespace {
// One name of the Game's own libraries row against a library's: the same, or with a last '*' its start.
bool GameLibraryMatches(std::string_view pattern, std::string_view library) {
  if (!pattern.empty() && pattern.back() == '*') {
    pattern.remove_suffix(1);
    return library.size() >= pattern.size() && library.substr(0, pattern.size()) == pattern;
  }
  return pattern == library;
}

std::vector<std::string> SplitGameLibraryPatterns(std::string_view value) {
  std::vector<std::string> patterns;
  std::size_t start = 0;
  while (start <= value.size()) {
    const auto end = std::min(value.find(',', start), value.size());
    std::string pattern(value.substr(start, end - start));
    for (auto& letter : pattern) letter = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
    patterns.push_back(std::move(pattern));
    start = end + 1;
  }
  return patterns;
}
}  // namespace

bool IsGameLibraryPatterns(std::string_view value) {
  if (value == "off") return true;
  if (value.empty() || value.size() > kProsperoMaxDllOverrideBytes) return false;
  for (const auto& pattern : SplitGameLibraryPatterns(value)) {
    const std::string_view name = !pattern.empty() && pattern.back() == '*'
                                      ? std::string_view(pattern).substr(0, pattern.size() - 1)
                                      : std::string_view(pattern);
    // A name alone, as WINEDLLOVERRIDES takes it: no folder, no .dll, and not every library there is.
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string_view::npos ||
        (name.size() > 4 && name.substr(name.size() - 4) == ".dll"))
      return false;
  }
  return true;
}

std::string GameLibraryOverrides(std::string_view patterns, const std::vector<std::string>& libraries,
                                 const std::string& list) {
  if (patterns == "off" || !IsGameLibraryPatterns(patterns)) return {};
  const auto wanted = SplitGameLibraryPatterns(patterns);
  std::set<std::string> names;
  for (const auto& library : libraries) {
    std::string lower = library;
    for (auto& letter : lower) letter = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
    // A name the line can't carry is left to Wine. A list that names the library already keeps its own choice.
    if (lower.empty() || lower.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos ||
        DllOverridesName(list, lower))
      continue;
    for (const auto& pattern : wanted)
      if (GameLibraryMatches(pattern, lower)) {
        names.insert(lower);
        break;
      }
  }
  // As many as the line has room for, in name order.
  std::string entry;
  for (const auto& name : names) {
    const auto with = entry.empty() ? name : entry + "," + name;
    if ((list.empty() ? 0 : list.size() + 1) + with.size() + sizeof("=n,b") - 1 > kProsperoMaxDllOverrideBytes) break;
    entry = with;
  }
  return entry.empty() ? entry : entry + "=n,b";
}

std::string ProfileDllOverrides(const GameRecipe& recipe, const EffectiveSettings& settings) {
  std::string list = settings.dll_overrides;
  // Wine Mono's FNA3D tries Direct3D 11 before OpenGL. With Graphics = OpenGL there's no DXVK, so that is Wine's own
  // Direct3D 11 on Zink. Celeste draws there, but TowerFall's ResizeBuffers fails ("Something's still holding back
  // buffer 0") and no frame shows after it: the music plays on a black screen (#1151). With Wine's d3d11 turned off
  // FNA3D draws with OpenGL, as FNA did before FNA3D. The entry is the profile's only: the rows and a shared recipe
  // don't show it. A list that names d3d11 already keeps its own choice.
  if (XnaOnOpenGl(recipe, settings.graphics) && !DllOverridesName(list, "d3d11")) {
    auto with = list.empty() ? std::string(kXnaOpenGlOverrides) : kXnaOpenGlOverrides + (";" + list);
    if (with.size() <= kProsperoMaxDllOverrideBytes) list = std::move(with);
  }
  // AMD GPU Services = Runtime kit's: the runtime's built-in amd_ags_x64.dll before the game's own. Like the XNA entry
  // it is the profile's only, and a list that names amd_ags_x64 keeps its own choice. BuildEffectiveSettings refuses a
  // list it doesn't fit.
  const auto ags = settings.values.find("amd_gpu_services");
  if (ags != settings.values.end() && ags->second.available && ags->second.value == "runtime" &&
      !DllOverridesName(list, "amd_ags_x64")) {
    auto with = list.empty() ? std::string(kAmdAgsBuiltinOverride) : list + ";" + kAmdAgsBuiltinOverride;
    if (with.size() <= kProsperoMaxDllOverrideBytes) list = std::move(with);
  }
  // Steam features = Online with the Steam host: Steam's overlay stays out of the game (kSteamOverlayOffOverrides). It
  // goes last, so it never takes the room the AMD entry was promised; a list too long for it, or one that names either
  // overlay library, keeps its own choice. Like the entries above it is the profile's only.
  const auto steam = settings.values.find("steam_features");
  if (settings.helper_process && steam != settings.values.end() && steam->second.available &&
      steam->second.value == "online" && !DllOverridesName(list, "gameoverlayrenderer64") &&
      !DllOverridesName(list, "gameoverlayrenderer")) {
    auto with = list.empty() ? std::string(kSteamOverlayOffOverrides) : list + ";" + kSteamOverlayOffOverrides;
    if (with.size() <= kProsperoMaxDllOverrideBytes) list = std::move(with);
  }
  return list;
}

namespace {
// Whether Overlay detail is DXVK's HUD in dxvk.conf: a kit that reads it, a DXVK game, the overlay on, and not the
// runtime kit's overlay (which then draws instead, so two never draw).
bool DxvkHudInConfig(const EffectiveSettings& settings) {
  return !settings.display_hud && settings.values.at("overlay_detail").available;
}
}  // namespace

bool StartsThroughLauncher(const EffectiveSettings& settings) {
  const auto& launcher = settings.values.at("start_through_launcher");
  return launcher.available && launcher.value == "on" && settings.values.at("launcher_controller_preset").available;
}

bool RenderProsperoProfile(const GameRecipe& recipe, const EffectiveSettings& settings, const ProfileTarget& target,
                           ProsperoProfile* profile, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  if (!settings.launch) return fail("no launch option");
  const auto root = ProsperoWindowsPath(target.published_root.empty() ? target.install_root : target.published_root);
  if (!root) return fail("install folder cannot be mapped for Wine");
  const auto executable = steam::RelativeGamePath(settings.launch->executable);
  if (!executable) return fail("launch executable is not a game path");
  const bool epic_launcher_section = !target.epic_launcher_executable.empty();
  std::optional<std::string> epic_executable;
  if (epic_launcher_section) {
    if (!settings.values.at("start_through_launcher").available)
      return fail("This version of the runtime kit can't start Epic games from Home. Update to the new runtime kit.");
    epic_executable = steam::RelativeGamePath(target.epic_launcher_executable);
    if (!epic_executable) return fail("Epic launcher executable is not a game path");
  }
  const auto folder = LaunchWorkingFolder(*settings.launch);
  if (!folder) return fail("launch working folder is not a game path");
  const auto& working = *folder;
  const auto value = [&](const char* id) -> const std::string& { return settings.values.at(id).value; };
  const auto on = [&](const char* id) { return value(id) == "on" ? "true" : "false"; };

  std::string name = recipe.name.empty() ? target.id : recipe.name;
  if (name.size() > kProsperoMaxNameBytes) name.resize(kProsperoMaxNameBytes);

  // A comment line (the profile parser skips it); a community recipe's revision tag, so two revisions of
  // one recipe never render byte-identical profiles.
  std::string text = "; Generated by Playden from recipe " + recipe.id + " v" + RecipeVersionTag(recipe) +
                     ". Edit settings in Playden.\n[application]\n";
  text += "id = " + target.id + "\n";
  text += "name = " + name + "\n";
  text += "executable = " + *root + "\\" + Backslashes(epic_launcher_section ? *epic_executable : *executable) + "\n";
  text += "working_directory = " + (working.empty() ? *root : *root + "\\" + Backslashes(working)) + "\n";
  // The pack's arguments go last, after the player's extra arguments, within the same limits. An Epic game started
  // through Playden's launcher gets its arguments from the launcher, not the profile.
  std::string arguments = epic_launcher_section ? std::string() : settings.arguments;
  if (!epic_launcher_section && !target.publisher_arguments.empty()) {
    arguments = CollapseSpaces(arguments + " " + target.publisher_arguments);
    if (HasControl(arguments) || arguments.size() > kProsperoMaxLongArgumentBytes ||
        !SplitProsperoArguments(arguments, nullptr) ||
        (arguments.size() > kProsperoMaxArgumentBytes && !settings.long_profile))
      return fail("arguments with the publisher's are too long or have too many words");
  }
  if (!arguments.empty()) text += "arguments = " + arguments + "\n";
  std::string overrides = ProfileDllOverrides(recipe, settings);
  if (!epic_launcher_section && !target.publisher_dll_overrides.empty()) {
    auto with = overrides.empty() ? target.publisher_dll_overrides : overrides + ";" + target.publisher_dll_overrides;
    if (!IsProsperoDllOverrides(with)) return fail("library overrides with the publisher's are invalid or too long");
    overrides = std::move(with);
  }
  // Game's own libraries: the ones beside the program the profile starts, native before Wine's. Like the entries
  // ProfileDllOverrides adds they are the profile's only, and go last so they never take another entry's room.
  if (const auto beside = target.program_libraries.find(ProgramLibrariesKey(*executable));
      beside != target.program_libraries.end()) {
    const auto& row = OptionalValue(settings, "game_libraries");
    const auto own = row.available ? GameLibraryOverrides(row.value, beside->second, overrides) : std::string();
    if (!own.empty()) overrides = overrides.empty() ? own : overrides + ";" + own;
  }
  if (!overrides.empty()) text += "dll_overrides = " + overrides + "\n";
  text += "prefix = " + recipe.prefix + "\n";
  text += "runtime = " + recipe.runtime + "\n";
  text += "architecture = " +
          (epic_launcher_section ? std::string("pe64")
                                 : (settings.architecture.empty() ? recipe.architecture : settings.architecture)) +
          "\n";
  text += "graphics = " + settings.graphics + "\n";

  text += "\n[display]\n";
  text += "desktop = " + value("resolution") + "\n";
  if (settings.values.at("scaling").available) text += "scaling = " + value("scaling") + "\n";
  text += "view = " + value("window_view") + "\n";
  // With the runtime kit's overlay, Overlay detail is [display] hud, for every graphics path that presents with
  // Vulkan; the title then draws no backend counter of its own, and show_fps stays false (it defaults to true).
  const auto& overlay = settings.values.at("performance_overlay");
  const bool overlay_on = overlay.available && overlay.value == "on";
  const bool kit_hud = settings.display_hud && overlay_on;
  // Without it, with a kit that reads dxvk.conf, a DXVK game's overlay is dxvk.hud there; the title's
  // own DXVK_HUD=fps would override it, so show_fps stays false.
  const bool hud_in_config = DxvkHudInConfig(settings);
  // A Direct3D 12 game's overlay is the driver's counter instead, unless frame generation draws its own.
  const auto& framegen = OptionalValue(settings, "framegen");
  const bool display_framegen = framegen.available && framegen.value != "off";
  const bool fps_counter = !kit_hud && settings.vkd3d_proton && !display_framegen && overlay_on;
  text += std::string("show_fps = ") + (kit_hud || hud_in_config || fps_counter ? "false" : on("performance_overlay")) +
          "\n";
  // An OpenGL game always names its rate, as before (60 unless the runtime takes 120 Hz). opengl_thread is no longer
  // written: it was the PS5 OpenGL SDK's, and runtimes default it to off.
  if (settings.values.at("refresh").available || settings.graphics == "opengl")
    text += "refresh = " + value("refresh") + "\n";
  // Only a cap the display paces, for a title whose runtime takes it: an older runtime refuses the whole profile for
  // this key. No cap is the runtime's default (0), so uncapped profiles stay readable by every runtime; 30 at 120 Hz
  // output is left to the software limiters (RenderDxvkConfig, RenderBottleEnvironment).
  const auto& limit = OptionalValue(settings, "frame_limit");
  const bool frame_rate =
      settings.display_120hz && limit.available && limit.value != "off" && SoftwareFrameLimit(settings).empty();
  if (frame_rate) text += "frame_rate = " + limit.value + "\n";
  // Only for a title whose runtime takes it: an older runtime refuses the whole profile for this key.
  if (display_framegen) text += "framegen = " + framegen.value + "\n";
  if (fps_counter) text += "fps_counter = true\n";
  if (kit_hud) {
    const auto& detail = settings.values.at("overlay_detail");
    text += "hud = " + (detail.available ? detail.value : std::string("fps")) + "\n";
  }

  text += "\n[input]\n";
  // A controller layout: the controller mode, rumble, then map = 1 and the layout's lines. No preset, pointer stick or
  // button line goes with it (BuildEffectiveSettings made those rows unavailable).
  const bool input_map = ControllerLayoutInEffect(settings);
  std::vector<std::string> layout_lines;
  if (input_map) {
    ControllerLayout layout;
    std::string why;
    if (!ParseControllerLayout(value("controller_layout"), &layout, &why)) return fail("controller layout: " + why);
    layout_lines = ControllerLayoutLines(layout);
  }
  if (!input_map && value("controller_preset") != "none") text += "preset = " + value("controller_preset") + "\n";
  // A controller preset brings its own mode, pointer stick and speed. A row overrides them only when it was
  // set at least as deliberately as the preset (player over settings preset over recipe over Playden), or when
  // the recipe locks it: BuildEffectiveSettings keeps a locked row over the preset's value too.
  const bool preset = value("controller_preset") != "none";
  const auto preset_source = settings.values.at("controller_preset").source;
  const auto chosen = [&](const char* id) {
    const auto& row = settings.values.at(id);
    return !preset || (row.locked && !row.unlocked) ||
           (row.source != ValueSource::kPlayden && row.source >= preset_source);
  };
  if (chosen("controller")) text += "mode = " + value("controller") + "\n";
  if (!input_map && chosen("pointer_stick")) text += "mouse = " + value("pointer_stick") + "\n";
  if (!input_map && settings.values.at("pointer_speed").available && chosen("pointer_speed"))
    text += "mouse_speed = " + value("pointer_speed") + "\n";
  // Written only when it differs from the runtime's default (full rumble).
  const bool tuned_rumble = settings.values.at("rumble").available && value("rumble") != "100";
  if (tuned_rumble) text += "rumble = " + value("rumble") + "\n";
  if (input_map) {
    text += "map = 1\n";
    for (const auto& line : layout_lines) text += line + "\n";
  }
  for (const auto& button : ProsperoButtons()) {
    const auto& binding = settings.values.at("button." + button).value;
    if (!input_map && !binding.empty()) text += button + " = " + binding + "\n";
  }

  // The game's own controls by name in the switch notice ([launcher] game_label): its layout's template (the player's
  // or a built-in one), or Custom; else its controller preset; else Game controls.
  const auto game_controls_label = [&]() -> std::string {
    if (input_map) {
      std::string canonical;
      const auto mode = value("controller");
      if (!CanonicalControllerLayout(value("controller_layout"), &canonical, nullptr)) return "Custom";
      if (const auto named = settings.layout_names.find(ControllerLayoutNameKey(mode, canonical));
          named != settings.layout_names.end())
        return NoticeLabel(named->second, "Custom");
      for (const auto& item : ControllerLayoutTemplates())
        if (item.text == canonical && item.mode == mode) return item.name;
      return "Custom";
    }
    if (value("controller_preset") != "none")
      for (const auto& option : FindSetting("controller_preset")->choices)
        if (option.value == value("controller_preset")) return option.label;
    return "Game controls";
  };
  // Starting through a launcher: the launcher's preset written out, since a title reads one preset file, and the
  // names the title's notification shows.
  const auto& touchpad_hold = OptionalValue(settings, "touchpad_hold");
  const bool user_launcher_section = StartsThroughLauncher(settings);
  const bool touchpad_section = !user_launcher_section && touchpad_hold.available && touchpad_hold.value == "mouse";
  const bool launcher_section = user_launcher_section || (epic_launcher_section && !touchpad_section);
  // Epic with the game's own launcher: epic-launch.exe is the first program, so the launcher (the game's executable)
  // is the one after it, and gets the launcher's preset. A runtime without the key gives it to epic-launch.exe.
  const bool launcher_after = user_launcher_section && epic_launcher_section && settings.launcher_after_available;
  // Epic: one hop (epic-launch.exe -> the game), so a crash reporter the game starts doesn't restart the title when the
  // game ends. A launcher the player turned on, or the recipe's own value, keeps what it asks for, counted from the
  // launcher: epic-launch.exe's hop comes on top.
  const int chain_hops = settings.launcher_chain_hops > 0 ? std::min(4, settings.launcher_chain_hops + (launcher_after ? 1 : 0))
                         : (epic_launcher_section && !user_launcher_section && settings.launcher_chain_hops_available) ? 1
                                                                                                                         : 0;
  if (launcher_section) {
    const auto label = [](const char* id, const std::string& choice) {
      for (const auto& option : FindSetting(id)->choices)
        if (option.value == choice) return option.label;
      return std::string();
    };
    const auto& launcher_preset =
        settings.values.at("launcher_controller_preset").available ? value("launcher_controller_preset") : std::string("mouse");
    const auto& rows = ControllerPresetInputs().at(launcher_preset);
    text += "\n[launcher]\nlabel = " + label("launcher_controller_preset", launcher_preset) + "\n";
    if (chain_hops > 0) text += "chain_hops = " + std::to_string(chain_hops) + "\n";
    if (launcher_after) text += "after = 1\n";
    text += "game_label = " + game_controls_label() + "\n";
    text += "mode = " + rows.at("controller") + "\nmouse = " + rows.at("pointer_stick") + "\n";
    if (rows.count("pointer_speed")) text += "mouse_speed = " + rows.at("pointer_speed") + "\n";
    const auto& buttons = ControllerPresetButtons().at(launcher_preset);
    for (const auto& button : ProsperoButtons())
      if (buttons.count(button)) text += button + " = " + buttons.at(button) + "\n";
  }
  // Touchpad hold: the same section without a launcher (or with exec-chain enabled when Epic's cold-start launcher
  // runs first). The game starts on [input]; holding the touchpad swaps to the menu preset written out here, and back.
  const auto& held_row = OptionalValue(settings, "touchpad_hold_layout");
  ControllerLayout held_layout;
  std::string held_mode;
  const bool held_map = touchpad_section && held_row.available && !held_row.value.empty() &&
                        ParseControllerLayout(held_row.value, &held_layout, nullptr) && !held_layout.empty();
  // Epic's chain stays on, with its hop limit.
  const std::string chain_line = !epic_launcher_section ? std::string("chain = off\n")
                                 : chain_hops > 0       ? "chain_hops = " + std::to_string(chain_hops) + "\n"
                                                        : std::string();
  if (held_map) {
    // Named by the template it was copied from (its stored mode), played in the mode the game can take.
    const auto stored = OptionalValue(settings, "touchpad_hold_controller").available ? value("touchpad_hold_controller")
                                                                                      : std::string("keyboard");
    const auto mode = HeldLayoutMode(stored, value("controller"));
    held_mode = mode;
    const auto canonical = SerializeControllerLayout(held_layout);
    std::string held_label = "Menu controls";
    if (const auto named = settings.layout_names.find(ControllerLayoutNameKey(stored, canonical)); named != settings.layout_names.end())
      held_label = NoticeLabel(named->second, "Menu controls");
    else
      for (const auto& item : ControllerLayoutTemplates())
        if (item.text == canonical && item.mode == stored) held_label = item.name;
    text += "\n[launcher]\n" + chain_line + "label = " + held_label + "\n";
    text += "game_label = " + game_controls_label() + "\n";
    text += "map = 1\nmode = " + mode + "\n";
    for (const auto& line : ControllerLayoutLines(held_layout)) text += line + "\n";
  } else if (touchpad_section) {
    text += std::string("\n[launcher]\n") + chain_line + "label = Mouse\n";
    text += "game_label = " + game_controls_label() + "\n";
    text += "mode = keyboard\nmouse = left_stick\nmouse_speed = 900\n";
    for (const auto& button : ProsperoButtons()) {
      const auto binding = TouchpadMenuButtons().find(button);
      if (binding != TouchpadMenuButtons().end()) text += button + " = " + binding->second + "\n";
    }
  }

  // [audio]: only what differs from the runtime's defaults (full volume, microphone on), so a share or an older
  // runtime never sees a row the player left alone.
  const bool audio_section = settings.values.at("volume").available && value("volume") != "100";
  const bool microphone_off = settings.values.at("microphone").available && value("microphone") == "off";
  if (audio_section || microphone_off) text += "\n[audio]\n";
  if (audio_section) text += "volume = " + value("volume") + "\n";
  if (microphone_off) text += "microphone = off\n";

  // [runtime] version 2: the title takes the driver's defaults. Without the line the profile is version 1.
  const auto& cpu = OptionalValue(settings, "cpu");
  const bool translator = cpu.available && cpu.value == "translator";
  // A locale left on Wine's default (en-US) writes nothing, so a game that keeps it gets the same profile as before.
  const auto locale_line = [&](const char* id) {
    const auto& locale = OptionalValue(settings, id);
    return locale.available && !locale.value.empty() && locale.value != "en-US" ? locale.value : std::string();
  };
  const std::string system_locale = locale_line("system_locale"), user_locale = locale_line("locale");
  // Thread turn-taking: On writes true. Off writes false only where someone chose it: with no line the title still turns
  // it on for a program it knows freezes without it (Deathloop.exe).
  const auto& turns = OptionalValue(settings, "thread_scheduling");
  const bool turns_on = turns.available && turns.value == "on";
  const bool turns_off = turns.available && turns.value == "off" && turns.source != ValueSource::kPlayden;
  if (settings.profile_version == 2 || translator || !system_locale.empty() || !user_locale.empty() || turns_on ||
      turns_off) {
    text += "\n[runtime]\n";
    if (settings.profile_version == 2) text += "version = 2\n";
    if (translator) text += "cpu = translator\n";
    if (!system_locale.empty()) text += "system_locale = " + system_locale + "\n";
    if (!user_locale.empty()) text += "user_locale = " + user_locale + "\n";
    if (turns_on || turns_off) text += std::string("thread_scheduling = ") + (turns_on ? "true\n" : "false\n");
  }
  if (value("logging") == "verbose") text += std::string("\n[debug]\nwinedebug = ") + kVerboseWinedebug + "\n";
  if (value("logging") == "input") text += std::string("\n[debug]\nwinedebug = ") + kInputWinedebug + "\n";

  const auto& environment = settings.values.at("environment");
  std::string environment_entries, debug_lines, environment_error;
  if (!ProfileEnvironment(settings, target.denuvo, display_framegen || fps_counter || kit_hud,
                          environment_entries, debug_lines, &environment_error))
    return fail(environment_error);
  const bool debug_env = !debug_lines.empty();
  if (debug_env) {
    const bool open = text.find("\n[debug]\n") != std::string::npos;
    text += (open ? "" : "\n[debug]\n") + debug_lines;
  }
  // CPU cores: WINE_CPU_TOPOLOGY in [environment], unless Environment variables set it already.
  const auto& cores = OptionalValue(settings, "cpu_topology");
  std::string topology;
  if (cores.available && cores.value != "kit" &&
      (!environment.available || !EnvironmentSetsName(environment.value, "WINE_CPU_TOPOLOGY"))) {
    const int count = std::atoi(cores.value.c_str());
    topology = std::to_string(count) + ":";
    for (int core = 0; core < count; ++core) topology += (core ? "," : "") + std::to_string(core);
  }
  // [environment]: CPU cores first, then the Environment variables it takes (the rest went to [debug] env above).
  std::string environment_lines;
  std::size_t environment_count = 0;
  if (!topology.empty()) {
    environment_lines += "WINE_CPU_TOPOLOGY = " + topology + "\n";
    ++environment_count;
  }
  // Address space: WINE_LARGE_ADDRESS_AWARE in [environment] too, unless Environment variables set it already.
  const auto& address_space = OptionalValue(settings, "address_space");
  if (address_space.available && address_space.value == "4gb" &&
      (!environment.available || !EnvironmentSetsName(environment.value, "WINE_LARGE_ADDRESS_AWARE"))) {
    environment_lines += "WINE_LARGE_ADDRESS_AWARE = 1\n";
    ++environment_count;
  }
  // Network adapters Off: PW_NSIPROXY_DISABLE in [environment], unless Environment variables set it already.
  const auto& network_adapters = OptionalValue(settings, "network_adapters");
  if (network_adapters.available && network_adapters.value == "off" &&
      (!environment.available || !EnvironmentSetsName(environment.value, "PW_NSIPROXY_DISABLE"))) {
    environment_lines += "PW_NSIPROXY_DISABLE = 1\n";
    ++environment_count;
  }
  if (environment.available && !settings.environment_as_debug_env) {
    std::size_t start = 0;
    const auto& entries = environment_entries;
    while (!entries.empty() && start <= entries.size()) {
      const auto end = std::min(entries.find(';', start), entries.size());
      std::string entry = entries.substr(start, end - start);
      start = end + 1;
      const auto equals = entry.find('=');
      if (equals == std::string::npos) continue;
      std::string name = entry.substr(0, equals), item = entry.substr(equals + 1);
      while (!name.empty() && name.front() == ' ') name.erase(0, 1);
      while (!name.empty() && name.back() == ' ') name.pop_back();
      while (!item.empty() && item.front() == ' ') item.erase(0, 1);
      while (!item.empty() && item.back() == ' ') item.pop_back();
      if (name == "DXVK_FRAME_RATE" && FrameLimitOwnsCap(settings)) continue;
      if (!IsProsperoEnvironmentEntry(name, item) || environment_count == kProsperoMaxEnvironmentEntries) continue;
      environment_lines += name + " = " + item + "\n";
      ++environment_count;
    }
  }
  // DXVK reads dxvk.conf by a relative name when it loads, from whatever folder the game is in by then; a game that
  // changes folder first (Dota 2 moves to game\bin\win64) never sees Playden's file. Naming it in full makes the
  // folder not matter. After the player's variables, so it never takes one's place; left to the player's own
  // DXVK_CONFIG_FILE (the runtime refuses a name given twice). A path the runtime could not hold once it puts a USB
  // drive's number in it is left out: the file then still works for a game that stays in its folder.
  if (settings.environment_section && !RenderDxvkConfig(settings).empty() &&
      (!environment.available || !EnvironmentSetsName(environment.value, "DXVK_CONFIG_FILE")) &&
      environment_count < kProsperoMaxEnvironmentEntries) {
    const auto config = (working.empty() ? *root : *root + "\\" + Backslashes(working)) + "\\dxvk.conf";
    if (config.size() < kProsperoMaxEnvironmentValueBytes - 1 && IsProsperoEnvironmentEntry("DXVK_CONFIG_FILE", config)) {
      environment_lines += "DXVK_CONFIG_FILE = " + config + "\n";
      ++environment_count;
    }
  }
  const bool environment_section = !environment_lines.empty();
  if (environment_section) text += "\n[environment]\n" + environment_lines;

  // Steam features = Online: the title runs the Steam host beside the game and holds the game until the host has
  // signed in, or has said that it can't (runtime/steam_host.h). Only for a title whose runtime runs a helper.
  const auto& steam_features = OptionalValue(settings, "steam_features");
  const bool helper_section = settings.helper_process && steam_features.available && steam_features.value == "online";
  const bool steam_ceg = target.steam_ceg || SummaryHasFact(recipe.detected, "steam-ceg");
  if (helper_section)
    text += std::string("\n[helper]\nprogram = ") + (steam_ceg ? kSteamCegHostProgram : kSteamHostProgram) +
            "\nready = " + kSteamHostReady +
            "\nwait = " + std::to_string(steam_ceg ? kSteamCegHostWaitSeconds : kSteamHostWaitSeconds) + "\n";
  // A publisher's launcher, when no Steam host runs: the title starts it beside the game and holds the game until
  // it is ready. Left out when its path would be too long for the runtime, or when it must be the game's parent and
  // the title's runtime predates identity = launcher.
  bool launcher_helper = false;
  if (!helper_section && settings.helper_process && !target.helper_program.empty() &&
      (target.helper_identity != "launcher" || settings.helper_launcher_identity)) {
    const auto program = *root + "\\" + Backslashes(target.helper_program);
    launcher_helper = program.size() <= kProsperoMaxPathBytes;
    if (launcher_helper)
      text += "\n[helper]\nprogram = " + program + "\nready = " + target.helper_ready +
              "\nwait = " + std::to_string(target.helper_wait) + "\n" +
              (target.helper_identity == "launcher" ? "identity = launcher\n" : "");
  }

  // A Steam game is shown to Wine in steamapps\common, where some games look for themselves before they use Steam
  // (The Talos Principle), when its Steam library folder row says Steam's folder. The profile keeps the real paths;
  // the title links the folder. Left out when a path there would be too long for the runtime, which then starts the
  // game from its real folder anyway.
  bool steam_section = false;
  const auto& library_folder = OptionalValue(settings, "steam_library_path");
  if (library_folder.available && library_folder.value == "steam" && !target.steam_install_dir.empty() &&
      IsProsperoSteamInstallDir(target.steam_install_dir)) {
    const auto view = std::string(kProsperoSteamCommon) + "\\" + target.steam_install_dir;
    steam_section = (view + "\\" + Backslashes(*executable)).size() <= kProsperoMaxPathBytes &&
                    (working.empty() ? view : view + "\\" + Backslashes(working)).size() <= kProsperoMaxPathBytes;
  }
  if (steam_section) text += "\n[steam]\ninstall_dir = " + target.steam_install_dir + "\n";

  std::string why;
  ProsperoProfileFeatures features;
  features.environment_section = environment_section;
  features.debug_env = debug_env;
  features.input_rumble = tuned_rumble;
  features.audio_section = audio_section;
  features.audio_microphone = microphone_off;
  features.display_frame_rate = frame_rate;
  features.display_framegen = display_framegen;
  features.display_fps_counter = fps_counter;
  // The title takes hud, and DXVK_HUD or GALLIUM_HUD in [debug] env, whenever its runtime has the overlay.
  features.display_hud = settings.display_hud;
  features.input_playstation = value("controller") == "playstation" || held_mode == "playstation";
  features.input_map = input_map;
  features.launcher_map = held_map;
  features.runtime_version = settings.profile_version == 2;
  features.runtime_locale = !system_locale.empty() || !user_locale.empty();
  // BuildEffectiveSettings let arguments past 512 bytes through only for a runtime that takes them; such a runtime
  // also takes a profile up to 16384 bytes with short arguments.
  features.long_arguments = settings.long_profile || arguments.size() > kProsperoMaxArgumentBytes;
  features.launcher_section = launcher_section || touchpad_section;
  features.launcher_chain_off = touchpad_section && !epic_launcher_section;
  features.launcher_chain_hops = (launcher_section || (touchpad_section && epic_launcher_section)) && chain_hops > 0;
  features.launcher_after = launcher_after;
  features.helper_section = helper_section || launcher_helper;
  features.steam_section = steam_section;
  if (!CheckProsperoProfile(text, &why, features)) return fail("generated profile is invalid: " + why);
  *profile = {target.id, std::move(text)};
  return true;
}

constexpr const char* kDxvkHeader = "# Generated by Playden from this game's settings.";

std::string RenderDxvkConfig(const EffectiveSettings& settings) {
  const auto option = [&](const char* id) -> const EffectiveValue& { return settings.values.at(id); };
  std::string text;
  if (const auto limit = SoftwareFrameLimit(settings); !limit.empty())
    text += "dxgi.maxFrameRate = " + limit + "\nd3d9.maxFrameRate = " + limit + "\n";
  const auto& vsync = option("vsync");
  if (vsync.available && vsync.value != "game") {
    const char* interval = vsync.value == "on" ? "1" : "0";
    text += std::string("dxgi.syncInterval = ") + interval + "\nd3d9.presentInterval = " + interval + "\n";
  }
  const auto& latency = option("frame_latency");
  if (latency.available && latency.value != "game")
    text += "dxgi.maxFrameLatency = " + latency.value + "\nd3d9.maxFrameLatency = " + latency.value + "\n";
  const auto& detail = option("overlay_detail");
  if (DxvkHudInConfig(settings)) {
    const char* elements = detail.value == "full" ? "fps,frametimes,memory,gpuload,version"
                           : detail.value == "frametimes" ? "fps,frametimes" : "fps";
    text += std::string("dxvk.hud = ") + elements + "\n";
  }
  const auto& gpu = OptionalValue(settings, "reported_gpu");
  if (gpu.available && gpu.value != "game") {
    const char* vendor = gpu.value == "amd" ? "1002" : gpu.value == "nvidia" ? "10de" : "8086";
    text += std::string("dxgi.customVendorId = ") + vendor + "\nd3d9.customVendorId = " + vendor + "\n";
    // Intel comes with one of its cards (Arc A770): the PS5's driver reports device ID 0, and UNCHARTED: Legacy of
    // Thieves Collection (#1298) saves the ID in screeninfo.cfg and, when it reads back 0, asks in a Windows box on
    // every start whether to reset its graphics settings. AMD and NVIDIA keep the device ID DXVK picks, which its
    // own game profiles set for some games (Halo: Combat Evolved's).
    if (gpu.value == "intel")
      text += std::string("dxgi.customDeviceId = ") + kIntelReportedDeviceId + "\nd3d9.customDeviceId = " +
              kIntelReportedDeviceId + "\n";
  }
  const auto& vram = option("reported_vram");
  if (vram.available && vram.value != "game")
    text += "dxgi.maxDeviceMemory = " + vram.value + "\nd3d9.maxAvailableMemory = " + vram.value + "\n";
  if (text.empty()) return text;
  return std::string(kDxvkHeader) + " Changes here are replaced on the next launch.\n" + text;
}

std::optional<std::string> ReportedGpuDeviceId(const EffectiveSettings& settings, const std::string& dxvk_config,
                                               bool radv_reports_id) {
  const auto& environment = OptionalValue(settings, "environment");
  if (environment.available && EnvironmentSetsName(environment.value, "DXVK_CONFIG_FILE")) return std::nullopt;
  // DXVK's own reading: "name = value" lines, '#' comments; the last line for a name wins.
  std::string vendor, device;
  for (std::size_t begin = 0; begin < dxvk_config.size();) {
    auto end = dxvk_config.find('\n', begin);
    if (end == std::string::npos) end = dxvk_config.size();
    std::string line = dxvk_config.substr(begin, end - begin);
    begin = end + 1;
    if (const auto hash = line.find('#'); hash != std::string::npos) line.erase(hash);
    const auto equals = line.find('=');
    if (equals == std::string::npos) continue;
    const auto trim = [](std::string text) {
      while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.pop_back();
      while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(0, 1);
      return LowerAscii(text);
    };
    const auto name = trim(line.substr(0, equals));
    if (name == "dxgi.customdeviceid") device = trim(line.substr(equals + 1));
    if (name == "dxgi.customvendorid") vendor = trim(line.substr(equals + 1));
  }
  // DXVK takes the ID as hex, with or without 0x; games save it without.
  if (device.rfind("0x", 0) == 0) device.erase(0, 2);
  if (!device.empty()) return device;
  if (vendor == "10de" || !radv_reports_id) return std::nullopt;
  return std::string(kRadvDeviceId);
}

std::string SettingsLogSummary(const EffectiveSettings& settings) {
  const auto find = [&](const char* id) -> const EffectiveValue* {
    const auto found = settings.values.find(id);
    return found == settings.values.end() ? nullptr : &found->second;
  };
  const auto* overlay = find("performance_overlay");
  const bool overlay_on = overlay && overlay->available && overlay->value == "on";
  std::string text = std::string("overlay=") + (overlay_on ? "on" : "off");
  if (const auto* detail = find("overlay_detail"); overlay_on && detail && detail->available)
    text += " detail=" + detail->value;
  std::string chosen;
  for (const auto& [id, value] : settings.values) {
    if (value.source != ValueSource::kUser && value.source != ValueSource::kPreset) continue;
    const auto* definition = FindSetting(id);
    const bool typed = !definition || definition->kind == SettingKind::kText || definition->choices.empty();
    chosen += (chosen.empty() ? "" : ",") + id + "=" + (typed ? "set" : value.value.empty() ? "-" : value.value);
    if (!value.available) chosen += "(unavailable)";
  }
  return text + " chosen=" + (chosen.empty() ? "-" : chosen);
}

namespace {

bool StringField(const json::Value& object, const char* key, std::string* out, bool required = true) {
  const auto* field = object.get(key);
  if (!field) return !required;
  const auto* text = field->string();
  if (!text) return false;
  *out = *text;
  return true;
}

bool StringMap(const json::Value* value, std::map<std::string, std::string>* out) {
  if (!value) return true;
  const auto* object = value->object();
  if (!object) return false;
  for (const auto& [key, item] : *object) {
    const auto* text = item.string();
    if (!text) return false;
    (*out)[key] = *text;
  }
  return true;
}

bool ExactUnsigned(const json::Value* value, std::uint64_t maximum, std::uint64_t* out, bool allow_zero = true) {
  const auto number = value ? value->number() : std::optional<double>{};
  if (!number || !std::isfinite(*number) || *number < 0 || (!allow_zero && *number == 0) ||
      *number > static_cast<double>(maximum) || std::floor(*number) != *number)
    return false;
  *out = static_cast<std::uint64_t>(*number);
  return true;
}

constexpr std::size_t kMaxRecipeRegistryValues = 16;

// A registry value a recipe may carry: a key under HKEY_CURRENT_USER as Wine spells it, a
// printable ASCII name and string, and never one of the two values the title publication
// owns (settings_publication.cpp), which the next publication would put back. Only two kinds
// of key (docs/community-recipes.md): the program's own Wine settings, a section under
// Software\Wine\AppDefaults\<program> other than DllOverrides (the recipe's dll_overrides
// lists those where Game settings shows them), and the game's own keys, Software\<publisher>.
// Wine's global keys, Windows' keys and Environment would get around what the kit checks
// (Drivers\Audio), what Game settings shows (overrides) and the [environment] allow-list.
bool RecipeRegistryValueAllowed(const std::string& key, const std::string& name, const std::string& value,
                                std::string* why) {
  const auto printable = [](const std::string& text, bool backslashes) {
    for (const unsigned char c : text)
      if (c < 0x20 || c > 0x7e || c == '"' || (c == '\\' && !backslashes)) return false;
    return true;
  };
  const auto lower = [](std::string text) {
    for (auto& c : text) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return text;
  };
  // Brackets would end the key's [section] header in user.reg early, so Wine would read another key.
  if (key.empty() || key.size() > 200 || !printable(key, true) || key.front() == '\\' || key.back() == '\\' ||
      key.find("\\\\") != std::string::npos || key.find_first_of("[]") != std::string::npos) {
    *why = "key is not a registry path";
    return false;
  }
  const auto folded = lower(key);
  if (folded.rfind("hkey_", 0) == 0 || folded.rfind("hkcu", 0) == 0 || folded.rfind("hklm", 0) == 0) {
    *why = "keys are relative to HKEY_CURRENT_USER";
    return false;
  }
  if (name.empty() || name.size() > 64 || !printable(name, false)) {
    *why = "value name is not printable ASCII";
    return false;
  }
  if (value.size() > 256 || !printable(value, false)) {
    *why = "value is not a printable ASCII string";
    return false;
  }
  static constexpr std::string_view kAppDefaults = "software\\wine\\appdefaults\\";
  const bool version = folded.rfind(kAppDefaults, 0) == 0 &&
                       folded.find('\\', kAppDefaults.size()) == std::string::npos && lower(name) == "version";
  const bool log_pixels = folded == "control panel\\desktop" && lower(name) == "logpixels";
  if (version || log_pixels) {
    *why = "Game settings own this value";
    return false;
  }
  std::vector<std::string> parts;
  for (std::size_t start = 0; start <= folded.size();) {
    const auto end = std::min(folded.find('\\', start), folded.size());
    parts.push_back(folded.substr(start, end - start));
    start = end + 1;
  }
  if (parts.size() >= 4 && parts[0] == "software" && parts[1] == "wine" && parts[2] == "appdefaults") {
    if (parts.size() >= 5 && parts[4] != "dlloverrides") return true;
    *why = parts.size() >= 5 ? "library overrides belong in dll_overrides"
                             : "use a section of the program's key, like " + key + "\\Direct3D";
    return false;
  }
  // playden: kBottleEnvironmentNamesKey, which a recipe's value could otherwise rewrite.
  static const std::set<std::string> kNotTheGames = {"wine", "microsoft", "classes", "policies", "wow6432node", "playden"};
  if (parts.size() >= 2 && parts[0] == "software" && !kNotTheGames.count(parts[1])) return true;
  *why = "only Software\\Wine\\AppDefaults\\<program>\\<section> and the game's own Software\\<publisher> keys";
  return false;
}

constexpr std::size_t kMaxRecipeIniValues = 16;
constexpr std::size_t kMaxRecipeSteamApiCopies = 4;
constexpr std::size_t kMaxRecipeGameFiles = 4;

// A path inside the game folder, named with '/' and no "." or ".." part; *name gets its last part.
bool RecipePathInGameFolder(const std::string& path, std::string* name) {
  if (path.empty() || path.size() > 200 || path.find_first_of("\\:*?\"<>|") != std::string::npos) return false;
  for (const unsigned char c : path)
    if (c < 0x20 || c > 0x7e) return false;
  std::string part;
  for (std::size_t start = 0; start <= path.size();) {
    const auto end = std::min(path.find('/', start), path.size());
    part = path.substr(start, end - start);
    if (part.empty() || part == "." || part == "..") return false;
    start = end + 1;
  }
  *name = part;
  return true;
}

// A path in steam_api_copies (docs/community-recipes.md): a steam_api DLL in a folder of the game.
bool RecipeSteamApiCopyAllowed(const std::string& path) {
  std::string part;
  if (!RecipePathInGameFolder(path, &part)) return false;
  const auto name = LowerAscii(part);
  return path.find('/') != std::string::npos && (name == "steam_api.dll" || name == "steam_api64.dll");
}

// An INI value a recipe may carry (docs/community-recipes.md): a .ini file inside the game folder,
// named with '/' and no "." or ".." part, and printable ASCII that keeps each value on its own line
// under its own [section]: no brackets in the section, no '=' in the key, and no leading ';' or '#',
// which would make the line a comment.
bool RecipeIniValueAllowed(const IniValue& value, std::string* why) {
  const auto printable = [](const std::string& text) {
    for (const unsigned char c : text)
      if (c < 0x20 || c > 0x7e) return false;
    return true;
  };
  const auto& file = value.file;
  bool parts_ok = !file.empty() && file.size() <= 200 && printable(file) &&
                  file.find_first_of("\\:*?\"<>|") == std::string::npos && file.front() != '/' && file.back() != '/';
  for (std::size_t start = 0; parts_ok && start <= file.size();) {
    const auto end = std::min(file.find('/', start), file.size());
    const auto part = file.substr(start, end - start);
    parts_ok = !part.empty() && part != "." && part != "..";
    start = end + 1;
  }
  if (!parts_ok || file.size() < 5 || LowerAscii(file.substr(file.size() - 4)) != ".ini") {
    *why = "file is not a .ini path inside the game folder";
    return false;
  }
  if (value.section.empty() || value.section.size() > 128 || !printable(value.section) ||
      value.section.find_first_of("[]") != std::string::npos || value.section.front() == ' ' ||
      value.section.back() == ' ') {
    *why = "section is not printable ASCII without brackets or surrounding spaces";
    return false;
  }
  const auto& key = value.key;
  if (key.empty() || key.size() > 64 || !printable(key) || key.find_first_of("=[]") != std::string::npos ||
      key.front() == ';' || key.front() == '#' || key.front() == ' ' || key.back() == ' ') {
    *why = "key is not printable ASCII without '=' or brackets";
    return false;
  }
  if (value.value.empty() || value.value.size() > 256 || !printable(value.value) || value.value.front() == ' ' ||
      value.value.back() == ' ') {
    *why = "value is not printable ASCII";
    return false;
  }
  return true;
}

// The ini field as ParseGameRecipe reads it, grouped by file and section; each file starts on
// file_break (empty for the compact form) and the closing brace on end_break.
std::string SerializeIniValues(const std::vector<IniValue>& values, const std::string& file_break,
                               const std::string& end_break) {
  const auto quoted = [](const std::string& text) { return "\"" + json::escape(text) + "\""; };
  const std::string space = file_break.empty() ? "" : " ";
  std::map<std::string, std::map<std::string, std::vector<const IniValue*>>> files;
  for (const auto& value : values) files[value.file][value.section].push_back(&value);
  std::string text = "{";
  bool first_file = true;
  for (const auto& [file, sections] : files) {
    text += std::string(first_file ? "" : ",") + file_break + quoted(file) + ":" + space + "{";
    first_file = false;
    bool first_section = true;
    for (const auto& [section, keys] : sections) {
      text += std::string(first_section ? "" : "," + space) + quoted(section) + ":" + space + "{";
      first_section = false;
      for (std::size_t index = 0; index < keys.size(); ++index)
        text += std::string(index ? "," + space : "") + quoted(keys[index]->key) + ":" + space + quoted(keys[index]->value);
      text += "}";
    }
    text += "}";
  }
  return text + end_break + "}";
}

}  // namespace

namespace {

// A recipe file. settings_only: a community recipe of community.format_version 2, which has no program of its own:
// Playden fills its program-shaped fields from its own recipe for the copy (FillSettingsOnlyRecipe), so the file may
// not carry them, and its launch_option default is checked once they are filled.
bool ParseRecipeFile(std::string_view text, GameRecipe* recipe, std::string* reason, bool settings_only) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  const auto root = json::parse(text);
  if (!root || !root->object()) return fail("recipe is not a JSON object");
  GameRecipe out;
  const auto* version = root->get("recipe_version");
  const auto* app = root->get("app_id");
  const auto* store = root->get("store");
  const auto* game = root->get("game");
  // A community recipe names its game with a game object ({store, key, name}, ParseCommunityRecipe) and has no app
  // ID: the game it is applied to binds it (BindCommunityRecipe).
  const bool community = game && game->object();
  std::uint64_t parsed_version = 0;
  std::uint64_t parsed_app = 0;
  if (community) {
    if (app || root->get("steam_appid")) return fail("app_id and steam_appid are obsolete: the game object names the game");
    if (store) return fail("a community recipe names its store in the game object");
    if (!StringField(*root, "recipe_id", &out.id) ||
        !ExactUnsigned(version, static_cast<std::uint64_t>(std::numeric_limits<int>::max()), &parsed_version, false))
      return fail("recipe needs recipe_id and recipe_version");
  } else if (!StringField(*root, "recipe_id", &out.id) ||
             !ExactUnsigned(version, static_cast<std::uint64_t>(std::numeric_limits<int>::max()), &parsed_version, false) ||
             !ExactUnsigned(app, std::numeric_limits<std::uint32_t>::max(), &parsed_app, false)) {
    return fail("recipe needs recipe_id, recipe_version and app_id");
  }
  out.version = static_cast<int>(parsed_version);
  out.app_id = static_cast<std::uint32_t>(parsed_app);
  // Empty until filled from Playden's own recipe; a graphics field the file sets wins over Playden's.
  if (settings_only) out.architecture.clear(), out.graphics.clear();
  // Games from other stores name their store and game; absent, the recipe is for Steam's app_id.
  if (!community && (store == nullptr) != (game == nullptr)) return fail("recipe needs both store and game, or neither");
  if (store && !community) {
    const auto parsed_store = store->string() ? ParseStoreKey(*store->string()) : std::nullopt;
    if (!parsed_store || !game->string()) return fail("recipe names an unknown store");
    out.game = GameId{*parsed_store, *game->string()};
    if (!out.game.valid()) return fail("recipe names an invalid game");
  }
  if (!StringField(*root, "name", &out.name, false) || !StringField(*root, "arguments", &out.arguments, false) ||
      !StringField(*root, "resolution_arguments", &out.resolution_arguments, false) ||
      !StringField(*root, "dll_overrides", &out.dll_overrides, false) ||
      !StringField(*root, "architecture", &out.architecture, false) ||
      !StringField(*root, "runtime", &out.runtime, false) || !StringField(*root, "prefix", &out.prefix, false) ||
      !StringField(*root, "graphics", &out.graphics, false) ||
      !StringField(*root, "detected", &out.detected, false))
    return fail("recipe has a field of the wrong type");
  if (const auto* revision = root->get("defaults_revision")) {
    std::uint64_t parsed_revision = 0;
    if (!ExactUnsigned(revision, static_cast<std::uint64_t>(std::numeric_limits<int>::max()), &parsed_revision, false))
      return fail("recipe has a field of the wrong type");
    out.defaults_revision = static_cast<int>(parsed_revision);
  }
  if (const auto* hops = root->get("launcher_chain_hops")) {
    // Only Playden's own recipes: a profile line an older runtime refuses, which the player can't see or change.
    if (IsCommunityRecipeId(out.id)) return fail("a community recipe can't carry launcher_chain_hops");
    std::uint64_t parsed_hops = 0;
    if (!ExactUnsigned(hops, 4, &parsed_hops, false) || parsed_hops < 1)
      return fail("launcher_chain_hops must be 1 to 4");
    out.launcher_chain_hops = static_cast<int>(parsed_hops);
  }
  if (settings_only) {
    for (const char* field : {"launch_entries", "architecture", "runtime", "prefix", "detected", "dll_overrides",
                              "arguments", "resolution_arguments"})
      if (root->get(field))
        return fail(std::string("a settings-only recipe (community.format_version 2) can't carry ") + field +
                    ": Playden takes it from its own recipe for the copy");
    // What the bottle and the game folder get belongs to a recipe that names its program.
    for (const char* field : {"registry", "ini", "game_files", "retired_game_files", "steam_api_copies", "keep_steam_stub"})
      if (root->get(field))
        return fail(std::string("a settings-only recipe (community.format_version 2) can't carry ") + field +
                    ": only a recipe with its own program (format_version 1) can");
  }
  const auto* entries = root->get("launch_entries");
  if (!settings_only && (!entries || !entries->array() || entries->array()->empty()))
    return fail("recipe needs launch_entries");
  static const json::Value::Array kNoEntries;
  for (const auto& item : entries ? *entries->array() : kNoEntries) {
    LaunchEntry entry;
    if (!item.object() || !StringField(item, "id", &entry.id) || !StringField(item, "label", &entry.label) ||
        !StringField(item, "executable", &entry.executable) ||
        !StringField(item, "working_directory", &entry.working_directory, false) ||
        !StringField(item, "arguments", &entry.arguments, false))
      return fail("launch entry needs id, label and executable");
    if (const auto* root_folder = item.get("in_install_root")) {
      const auto value = root_folder->boolean();
      if (!value) return fail("launch entry in_install_root must be true or false");
      entry.in_install_root = *value && entry.working_directory.empty();
    }
    if (HasControl(entry.arguments)) return fail("launch entry arguments contain a control character");
    out.launch_entries.push_back(std::move(entry));
  }
  if (!StringMap(root->get("defaults"), &out.defaults)) return fail("defaults must map setting ids to strings");
  for (auto it = out.defaults.begin(); it != out.defaults.end();) it = RetiredSetting(it->first) ? out.defaults.erase(it) : std::next(it);
  if (!StringMap(root->get("requirements"), &out.requirements)) return fail("requirements must map names to strings");
  if (const auto* locked = root->get("locked")) {
    if (!locked->array()) return fail("locked must be a list");
    for (const auto& item : *locked->array()) {
      if (item.string() && RetiredSetting(*item.string())) continue;
      if (!item.string() || !FindSetting(*item.string())) return fail("locked names an unknown setting");
      out.locked.insert(*item.string());
    }
  }
  if (const auto* registry = root->get("registry")) {
    const auto* keys = registry->object();
    if (!keys) return fail("registry must map keys to their values");
    // Registry names ignore case, and the bottle refuses the same value twice.
    std::set<std::string> identities;
    for (const auto& [key, names] : *keys) {
      const auto* list = names.object();
      if (!list) return fail("registry key " + key + " must map value names to strings");
      for (const auto& [name, value] : *list) {
        const auto* string = value.string();
        std::string why;
        if (!string) return fail("registry value " + name + " must be a string");
        if (!RecipeRegistryValueAllowed(key, name, *string, &why)) return fail("registry " + key + " " + name + ": " + why);
        if (out.registry.size() >= kMaxRecipeRegistryValues) return fail("registry has too many values");
        if (!identities.insert(LowerAscii(key + "\n" + name)).second) return fail("registry " + key + " " + name + " appears twice");
        out.registry.push_back({key, name, "\"" + *string + "\""});
      }
    }
  }
  if (const auto* ini = root->get("ini")) {
    const auto* files = ini->object();
    if (!files) return fail("ini must map files to their sections");
    // Windows reads the files, sections and keys ignoring case, so each value is named once.
    std::set<std::string> identities;
    for (const auto& [file, sections] : *files) {
      if (!sections.object()) return fail("ini file " + file + " must map sections to their values");
      for (const auto& [section, keys] : *sections.object()) {
        if (!keys.object()) return fail("ini section " + section + " must map keys to strings");
        for (const auto& [key, value] : *keys.object()) {
          if (!value.string()) return fail("ini value " + key + " must be a string");
          IniValue entry{file, section, key, *value.string()};
          std::string why;
          if (!RecipeIniValueAllowed(entry, &why)) return fail("ini " + file + " [" + section + "] " + key + ": " + why);
          if (out.ini.size() >= kMaxRecipeIniValues) return fail("ini has too many values");
          if (!identities.insert(LowerAscii(file + "\n" + section + "\n" + key)).second)
            return fail("ini " + file + " [" + section + "] " + key + " appears twice");
          out.ini.push_back(std::move(entry));
        }
      }
    }
  }
  if (const auto* copies = root->get("steam_api_copies")) {
    if (!copies->array()) return fail("steam_api_copies must be a list");
    // It places a file in the game folder that the player can't see in Game settings, so only Playden's own recipes do.
    if (IsCommunityRecipeId(out.id)) return fail("a community recipe can't carry steam_api_copies");
    std::set<std::string> identities;
    for (const auto& item : *copies->array()) {
      if (!item.string() || !RecipeSteamApiCopyAllowed(*item.string()))
        return fail("steam_api_copies needs steam_api DLL paths inside the game folder");
      if (out.steam_api_copies.size() >= kMaxRecipeSteamApiCopies) return fail("steam_api_copies has too many paths");
      if (!identities.insert(LowerAscii(*item.string())).second) return fail("steam_api_copies names a path twice");
      out.steam_api_copies.push_back(*item.string());
    }
  }
  if (const auto* keep = root->get("keep_steam_stub")) {
    const auto value = keep->boolean();
    if (!value) return fail("keep_steam_stub must be true or false");
    // It changes the game's program in a way the player can't see in Game settings, so only Playden's own recipes do.
    if (IsCommunityRecipeId(out.id)) return fail("a community recipe can't carry keep_steam_stub");
    out.keep_steam_stub = *value;
  }
  if (const auto* game_files = root->get("game_files")) {
    if (!game_files->array()) return fail("game_files must be a list");
    // Like steam_api_copies, only Playden's own recipes place a file the player can't see in Game settings.
    if (IsCommunityRecipeId(out.id)) return fail("a community recipe can't carry game_files");
    std::set<std::string> identities;
    for (const auto& item : *game_files->array()) {
      std::string name;
      if (!item.string() || !RecipePathInGameFolder(*item.string(), &name))
        return fail("game_files needs paths inside the game folder");
      if (out.game_files.size() >= kMaxRecipeGameFiles) return fail("game_files has too many paths");
      if (!identities.insert(LowerAscii(*item.string())).second) return fail("game_files names a path twice");
      out.game_files.push_back(*item.string());
    }
  }
  if (const auto* retired = root->get("retired_game_files")) {
    if (!retired->object()) return fail("retired_game_files must be an object of paths and SHA-256 hashes");
    if (IsCommunityRecipeId(out.id)) return fail("a community recipe can't carry retired_game_files");
    std::set<std::string> identities;
    for (const auto& path : out.game_files) identities.insert(LowerAscii(path));
    for (const auto& [path, hash] : *retired->object()) {
      std::string name;
      if (!RecipePathInGameFolder(path, &name)) return fail("retired_game_files needs paths inside the game folder");
      if (!hash.string() || hash.string()->size() != 64 ||
          hash.string()->find_first_not_of("0123456789abcdef") != std::string::npos)
        return fail("retired_game_files needs the lowercase SHA-256 of each file");
      if (out.retired_game_files.size() >= kMaxRecipeGameFiles) return fail("retired_game_files has too many paths");
      if (!identities.insert(LowerAscii(path)).second)
        return fail("retired_game_files names a path twice, or one game_files places");
      out.retired_game_files.emplace_back(path, *hash.string());
    }
  }
  if (out.dll_overrides.size() && !IsProsperoDllOverrides(out.dll_overrides)) return fail("recipe dll_overrides are invalid");
  if (!settings_only && out.architecture != "pe32" && out.architecture != "pe64")
    return fail("architecture must be pe32 or pe64");
  for (const auto& [id, value] : out.defaults) {
    std::string why;
    // A settings-only recipe's launch option names one of the entries Playden fills in.
    if (settings_only && id == "launch_option") {
      if (value.empty() || HasControl(value)) return fail("default launch_option: not a launch option id");
      continue;
    }
    // Online is one of the choices; whether this Playden offers it (online-steam) is decided where the recipe is
    // offered and applied, so a recipe downloaded with it off is still kept.
    if (!SettingChoiceOffered(id, value)) continue;
    if (!ValidateSettingValue(out, id, value, &why)) return fail("default " + id + ": " + why);
  }
  // A settings-only recipe without graphics takes Playden's.
  if ((!settings_only || !out.graphics.empty()) && !ValidateSettingValue(out, "graphics", out.graphics, nullptr))
    return fail("unknown graphics mode");
  if (HasControl(out.arguments) || HasControl(out.resolution_arguments)) return fail("arguments contain a control character");
  *recipe = std::move(out);
  return true;
}

}  // namespace

bool ParseGameRecipe(std::string_view text, GameRecipe* recipe, std::string* reason) {
  return ParseRecipeFile(text, recipe, reason, false);
}

bool RetiredSetting(std::string_view id) {
  return std::any_of(std::begin(kRetiredSettings), std::end(kRetiredSettings),
                     [id](const auto& retired) { return id == retired.first; });
}

bool ValidatePresetSetting(std::string_view id, std::string_view value, std::string* reason) {
  // Presets bundle choices and button bindings; launch entries and free text belong to the recipe or the player. So
  // does where a game is installed (Steam library folder): moving a game that already ran can break it. Graphics is a
  // choice like the others: the OpenGL game preset sets it (#1232), and a recipe's lock still keeps it.
  const auto* definition = FindSetting(id);
  const bool button = id.compare(0, 7, "button.") == 0;
  if (!definition || id == "launch_option" || id == "architecture" || id == "start_check" ||
      id == "steam_library_path" ||
      (definition->kind == SettingKind::kText && !button && id != "controller_layout" && id != "touchpad_hold_layout")) {
    if (reason) *reason = "unsupported setting";
    return false;
  }
  return ValidateSettingValue(GameRecipe{}, id, value, reason);
}

bool ParseSettingsPresets(std::string_view text, std::vector<SettingsPreset>* presets, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  const auto root = json::parse(text);
  const auto* list = root ? root->get("presets") : nullptr;
  if (!list || !list->array()) return fail("presets file needs a presets list");
  std::vector<SettingsPreset> out;
  for (const auto& item : *list->array()) {
    SettingsPreset preset;
    if (!item.object() || !StringField(item, "id", &preset.id) || !StringField(item, "name", &preset.name) ||
        !StringField(item, "try_when", &preset.try_when, false) ||
        !StringField(item, "short_hint", &preset.short_hint, false) || !StringMap(item.get("settings"), &preset.settings))
      return fail("preset needs id, name and string settings");
    // The player's own presets (my_presets.h) take this prefix.
    if (preset.id.compare(0, 3, "my-") == 0) return fail("preset " + preset.id + ": ids starting with my- are the player's");
    for (auto it = preset.settings.begin(); it != preset.settings.end();) it = RetiredSetting(it->first) ? preset.settings.erase(it) : std::next(it);
    for (const auto& [id, value] : preset.settings) {
      std::string why;
      if (!ValidatePresetSetting(id, value, &why)) return fail("preset " + preset.id + " " + id + ": " + why);
    }
    out.push_back(std::move(preset));
  }
  *presets = std::move(out);
  return true;
}

namespace {

bool RecordFromValue(const storage_json::Value& root, GameSettingsRecord* out) {
  if (!root.is_object()) return false;
  if (const auto* preset = root.Find("preset")) {
    if (!preset->is_string()) return false;
    out->preset_id = preset->text();
  }
  if (const auto* overrides = root.Find("overrides")) {
    if (!overrides->is_object()) return false;
    for (const auto& [key, item] : overrides->object()) {
      if (!item.is_string()) return false;
      out->overrides[key] = item.text();
    }
  }
  if (const auto* revision = root.Find("revision")) {
    const auto parsed = revision->AsUint64();
    if (!parsed) return false;
    out->revision = *parsed;
  }
  // A malformed app ID is dropped, not the record: the rest of the player's settings still load.
  if (const auto* app = root.Find("steam_app_id"); app && app->is_string())
    out->steam_app_id = ParseSteamAppId(app->text()).value_or(0);
  if (const auto* launch = root.Find("steam_launch"); launch && launch->is_string())
    out->steam_launch = steam::RelativeGamePath(launch->text()).value_or(std::string());
  // Graphics = Automatic saved by an earlier build only put a bare auto in the profile (#1525). It goes, and the next
  // revision publishes the profile again: a title already published with auto gets the graphics that apply now.
  if (const auto graphics = out->overrides.find("graphics");
      graphics != out->overrides.end() && ChoiceFollowsGame(graphics->first, graphics->second)) {
    out->overrides.erase(graphics);
    if (out->revision < std::numeric_limits<std::uint64_t>::max()) ++out->revision;
    out->changed_on_load = true;
  }
  // Pixel shaders "auto" (Automatic) is gone; such a record takes the default, wave32.
  if (const auto waves = out->overrides.find("pixel_shader_waves");
      waves != out->overrides.end() && waves->second == "auto")
    out->overrides.erase(waves);
  // A malformed choice is dropped (the game falls back to Playden's recipe), not the record.
  if (const auto* chosen = root.Find("community_recipe"); chosen && chosen->is_object()) {
    const auto* id = chosen->Find("id");
    const auto* revision = chosen->Find("revision");
    if (id && id->is_string() && revision && revision->is_string() && IsCommunityRecipeId(id->text()) &&
        IsCommunityRevision(revision->text())) {
      out->community_recipe = {id->text(), revision->text(), GameRef{}};
      // Another game's recipe names that game; one that can't be read leaves the game's own (the runtime then
      // refuses another game's recipe, never takes it for the wrong game).
      if (const auto* game = chosen->Find("game"); game && game->is_string())
        if (const auto ref = ParseGameRefText(game->text())) out->community_recipe.game = *ref;
      // One base: a file that names both (written by hand, or by a build that didn't keep them
      // exclusive) keeps the community recipe, never a preset stacked on it.
      out->preset_id.clear();
    }
  }
  if (const auto* linked = root.Find("linked_game"); linked && linked->is_string())
    if (const auto ref = ParseGameRefText(linked->text())) out->linked_game = *ref;
  if (const auto* shared = root.Find("shared_recipe"); shared && shared->is_object()) {
    const auto* submission = shared->Find("submission_id");
    const auto* id = shared->Find("recipe_id");
    if (submission && submission->is_string() && id && id->is_string() && !submission->text().empty() &&
        IsCommunityRecipeId(id->text()))
      out->shared_recipe = {submission->text(), id->text(), GameRef{}};
    // The game it was made for; missing or unreadable is unknown, never matched.
    if (!out->shared_recipe.submission_id.empty())
      if (const auto* game = shared->Find("game"); game && game->is_string())
        if (const auto ref = ParseGameRefText(game->text())) out->shared_recipe.game = *ref;
  }
  // Settings this build does not know are dropped so an older record still loads.
  // So is a game default this build does not take, or one whose value isn't one of the row's.
  for (auto it = out->overrides.begin(); it != out->overrides.end();) {
    const bool game_default =
        IsGameDefaultKey(it->first) &&
        ValidateSettingValue(GameRecipe{}, std::string_view(it->first).substr(std::string_view(kGameDefaultPrefix).size()),
                             it->second, nullptr);
    it = FindSetting(it->first) || IsUnlockKey(it->first) || game_default ? std::next(it) : out->overrides.erase(it);
  }
  return true;
}

}  // namespace

std::optional<std::uint32_t> ParseSteamAppId(std::string_view text) {
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!text.empty() && space(text.front())) text.remove_prefix(1);
  while (!text.empty() && space(text.back())) text.remove_suffix(1);
  return GameId{Store::kSteam, std::string(text)}.steam_app();
}

bool ParseGameSettingsRecord(std::string_view text, GameSettingsRecord* record, std::string* reason) {
  const auto root = storage_json::Parse(text);
  GameSettingsRecord out;
  if (!root || !RecordFromValue(*root, &out)) {
    if (reason) *reason = "settings record is malformed";
    return false;
  }
  *record = std::move(out);
  return true;
}

std::string SerializeGameSettingsRecord(const GameSettingsRecord& record) {
  std::string text = "{\"preset\":\"" + json::escape(record.preset_id) + "\",\"revision\":" +
                     std::to_string(record.revision) + ",\"overrides\":{";
  bool first = true;
  for (const auto& [id, value] : record.overrides) {
    if (!first) text += ",";
    first = false;
    text += "\"" + json::escape(id) + "\":\"" + json::escape(value) + "\"";
  }
  text += "}";
  if (record.steam_app_id) text += ",\"steam_app_id\":\"" + std::to_string(record.steam_app_id) + "\"";
  if (!record.steam_launch.empty()) text += ",\"steam_launch\":\"" + json::escape(record.steam_launch) + "\"";
  if (!record.community_recipe.id.empty())
    text += ",\"community_recipe\":{\"id\":\"" + json::escape(record.community_recipe.id) + "\",\"revision\":\"" +
            json::escape(record.community_recipe.revision) + "\"" +
            (record.community_recipe.game.valid() ? ",\"game\":\"" + json::escape(ToText(record.community_recipe.game)) + "\"" : "") +
            "}";
  if (record.linked_game.valid()) text += ",\"linked_game\":\"" + json::escape(ToText(record.linked_game)) + "\"";
  if (!record.shared_recipe.submission_id.empty())
    text += ",\"shared_recipe\":{\"submission_id\":\"" + json::escape(record.shared_recipe.submission_id) +
            "\",\"recipe_id\":\"" + json::escape(record.shared_recipe.recipe_id) + "\"" +
            (record.shared_recipe.game.valid() ? ",\"game\":\"" + json::escape(ToText(record.shared_recipe.game)) + "\"" : "") +
            "}";
  return text + "}";
}

std::string SerializeGameRecipe(const GameRecipe& recipe) {
  const auto quoted = [](const std::string& text) { return "\"" + json::escape(text) + "\""; };
  const auto game = RecipeGame(recipe);
  std::string text = "{\"recipe_id\":" + quoted(recipe.id) + ",\"recipe_version\":" + std::to_string(recipe.version) +
                     ",\"app_id\":" + std::to_string(recipe.app_id) +
                     (game.store == Store::kSteam ? std::string()
                                                  : ",\"store\":" + quoted(std::string(Traits(game.store).key)) +
                                                        ",\"game\":" + quoted(game.value)) +
                     ",\"name\":" + quoted(recipe.name) +
                     ",\"launch_entries\":[";
  for (std::size_t index = 0; index < recipe.launch_entries.size(); ++index) {
    const auto& entry = recipe.launch_entries[index];
    if (index) text += ",";
    text += "{\"id\":" + quoted(entry.id) + ",\"label\":" + quoted(entry.label) + ",\"executable\":" +
            quoted(entry.executable) + ",\"working_directory\":" + quoted(entry.working_directory) +
            ",\"arguments\":" + quoted(entry.arguments) + (entry.in_install_root ? ",\"in_install_root\":true" : "") + "}";
  }
  text += "],\"arguments\":" + quoted(recipe.arguments) + ",\"resolution_arguments\":" +
          quoted(recipe.resolution_arguments) + ",\"dll_overrides\":" + quoted(recipe.dll_overrides) +
          ",\"architecture\":" + quoted(recipe.architecture) + ",\"runtime\":" + quoted(recipe.runtime) +
          ",\"prefix\":" + quoted(recipe.prefix) + ",\"graphics\":" + quoted(recipe.graphics) +
          (recipe.detected.empty() ? std::string() : ",\"detected\":" + quoted(recipe.detected)) +
          (recipe.defaults_revision == 0 ? std::string()
                                         : ",\"defaults_revision\":" + std::to_string(recipe.defaults_revision)) +
          (recipe.launcher_chain_hops == 0
               ? std::string()
               : ",\"launcher_chain_hops\":" + std::to_string(recipe.launcher_chain_hops)) +
          ",\"defaults\":{";
  bool first = true;
  for (const auto& [id, value] : recipe.defaults) {
    if (!first) text += ",";
    first = false;
    text += quoted(id) + ":" + quoted(value);
  }
  text += "},\"locked\":[";
  first = true;
  for (const auto& id : recipe.locked) {
    if (!first) text += ",";
    first = false;
    text += quoted(id);
  }
  text += "]";
  if (!recipe.requirements.empty()) {
    text += ",\"requirements\":{";
    first = true;
    for (const auto& [name, value] : recipe.requirements) {
      if (!first) text += ",";
      first = false;
      text += quoted(name) + ":" + quoted(value);
    }
    text += "}";
  }
  if (!recipe.registry.empty()) {
    // Grouped by key as the file has it; data holds the quoted string.
    std::map<std::string, std::vector<const RegistryValue*>> keys;
    for (const auto& value : recipe.registry) keys[value.key].push_back(&value);
    text += ",\"registry\":{";
    first = true;
    for (const auto& [key, values] : keys) {
      if (!first) text += ",";
      first = false;
      text += quoted(key) + ":{";
      for (std::size_t index = 0; index < values.size(); ++index) {
        if (index) text += ",";
        text += quoted(values[index]->name) + ":" + quoted(values[index]->data.substr(1, values[index]->data.size() - 2));
      }
      text += "}";
    }
    text += "}";
  }
  if (!recipe.ini.empty()) text += ",\"ini\":" + SerializeIniValues(recipe.ini, "", "");
  if (!recipe.steam_api_copies.empty()) {
    text += ",\"steam_api_copies\":[";
    for (std::size_t index = 0; index < recipe.steam_api_copies.size(); ++index)
      text += (index ? "," : "") + quoted(recipe.steam_api_copies[index]);
    text += "]";
  }
  if (recipe.keep_steam_stub) text += ",\"keep_steam_stub\":true";
  if (!recipe.game_files.empty()) {
    text += ",\"game_files\":[";
    for (std::size_t index = 0; index < recipe.game_files.size(); ++index)
      text += (index ? "," : "") + quoted(recipe.game_files[index]);
    text += "]";
  }
  if (!recipe.retired_game_files.empty()) {
    text += ",\"retired_game_files\":{";
    for (std::size_t index = 0; index < recipe.retired_game_files.size(); ++index)
      text += (index ? "," : "") + quoted(recipe.retired_game_files[index].first) + ":" +
              quoted(recipe.retired_game_files[index].second);
    text += "}";
  }
  return text + "}\n";
}

namespace {

// Finds a game-relative path the way Windows would, ignoring case, and returns the
// spelling on disk: a file, or with `folder` a folder. Symbolic links are not followed.
std::optional<std::string> ResolveGamePath(const std::string& root, const std::string& relative, bool folder) {
  namespace fs = std::filesystem;
  fs::path cursor(root);
  std::string resolved;
  std::size_t start = 0;
  while (start <= relative.size()) {
    const auto end = std::min(relative.find('/', start), relative.size());
    const auto part = relative.substr(start, end - start);
    start = end + 1;
    if (part.empty()) return std::nullopt;
    std::error_code error;
    // The spelling stored in the directory, exact first (filesystems may ignore case).
    std::string match;
    const auto wanted = LowerAscii(part);
    for (fs::directory_iterator it(cursor, error), last; !error && it != last; it.increment(error)) {
      const auto name = it->path().filename().string();
      if (name == part) { match = name; break; }
      if (match.empty() && LowerAscii(name) == wanted) match = name;
    }
    if (match.empty()) return std::nullopt;
    cursor /= match;
    resolved += (resolved.empty() ? "" : "/") + match;
    const auto status = fs::symlink_status(cursor, error);
    if (error || fs::is_symlink(status)) return std::nullopt;
    if (end == relative.size())
      return (folder ? fs::is_directory(status) : fs::is_regular_file(status)) ? std::optional<std::string>(resolved)
                                                                               : std::nullopt;
    if (!fs::is_directory(status)) return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> ResolveGameFile(const std::string& root, const std::string& relative) {
  return ResolveGamePath(root, relative, false);
}

}  // namespace

bool MatchWorkingFoldersToDisk(const std::string& install_root, GameRecipe* recipe) {
  bool changed = false;
  for (auto& entry : recipe->launch_entries) {
    if (entry.working_directory.empty()) continue;
    const auto relative = steam::RelativeGamePath(entry.working_directory, true);
    if (!relative || *relative == ".") continue;
    const auto on_disk = ResolveGamePath(install_root, *relative, true);
    if (!on_disk || *on_disk == entry.working_directory) continue;
    entry.working_directory = *on_disk;
    changed = true;
  }
  return changed;
}

std::string GeneratedRecipeId(std::uint32_t app_id) { return playden::GeneratedRecipeId(GameId::Steam(app_id)); }

bool IsGeneratedRecipeId(std::string_view id) {
  constexpr std::string_view kSuffix = "-auto";
  if (id.size() <= kSuffix.size() || id.substr(id.size() - kSuffix.size()) != kSuffix) return false;
  const auto install_id = id.substr(0, id.size() - kSuffix.size());
  // Steam's has always been any "steam-…-auto"; another store's (Local, GOG, Epic, EA) names a valid game.
  if (install_id.size() > 6 && install_id.substr(0, 6) == "steam-") return true;
  const auto game = ParseInstallId(install_id);
  return game && game->store != Store::kSteam && game->valid();
}

GameId RecipeGame(const GameRecipe& recipe) {
  return recipe.game.valid() ? recipe.game : GameId::Steam(recipe.app_id);
}

RecipeChoices RecipeChoicesFrom(const GameSettingsRecord& record) {
  RecipeChoices choices;
  const auto program = record.overrides.find("program");
  if (program != record.overrides.end() && ValidateSettingValue(GameRecipe{}, "program", program->second, nullptr))
    choices.program = *steam::RelativeGamePath(program->second);
  const auto check = record.overrides.find("start_check");
  choices.try_anyway = check != record.overrides.end() && check->second == "try";
  return choices;
}

namespace {

constexpr std::string_view kCommunityPrefix = "community-";

// ^[a-z0-9]+(-[a-z0-9]+)*$
bool HyphenWords(std::string_view text) {
  if (text.empty() || text.front() == '-' || text.back() == '-') return false;
  for (std::size_t index = 0; index < text.size(); ++index) {
    const char c = text[index];
    if (c == '-') {
      if (text[index - 1] == '-') return false;
    } else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool IsCommunityRecipeId(std::string_view id) {
  if (id.size() > kCommunityRecipeIdMaxBytes || id.substr(0, kCommunityPrefix.size()) != kCommunityPrefix) return false;
  const auto rest = id.substr(kCommunityPrefix.size());
  const auto hyphen = rest.find('-');
  if (hyphen == std::string_view::npos || !IsRecipeStore(rest.substr(0, hyphen))) return false;
  return HyphenWords(rest.substr(hyphen + 1));
}

namespace {
constexpr std::string_view kCommunityAliasPrefix = "community-h-";
constexpr std::size_t kCommunityAliasHexBytes = 24;
}  // namespace

std::string InstalledRecipeId(std::string_view id) {
  if (id.size() <= kInstalledRecipeIdMaxBytes) return std::string(id);
  const auto digest = HashArtifactBytes(id).value_or(std::string());
  return std::string(kCommunityAliasPrefix) + digest.substr(0, kCommunityAliasHexBytes);
}

bool IsCommunityRecipeAlias(std::string_view id) {
  if (id.size() != kCommunityAliasPrefix.size() + kCommunityAliasHexBytes || id.substr(0, kCommunityAliasPrefix.size()) != kCommunityAliasPrefix)
    return false;
  const auto hex = id.substr(kCommunityAliasPrefix.size());
  return std::all_of(hex.begin(), hex.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool IsInstalledCommunityRecipeId(std::string_view id) {
  return (IsCommunityRecipeId(id) && id.size() <= kInstalledRecipeIdMaxBytes) || IsCommunityRecipeAlias(id);
}

bool IsValidCommunitySlug(std::string_view slug) {
  return slug.size() <= kCommunitySlugMaxBytes && HyphenWords(slug);
}

std::string CommunityRecipeIdFor(const GameRef& game, std::string_view slug) {
  std::string id = std::string(kCommunityPrefix) + game.store + "-" + game.key;
  if (!slug.empty()) id += "-" + std::string(slug);
  return id;
}

std::optional<std::string> CommunityRecipeSlug(std::string_view id, const GameRef& game) {
  if (!game.valid()) return std::nullopt;
  const auto prefix = CommunityRecipeIdFor(game, {}) + "-";
  if (id.size() > kCommunityRecipeIdMaxBytes || id.substr(0, prefix.size()) != prefix) return std::nullopt;
  const auto slug = id.substr(prefix.size());
  if (!IsValidCommunitySlug(slug)) return std::nullopt;
  return std::string(slug);
}

namespace {
bool LowerHexOf(std::string_view text, std::size_t length) {
  return text.size() == length && std::all_of(text.begin(), text.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
}  // namespace

bool IsCommunityRevision(std::string_view text) { return LowerHexOf(text, kCommunityRevisionBytes); }
bool IsCommunityRevisionPrefix(std::string_view text) { return LowerHexOf(text, kCommunityRevisionPrefixBytes); }
bool RevisionHasTag(std::string_view revision, std::string_view tag) {
  return IsCommunityRevision(revision) && IsCommunityRevisionPrefix(tag) &&
         revision.substr(0, kCommunityRevisionPrefixBytes) == tag;
}

std::string RecipeVersionTag(const GameRecipe& recipe) {
  if (IsCommunityRecipeId(recipe.id) && IsCommunityRevision(recipe.revision))
    return recipe.revision.substr(0, kCommunityRevisionPrefixBytes);
  return std::to_string(recipe.version);
}

void ChooseCommunityRecipe(GameSettingsRecord* record, std::string id, std::string revision, GameRef game) {
  record->preset_id.clear();
  if (game.valid()) record->linked_game = game;
  record->community_recipe = {std::move(id), std::move(revision), std::move(game)};
  ++record->revision;
}

void ChoosePreset(GameSettingsRecord* record, std::string preset_id) {
  record->community_recipe = {};
  record->preset_id = std::move(preset_id);
  ++record->revision;
}

namespace {

// A program that only starts the game: a launcher, updater or settings window (Win32 dialogs
// the controller can't use) or a .NET launcher. Steam often lists it as the default (#70, #46).
// A program that draws or has a known engine is the game. A .NET program is the game only when it names XNA itself
// (Guncraft) or imports a graphics library itself (a mixed-mode program: Unreal 3's ENSLAVED.exe, #934): its graphics
// libraries and most engines are found from the folder (UnityPlayer.dll, a DLL that imports Direct3D), which a .NET
// launcher beside the game shares.
// Why the program only starts the game, for the log; empty when it is the game.
std::string WhyStartsTheGameOnly(const std::string& program, const GameProbe& probe) {
  auto name = LowerAscii(program.substr(program.rfind('/') == std::string::npos ? 0 : program.rfind('/') + 1));
  // Redistributable installers and uninstallers are never the game, whatever they import (UE3Redist.exe draws a dialog with D3D9).
  for (const char* word : {"redist", "dxsetup", "uninst"})
    if (name.find(word) != std::string::npos) return "installer";
  // Nor are the build tools Unreal games ship beside the game: Lightmass names Direct3D and is often the largest
  // program there (ENSLAVED, #934; Takedown: Red Sabre, #598).
  for (const char* word : {"unreallightmass", "swarmagent", "shadercompileworker"})
    if (name.find(word) != std::string::npos) return "build-tool";
  if (probe.dotnet && !probe.imports_graphics)
    return probe.engine != "xna" || probe.xna_from_folder ? "dotnet-launcher" : "";
  if (!probe.apis.empty() || !probe.engine.empty()) return "";
  // A web page in front of the game, which it starts as a child process (Fahrenheit Remastered's Aspyr launcher).
  if (probe.web_view) return "web-view";
  for (const char* word : {"launch", "updater", "config", "setup", "settings"})
    if (name.find(word) != std::string::npos) return std::string("name-") + word;
  return "";
}

bool StartsTheGameOnly(const std::string& program, const GameProbe& probe) {
  return !WhyStartsTheGameOnly(program, probe).empty();
}

bool DrawsGraphics(const std::string& summary) {
  static const std::set<std::string> apis = {"d3d8", "d3d9", "d3d10", "d3d11", "dxgi", "d3d12", "opengl", "vulkan", "ddraw"};
  const auto facts = summary.substr(0, summary.find(' '));
  for (std::size_t start = 0; start <= facts.size();) {
    const auto end = std::min(facts.find(',', start), facts.size());
    if (apis.count(facts.substr(start, end - start))) return true;
    start = end + 1;
  }
  return false;
}

// The game program to start instead of a launcher: one that draws and the console may run,
// in the launcher's folder or below it first, then the largest. A dedicated server or relay comes
// last (Cry of Fear ships hlds.exe and hltv.exe beside cof.exe). Among those as near, a command-line program comes after
// one with a window: Cyberpunk 2077's REDmod shader compiler (tools/redmod/bin/scc.exe, 130 MB) names Direct3D 12 and is
// larger than the game (#1163). One in a launcher's folder comes after the game's: Paradox's Chromium launcher
// (Launcher/dowser.exe) is far larger than Prison Architect64.exe (#1442).
std::optional<std::string> GameInsteadOf(const std::string& install_root, const std::string& launcher,
                                         const KitCapabilities& kit, bool skip_launcher = true) {
  const auto slash = launcher.rfind('/');
  const auto folder = slash == std::string::npos ? std::string() : LowerAscii(launcher.substr(0, slash + 1));
  std::optional<std::string> best;
  std::tuple<bool, bool, bool, bool, std::uintmax_t> best_rank{false, false, false, false, 0};
  const auto in_launcher_folder = [](const std::string& path) {
    const auto slash = path.rfind('/');
    return slash != std::string::npos && LowerAscii(path.substr(0, slash)).find("launcher") != std::string::npos;
  };
  for (const auto& program : ListGamePrograms(install_root, kit)) {
    if (program.architecture.empty() || !program.refusal.empty() || !DrawsGraphics(program.detected) ||
        (skip_launcher && program.path == launcher) || StartsTheGameOnly(program.path, GameProbe{}))
      continue;
    std::error_code error;
    const auto size = std::filesystem::file_size(std::filesystem::path(install_root) / program.path, error);
    const std::tuple<bool, bool, bool, bool, std::uintmax_t> rank{
        !steam::IsDedicatedServerProgram(program.path), !in_launcher_folder(program.path),
        LowerAscii(program.path).rfind(folder, 0) == 0, !program.console_program, error ? 0 : size};
    if (!best || rank > best_rank) best = program.path, best_rank = rank;
  }
  return best;
}

// The program a store's batch file starts (Epic's wonderboy.cmd: cd "%~dp0exe64\" then start "(Wonder Boy)" "wb.exe",
// #1442), its arguments and the folder it starts in. Only what such a file usually does is read: cd/chdir/pushd, then
// the first line that runs a program: the .exe as the command, or after start (and its quoted title and switches) or
// call. A path is from the folder the file changed to, or from %~dp0 (the batch file's own folder). working_directory
// is empty when the program starts in its own folder and "." for the install root. Nothing when the file isn't a small
// .cmd or .bat, runs something else first, names a program or folder that isn't there, needs the shell to expand a
// word (%1, %CD%), or names a program that only starts the game (an installer, a launcher).
struct BatchProgram {
  std::string program;
  std::string arguments;
  std::string working_directory;
};
std::optional<BatchProgram> ProgramBatchFileStarts(const std::string& install_root, const std::string& batch) {
  const auto lower = LowerAscii(batch);
  if (lower.size() < 4 || (lower.substr(lower.size() - 4) != ".cmd" && lower.substr(lower.size() - 4) != ".bat"))
    return std::nullopt;
  constexpr std::size_t kMaxBatchBytes = 16384;
  std::string text;
  if (std::FILE* file = std::fopen((install_root + "/" + batch).c_str(), "rb")) {
    char buffer[4096];
    std::size_t count = 0;
    while (text.size() <= kMaxBatchBytes && (count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
      text.append(buffer, count);
    std::fclose(file);
  }
  if (text.empty() || text.size() > kMaxBatchBytes) return std::nullopt;
  const auto slash = batch.rfind('/');
  const std::string own_folder = slash == std::string::npos ? std::string() : batch.substr(0, slash);
  std::string folder = own_folder;
  // A path as the game's files name it, from the batch file's folder (%~dp0) or the current one. A rooted, drive or
  // network path, or one the shell expands, is not one.
  const auto path_of = [&](std::string word) -> std::optional<std::string> {
    std::string base = folder;
    if (LowerAscii(word).rfind("%~dp0", 0) == 0) {
      word = word.substr(5), base = own_folder;
      while (!word.empty() && (word.front() == '\\' || word.front() == '/')) word.erase(0, 1);
    }
    if (!word.empty() && (word.front() == '\\' || word.front() == '/')) return std::nullopt;
    if (word.find('%') != std::string::npos || word.find(':') != std::string::npos) return std::nullopt;
    std::replace(word.begin(), word.end(), '\\', '/');
    while (!word.empty() && word.back() == '/') word.pop_back();
    const auto joined = base.empty() ? word : word.empty() ? base : base + "/" + word;
    return joined.empty() ? std::optional<std::string>(std::string()) : steam::RelativeGamePath(joined, true);
  };
  const auto is_exe = [](const std::string& word) {
    return word.size() >= 4 && LowerAscii(word.substr(word.size() - 4)) == ".exe";
  };
  std::size_t start = 0;
  while (start < text.size()) {
    auto end = text.find_first_of("\r\n", start);
    if (end == std::string::npos) end = text.size();
    const auto line = text.substr(start, end - start);
    start = end + 1;
    // Words, and whether each was quoted (start's title is the first quoted one).
    std::vector<std::pair<std::string, bool>> words;
    for (std::size_t at = 0; at < line.size();) {
      if (line[at] == ' ' || line[at] == '\t') { ++at; continue; }
      if (line[at] == '"') {
        const auto close = line.find('"', at + 1);
        words.push_back({line.substr(at + 1, (close == std::string::npos ? line.size() : close) - at - 1), true});
        at = close == std::string::npos ? line.size() : close + 1;
      } else {
        const auto stop = line.find_first_of(" \t\"", at);
        words.push_back({line.substr(at, (stop == std::string::npos ? line.size() : stop) - at), false});
        at = stop == std::string::npos ? line.size() : stop;
      }
    }
    if (words.empty()) continue;
    auto command = LowerAscii(words.front().first);
    if (!command.empty() && command.front() == '@') command.erase(0, 1);
    if (command.empty() || command == "rem" || command.rfind("::", 0) == 0 || command == "echo" || command == "echo." ||
        command == "title" || command == "setlocal" || command == "endlocal" || command == "cls")
      continue;
    if (command == "cd" || command == "chdir" || command == "pushd") {
      std::size_t at = 1;
      if (at < words.size() && LowerAscii(words[at].first) == "/d") ++at;
      if (at >= words.size()) continue;
      const auto relative = path_of(words[at].first);
      if (!relative) return std::nullopt;
      if (relative->empty() || *relative == ".") {
        folder.clear();
        continue;
      }
      const auto on_disk = ResolveGamePath(install_root, *relative, true);
      if (!on_disk) return std::nullopt;
      folder = *on_disk;
      continue;
    }
    // The first line that runs anything decides: the game's program, or nothing.
    std::size_t at = 0;
    if (command == "start") {
      at = 1;
      if (at < words.size() && words[at].second && !is_exe(words[at].first)) ++at;  // the window title
      while (at < words.size() && !words[at].second && words[at].first.rfind('/', 0) == 0) ++at;  // /b, /wait, ...
    } else if (command == "call") {
      at = 1;
    }
    if (at >= words.size() || !is_exe(words[at].first)) return std::nullopt;
    const auto relative = path_of(words[at].first);
    const auto on_disk = relative && !relative->empty() ? ResolveGameFile(install_root, *relative) : std::nullopt;
    if (!on_disk || StartsTheGameOnly(*on_disk, ProbeGame(install_root, *on_disk, false))) return std::nullopt;
    std::string arguments;
    for (std::size_t word = at + 1; word < words.size(); ++word) {
      const auto& [value, quoted] = words[word];
      if (value.find('%') != std::string::npos || value.find_first_of("<>|&^") != std::string::npos) return std::nullopt;
      if (!arguments.empty()) arguments += ' ';
      arguments += quoted || value.find(' ') != std::string::npos ? "\"" + value + "\"" : value;
    }
    const auto program_slash = on_disk->rfind('/');
    const auto program_folder = program_slash == std::string::npos ? std::string() : on_disk->substr(0, program_slash);
    return BatchProgram{*on_disk, arguments,
                        folder == program_folder ? std::string() : folder.empty() ? std::string(".") : folder};
  }
  return std::nullopt;
}

}  // namespace

std::optional<std::string> LaunchWorkingFolder(const LaunchEntry& launch) {
  const auto executable = steam::RelativeGamePath(launch.executable);
  if (!executable) return std::nullopt;
  if (launch.working_directory.empty()) {
    if (launch.in_install_root) return std::string();
    const auto slash = executable->rfind('/');
    return slash == std::string::npos ? std::string() : executable->substr(0, slash);
  }
  const auto relative = steam::RelativeGamePath(launch.working_directory, true);
  if (!relative) return std::nullopt;
  return *relative == "." ? std::string() : *relative;
}

bool GenerateGameRecipe(std::uint32_t app_id, const std::string& name, const std::vector<LaunchEntry>& launches,
                        const std::string& install_root, GameRecipe* recipe, std::string* reason,
                        const KitCapabilities& kit, const RecipeChoices& choices, bool* refusal_soft,
                        GameRecipeDiagnostics* diagnostics) {
  return GenerateGameRecipe(GameId::Steam(app_id), app_id, name, launches, install_root, recipe, reason, kit, choices,
                            refusal_soft, diagnostics);
}


namespace {
// The DRM and anti-cheat a summary names that another program of the game had (#1418): what the game's files have, so
// the details page lists it, whichever program a recipe's summary was read from.
constexpr const char* kProtectionFacts[] = {"steam-stub", "easy-anti-cheat", "battleye"};
void AddProtectionFacts(std::string_view from, std::string* summary) {
  for (const char* fact : kProtectionFacts) {
    const auto space = summary->find(' ');
    if (space == std::string::npos || !SummaryHasFact(from, fact) || SummaryHasFact(*summary, fact)) continue;
    const auto facts = summary->substr(0, space);
    *summary = (facts == "unknown" ? std::string(fact) : facts + "," + fact) + summary->substr(space);
  }
}
}  // namespace

bool GenerateGameRecipe(const GameId& game, std::uint32_t runtime_number, const std::string& name,
                        const std::vector<LaunchEntry>& launches, const std::string& install_root, GameRecipe* recipe,
                        std::string* reason, const KitCapabilities& kit, const RecipeChoices& choices,
                        bool* refusal_soft, GameRecipeDiagnostics* diagnostics) {
  const auto fail = [&](std::string why, bool soft) {
    if (reason) *reason = std::move(why);
    if (refusal_soft) *refusal_soft = soft;
    return false;
  };
  GameRecipe out;
  out.id = playden::GeneratedRecipeId(game);
  out.version = 2;  // 2: graphics and engine arguments from the game's files
  out.app_id = runtime_number;
  if (game.store != Store::kSteam) out.game = game;
  out.name = name;
  std::string first_missing;
  std::string first_refusal;
  bool first_refusal_soft = false;
  // The player's program comes first; Steam's launch options follow as suggestions.
  std::vector<std::pair<LaunchEntry, bool>> candidates;
  if (!choices.program.empty()) candidates.push_back({LaunchEntry{"", "", choices.program, "", ""}, true});
  // A publisher's program (marked by its id) comes before Steam's and is started as named.
  if (!choices.publisher_program.empty())
    candidates.push_back({LaunchEntry{kPublisherEntryId, "", choices.publisher_program, "",
                                      choices.publisher_program_arguments}, false});
  for (const auto& launch : launches) {
    auto steam = launch;
    if (steam.id == kPublisherEntryId) steam.id.clear();
    candidates.push_back({std::move(steam), false});
  }
  // Steam's default only starts the game: the game's own program goes first, the launcher stays an
  // option with its Steam number.
  std::string game_program;
  bool looked_for_game = false;
  if (choices.program.empty() && choices.publisher_program.empty() && !launches.empty()) {
    const auto relative = steam::RelativeGamePath(launches.front().executable);
    const auto on_disk = relative ? ResolveGameFile(install_root, *relative) : std::nullopt;
    const auto why = on_disk && LowerAscii(on_disk->substr(on_disk->size() - std::min<std::size_t>(4, on_disk->size()))) == ".exe"
        ? WhyStartsTheGameOnly(*on_disk, ProbeGame(install_root, *on_disk, false))
        : std::string();
    if (!why.empty()) {
      looked_for_game = true;
      const auto game = GameInsteadOf(install_root, *on_disk, kit);
      if (game) {
        game_program = *game;
        candidates.insert(candidates.begin(), {LaunchEntry{"", "", *game, "", ""}, false});
      }
      if (diagnostics) {
        diagnostics->steam_default = *on_disk;
        diagnostics->steam_default_skipped_because = why;
        diagnostics->game_instead = game.value_or("");
      }
    }
  }
  int steam_entries = 0;
  // Steam's own entries are the last ones; the player's program and the game found instead of a
  // launcher come before them.
  const auto first_steam = candidates.size() - launches.size();
  std::size_t fallback_from = std::numeric_limits<std::size_t>::max();
  int fallback_stage = 0;  // 1: the batch file's program was tried, 2: the folder's too
  std::string store_default;
  std::string batch_program;
  bool source_moved = false;  // a Source game's 32-bit program gave way to its 64-bit one
  for (std::size_t index = 0;; ++index) {
    // None of the store's programs can start here and none was refused or missing: its program is a batch file
    // (Wonder Boy's wonderboy.cmd) or another the console can't start (Prison Architect on Epic, #1442). The game's own
    // program starts instead, as when the store's default only starts the game: the one the batch file starts, else
    // the one a launcher is replaced by (looked for only when the batch file's can't start, as it reads every program).
    if (index == candidates.size()) {
      if (!out.launch_entries.empty() || fallback_stage == 2) break;
      if (fallback_stage == 0) {
        if (looked_for_game || !first_refusal.empty() || !first_missing.empty() || launches.empty() ||
            !choices.program.empty() || !choices.publisher_program.empty())
          break;
        const auto relative = steam::RelativeGamePath(launches.front().executable);
        const auto on_disk = relative ? ResolveGameFile(install_root, *relative) : std::nullopt;
        // A batch file the store lists that isn't there is an incomplete download, as a missing program is.
        const auto extension = relative && relative->size() >= 4 ? LowerAscii(relative->substr(relative->size() - 4)) : "";
        if (!on_disk && (extension == ".cmd" || extension == ".bat")) {
          first_missing = *relative;
          break;
        }
        store_default = on_disk.value_or(std::string());
        if (diagnostics) {
          diagnostics->steam_default = store_default.empty() ? launches.front().executable : store_default;
          diagnostics->steam_default_skipped_because = "cannot-start";
          diagnostics->game_instead.clear();  // the one that starts, after the loop
        }
        fallback_from = candidates.size();
        fallback_stage = 1;
        if (const auto batch = on_disk ? ProgramBatchFileStarts(install_root, *on_disk) : std::nullopt) {
          batch_program = batch->program;
          candidates.push_back({LaunchEntry{"", "", batch->program, batch->working_directory, batch->arguments}, false});
        }
      }
      if (index == candidates.size()) {
        fallback_stage = 2;
        // The store's own program skipped for its arguments or folder is one of the game's programs too.
        const auto game = GameInsteadOf(install_root, store_default, kit, false);
        if (!game || *game == batch_program) break;
        candidates.push_back({LaunchEntry{"", "", *game, "", ""}, false});
      }
    }
    const auto& [launch, chosen] = candidates[index];
    const bool publisher = launch.id == kPublisherEntryId;
    const auto relative = steam::RelativeGamePath(launch.executable);
    if (!relative || relative->size() < 4 || LowerAscii(relative->substr(relative->size() - 4)) != ".exe") continue;
    if (HasControl(launch.arguments) || launch.arguments.size() > kProsperoMaxArgumentBytes / 2 ||
        !SplitProsperoArguments(launch.arguments, nullptr))
      continue;
    std::string working;
    // Steam starts an entry that names no folder in the install root (Slay the Spire runs
    // jre/bin/javaw.exe -jar desktop-1.0.jar); other programs start in their own folder.
    bool in_install_root = index >= first_steam && index < first_steam + launches.size();
    if (!launch.working_directory.empty()) {
      const auto directory = steam::RelativeGamePath(launch.working_directory, true);
      if (!directory) continue;
      // Steam names the folder as Windows sees it, in any case ("system" for System/, #844): the
      // title and Playden's own checks open it by its name on disk. A missing one stays as Steam names it.
      const auto folder = *directory == "." ? std::nullopt : ResolveGamePath(install_root, *directory, true);
      working = *directory == "." ? std::string() : folder.value_or(*directory);
      if (*directory == ".") in_install_root = true;  // the install root, named (a batch file that starts there)
    }
    auto on_disk = ResolveGameFile(install_root, *relative);
    if (!on_disk) {
      if (first_missing.empty()) first_missing = *relative;
      continue;
    }
    auto probe = ProbeGame(install_root, *on_disk);
    // A Unity bootstrap beside the player only starts the player as a child process, which the console cannot do: the
    // player starts instead, and its own files decide the defaults and any refusal. A program the player chose starts
    // as chosen, and a publisher's as named.
    if (!probe.unity_program.empty() && !chosen && !publisher) {
      on_disk = probe.unity_program;
      const auto folder = on_disk->rfind('/');
      working = folder == std::string::npos ? std::string() : on_disk->substr(0, folder);
      in_install_root = false;
      probe = ProbeGame(install_root, *on_disk);
    }
    // So does a Source game's 32-bit program beside <stem>_win64.exe (cstrike.exe, #791): it only starts the 64-bit
    // one. That one starts instead, in the same folder and with the same arguments.
    if (!probe.source_program.empty() && !chosen && !publisher) {
      on_disk = probe.source_program;
      probe = ProbeGame(install_root, *on_disk);
      source_moved = true;
    }
    RuntimeAbilities abilities;
    abilities.shared_sections = kit.shared_sections;
    abilities.wine_mono = kit.wine_mono;
    abilities.vkd3d_proton = kit.vkd3d_proton;
    abilities.driver_threads = kit.driver_threads;
    abilities.helper_process = kit.helper_process;
    abilities.steam_library_path = kit.steam_library_path;
    const auto defaults = DefaultsFor(probe, abilities);
    if (!defaults.refusal.empty() && !(defaults.refusal_soft && choices.try_anyway)) {
      if (first_refusal.empty()) first_refusal = defaults.refusal, first_refusal_soft = defaults.refusal_soft;
      if (diagnostics && probe.steam_stub && diagnostics->steam_stub_program.empty()) {
        diagnostics->steam_stub_program = *on_disk;
        diagnostics->steam_stub_detail = probe.steam_stub_detail;
      }
      continue;
    }
    // An Unreal root program only starts the real one as a child process, which the console cannot do.
    // A program the player chose is started as chosen.
    if (!probe.unreal_program.empty() && !chosen && !publisher) {
      on_disk = probe.unreal_program;
      const auto folder = on_disk->rfind('/');
      working = folder == std::string::npos ? std::string() : on_disk->substr(0, folder);
      in_install_root = false;
    }
    const auto architecture = ExecutableArchitecture(install_root + "/" + *on_disk);
    if (architecture.empty()) continue;
    // Steam may list a Source game's 64-bit program and the 32-bit one that now gives way to it (Team Fortress 2's
    // tf_win64.exe and tf.exe): the second would start the same program the same way, so it isn't listed twice.
    const auto listed_already = [&](const LaunchEntry& listed) {
      return listed.executable == *on_disk && listed.working_directory == working &&
             listed.arguments == CollapseSpaces(launch.arguments);
    };
    if (source_moved && std::any_of(out.launch_entries.begin(), out.launch_entries.end(), listed_already)) continue;
    if (out.launch_entries.empty()) {
      out.architecture = architecture;
      out.graphics = defaults.graphics;
      out.arguments = defaults.arguments;
      out.resolution_arguments = defaults.resolution_arguments;
      out.detected = defaults.summary;
      out.defaults_revision = DefaultsRevision(defaults.summary);
      // Most Steam games stop when the Steam client is missing; the emulator answers instead.
      // Steam CEG games need Valve's client (Online) and the Steam library folder to complete and answer STEAM_DRM_IPC.
      out.defaults["steam_features"] = defaults.steam_ceg ? "online" : "emulate";
      if (defaults.steam_ceg) out.defaults["steam_library_path"] = "steam";
      if (!defaults.environment.empty()) out.defaults["environment"] = defaults.environment;
      if (!defaults.d3d12.empty()) out.defaults["d3d12"] = defaults.d3d12;
      if (!defaults.cpu.empty()) out.defaults["cpu"] = defaults.cpu;
      if (!defaults.controller.empty()) out.defaults["controller"] = defaults.controller;
      if (!defaults.controller_layout.empty()) out.defaults["controller_layout"] = defaults.controller_layout;

    } else if (architecture != out.architecture) {
      continue;
    } else if (defaults.steam_ceg && !SummaryHasFact(out.detected, "steam-ceg")) {
      // A multi-entry game whose first entry is a non-CEG launcher (Aliens vs. Predator's AvP_Launcher.exe in front
      // of AvP.exe and AvP_DX11.exe) still needs the CEG host, Online mode and the Steam library folder.
      const auto space = out.detected.find(' ');
      if (space != std::string::npos) {
        const auto facts = out.detected.substr(0, space);
        out.detected = (facts == "unknown" ? std::string("steam-ceg") : facts + ",steam-ceg") + out.detected.substr(space);
      }
      out.defaults["steam_features"] = "online";
      out.defaults["steam_library_path"] = "steam";
    }
    // What another entry's program came with (BattlEye beside a multiplayer program behind a single-player one) is
    // in the game's files too: the details page lists it (#1418).
    if (!out.launch_entries.empty()) AddProtectionFacts(defaults.summary, &out.detected);
    LaunchEntry entry;
    entry.id = chosen ? std::string(kProgramEntryId)
               : publisher ? std::string(kPublisherEntryId)
                      : out.launch_entries.empty() &&
                              (index >= fallback_from || (!game_program.empty() && launch.executable == game_program))
                      ? std::string(kGameEntryId)
                      : "launch-" + std::to_string(++steam_entries);
    const auto slash = on_disk->rfind('/');
    entry.label = !launch.label.empty() ? launch.label
                                        : slash == std::string::npos ? *on_disk : on_disk->substr(slash + 1);
    entry.label.erase(std::remove_if(entry.label.begin(), entry.label.end(),
                                     [](char value) { return HasControl(std::string_view(&value, 1)); }),
                      entry.label.end());
    if (entry.label.size() > 120) entry.label.resize(120);
    entry.executable = *on_disk;
    entry.working_directory = working;
    // Only when it differs from the program's own folder, so recipes of games in the root stay as they were.
    entry.in_install_root = in_install_root && working.empty() && on_disk->find('/') != std::string::npos;
    entry.arguments = CollapseSpaces(launch.arguments);
    out.launch_entries.push_back(std::move(entry));
  }
  if (diagnostics && fallback_from != std::numeric_limits<std::size_t>::max() && !out.launch_entries.empty())
    diagnostics->game_instead = out.launch_entries.front().executable;
  if (out.launch_entries.empty()) {
    if (!first_refusal.empty()) return fail(first_refusal, first_refusal_soft);
    // Choosing a program in Game settings gets past both of these.
    // A game from another store names that store: its programs come from its own install files, not from Steam. An
    // imported game keeps Steam's sentence, as before.
    const std::string lister =
        game.store == Store::kSteam || game.store == Store::kLocal ? "Steam" : std::string(Traits(game.store).name);
    return fail(first_missing.empty() ? lister + " lists no Windows program this console can start for this game."
                                      : "The game's program " + first_missing + " is missing; verify the download.",
                true);
  }
  ApplyGameDefaults(&out);
  // Round trip so a generated recipe obeys the same rules as a shipped one.
  GameRecipe checked;
  std::string why;
  if (!ParseGameRecipe(SerializeGameRecipe(out), &checked, &why))
    return fail("Playden could not set up this game: " + why, false);
  *recipe = std::move(checked);
  return true;
}

std::optional<std::string> ProgramInsteadOfSteamDefault(const GameRecipe& recipe, const LaunchEntry* current) {
  if (!current) current = recipe.launch_entries.empty() ? nullptr : &recipe.launch_entries.front();
  if (!IsGeneratedRecipeId(recipe.id) || !current || current->id != kGameEntryId) return std::nullopt;
  return current->executable;
}

namespace {

// A 32-bit program that runs Watcom's runtime gets Translator from DefaultsFor, but only recipes set up since then have
// it: one set up before keeps Native and crashes at start (Fallout; Jedi Knight, whose smackw32.DLL is Watcom's, #1162).
// Only "cpu" is added, so the engine's other defaults stay as they were set up. The PE headers of the program and of the
// libraries it loads from its folder are read on each Play while the recipe has neither the default nor the fact.
bool MayNeedWatcomTranslator(const GameRecipe& recipe) {
  return recipe.architecture == "pe32" && !recipe.defaults.count("cpu") && !SummaryHasFact(recipe.detected, "watcom");
}
bool AddWatcomTranslator(const std::string& install_root, const std::string& on_disk, GameRecipe* recipe) {
  if (!MayNeedWatcomTranslator(*recipe) || !WatcomProgram(install_root + "/" + on_disk)) return false;
  recipe->defaults["cpu"] = "translator";
  const auto space = recipe->detected.find(' ');
  auto facts = recipe->detected.substr(0, space);
  const auto rest = space == std::string::npos ? std::string() : recipe->detected.substr(space);
  facts = facts.empty() || facts == "unknown" ? std::string("watcom") : facts + ",watcom";
  recipe->detected = facts + rest;
  return true;
}
// Steam's program now only starts the game (a .NET launcher once taken for an XNA game: Borderlands 2's 2K launcher):
// the game's own program goes first, found and set up as a new setup finds it. Steam's entries stay as they were,
// after it: their ids may be the player's saved choice, and their folders are as the setup made them. False when the
// first program is the player's pick or the game itself, or no game program is found.
bool StartGameProgramFirst(const std::string& install_root, const std::string& on_disk, const GameProbe& probe,
                           const KitCapabilities& kit, GameRecipe* recipe) {
  if (recipe->launch_entries.front().id.rfind("launch-", 0) != 0 || WhyStartsTheGameOnly(on_disk, probe).empty())
    return false;
  std::vector<LaunchEntry> steam;
  for (const auto& entry : recipe->launch_entries)
    if (entry.id.rfind("launch-", 0) == 0) steam.push_back(entry);
  GameRecipe remade;
  std::string why;
  const auto kept = [&] {
    return static_cast<std::size_t>(std::count_if(remade.launch_entries.begin(), remade.launch_entries.end(),
                                                  [](const LaunchEntry& entry) {
                                                    return entry.id.rfind("launch-", 0) == 0;
                                                  }));
  };
  if (steam.size() != recipe->launch_entries.size() ||
      !GenerateGameRecipe(RecipeGame(*recipe), recipe->app_id, recipe->name, steam, install_root, &remade, &why, kit) ||
      remade.id != recipe->id || remade.launch_entries.front().id != "game" || kept() != steam.size())
    return false;
  auto healed = remade;
  healed.launch_entries.resize(1);
  healed.launch_entries.insert(healed.launch_entries.end(), steam.begin(), steam.end());
  GameRecipe checked;
  if (!ParseGameRecipe(SerializeGameRecipe(healed), &checked, &why)) return false;
  *recipe = std::move(checked);
  return true;
}
// The program started instead of Steam's is one of Unreal's build tools (UnrealLightmass.exe, picked before they were
// skipped: ENSLAVED, #934): the programs are chosen again from Steam's entries, which keep their ids and folders, as a
// new setup chooses them, so Steam's program starts when it is the game. What the recipe set up for the game (graphics,
// arguments) stays: a player who picked Steam's program by hand already starts it with those, and A Story About My
// Uncle's Unreal 3 program stops at once with the -dx11 a new setup gives a *-Shipping.exe. False when the first
// program is anything else, or the setup fails, starts a program of another architecture or a build tool again.
bool StartWithoutBuildTool(const std::string& install_root, const KitCapabilities& kit, GameRecipe* recipe) {
  if (recipe->launch_entries.front().id != "game" ||
      WhyStartsTheGameOnly(recipe->launch_entries.front().executable, GameProbe{}) != "build-tool")
    return false;
  std::vector<LaunchEntry> steam(recipe->launch_entries.begin() + 1, recipe->launch_entries.end());
  if (steam.empty() || std::any_of(steam.begin(), steam.end(), [](const LaunchEntry& entry) {
        return entry.id.rfind("launch-", 0) != 0;
      }))
    return false;
  GameRecipe remade;
  std::string why;
  if (!GenerateGameRecipe(RecipeGame(*recipe), recipe->app_id, recipe->name, steam, install_root, &remade, &why, kit) ||
      remade.id != recipe->id)
    return false;
  const bool game_first = remade.launch_entries.front().id == "game";
  if (remade.launch_entries.size() != steam.size() + (game_first ? 1 : 0) ||
      remade.architecture != recipe->architecture ||
      WhyStartsTheGameOnly(remade.launch_entries.front().executable, GameProbe{}) == "build-tool")
    return false;
  auto healed = *recipe;
  healed.launch_entries.assign(remade.launch_entries.begin(), remade.launch_entries.begin() + (game_first ? 1 : 0));
  healed.launch_entries.insert(healed.launch_entries.end(), steam.begin(), steam.end());
  GameRecipe checked;
  if (!ParseGameRecipe(SerializeGameRecipe(healed), &checked, &why)) return false;
  *recipe = std::move(checked);
  return true;
}
// A recipe generated before Source games skipped their 32-bit program (Counter-Strike: Source's cstrike.exe, #791)
// starts it, and it only starts <stem>_win64.exe as a child process, which the console cannot do. Each of Steam's
// entries whose program has a 64-bit one beside it (SourceGameProgram) moves to that one, in the same folder with the
// same arguments, and the recipe becomes 64-bit. Only when the first entry moves, every entry is then a 64-bit program
// and the new first one isn't refused; the player's own program and a publisher's are never moved, so a recipe with a
// 32-bit one stays as it is. The new first program, or empty when nothing moved.
std::string MoveToSourceWin64(const std::string& install_root, const KitCapabilities& kit, GameRecipe* recipe) {
  const auto steams = [](const LaunchEntry& entry) {
    return entry.id != kProgramEntryId && entry.id != kPublisherEntryId;
  };
  if (!steams(recipe->launch_entries.front())) return {};
  auto entries = recipe->launch_entries;
  std::vector<std::string> programs;
  for (auto& entry : entries) {
    const auto relative = steam::RelativeGamePath(entry.executable);
    auto on_disk = relative ? ResolveGameFile(install_root, *relative) : std::nullopt;
    if (!on_disk) return {};
    if (steams(entry))
      if (auto program = SourceGameProgram(install_root, *on_disk); !program.empty()) {
        entry.executable = program;
        on_disk = std::move(program);
      }
    if (ExecutableArchitecture(install_root + "/" + *on_disk) != "pe64") return {};
    programs.push_back(*on_disk);
  }
  if (entries.front().executable == recipe->launch_entries.front().executable) return {};
  RuntimeAbilities abilities;
  abilities.shared_sections = kit.shared_sections;
  abilities.wine_mono = kit.wine_mono;
  abilities.vkd3d_proton = kit.vkd3d_proton;
  abilities.driver_threads = kit.driver_threads;
  abilities.helper_process = kit.helper_process;
  abilities.steam_library_path = kit.steam_library_path;
  if (!DefaultsFor(ProbeGame(install_root, programs.front()), abilities).refusal.empty()) return {};
  recipe->launch_entries = std::move(entries);
  recipe->architecture = "pe64";
  return programs.front();
}
}  // namespace

namespace {
bool ApplyGameSteamFeatures(std::uint32_t steam_app, GameRecipe* recipe) {
  // Quantum Break puts a pirate's eye patch on its hero when steam_api64.dll isn't the one it shipped with. Not Game's own
  // files: with no Steam account to name its save folder, the game saves elsewhere and doesn't find earlier saves.
  static const std::map<std::uint32_t, const char*> games = {{474960, "steamclient"}};
  const auto found = games.find(steam_app);
  const auto features = recipe->defaults.find("steam_features");
  if (found == games.end() || features == recipe->defaults.end() || features->second != "emulate") return false;
  features->second = found->second;
  return true;
}

bool ApplyGameVideoDecoding(std::uint32_t steam_app, GameRecipe* recipe) {
  // Drunken Goddess Reflux draws with Direct3D 11 and every video was solid green (Video decoding, above). Not for every
  // Unreal 5 game cooked with Shader Model 5 only: one whose project leaves Direct3D 11 out needs vkd3d-proton, and the
  // files don't say. Nor for this one once an update moves it to Direct3D 12 (Shader Model 6).
  if (steam_app != 4150720 || recipe->detected.rfind("unreal5", 0) != 0 || SummaryHasFact(recipe->detected, "dx12"))
    return false;
  return recipe->defaults.emplace("video_decoding", "memory").second;
}

}  // namespace

bool ApplyGameDefaults(GameRecipe* recipe) {
  if (!IsGeneratedRecipeId(recipe->id)) return false;
  const auto steam_app = RecipeGame(*recipe).steam_app().value_or(0);
  const bool features = ApplyGameSteamFeatures(steam_app, recipe);
  return ApplyGameVideoDecoding(steam_app, recipe) || features;
}

bool RefreshRecipeDefaults(const std::string& install_root, const KitCapabilities& kit, GameRecipe* recipe) {
  if (!IsGeneratedRecipeId(recipe->id) || recipe->launch_entries.empty()) return false;
  if (StartWithoutBuildTool(install_root, kit, recipe)) return true;
  const auto relative = steam::RelativeGamePath(recipe->launch_entries.front().executable);
  auto on_disk = relative ? ResolveGameFile(install_root, *relative) : std::nullopt;
  if (!on_disk) return false;
  // A recipe generated before Unity bootstraps were skipped starts one, which stops at once (SUPERHOT, #755): it
  // starts the Unity player now. A generated recipe's programs are Steam's; the player's own pick is kept apart.
  // Its architecture follows the player; one that can't be read now stays as it is until the next Play.
  bool moved = false;
  if (const auto player = recipe->launch_entries.front().id == kProgramEntryId ? std::string()
                                                                                : UnityGameProgram(install_root, *on_disk);
      !player.empty()) {
    if (const auto architecture = ExecutableArchitecture(install_root + "/" + player); !architecture.empty()) {
      auto& entry = recipe->launch_entries.front();
      const auto folder = player.rfind('/');
      entry.executable = player;
      entry.working_directory = folder == std::string::npos ? std::string() : player.substr(0, folder);
      entry.in_install_root = false;
      recipe->architecture = architecture;
      on_disk = player;
      moved = true;
    }
  } else if (const auto source = MoveToSourceWin64(install_root, kit, recipe); !source.empty()) {
    on_disk = source;
    moved = true;
  }
  bool current = recipe->defaults_revision >= DefaultsRevision(recipe->detected);
  // Unreal's detection narrowed (DefaultsRevision 1): only a program taken for Unreal's for an "engine" folder beside it
  // (Cyberpunk 2077, #1163) is read again. A real Unreal game keeps what it was set up with, and takes the revision once.
  const auto engine = std::string_view(recipe->detected).substr(0, recipe->detected.find_first_of(", "));
  if (!current && (engine == "unreal" || engine == "unreal5") && !TakenForUnrealBefore(install_root, *on_disk)) {
    // Unreal 5 (DefaultsRevision 2): one set up on vkd3d-proton and cooked with Shader Model 5 only starts without
    // -dx12, on the renderer its project picks, as a new setup does. -dx12 stopped one whose project leaves Direct3D 12
    // out before its first frame (Drunken Goddess Reflux, #1526).
    if (const auto d3d12 = recipe->defaults.find("d3d12"); engine == "unreal5" && recipe->defaults_revision < 2 &&
                                                          d3d12 != recipe->defaults.end() &&
                                                          d3d12->second == "vkd3d-proton" && recipe->arguments == "-dx11" &&
                                                          ProbeGame(install_root, *on_disk).unreal_sm5_only) {
      recipe->arguments.clear();
      // The summary says which renderer an Unreal 5 game starts on (DefaultsFor).
      const auto space = recipe->detected.find(' ');
      const auto facts_end = space == std::string::npos ? recipe->detected.size() : space;
      for (std::size_t at = recipe->detected.find(",dx12"); at != std::string::npos && at < facts_end;
           at = recipe->detected.find(",dx12", at + 1))
        if (at + 5 == facts_end || recipe->detected[at + 5] == ',') {
          recipe->detected.replace(at, 5, ",dx11-12");
          break;
        }
    }
    recipe->defaults_revision = DefaultsRevision(recipe->detected);
    current = moved = true;
  }
  // A program with no engine and nothing it draws (DefaultsRevision 1): one that imports a Qt web view only starts the
  // game (Fahrenheit Remastered's Aspyr launcher, #1197), so it's read once for the game's own program to start
  // first. Ren'Py's games had no engine either (DefaultsRevision 2: Roadwarden, #960): one takes Ren'Py's defaults, and
  // MonoGame's DesktopGL build its own (DefaultsRevision 3: Stardew Valley, #1224), and ScummVM its own (DefaultsRevision
  // 4: Myst: Masterpiece Edition, #440), and a .NET program beside FNA.dll XNA's (DefaultsRevision 5: Amorous, #1564).
  // Any other keeps what it was set up with and takes the revision.
  std::optional<GameProbe> probed;
  if (!current && engine == "unknown") {
    probed = ProbeGame(install_root, *on_disk);
    if (recipe->defaults_revision < 1 && StartGameProgramFirst(install_root, *on_disk, *probed, kit, recipe)) return true;
    if (probed->engine != "renpy" && probed->engine != "monogame" && probed->engine != "scummvm" &&
        probed->engine != "xna") {
      recipe->defaults_revision = DefaultsRevision(recipe->detected);
      current = moved = true;
    }
  }
  // One-time upgrade for generated recipes created before Steam CEG support (e.g. a completed binary or a
  // launcher-fronted multi-entry install whose first entry is not CEG): adds steam-ceg, Online and Steam library
  // folder without disturbing player overrides.
  const auto add_steam_ceg = [&]() -> bool {
    if (!kit.helper_process || !kit.steam_library_path || SummaryHasFact(recipe->detected, "steam-ceg")) return false;
    if (FindSteamCegExecutables(install_root).empty()) return false;
    const auto space = recipe->detected.find(' ');
    if (space != std::string::npos) {
      const auto facts = recipe->detected.substr(0, space);
      recipe->detected = (facts == "unknown" ? std::string("steam-ceg") : facts + ",steam-ceg") +
                         recipe->detected.substr(space);
    } else if (recipe->detected.empty()) {
      recipe->detected = "steam-ceg graphics=" + recipe->graphics;
    }
    recipe->defaults["steam_features"] = "online";
    recipe->defaults["steam_library_path"] = "steam";
    return true;
  };
  // A GoldSrc game set up before GoldSrc was detected (Counter-Strike, #739) had no engine: it takes GoldSrc's controls
  // once, and nothing else. Only hl.exe is looked at, so other games don't list their folder at each Play.
  const auto add_goldsrc = [&]() -> bool {
    const auto slash = on_disk->rfind('/');
    if (LowerAscii(slash == std::string::npos ? *on_disk : on_disk->substr(slash + 1)) != "hl.exe") return false;
    // Only a recipe set up with no engine: its summary starts with a graphics library, or says unknown.
    static const std::set<std::string_view> no_engine = {"unknown", "ddraw", "opengl", "d3d8",  "d3d9",  "d3d10",
                                                         "d3d11",   "dxgi",  "d3d12",  "vulkan"};
    if (!no_engine.count(engine) || !GoldSrcProgram(install_root, *on_disk)) return false;
    // As ProbeGame decides: Source's bin/engine.dll comes before GoldSrc's files.
    if (ProbeGame(install_root, *on_disk, false).engine != "goldsrc") return false;
    const auto space = recipe->detected.find(' ');
    if (space == std::string::npos) return false;
    const auto facts = recipe->detected.substr(0, space);
    recipe->detected = (facts == "unknown" ? std::string("goldsrc") : "goldsrc," + facts) + recipe->detected.substr(space);
    recipe->defaults_revision = DefaultsRevision(recipe->detected);
    const auto layout = GoldSrcControllerLayout();
    if (layout.empty()) return true;
    recipe->defaults["controller"] = "keyboard";
    recipe->defaults["controller_layout"] = layout;
    return true;
  };
  if (current) {
    const bool watcom = MayNeedWatcomTranslator(*recipe) && AddWatcomTranslator(install_root, *on_disk, recipe);
    const bool ceg = add_steam_ceg();
    const bool goldsrc = add_goldsrc();
    return watcom || ceg || goldsrc || moved;
  }
  const auto probe = probed ? *probed : ProbeGame(install_root, *on_disk);
  if (StartGameProgramFirst(install_root, *on_disk, probe, kit, recipe)) return true;
  RuntimeAbilities abilities;
  abilities.shared_sections = kit.shared_sections;
  abilities.wine_mono = kit.wine_mono;
  abilities.vkd3d_proton = kit.vkd3d_proton;
  abilities.driver_threads = kit.driver_threads;
  abilities.helper_process = kit.helper_process;
  abilities.steam_library_path = kit.steam_library_path;
  const auto defaults = DefaultsFor(probe, abilities);
  auto refreshed = *recipe;
  refreshed.graphics = defaults.graphics;
  refreshed.arguments = defaults.arguments;
  refreshed.resolution_arguments = defaults.resolution_arguments;
  refreshed.detected = defaults.summary;
  // Read from one program: what the recipe's other programs had stays (AddProtectionFacts).
  AddProtectionFacts(recipe->detected, &refreshed.detected);
  refreshed.defaults_revision = DefaultsRevision(defaults.summary);
  if (defaults.steam_ceg) {
    refreshed.defaults["steam_features"] = "online";
    refreshed.defaults["steam_library_path"] = "steam";
  }
  if (defaults.environment.empty()) refreshed.defaults.erase("environment");
  else refreshed.defaults["environment"] = defaults.environment;
  if (defaults.d3d12.empty()) refreshed.defaults.erase("d3d12");
  else refreshed.defaults["d3d12"] = defaults.d3d12;
  if (defaults.cpu.empty()) refreshed.defaults.erase("cpu");
  else refreshed.defaults["cpu"] = defaults.cpu;
  if (!defaults.controller.empty()) refreshed.defaults["controller"] = defaults.controller;
  if (!defaults.controller_layout.empty()) refreshed.defaults["controller_layout"] = defaults.controller_layout;
  // The files no longer show this engine (an update changed it): that's for the files-changed path, not this one.
  if (std::string_view(defaults.summary).substr(0, defaults.summary.find_first_of(", ")) != engine) {
    // XNA's marks narrowed (DefaultsRevision 1): a program that no longer counts as XNA and has no game to start in
    // its place (one the player chose) keeps what it was set up with, and isn't read again at each Play.
    if (engine == "xna") {
      recipe->defaults_revision = DefaultsRevision(recipe->detected);
      return true;
    }
    // Unreal's detection narrowed (DefaultsRevision 1): a program taken for Unreal's only for an "engine" folder beside
    // it (Cyberpunk 2077, #1163) takes the defaults its own files give, without -dx11. A game with no engine gets here
    // only as Ren'Py, MonoGame, ScummVM or XNA, which takes its defaults.
    if (engine != "unreal" && engine != "unreal5" && engine != "unknown") return moved;
  }
  *recipe = std::move(refreshed);
  return true;
}

std::string GameProgramArchitecture(const std::string& install_root, const std::string& relative) {
  const auto path = steam::RelativeGamePath(relative);
  if (!path) return {};
  const auto on_disk = ResolveGameFile(install_root, *path);
  return on_disk ? ExecutableArchitecture(install_root + "/" + *on_disk) : std::string();
}

std::string GameProgramRefusal(const std::string& install_root, const std::string& relative, const KitCapabilities& kit,
                               bool try_anyway) {
  const auto path = steam::RelativeGamePath(relative);
  const auto on_disk = path ? ResolveGameFile(install_root, *path) : std::nullopt;
  if (!on_disk) return "The program " + relative + " is missing.";
  RuntimeAbilities abilities;
  abilities.shared_sections = kit.shared_sections;
  abilities.wine_mono = kit.wine_mono;
  abilities.vkd3d_proton = kit.vkd3d_proton;
  abilities.driver_threads = kit.driver_threads;
  abilities.helper_process = kit.helper_process;
  abilities.steam_library_path = kit.steam_library_path;
  const auto defaults = DefaultsFor(ProbeGame(install_root, *on_disk), abilities);
  return defaults.refusal_soft && try_anyway ? std::string() : defaults.refusal;
}

std::vector<std::string> ListGameExecutables(const std::string& install_root, std::size_t limit) {
  namespace fs = std::filesystem;
  // Installers and redistributables the game ships next to itself are never the game.
  static const std::set<std::string> skipped = {"_commonredist", "__installer", "redist", "redistributables",
                                                "directx", "vcredist", "dotnet", "support", "$pluginsdir"};
  std::vector<std::string> found;
  std::vector<std::pair<std::string, int>> folders = {{"", 0}};
  constexpr int kMaxDepth = 6;
  constexpr std::size_t kMaxEntries = 4096;
  std::size_t seen = 0;
  for (std::size_t next = 0; next < folders.size() && found.size() < limit; ++next) {
    const auto [folder, depth] = folders[next];
    std::vector<std::string> names;
    std::error_code error;
    for (fs::directory_iterator it(fs::path(install_root) / folder, error), last;
         !error && it != last && seen < kMaxEntries; it.increment(error), ++seen)
      names.push_back(it->path().filename().string());
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
      return LowerAscii(a) < LowerAscii(b);
    });
    for (const auto& name : names) {
      const auto relative = folder.empty() ? name : folder + "/" + name;
      const auto status = fs::symlink_status(fs::path(install_root) / relative, error);
      if (error || fs::is_symlink(status)) continue;
      if (fs::is_directory(status)) {
        if (depth < kMaxDepth && !skipped.count(LowerAscii(name)) && name.front() != '.')
          folders.push_back({relative, depth + 1});
      } else if (fs::is_regular_file(status) && name.size() > 4 &&
                 LowerAscii(name.substr(name.size() - 4)) == ".exe" && found.size() < limit) {
        found.push_back(relative);
      }
    }
  }
  return found;
}

std::vector<GameProgram> ListGamePrograms(const std::string& install_root, const KitCapabilities& kit) {
  const auto found = ListGameExecutables(install_root, kMaxGamePrograms);
  std::vector<GameProgram> programs;
  RuntimeAbilities abilities;
  abilities.shared_sections = kit.shared_sections;
  abilities.wine_mono = kit.wine_mono;
  abilities.vkd3d_proton = kit.vkd3d_proton;
  abilities.driver_threads = kit.driver_threads;
  abilities.helper_process = kit.helper_process;
  abilities.steam_library_path = kit.steam_library_path;
  for (const auto& relative : found) {
    GameProgram program;
    program.path = relative;
    program.architecture = ExecutableArchitecture(install_root + "/" + relative);
    if (!program.architecture.empty()) {
      const auto probe = ProbeGame(install_root, relative, false);
      const auto defaults = DefaultsFor(probe, abilities);
      program.refusal = defaults.refusal;
      program.refusal_soft = defaults.refusal_soft;
      program.detected = defaults.summary;
      program.steam_stub = probe.steam_stub;
      program.steam_stub_supported = probe.steam_stub_supported;
      program.steam_stub_detail = probe.steam_stub_detail;
      program.console_program = probe.console_program;
      // The player sees which SteamStub form it is ("3.1 x86 with flags 0x4"), so a report names it.
      if (probe.steam_stub && !probe.steam_stub_supported && !probe.steam_ceg && !probe.steam_stub_detail.empty() &&
          !program.refusal.empty() && program.refusal.back() == '.')
        program.refusal.insert(program.refusal.size() - 1, " (SteamStub " + probe.steam_stub_detail + ")");
    }
    programs.push_back(std::move(program));
  }
  return programs;
}

namespace {

bool ReadSmallFile(const std::string& path, std::string* text) {
  const std::filesystem::path value(path);
  auto directory = ManagedDirectory::Open(value.parent_path(), DirectoryPolicy::kApprovedTree);
  if (!directory) return false;
  const int file = directory->OpenRegularFile(value.filename().string());
  if (file < 0) return false;
  struct stat before {}, after {};
  if (::fstat(file, &before) != 0) { ::close(file); return false; }
  text->clear();
  char buffer[4096];
  bool valid = true;
  while (valid) {
    const auto count = ::read(file, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || text->size() + static_cast<std::size_t>(count) > 256u * 1024u) {
      valid = false;
      break;
    }
    if (!count) break;
    text->append(buffer, static_cast<std::size_t>(count));
  }
  const bool unchanged = ::fstat(file, &after) == 0 &&
      before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
      before.st_uid == after.st_uid && before.st_mode == after.st_mode &&
      before.st_size == after.st_size && before.st_mtime == after.st_mtime &&
      before.st_ctime == after.st_ctime;
  return ::close(file) == 0 && valid && unchanged && directory->Validate();
}

std::optional<ManagedDirectory> OpenSafeParent(const std::string& path,
                                               DirectoryPolicy policy,
                                               std::string* name) {
  const std::filesystem::path value(path);
  *name = value.filename().string();
  if (name->empty()) { errno = EINVAL; return std::nullopt; }
  return ManagedDirectory::Open(value.parent_path(), policy);
}

std::optional<ManagedDirectory> OpenLaunchDirectory(const LaunchEntry& launch,
                                                     const std::string& install_root) {
  const auto folder = LaunchWorkingFolder(launch);
  if (!folder) return std::nullopt;
  const auto& working = *folder;
  auto directory = ManagedDirectory::Open(install_root, DirectoryPolicy::kApprovedTree);
  if (!directory) return std::nullopt;
  for (std::size_t start = 0; start < working.size();) {
    const auto slash = working.find('/', start);
    const auto component = working.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    auto next = directory->OpenChild(component, DirectoryPolicy::kApprovedTree);
    if (!next) return std::nullopt;
    directory = std::move(next);
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return directory;
}

enum class RelativeRead { kMissing, kPresent, kError };

// Why ReadRegularAt gave kError: the step that failed and its errno (0 where the step sets none).
struct ReadFailure {
  const char* step = "";
  int error = 0;
};

RelativeRead ReadRegularAt(const ManagedDirectory& directory, const char* name,
                           std::size_t maximum, std::string* text,
                           mode_t* mode = nullptr, bool private_file = false,
                           ReadFailure* failure = nullptr) {
  const auto fail = [&](const char* step, int error, int file) {
    if (file >= 0) ::close(file);
    if (failure) *failure = {step, error};
    return RelativeRead::kError;
  };
  const int file = directory.OpenRegularFile(name, private_file);
  if (file < 0) return errno == ENOENT ? RelativeRead::kMissing : fail("open", errno, -1);
  struct stat status {}, after {};
  if (::fstat(file, &status) != 0) return fail("stat", errno, file);
  if (!S_ISREG(status.st_mode)) return fail("not a regular file", 0, file);
  if (private_file && status.st_uid != ::geteuid()) return fail("owner", EACCES, file);
  if (mode) *mode = status.st_mode & 0777;
  text->clear();
  char buffer[4096];
  while (true) {
    const auto count = ::read(file, buffer, sizeof(buffer));
    if (count < 0) return fail("read", errno, file);
    if (count == 0) break;
    if (text->size() + static_cast<std::size_t>(count) > maximum) return fail("size", EFBIG, file);
    text->append(buffer, static_cast<std::size_t>(count));
  }
  if (::fstat(file, &after) != 0) return fail("final stat", errno, file);
  const bool unchanged =
      status.st_dev == after.st_dev && status.st_ino == after.st_ino &&
      status.st_uid == after.st_uid && status.st_mode == after.st_mode &&
      status.st_size == after.st_size && status.st_mtime == after.st_mtime &&
      status.st_ctime == after.st_ctime;
  if (::close(file) != 0) return fail("close", errno, -1);
  if (!unchanged) return fail("changed while read", 0, -1);
  if (!directory.Validate()) return fail("folder check", errno, -1);
  return RelativeRead::kPresent;
}

bool WriteAtomicAt(const ManagedDirectory& directory, const char* name,
                   const std::string& text, mode_t new_mode,
                   bool preserve_existing_mode = false,
                   bool private_file = false,
                   bool replace_existing = true,
                   bool replace_any_owner = false) {
  mode_t mode = new_mode;
  struct stat status {};
  if (directory.InspectChild(name, &status)) {
    if (!S_ISREG(status.st_mode)) return false;
    if (private_file && !replace_any_owner && status.st_uid != ::geteuid()) {
      errno = EACCES;
      return false;
    }
    if (preserve_existing_mode) mode = status.st_mode & 0777;
  } else if (errno != ENOENT) return false;
  static std::atomic<std::uint64_t> sequence{0};
  const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
  std::string temporary;
  int file = -1;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    const auto serial = sequence.fetch_add(1, std::memory_order_relaxed);
    temporary = std::string(name) + ".playden-tmp-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
                std::to_string(static_cast<long long>(tick)) + "-" + std::to_string(serial);
    file = directory.CreateExclusiveFile(temporary, mode);
    if (file >= 0) break;
    if (errno != EEXIST) return false;
  }
  if (file < 0) return false;
  if (::fchmod(file, mode) != 0) {
    ::close(file);
    directory.RemoveRegularFile(temporary);
    return false;
  }
  std::size_t written = 0;
  while (written < text.size()) {
    const auto count = ::write(file, text.data() + written, text.size() - written);
    if (count <= 0) break;
    written += static_cast<std::size_t>(count);
  }
  const bool synced = written == text.size() && ::fsync(file) == 0;
  const bool closed = ::close(file) == 0;
  if (!synced || !closed ||
      !directory.RenameChild(temporary, directory, name, replace_existing,
                             replace_any_owner ? ManagedDirectory::RenameOwners::kReplaceAnyOwner
                                               : ManagedDirectory::RenameOwners::kOwn)) {
    directory.RemoveRegularFile(temporary);
    return false;
  }
  return directory.Sync();
}

// A record's key: ToKey's form, or digits with leading zeros, which earlier Playdens read as that
// Steam app ID (they never wrote them).
std::optional<GameId> SettingsKey(const std::string& key) {
  if (const auto id = ParseKey(key)) return id;
  std::uint32_t app_id = 0;
  const auto parsed = std::from_chars(key.data(), key.data() + key.size(), app_id);
  if (key.empty() || parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size() || app_id == 0)
    return std::nullopt;
  return GameId::Steam(app_id);
}

bool ParseSettingsFile(std::string_view text,
                       std::map<GameId, GameSettingsRecord>* records) {
  const auto root = storage_json::Parse(text);
  const auto* version = root ? root->Find("version") : nullptr;
  const auto* games = root ? root->Find("games") : nullptr;
  if (!root || !root->is_object() || !version || version->AsUint64() != 1 ||
      !games || !games->is_object()) return false;
  records->clear();
  for (const auto& [key, value] : games->object()) {
    const auto id = SettingsKey(key);
    GameSettingsRecord record;
    if (!id || !RecordFromValue(value, &record)) continue;
    (*records)[*id] = std::move(record);
  }
  return true;
}

std::string SerializeSettingsFile(
    const std::map<GameId, GameSettingsRecord>& records) {
  std::string text = "{\"version\":1,\"games\":{";
  bool first = true;
  for (const auto& [id, record] : records) {
    if (!id.valid() || (record.preset_id.empty() && record.overrides.empty() && record.revision == 0 &&
                         !record.steam_app_id && record.steam_launch.empty() && record.community_recipe.id.empty() &&
                         record.shared_recipe.submission_id.empty()))
      continue;
    if (!first) text += ",";
    first = false;
    text += "\"" + ToKey(id) + "\":" + SerializeGameSettingsRecord(record);
  }
  return text + "}}\n";
}

}  // namespace

bool LoadSettingsData(const std::string& runtime_dir, std::vector<SettingsPreset>* presets,
                      std::vector<GameRecipe>* recipes, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  std::string text;
  if (!ReadSmallFile(runtime_dir + "/presets.json", &text)) return fail("cannot read presets.json");
  if (!ParseSettingsPresets(text, presets, reason)) return false;
  recipes->clear();
  if (!ReadSmallFile(runtime_dir + "/recipes/recipes.lst", &text)) return fail("cannot read recipes.lst");
  std::size_t start = 0;
  while (start < text.size()) {
    const auto end = std::min(text.find('\n', start), text.size());
    std::string name = text.substr(start, end - start);
    start = end + 1;
    while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
    if (name.empty() || name.front() == '#') continue;
    if (name.find('/') != std::string::npos || name.find("..") != std::string::npos) return fail("bad recipe name " + name);
    std::string recipe_text;
    GameRecipe recipe;
    std::string why;
    if (!ReadSmallFile(runtime_dir + "/recipes/" + name, &recipe_text)) return fail("cannot read recipe " + name);
    if (!ParseGameRecipe(recipe_text, &recipe, &why)) return fail(name + ": " + why);
    recipes->push_back(std::move(recipe));
  }
  return true;
}

bool ApplyGameSettings(const GameRecipe& recipe, const EffectiveSettings& settings, const ProfileTarget& target,
                       const std::string& prospero_root, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  ProsperoProfile profile;
  if (!RenderProsperoProfile(recipe, settings, target, &profile, reason)) return false;
  if (!settings.launch) return fail("no launch option");

  // Check the launch working folder before writing anything, so a refusal leaves both files as they were.
  auto config_directory = OpenLaunchDirectory(*settings.launch, target.install_root);
  if (!config_directory) return fail("launch working folder is not a safe directory");
  std::string existing;
  const auto read_config = ReadRegularAt(*config_directory, "dxvk.conf", 256u * 1024u, &existing);
  if (read_config == RelativeRead::kError) {
    return fail("cannot read dxvk.conf");
  }
  const bool has_config = read_config == RelativeRead::kPresent;
  if (has_config && existing.compare(0, std::char_traits<char>::length(kDxvkHeader), kDxvkHeader) != 0)
  {
    return fail("the game folder has its own dxvk.conf; Playden will not replace it");
  }

  if (!PublishProsperoProfile(prospero_root, profile, reason)) return false;
  const auto config = RenderDxvkConfig(settings);
  if (config.empty()) {
    if (has_config && (!config_directory->RemoveRegularFile("dxvk.conf") ||
                       !config_directory->Sync())) {
      return fail("cannot remove dxvk.conf");
    }
    return true;
  }
  if (has_config && existing == config) return true;
  const bool written = WriteAtomicAt(*config_directory, "dxvk.conf", config, 0644, true);
  if (!written) return fail("cannot write dxvk.conf");
  return true;
}

namespace {
// "uid 0, mode 0777" for path (a file, or a folder when folder), naming any other kind of entry, or why it can't be
// inspected.
std::string DescribeOwner(const std::filesystem::path& path, bool folder) {
  struct stat status {};
  if (::lstat(path.c_str(), &status) != 0) {
    const int error = errno;
    return std::string(error == ENOENT ? "not found" : "could not be inspected") + " (errno " + std::to_string(error) +
           ", " + std::strerror(error) + ")";
  }
  char mode[8];
  std::snprintf(mode, sizeof(mode), "%04o", static_cast<unsigned>(status.st_mode & 07777));
  std::string kind;
  if (S_ISLNK(status.st_mode)) kind = "a link, ";
  else if (folder && !S_ISDIR(status.st_mode)) kind = "not a folder, ";
  else if (!folder && S_ISDIR(status.st_mode)) kind = "a folder, ";
  else if (!folder && !S_ISREG(status.st_mode)) kind = "not a regular file, ";
  return kind + "uid " + std::to_string(status.st_uid) + ", mode " + mode;
}

std::string DescribeReadFailure(const std::string& path, const char* step, int error) {
  const std::filesystem::path file(path);
  std::string why = std::string(step) + " failed";
  if (error) why += " (errno " + std::to_string(error) + ", " + std::strerror(error) + ")";
  return why + "; file " + DescribeOwner(file, false) + "; folder " + DescribeOwner(file.parent_path(), true) +
         "; Playden runs as uid " + std::to_string(::geteuid());
}
}  // namespace

PrivateSettingsRead ReadPrivateSettingsFile(const std::string& path, std::string* text, std::string* why) {
  text->clear();
  if (why) why->clear();
  std::string name;
  auto directory = OpenSafeParent(path, DirectoryPolicy::kOpenTree, &name);
  if (!directory) {
    const int error = errno;
    if (error == ENOENT) return PrivateSettingsRead::kMissing;
    if (why) *why = DescribeReadFailure(path, "opening the folder", error);
    return PrivateSettingsRead::kError;
  }
  // The file's owner and mode are not checked (#868): an FTP tool running as root may have rewritten it, and a
  // recursive chmod opened it. Playden writes it back as its own at the next save.
  ReadFailure failure;
  switch (ReadRegularAt(*directory, name.c_str(), storage_json::Limits{}.max_bytes, text, nullptr, false, &failure)) {
    case RelativeRead::kMissing: return PrivateSettingsRead::kMissing;
    case RelativeRead::kPresent: return PrivateSettingsRead::kPresent;
    case RelativeRead::kError: break;
  }
  text->clear();
  if (why) *why = DescribeReadFailure(path, (std::string("reading the file: ") + failure.step).c_str(), failure.error);
  return PrivateSettingsRead::kError;
}

bool WritePrivateSettingsFile(const std::string& path, const std::string& text) {
  std::string name;
  auto directory = OpenSafeParent(path, DirectoryPolicy::kOpenTree, &name);
  if (!directory) return false;
  struct stat status {};
  const bool inspected = directory->InspectChild(name, &status);
  if (inspected && !S_ISREG(status.st_mode)) return false;
  if (!inspected && errno != ENOENT) return false;
  // A file of another owner is replaced (#868): the new one is Playden's again.
  return WriteAtomicAt(*directory, name.c_str(), text, 0666, false, true, true, true);
}

bool SetPrivateSettingsFileAside(const std::string& path, const std::string& aside_name) {
  std::string name;
  auto directory = OpenSafeParent(path, DirectoryPolicy::kOpenTree, &name);
  if (!directory || aside_name.empty() || aside_name == name) return false;
  struct stat status {};
  if (!directory->InspectChild(name, &status) || !S_ISREG(status.st_mode)) return false;
  if (directory->InspectChild(aside_name, &status)) {
    errno = EEXIST;
    return false;
  }
  if (errno != ENOENT) return false;
  return directory->RenameChild(name, *directory, aside_name, false, ManagedDirectory::RenameOwners::kMoveAnyOwner) &&
         directory->Sync();
}

bool LoadGameSettingsFile(const std::string& path, std::map<GameId, GameSettingsRecord>* records,
                          std::string* reason) {
  records->clear();
  std::string text;
  std::string why;
  const auto read = ReadPrivateSettingsFile(path, &text, &why);
  if (read == PrivateSettingsRead::kMissing) return true;
  if (read == PrivateSettingsRead::kError) {
    if (reason) *reason = "cannot read game settings: " + why;
    return false;
  }
  if (!ParseSettingsFile(text, records)) {
    if (reason) *reason = "game settings file is malformed";
    return false;
  }
  return true;
}

bool SaveGameSettingsFile(const std::string& path, const std::map<GameId, GameSettingsRecord>& records,
                          std::string* reason) {
  if (!WritePrivateSettingsFile(path, SerializeSettingsFile(records))) {
    if (reason) *reason = "cannot write game settings";
    return false;
  }
  return true;
}

bool DropOnlineSteamSettings(GameSettingsRecord* record) {
  auto& overrides = record->overrides;
  const auto features = overrides.find("steam_features");
  const bool online = features != overrides.end() && features->second == "online";
  if (!online && !overrides.count("steam_sign_in") && !overrides.count("game_invites")) return false;
  // "Change anyway" on a game whose recipe sets Steam features was only there to pick Online.
  if (online) overrides.erase(features), overrides.erase(kUnlockPrefix + std::string("steam_features"));
  overrides.erase("steam_sign_in");
  overrides.erase("game_invites");
  ++record->revision;
  return true;
}

bool DropOnlineSteamSettingsFile(const std::string& path, std::size_t* changed, std::string* reason) {
  *changed = 0;
  std::map<GameId, GameSettingsRecord> records;
  if (!LoadGameSettingsFile(path, &records, reason)) return false;
  for (auto& [game, record] : records)
    if (DropOnlineSteamSettings(&record)) ++*changed;
  return *changed == 0 || SaveGameSettingsFile(path, records, reason);
}

bool SaveUpgradedGameSettingsFile(const std::string& path, std::size_t* changed, std::string* reason) {
  *changed = 0;
  std::map<GameId, GameSettingsRecord> records;
  if (!LoadGameSettingsFile(path, &records, reason)) return false;
  for (const auto& [game, record] : records)
    if (record.changed_on_load) ++*changed;
  return *changed == 0 || SaveGameSettingsFile(path, records, reason);
}

bool MigrateLegacyGameSettingsFile(const std::string& legacy_path,
                                   const std::string& private_path,
                                   std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  std::string destination_name;
  auto destination = OpenSafeParent(
      private_path, DirectoryPolicy::kOpenTree, &destination_name);
  if (!destination) return fail("private game settings folder is unavailable");
  struct stat destination_status {};
  if (destination->InspectChild(destination_name, &destination_status))
    return fail("private game settings already exist");
  if (errno != ENOENT) return fail("cannot inspect private game settings");

  std::string source_name;
  auto source = OpenSafeParent(
      legacy_path, DirectoryPolicy::kApprovedTree, &source_name);
  if (!source) {
    if (errno == ENOENT) return true;
    return fail("legacy game settings folder is unsafe");
  }
  std::string text;
  const auto read = ReadRegularAt(*source, source_name.c_str(),
                                  storage_json::Limits{}.max_bytes,
                                  &text, nullptr, true);
  if (read == RelativeRead::kMissing) return true;
  if (read != RelativeRead::kPresent)
    return fail("legacy game settings are unsafe or unreadable");
  std::map<GameId, GameSettingsRecord> records;
  if (!ParseSettingsFile(text, &records))
    return fail("legacy game settings file is malformed");
  if (!WriteAtomicAt(*destination, destination_name.c_str(),
                     SerializeSettingsFile(records), 0666, false, true, false))
    return fail("cannot publish migrated game settings");
  return true;
}

bool ParseProfileSidecar(std::string_view text, CommunityPreset* community, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  const auto root = json::parse(text);
  const auto* version = root ? root->get("schema_version") : nullptr;
  if (!root || !root->object() || !version || version->number() != 1.0) return fail("not a schema 1 sidecar");
  CommunityPreset out;
  const auto* game = root->get("game");
  std::string name;
  if (!StringField(*root, "profile", &out.profile_id) || !game || !StringField(*game, "name", &name))
    return fail("sidecar needs profile and game.name");
  if (const auto* app = game->get("steam_appid")) {
    std::uint64_t parsed_app = 0;
    if (!ExactUnsigned(app, std::numeric_limits<std::uint32_t>::max(), &parsed_app, false))
      return fail("sidecar steam_appid is invalid");
    out.steam_appid = static_cast<std::uint32_t>(parsed_app);
  }
  if (const auto* requires_field = root->get("requires")) {
    if (!requires_field->object()) return fail("requires must be an object");
    if (const auto* prs = requires_field->get("prospero_win")) {
      if (!prs->array()) return fail("requires.prospero_win must be an array");
      for (const auto& item : *prs->array()) {
        if (!item.string() || item.string()->empty())
          return fail("requires.prospero_win must contain nonempty strings");
        out.requires_prospero_win.push_back(*item.string());
      }
    }
  }
  const auto* checks = root->get("checks");
  if (!checks || !checks->array() || checks->array()->empty()) return fail("sidecar has no console check");
  const auto& newest = checks->array()->back();
  std::string date, firmware, notes;
  StringField(newest, "rating", &out.rating, false);
  StringField(newest, "date", &date, false);
  StringField(newest, "firmware", &firmware, false);
  StringField(newest, "notes", &notes, false);
  out.preset.id = "community-" + out.profile_id;
  out.preset.name = "Community · " + name;
  out.preset.try_when = notes;
  out.preset.short_hint = out.rating + (firmware.empty() ? "" : " on " + firmware) + (date.empty() ? "" : ", " + date);
  std::map<std::string, std::string> settings;
  if (!StringMap(root->get("settings"), &settings)) return fail("settings must map ids to strings");
  // Keep what a preset may set and this build accepts; skip the rest rather than refuse.
  for (const auto& [id, value] : settings) {
    const auto* definition = FindSetting(id);
    const bool button = id.compare(0, 7, "button.") == 0;
    if (!definition || id == "launch_option" || id == "graphics" ||
        (definition->kind == SettingKind::kText && !button && id != "controller_layout" && id != "touchpad_hold_layout"))
      continue;
    if (ValidateSettingValue(GameRecipe{}, id, value, nullptr)) out.preset.settings[id] = value;
  }
  *community = std::move(out);
  return true;
}

bool ClearShaderCache(const LaunchEntry& launch, const std::string& install_root, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  const auto executable = steam::RelativeGamePath(launch.executable);
  if (!executable) return fail("launch executable is not a game path");
  auto stem = executable->substr(executable->rfind('/') == std::string::npos ? 0 : executable->rfind('/') + 1);
  const auto lower = [](char value) { return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value; };
  if (stem.size() > 4 && lower(stem[stem.size() - 4]) == '.' && lower(stem[stem.size() - 3]) == 'e' &&
      lower(stem[stem.size() - 2]) == 'x' && lower(stem[stem.size() - 1]) == 'e')
    stem.resize(stem.size() - 4);
  auto directory = OpenLaunchDirectory(launch, install_root);
  if (!directory) return fail("launch working folder is not a safe directory");
  const auto name = stem + ".dxvk-cache";
  struct stat status {};
  if (!directory->InspectChild(name, &status)) {
    const int error = errno;
    if (error == ENOENT) return true;
    return fail("cannot inspect the shader cache");
  }
  if (!S_ISREG(status.st_mode)) {
    return fail("shader cache is not a regular file");
  }
  const bool removed = directory->RemoveRegularFile(name) && directory->Sync();
  if (!removed) return fail("cannot delete the shader cache");
  return true;
}

bool IsWindowsEnvironmentEntry(std::string_view name, std::string_view value) {
  if (!IsWindowsEnvironmentName(name) || value.empty() || value.size() >= 128) return false;
  for (const unsigned char c : value)
    if (c < 0x20 || c > 0x7e || c == '"' || c == '\'') return false;
  return true;
}

bool IsBottleEnvironmentEntry(std::string_view name, std::string_view value) {
  if (std::find(std::begin(kBottleEnvironmentNames), std::end(kBottleEnvironmentNames), name) ==
          std::end(kBottleEnvironmentNames) ||
      value.empty() || value.size() >= 128)
    return false;
  for (const unsigned char c : value)
    if (c < 0x20 || c > 0x7e || c == '"' || c == '\'') return false;
  return true;
}

std::vector<RegistryValue> RenderBottleEnvironment(const EffectiveSettings& settings,
                                                   const std::vector<std::string>& previous_names) {
  std::map<std::string, std::string> listed;
  // The other Windows variables, by their name in capitals (Windows compares without case): written as the row
  // spells them.
  std::map<std::string, std::pair<std::string, std::string>> windows;
  const auto fixed = [](const std::string& upper) {
    for (const char* known : kBottleEnvironmentNames)
      if (upper == known) return true;
    return false;
  };
  const auto& environment = settings.values.at("environment");
  if (environment.available)
    for (std::size_t start = 0; start <= environment.value.size();) {
      const auto end = std::min(environment.value.find(';', start), environment.value.size());
      std::string entry = environment.value.substr(start, end - start);
      start = end + 1;
      const auto equals = entry.find('=');
      if (equals == std::string::npos) continue;
      std::string name = entry.substr(0, equals), item = entry.substr(equals + 1);
      while (!name.empty() && name.front() == ' ') name.erase(0, 1);
      while (!name.empty() && name.back() == ' ') name.pop_back();
      while (!item.empty() && item.front() == ' ') item.erase(0, 1);
      while (!item.empty() && item.back() == ' ') item.pop_back();
      const auto upper = EnvironmentNameUpper(name);
      // vkd3d-proton's names in any case (Windows compares without it) are those names.
      if (IsBottleEnvironmentEntry(upper, item)) listed[upper] = item;
      else if (IsWindowsEnvironmentEntry(name, item)) windows[upper] = {name, item};
    }
  // The PS5 GPU has only Tier 1 tiled resources, so vkd3d-proton stops at feature level 11_1, and games that ask
  // for 12_0 (most Unreal 5 games) say Direct3D 12 is not supported. Reported feature level picks the level (12_0
  // unless changed; 11_1 is written too, so it is exactly what the player chose). A value typed in Environment
  // variables wins.
  if (settings.vkd3d_proton && !listed.count("VKD3D_FEATURE_LEVEL")) {
    const auto row = settings.values.find("d3d12_feature_level");
    listed["VKD3D_FEATURE_LEVEL"] =
        row != settings.values.end() && row->second.available && !row->second.value.empty() ? row->second.value : "12_0";
  }
  // A Frame limit on a display-120hz runtime replaces a VKD3D_FRAME_RATE typed in Environment variables: the display
  // paces the cap, or, for 30 at 120 Hz output, vkd3d-proton's own limiter does.
  if (FrameLimitOwnsCap(settings)) {
    listed.erase("VKD3D_FRAME_RATE");
    if (settings.vkd3d_proton)
      if (const auto limit = SoftwareFrameLimit(settings); !limit.empty()) listed["VKD3D_FRAME_RATE"] = limit;
  }
  std::vector<RegistryValue> values;
  for (const char* name : kBottleEnvironmentNames) {
    const auto found = listed.find(name);
    std::string data;
    if (found != listed.end()) {
      data = "\"";
      for (const char c : found->second) data += c == '\\' ? std::string("\\\\") : std::string(1, c);
      data += "\"";
    }
    values.push_back({"Environment", name, data});
  }
  const auto quoted = [](const std::string& text) {
    std::string data = "\"";
    for (const char c : text) data += c == '\\' ? std::string("\\\\") : std::string(1, c);
    return data + "\"";
  };
  std::string names;
  for (const auto& [upper, entry] : windows) {
    values.push_back({"Environment", entry.first, quoted(entry.second)});
    names += (names.empty() ? "" : ";") + entry.first;
  }
  // A variable written last time and no longer listed leaves the bottle. Only names the row could have written: the
  // list sits in the bottle, where anything may have edited it.
  std::set<std::string> removed;
  for (const auto& name : previous_names) {
    const auto upper = EnvironmentNameUpper(name);
    if (!IsWindowsEnvironmentName(name) || fixed(upper) || windows.count(upper) || !removed.insert(upper).second) continue;
    values.push_back({"Environment", name, ""});
  }
  if (!names.empty() || !previous_names.empty())
    values.push_back({kBottleEnvironmentNamesKey, kBottleEnvironmentNamesValue, names.empty() ? std::string() : quoted(names)});
  return values;
}

std::vector<RegistryValue> RenderRegistryValues(const EffectiveSettings& settings, const ProfileTarget& target) {
  std::vector<RegistryValue> values;
  const auto& version = settings.values.at("windows_version");
  if (version.available && settings.launch) {
    if (!target.epic_launcher_executable.empty()) {
      auto launcher = target.epic_launcher_executable;
      std::replace(launcher.begin(), launcher.end(), '\\', '/');
      const auto slash = launcher.rfind('/');
      const auto exe = slash == std::string::npos ? launcher : launcher.substr(slash + 1);
      // Publication binds registry[0] to profile.app.executable (epic-launch.exe), which stays on Wine's default
      // Windows 10 for WinHttp TLS; EpicLaunchStep writes the chained game executable's AppDefaults key separately.
      values.push_back({"Software\\Wine\\AppDefaults\\" + exe, "Version", {}});
    } else {
      auto executable = settings.launch->executable;
      std::replace(executable.begin(), executable.end(), '\\', '/');
      const auto slash = executable.rfind('/');
      const auto exe = slash == std::string::npos ? executable : executable.substr(slash + 1);
      // Windows 10 is Wine's default here, so it removes the per-game value.
      values.push_back({"Software\\Wine\\AppDefaults\\" + exe, "Version",
                        version.value == "win10" ? std::string() : "\"" + version.value + "\""});
    }
  }
  const auto& scale = settings.values.at("text_scale");
  if (scale.available) {
    // Wine reads the DPI from Control Panel\Desktop (winecfg's slider writes it there);
    // Software\Wine\Fonts LogPixels is only its font cache marker, rewritten at start.
    // 96 is Wine's default, so 100% removes the value.
    char dword[16];
    std::snprintf(dword, sizeof(dword), "dword:%08lx", std::strtoul(scale.value.c_str(), nullptr, 10));
    values.push_back({"Control Panel\\Desktop", "LogPixels", scale.value == "96" ? std::string() : dword});
  }
  return values;
}

namespace {

std::string RegistryHeader(const std::string& key) {
  std::string escaped;
  for (const char c : key) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
  return "[" + escaped + "]";
}

char AsciiLower(char value) {
  return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

bool RegistryEqual(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) return false;
  for (std::size_t index = 0; index < left.size(); ++index)
    if (AsciiLower(left[index]) != AsciiLower(right[index])) return false;
  return true;
}

std::string RegistryIdentity(const RegistryValue& value) {
  auto identity = RegistryHeader(value.key) + "\n" + (value.default_value ? "@" : "\"" + value.name);
  std::transform(identity.begin(), identity.end(), identity.begin(), AsciiLower);
  return identity;
}

}  // namespace

bool ApplyRegistryValues(std::string* user_reg, const std::vector<RegistryValue>& values, std::int64_t unix_time,
                         std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  if (user_reg->compare(0, 23, "WINE REGISTRY Version 2") != 0) return fail("not a Wine registry file");
  std::string text = *user_reg;
  std::set<std::string> identities;
  for (const auto& value : values) {
    if (value.key.empty() || (!value.default_value && value.name.empty()) ||
        (value.default_value && !value.name.empty()) || value.name.find('"') != std::string::npos ||
        HasControl(value.key) || HasControl(value.name) || HasControl(value.data))
      return fail("bad registry value");
    if (!identities.insert(RegistryIdentity(value)).second) return fail("duplicate registry value");
  }
  for (const auto& value : values) {
    const auto header = RegistryHeader(value.key);
    const auto line_prefix = value.default_value ? std::string("@=") : "\"" + value.name + "\"=";
    std::size_t section = std::string::npos;
    std::size_t body = std::string::npos;
    std::size_t end = text.size();
    std::size_t section_count = 0;
    for (std::size_t at = 0; at < text.size();) {
      const auto newline = text.find('\n', at);
      const auto next = newline == std::string::npos ? text.size() : newline + 1;
      auto content_end = newline == std::string::npos ? text.size() : newline;
      if (content_end > at && text[content_end - 1] == '\r') --content_end;
      const std::string_view line(text.data() + at, content_end - at);
      if (line.size() >= header.size() && RegistryEqual(line.substr(0, header.size()), header)) {
        const auto suffix = line.substr(header.size());
        bool valid_suffix = suffix.empty();
        if (!suffix.empty() && suffix.front() == ' ') {
          valid_suffix = suffix.size() > 1 &&
                         std::all_of(suffix.begin() + 1, suffix.end(), [](char c) { return c >= '0' && c <= '9'; });
        }
        if (!valid_suffix) return fail("malformed registry section");
        if (++section_count > 1) return fail("duplicate registry section");
        section = at;
        body = next;
      } else if (section_count == 1 && end == text.size() && at >= body && !line.empty() && line.front() == '[') {
        end = at;
      }
      if (newline == std::string::npos) break;
      at = next;
    }
    if (section == std::string::npos) {
      if (value.data.empty()) continue;
      const std::string newline = text.find("\r\n") == std::string::npos ? "\n" : "\r\n";
      if (!text.empty() && text.back() != '\n') text += '\n';
      text += newline + header + " " + std::to_string(unix_time) + newline + line_prefix + value.data + newline;
      continue;
    }
    std::size_t line = std::string::npos;
    std::size_t assignment_count = 0;
    for (auto at = body; at < end;) {
      const auto newline = text.find('\n', at);
      const auto line_end = std::min(newline, end);
      if (line_end - at >= line_prefix.size() &&
          RegistryEqual(std::string_view(text).substr(at, line_prefix.size()), line_prefix)) {
        line = at;
        if (++assignment_count > 1) return fail("duplicate registry assignment");
      }
      if (newline == std::string::npos || newline >= end) break;
      at = newline + 1;
    }
    if (line != std::string::npos) {
      auto at = line;
      std::size_t line_end = line;
      std::string logical, terminator;
      while (true) {
        const auto newline = text.find('\n', at);
        auto content_end = std::min(newline, end);
        terminator = newline == std::string::npos || newline >= end ? std::string() : "\n";
        if (content_end > at && text[content_end - 1] == '\r') {
          --content_end;
          if (!terminator.empty()) terminator = "\r\n";
        }
        const bool continuation = content_end > at && text[content_end - 1] == '\\';
        logical += text.substr(at, content_end - at - (continuation ? 1 : 0));
        line_end = newline == std::string::npos || newline >= end ? end : newline + 1;
        if (!continuation) break;
        if (line_end >= end) return fail("unterminated registry assignment");
        at = line_end;
        while (at < end && (text[at] == ' ' || text[at] == '\t')) ++at;
      }
      const auto existing_prefix = text.substr(line, line_prefix.size());
      if (!value.data.empty() && logical == existing_prefix + value.data) continue;
      text.replace(line, line_end - line,
                   value.data.empty() ? std::string() : existing_prefix + value.data + terminator);
    } else if (!value.data.empty()) {
      const std::string newline = text.find("\r\n") == std::string::npos ? "\n" : "\r\n";
      // After the section's last value, before the blank line that separates sections.
      while (end > body && text[end - 1] == '\n') {
        auto blank = end - 1;
        if (blank > body && text[blank - 1] == '\r') --blank;
        if (blank == body || text[blank - 1] != '\n') break;
        end = blank;
      }
      std::string insertion;
      if (end > body && text[end - 1] != '\n') insertion += newline;
      insertion += line_prefix + value.data + newline;
      text.insert(end, insertion);
    }
  }
  *user_reg = std::move(text);
  return true;
}

// Edits one hive of the stopped bottle in place: the original goes to <hive>.playden-backup
// first, and an unchanged hive is not written at all.
static bool ApplyRegistryFileValues(const std::vector<RegistryValue>& values, const std::string& prefix_dir,
                                    std::int64_t unix_time, std::string* reason, const std::string& hive = "user.reg") {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  if (values.empty()) return true;
  // The bottle is open when its title has publication-open-modes (#868), and FTP may have opened it: any mode.
  auto directory = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
  if (!directory) return fail("cannot read the bottle's " + hive);
  std::string original;
  constexpr std::size_t kMaxRegistryBytes = 32u * 1024u * 1024u;
  mode_t original_mode = 0600;
  if (ReadRegularAt(*directory, hive.c_str(), kMaxRegistryBytes, &original,
                    &original_mode, true) != RelativeRead::kPresent) {
    return fail("cannot read the bottle's " + hive);
  }
  std::string edited = original;
  if (!ApplyRegistryValues(&edited, values, unix_time, reason)) return false;
  if (edited == original) return true;
  const auto backup = hive + ".playden-backup";
  if (!WriteAtomicAt(*directory, backup.c_str(), original, 0600,
                     false, true)) {
    return fail("cannot back up " + hive);
  }
  if (!WriteAtomicAt(*directory, hive.c_str(), edited, 0600, false, true)) {
    return fail("cannot write " + hive);
  }
  return true;
}

bool ApplyRegistrySettings(const EffectiveSettings& settings, const std::string& prefix_dir, std::int64_t unix_time,
                           std::string* reason) {
  return ApplyRegistryFileValues(RenderRegistryValues(settings), prefix_dir, unix_time, reason);
}

bool ApplyBottleRegistryValues(const std::vector<RegistryValue>& values, const std::string& prefix_dir,
                               std::int64_t unix_time, const std::string& hive, std::string* reason) {
  return ApplyRegistryFileValues(values, prefix_dir, unix_time, reason, hive);
}

bool ApplyMediaRegistry(const std::string& runtime_dir, const std::string& prefix_dir,
                        std::int64_t unix_time, std::string* reason) {
  const auto fail = [&](const char* why) { if (reason) *reason = why; return false; };
  auto directory = ManagedDirectory::Open(runtime_dir, DirectoryPolicy::kApprovedTree);
  if (!directory) return fail("cannot open kit media metadata");
  for (const auto* child : {"share", "wine", "media-build"}) {
    auto next = directory->OpenChild(child, DirectoryPolicy::kApprovedTree);
    if (!next) return errno == ENOENT ? true : fail("cannot open kit media metadata");
    directory = std::move(next);
  }
  std::string text;
  const auto state = ReadRegularAt(*directory, "media-registry.json", 1024 * 1024,
                                   &text);
  if (state == RelativeRead::kMissing) return true;
  if (state != RelativeRead::kPresent) return fail("cannot read kit media metadata");
  const auto root = storage_json::Parse(text);
  const auto* schema = root ? root->Find("schema") : nullptr;
  const auto* entries = root ? root->Find("values") : nullptr;
  if (!schema || schema->text() != "playden-media-registry/1" || !entries || !entries->is_array() ||
      entries->array().empty()) return fail("invalid kit media metadata");
  std::vector<RegistryValue> values;
  bool native = false, wow = false;
  for (const auto& entry : entries->array()) {
    const auto* key = entry.Find("key"), *name = entry.Find("name"), *data = entry.Find("data");
    if (!key || !key->is_string() || !name || !name->is_string() || !data || !data->is_string() || data->text().empty())
      return fail("invalid kit media value");
    const std::string base = "Software\\Classes\\";
    if (key->text().compare(0, base.size(), base) != 0) return fail("media value outside Classes");
    if (key->text().compare(base.size(), 12, "Wow6432Node\\") == 0) wow = true;
    else native = true;
    values.push_back({key->text(), name->text(), data->text(), name->text().empty()});
  }
  if (!native || !wow) return fail("media metadata lacks both registry views");
  // The DLLs go in first, so a failure leaves the registry as it was. Once a prefix exists, Wine loads a builtin DLL
  // only through its file in system32 or syswow64 (kit bottles never run wineboot), so a bottle made from an earlier
  // template also needs winegstreamer.dll itself. An existing copy is kept: Wine loads the runtime's builtin through it.
  constexpr std::size_t kMaxMediaDllBytes = 64u * 1024u * 1024u;
  for (const auto& [arch, folder] : {std::pair{"x86_64-windows", "system32"}, std::pair{"i386-windows", "syswow64"}}) {
    auto bottle = ManagedDirectory::Open(std::filesystem::path(prefix_dir) / "drive_c/windows" / folder,
                                         DirectoryPolicy::kApprovedTree);
    if (!bottle) return fail("cannot open the bottle's windows folders");
    struct stat existing {};
    if (bottle->InspectChild("winegstreamer.dll", &existing)) continue;
    if (errno != ENOENT) return fail("cannot inspect the bottle's winegstreamer.dll");
    auto source = ManagedDirectory::Open(std::filesystem::path(runtime_dir) / "lib/wine" / arch,
                                         DirectoryPolicy::kApprovedTree);
    std::string dll;
    if (!source || ReadRegularAt(*source, "winegstreamer.dll", kMaxMediaDllBytes, &dll) != RelativeRead::kPresent)
      return fail("the kit's winegstreamer.dll is missing");
    if (!WriteAtomicAt(*bottle, "winegstreamer.dll", dll, 0644, false, false, false))
      return fail("cannot copy winegstreamer.dll into the bottle");
  }
  if (!ApplyBottleRegistryValues(values, prefix_dir, unix_time, "system.reg", reason)) return false;
  return true;
}

bool ApplyD3D12Library(const std::string& runtime_dir, const std::string& template_dir, const std::string& prefix_dir,
                       bool vkd3d_proton, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  constexpr std::size_t kMaxD3D12DllBytes = 64u * 1024u * 1024u;
  // Left next to the DLLs while they are vkd3d-proton's, so switching back restores them whichever kit put them there.
  constexpr const char* kMarker = ".playden-vkd3d-proton";
  using Directory = decltype(ManagedDirectory::Open(std::filesystem::path(), DirectoryPolicy::kApprovedTree));
  struct Folder {
    Directory bottle;
    std::vector<std::pair<const char*, std::string>> writes;
    bool marked = false;
  };
  // Everything is read first, so a missing or unreadable file changes nothing.
  std::vector<Folder> folders;
  for (const auto& [arch, folder] : {std::pair{"x86_64-windows", "system32"}, std::pair{"i386-windows", "syswow64"}}) {
    Folder plan;
    plan.bottle = ManagedDirectory::Open(std::filesystem::path(prefix_dir) / "drive_c/windows" / folder,
                                         DirectoryPolicy::kApprovedTree);
    if (!plan.bottle) {
      if (errno == ENOENT) continue;  // no bottle yet: the next Play puts them in
      return fail("cannot open the bottle's windows folders");
    }
    struct stat marker {};
    plan.marked = plan.bottle->InspectChild(kMarker, &marker);
    if (!plan.marked && errno != ENOENT) return fail("cannot inspect the bottle's vkd3d-proton marker");
    auto source = ManagedDirectory::Open(std::filesystem::path(runtime_dir) / "lib/vkd3d-proton" / arch,
                                         DirectoryPolicy::kApprovedTree);
    if (!source && vkd3d_proton) return fail("the kit has no vkd3d-proton");
    Directory original;
    for (const char* name : {"d3d12.dll", "d3d12core.dll"}) {
      std::string ours, current, wanted;
      if (source && ReadRegularAt(*source, name, kMaxD3D12DllBytes, &ours) != RelativeRead::kPresent)
        return fail(std::string("the kit's vkd3d-proton ") + name + " is missing");
      const auto state = ReadRegularAt(*plan.bottle, name, kMaxD3D12DllBytes, &current);
      if (state == RelativeRead::kError) return fail(std::string("cannot read the bottle's ") + name);
      if (vkd3d_proton) {
        wanted = std::move(ours);
      } else {
        // Bottles switched before the marker existed are recognized by the current kit's bytes.
        if (!plan.marked && (!source || state != RelativeRead::kPresent || current != ours)) continue;
        if (!original)
          original = ManagedDirectory::Open(std::filesystem::path(template_dir) / "drive_c/windows" / folder,
                                            DirectoryPolicy::kApprovedTree);
        if (!original || ReadRegularAt(*original, name, kMaxD3D12DllBytes, &wanted) != RelativeRead::kPresent)
          return fail(std::string("the kit template's ") + name + " is missing");
      }
      if (state != RelativeRead::kPresent || current != wanted) plan.writes.emplace_back(name, std::move(wanted));
    }
    folders.push_back(std::move(plan));
  }
  for (auto& plan : folders) {
    for (const auto& [name, data] : plan.writes)
      if (!WriteAtomicAt(*plan.bottle, name, data, 0644, false, false, true))
        return fail(std::string("cannot copy ") + name + " into the bottle");
    if (vkd3d_proton && !plan.marked && !WriteAtomicAt(*plan.bottle, kMarker, "", 0644, false, false, true))
      return fail("cannot mark the bottle's vkd3d-proton files");
    if (!vkd3d_proton && plan.marked && !plan.bottle->RemoveRegularFile(kMarker))
      return fail("cannot remove the bottle's vkd3d-proton marker");
  }
  return true;
}

std::optional<std::string> RegistryData(const std::string& text, const std::string& key, const std::string& name) {
  const auto header = RegistryHeader(key);
  const auto line_prefix = "\"" + name + "\"=";
  std::optional<std::string> data;
  bool inside = false, seen = false;
  for (std::size_t at = 0; at < text.size();) {
    const auto newline = text.find('\n', at);
    const auto next = newline == std::string::npos ? text.size() : newline + 1;
    auto content_end = newline == std::string::npos ? text.size() : newline;
    if (content_end > at && text[content_end - 1] == '\r') --content_end;
    const std::string_view line(text.data() + at, content_end - at);
    at = next;
    if (!line.empty() && line.front() == '[') {
      // Wine writes a key's header with its time after a space.
      inside = line.size() >= header.size() && RegistryEqual(line.substr(0, header.size()), header) &&
               (line.size() == header.size() || line[header.size()] == ' ');
      if (inside && seen) return std::nullopt;
      seen = seen || inside;
      continue;
    }
    if (!inside || line.size() < line_prefix.size() || !RegistryEqual(line.substr(0, line_prefix.size()), line_prefix))
      continue;
    if (data || line.back() == '\\') return std::nullopt;
    data = std::string(line.substr(line_prefix.size()));
  }
  return data;
}

std::vector<std::string> BottleEnvironmentNames(const std::string& user_reg) {
  std::vector<std::string> names;
  const auto data = RegistryData(user_reg, kBottleEnvironmentNamesKey, kBottleEnvironmentNamesValue);
  if (!data || data->size() < 2 || data->front() != '"' || data->back() != '"') return names;
  const auto list = data->substr(1, data->size() - 2);
  for (std::size_t start = 0; start <= list.size();) {
    const auto end = std::min(list.find(';', start), list.size());
    if (end > start) names.push_back(list.substr(start, end - start));
    start = end + 1;
  }
  return names;
}

bool ApplyBottleEnvironment(const EffectiveSettings& settings, const std::string& prefix_dir, std::int64_t unix_time,
                            std::string* reason) {
  // The names come from the hive the edit is made to: a read that fails stops here rather than forget them.
  // The bottle is open when its title has publication-open-modes (#868): any mode.
  auto directory = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
  std::string text;
  if (!directory || ReadRegularAt(*directory, "user.reg", 32u * 1024u * 1024u, &text, nullptr, true) != RelativeRead::kPresent) {
    if (reason) *reason = "cannot read the bottle's user.reg";
    return false;
  }
  return ApplyRegistryFileValues(RenderBottleEnvironment(settings, BottleEnvironmentNames(text)), prefix_dir, unix_time,
                                 reason);
}

bool PointBottleAtKitMono(const std::string& template_dir, const std::string& prefix_dir, std::int64_t unix_time,
                          bool* changed, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  *changed = false;
  constexpr const char* kKey = "Software\\Wine\\Mono";
  constexpr const char* kName = "RuntimePath";
  constexpr std::size_t kMaxRegistryBytes = 32u * 1024u * 1024u;
  auto bottle = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
  if (!bottle) return errno == ENOENT ? true : fail("cannot open the bottle");
  std::string bottle_reg;
  const auto state = ReadRegularAt(*bottle, "user.reg", kMaxRegistryBytes, &bottle_reg, nullptr, true);
  if (state == RelativeRead::kMissing) return true;  // the bottle comes later
  if (state != RelativeRead::kPresent) return fail("cannot read the bottle's user.reg");
  const auto current = RegistryData(bottle_reg, kKey, kName);
  // The packaged template writes Z:\data\playden\kits\<kit id>\mono\wine-mono-<version>, escaped.
  static constexpr std::string_view kKitsFolder = R"("Z:\\data\\playden\\kits\\)";
  if (!current || current->size() <= kKitsFolder.size() ||
      !RegistryEqual(std::string_view(*current).substr(0, kKitsFolder.size()), kKitsFolder))
    return true;
  auto kit = ManagedDirectory::Open(template_dir, DirectoryPolicy::kApprovedTree);
  std::string template_reg;
  if (!kit || ReadRegularAt(*kit, "user.reg", kMaxRegistryBytes, &template_reg) != RelativeRead::kPresent)
    return fail("cannot read the kit template's user.reg");
  const auto wanted = RegistryData(template_reg, kKey, kName);
  if (!wanted || *wanted == *current) return true;
  if (!ApplyRegistryFileValues({{kKey, kName, *wanted}}, prefix_dir, unix_time, reason)) return false;
  *changed = true;
  return true;
}

bool RaiseVcRuntimeVersion(const std::string& prefix_dir, std::int64_t unix_time, bool* changed, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  *changed = false;
  constexpr std::size_t kMaxRegistryBytes = 32u * 1024u * 1024u;
  auto bottle = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
  if (!bottle) return errno == ENOENT ? true : fail("cannot open the bottle");
  std::string system_reg;
  const auto state = ReadRegularAt(*bottle, "system.reg", kMaxRegistryBytes, &system_reg, nullptr, true);
  if (state == RelativeRead::kMissing) return true;  // the bottle comes later
  if (state != RelativeRead::kPresent) return fail("cannot read the bottle's system.reg");
  const std::array<std::uint32_t, 4> wanted{kVcRuntimeMajor, kVcRuntimeMinor, kVcRuntimeBuild, kVcRuntimeRevision};
  const auto dword = [](std::uint32_t value) {
    char text[16];
    std::snprintf(text, sizeof(text), "dword:%08x", static_cast<unsigned>(value));
    return std::string(text);
  };
  std::vector<RegistryValue> values;
  for (const char* key : {"Software\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x64",
                          "Software\\Wow6432Node\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x64",
                          "Software\\Wow6432Node\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x86"}) {
    // A key a redistributable installer raised past the builtin DLLs stays as it is.
    std::array<std::uint32_t, 4> current{};
    bool readable = true;
    const char* names[] = {"Major", "Minor", "Bld", "Rbld"};
    for (std::size_t index = 0; index < current.size(); ++index) {
      const auto data = RegistryData(system_reg, key, names[index]);
      if (!data || data->size() != 14 || data->compare(0, 6, "dword:") != 0 ||
          data->find_first_not_of("0123456789abcdefABCDEF", 6) != std::string::npos) {
        readable = false;
        break;
      }
      current[index] = static_cast<std::uint32_t>(std::strtoul(data->c_str() + 6, nullptr, 16));
    }
    if (readable && current >= wanted && RegistryData(system_reg, key, "Installed") == dword(1)) continue;
    values.push_back({key, "Major", dword(kVcRuntimeMajor)});
    values.push_back({key, "Minor", dword(kVcRuntimeMinor)});
    values.push_back({key, "Bld", dword(kVcRuntimeBuild)});
    values.push_back({key, "Rbld", dword(kVcRuntimeRevision)});
    values.push_back({key, "Version", std::string("\"") + kVcRuntimeVersion + "\""});
    values.push_back({key, "Installed", dword(1)});
  }
  if (values.empty()) return true;
  if (!ApplyRegistryFileValues(values, prefix_dir, unix_time, reason, "system.reg")) return false;
  *changed = true;
  return true;
}

bool DescribeProcessors(const std::string& prefix_dir, const ProcessorDescription& processor, std::int64_t unix_time,
                        bool* changed, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  *changed = false;
  // Windows numbers at most 64 processors in one group; a bigger count is not a console's.
  if (processor.mhz == 0 || processor.count == 0 || processor.count > 64) return true;
  constexpr std::size_t kMaxRegistryBytes = 32u * 1024u * 1024u;
  auto bottle = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
  if (!bottle) return errno == ENOENT ? true : fail("cannot open the bottle");
  std::string system_reg;
  const auto state = ReadRegularAt(*bottle, "system.reg", kMaxRegistryBytes, &system_reg, nullptr, true);
  if (state == RelativeRead::kMissing) return true;  // the bottle comes later
  if (state != RelativeRead::kPresent) return fail("cannot read the bottle's system.reg");
  const auto quoted = [](const std::string& text) {
    std::string data = "\"";
    for (const char c : text) {
      if (c == '\\' || c == '"') data += '\\';
      if (static_cast<unsigned char>(c) >= 0x20) data += c;
    }
    return data + "\"";
  };
  char mhz[16];
  std::snprintf(mhz, sizeof(mhz), "dword:%08x", static_cast<unsigned>(processor.mhz));
  std::vector<RegistryValue> values;
  for (unsigned index = 0; index < processor.count; ++index) {
    const auto key = "Hardware\\Description\\System\\CentralProcessor\\" + std::to_string(index);
    const std::pair<const char*, std::string> wanted[] = {
        {"~MHz", mhz},
        {"VendorIdentifier", processor.vendor.empty() ? std::string() : quoted(processor.vendor)},
        {"Identifier", processor.identifier.empty() ? std::string() : quoted(processor.identifier)},
        {"ProcessorNameString", processor.name.empty() ? std::string() : quoted(processor.name)},
    };
    for (const auto& [name, data] : wanted) {
      if (data.empty() || RegistryData(system_reg, key, name) == data) continue;
      values.push_back({key, name, data});
    }
  }
  if (values.empty()) return true;
  if (!ApplyRegistryFileValues(values, prefix_dir, unix_time, reason, "system.reg")) return false;
  *changed = true;
  return true;
}

bool ParseUe3InstallGuid(std::string_view install_info, std::string* guid) {
  static constexpr std::string_view open = "<InstallGuidString>", close = "</InstallGuidString>";
  const auto start = install_info.find(open);
  if (start == std::string_view::npos || install_info.find(open, start + 1) != std::string_view::npos) return false;
  const auto end = install_info.find(close, start + open.size());
  if (end == std::string_view::npos) return false;
  auto value = install_info.substr(start + open.size(), end - start - open.size());
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!value.empty() && space(value.front())) value.remove_prefix(1);
  while (!value.empty() && space(value.back())) value.remove_suffix(1);
  if (value.size() != 36) return false;
  for (std::size_t index = 0; index < value.size(); ++index) {
    const char c = value[index];
    const bool hyphen = index == 8 || index == 13 || index == 18 || index == 23;
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (hyphen ? c != '-' : !hex) return false;
  }
  if (guid) guid->assign(value);
  return true;
}

Ue3EulaResult AcceptUe3Eula(const std::string& game_root, const std::vector<std::string>& programs,
                            const std::string& prefix_dir, std::int64_t unix_time) {
  Ue3EulaResult result;
  // Only a UDK layout: the launch program in Binaries/Win32 or Binaries/Win64, with
  // InstallInfo.xml and UnSetup.exe in Binaries.
  const auto udk_program = std::any_of(programs.begin(), programs.end(), [](const std::string& program) {
    std::string lower = program;
    std::replace(lower.begin(), lower.end(), '\\', '/');
    std::transform(lower.begin(), lower.end(), lower.begin(), AsciiLower);
    return lower.rfind("binaries/win32/", 0) == 0 || lower.rfind("binaries/win64/", 0) == 0;
  });
  if (!udk_program) return result;
  const auto binaries = std::filesystem::path(game_root) / "Binaries";
  struct stat info {};
  if (::lstat((binaries / "UnSetup.exe").c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return result;
  if (::lstat((binaries / "InstallInfo.xml").c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return result;
  result.found = true;
  const auto fail = [&](std::string why) {
    result.ok = false;
    result.message = std::move(why);
    return result;
  };
  std::string text;
  const int file = ::open((binaries / "InstallInfo.xml").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (file < 0) return fail("cannot read Binaries/InstallInfo.xml");
  char buffer[4096];
  bool read_ok = true;
  while (true) {
    const auto count = ::read(file, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || text.size() + static_cast<std::size_t>(count) > 64u * 1024u) { read_ok = false; break; }
    if (count == 0) break;
    text.append(buffer, static_cast<std::size_t>(count));
  }
  ::close(file);
  if (!read_ok) return fail("cannot read Binaries/InstallInfo.xml");
  if (!ParseUe3InstallGuid(text, &result.guid)) return fail("Binaries/InstallInfo.xml has no install GUID");
  // UDK.exe opens HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\UDK-<guid> in the
  // 32-bit view, then the 64-bit one, and accepts any EULAAccepted value with a nonzero byte;
  // without it the game runs UnSetup.exe /EULA, which the PS5 cannot start.
  const auto key = "Microsoft\\Windows\\CurrentVersion\\Uninstall\\UDK-" + result.guid;
  const std::vector<RegistryValue> values{{"Software\\" + key, "EULAAccepted", "dword:00000001"},
                                          {"Software\\Wow6432Node\\" + key, "EULAAccepted", "dword:00000001"}};
  std::string before, reason;
  {
    auto directory = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
    if (directory) ReadRegularAt(*directory, "system.reg", 32u * 1024u * 1024u, &before, nullptr, true);
  }
  auto intended = before;
  const bool current = !before.empty() && ApplyRegistryValues(&intended, values, unix_time, nullptr) && intended == before;
  if (current) return result;
  if (!ApplyRegistryFileValues(values, prefix_dir, unix_time, &reason, "system.reg")) return fail(reason);
  result.written = true;
  return result;
}

SourceAddonResult RegisterSourceAddonFiles(const std::string& game_root, const std::vector<std::string>& programs,
                                           const std::string& install_dir, const std::string& prefix_dir,
                                           std::int64_t unix_time) {
  SourceAddonResult result;
  // The game folder, else the folder of a launch program (an imported folder may hold the game one level down).
  std::vector<std::string> candidates{""};
  for (auto program : programs) {
    std::replace(program.begin(), program.end(), '\\', '/');
    const auto slash = program.rfind('/');
    if (slash == std::string::npos) continue;
    const auto folder = program.substr(0, slash);
    const auto parts = std::filesystem::path(folder);
    if (folder.empty() || folder.front() == '/' ||
        std::any_of(parts.begin(), parts.end(), [](const std::filesystem::path& part) { return part == ".."; }))
      continue;
    if (std::find(candidates.begin(), candidates.end(), folder) == candidates.end()) candidates.push_back(folder);
  }
  // An entry of a folder by name in any letter case, as Wine finds it (and the game probe's Find): a real folder or
  // a regular file, never a link.
  const auto entry = [](const std::filesystem::path& folder, std::string_view wanted,
                        bool directory) -> std::optional<std::filesystem::path> {
    std::error_code error;
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
      auto name = it->path().filename().string();
      std::transform(name.begin(), name.end(), name.begin(), AsciiLower);
      if (name != wanted) continue;
      struct stat info {};
      if (::lstat(it->path().c_str(), &info) == 0 && (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode)))
        return it->path();
    }
    return std::nullopt;
  };
  // Both markers regular files in a real bin folder, not one a link points at.
  const auto source_layout = [&](const std::string& relative) {
    const auto bin = entry(std::filesystem::path(game_root) / relative, "bin", true);
    return bin && entry(*bin, "engine.dll", false) && entry(*bin, "addoninstaller.exe", false);
  };
  const auto match = std::find_if(candidates.begin(), candidates.end(), source_layout);
  if (match == candidates.end()) return result;
  result.found = true;
  auto folder = install_dir;
  while (!folder.empty() && folder.back() == '\\') folder.pop_back();
  if (!folder.empty() && !match->empty()) {
    auto relative = *match;
    std::replace(relative.begin(), relative.end(), '/', '\\');
    folder += "\\" + relative;
  }
  // Playden's game folders are printable ASCII; anything else is not guessed at in Wine's text form.
  const bool printable = std::all_of(folder.begin(), folder.end(), [](char c) { return c >= 0x20 && c < 0x7f; });
  if (folder.empty() || !printable) {
    result.ok = false;
    result.message = "the game folder has no usable Windows path";
    return result;
  }
  // Wine's text form of a REG_SZ: quoted, with backslashes and quotes escaped.
  const auto text = [](const std::string& value) {
    std::string out = "\"";
    for (const char c : value) {
      if (c == '\\' || c == '"') out += '\\';
      out += c;
    }
    return out + "\"";
  };
  // gameui.dll reads only the .vpk value; the rest is what addoninstaller.exe /register writes on Windows, with the
  // program path unquoted as it writes it. File extension keys are shared by both registry views, so there is no
  // Wow6432Node copy (a 32-bit Left 4 Dead 2 on Windows leaves none).
  const auto installer = folder + "\\bin\\addoninstaller.exe";
  const std::vector<RegistryValue> values{
      {"Software\\Classes\\.vpk", "", text("sourceaddonfile"), true},
      {"Software\\Classes\\sourceaddonfile", "", text("Source Game Add-on"), true},
      {"Software\\Classes\\sourceaddonfile\\DefaultIcon", "", text(installer + ",0"), true},
      {"Software\\Classes\\sourceaddonfile\\shell\\open\\command", "", text(installer + " %1"), true}};
  std::string before, reason;
  {
    auto directory = ManagedDirectory::Open(prefix_dir, DirectoryPolicy::kOpenTree);
    if (directory) ReadRegularAt(*directory, "system.reg", 32u * 1024u * 1024u, &before, nullptr, true);
  }
  auto intended = before;
  if (!before.empty() && ApplyRegistryValues(&intended, values, unix_time, nullptr) && intended == before) return result;
  if (!ApplyRegistryFileValues(values, prefix_dir, unix_time, &reason, "system.reg")) {
    result.ok = false;
    result.message = reason;
    return result;
  }
  result.written = true;
  return result;
}

}  // namespace playden::runtime

namespace playden::runtime {

const std::vector<std::string>& SettingsKitCapabilityNames() {
  // Sorted, as a kit manifest lists them.
  static const std::vector<std::string> names = {kKitAudioMicrophone, kKitDisplay120Hz, kKitDisplayFpsCounter,
                                                 kKitDisplayFramegen, kKitDisplayHud,
                                                 kKitHelperProcess, kKitInputMap, kKitInputPlaystation, kKitInputRumble,
                                                 kKitLauncherMap, kKitLauncherMode, kKitAudioVolume, kKitDxvkConfig, kKitDxvkPresent,
                                                 kKitInputTuning, kKitEnvironment,
                                                 kKitTitleNotify, kKitTouchpadSwitch};
  return names;
}

KitCapabilities KitCapabilitiesFromManifest(const std::vector<std::string>& capabilities, bool bottle_access) {
  const auto has = [&](const char* name) {
    return std::find(capabilities.begin(), capabilities.end(), name) != capabilities.end();
  };
  KitCapabilities kit;
  // DXVK reads dxvk.conf from the game's working directory without any runtime support (checked on the console
  // with DXVK 2.6.2: a frame cap there halved HL2's frame rate), so a kit shipping DXVK needs no extra capability.
  kit.dxvk_config = has(kKitDxvkConfig) || has(kKitDxvk);
  kit.dxvk_present = has(kKitDxvkPresent);
  kit.environment = has(kKitEnvironment);
  kit.input_tuning = has(kKitInputTuning);
  kit.audio_volume = has(kKitAudioVolume);
  kit.audio_microphone = has(kKitAudioMicrophone);
  kit.shared_sections = has(kKitSharedSections);
  kit.title_any_id = has(kKitTitleAnyId);
  kit.game_root_unowned = has(kKitGameRootUnowned);
  kit.publication_open_modes = has(kKitPublicationOpenModes);
  kit.title_shared_runtime = has(kKitTitleSharedRuntime);
  kit.opengl_zink = has(kKitOpenGLZink);
  kit.wine_mono = has(kKitWineMono);
  kit.vkd3d_proton = has(kKitVkd3dProton);
  kit.driver_threads = has(kKitDriverThreads);
  kit.game_root_usb_search = has(kKitGameRootUsbSearch);
  kit.steam_library_path = has(kKitSteamLibraryPath);
  kit.windows_locale = has(kKitWindowsLocale);
  kit.amd_ags = has(kKitAmdAgs);
  kit.display_120hz = has(kKitDisplay120Hz);
  kit.profile_version_2 = has(kKitProfileVersion2);
  kit.input_rumble = has(kKitInputRumble);
  kit.display_framegen = has(kKitDisplayFramegen);
  kit.display_fps_counter = has(kKitDisplayFpsCounter);
  kit.display_hud = has(kKitDisplayHud);
  kit.launcher_mode = has(kKitLauncherMode);
  kit.launcher_chain_hops = kit.launcher_mode && has(kKitLauncherChainHops);
  kit.launcher_after = kit.launcher_mode && has(kKitLauncherAfter);
  kit.touchpad_switch = has(kKitTouchpadSwitch);
  kit.input_playstation = has(kKitInputPlaystation);
  kit.input_map = has(kKitInputMap);
  kit.launcher_map = has(kKitLauncherMap);
  kit.title_notify = has(kKitTitleNotify);
  kit.helper_process = has(kKitHelperProcess);
  // No capability of its own: every kit Playden accepts with helper-process has it (kit 0.33 and later).
  kit.helper_launcher_identity = kit.helper_process;
  // Nor has PW_SUBPAGE_FIXES (prospero-win 4d2f33a): it came in kit 0.33 just before input-map, and every kit with
  // input-map has it. The title reads it from [debug] env, which Playden writes for a kit with Zink.
  kit.subpage_fixes = kit.input_map && kit.opengl_zink;
  kit.launch_arguments_4096 = has(kKitLaunchArguments4096);
  kit.large_address_aware = has(kKitLargeAddressAware);
  kit.nsiproxy_switch = has(kKitNsiproxySwitch);
  kit.usb_hid = has(kKitUsbHid);
  // PW_MEDIA_NO_D3D11 (prospero-win 8abc3111) has no capability of its own: it came in kit 0.45, and usb-hid in 0.46. The
  // title reads it from [debug] env, like PW_SUBPAGE_FIXES.
  kit.system_memory_video = kit.usb_hid && kit.opengl_zink;
  kit.syscall_dispatch = has(kKitSyscallDispatch);
  kit.environment_file_budgets = has(kKitEnvironmentFileBudgets);
  kit.registry = bottle_access;
  return kit;
}

bool KitDependsOnTitleRuntime(const KitCapabilities& kit) {
  // Byte for byte: every member is a bool, so equal capabilities have equal bytes, and a capability added to
  // KitForTitleRuntime counts here without a second list to keep in step.
  static_assert(std::has_unique_object_representations_v<KitCapabilities>, "KitCapabilities holds only bools");
  const auto older = KitForTitleRuntime(kit, false);
  return std::memcmp(&older, &kit, sizeof kit) != 0;
}

KitCapabilities KitForTitleRuntime(KitCapabilities kit, bool title_runtime_current,
                                   std::optional<KitVersion> title_kit) {
  // A title behind the installed kit still runs the runtime of the kit it was made with (title_kit, from its owner
  // marker): what that kit already had, the title keeps. The marker names the kit's runtime artifact, which a kit
  // can share with the one before it, so each version below is the first runtime label from which every kit in
  // dependencies.lock.json's history has the capability (kit 0.22 kept 0.21's label but added nsiproxy-switch; the
  // first 0.18 builds lacked fps_counter and mode = playstation). Without the title's version everything waits.
  const auto lacks = [&](KitVersion since) { return !title_runtime_current && !(title_kit && *title_kit >= since); };
  // No released kit has it yet: only a title on the kit's own runtime reads chain_hops, the rest keep the full chain.
  if (!title_runtime_current) kit.launcher_chain_hops = false;
  // Nor after: an older title refuses the key, and its Epic launcher keeps starting on the game's controls.
  if (!title_runtime_current) kit.launcher_after = false;
  // An older title refuses the search form outright, and nothing the player chose waits on it.
  if (lacks({0, 19})) kit.game_root_usb_search = false;
  // Nor does an older title read [steam]: the game keeps its Z: paths until its runtime is updated.
  if (lacks({0, 25}) && kit.steam_library_path) {
    kit.steam_library_path = false;
    kit.steam_library_path_needs_update = true;
  }
  // Nor [runtime] system_locale and user_locale: an older title refuses the keys.
  if (lacks({0, 30}) && kit.windows_locale) {
    kit.windows_locale = false;
    kit.windows_locale_needs_update = true;
  }
  // Nor has an older title's Wine the built-in amd_ags_x64.dll.
  if (lacks({0, 36}) && kit.amd_ags) {
    kit.amd_ags = false;
    kit.amd_ags_needs_update = true;
  }
  if (lacks({0, 12}) && kit.display_120hz) {
    kit.display_120hz = false;
    kit.display_120hz_needs_update = true;
  }
  if (lacks({0, 13}) && kit.profile_version_2) {
    kit.profile_version_2 = false;
    kit.profile_version_2_needs_update = true;
  }
  // An older title refuses [audio]: volume and microphone wait for its update.
  if (lacks({0, 30}) && kit.audio_volume) {
    kit.audio_volume = false;
    kit.audio_volume_needs_update = true;
  }
  if (lacks({0, 30}) && kit.audio_microphone) {
    kit.audio_microphone = false;
    kit.audio_microphone_needs_update = true;
  }
  if (lacks({0, 14}) && kit.input_rumble) {
    kit.input_rumble = false;
    kit.input_rumble_needs_update = true;
  }
  if (lacks({0, 15}) && kit.display_framegen) {
    kit.display_framegen = false;
    kit.display_framegen_needs_update = true;
  }
  if (lacks({0, 19}) && kit.display_fps_counter) {
    kit.display_fps_counter = false;
    kit.display_fps_counter_needs_update = true;
  }
  if (lacks({0, 35}) && kit.display_hud) {
    kit.display_hud = false;
    kit.display_hud_needs_update = true;
  }
  if (lacks({0, 18}) && kit.launcher_mode) {
    kit.launcher_mode = false;
    kit.launcher_mode_needs_update = true;
  }
  if (lacks({0, 24}) && kit.touchpad_switch) {
    kit.touchpad_switch = false;
    kit.touchpad_switch_needs_update = true;
  }
  // An older title refuses map = 1: a layout waits for the title's update.
  if (lacks({0, 33}) && kit.input_map) {
    kit.input_map = false;
    kit.input_map_needs_update = true;
  }
  // An older title refuses map = 1 in [launcher]: a held layout waits for the title's update.
  if (lacks({0, 34}) && kit.launcher_map) {
    kit.launcher_map = false;
    kit.launcher_map_needs_update = true;
  }
  if (lacks({0, 19}) && kit.input_playstation) {
    kit.input_playstation = false;
    kit.input_playstation_needs_update = true;
  }
  if (lacks({0, 24}) && kit.helper_process) {
    kit.helper_process = false;
    kit.helper_process_needs_update = true;
  }
  if (lacks({0, 33}) && kit.helper_launcher_identity) {
    kit.helper_launcher_identity = false;
    kit.helper_launcher_identity_needs_update = true;
  }
  if (lacks({0, 33}) && kit.subpage_fixes) {
    kit.subpage_fixes = false;
    kit.subpage_fixes_needs_update = true;
  }
  if (lacks({0, 45}) && kit.system_memory_video) {
    kit.system_memory_video = false;
    kit.system_memory_video_needs_update = true;
  }
  if (lacks({0, 46}) && kit.usb_hid) {
    kit.usb_hid = false;
    kit.usb_hid_needs_update = true;
  }
  // Kit 0.41 is the first with syscall-dispatch (Wine 1053).
  if (lacks({0, 41}) && kit.syscall_dispatch) {
    kit.syscall_dispatch = false;
    kit.syscall_dispatch_needs_update = true;
  }
  if (lacks({0, 24}) && kit.title_notify) {
    kit.title_notify = false;
    kit.title_notify_needs_update = true;
  }
  if (lacks({0, 21}) && kit.launch_arguments_4096) {
    kit.launch_arguments_4096 = false;
    kit.launch_arguments_4096_needs_update = true;
  }
  if (lacks({0, 21}) && kit.large_address_aware) {
    kit.large_address_aware = false;
    kit.large_address_aware_needs_update = true;
  }
  if (lacks({0, 23}) && kit.nsiproxy_switch) {
    kit.nsiproxy_switch = false;
    kit.nsiproxy_switch_needs_update = true;
  }
  if (lacks({0, 21}) && kit.environment_file_budgets) {
    kit.environment_file_budgets = false;
    kit.environment_file_budgets_needs_update = true;
  }
  return kit;
}

bool BuildSettingsLaunchPlan(const SettingsLaunchInput& input, SettingsLaunchPlan* plan, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  if (!input.recipe || !plan) return fail("no recipe or plan output");
  if (input.record.preset_id.empty()) {
    if (input.preset && (input.preset->id != "playden-default" || !input.preset->settings.empty()))
      return fail("default record does not match the supplied preset");
  } else if (!input.preset || input.preset->id != input.record.preset_id) {
    return fail("record preset is missing or does not match the supplied preset");
  }
  SettingsLaunchPlan out;
  out.app_id = input.recipe->app_id;
  // The title holds the id in 64 bytes: a longer community recipe id goes as its alias.
  out.recipe_id = InstalledRecipeId(input.recipe->id);
  out.recipe_version = RecipeVersionTag(*input.recipe);
  EffectiveSettings settings;
  SettingsError error;
  if (!BuildEffectiveSettings(*input.recipe, input.preset, input.record.overrides, input.kit, &settings, &error))
    return fail(error.setting_id.empty() ? error.message : error.setting_id + ": " + error.message);
  settings.layout_names = input.layout_names;
  ProsperoProfile profile;
  if (!RenderProsperoProfile(*input.recipe, settings, input.target, &profile, reason)) return false;
  out.profile_id = profile.id;
  out.profile_bytes = std::move(profile.text);
  out.settings_revision = input.record.revision;
  if (!settings.launch) return fail("no launch option");
  out.launch_entry = *settings.launch;
  out.launch_entry_id = out.launch_entry.id;

  // Every preset the profile names must ship with it, or the runtime refuses the profile.
  const auto& preset = settings.values.at("controller_preset").value;
  if (!preset.empty() && preset != "none") {
    if (preset.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos)
      return fail("controller preset name is not valid");
    auto directory = ManagedDirectory::Open(input.runtime_dir + "/input",
                                            DirectoryPolicy::kApprovedTree);
    if (!directory) return fail("controller preset " + preset + " is not available");
    std::string bytes;
    const auto file = preset + ".input";
    const auto read = ReadRegularAt(*directory, file.c_str(), kProsperoMaxProfileBytes, &bytes);
    if (read != RelativeRead::kPresent || bytes.find("[input]") == std::string::npos)
      return fail("controller preset " + preset + " is not available");
    out.input_presets.emplace_back(file, std::move(bytes));
  }
  out.dxvk_config = RenderDxvkConfig(settings);
  out.registry = RenderRegistryValues(settings, input.target);
  *plan = std::move(out);
  return true;
}

bool ApplySettingsFiles(const SettingsLaunchPlan& plan, const std::string& install_root, const std::string& prefix_dir,
                        std::int64_t unix_time, std::string* reason) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  if (plan.launch_entry.id.empty() || plan.launch_entry.id != plan.launch_entry_id)
    return fail("no matching launch option");
  auto directory = OpenLaunchDirectory(plan.launch_entry, install_root);
  if (!directory) return fail("launch working folder is not a safe directory");
  std::string existing;
  mode_t existing_mode = 0644;
  const auto read = ReadRegularAt(*directory, "dxvk.conf", 256u * 1024u, &existing, &existing_mode);
  const bool has_config = read == RelativeRead::kPresent;
  const auto close_fail = [&](std::string why) { return fail(std::move(why)); };
  if (read == RelativeRead::kError) return close_fail("cannot read dxvk.conf");
  if (has_config && existing.compare(0, std::char_traits<char>::length(kDxvkHeader), kDxvkHeader) != 0)
    return close_fail("the game folder has its own dxvk.conf; Playden will not replace it");
  // This is a stopped-title file operation, not a cross-directory transaction.
  // Restore config bytes/mode on registry failure and surface failed rollback.
  // The integration owner journals readiness and reconciles any interrupted apply.
  bool changed = false;
  if (plan.dxvk_config.empty()) {
    if (has_config) {
      if (!directory->RemoveRegularFile("dxvk.conf")) return close_fail("cannot remove dxvk.conf");
      if (!directory->Sync()) return close_fail("cannot sync dxvk.conf removal; reconciliation required");
      changed = true;
    }
  } else if (!has_config || existing != plan.dxvk_config) {
    if (!WriteAtomicAt(*directory, "dxvk.conf", plan.dxvk_config, 0644, true))
      return close_fail("cannot commit dxvk.conf; reconciliation required");
    changed = true;
  }
  if (!plan.registry.empty() && !ApplyRegistryFileValues(plan.registry, prefix_dir, unix_time, reason)) {
    const auto registry_reason = reason ? *reason : std::string("registry apply failed");
    if (changed) {
      const bool restored = has_config
          ? WriteAtomicAt(*directory, "dxvk.conf", existing, existing_mode)
          : (directory->RemoveRegularFile("dxvk.conf") && directory->Sync());
      if (!restored)
        return close_fail("settings rollback failed; reconciliation required: " + registry_reason);
    }
    return close_fail("settings apply failed; reconciliation required: " + registry_reason);
  }
  return true;
}

}  // namespace playden::runtime

namespace playden::runtime {

namespace {

// A shared controller layout goes with the controller mode it was made for, even when that mode is Playden's default
// or the base's: a recipient whose own recipe sets another mode would get the layout in it (keyboard mode drops every
// pad: target).
void CarryLayoutMode(const EffectiveSettings& settings, std::map<std::string, std::string>* defaults) {
  // The held layout (Touchpad hold) goes with its mode too, even when that is the default Keyboard and mouse.
  if (const auto held = defaults->find("touchpad_hold_layout");
      held != defaults->end() && !held->second.empty() && !defaults->count("touchpad_hold_controller"))
    if (const auto mode = settings.values.find("touchpad_hold_controller");
        mode != settings.values.end() && (mode->second.available || mode->second.waits_for_update))
      (*defaults)["touchpad_hold_controller"] = ChosenValue(mode->second);
  const auto layout = defaults->find("controller_layout");
  if (layout == defaults->end() || layout->second.empty() || defaults->count("controller")) return;
  const auto controller = settings.values.find("controller");
  if (controller == settings.values.end() || (!controller->second.available && !controller->second.waits_for_update))
    return;
  (*defaults)["controller"] = ChosenValue(controller->second);
}

}  // namespace

std::string UsbHidSelection(std::string_view entries) {
  return EnvironmentValueOf(entries, "PW_USB_HID");
}

std::string WithoutUsbHid(std::string_view entries) {
  std::string kept;
  const auto original = entries;
  bool removed = false;
  while (!entries.empty()) {
    const auto end = entries.find(';');
    auto entry = entries.substr(0, end);
    auto name = entry.substr(0, entry.find('='));
    while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
    while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
    if (EnvironmentNameUpper(name) == "PW_USB_HID") {
      removed = true;
    } else if (!entry.empty()) {
      if (!kept.empty()) kept += ';';
      kept += entry;
    }
    if (end == std::string_view::npos) break;
    entries.remove_prefix(end + 1);
  }
  return removed ? kept : std::string(original);
}

static void RemoveLocalUsb(GameRecipe& shared) {
  shared.locked.erase("usb_controllers");
  auto env = shared.defaults.find("environment");
  if (env == shared.defaults.end() || !EnvironmentSetsName(env->second, "PW_USB_HID")) return;
  env->second = WithoutUsbHid(env->second);
  if (env->second.empty()) {
    shared.locked.erase("environment");
    shared.defaults.erase(env);
  }
}

CommunityRecipe BuildCommunityRecipe(const GameRecipe& recipe, const EffectiveSettings& settings, const GameRef& game,
                                     std::string game_name, std::string made_on) {
  CommunityRecipe out;
  auto& shared = out.recipe;
  out.game = game;
  out.game_name = std::move(game_name);
  const bool epic_copy = (made_on.empty() ? game.store : made_on) == kRecipeStoreEpic;
  if (made_on != game.store) out.made_on = std::move(made_on);
  // The author picks the slug (and the title): the export leaves both empty.
  shared.id = CommunityRecipeIdFor(game, {});
  shared.version = 1;
  shared.name = recipe.name;
  if (settings.launch) {
    shared.launch_entries = {*settings.launch};
    out.executable = settings.launch->executable;
  }
  const auto value = [&](const char* id) -> const EffectiveValue& { return settings.values.at(id); };
  shared.arguments = value("arguments").value;
  shared.resolution_arguments = recipe.resolution_arguments;
  shared.dll_overrides = settings.dll_overrides;
  shared.architecture = settings.architecture.empty() ? recipe.architecture : settings.architecture;
  shared.runtime = recipe.runtime;
  shared.prefix = recipe.prefix;
  shared.graphics = settings.graphics;
  // What the files showed, without the graphics value: that has its own field.
  shared.detected = recipe.detected.substr(0, recipe.detected.find(" graphics="));
  // The recipe fields above carry the program, arguments and overrides; the rest are defaults, but not the player's
  // own rows. Steam features = Online is shared: some games only work with it.
  static const std::set<std::string> fields = {"launch_option", "program", "program_folder", "program_arguments",
                                               "arguments", "architecture", "dll_overrides", "library_overrides",
                                               "graphics"};
  for (const auto& definition : SettingsCatalogue()) {
    const auto& row = settings.values.at(definition.id);
    // Steam library folder's own default differs by install (a new install starts on Steam's folder), so a chosen
    // Playden's folder is carried like any other choice.
    // Epic sign-in only means something for the Epic copy: one a preset brought to another store's game stays out.
    if (fields.count(definition.id) || IsPersonalSettingRow(definition.id) || !row.available ||
        row.source == ValueSource::kPlayden || (definition.id == "epic_sign_in" && !epic_copy) ||
        (row.value == definition.playden_default && definition.id != "steam_library_path"))
      continue;
    shared.defaults[definition.id] = row.value;
  }
  CarryLayoutMode(settings, &shared.defaults);
  for (const auto& id : recipe.locked)
    if (!settings.values.at(id).unlocked) shared.locked.insert(id);
  // What the bottle gets and what the kit must provide stay with the game.
  shared.registry = recipe.registry;
  shared.ini = recipe.ini;
  shared.requirements = recipe.requirements;
  RemoveLocalUsb(shared);
  out.status = "untested";
  return out;
}

bool IsProgramRow(std::string_view id) {
  return id == "launch_option" || id == "program" || id == "program_folder" || id == "program_arguments" ||
         id == "architecture" || id == "arguments" || id == "dll_overrides";
}

bool IsPersonalSettingRow(std::string_view id) {
  return id == "usb_controllers" || id == "extra_arguments" || id == "start_check" || id == "logging" ||
         id == "performance_overlay" || id == "overlay_detail" || id == "steam_sign_in" || id == "game_invites" || id == "locale";
}

CommunityRecipe BuildSettingsOnlyRecipe(const CommunityRecipe& base, const EffectiveSettings& before,
                                        const EffectiveSettings& after, const GameRef& game, std::string game_name,
                                        std::string made_on) {
  CommunityRecipe out;
  out.format_version = kCommunitySettingsOnlyFormat;
  out.game = game;
  out.game_name = std::move(game_name);
  const bool epic_copy = (made_on.empty() ? game.store : made_on) == kRecipeStoreEpic;
  if (made_on != game.store) out.made_on = std::move(made_on);
  auto& shared = out.recipe;
  shared.id = CommunityRecipeIdFor(game, {});
  shared.version = 1;
  shared.name = base.recipe.name;
  shared.architecture.clear();
  shared.runtime.clear();
  shared.prefix.clear();
  // Graphics is a field of its own: the base's, or the player's when they changed it.
  shared.graphics = after.graphics != before.graphics ? after.graphics : base.recipe.graphics;
  // A base shared with Graphics = Automatic (an earlier Playden wrote the player's auto) passes on no graphics (#1525).
  if (ChoiceFollowsGame("graphics", shared.graphics)) shared.graphics.clear();
  shared.defaults = base.recipe.defaults;
  // Not even from the base: a recipe shared before a row became the player's own may still carry it.
  for (auto it = shared.defaults.begin(); it != shared.defaults.end();)
    it = IsPersonalSettingRow(it->first) ? shared.defaults.erase(it) : std::next(it);
  shared.requirements = base.recipe.requirements;
  // Rows written elsewhere or not at all: the program rows stay the base's, graphics has its field, and the player's
  // own rows are not shared. Steam features = Online is: some games only work with it.
  for (const auto& definition : SettingsCatalogue()) {
    if (IsProgramRow(definition.id) || definition.id == "graphics" || IsPersonalSettingRow(definition.id)) continue;
    if (definition.id == "epic_sign_in" && !epic_copy) continue;
    const auto found_after = after.values.find(definition.id);
    const auto found_before = before.values.find(definition.id);
    if (found_after == after.values.end() || !found_after->second.available) continue;
    // A row that only has Playden's default, the game's own included (kGameDefaultPrefix), is nobody's change.
    if (found_after->second.source == ValueSource::kPlayden) continue;
    if (found_before != before.values.end() && ChosenValue(found_before->second) == ChosenValue(found_after->second))
      continue;
    shared.defaults[definition.id] = ChosenValue(found_after->second);
  }
  CarryLayoutMode(after, &shared.defaults);
  RemoveLocalUsb(shared);
  out.status = "untested";
  return out;
}

std::string SerializeCommunityRecipe(const CommunityRecipe& community) {
  const auto quoted = [](const std::string& text) { return "\"" + json::escape(text) + "\""; };
  const auto& recipe = community.recipe;
  const bool settings_only = IsSettingsOnlyRecipe(community);
  // One field per line, so a change to a shared recipe reads well in a pull request.
  std::string text = "{\n  \"recipe_id\": " + quoted(recipe.id) + ",\n  \"recipe_version\": " +
                     std::to_string(recipe.version) + ",\n  \"game\": {\"store\": " + quoted(community.game.store) +
                     ", \"key\": " + quoted(community.game.key) + ", \"name\": " + quoted(community.game_name) + "}" +
                     (community.made_on.empty() ? std::string() : ",\n  \"made_on\": " + quoted(community.made_on)) +
                     ",\n  \"name\": " + quoted(recipe.name);
  if (settings_only) {
    // Only what Playden doesn't fill in from its own recipe for the copy.
    if (!recipe.graphics.empty()) text += ",\n  \"graphics\": " + quoted(recipe.graphics);
    text += ",\n  \"defaults\": {";
  } else {
    text += ",\n  \"launch_entries\": [";
  }
  for (std::size_t index = 0; !settings_only && index < recipe.launch_entries.size(); ++index) {
    const auto& entry = recipe.launch_entries[index];
    text += std::string(index ? "," : "") + "\n    {\"id\": " + quoted(entry.id) + ", \"label\": " + quoted(entry.label) +
            ", \"executable\": " + quoted(entry.executable) + ", \"working_directory\": " +
            quoted(entry.working_directory) + ", \"arguments\": " + quoted(entry.arguments) +
            (entry.in_install_root ? ", \"in_install_root\": true" : "") + "}";
  }
  if (!settings_only)
    text += "\n  ],\n  \"arguments\": " + quoted(recipe.arguments) + ",\n  \"resolution_arguments\": " +
            quoted(recipe.resolution_arguments) + ",\n  \"dll_overrides\": " + quoted(recipe.dll_overrides) +
            ",\n  \"architecture\": " + quoted(recipe.architecture) + ",\n  \"runtime\": " + quoted(recipe.runtime) +
            ",\n  \"prefix\": " + quoted(recipe.prefix) + ",\n  \"graphics\": " + quoted(recipe.graphics) +
            (recipe.detected.empty() ? std::string() : ",\n  \"detected\": " + quoted(recipe.detected)) +
            ",\n  \"defaults\": {";
  bool first = true;
  for (const auto& [id, value] : recipe.defaults) {
    text += std::string(first ? "" : ",") + "\n    " + quoted(id) + ": " + quoted(value);
    first = false;
  }
  text += first ? "},\n  \"locked\": [" : "\n  },\n  \"locked\": [";
  first = true;
  for (const auto& id : recipe.locked) {
    text += std::string(first ? "" : ", ") + quoted(id);
    first = false;
  }
  text += "]";
  if (!recipe.requirements.empty()) {
    text += ",\n  \"requirements\": {";
    first = true;
    for (const auto& [name, value] : recipe.requirements) {
      text += std::string(first ? "" : ", ") + quoted(name) + ": " + quoted(value);
      first = false;
    }
    text += "}";
  }
  if (!settings_only && !recipe.registry.empty()) {
    // Grouped by key as ParseGameRecipe reads it; data holds the quoted string.
    std::map<std::string, std::vector<const RegistryValue*>> keys;
    for (const auto& value : recipe.registry) keys[value.key].push_back(&value);
    text += ",\n  \"registry\": {";
    first = true;
    for (const auto& [key, values] : keys) {
      text += std::string(first ? "" : ",") + "\n    " + quoted(key) + ": {";
      for (std::size_t index = 0; index < values.size(); ++index)
        text += std::string(index ? ", " : "") + quoted(values[index]->name) + ": " +
                quoted(values[index]->data.substr(1, values[index]->data.size() - 2));
      text += "}";
      first = false;
    }
    text += "\n  }";
  }
  if (!settings_only && !recipe.ini.empty()) text += ",\n  \"ini\": " + SerializeIniValues(recipe.ini, "\n    ", "\n  ");
  if (!settings_only) text += ",\n  \"executable\": " + quoted(community.executable);
  text += ",\n  \"community\": {\n    \"format_version\": " + std::string(settings_only ? "2" : "1") +
          ",\n    \"title\": " +
          quoted(community.title) + ",\n    \"tested_kit\": " + quoted(community.tested_kit) +
          // min_kit is a requirement someone sets by hand; an empty one is left out.
          (community.min_kit.empty() ? std::string() : ",\n    \"min_kit\": " + quoted(community.min_kit)) +
          ",\n    \"tested_firmware\": " + quoted(community.tested_firmware) +
          ",\n    \"tested_date\": " + quoted(community.tested_date) + ",\n    \"status\": " +
          quoted(community.status) + ",\n    \"notes\": " + quoted(community.notes) + ",\n    \"author\": " +
          quoted(community.author) + ",\n    \"contributors\": [";
  for (std::size_t index = 0; index < community.contributors.size(); ++index)
    text += std::string(index ? ", " : "") + quoted(community.contributors[index]);
  text += "]";
  if (!community.base_repository.empty())
    text += ",\n    \"base\": {\"repository\": " + quoted(community.base_repository) + ", \"path\": " +
            quoted(community.base_path) + ", \"revision\": " + quoted(community.base_revision) + "}";
  return text + "\n  }\n}\n";
}

bool ParseCommunityRecipe(std::string_view text, CommunityRecipe* community, std::string* reason, int newest_format) {
  const auto fail = [&](std::string why) {
    if (reason) *reason = std::move(why);
    return false;
  };
  CommunityRecipe out;
  // The version first: a file this build can't read is refused for that alone, whatever else it holds.
  const auto root = json::parse(text);
  if (!root || !root->object()) return fail("recipe is not a JSON object");
  const auto* meta = root->get("community");
  std::uint64_t format = 0;
  if (!meta || !meta->object() || !ExactUnsigned(meta->get("format_version"), 1000, &format) || format < 1 ||
      format > static_cast<std::uint64_t>(newest_format))
    return fail(newest_format == 1 ? "community recipe needs community.format_version 1"
                                   : "community recipe needs community.format_version 1 to " + std::to_string(newest_format));
  out.format_version = static_cast<int>(format);
  const bool settings_only = out.format_version == kCommunitySettingsOnlyFormat;
  if (!ParseRecipeFile(text, &out.recipe, reason, settings_only)) return false;
  if (!out.recipe.steam_api_copies.empty()) return fail("a community recipe can't carry steam_api_copies");
  if (!out.recipe.game_files.empty()) return fail("a community recipe can't carry game_files");
  if (root->get("keep_steam_stub")) return fail("a community recipe can't carry keep_steam_stub");
  if (!out.recipe.retired_game_files.empty()) return fail("a community recipe can't carry retired_game_files");
  if (out.recipe.launcher_chain_hops != 0) return fail("a community recipe can't carry launcher_chain_hops");
  // ParseGameRecipe read the game object's shape; app_id and steam_appid are refused there.
  const auto* game = root->get("game");
  if (!game || !game->object()) return fail("community recipe needs \"game\": {\"store\", \"key\", \"name\"}");
  for (const auto& [key, value] : *game->object())
    if (key != "store" && key != "key" && key != "name") return fail("game." + key + " is not a game field (store, key, name)");
  if (!StringField(*game, "store", &out.game.store) || !IsRecipeStore(out.game.store))
    return fail("game.store must be steam, epic, gog or imported");
  if (!StringField(*game, "key", &out.game.key) || !IsStoreKey(out.game.store, out.game.key))
    return fail("game.key is not a key of store " + out.game.store);
  if (!StringField(*game, "name", &out.game_name)) return fail("game.name must be a string");
  if (const auto* made_on = root->get("made_on")) {
    if (!made_on->string() || !IsRecipeStore(*made_on->string()))
      return fail("made_on must be steam, epic, gog or imported");
    out.made_on = *made_on->string();
  }
  // The program it is for, in format 1; a settings-only recipe has none: it is for its game alone.
  if (settings_only) {
    if (root->get("executable"))
      return fail("a settings-only recipe (community.format_version 2) can't carry executable: Playden takes the "
                  "program from its own recipe for the copy");
  } else if (!StringField(*root, "executable", &out.executable)) {
    return fail("community recipe needs executable");
  }
  if (out.recipe.id != CommunityRecipeIdFor(out.game, {}) && !CommunityRecipeSlug(out.recipe.id, out.game))
    return fail("recipe_id must be community-<store>-<key>-<slug> for the game object's store and key, at most 128 "
                "bytes, with a slug of 1-32 lowercase letters, digits and single hyphens");
  if (!StringField(*meta, "title", &out.title, false) || !StringField(*meta, "tested_kit", &out.tested_kit, false) ||
      !StringField(*meta, "min_kit", &out.min_kit, false) ||
      !StringField(*meta, "tested_firmware", &out.tested_firmware, false) ||
      !StringField(*meta, "tested_date", &out.tested_date, false) || !StringField(*meta, "status", &out.status) ||
      !StringField(*meta, "notes", &out.notes, false) || !StringField(*meta, "author", &out.author, false))
    return fail("community metadata has a field of the wrong type");
  if (const auto* contributors = meta->get("contributors")) {
    if (!contributors->array()) return fail("contributors must be a list of names");
    for (const auto& name : *contributors->array()) {
      if (!name.string()) return fail("contributors must be a list of names");
      out.contributors.push_back(*name.string());
    }
  }
  if (out.status != "works" && out.status != "playable" && out.status != "broken" && out.status != "untested")
    return fail("status must be works, playable, broken or untested");
  if (const auto* base = meta->get("base")) {
    if (!base->object() || !StringField(*base, "repository", &out.base_repository) ||
        !StringField(*base, "path", &out.base_path) || !StringField(*base, "revision", &out.base_revision, false))
      return fail("base needs repository and path");
  }
  if (settings_only) {
    *community = std::move(out);
    return true;
  }
  for (const auto& entry : out.recipe.launch_entries)
    if (entry.executable == out.executable) {
      *community = std::move(out);
      return true;
    }
  return fail("executable must be one of the launch entries");
}

void BindCommunityRecipe(CommunityRecipe* community, const GameId& game, std::uint32_t runtime_number) {
  community->recipe.app_id = runtime_number;
  community->recipe.game = game;
}

bool CommunityPresetSupported(const CommunityPreset& community, const KitCapabilities& kit) {
  for (const auto& feature : community.requires_prospero_win) {
    if (feature == "profile-environment") { if (!kit.environment) return false; }
    else if (feature == "input-tuning") { if (!kit.input_tuning) return false; }
    // Like the rows they set, these apply once the game's title runs the kit's runtime.
    else if (feature == "audio-volume") { if (!kit.audio_volume && !kit.audio_volume_needs_update) return false; }
    else if (feature == "audio-microphone") {
      if (!kit.audio_microphone && !kit.audio_microphone_needs_update) return false;
    }
    // A runtime name, not a settings one: its values apply once the game's title runs the kit's runtime, like the
    // rows they set (KitForTitleRuntime), so a title that waits for its update may choose the preset too.
    else if (feature == "display-120hz") { if (!kit.display_120hz && !kit.display_120hz_needs_update) return false; }
    else if (feature == "input-rumble") {
      if (!kit.input_tuning && !kit.input_rumble && !kit.input_rumble_needs_update) return false;
    }
    else if (feature == "display-framegen") {
      if (!kit.display_framegen && !kit.display_framegen_needs_update) return false;
    }
    else if (feature == "display-fps-counter") {
      if (!kit.display_fps_counter && !kit.display_fps_counter_needs_update) return false;
    }
    else if (feature == "display-hud") {
      if (!kit.display_hud && !kit.display_hud_needs_update) return false;
    }
    else if (feature == "input-map") {
      if (!kit.input_map && !kit.input_map_needs_update) return false;
    }
    else if (feature == "launcher-map") {
      if (!kit.launcher_map && !kit.launcher_map_needs_update) return false;
    }
    else if (feature == "input-playstation") {
      if (!kit.input_playstation && !kit.input_playstation_needs_update) return false;
    }
    // Legacy PR references are informational sidecar provenance. Unknown feature
    // names or version requirements need verified support before a preset is shown.
    else if (feature.size() < 2 || feature.front() != '#' ||
             !std::all_of(feature.begin() + 1, feature.end(),
                          [](char byte) { return byte >= '0' && byte <= '9'; })) return false;
  }
  return true;
}

}  // namespace playden::runtime
