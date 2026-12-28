#include "runtime/steam_input.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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

// A controller configuration shaped like the ones games ship (controller_xboxone.vdf): two action sets, an action
// layer, groups bound by id, a mode shift and an inactive group.
const char* const kConfig = R"VDF("controller_mappings"
{
	"version"		"3"
	"controller_type"		"controller_xboxone"
	"actions"
	{
		"Menu"
		{
			"title"		"#Set_Menu"
			"StickPadGyro" { "Cursor" { "input_mode" "joystick_move" } }
			"Button" { "select" "#Select" "back" "#Back" }
		}
		"OnFoot"
		{
			"title"		"#Set_OnFoot"
		}
	}
	"action_layers"
	{
		"OnFootQuick" { "title" "#Quick" "parent_set_name" "OnFoot" }
	}
	"group"
	{
		"id"		"0"
		"mode"		"four_buttons"
		"inputs"
		{
			"button_a" { "activators" { "Full_Press" { "bindings" { "binding" "game_action Menu select, #Select" } } } }
			"button_b" { "activators" { "Full_Press" { "bindings" { "binding" "game_action Menu back, #Back" } } } }
		}
	}
	"group"
	{
		"id"		"1"
		"mode"		"joystick_move"
		"gameactions" { "Menu" "Cursor" }
	}
	"group"
	{
		"id"		"2"
		"mode"		"four_buttons"
		"inputs"
		{
			"button_a"
			{
				"activators"
				{
					"Full_Press" { "bindings" { "binding" "game_action OnFoot jump, #Jump" "binding" "game_action OnFoot interact, #Interact" } }
					"Long_Press" { "bindings" { "binding" "game_action OnFoot crouch, #Crouch" } }
				}
			}
			"button_x" { "activators" { "Full_Press" { "bindings" { "binding" "key_press SPACE, #Space" } } } }
		}
	}
	"group"
	{
		"id"		"3"
		"mode"		"joystick_move"
		"gameactions" { "OnFoot" "Move" }
		"inputs" { "click" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot run, #Run" } } } } }
	}
	"group"
	{
		"id"		"4"
		"mode"		"joystick_camera"
		"gameactions" { "OnFoot" "Look" }
	}
	"group"
	{
		"id"		"5"
		"mode"		"trigger"
		"gameactions" { "OnFoot" "Aim" }
		"inputs" { "click" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot zoom, #Zoom" } } } } }
	}
	"group"
	{
		"id"		"6"
		"mode"		"dpad"
		"inputs"
		{
			"dpad_north" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot build, #Build" } } } }
			"dpad_west" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot hud, #Hud" } } } }
		}
	}
	"group"
	{
		"id"		"7"
		"mode"		"four_buttons"
		"inputs"
		{
			"button_a" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot shifted, #Shifted" } } } }
			"button_y" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot quick, #Quick" } } } }
		}
	}
	"group"
	{
		"id"		"8"
		"mode"		"dpad"
		"inputs"
		{
			"dpad_north" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot lean, #Lean" } } } }
			"click" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot melee, #Melee" } } } }
		}
	}
	"group"
	{
		"id"		"9"
		"mode"		"four_buttons"
		"inputs"
		{
			"button_b" { "activators" { "Full_Press" { "bindings" { "binding" "game_action OnFoot inactive, #Inactive" } } } }
		}
	}
	"preset"
	{
		"id"		"0"
		"name"		"Menu"
		"group_source_bindings"
		{
			"0"		"button_diamond active"
			"1"		"joystick active"
		}
	}
	"preset"
	{
		"id"		"1"
		"name"		"OnFoot"
		"group_source_bindings"
		{
			"2"		"button_diamond active"
			"3"		"joystick active"
			"4"		"right_joystick active"
			"5"		"right_trigger active"
			"6"		"dpad active"
			"7"		"button_diamond active modeshift"
			"8"		"right_joystick inactive"
			"9"		"switch inactive"
		}
	}
	"preset"
	{
		"id"		"2"
		"name"		"OnFootQuick"
		"group_source_bindings"
		{
			"7"		"button_diamond active"
		}
	}
	"preset"
	{
		"id"		"3"
		"name"		"Default"
		"group_source_bindings"
		{
			"7"		"button_diamond active"
		}
	}
}
)VDF";

const char* const kManifest = R"VDF("Action Manifest"
{
	"configurations"
	{
		"controller_ps4" { "0" { "path" "controller_ps4.vdf" } }
		"controller_xboxone" { "0" { "path" "Configs\\Controller_XboxOne.vdf" } }
	}
}
)VDF";

