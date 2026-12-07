// SPDX-License-Identifier: GPL-3.0-or-later
// Tests tools/epic-launch/core/elc.c (pure C core shared with epic-launch.exe), src/runtime/epic_launch.cpp
// (StageEpicLauncher + WriteEpicLaunchConfig), and RenderProsperoProfile's Epic [launcher] exec-chain rendering.
// Built twice: host and PLAYDEN_PLATFORM_PS5=1 (_native_policy).

#include "elc.h"
#include "epic/session_store.h"
#include "runtime/epic_launch.h"
#include "runtime/game_settings.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>

using namespace playden;
using namespace playden::runtime;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

std::string ReadSmallFile(const fs::path& path) {
  FILE* fp = std::fopen(path.c_str(), "rb");
  CHECK(fp != nullptr);
  std::string out;
  char buf[1024];
  for (std::size_t n = 0; (n = std::fread(buf, 1, sizeof(buf), fp)) > 0;) out.append(buf, n);
  std::fclose(fp);
  return out;
}

void TestElcSessionAndLargeJwtParity(const fs::path& scratch) {
  const fs::path user_root = scratch / "user";
  fs::create_directories(user_root);

  // 1. C++ SessionStore::Save -> C ElcParseSession -> C ElcRenderSession -> C++ SessionStore::Load round-trip!
  epic::SessionStore store({user_root.string(), true, {}});
  epic::StoredSession cpp_session;
  cpp_session.account_id = "0f8fad5bd9cb469fa16570867728950e";
  cpp_session.display_name = "Leo Player";
  cpp_session.refresh_token = "eg1~initial_refresh_token_0123456789abcdef";
  cpp_session.refresh_expires_at = 1'900'000'000;
  cpp_session.generation = 7;
  cpp_session.kept = true;
  CHECK(store.Save(cpp_session).ok);

  const std::string saved_bytes = ReadSmallFile(user_root / "epic" / "session");
  ElcSession c_session;
  CHECK(ElcParseSession(saved_bytes.data(), saved_bytes.size(), &c_session) == 1);
  CHECK(std::strcmp(c_session.account_id, "0f8fad5bd9cb469fa16570867728950e") == 0);
  CHECK(std::strcmp(c_session.display_name, "Leo Player") == 0);
  CHECK(std::strcmp(c_session.refresh_token, "eg1~initial_refresh_token_0123456789abcdef") == 0);
  CHECK(c_session.generation == 7 && c_session.kept == 1);

  // Simulate epic-launch.exe rotating the refresh token and bumping generation while Playden is closed.
  std::snprintf(c_session.refresh_token, sizeof(c_session.refresh_token), "%s", "eg1~rotated_by_epic_launch_exe_999");
  c_session.generation = 8;
  c_session.refresh_expires_at = 1'900'028'800;

  char rendered[8192];
  const std::size_t rendered_len = ElcRenderSession(&c_session, rendered, sizeof(rendered));
  CHECK(rendered_len > 0);
  {
    FILE* fp = std::fopen((user_root / "epic" / "session").c_str(), "wb");
    CHECK(fp != nullptr);
    CHECK(std::fwrite(rendered, 1, rendered_len, fp) == rendered_len);
    std::fclose(fp);
    CHECK(::chmod((user_root / "epic" / "session").c_str(), 0600) == 0);
  }

  const auto reloaded = store.Load();
  CHECK(reloaded.status == epic::LoadStatus::kOk);
  CHECK(reloaded.session.refresh_token == "eg1~rotated_by_epic_launch_exe_999");
  CHECK(reloaded.session.generation == 8);
  ElcWipeSession(&c_session);

  // 2. Live >4 KiB eg1~ access_token parsing in ElcParseRefreshJson (4,500 bytes, matching PS5 hardware discovery).
  const std::string huge_jwt = "eg1~" + std::string(4500, 'A');
  const std::string refresh_json = "{\"access_token\":\"" + huge_jwt +
                                   "\",\"refresh_token\":\"eg1~next_ref\",\"refresh_expires\":28800,"
                                   "\"account_id\":\"0f8fad5bd9cb469fa16570867728950e\",\"displayName\":\"Leo\"}";
  static ElcRefreshAnswer ans;
  ElcParseRefreshJson(refresh_json.data(), refresh_json.size(), &ans);
  CHECK(ans.ok == 1);
  CHECK(std::strlen(ans.access_token) == huge_jwt.size());
  CHECK(std::strcmp(ans.refresh_token, "eg1~next_ref") == 0);
  ElcWipeRefresh(&ans);

  // An answer without displayName parses with no name: epic-launch.exe keeps the stored one, as Session does.
  const std::string nameless_json = "{\"access_token\":\"eg1~a\",\"refresh_token\":\"eg1~b\",\"refresh_expires\":28800,"
                                    "\"account_id\":\"0f8fad5bd9cb469fa16570867728950e\"}";
  ElcParseRefreshJson(nameless_json.data(), nameless_json.size(), &ans);
  CHECK(ans.ok == 1 && ans.display_name[0] == 0);
  ElcWipeRefresh(&ans);

  // The longest refresh token Playden saves (4,096 bytes) round-trips through the C parser and renderer.
  {
    epic::StoredSession longest = cpp_session;
    longest.refresh_token = "eg1~" + std::string(4092, 'R');
    CHECK(store.Save(longest).ok);
    const std::string bytes = ReadSmallFile(user_root / "epic" / "session");
    static ElcSession parsed_long;
    CHECK(ElcParseSession(bytes.data(), bytes.size(), &parsed_long) == 1);
    CHECK(std::strlen(parsed_long.refresh_token) == 4096);
    static char long_rendered[16384];
    const std::size_t long_len = ElcRenderSession(&parsed_long, long_rendered, sizeof(long_rendered));
    CHECK(long_len == bytes.size() && std::memcmp(long_rendered, bytes.data(), long_len) == 0);
    ElcWipeSession(&parsed_long);
  }

  // 3. Client config override + fail-open on malformed JSON.
  ElcClientConfig cfg;
  ElcDefaultClientConfig(&cfg);
  const char good_override[] =
      R"({"format":1,"launcher_client_id":"new_id","launcher_client_secret":"new_sec","egl_version":"16.0.0"})";
  CHECK(ElcMergeClientConfigJson(good_override, sizeof(good_override) - 1, &cfg) == 1);
  CHECK(std::strcmp(cfg.launcher_id, "new_id") == 0 && std::strcmp(cfg.egl_version, "16.0.0") == 0);
  const char bad_override[] = R"({"format":2,"launcher_client_id":"ignored"})";
  CHECK(ElcMergeClientConfigJson(bad_override, sizeof(bad_override) - 1, &cfg) == 0);
  CHECK(std::strcmp(cfg.launcher_id, "new_id") == 0);
}

