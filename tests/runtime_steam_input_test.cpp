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

// Shaped like Euro Truck Simulator 2's configuration: the UI cursor and the driving camera are sticks in mouse modes,
// which the emulator can't drive. The game reads the controller without Steam Input too, and hides it once Steam Input
// reports one.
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
  CHECK(menu->text == "select=A\nback=B\nCursor=LJOY=joystick_move\n");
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
  // A stick that moves the pointer itself is lost too. A dpad keeps only its buttons: a "gameactions" entry left on it
  // is not a lost stick. Gyro isn't on an Xbox controller.
  CHECK((lost == std::vector<std::string>{"ui/ui_mouse_rel_position", "ui/right_joystick", "driving/driving_mouse_look"}));
  // A map that keeps every stick and trigger says it lost nothing.
  CHECK(ConvertSteamInputConfig(kConfig, &lost).size() == 2);
  CHECK(lost.empty());
  // A stick that moves the mouse is lost even when another group binds the same action to a stick that converts.
  const char* const shared = R"VDF("controller_mappings"
{
	"actions" { "foot" { } }
	"group" { "id" "0" "mode" "joystick_camera" "gameactions" { "foot" "look" } }
	"group" { "id" "1" "mode" "joystick_mouse" "gameactions" { "foot" "look" } }
	"preset" { "id" "0" "name" "foot" "group_source_bindings" { "0" "joystick active" "1" "right_joystick active" } }
}
)VDF";
  CHECK(ConvertSteamInputConfig(shared, &lost).empty());
  CHECK((lost == std::vector<std::string>{"foot/look"}));
  // Asked for anyway (Steam Input = Steam Input): the sets keep what converts, and still say what was lost.
  const auto partial = ConvertSteamInputConfig(kMouseStickConfig, &lost, true);
  CHECK(lost.size() == 3);
  CHECK(partial.size() == 2);
  const auto* ui = Find(partial, "ui");
  CHECK(ui && ui->text == "ui_confirm=A\n");
  const auto* driving = Find(partial, "driving");
  CHECK(driving && driving->text.find("driving_steering=LJOY=joystick_move\n") != std::string::npos &&
        driving->text.find("driving_mouse_look") == std::string::npos);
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
  // The configuration it names isn't there yet; the manifest still counts (it wins over one from Steam).
  CHECK(SteamInputActionSets(root.string(), nullptr, false, &found).empty());
  CHECK(found);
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
  CHECK(SteamInputActionSets(root.string(), &lost).empty());
  CHECK(lost.size() == 3);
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
  // A damaged file reads as none, so Steam is asked again.
  Write(root / kSteamInputConfigFile, "playden-steam-input 1 12 controller_xboxone\n");
  CHECK(!ReadSteamInputConfigCache(root.string()));
  Write(root / kSteamInputConfigFile, "playden-steam-input 1 12 controller_xboxone 7\n");  // a file with no text
  CHECK(!ReadSteamInputConfigCache(root.string()));
  Write(root / kSteamInputConfigFile, "something else 1 12 controller_xboxone 7\nx");
  CHECK(!ReadSteamInputConfigCache(root.string()));
  fs::remove_all(root);
}

// Black Mesa names its manifest steam_input/action_manifest.vdf (appinfo steaminputmanifestpath). That name is common,
// so a file of that name that isn't an action manifest doesn't stop the search.
void TestFindsActionManifest() {
  const auto root = TempRoot("playden-steam-input-action");
  Write(root / "bms" / "action_manifest.vdf", "\"controller_mappings\" { }");
  Write(root / "steam_input" / "action_manifest.vdf", kManifest);
  Write(root / "steam_input" / "configs" / "controller_xboxone.vdf", kConfig);
  const auto sets = SteamInputActionSets(root.string());
  CHECK(sets.size() == 2);
  CHECK(Find(sets, "OnFoot"));
  fs::remove_all(root);
}

// Black Mesa sets up no controller unless every action set and action its manifest declares has a handle, bound or not.
void TestDeclaresUnboundActions() {
  const auto root = TempRoot("playden-steam-input-declared");
  Write(root / "steam_input_manifest.vdf", R"VDF("Action Manifest"
{
	"configurations" { "controller_xboxone" { "0" { "path" "controller.vdf" } } }
	"actions"
	{
		"onfoot" { "Button" { "menu_close" "#Close" } "StickPadGyro" { "Gyro" { "input_mode" "absolute_mouse" } } }
		"Spectator" { "Button" { "menu_close" "#Close" "bad name" "#Bad" } "AnalogTrigger" { "Throttle" "#Throttle" } }
	}
}
)VDF");
  Write(root / "controller.vdf", kConfig);
  const auto sets = SteamInputActionSets(root.string());
  CHECK(sets.size() == 4);  // the configuration's two, Spectator and the unbound actions
  const auto* spectator = Find(sets, "Spectator");
  CHECK(spectator && spectator->text.empty());
  CHECK(!Find(sets, "onfoot"));  // the configuration's OnFoot already is that set
  CHECK(sets.back().name == kSteamInputUnboundSet);
  CHECK(sets.back().text == "menu_close=A\nGyro=LJOY=joystick_move\nThrottle=LTRIGGER=trigger\n");
  // A configuration that gives no map still gives none.
  Write(root / "controller.vdf", kMouseStickConfig);
  CHECK(SteamInputActionSets(root.string()).empty());
  fs::remove_all(root);
}

}  // namespace

int main() {
  TestConvertsActionSets();
  TestLeavesOutMapThatLosesSticks();
  TestRejectsOtherText();
  TestPicksXboxConfig();
  TestFindsManifestInInstall();
  TestKeepsConfigFromSteam();
  TestFindsActionManifest();
  TestDeclaresUnboundActions();
  std::puts("runtime_steam_input: ok");
  return 0;
}