// Shaped like Euro Truck Simulator 2's configuration: the UI cursor and the driving camera are sticks in mouse modes. One
// more stick only moves the pointer, which no game action takes. The game reads the controller without Steam Input too,
// and hides it once Steam Input reports one.
const char* const kMouseStickConfig = R"VDF("controller_mappings"
{
	"version"		"3"
	"controller_type"		"controller_xboxone"
	"actions"
	{
		"ui" { "title" "#action_set_ui" }
		"driving" { "title" "#action_set_driving" }
	}
	"group"
	{
		"id"		"0"
		"mode"		"four_buttons"
		"inputs" { "button_a" { "activators" { "Full_Press" { "bindings" { "binding" "game_action ui ui_confirm, #Confirm" } } } } }
	}
	"group"
	{
		"id"		"1"
		"mode"		"joystick_mouse"
		"gameactions" { "ui" "ui_mouse_rel_position" }
	}
	"group"
	{
		"id"		"2"
		"mode"		"joystick_move"
		"gameactions" { "driving" "driving_steering" }
	}
	"group"
	{
		"id"		"3"
		"mode"		"joystick_mouse"
		"gameactions" { "driving" "driving_mouse_look" }
		"inputs" { "click" { "activators" { "Full_Press" { "bindings" { "binding" "game_action driving driving_horn, #Horn" } } } } }
	}
	"group"
	{
		"id"		"4"
		"mode"		"trigger"
		"gameactions" { "driving" "driving_aforward" }
	}
	"group"
	{
		"id"		"5"
		"mode"		"dpad"
		"gameactions" { "driving" "driving_stale" }
		"inputs" { "dpad_north" { "activators" { "Full_Press" { "bindings" { "binding" "game_action driving driving_cam1, #Cam" } } } } }
	}
	"group"
	{
		"id"		"6"
		"mode"		"absolute_mouse"
	}
	"group"
	{
		"id"		"7"
		"mode"		"mouse_region"
		"gameactions" { "ui" "ui_gyro_aim" }
	}
	"preset"
	{
		"id"		"0"
		"name"		"ui"
		"group_source_bindings" { "0" "button_diamond active" "1" "joystick active" "6" "right_joystick active" "7" "gyro active" }
	}
	"preset"
	{
		"id"		"1"
		"name"		"driving"
		"group_source_bindings" { "2" "joystick active" "3" "right_joystick active" "4" "right_trigger active" "5" "dpad active" }
	}
}
)VDF";

const SteamInputActionSet* Find(const std::vector<SteamInputActionSet>& sets, const std::string& name) {
  for (const auto& set : sets)
    if (set.name == name) return &set;
  return nullptr;
}

