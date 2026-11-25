/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PLAYDEN_EPIC_LAUNCH_CORE_H
#define PLAYDEN_EPIC_LAUNCH_CORE_H

/* Pure C core for epic-launch.exe: parses Playden's per-bottle epic-launch.txt, parses and renders the shared Epic
 * session file (matching src/epic/session_store.cpp byte for byte), parses OAuth/exchange/assets JSON answers,
 * resolves USB-portable game-relative paths from the launcher's own module path, and formats the Windows command line
 * handed to CreateProcessW for the exec chain.
 *
 * No OS headers or C runtime calls: shared between the freestanding Windows PE and host unit tests. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  ELC_MAX_PATH = 260,
  ELC_MAX_ARGS = 512,
  ELC_MAX_CMDLINE = 2048,
  ELC_MAX_TOKEN = 4096, /* src/epic/session_store.cpp kMaxTokenBytes */
  ELC_MAX_ACCESS_TOKEN = 12288,
  ELC_MAX_NAME = 257,
  ELC_MAX_ID = 129,
  ELC_MAX_DLC = 64,
};

typedef struct {
  char executable[ELC_MAX_PATH];
  char working_directory[ELC_MAX_PATH];
  char executable_rel[ELC_MAX_PATH];
  char working_directory_rel[ELC_MAX_PATH];
  char arguments[ELC_MAX_ARGS];
  char app_name[ELC_MAX_ID];
  char namespace_id[ELC_MAX_ID];
  char catalog_item_id[33];
  char deployment_id[ELC_MAX_ID];
  char locale[32];
  char session_path[ELC_MAX_PATH];
  char config_path[ELC_MAX_PATH];
  char installed_account_id[33];
  char selected_dlc[ELC_MAX_DLC][33];
  size_t selected_dlc_count;
  int can_run_offline;
  int ownership_token;
} ElcLaunchConfig;

typedef struct {
  char account_id[33];
  char display_name[ELC_MAX_NAME];
  char refresh_token[ELC_MAX_TOKEN + 1];
  int64_t refresh_expires_at;
  uint64_t generation;
  int kept;
} ElcSession;

typedef struct {
  char launcher_id[ELC_MAX_ID];
  char launcher_secret[ELC_MAX_ID];
  char egl_version[ELC_MAX_ID];
  char account_host[ELC_MAX_ID];
  char launcher_host[ELC_MAX_ID];
  char ecommerce_host[ELC_MAX_ID];
} ElcClientConfig;

typedef struct {
  int ok;
  int corrective_action;
  char error_code[128];
  char access_token[ELC_MAX_ACCESS_TOKEN + 1];
  char refresh_token[ELC_MAX_TOKEN + 1];
  uint32_t refresh_expires;
  char account_id[33];
  char display_name[ELC_MAX_NAME];
} ElcRefreshAnswer;

void ElcWipe(void* ptr, size_t size);
void ElcWipeSession(ElcSession* s);
void ElcWipeRefresh(ElcRefreshAnswer* r);

uint32_t ElcCrc32(const void* data, size_t size);

void ElcDefaultClientConfig(ElcClientConfig* out);
/* Merges format=1 epic-config.json text if valid; leaves defaults on malformed input. */
int ElcMergeClientConfigJson(const char* json, size_t size, ElcClientConfig* cfg);

int ElcParseLaunchConfig(const char* text, size_t size, ElcLaunchConfig* out);

/* Resolves `executable_rel` and `working_directory_rel` against the game root inferred from `launcher_module_utf8`
 * (e.g. `Z:\mnt\usb1\playden\games\epic-<id>\.playden-epic\epic-launch.exe` -> `Z:\mnt\usb1\playden\games\epic-<id>`),
 * so USB games remain playable even when mounted on a different usbN port while Playden is closed. */
int ElcResolveRelativePaths(ElcLaunchConfig* cfg, const char* launcher_module_utf8);

int ElcParseSession(const char* text, size_t size, ElcSession* out);
/* Writes format=1 session text with trailing crc32=XXXXXXXX\n; returns byte count (0 on error/overflow). */
size_t ElcRenderSession(const ElcSession* s, char* out, size_t cap);

/* Builds "Authorization: Basic <base64(id:secret)>\r\n" into out; returns length or 0. */
size_t ElcBuildBasicAuthHeader(const char* id, const char* secret, char* out, size_t cap);
/* Builds "grant_type=refresh_token&refresh_token=<urlencoded>&token_type=eg1" into out; returns length or 0. */
size_t ElcBuildRefreshForm(const char* refresh_token, char* out, size_t cap);

void ElcParseRefreshJson(const char* json, size_t size, ElcRefreshAnswer* out);
int ElcParseExchangeJson(const char* json, size_t size, char* code_out, size_t code_cap);

/* Checks whether a Windows Live assets JSON array contains `catalog_item_id` (32 lowercase hex, matched
 * case-insensitively against `"catalogItemId":"..."`). */
int ElcAssetsContainCatalogId(const char* json, size_t size, const char* catalog_item_id);

/* Formats the full Windows command line `"<executable>" [args]` (without auth for offline, or with Epic auth args).
 * Checks that the argument portion after the executable fits within `PS5_CHAIN_ARGS_MAX` (512 bytes) so ntdll's
 * exec chain accepts it. The online form shortens `-epicusername=` (at a UTF-8 character boundary, down to empty)
 * when the full display name would not fit: Playden budgets the rest. Returns length (>0) or 0 on overflow/invalid
 * input. */
size_t ElcFormatOfflineCommandLine(const ElcLaunchConfig* cfg, char* out, size_t cap);
size_t ElcFormatOnlineCommandLine(const ElcLaunchConfig* cfg, const ElcSession* session, const char* exchange_code,
                                  const char* ovt_windows_path, char* out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
