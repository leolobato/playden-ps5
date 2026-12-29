/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The portable part of Playden's Steam host (tools/steam-host): the session file Playden hands over at Play, and
 * SHA-256 for checking Valve's client before it is used. No C runtime and no Windows headers, so the same file
 * builds into steam.exe and into the host tests (tests/steam_host_core_test.cpp). */
#ifndef PLAYDEN_STEAM_HOST_SHC_H
#define PLAYDEN_STEAM_HOST_SHC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef __cplusplus
void* memcpy(void* dst, const void* src, size_t n);
void* memset(void* dst, int value, size_t n);
#endif

/* Game invites (the session's invites=): what a friend's invite does while the game runs. Off when the line is missing
 * or names something else. */
enum { SHC_INVITES_OFF = 0, SHC_INVITES_JOIN, SHC_INVITES_ASK, SHC_INVITES_SHOW };

/* EPersonaState: what friends see. Invisible shows the account offline to them. */
enum { SHC_PERSONA_ONLINE = 1, SHC_PERSONA_INVISIBLE = 7 };

/* The handoff file (runtime/online_session.h): key=value lines. The host needs the account, its SteamID, the refresh
 * token, the game's app ID, whether the file is kept for the next start, Game invites, the SHA-256 of the
 * steamclient64.dll Playden installed (64 lower-case hex digits; empty when the line is missing or malformed), how
 * the account shows to friends (persona=invisible, else online), whether the game goes without the console's
 * network adapters (adapters=off; anything else lists them) and whether the player is told the account is online as
 * the game starts (notice=1; anything else, or no line, tells nothing), and whether the game starts through a launcher
 * whose exec chain runs the next program with a host of its own (chain=1; see ShcSessionAfterRead). Other keys are
 * skipped. */
typedef struct {
  uint32_t app_id;
  uint64_t steam_id;
  char account[128];
  char token[2048];
  int keep;
  int chain;
  int invites; /* SHC_INVITES_* */
  char client_sha256[65];
  char service_sha256[65];
  uint32_t persona; /* SHC_PERSONA_ONLINE or SHC_PERSONA_INVISIBLE */
  int adapters_off;
  int notice;
} ShcSession;

/* 1 when everything a sign-in needs is there; the token is never copied anywhere else. */
int ShcParseSession(const char* text, size_t n, ShcSession* session);
/* Overwrites the token and the rest. */
void ShcWipeSession(ShcSession* session);

/* A game that starts through a launcher runs each program of the launcher's exec chain as a new start of its title, and
 * each start runs a host of its own. With Steam sign-in = At each Play the launcher's host must leave the session to
 * the host of the program the launcher starts, and to no later start. It renames the file to the next program's
 * (online-session.next.txt) and, while it runs, writes the time into a stamp beside it (online-session.next.alive,
 * "alive=<Unix seconds>", every SHC_NEXT_STAMP_SECONDS). The next start takes the file only when the stamp is at most
 * SHC_NEXT_MAX_GAP_SECONDS old: the title restarts for the next program within seconds of the launcher's end (about 4 s
 * on the console), while a start from the Home screen comes later and removes what is left. The limit is short because a
 * game that does not chain, with Start through a launcher on, holds the file until it ends: a start from the Home screen
 * within the limit after that takes it once.
 *
 * What the host does with the session it read: SHC_SESSION_KEEP leaves the file (keep=1, Kept for the Home screen),
 * SHC_SESSION_PASS_ON hands it to the next program (chain=1, read from Playden's file), SHC_SESSION_DELETE deletes it.
 * A session taken over from a launcher's host is always deleted, so a Play leaves no token behind once the game runs. */
enum { SHC_SESSION_DELETE = 0, SHC_SESSION_KEEP, SHC_SESSION_PASS_ON };
enum { SHC_NEXT_STAMP_SECONDS = 1, SHC_NEXT_MAX_GAP_SECONDS = 15 };
int ShcSessionAfterRead(const ShcSession* session, int taken_over);
/* "alive=<now>\n", at most cap - 1 bytes; its length, or 0 when cap is too small or now is negative. */
size_t ShcAliveStamp(int64_t now, char* out, size_t cap);
/* 1 when the stamp was written at most SHC_NEXT_MAX_GAP_SECONDS before now (Unix seconds, the same console clock) and
 * not after it; *gap (optional) gets now minus the stamp, or -1 when there is no stamp to read. */
int ShcAliveFresh(const char* text, size_t n, int64_t now, int64_t* gap);
/* A FILETIME (100 ns since 1601, GetSystemTimeAsFileTime) in Unix seconds, without a 64-bit division: the 32-bit host
 * has no C runtime for one (__aulldiv). */