void Write(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

std::string Read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

void TestConvertsActionSets() {
  const auto sets = ConvertSteamInputConfig(kConfig);
  CHECK(sets.size() == 2);  // the layer and "Default" stay out; a Long_Press (crouch) isn't a plain press
  const auto* menu = Find(sets, "Menu");
  CHECK(menu);
  CHECK(menu->text == "select=A\nback=B\nCursor=LJOY=joystick_move\n");  // each declared action once
  const auto* foot = Find(sets, "OnFoot");
  CHECK(foot);
  CHECK(foot->text ==
        "jump=A\n"
        "interact=A\n"
        "Move=LJOY=joystick_move\n"
        "run=LSTICK\n"
        "Look=RJOY=joystick_camera\n"
        "Aim=RTRIGGER=trigger\n"
        "zoom=DRTRIGGER\n"
        "build=DUP\n"
        "hud=DLEFT\n");
}

void TestLeavesOutMapThatLosesSticks() {
  std::vector<std::string> lost{"left over"};
  CHECK(ConvertSteamInputConfig(kMouseStickConfig, &lost).empty());
  // The stick that moves the pointer itself is lost. A dpad keeps only its buttons: a "gameactions" entry left on it is
  // not a lost stick. Gyro isn't on an Xbox controller.
  CHECK((lost == std::vector<std::string>{"ui/right_joystick"}));
  // A map that keeps every stick and trigger says it lost nothing.
  CHECK(ConvertSteamInputConfig(kConfig, &lost).size() == 2);
  CHECK(lost.empty());
  // A stick in a mode the emulator doesn't have is lost even when another group binds the same action to one that converts.
  const char* const shared = R"VDF("controller_mappings"
{
	"actions" { "foot" { } }
	"group" { "id" "0" "mode" "joystick_camera" "gameactions" { "foot" "look" } }
	"group" { "id" "1" "mode" "flickstick" "gameactions" { "foot" "look" } }
	"preset" { "id" "0" "name" "foot" "group_source_bindings" { "0" "joystick active" "1" "right_joystick active" } }
}
)VDF";
  CHECK(ConvertSteamInputConfig(shared, &lost).empty());
  CHECK((lost == std::vector<std::string>{"foot/look"}));
  // So is one that moves the mouse when another gives the same action a position: the action has one mode.
  const auto two_sticks = [](const std::string& left, const std::string& right) {
    return R"("controller_mappings" { "actions" { "foot" { } }
      "group" { "id" "0" )" + left + R"( "gameactions" { "foot" "look" } }
      "group" { "id" "1" )" + right + R"( "gameactions" { "foot" "look" } }
      "preset" { "id" "0" "name" "foot" "group_source_bindings" { "0" "joystick active" "1" "right_joystick active" } } })";
  };
  const std::string camera = R"("mode" "joystick_camera")", mouse = R"("mode" "joystick_mouse")";
  const std::string fast = R"("mode" "joystick_mouse" "settings" { "sensitivity" "300" })";
  for (const auto& mixed : {two_sticks(camera, mouse), two_sticks(mouse, camera), two_sticks(mouse, fast)}) {
    CHECK(ConvertSteamInputConfig(mixed, &lost).empty());
    CHECK((lost == std::vector<std::string>{"foot/look"}));
  }
  const auto kept = ConvertSteamInputConfig(two_sticks(camera, mouse), &lost, true);
  CHECK(kept.size() == 1 && kept[0].text == "look=LJOY=joystick_camera\n" && !SteamInputMovesMouse(kept));
  const auto both = ConvertSteamInputConfig(two_sticks(mouse, mouse), &lost);
  CHECK(lost.empty() && both.size() == 1 && both[0].text == "look=LJOY,RJOY=absolute_mouse\n" && SteamInputMovesMouse(both));
  // Asked for anyway (Steam Input = Steam Input): the sets keep what converts, and still say what was lost.
  const auto partial = ConvertSteamInputConfig(kMouseStickConfig, &lost, true);
  CHECK(lost.size() == 1);
  CHECK(partial.size() == 2);
  const auto* ui = Find(partial, "ui");
  CHECK(ui && ui->text == "ui_confirm=A\nui_mouse_rel_position=LJOY=absolute_mouse\n");
  const auto* driving = Find(partial, "driving");
  CHECK(driving && driving->text.find("driving_steering=LJOY=joystick_move\n") != std::string::npos &&
        driving->text.find("driving_mouse_look=RJOY=absolute_mouse\n") != std::string::npos);
  CHECK(driving->text.find("driving_horn=RSTICK\n") != std::string::npos);  // that stick's click still works
}

void TestRejectsOtherText() {
  CHECK(ConvertSteamInputConfig("").empty());
  CHECK(ConvertSteamInputConfig("\"Action Manifest\" { }").empty());
  CHECK(ConvertSteamInputConfig("\"controller_mappings\" { \"actions\" { \"Menu\" { } } }").empty());
  CHECK(ConvertSteamInputConfig("\"controller_mappings\" {").empty());
}

void TestPicksXboxConfig() {
  CHECK(SteamInputConfigPath(kManifest) == "Configs\\Controller_XboxOne.vdf");
  CHECK(SteamInputConfigPath("\"Action Manifest\" { \"configurations\" { \"controller_ps4\" { \"0\" { \"path\" \"p.vdf\" } } } }") ==
        "p.vdf");
  CHECK(SteamInputConfigPath("\"Action Manifest\" { }").empty());
  CHECK(SteamInputConfigPath("nope").empty());
}

fs::path TempRoot(const char* name) {
  const auto root = fs::temp_directory_path() / (std::string(name) + "-" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root);
  return fs::canonical(root);
}

