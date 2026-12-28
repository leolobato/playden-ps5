// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace playden::runtime {

// Some games save a choice that a later Playden makes invalid: Euro Truck Simulator 2 saves in each of the player's
// profiles which controller drives the truck, and once Playden gives the game its Steam Input layout, the controller an
// older profile names is gone and nothing answers in the truck. The table in game_migrations.cpp says, for one game,
// which files of the bottle to look in and which exact text to replace. It is not part of a recipe: a migration runs
// whichever recipe the player uses.
//
// To add a game whose saved choice is a piece of a text file: a new entry in the table, and a case in
// tests/runtime_game_migrations_test.cpp.

struct GameMigrationResult {
  std::size_t files = 0;             // files of the game's migrations that were looked at
  std::vector<std::string> changed;  // files (relative to the Windows user folder) that were rewritten
  std::vector<std::string> failed;   // "<file>: <why>" for files that could not be read or written
};

// Brings the game's saved choices in line with this start. steam_input: whether the game is given a Steam Input
// controller; without one the change is undone, so a player can go back to the game's own controller support. It runs
// at every preparation, not once: an older profile can come back later (a copied or restored one).
// A file changes only when it holds the exact text once and not yet the new one; anything else is left as it is. The file as it was stays beside
// it, with kGameMigrationBackup added to its name. Links are never followed. Idempotent; the game must be stopped.
inline constexpr const char* kGameMigrationBackup = ".playden-backup";
GameMigrationResult MigrateGameFiles(const std::string& prefix, std::uint32_t steam_app, bool steam_input);

// Whether Steam Input = Automatic leaves this game on its own controller support although it has a layout: American Truck
// Simulator runs on Euro Truck Simulator 2's engine and saves its controller the same way, but its migration has not been
// tried on a console yet. Once it has, it belongs in the table and not here.
bool AutomaticKeepsOwnController(std::uint32_t steam_app);

}  // namespace playden::runtime