void TestStageAndBottleConfig(const fs::path& bundled_exe, const fs::path& scratch) {
  const fs::path game_root = scratch / "data/playden-games/epic-0f8fad5bd9cb469fa16570867728950e";
  const fs::path prefix = scratch / "data/playden/games/1/library/prefixes/game";
  fs::create_directories(game_root);
  fs::create_directories(prefix / "drive_c");

  // 1. Stage real bundled epic-launch.exe and verify SHA-256 + idempotent second call.
  std::string reason;
  CHECK(StageEpicLauncher(bundled_exe, game_root, &reason));
  CHECK(fs::is_regular_file(game_root / ".playden-epic/epic-launch.exe"));
  CHECK(StageEpicLauncher(bundled_exe, game_root, &reason));

  // Refuses wrong expected hash or tampered source binary.
  const fs::path bad_exe = scratch / "tampered.exe";
  {
    FILE* fp = std::fopen(bad_exe.c_str(), "wb");
    CHECK(fp != nullptr);
    std::fwrite("MZtampered", 1, 10, fp);
    std::fclose(fp);
  }
  CHECK(!StageEpicLauncher(bad_exe, scratch / "other-game", &reason));

  // Refuses symlinked .playden-epic directory.
  const fs::path sym_game = scratch / "sym-game";
  const fs::path outside = scratch / "outside";
  fs::create_directories(sym_game);
  fs::create_directories(outside);
  CHECK(::symlink(outside.c_str(), (sym_game / ".playden-epic").c_str()) == 0);
  CHECK(!StageEpicLauncher(bundled_exe, sym_game, &reason));

  // 2. Write C:\playden\epic-launch.txt (0600), parse via ElcParseLaunchConfig, and resolve USB-portable paths!
  EpicLaunchSpec spec;
  spec.executable_rel = "Bin/Win64/Horizon Chase.exe";
  spec.working_directory_rel = "Bin/Win64";
  spec.arguments = "-windowed -dx11";
  spec.app_name = "HorizonChaseTurbo";
  spec.namespace_id = "hct_ns";
  spec.catalog_item_id = "54ff4322184a4c3086ee6da0a2d20f79";
  spec.deployment_id = "dep_123";
  spec.locale = EpicLocaleForSteamLanguage("brazilian");
  spec.session_path = "Z:\\data\\playden\\user\\epic\\session";
  spec.config_path = "Z:\\data\\playden\\user\\epic\\client-config";
  spec.installed_account_id = "0f8fad5bd9cb469fa16570867728950e";
  spec.selected_dlc = {"11111111111111111111111111111111"};
  spec.can_run_offline = true;
  spec.ownership_token = false;
  CHECK(WriteEpicLaunchConfig(prefix, spec, &reason));

  const fs::path cfg_path = prefix / "drive_c/playden/epic-launch.txt";
  struct stat st {};
  CHECK(::lstat(cfg_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);

  const std::string cfg_text = ReadSmallFile(cfg_path);
  ElcLaunchConfig parsed;
  CHECK(ElcParseLaunchConfig(cfg_text.data(), cfg_text.size(), &parsed) == 1);
  CHECK(std::strcmp(parsed.locale, "pt-BR") == 0);
  CHECK(parsed.selected_dlc_count == 1);

  // A publication's config is staged beside the live one, which Home keeps reading until the publication commits; a
  // refused publication's is dropped; a direct write drops any staged one.
  {
    const fs::path staged_path = prefix / "drive_c/playden/epic-launch.txt.next";
    auto next = spec;
    next.executable_rel = "Bin/Win64/Editor.exe";
    CHECK(StageEpicLaunchConfig(prefix, next, &reason));
    CHECK(fs::is_regular_file(staged_path) && ReadSmallFile(cfg_path) == cfg_text);
    CHECK(::lstat(staged_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK(DropStagedEpicLaunchConfig(prefix) && !fs::exists(staged_path) && ReadSmallFile(cfg_path) == cfg_text);
    CHECK(CommitStagedEpicLaunchConfig(prefix, &reason) == EpicLaunchCommit::kNothingStaged);  // nothing staged: the live config stays
    CHECK(ReadSmallFile(cfg_path) == cfg_text);

    CHECK(StageEpicLaunchConfig(prefix, next, &reason));
    CHECK(CommitStagedEpicLaunchConfig(prefix, &reason) == EpicLaunchCommit::kCommitted);
    CHECK(!fs::exists(staged_path) && ReadSmallFile(cfg_path).find("Editor.exe") != std::string::npos);

    CHECK(StageEpicLaunchConfig(prefix, next, &reason));
    CHECK(WriteEpicLaunchConfig(prefix, spec, &reason));
    CHECK(!fs::exists(staged_path) && ReadSmallFile(cfg_path) == cfg_text);
  }

  // Resolve against usb3 mount module path -> portable across USB ports!
  CHECK(ElcResolveRelativePaths(
            &parsed,
            "Z:\\mnt\\usb3\\playden\\games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\.playden-epic\\epic-launch.exe") ==
        1);
  CHECK(std::strcmp(parsed.executable,
                    "Z:\\mnt\\usb3\\playden\\games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\Bin\\Win64\\Horizon Chase.exe") ==
        0);
  CHECK(std::strcmp(parsed.working_directory,
                    "Z:\\mnt\\usb3\\playden\\games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\Bin\\Win64") == 0);

  ElcSession s{};
  std::snprintf(s.account_id, sizeof(s.account_id), "%s", "0f8fad5bd9cb469fa16570867728950e");
  std::snprintf(s.display_name, sizeof(s.display_name), "%s", "Leo Player");
  char cmdline[ELC_MAX_CMDLINE];
  const std::size_t cmd_len =
      ElcFormatOnlineCommandLine(&parsed, &s, "0123456789abcdef0123456789abcdef", "C:\\playden\\epic.ovt", cmdline,
                                 sizeof(cmdline));
  CHECK(cmd_len > 0);
  const std::string cmd_str(cmdline, cmd_len);
  CHECK(cmd_str.find("-windowed -dx11") != std::string::npos);
  CHECK(cmd_str.find("-AUTH_PASSWORD=0123456789abcdef0123456789abcdef") != std::string::npos);
  CHECK(cmd_str.find("-epicusername=\"Leo Player\"") != std::string::npos);
  CHECK(cmd_str.find("-epicovt=C:\\playden\\epic.ovt") != std::string::npos);

  // Playden's argument budget matches what epic-launch.exe adds: arguments that just fit start online with 32-hex IDs
  // (the display name shortened as needed), and one byte more is refused before the title is made.
  {
    EpicLaunchSpec edge = spec;
    edge.app_name = "0123456789abcdef0123456789abcdef";
    edge.namespace_id = "fedcba9876543210fedcba9876543210";
    edge.deployment_id = "00112233445566778899aabbccddeeff";
    edge.ownership_token = true;
    edge.arguments.assign(kEpicChainArgumentsMax - EpicLaunchFlagsBytes(edge), 'x');
    std::string edge_text;
    CHECK(RenderEpicLaunchConfig(edge, &edge_text, &reason));
    ElcLaunchConfig edge_cfg;
    CHECK(ElcParseLaunchConfig(edge_text.data(), edge_text.size(), &edge_cfg) == 1);
    CHECK(ElcResolveRelativePaths(&edge_cfg, "Z:\\data\\playden-games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\.playden-epic\\epic-launch.exe") == 1);
    ElcSession named{};
    std::snprintf(named.account_id, sizeof(named.account_id), "%s", "0f8fad5bd9cb469fa16570867728950e");
    std::snprintf(named.display_name, sizeof(named.display_name), "%s", "J\xc3\xb6rg Very Long Display Name");
    const std::size_t edge_len = ElcFormatOnlineCommandLine(&edge_cfg, &named, "0123456789abcdef0123456789abcdef",
                                                            "C:\\playden\\epic.ovt", cmdline, sizeof(cmdline));
    CHECK(edge_len > 0);
    const std::string edge_cmd(cmdline, edge_len);
    // Room for 2 bytes of name (Playden budgets an empty, quoted one): "J", never "J" plus half of "ö".
    CHECK(edge_cmd.find(" -epicusername=J -epicuserid=") != std::string::npos);
    CHECK(edge_cmd.size() - (edge_cmd.find("\" ") + 2) <= kEpicChainArgumentsMax);

    // A shorter line keeps as much of the name as fits.
    edge.arguments.resize(edge.arguments.size() - 3);
    CHECK(RenderEpicLaunchConfig(edge, &edge_text, &reason));
    CHECK(ElcParseLaunchConfig(edge_text.data(), edge_text.size(), &edge_cfg) == 1);
    CHECK(ElcResolveRelativePaths(&edge_cfg, "Z:\\data\\playden-games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\.playden-epic\\epic-launch.exe") == 1);
    const std::size_t short_len = ElcFormatOnlineCommandLine(&edge_cfg, &named, "0123456789abcdef0123456789abcdef",
                                                             "C:\\playden\\epic.ovt", cmdline, sizeof(cmdline));
    CHECK(short_len > 0);
    CHECK(std::string(cmdline, short_len).find(" -epicusername=J\xc3\xb6rg -epicuserid=") != std::string::npos);

    edge.arguments.assign(kEpicChainArgumentsMax - EpicLaunchFlagsBytes(edge) + 1, 'x');
    CHECK(!RenderEpicLaunchConfig(edge, &edge_text, &reason));
  }

  // Touch epic.ovt (and the temporary file a cut-short write leaves) and verify RemoveEpicOwnershipToken &
  // RemoveEpicLaunchFiles clean up properly.
  for (const char* name : {"epic.ovt", ".session.tmp"}) {
    FILE* fp = std::fopen((prefix / "drive_c/playden" / name).c_str(), "wb");
    CHECK(fp != nullptr);
    std::fwrite("ovt", 1, 3, fp);
    std::fclose(fp);
  }
  CHECK(RemoveEpicOwnershipToken(prefix));
  CHECK(!fs::exists(prefix / "drive_c/playden/epic.ovt"));
  CHECK(!fs::exists(prefix / "drive_c/playden/.session.tmp"));
  CHECK(fs::exists(cfg_path));
  CHECK(RemoveEpicLaunchFiles(prefix));
  CHECK(!fs::exists(cfg_path));
}

void TestRenderProsperoProfileForEpic() {
  GameRecipe recipe;
  recipe.id = "epic-54ff4322184a4c3086ee6da0a2d20f79-auto";
  recipe.game = GameId::Epic("54ff4322184a4c3086ee6da0a2d20f79");
  recipe.app_id = 1;
  recipe.name = "Horizon Chase Turbo";
  recipe.prefix = "game";
  recipe.runtime = "default";
  recipe.architecture = "pe32";  // 32-bit game! Profile's chain=0 must still use pe64 for epic-launch.exe.
  recipe.graphics = "dxvk";
  recipe.launch_entries.push_back({"0", "Play", "Bin/HorizonChase.exe", "Bin", "-epic"});

  KitCapabilities old_kit;
  old_kit.dxvk_config = true;
  old_kit.launcher_mode = false;

  EffectiveSettings old_settings;
  SettingsError err;
  CHECK(BuildEffectiveSettings(recipe, nullptr, {}, old_kit, &old_settings, &err));

  ProfileTarget target;
  target.id = "playden-epic-54ff4322184a4c3086ee6da0a2d20f79";
  target.install_root = "/data/playden-games/epic-54ff4322184a4c3086ee6da0a2d20f79";
  target.epic_launcher_executable = kEpicLauncherRelativePath;

  ProsperoProfile profile;
  std::string why;
  // Older kit without launcher-mode is refused with clear runtime kit guidance.
  CHECK(!RenderProsperoProfile(recipe, old_settings, target, &profile, &why));
  CHECK(why.find("runtime kit") != std::string::npos);

  KitCapabilities kit = old_kit;
  kit.launcher_mode = true;
  kit.touchpad_switch = true;
  kit.registry = true;
  EffectiveSettings settings;
  CHECK(BuildEffectiveSettings(recipe, nullptr, {{"windows_version", "win7"}}, kit, &settings, &err));
  CHECK(RenderProsperoProfile(recipe, settings, target, &profile, &why));
  CHECK(profile.text.find("executable = Z:\\data\\playden-games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\.playden-epic\\epic-launch.exe\n") !=
        std::string::npos);
  CHECK(profile.text.find("working_directory = Z:\\data\\playden-games\\epic-54ff4322184a4c3086ee6da0a2d20f79\\Bin\n") !=
        std::string::npos);
  CHECK(profile.text.find("architecture = pe64\n") != std::string::npos);
  CHECK(profile.text.find("arguments =") == std::string::npos);
  CHECK(profile.text.find("\n[launcher]\n") != std::string::npos);
  CHECK(profile.text.find("chain = off") == std::string::npos);
  // A runtime kit without launcher-chain-hops: the chain records every program, as before.
  CHECK(profile.text.find("chain_hops") == std::string::npos);

  // With it, an Epic profile asks for one hop: epic-launch.exe starts the game, and a crash reporter the game starts
  // doesn't restart the title when the game ends. A recipe's own value wins.
  {
    KitCapabilities hops_kit = kit;
    hops_kit.launcher_chain_hops = true;
    EffectiveSettings hop_settings;
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, hops_kit, &hop_settings, &err));
    ProsperoProfile hop_profile;
    CHECK(RenderProsperoProfile(recipe, hop_settings, target, &hop_profile, &why));
    const auto launcher = hop_profile.text.find("\n[launcher]\n");
    CHECK(launcher != std::string::npos);
    CHECK(hop_profile.text.find("\nchain_hops = 1\n", launcher) != std::string::npos);
    auto own = recipe;
    own.launcher_chain_hops = 2;
    CHECK(BuildEffectiveSettings(own, nullptr, {}, hops_kit, &hop_settings, &err));
    CHECK(RenderProsperoProfile(own, hop_settings, target, &hop_profile, &why));
    CHECK(hop_profile.text.find("\nchain_hops = 2\n") != std::string::npos);
    // Touchpad hold on Switch to Mouse writes its own [launcher] lines: the hop limit stays in them.
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"touchpad_hold", "mouse"}}, hops_kit, &hop_settings, &err));
    CHECK(RenderProsperoProfile(recipe, hop_settings, target, &hop_profile, &why));
    CHECK(hop_profile.text.find("\n[launcher]\nchain_hops = 1\nlabel = Mouse\n") != std::string::npos);
    CHECK(hop_profile.text.find("chain = off") == std::string::npos);
    CHECK(BuildEffectiveSettings(own, nullptr, {{"touchpad_hold", "mouse"}}, hops_kit, &hop_settings, &err));
    CHECK(RenderProsperoProfile(own, hop_settings, target, &hop_profile, &why));
    CHECK(hop_profile.text.find("\n[launcher]\nchain_hops = 2\nlabel = Mouse\n") != std::string::npos);
    // Not an Epic profile: nothing unless the recipe asks (game_settings test).
    ProfileTarget plain = target;
    plain.epic_launcher_executable.clear();
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, hops_kit, &hop_settings, &err));
    CHECK(RenderProsperoProfile(recipe, hop_settings, plain, &hop_profile, &why));
    CHECK(hop_profile.text.find("chain_hops") == std::string::npos);
  }

  // Start through a launcher on an Epic game (#1447): epic-launch.exe is chain 0, so the game's executable, its
  // launcher, is the program after it. A runtime that reads after = 1 gives it the launcher's preset; an older one keeps
  // the profile as before. A recipe's hop limit counts from the launcher, with epic-launch.exe's hop on top.
  {
    const std::map<std::string, std::string> through = {{"start_through_launcher", "on"}};
    EffectiveSettings launcher_settings;
    ProsperoProfile launcher_profile;
    CHECK(BuildEffectiveSettings(recipe, nullptr, through, kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(recipe, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("\n[launcher]\nlabel = Mouse\n") != std::string::npos);
    CHECK(launcher_profile.text.find("after =") == std::string::npos);

    KitCapabilities after_kit = kit;
    after_kit.launcher_after = true;
    CHECK(BuildEffectiveSettings(recipe, nullptr, through, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(recipe, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("\n[launcher]\nlabel = Mouse\nafter = 1\n") != std::string::npos);
    CHECK(launcher_profile.text.find("chain = off") == std::string::npos);

    // Without the player's launcher, epic-launch.exe stays the launcher: no after line.
    CHECK(BuildEffectiveSettings(recipe, nullptr, {}, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(recipe, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("after =") == std::string::npos);
    // Nor with Touchpad hold alone.
    CHECK(BuildEffectiveSettings(recipe, nullptr, {{"touchpad_hold", "mouse"}}, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(recipe, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("after =") == std::string::npos);
    // Not an Epic start (Run a program once, the game's own program): the launcher is the first program.
    ProfileTarget plain = target;
    plain.epic_launcher_executable.clear();
    CHECK(BuildEffectiveSettings(recipe, nullptr, through, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(recipe, launcher_settings, plain, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("\n[launcher]\n") != std::string::npos);
    CHECK(launcher_profile.text.find("after =") == std::string::npos);

    // A recipe's chain_hops counts from the launcher: one more for epic-launch.exe, at most 4.
    after_kit.launcher_chain_hops = true;
    auto limited = recipe;
    limited.launcher_chain_hops = 1;
    CHECK(BuildEffectiveSettings(limited, nullptr, through, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(limited, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("\nchain_hops = 2\nafter = 1\n") != std::string::npos);
    limited.launcher_chain_hops = 4;
    CHECK(BuildEffectiveSettings(limited, nullptr, through, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(limited, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("\nchain_hops = 4\nafter = 1\n") != std::string::npos);
    // Without after (an older runtime), the recipe's value is written as it is.
    after_kit.launcher_after = false;
    limited.launcher_chain_hops = 1;
    CHECK(BuildEffectiveSettings(limited, nullptr, through, after_kit, &launcher_settings, &err));
    CHECK(RenderProsperoProfile(limited, launcher_settings, target, &launcher_profile, &why));
    CHECK(launcher_profile.text.find("\nchain_hops = 1\n") != std::string::npos);
  }

  // Publication contract regression check: plan.registry[0] must bind to profile.app.executable basename
  // (epic-launch.exe, kept on default Windows 10 for WinHttp TLS), never HorizonChase.exe.
  SettingsLaunchInput launch_input;
  launch_input.recipe = &recipe;
  launch_input.record.overrides["windows_version"] = "win7";
  launch_input.kit = kit;
  launch_input.target = target;
  SettingsLaunchPlan launch_plan;
  CHECK(BuildSettingsLaunchPlan(launch_input, &launch_plan, &why));
  CHECK(!launch_plan.registry.empty());
  CHECK(launch_plan.registry[0].key == "Software\\Wine\\AppDefaults\\epic-launch.exe");
  CHECK(launch_plan.registry[0].name == "Version");
  CHECK(launch_plan.registry[0].data.empty());
}

// Which programs get Epic's sign-in arguments (#1451): the game program started in place of Epic's (launch entry
// "game") only when the game needs Epic online or the program may sign in; the Epic sign-in row decides either way.
void TestEpicSignInGiven() {
  int asked = 0;
  const auto uses = [&](bool answer) {
    return std::function<bool()>([&asked, answer] { ++asked; return answer; });
  };
  // Automatic: Epic's own program gets them, a program the player picked doesn't, neither reads the game's files.
  CHECK(EpicSignInGiven("auto", false, false, true, false, uses(false)));
  CHECK(!EpicSignInGiven("auto", true, false, true, false, uses(true)));
  CHECK(asked == 0);
  // The game program: only a game that runs offline without an ownership token can do without them.
  CHECK(EpicSignInGiven("auto", false, true, false, false, uses(false)));
  CHECK(EpicSignInGiven("auto", false, true, true, true, uses(false)));
  CHECK(asked == 0);
  CHECK(!EpicSignInGiven("auto", false, true, true, false, uses(false)) && asked == 1);
  CHECK(EpicSignInGiven("auto", false, true, true, false, uses(true)) && asked == 2);
  CHECK(EpicSignInGiven("auto", false, true, true, false, nullptr));
  // The row: Given and Not given hold for every program.
  CHECK(EpicSignInGiven("on", true, false, true, false, uses(false)));
  CHECK(EpicSignInGiven("on", false, true, true, false, uses(false)));
  CHECK(!EpicSignInGiven("off", false, false, false, true, uses(true)));
  CHECK(!EpicSignInGiven("off", false, true, true, false, uses(true)));
  CHECK(asked == 2);
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 3);
  const fs::path bundled_exe(argv[1]);
  const fs::path scratch(argv[2]);
  fs::remove_all(scratch);
  fs::create_directories(scratch);

  TestElcSessionAndLargeJwtParity(scratch);
  TestStageAndBottleConfig(bundled_exe, scratch);
  TestRenderProsperoProfileForEpic();
  TestEpicSignInGiven();

  std::puts("epic_launch: ok");
  return 0;
}