void TestFindsManifestInInstall() {
  const auto root = TempRoot("playden-steam-input");
  bool found = true;
  CHECK(SteamInputActionSets(root.string(), nullptr, false, &found).empty());
  CHECK(!found);
  // A FIFO where the cache would be is refused at once, never waited on.
  CHECK(::mkfifo((root / kSteamInputConfigFile).c_str(), 0644) == 0);
  CHECK(!ReadSteamInputConfigCache(root.string()));
  fs::remove(root / kSteamInputConfigFile);
  Write(root / "GAMEDATA" / "INPUT" / "STEAM_INPUT_MANIFEST.VDF", kManifest);
  // The configuration it names isn't there: the manifest doesn't count, so one from Steam can.
  CHECK(SteamInputActionSets(root.string(), nullptr, false, &found).empty());
  CHECK(!found);
  Write(root / "GAMEDATA" / "INPUT" / "configs" / "controller_xboxone.vdf", kConfig);
  const auto sets = SteamInputActionSets(root.string());
  CHECK(sets.size() == 2);
  CHECK(Find(sets, "OnFoot"));
  // A manifest can't point out of its folder.
  Write(root / "GAMEDATA" / "INPUT" / "STEAM_INPUT_MANIFEST.VDF",
        "\"Action Manifest\" { \"configurations\" { \"controller_xboxone\" { \"0\" { \"path\" \"../outside.vdf\" } } } }");
  Write(root / "GAMEDATA" / "outside.vdf", kConfig);
  CHECK(SteamInputActionSets(root.string()).empty());
  // A configuration whose sticks the emulator can't drive gives no map, and says why.
  Write(root / "GAMEDATA" / "INPUT" / "STEAM_INPUT_MANIFEST.VDF", kManifest);
  Write(root / "GAMEDATA" / "INPUT" / "configs" / "controller_xboxone.vdf", kMouseStickConfig);
  std::vector<std::string> lost;
  CHECK(SteamInputActionSets(root.string(), &lost, false, &found).empty());
  CHECK(lost.size() == 1 && found);  // it still wins over one from Steam
  CHECK(SteamInputActionSets(root.string(), &lost, true).size() == 2);
  fs::remove_all(root);
}

// The configuration Playden fetched from Steam for a game that ships no manifest (#1500), kept beside the game.
void TestKeepsConfigFromSteam() {
  const auto root = TempRoot("playden-steam-input-cache");
  CHECK(!ReadSteamInputConfigCache(root.string()));
  CHECK(SteamInputConfigDue(std::nullopt, 1000));
  SteamInputConfigCache found;
  found.published_file_id = 2249297099ull;
  found.controller_type = "controller_xboxone";
  found.checked = 1000;
  found.text = kConfig;
  CHECK(WriteSteamInputConfigCache(root.string(), found));
  CHECK(Read(root / kSteamInputConfigFile).rfind("playden-steam-input 2 2249297099 controller_xboxone 1000\n\n", 0) == 0);
  const auto read = ReadSteamInputConfigCache(root.string());
  CHECK(read && read->published_file_id == 2249297099ull && read->controller_type == "controller_xboxone" &&
        read->checked == 1000 && read->text == kConfig);
  // A configuration is used as kept, and Steam is asked again a month later; it converts as a shipped one does.
  CHECK(!SteamInputConfigDue(read, 1000 + 60));
  CHECK(SteamInputConfigDue(read, 1000 + kSteamInputConfigRefreshSeconds));
  CHECK(ConvertSteamInputConfig(read->text).size() == 2);
  // None from Steam: asked again a week later (or when the clock went back).
  SteamInputConfigCache none;
  none.checked = 5000;
  CHECK(WriteSteamInputConfigCache(root.string(), none));
  const auto empty = ReadSteamInputConfigCache(root.string());
  CHECK(empty && empty->published_file_id == 0 && empty->controller_type == "-" && empty->text.empty());
  CHECK(!SteamInputConfigDue(empty, 5000 + 60));
  CHECK(SteamInputConfigDue(empty, 5000 + kSteamInputConfigRecheckSeconds));
  CHECK(SteamInputConfigDue(empty, 4000));
  // Where the game's own manifest is: kept as Steam writes it, and as long as a configuration.
  SteamInputConfigCache path = none;
  path.manifest_path = "steam_input\\action_manifest_hl2.vdf";
  CHECK(WriteSteamInputConfigCache(root.string(), path));
  const auto named = ReadSteamInputConfigCache(root.string());
  CHECK(named && named->manifest_path == path.manifest_path && named->published_file_id == 0 && named->text.empty());
  CHECK(!SteamInputConfigDue(named, 5000 + kSteamInputConfigRecheckSeconds));
  CHECK(SteamInputConfigDue(named, 5000 + kSteamInputConfigRefreshSeconds));
  path.manifest_path = "two\nlines";
  CHECK(!WriteSteamInputConfigCache(root.string(), path));
  // A file from before Playden asked for the path: its configuration still counts, and Steam is asked again.
  Write(root / kSteamInputConfigFile, "playden-steam-input 1 12 controller_xboxone 7\ntext");
  const auto old = ReadSteamInputConfigCache(root.string());
  CHECK(old && old->published_file_id == 12 && old->text == "text" && SteamInputConfigDue(old, 8));
  Write(root / kSteamInputConfigFile, "playden-steam-input 1 0 - 7\n");
  CHECK(SteamInputConfigDue(ReadSteamInputConfigCache(root.string()), 8));
  // A damaged file reads as none, so Steam is asked again.
  Write(root / kSteamInputConfigFile, "playden-steam-input 1 12 controller_xboxone\n");
  CHECK(!ReadSteamInputConfigCache(root.string()));
  Write(root / kSteamInputConfigFile, "playden-steam-input 1 12 controller_xboxone 7\n");  // a file with no text
  CHECK(!ReadSteamInputConfigCache(root.string()));
  Write(root / kSteamInputConfigFile, "something else 1 12 controller_xboxone 7\nx");
  CHECK(!ReadSteamInputConfigCache(root.string()));
  fs::remove_all(root);
}