int64_t ShcFileTimeToUnix(uint64_t filetime);

/* The one-launch file (runtime/online_session.h RenderOnlineLaunch): written=<Unix seconds>, then connect_lobby=<id> and
 * invite=<steamid> lines. */
enum { SHC_LAUNCH_MAX_INVITES = 16, SHC_LAUNCH_MAX_AGE_SECONDS = 120 };
typedef struct {
  uint64_t connect_lobby;                    /* a friend's lobby to join; 0 for none */
  uint64_t invites[SHC_LAUNCH_MAX_INVITES]; /* friends to invite to the first lobby the game is in */
  int invite_count;
} ShcLaunch;

/* 1 when the file asks for something and was written at most SHC_LAUNCH_MAX_AGE_SECONDS from now (Unix seconds, the
 * same console clock), either way: a file without written=, or one left from a start that failed earlier, is ignored,
 * so a later start from the Home screen never acts on it. 0 IDs and repeats are left out, and invites past the 16th. */
int ShcParseLaunch(const char* text, size_t n, int64_t now, ShcLaunch* launch);

/* What the host does with a friend's invite to this game while it runs, from Game invites and what the game's title can
 * do for the host while the game runs: ask the player (L3 + R3) and show a notification. Without them, Ask and Only show
 * leave the invite, never joining one the player wasn't asked about, as Playden's Game invites row says
 * (runtime/game_settings.cpp). */
enum { SHC_INVITE_IGNORE = 0, SHC_INVITE_JOIN, SHC_INVITE_ASK, SHC_INVITE_SHOW };
int ShcInviteAction(int invites, int title_can_ask, int title_can_show);

/* Which game a friend's invite (LobbyInvite_t) is for. Valve's client names the game only for an invite a game sent
 * (ISteamMatchmaking::InviteUserToLobby). "Invite to Game" in Steam's friends list sends a game ID of 0 (#1492): then
 * the host asks the client for the invited lobby's data (RequestLobbyData), which succeeds only for a lobby of the app
 * the host runs for, and waits for the answer (ShcLobbyCheck). A named game counts only as a Steam app (CGameID type 0
 * in bits 24-31) with the session's app in the low 24 bits; a mod or shortcut is another game. The named app goes in
 * *app (0 when the invite names none, or names something other than an app). */
enum {
  SHC_INVITE_FOR_GAME = 1,  /* the invite names this game, or names none and its lobby is this game's */
  SHC_INVITE_FOR_OTHER,     /* it names another game, or names none and its lobby isn't this game's */
  SHC_INVITE_FOR_CHECK,     /* it names none: ask the client about the lobby */
};
int ShcInviteFor(uint64_t game_id, uint32_t session_app, uint32_t* app);

/* The lobby check for an invite that names no game: one at a time (a newer invite replaces it), answered by the
 * client's LobbyDataUpdate_t (505: lobby, member = the lobby itself, success) or given up after SHC_LOBBY_CHECK_MS.
 * The lobby stays marked as checked afterwards: the account isn't in it, though the client now knows its members, so
 * its later data updates must not count as the game being in it (ShcLobbyChecked) until the host joins it
 * (ShcLobbyCheckJoined). */
enum { SHC_LOBBY_CHECK_MS = 5000 };
typedef struct {
  uint64_t inviter;
  uint64_t lobby;   /* the lobby being checked, 0 when no check is open */
  uint64_t due;
  uint64_t checked; /* the last lobby checked */
} ShcLobbyCheck;
/* Opens a check; 1 when it replaced an open one. */
int ShcLobbyCheckStart(ShcLobbyCheck* check, uint64_t inviter, uint64_t lobby, uint64_t now);
/* For a 505: SHC_INVITE_FOR_GAME or SHC_INVITE_FOR_OTHER with *inviter when it answers the open check (which closes),
 * 0 when it doesn't. */
int ShcLobbyCheckAnswer(ShcLobbyCheck* check, uint64_t lobby, uint64_t member, int success, uint64_t* inviter);
/* 1 with *inviter and *lobby when the open check has had no answer by now (it closes). */
int ShcLobbyCheckExpired(ShcLobbyCheck* check, uint64_t now, uint64_t* inviter, uint64_t* lobby);
int ShcLobbyChecked(const ShcLobbyCheck* check, uint64_t lobby);
void ShcLobbyCheckJoined(ShcLobbyCheck* check, uint64_t lobby);