// A game names its manifest as it likes (Black Mesa: steam_input/action_manifest.vdf), so the search goes by content.
void TestSearchesByContent() {
  const auto root = TempRoot("playden-steam-input-search");
  bool found = false;
  // Files that only look like one: a configuration under that name, an empty manifest, one whose configuration is gone,
  // and one named by a link.
  Write(root / "a" / "action_manifest.vdf", "\"controller_mappings\" { }");
  Write(root / "b" / "steam_input_manifest.vdf", "\"Action Manifest\" { }");
  Write(root / "c" / "action_manifest.vdf", kManifest);
  Write(root / "layouts" / "Pad.VDF", std::string("\xEF\xBB\xBF// Pad layouts\n\n") + kManifest);
  Write(root / "layouts" / "configs" / "controller_xboxone.vdf", kConfig);
  CHECK(::symlink((root / "layouts" / "Pad.VDF").c_str(), (root / "steam_input_manifest.vdf").c_str()) == 0);
  CHECK(SteamInputActionSets(root.string(), nullptr, false, &found).size() == 2);
  CHECK(found);
  // A copy of the same manifest is still one manifest.
  Write(root / "copy" / "Pad.VDF", std::string("\xEF\xBB\xBF// Pad layouts\n\n") + kManifest);
  Write(root / "copy" / "configs" / "controller_xboxone.vdf", kConfig);
  CHECK(SteamInputActionSets(root.string()).size() == 2);
  // A different one: nothing says which is the game's, unless one has the usual name.
  Write(root / "other" / "action_manifest_other.vdf", kManifest);
  Write(root / "other" / "configs" / "controller_xboxone.vdf", kMouseStickConfig);
  CHECK(SteamInputActionSets(root.string(), nullptr, true, &found).empty());
  CHECK(!found);
  Write(root / "z" / "Steam_Input_Manifest.vdf", kManifest);
  Write(root / "z" / "configs" / "controller_xboxone.vdf", kConfig);
  CHECK(Find(SteamInputActionSets(root.string(), nullptr, true, &found), "OnFoot"));
  CHECK(found);
  // The usual name is found behind any number of others.
  for (int i = 0; i < 40; ++i) Write(root / "many" / ("m" + std::to_string(i) + ".vdf"), "\"Action Manifest\" { }");
  CHECK(Find(SteamInputActionSets(root.string(), nullptr, true, &found), "OnFoot"));
  fs::remove_all(root);
  // Too many of other names to look at them all: the one that works is no answer.
  for (int i = 0; i < 40; ++i) Write(root / "many" / ("m" + std::to_string(i) + ".vdf"), "\"Action Manifest\" { }");
  Write(root / "a" / "pad.vdf", kManifest);
  Write(root / "a" / "configs" / "controller_xboxone.vdf", kConfig);
  CHECK(SteamInputActionSets(root.string(), nullptr, true, &found).empty() && !found);
  fs::remove_all(root / "many");
  CHECK(SteamInputActionSets(root.string(), nullptr, true, &found).size() == 2 && found);
  // One only a linked folder leads to is not the game's.
  fs::rename(root / "a", root.string() + "-outside");
  fs::create_directory_symlink(root.string() + "-outside", root / "a");
  CHECK(SteamInputActionSets(root.string(), nullptr, true, &found, "a/pad.vdf").empty() && !found);
  fs::remove_all(root.string() + "-outside");
  fs::remove_all(root);
  // A configuration that isn't whole gives way to the next controller's.
  Write(root / "pad.vdf", R"("Action Manifest" { "configurations" { "controller_xboxone" { "0" { "path" "one.vdf" } }
    "controller_xbox360" { "0" { "path" "360.vdf" } } } })");
  Write(root / "one.vdf", "");
  Write(root / "360.vdf", kConfig);
  CHECK(SteamInputActionSets(root.string(), nullptr, true, &found).size() == 2 && found);
  fs::remove_all(root);
}

// Each set is a file beside the game: a layout with more than any game has is none, and costs nothing.
void TestRefusesHugeLayouts() {
  const auto layout = [](int sets, int actions) {
    std::string text = "\"controller_mappings\" { \"actions\" { \"foot\" { \"Button\" {";
    for (int i = 0; i < actions; ++i) text += " \"a" + std::to_string(i) + "\" \"\"";
    text += " } }";
    for (int i = 1; i < sets; ++i) text += " \"s" + std::to_string(i) + "\" { }";
    return text + R"( } "group" { "id" "0" "mode" "joystick_move" "gameactions" { "foot" "move" } }
      "preset" { "name" "foot" "group_source_bindings" { "0" "joystick active" } } })";
  };
  CHECK(ConvertSteamInputConfig(layout(200, 2000)).size() == 200);
  CHECK(ConvertSteamInputConfig(layout(257, 1)).empty());
  CHECK(ConvertSteamInputConfig(layout(1, 8193)).empty());
  CHECK(ConvertSteamInputConfig(layout(40000, 1)).empty());
}

// Half-Life 2's install holds its own manifest and Portal's: the path Steam names decides.
void TestTakesPathFromSteam() {
  const auto root = TempRoot("playden-steam-input-path");
  bool found = false;
  Write(root / "steam_input" / "action_manifest_hl2.vdf",
        "\"Action Manifest\" { \"configurations\" { \"controller_xboxone\" { \"0\" { \"path\" \"gone.vdf\" } } "
        "\"controller_xbox360\" { \"0\" { \"path\" \"hl2/pad.vdf\" } } } }");
  Write(root / "steam_input" / "hl2" / "pad.vdf", kConfig);
  Write(root / "steam_input" / "action_manifest_portal.vdf",
        "\"Action Manifest\" { \"configurations\" { \"controller_ps5\" { \"0\" { \"path\" \"portal/pad.vdf\" } } } }");
  Write(root / "steam_input" / "portal" / "pad.vdf", kMouseStickConfig);
  CHECK(SteamInputActionSets(root.string(), nullptr, true, &found).empty());
  CHECK(!found);
  const auto from = [&](const std::string& path) { return SteamInputActionSets(root.string(), nullptr, true, &found, path); };
  CHECK(Find(from("steam_input/action_manifest_hl2.vdf"), "OnFoot"));  // its Xbox One configuration is gone, the 360 one isn't
  CHECK(found);
  CHECK(Find(from("Steam_Input\\ACTION_MANIFEST_PORTAL.VDF"), "driving"));
  // A path out of the install, or to nothing, leaves the search, which can't tell the two apart.
  Write(fs::path(root.string() + "-outside") / "m.vdf", kManifest);
  Write(fs::path(root.string() + "-outside") / "configs" / "controller_xboxone.vdf", kConfig);
  CHECK(from("../" + root.filename().string() + "-outside/m.vdf").empty());
  CHECK(from("steam_input/missing.vdf").empty());
  CHECK(!found);
  fs::remove_all(root.string() + "-outside");
  fs::remove_all(root);
}