/* What the title shows for the host while the game runs (prospero-win's src/pw_helper_channel.h): one line each, with
 * the friend's name (control characters as spaces; "A friend" when there is none), at most cap - 1 bytes:
 *   SHC_TEXT_ASK     the question for Game invites = Ask, answered with L3 + R3 within SHC_QUESTION_SECONDS
 *   SHC_TEXT_SHOW    the invite, for Game invites = Only show
 *   SHC_TEXT_JOINING a join the host passed to the game */
enum { SHC_TEXT_ASK = 1, SHC_TEXT_SHOW, SHC_TEXT_JOINING, SHC_QUESTION_SECONDS = 15 };
void ShcInviteText(int kind, const char* name, char* out, size_t cap);
/* "Invited 1 friend to your game." or "Invited <count> friends to your game.", for the friends picked before Play. */
void ShcInvitedText(int count, char* out, size_t cap);
/* The notice once the account is signed in (notice=1): "Online on Steam as <name>.", or for an invisible account
 * "Signed in to Steam as <name>, invisible to friends." The name as for invites; without one, the sentence ends after
 * "Steam". */
void ShcOnlineText(uint32_t persona, const char* name, char* out, size_t cap);

/* The question file's line: "<id> <seconds> <text>\n", at most cap - 1 bytes (the text is cut to fit). */
void ShcQuestionLine(uint64_t id, const char* text, char* out, size_t cap);

/* The title's answer file: 1 with *id and *accepted when it is "<id> accepted" or "<id> expired" (one line). */
int ShcParseAnswer(const char* text, size_t n, uint64_t* id, int* accepted);

/* The status message (ClientChangeStatus, 716) the host sends on Valve's client's shared connection: the message
 * number with the protobuf flag, a header length of 0 (the client fills the header in), then persona_state = state.
 * Its length, or 0 when cap is too small. */
size_t ShcChangeStatusMessage(uint32_t state, uint8_t* out, size_t cap);

/* A service call without a body for the same connection (ServiceMethodCallFromClient, 151): the header holds only the
 * method's name (target_job_name), the client adds the rest. Steam's own Friends list asks for its friends' states this
 * way after each sign-in, with SHC_FRIEND_STATES_METHOD: Steam then sends every friend's state, with the game and the
 * lobby. Its length, or 0 when the name is empty or too long, or cap is too small. */
#define SHC_FRIEND_STATES_METHOD "Chat.RequestFriendPersonaStates#1"
#define SHC_SERVICE_CALL_MESSAGE_MAX (8 + 2 + 127)
size_t ShcServiceCallMessage(const char* method, uint8_t* out, size_t cap);

/* The lobbies the account is in while the game runs, as the host learns of them. ShcLobbySeen returns 1 for the first
 * lobby only: the moment the launch's friends are invited, once. */
typedef struct {
  uint64_t first;
  uint64_t last;
} ShcLobbyWatch;
int ShcLobbySeen(ShcLobbyWatch* watch, uint64_t lobby);

/* UserAchievementStored_t (k_iSteamUserStatsCallbacks + 3 = 1103), as Valve's client posts it to a pipe of the game's
 * app once the game's StoreStats has saved an achievement on Steam, or for IndicateAchievementProgress. The SDK packs
 * callbacks to 8 bytes on Windows: uint64 game ID at 0, bool group achievement at 8, char name[128] at 9, uint32 current
 * progress at 140, uint32 maximum at 144, 152 bytes in all. A progress of 0 out of 0 is an unlock. */
enum { SHC_ACHIEVEMENT_STORED = 1103, SHC_ACHIEVEMENT_NAME_MAX = 128 };
typedef struct {
  uint32_t app_id;                        /* the game ID's app (its low 24 bits) */
  char name[SHC_ACHIEVEMENT_NAME_MAX + 1]; /* the achievement's API name, always ended */
  uint32_t progress, max_progress;
  int unlocked; /* progress and max_progress both 0 */
} ShcAchievement;
/* 1 when the message is long enough and names an achievement. */
int ShcParseAchievementStored(const void* data, size_t size, ShcAchievement* achievement);

/* UserStatsReceived_t (k_iSteamUserStatsCallbacks + 1 = 1101): uint64 game ID, EResult at 8, then the user's CSteamID.
 * The SDK's 8-byte packing puts the user at 16 (24 bytes); Valve's client sends it packed to 4 bytes, the user at 12
 * (20 bytes), as for ValidateAuthTicketResponse_t. The user, by the message's size; 0 when it is shorter than 20. */
uint64_t ShcStatsReceivedUser(const void* data, size_t size);