// Black Mesa sets up no controller unless every action set and action its layout declares has a handle, bound or not.
void TestDeclaresUnboundActions() {
  const char* const manifest = R"VDF("Action Manifest"
{
	"actions"
	{
		"onfoot" { "Button" { "menu_close" "#Close" "JUMP" "#Jump" } "StickPadGyro" { "Gyro" { "input_mode" "absolute_mouse" } } }
		"Inventory" { "Button" { } }
		"Spectator" { "Button" { "menu_close" "#Close" "bad name" "#Bad" } "AnalogTrigger" { "Throttle" "#Throttle" }
			"StickPadGyro" { "jump" { "input_mode" "joystick_move" } "Pointer" { "input_mode" "absolute_mouse" "os_mouse" "1" } } }
	}
}
)VDF";
  const auto sets = ConvertSteamInputConfig(kConfig, nullptr, false, manifest);
  CHECK(sets.size() == 4);
  // In the set that declares it, with its type. A bound action keeps its button, whatever its case.
  const auto* foot = Find(sets, "OnFoot");
  CHECK(foot && foot->text.rfind("jump=A\n", 0) == 0 && foot->text.find("JUMP") == std::string::npos);
  CHECK(foot->text.find("menu_close=\nGyro==absolute_mouse\n") != std::string::npos);
  // jump is a button elsewhere and a stick here: the game asks for each kind on its own.
  const auto* spectator = Find(sets, "Spectator");
  CHECK(spectator && spectator->text == "menu_close=\nThrottle==trigger\njump==joystick_move\nPointer==os_mouse\n");
  const auto* inventory = Find(sets, "Inventory");
  CHECK(inventory && inventory->text.empty());
  // A layout from Steam has no manifest: its own list counts.
  const char* const published = R"VDF("controller_mappings"
{
	"actions" { "walk" { "Button" { "jump" "#Jump" "wave" "#Wave" } } "map" { "Button" { "zoom" "#Zoom" } } }
	"group" { "id" "0" "mode" "four_buttons" "inputs" { "button_a" { "activators" { "Full_Press" { "bindings" { "binding" "game_action walk jump, #Jump" } } } } } }
	"preset" { "id" "0" "name" "walk" "group_source_bindings" { "0" "button_diamond active" } }
}
)VDF";
  const auto from_steam = ConvertSteamInputConfig(std::string(published) + '\0');
  CHECK(from_steam.size() == 2 && from_steam[0].text == "jump=A\nwave=\n" && from_steam[1].text == "zoom=\n");
  // A configuration that gives no map declares nothing either.
  CHECK(ConvertSteamInputConfig(kMouseStickConfig, nullptr, false, manifest).empty());
  CHECK(ConvertSteamInputConfig("\"controller_mappings\" { \"actions\" { \"Menu\" { } } }", nullptr, true, manifest).empty());
}

// Sticks that move the mouse, as Half-Life 2 turns its camera: with the layout's own speed, and the pointer itself for an
// action marked os_mouse. An action that expects a stick's position can't take mouse movement.
void TestConvertsMouseSticks() {
  const auto convert = [](const std::string& settings, const std::string& declared, std::vector<std::string>* lost) {
    return ConvertSteamInputConfig(R"("controller_mappings" { "actions" { "Game" { "StickPadGyro" { "Camera" { )" + declared + R"( } } } }
      "group" { "id" "0" "mode" "joystick_mouse" "gameactions" { "Game" "Camera" } "settings" { )" + settings + R"( } }
      "preset" { "name" "Game" "group_source_bindings" { "0" "right_joystick active" } } })", lost);
  };
  const std::string mouse = R"("input_mode" "absolute_mouse")";
  const auto text = [&](const std::string& settings, const std::string& declared) {
    std::vector<std::string> lost;
    const auto sets = convert(settings, declared, &lost);
    CHECK(lost.empty() && sets.size() == 1);
    return sets[0].text;
  };
  CHECK(text("", mouse) == "Camera=RJOY=absolute_mouse\n");
  CHECK(text(R"("sensitivity" "606" "output_joystick" "2")", mouse) == "Camera=RJOY=absolute_mouse=606\n");
  CHECK(text(R"("sensitivity" "200" "sensitivity_vert_scale" "50" "invert_y" "1")", mouse) == "Camera=RJOY=absolute_mouse=200,-100\n");
  CHECK(text(R"("sensitivity" "junk")", mouse + R"( "os_mouse" "1")") == "Camera=RJOY=os_mouse\n");
  // The triggers click the mouse in the menus of Valve's games. Only an ordinary press, and only beside game actions.
  const auto clicking = [](const std::string& action) {
    return ConvertSteamInputConfig(R"("controller_mappings" { "actions" { "Menu" { "Button" { "ok" "#OK" } } }
      "group" { "id" "0" "mode" "trigger" "inputs" { "click" { "activators" {
        "Full_Press" { "bindings" { "binding" "mouse_button LEFT, , " "binding" ")" + action + R"(" } }
        "Long_Press" { "bindings" { "binding" "mouse_button RIGHT, , " } } } } } }
      "preset" { "name" "Menu" "group_source_bindings" { "0" "right_trigger active" } } })");
  };
  const auto menu = clicking("game_action Menu ok, #OK");
  CHECK(menu.size() == 1 && menu[0].text == "~mouse_left=DRTRIGGER=mouse_left\nok=DRTRIGGER\n");
  CHECK(clicking("key_press W").empty());
  std::vector<std::string> lost;
  CHECK(convert("", R"("input_mode" "joystick_move")", &lost).empty());
  CHECK((lost == std::vector<std::string>{"Game/Camera"}));
}

}  // namespace