/* The achievements already shown in this session, by name: Valve's client may post the same unlock more than once (a
 * game that stores its stats again). ShcAchievementFirst returns 1 the first time it sees a name, and 1 for every name
 * once it has seen SHC_ACHIEVEMENTS_TRACKED of them (a duplicate notification is better than a missing one). */
enum { SHC_ACHIEVEMENTS_TRACKED = 256 };
typedef struct {
  uint64_t hashes[SHC_ACHIEVEMENTS_TRACKED];
  int count;
} ShcAchievementsShown;
int ShcAchievementFirst(ShcAchievementsShown* shown, const char* name);

/* "Achievement unlocked: <name>" (the achievement's display name, UTF-8, control characters as spaces), or
 * "Achievement unlocked." without one, at most cap - 1 bytes, never ending inside a UTF-8 character. */
void ShcAchievementText(const char* name, char* out, size_t cap);

/* FNV-1a 64-bit hash (used for deduplication and deterministic badge PNG filenames). */
uint64_t ShcFnv1a64(const char* text);

/* Formats a rich trophy line for <ready>.trophy:
 *   <unlock|platinum>\t<title>\t<desc>\t<icon>
 * Tabs, newlines and control chars in fields become spaces; empty title falls back to "Achievement unlocked". */
void ShcTrophyLine(int platinum, const char* title, const char* desc, const char* icon, char* out, size_t cap);

/* Encodes raw 8-bit RGBA pixels (width * height * 4 bytes, 1..256 each) into a standard uncompressed PNG in `out`.
 * Returns bytes written, or 0 on invalid dimensions / insufficient cap. */
enum { SHC_PNG_MAX_DIM = 256 };
size_t ShcEncodePngRgba(uint32_t width, uint32_t height, const uint8_t* rgba, uint8_t* out, size_t cap);

typedef struct {
  uint32_t state[8];
  uint64_t bytes;
  uint8_t block[64];
  size_t used;
} ShcSha256;

void ShcSha256Init(ShcSha256* hash);
void ShcSha256Update(ShcSha256* hash, const void* data, size_t n);
void ShcSha256Final(ShcSha256* hash, uint8_t digest[32]);
/* 64 lower-case hex digits and a NUL. */
void ShcHex(const uint8_t digest[32], char out[65]);
int ShcTextEqual(const char* a, const char* b);
/* 0 when text starts with prefix (like strncmp), 1 otherwise. */
int ShcTextEqualPrefix(const char* text, const char* prefix);

/* CEG completion wait tracker: preserves the first non-OK EResult across multiple jobs and requires every expected job
 * to succeed before reporting success. */
typedef struct {
  uint32_t expected_jobs;
  uint32_t completed_jobs;
  uint32_t first_error; /* first non-1 EResult, 0 while all reported jobs succeeded */
} ShcCegWait;
void ShcCegWaitInit(ShcCegWait* wait, uint32_t expected_jobs);
void ShcCegWaitRecord(ShcCegWait* wait, uint32_t eresult);
int ShcCegWaitDone(const ShcCegWait* wait);
/* NULL on success (request_er == 1 and all expected jobs succeeded), otherwise a short failure reason string. */
const char* ShcCegWaitOutcome(int request_er, const ShcCegWait* wait);

/* Waiting until Valve's client takes a game's connection. Right after a sign-in the client refuses a game's
 * ConnectToGlobalUser for a while (it refreshes every app's and package's info), and a Source game that asked in that
 * window runs as if Steam were not running. The host tries a connection of its own every SHC_CONNECT_RETRY_MS and lets
 * the game start once SHC_CONNECT_ACCEPTS_NEEDED tries in a row were taken, or at the deadline. Times are GetTickCount64
 * milliseconds. */
enum { SHC_CONNECT_RETRY_MS = 250, SHC_CONNECT_ACCEPTS_NEEDED = 2 };
typedef struct {
  uint64_t deadline;
  uint64_t next_try;
  uint32_t tries;
  uint32_t refused;  /* tries the client refused */
  uint32_t in_a_row; /* taken tries since the last refusal */
} ShcConnectWait;
void ShcConnectWaitInit(ShcConnectWait* wait, uint64_t now, uint64_t deadline);
/* 1 when a try is due at `now`. */
int ShcConnectWaitDue(const ShcConnectWait* wait, uint64_t now);
void ShcConnectWaitRecord(ShcConnectWait* wait, uint64_t now, int taken);
/* 1 once enough tries in a row were taken, -1 at the deadline without that, 0 while still waiting. */
int ShcConnectWaitDone(const ShcConnectWait* wait, uint64_t now);

#ifdef __cplusplus
}
#endif

#endif