// A layout can give the game Xbox controller input beside its actions; only what an action set in use holds counts.
void TestFindsXboxInput() {
  const auto with = [](const std::string& from, const std::string& to) {
    std::string text = kConfig;
    const auto at = text.find(from);
    CHECK(at != std::string::npos);
    text.replace(at, from.size(), to);
    return ConvertSteamInputConfig(text);
  };
  CHECK(!SteamInputGivesXboxInput(ConvertSteamInputConfig(kConfig)));
  const auto button = with("key_press SPACE, #Space", "xinput_button X");
  CHECK(SteamInputGivesXboxInput(button));
  CHECK(Find(button, "OnFoot")->xbox_input && !Find(button, "Menu")->xbox_input);
  CHECK(SteamInputGivesXboxInput(with("game_action OnFoot crouch, #Crouch", "xinput_button A")));  // a long press
  CHECK(SteamInputGivesXboxInput(with("\"gameactions\" { \"Menu\" \"Cursor\" }", "")));           // a stick with no action
  // A trigger with no action counts once its settings name an Xbox trigger.
  const std::string aim = "\"gameactions\" { \"OnFoot\" \"Aim\" }";
  CHECK(!SteamInputGivesXboxInput(with(aim, "")));
  CHECK(!SteamInputGivesXboxInput(with(aim, "\"settings\" { \"output_trigger\" \"0\" }")));
  CHECK(SteamInputGivesXboxInput(with(aim, "\"settings\" { \"output_trigger\" \"2\" }")));
  // A menu whose layout is all Xbox input, beside a set with actions.
  std::string menu = kConfig;
  for (const auto& [from, to] : {std::pair<std::string, std::string>{"game_action Menu select, #Select", "xinput_button A"},
                                 {"game_action Menu back, #Back", "xinput_button B"},
                                 {"\"gameactions\" { \"Menu\" \"Cursor\" }", ""}}) {
    const auto at = menu.find(from);
    CHECK(at != std::string::npos);
    menu.replace(at, from.size(), to);
  }
  const auto xbox_menu = ConvertSteamInputConfig(menu);
  CHECK(Find(xbox_menu, "Menu")->xbox_input && !Find(xbox_menu, "OnFoot")->xbox_input);
  // Groups no action set uses: Baldi's Basics Classic Remastered keeps those of an old layout (#1582).
  CHECK(!SteamInputGivesXboxInput(with("game_action OnFoot shifted, #Shifted", "xinput_button A")));
  CHECK(!SteamInputGivesXboxInput(with("game_action OnFoot inactive, #Inactive", "xinput_button B")));
}

int main() {
  TestConvertsActionSets();
  TestLeavesOutMapThatLosesSticks();
  TestRejectsOtherText();
  TestPicksXboxConfig();
  TestFindsManifestInInstall();
  TestKeepsConfigFromSteam();
  TestSearchesByContent();
  TestRefusesHugeLayouts();
  TestTakesPathFromSteam();
  TestDeclaresUnboundActions();
  TestConvertsMouseSticks();
  TestFindsXboxInput();
  std::puts("runtime_steam_input: ok");
  return 0;
}
