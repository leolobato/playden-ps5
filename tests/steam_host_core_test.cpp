// The Steam host's portable core (tools/steam-host/core): the session file it reads at start and the SHA-256 it checks
// Valve's client DLL with.
#include "../tools/steam-host/core/shc.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

namespace {

std::string Hash(const std::string& bytes) {
  ShcSha256 hash;
  std::uint8_t digest[32];
  char hex[65];
  ShcSha256Init(&hash);
  // In uneven pieces, so the block buffering is exercised.
  for (std::size_t at = 0; at < bytes.size();) {
    const std::size_t piece = std::min<std::size_t>(bytes.size() - at, 1 + at % 97);
    ShcSha256Update(&hash, bytes.data() + at, piece);
    at += piece;
  }
  ShcSha256Final(&hash, digest);
  ShcHex(digest, hex);
  return hex;
}

void TestSha256() {
  // FIPS 180-4 examples.
  assert(Hash("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  assert(Hash("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  assert(Hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  assert(Hash(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // Lengths around the padding boundary.
  assert(Hash(std::string(55, 'x')) != Hash(std::string(56, 'x')) && Hash(std::string(63, 'x')) != Hash(std::string(64, 'x')));
  assert(ShcTextEqual("abc", "abc") && !ShcTextEqual("abc", "abd") && !ShcTextEqual("abc", "ab") && !ShcTextEqual("", "a"));
  assert(ShcTextEqualPrefix("connect_lobby=1", "connect_lobby=") == 0 && ShcTextEqualPrefix("connect", "connect_lobby=") == 1 &&
         ShcTextEqualPrefix("invite=7", "connect_lobby=") == 1 && ShcTextEqualPrefix("anything", "") == 0);
}

bool Parse(const std::string& text, ShcSession* session) { return ShcParseSession(text.data(), text.size(), session) != 0; }

void TestSession() {
  ShcSession session;
  // What Playden writes (runtime/online_session.cpp), with the keys the host does not use.
  const std::string full =
      "app_id=548430\nsteam_id=76561198000000001\naccount_name=player\nrefresh_token=eyJ.secret.token\n"
      "machine_name=Playden-PS5\nmachine_id=0001\nlogin_id=305419896\ncell_id=7\ninvites=ask\n";
  assert(Parse(full, &session));
  assert(session.app_id == 548430 && session.steam_id == 76561198000000001ULL && !session.keep);
  // Game invites: each choice Playden writes, and Off for a missing or unknown one.
  assert(session.invites == SHC_INVITES_ASK);
  for (const auto& [text, value] : {std::pair<std::string, int>{"join", SHC_INVITES_JOIN}, {"show", SHC_INVITES_SHOW},
                                    {"off", SHC_INVITES_OFF}, {"Ask", SHC_INVITES_OFF}, {"asked", SHC_INVITES_OFF},
                                    {"", SHC_INVITES_OFF}}) {
    std::string text_full = full;
    text_full.replace(text_full.find("invites=ask"), 11, "invites=" + text);
    assert(Parse(text_full, &session) && session.invites == value);
  }
  {
    std::string without = full;
    without.erase(without.find("invites=ask\n"), 12);
    assert(Parse(without, &session) && session.invites == SHC_INVITES_OFF);
  }
  // How the account shows to friends: Invisible only for persona=invisible; Online when the line is missing or names
  // anything else.
  assert(Parse(full, &session) && session.persona == SHC_PERSONA_ONLINE);
  assert(Parse(full + "persona=invisible\n", &session) && session.persona == SHC_PERSONA_INVISIBLE);
  for (const char* other : {"online", "Invisible", "invisible2", "offline", ""})
    assert(Parse(full + "persona=" + other + "\n", &session) && session.persona == SHC_PERSONA_ONLINE);
  // The console's network adapters: left unlisted only for adapters=off; listed when the line is missing or names
  // anything else.
  assert(Parse(full, &session) && !session.adapters_off);
  assert(Parse(full + "adapters=off\n", &session) && session.adapters_off);
  for (const char* other : {"on", "Off", "off2", "kit", ""})
    assert(Parse(full + "adapters=" + other + "\n", &session) && !session.adapters_off);
  // The notice that the account is online: only for notice=1; nothing when the line is missing or says anything else.
  assert(Parse(full, &session) && !session.notice);
  assert(Parse(full + "notice=1\n", &session) && session.notice);
  for (const char* other : {"0", "on", "11", "true", ""})
    assert(Parse(full + "notice=" + other + "\n", &session) && !session.notice);
  assert(Parse(full, &session));
  assert(std::string(session.account) == "player" && std::string(session.token) == "eyJ.secret.token");
  assert(Parse(full + "keep=1\n", &session) && session.keep);
  // The hash of the client Playden installed: 64 lower-case hex digits, or nothing.
  assert(std::string(session.client_sha256).empty());
  assert(std::string(session.service_sha256).empty());
  const std::string hash(64, 'a');
  const std::string svc_hash(64, 'b');
  assert(Parse(full + "client_sha256=" + hash + "\nservice_sha256=" + svc_hash + "\n", &session) &&
         std::string(session.client_sha256) == hash && std::string(session.service_sha256) == svc_hash);
  for (const std::string bad : {std::string(63, 'a'), std::string(65, 'a'), std::string(64, 'A'), std::string(63, 'a') + "g"}) {
    assert(Parse(full + "client_sha256=" + bad + "\n", &session) && std::string(session.client_sha256).empty());
    assert(Parse(full + "service_sha256=" + bad + "\n", &session) && std::string(session.service_sha256).empty());
  }
  // Windows line ends, and no line end after the last value.
  assert(Parse("app_id=1\r\nsteam_id=2\r\naccount_name=a\r\nrefresh_token=t", &session) && session.steam_id == 2);

  // Every needed field is needed.
  for (const char* missing : {"app_id=", "steam_id=", "account_name=", "refresh_token="}) {
    std::string text = full;
    const auto at = text.find(missing);
    text.erase(at, text.find('\n', at) - at + 1);
    assert(!Parse(text, &session));
  }
  // A number that is not one, and values too long for their place, leave the session incomplete.
  assert(!Parse("app_id=12x\nsteam_id=2\naccount_name=a\nrefresh_token=t\n", &session));
  assert(!Parse("app_id=1\nsteam_id=-2\naccount_name=a\nrefresh_token=t\n", &session));
  assert(!Parse("app_id=1\nsteam_id=2\naccount_name=" + std::string(128, 'a') + "\nrefresh_token=t\n", &session));
  assert(!Parse("app_id=1\nsteam_id=2\naccount_name=a\nrefresh_token=" + std::string(2048, 't') + "\n", &session));
  assert(Parse("app_id=1\nsteam_id=2\naccount_name=" + std::string(127, 'a') + "\nrefresh_token=" + std::string(2047, 't') + "\n",
               &session));
  // Lines without '=' and empty input.
  assert(!Parse("", &session) && !Parse("\n\n", &session) && !Parse("app_id\nsteam_id\n", &session));

  // Wiping leaves nothing of the token.
  assert(Parse(full, &session));
  ShcWipeSession(&session);
  const ShcSession empty{};
  assert(std::memcmp(&session, &empty, sizeof session) == 0);

  // CEG completion wait outcomes: rejected request, zero-job success, mixed two-job failure, missing callback.
  {
    ShcCegWait wait{};
    // Rejected RequestCustomBinaries (e.g. EResult=2 or 9): never reports success.
    ShcCegWaitInit(&wait, 0);
    assert(ShcCegWaitOutcome(2, &wait) != nullptr);
    assert(ShcCegWaitOutcome(9, &wait) != nullptr);
    // Already-completed game: EResult=1, 0 jobs -> success.
    ShcCegWaitInit(&wait, 0);
    assert(ShcCegWaitDone(&wait) && ShcCegWaitOutcome(1, &wait) == nullptr);
    // Two-job mixed result: first fails (EResult=2), second succeeds (EResult=1) -> failure preserved.
    ShcCegWaitInit(&wait, 2);
    assert(!ShcCegWaitDone(&wait));
    ShcCegWaitRecord(&wait, 2);
    assert(!ShcCegWaitDone(&wait) && wait.first_error == 2);
    ShcCegWaitRecord(&wait, 1);
    assert(ShcCegWaitDone(&wait) && wait.first_error == 2);
    assert(ShcCegWaitOutcome(1, &wait) != nullptr);
    // Missing second callback (timeout): not done -> failure.
    ShcCegWaitInit(&wait, 2);
    ShcCegWaitRecord(&wait, 1);
    assert(!ShcCegWaitDone(&wait) && ShcCegWaitOutcome(1, &wait) != nullptr);
    // All jobs succeed -> success.
    ShcCegWaitRecord(&wait, 1);
    assert(ShcCegWaitDone(&wait) && wait.first_error == 0 && ShcCegWaitOutcome(1, &wait) == nullptr);
  }
}

bool Launch(const std::string& text, std::int64_t now, ShcLaunch* launch) {
  return ShcParseLaunch(text.data(), text.size(), now, launch) != 0;
}

void TestLaunch() {
  ShcLaunch launch;
  const std::int64_t now = 1794000000;
  // What Playden writes (runtime/online_session.cpp RenderOnlineLaunch).
  const std::string full = "written=1794000000\nconnect_lobby=109775241000000001\ninvite=76561198000000002\n"
                           "invite=76561198000000003\n";
  assert(Launch(full, now, &launch));
  assert(launch.connect_lobby == 109775241000000001ULL && launch.invite_count == 2 &&
         launch.invites[0] == 76561198000000002ULL && launch.invites[1] == 76561198000000003ULL);
  // Only a lobby, only invites, Windows line ends and no line end after the last value.
  assert(Launch("written=1794000000\r\nconnect_lobby=5", now, &launch) && launch.connect_lobby == 5 && !launch.invite_count);
  assert(Launch("written=1794000000\ninvite=7\n", now, &launch) && !launch.connect_lobby && launch.invite_count == 1);

  // Written up to two minutes away from now, either way; older or later, or without written=, it is ignored and empty.
  assert(Launch(full, now + 120, &launch) && Launch(full, now - 120, &launch));
  for (const std::int64_t at : {now + 121, now - 121, std::int64_t{0}}) {
    assert(!Launch(full, at, &launch));
    assert(!launch.connect_lobby && !launch.invite_count);
  }
  assert(!Launch("connect_lobby=5\ninvite=7\n", now, &launch) && !launch.connect_lobby && !launch.invite_count);
  for (const std::string bad : {"written=\n", "written=-1794000000\n", "written=1794000000x\n", "written=0\n"})
    assert(!Launch(bad + "connect_lobby=5\n", now, &launch));
  // Nothing asked for.
  assert(!Launch("written=1794000000\n", now, &launch) && !Launch("", now, &launch));
  assert(!Launch("written=1794000000\nconnect_lobby=0\ninvite=0\ninvite=x\n", now, &launch));

  // Repeats once, at most 16 friends, in order.
  std::string many = "written=1794000000\ninvite=1\ninvite=1\n";
  for (int i = 2; i <= 20; ++i) many += "invite=" + std::to_string(i) + "\n";
  assert(Launch(many, now, &launch) && launch.invite_count == SHC_LAUNCH_MAX_INVITES);
  for (int i = 0; i < SHC_LAUNCH_MAX_INVITES; ++i) assert(launch.invites[i] == static_cast<std::uint64_t>(i + 1));
}

void TestInviteAction() {
  // The title can ask and show: each choice as chosen.
  assert(ShcInviteAction(SHC_INVITES_JOIN, 1, 1) == SHC_INVITE_JOIN);
  assert(ShcInviteAction(SHC_INVITES_ASK, 1, 1) == SHC_INVITE_ASK);
  assert(ShcInviteAction(SHC_INVITES_SHOW, 1, 1) == SHC_INVITE_SHOW);
  assert(ShcInviteAction(SHC_INVITES_OFF, 1, 1) == SHC_INVITE_IGNORE);
  // Without it, Ask and Only show leave the invite (never a join the player wasn't asked about), as the Game invites row
  // says.
  assert(ShcInviteAction(SHC_INVITES_ASK, 0, 0) == SHC_INVITE_IGNORE);
  assert(ShcInviteAction(SHC_INVITES_ASK, 0, 1) == SHC_INVITE_IGNORE);
  assert(ShcInviteAction(SHC_INVITES_SHOW, 1, 0) == SHC_INVITE_IGNORE);
  assert(ShcInviteAction(SHC_INVITES_SHOW, 0, 0) == SHC_INVITE_IGNORE);
  assert(ShcInviteAction(SHC_INVITES_JOIN, 0, 0) == SHC_INVITE_JOIN);
  assert(ShcInviteAction(SHC_INVITES_OFF, 0, 0) == SHC_INVITE_IGNORE);
  assert(ShcInviteAction(42, 1, 1) == SHC_INVITE_IGNORE);
}

void TestInviteFor() {
  std::uint32_t app = 99;
  // An invite a game sent names its game: a Steam app (CGameID type 0) in the low 24 bits.
  assert(ShcInviteFor(480, 480, &app) == SHC_INVITE_FOR_GAME && app == 480);
  assert(ShcInviteFor((1ull << 32) | 480, 480, &app) == SHC_INVITE_FOR_GAME && app == 480);
  assert(ShcInviteFor(4001891, 4001890, &app) == SHC_INVITE_FOR_OTHER && app == 4001891);
  // A mod (type 1) of this app, or a shortcut (type 2), is another game.
  assert(ShcInviteFor((1ull << 24) | 480, 480, &app) == SHC_INVITE_FOR_OTHER && app == 0);
  assert(ShcInviteFor((2ull << 24) | 480, 480, &app) == SHC_INVITE_FOR_OTHER && app == 0);
  assert(ShcInviteFor(2ull << 24, 480, &app) == SHC_INVITE_FOR_OTHER && app == 0);
  // "Invite to Game" in Steam's friends list sends a game ID of 0 (#1492): the lobby decides.
  assert(ShcInviteFor(0, 4001890, &app) == SHC_INVITE_FOR_CHECK && app == 0);
  assert(ShcInviteFor(0, 4001890, nullptr) == SHC_INVITE_FOR_CHECK);
}

void TestLobbyCheck() {
  ShcLobbyCheck check = {};
  std::uint64_t inviter = 0, lobby = 0;
  const std::uint64_t friend_id = 76561197960287930ull, a = 109775242627753659ull, b = 109775242629860624ull;
  assert(!ShcLobbyChecked(&check, 0) && !ShcLobbyChecked(&check, a));
  // The client knows the lobby (this game's): the invite is this game's.
  assert(ShcLobbyCheckStart(&check, friend_id, a, 1000) == 0);
  assert(ShcLobbyCheckAnswer(&check, b, b, 1, &inviter) == 0);           // another lobby's data
  assert(ShcLobbyCheckAnswer(&check, a, friend_id, 1, &inviter) == 0);   // a member's data, not the lobby's
  assert(ShcLobbyCheckAnswer(&check, a, a, 1, &inviter) == SHC_INVITE_FOR_GAME && inviter == friend_id);
  assert(ShcLobbyCheckAnswer(&check, a, a, 1, &inviter) == 0);           // answered once
  assert(!ShcLobbyCheckExpired(&check, 99999, &inviter, &lobby));
  // The lobby stays checked (its updates aren't the game's lobby) until the host joins it.
  assert(ShcLobbyChecked(&check, a) && !ShcLobbyChecked(&check, b));
  ShcLobbyCheckJoined(&check, b);
  assert(ShcLobbyChecked(&check, a));
  ShcLobbyCheckJoined(&check, a);
  assert(!ShcLobbyChecked(&check, a));
  // Another game's lobby: the client's data request fails.
  inviter = 0;
  ShcLobbyCheckStart(&check, friend_id, b, 2000);
  assert(ShcLobbyCheckAnswer(&check, b, b, 0, &inviter) == SHC_INVITE_FOR_OTHER && inviter == friend_id);
  // No answer: given up after SHC_LOBBY_CHECK_MS, once.
  ShcLobbyCheckStart(&check, friend_id, a, 3000);
  assert(!ShcLobbyCheckExpired(&check, 3000 + SHC_LOBBY_CHECK_MS - 1, &inviter, &lobby));
  inviter = lobby = 0;
  assert(ShcLobbyCheckExpired(&check, 3000 + SHC_LOBBY_CHECK_MS, &inviter, &lobby) && inviter == friend_id && lobby == a);
  assert(!ShcLobbyCheckExpired(&check, 99999, &inviter, &lobby));
  assert(ShcLobbyCheckAnswer(&check, a, a, 1, &inviter) == 0);           // too late
  // A newer invite replaces an open check.
  ShcLobbyCheckStart(&check, friend_id, a, 4000);
  assert(ShcLobbyCheckStart(&check, friend_id + 1, b, 4100) == 1);
  assert(ShcLobbyCheckAnswer(&check, a, a, 1, &inviter) == 0);
  assert(ShcLobbyCheckAnswer(&check, b, b, 1, &inviter) == SHC_INVITE_FOR_GAME && inviter == friend_id + 1);
}

void TestTitleTexts() {
  char out[256];
  // What the PS5 shows: the friend's name, or "A friend" when there is none to show.
  ShcInviteText(SHC_TEXT_ASK, "Mara", out, sizeof out);
  assert(std::string(out) == "Mara invited you to their game. Press L3 + R3 within 15 seconds to join.");
  ShcInviteText(SHC_TEXT_SHOW, "Mara", out, sizeof out);
  assert(std::string(out) == "Mara invited you to their game.");
  ShcInviteText(SHC_TEXT_JOINING, "Mara", out, sizeof out);
  assert(std::string(out) == "Joining Mara's game.");
  for (const char* none : {static_cast<const char*>(nullptr), "", "  ", "\t\n"}) {
    ShcInviteText(SHC_TEXT_SHOW, none, out, sizeof out);
    assert(std::string(out) == "A friend invited you to their game.");
    ShcInviteText(SHC_TEXT_JOINING, none, out, sizeof out);
    assert(std::string(out) == "Joining a friend's game.");
  }
  // A name can't break the line the title reads, and a small buffer cuts the text.
  ShcInviteText(SHC_TEXT_SHOW, "Ma\nra\r", out, sizeof out);
  assert(std::string(out) == "Ma ra  invited you to their game.");
  ShcInviteText(SHC_TEXT_SHOW, "Mara", out, 5);
  assert(std::string(out) == "Mara");

  ShcInvitedText(1, out, sizeof out);
  assert(std::string(out) == "Invited 1 friend to your game.");
  ShcInvitedText(3, out, sizeof out);
  assert(std::string(out) == "Invited 3 friends to your game.");

  // The notice as the game starts: the account's name, and whether friends see it.
  ShcOnlineText(SHC_PERSONA_ONLINE, "Mara", out, sizeof out);
  assert(std::string(out) == "Online on Steam as Mara.");
  ShcOnlineText(SHC_PERSONA_INVISIBLE, "Mara", out, sizeof out);
  assert(std::string(out) == "Signed in to Steam as Mara, invisible to friends.");
  for (const char* none : {static_cast<const char*>(nullptr), "", " \t"}) {
    ShcOnlineText(SHC_PERSONA_ONLINE, none, out, sizeof out);
    assert(std::string(out) == "Online on Steam.");
    ShcOnlineText(SHC_PERSONA_INVISIBLE, none, out, sizeof out);
    assert(std::string(out) == "Signed in to Steam, invisible to friends.");
  }
  ShcOnlineText(SHC_PERSONA_ONLINE, "Ma\nra", out, sizeof out);
  assert(std::string(out) == "Online on Steam as Ma ra.");

  // The question line: id, seconds, text, one line end, cut to fit.
  ShcQuestionLine(7, "Mara invited you.", out, sizeof out);
  assert(std::string(out) == "7 15 Mara invited you.\n");
  ShcQuestionLine(18446744073709551615ULL, "x\ny", out, sizeof out);
  assert(std::string(out) == "18446744073709551615 15 x y\n");
  ShcQuestionLine(7, "abcdef", out, 10);
  assert(std::string(out) == "7 15 abc\n");

  // The title's answer.
  std::uint64_t id = 0;
  int accepted = -1;
  assert(ShcParseAnswer("7 accepted\n", 11, &id, &accepted) && id == 7 && accepted == 1);
  assert(ShcParseAnswer("8 expired", 9, &id, &accepted) && id == 8 && accepted == 0);
  for (const std::string bad : {"", "7", "7 ", "7 accept", "7 accepted yes", "0 accepted", "x accepted", " 7 accepted",
                                "7  accepted", "7 Accepted"}) {
    id = 99, accepted = -1;
    assert(!ShcParseAnswer(bad.data(), bad.size(), &id, &accepted) && id == 99 && accepted == -1);
  }
}

void TestChangeStatusMessage() {
  std::uint8_t out[16];
  // 716 with the protobuf flag, an empty header the client fills in, then persona_state.
  assert(ShcChangeStatusMessage(SHC_PERSONA_ONLINE, out, sizeof out) == 10);
  const std::uint8_t online[] = {0xcc, 0x02, 0x00, 0x80, 0, 0, 0, 0, 0x08, 0x01};
  assert(std::memcmp(out, online, sizeof online) == 0);
  assert(ShcChangeStatusMessage(SHC_PERSONA_INVISIBLE, out, sizeof out) == 10 && out[9] == 0x07);
  // A state past 127 takes two varint bytes; a buffer too small gets nothing.
  assert(ShcChangeStatusMessage(300, out, sizeof out) == 11 && out[9] == 0xac && out[10] == 0x02);
  assert(ShcChangeStatusMessage(SHC_PERSONA_ONLINE, out, 9) == 0);
}

void TestServiceCallMessage() {
  std::uint8_t out[SHC_SERVICE_CALL_MESSAGE_MAX];
  // 151 with the protobuf flag, then a header that holds only target_job_name (field 12), and no body.
  const std::size_t n = ShcServiceCallMessage(SHC_FRIEND_STATES_METHOD, out, sizeof out);
  assert(n == 8 + 2 + 33);
  const std::uint8_t start[] = {0x97, 0x00, 0x00, 0x80, 35, 0, 0, 0, 0x62, 33, 'C', 'h', 'a', 't', '.'};
  assert(std::memcmp(out, start, sizeof start) == 0);
  assert(out[n - 2] == '#' && out[n - 1] == '1');
  assert(ShcServiceCallMessage("", out, sizeof out) == 0);
  assert(ShcServiceCallMessage(SHC_FRIEND_STATES_METHOD, out, 42) == 0);
}

void TestLobbyWatch() {
  ShcLobbyWatch watch{};
  // No lobby is not one; the first lobby is the moment to invite, once, whatever comes after.
  assert(!ShcLobbySeen(&watch, 0) && !watch.first);
  assert(ShcLobbySeen(&watch, 11) && watch.first == 11 && watch.last == 11);
  assert(!ShcLobbySeen(&watch, 11));
  assert(!ShcLobbySeen(&watch, 12) && watch.first == 11 && watch.last == 12);
  assert(!ShcLobbySeen(&watch, 0) && watch.last == 12);
}

// UserAchievementStored_t as the SDK lays it out on Windows (pack 8): 152 bytes.
std::string AchievementMessage(std::uint64_t game_id, const std::string& name, std::uint32_t progress, std::uint32_t max) {
  std::string message(152, '\0');
  std::memcpy(&message[0], &game_id, 8);
  message[8] = 1;  // a group achievement: not looked at
  std::memcpy(&message[0] + 9, name.data(), std::min<std::size_t>(name.size(), 128));
  std::memcpy(&message[0] + 140, &progress, 4);
  std::memcpy(&message[0] + 144, &max, 4);
  return message;
}

void TestAchievements() {
  ShcAchievement achievement;
  // An unlock: 0 out of 0. The game ID's app is its low 24 bits.
  auto message = AchievementMessage((std::uint64_t{0x0100} << 32) | 548430, "ACH_FIRST_DIVE", 0, 0);
  assert(ShcParseAchievementStored(message.data(), message.size(), &achievement));
  assert(achievement.app_id == 548430 && std::string(achievement.name) == "ACH_FIRST_DIVE");
  assert(achievement.unlocked && achievement.progress == 0 && achievement.max_progress == 0);
  // Progress (IndicateAchievementProgress) is not an unlock.
  message = AchievementMessage(620, "ACH_COLLECT", 3, 10);
  assert(ShcParseAchievementStored(message.data(), message.size(), &achievement));
  assert(!achievement.unlocked && achievement.progress == 3 && achievement.max_progress == 10);
  // A name that fills all 128 bytes, with no end, stays within them.
  message = AchievementMessage(620, std::string(128, 'x'), 0, 0);
  message[137] = 'y';  // the padding before the progress
  assert(ShcParseAchievementStored(message.data(), message.size(), &achievement));
  assert(std::string(achievement.name) == std::string(128, 'x'));
  // Too short, or no name: nothing.
  message = AchievementMessage(620, "ACH", 0, 0);
  assert(!ShcParseAchievementStored(message.data(), 147, &achievement) && achievement.name[0] == 0);
  assert(!ShcParseAchievementStored(nullptr, 152, &achievement));
  message = AchievementMessage(620, "", 0, 0);
  assert(!ShcParseAchievementStored(message.data(), message.size(), &achievement));

  // Each name is shown once; past the table's size every name counts as new.
  auto shown = std::make_unique<ShcAchievementsShown>();
  *shown = {};
  assert(ShcAchievementFirst(shown.get(), "ACH_A"));
  assert(!ShcAchievementFirst(shown.get(), "ACH_A"));
  assert(ShcAchievementFirst(shown.get(), "ACH_B"));
  for (int i = 2; i < SHC_ACHIEVEMENTS_TRACKED; ++i) assert(ShcAchievementFirst(shown.get(), ("ACH_" + std::to_string(i)).c_str()));
  assert(shown->count == SHC_ACHIEVEMENTS_TRACKED);
  assert(ShcAchievementFirst(shown.get(), "ACH_FULL") && ShcAchievementFirst(shown.get(), "ACH_FULL"));
  assert(!ShcAchievementFirst(shown.get(), "ACH_A"));

  char out[64];
  ShcAchievementText("Dig Deep", out, sizeof out);
  assert(std::string(out) == "Achievement unlocked: Dig Deep");
  for (const char* none : {static_cast<const char*>(nullptr), "", " \t"}) {
    ShcAchievementText(none, out, sizeof out);
    assert(std::string(out) == "Achievement unlocked.");
  }
  ShcAchievementText("Dig\nDeep", out, sizeof out);
  assert(std::string(out) == "Achievement unlocked: Dig Deep");
  ShcAchievementText("Dig Deep", out, 12);
  assert(std::string(out) == "Achievement");
  // A cut never splits a UTF-8 character: "Achievement unlocked: " is 22 bytes, then "é" (2) and "日" (3).
  ShcAchievementText("\xc3\xa9\xe6\x97\xa5", out, 24);
  assert(std::string(out) == "Achievement unlocked: ");
  ShcAchievementText("\xc3\xa9\xe6\x97\xa5", out, 25);
  assert(std::string(out) == "Achievement unlocked: \xc3\xa9");
  ShcAchievementText("\xc3\xa9\xe6\x97\xa5", out, 27);
  assert(std::string(out) == "Achievement unlocked: \xc3\xa9");
  ShcAchievementText("\xc3\xa9\xe6\x97\xa5", out, 28);
  assert(std::string(out) == "Achievement unlocked: \xc3\xa9\xe6\x97\xa5");

  // Rich trophy lines for <ready>.trophy (unlock/platinum, title, description, icon).
  char trophy[512];
  ShcTrophyLine(0, "Wake\tUp\nCall", "Survive\tthe override", "C:\\playden\\trophy-icons\\a.png", trophy, sizeof trophy);
  assert(std::string(trophy) == "unlock\tWake Up Call\tSurvive the override\tC:\\playden\\trophy-icons\\a.png");
  ShcTrophyLine(1, nullptr, "", nullptr, trophy, sizeof trophy);
  assert(std::string(trophy) == "platinum\tAchievement unlocked\t\t");

  // Freestanding RGBA -> PNG encoder produces a valid PNG header, IHDR, IDAT, IEND.
  const std::uint8_t pixels[2 * 2 * 4] = {
      255, 0, 0, 255,   0, 255, 0, 255,
      0, 0, 255, 255,   255, 255, 255, 128,
  };
  std::uint8_t png[256];
  const std::size_t png_len = ShcEncodePngRgba(2, 2, pixels, png, sizeof png);
  assert(png_len > 57 && png_len < sizeof png);
  const std::uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  assert(std::memcmp(png, kPngSig, 8) == 0);
  assert(std::memcmp(png + 12, "IHDR", 4) == 0);
  assert(std::memcmp(png + 37, "IDAT", 4) == 0);
  assert(std::memcmp(png + png_len - 8, "IEND", 4) == 0);
  assert(ShcEncodePngRgba(0, 2, pixels, png, sizeof png) == 0);
  assert(ShcEncodePngRgba(2, 2, pixels, png, 16) == 0);
  // Larger image spanning multiple 65535-byte stored deflate blocks (128x128 -> 65664 raw bytes).
  auto big_rgba = std::make_unique<std::uint8_t[]>(128 * 128 * 4);
  std::memset(big_rgba.get(), 0x7f, 128 * 128 * 4);
  auto big_png = std::make_unique<std::uint8_t[]>(128 * 128 * 4 + 4096);
  const std::size_t big_len = ShcEncodePngRgba(128, 128, big_rgba.get(), big_png.get(), 128 * 128 * 4 + 4096);
  assert(big_len > 65664 && std::memcmp(big_png.get() + big_len - 8, "IEND", 4) == 0);
}

void TestStatsReceivedUser() {
  const std::uint64_t game = 2475490, user = 76561197960287930ULL;
  const std::uint32_t ok = 1;
  // Packed to 4 bytes, as Valve's client sends it: 20 bytes, the user at 12.
  std::string packed(20, '\0');
  std::memcpy(&packed[0], &game, 8);
  std::memcpy(&packed[0] + 8, &ok, 4);
  std::memcpy(&packed[0] + 12, &user, 8);
  assert(ShcStatsReceivedUser(packed.data(), packed.size()) == user);
  // The SDK's 8-byte packing: 24 bytes, the user at 16.
  std::string padded(24, '\0');
  std::memcpy(&padded[0], &game, 8);
  std::memcpy(&padded[0] + 8, &ok, 4);
  std::memcpy(&padded[0] + 16, &user, 8);
  assert(ShcStatsReceivedUser(padded.data(), padded.size()) == user);
  // Too short, or nothing: no user.
  assert(ShcStatsReceivedUser(packed.data(), 19) == 0);
  assert(ShcStatsReceivedUser(nullptr, 24) == 0);
}

// A game that starts through a launcher, with Steam sign-in = At each Play (#1423): the launcher's host passes the
// session on to the program the launcher starts, whose host takes it and deletes it; a later start finds it stale.
void TestNextProgram() {
  ShcSession session;
  const std::string at_play =
      "app_id=3601140\nsteam_id=76561198000000001\naccount_name=player\nrefresh_token=eyJ.secret.token\n";
  // chain=1 only for exactly "1".
  assert(Parse(at_play, &session) && !session.chain);
  assert(Parse(at_play + "chain=1\n", &session) && session.chain);
  for (const char* other : {"0", "2", "on", "11", ""})
    assert(Parse(at_play + "chain=" + other + "\n", &session) && !session.chain);

  // Playden's file at Play: deleted, unless it is kept or the launcher passes it on.
  assert(Parse(at_play, &session) && ShcSessionAfterRead(&session, 0) == SHC_SESSION_DELETE);
  assert(Parse(at_play + "chain=1\n", &session) && ShcSessionAfterRead(&session, 0) == SHC_SESSION_PASS_ON);
  assert(Parse(at_play + "keep=1\n", &session) && ShcSessionAfterRead(&session, 0) == SHC_SESSION_KEEP);
  assert(Parse(at_play + "keep=1\nchain=1\n", &session) && ShcSessionAfterRead(&session, 0) == SHC_SESSION_KEEP);
  // Taken over from the launcher's host: always deleted, so a Play leaves no token behind once the game runs.
  assert(Parse(at_play + "chain=1\n", &session) && ShcSessionAfterRead(&session, 1) == SHC_SESSION_DELETE);
  assert(Parse(at_play + "keep=1\n", &session) && ShcSessionAfterRead(&session, 1) == SHC_SESSION_DELETE);

  // The stamp the launcher's host writes while it runs.
  char stamp[64];
  const std::int64_t now = 1796202316;
  assert(ShcAliveStamp(now, stamp, sizeof stamp) == std::strlen("alive=1796202316\n"));
  assert(std::string(stamp) == "alive=1796202316\n");
  assert(ShcAliveStamp(0, stamp, sizeof stamp) == 8 && std::string(stamp) == "alive=0\n");
  assert(ShcAliveStamp(now, stamp, 17) == 0 && stamp[0] == 0);  // no room for the line and its NUL
  assert(ShcAliveStamp(now, stamp, 18) == 17);
  assert(ShcAliveStamp(-1, stamp, sizeof stamp) == 0);

  // Fresh: written at most SHC_NEXT_MAX_GAP_SECONDS before now, never after it. 15 s: room for a slow restart, and a
  // short window for a Home start after a game that holds the file without chaining.
  std::int64_t gap = 0;
  const auto fresh = [&](const std::string& text, std::int64_t at) {
    return ShcAliveFresh(text.data(), text.size(), at, &gap) != 0;
  };
  ShcAliveStamp(now, stamp, sizeof stamp);
  assert(fresh(stamp, now) && gap == 0);
  assert(fresh(stamp, now + 4) && gap == 4);  // the title's restart for the next program took about 3.5 s on the console
  assert(fresh(stamp, now + SHC_NEXT_MAX_GAP_SECONDS) && gap == SHC_NEXT_MAX_GAP_SECONDS);
  assert(!fresh(stamp, now + SHC_NEXT_MAX_GAP_SECONDS + 1) && gap == SHC_NEXT_MAX_GAP_SECONDS + 1);
  assert(fresh(stamp, now + 15) && !fresh(stamp, now + 16));
  assert(!fresh(stamp, now + 30));  // the earlier 30 s window
  assert(!fresh(stamp, now + 3600));  // a start from the Home screen later on
  assert(!fresh(stamp, now - 1) && gap == -1);  // from the future: not this Play's
  // No stamp, or one that says nothing: stale.
  assert(!fresh("", now) && gap == -1);
  assert(!fresh("alive=\n", now) && gap == -1);
  assert(!fresh("alive=0\n", 10) && gap == -1);
  assert(!fresh("alive=17962023x6\n", now) && gap == -1);
  assert(!fresh("written=1796202316\n", now) && gap == -1);
  assert(ShcAliveFresh(stamp, std::strlen(stamp), now, nullptr) == 1);
  // A cut stamp reads as a shorter number, far in the past: stale.
  assert(!fresh("alive=179620\n", now));

  // The console's clock: FILETIME (100 ns since 1601) to Unix seconds, rounded down.
  const std::uint64_t epoch = 116444736000000000ULL;
  assert(ShcFileTimeToUnix(epoch) == 0);
  assert(ShcFileTimeToUnix(epoch + 1796202316ULL * 10000000ULL) == now);
  assert(ShcFileTimeToUnix(epoch + 1796202316ULL * 10000000ULL + 9999999ULL) == now);
  assert(ShcFileTimeToUnix(epoch - 1) == -1);
  assert(ShcFileTimeToUnix(0) == -11644473600LL);
  assert(ShcFileTimeToUnix(~0ULL) == static_cast<std::int64_t>(~0ULL / 10000000ULL) - 11644473600LL);
}

// #1507: right after a sign-in Valve's client refuses a game's connection for a while; the game starts only once the
// client took the host's test connection twice in a row (a refusal in between starts the count again), or at the deadline.
void TestConnectWait() {
  ShcConnectWait wait;
  ShcConnectWaitInit(&wait, 1000, 1000 + 15000);
  assert(ShcConnectWaitDone(&wait, 1000) == 0 && ShcConnectWaitDue(&wait, 1000));
  ShcConnectWaitRecord(&wait, 1000, 0);  // refused while the client refreshes its app info
  assert(ShcConnectWaitDone(&wait, 1001) == 0 && !ShcConnectWaitDue(&wait, 1001));
  assert(ShcConnectWaitDue(&wait, 1000 + SHC_CONNECT_RETRY_MS));
  ShcConnectWaitRecord(&wait, 1250, 1);
  assert(ShcConnectWaitDone(&wait, 1251) == 0);  // one taken try is not enough
  ShcConnectWaitRecord(&wait, 1500, 0);           // refused again: the count starts over
  ShcConnectWaitRecord(&wait, 1750, 1);
  assert(ShcConnectWaitDone(&wait, 1751) == 0);
  ShcConnectWaitRecord(&wait, 2000, 1);
  assert(ShcConnectWaitDone(&wait, 2001) == 1 && !ShcConnectWaitDue(&wait, 99999));
  assert(wait.tries == 5 && wait.refused == 2);

  // A client that keeps refusing: the game starts at the deadline anyway.
  ShcConnectWaitInit(&wait, 0, 1000);
  for (std::uint64_t now = 0; now < 1000; now += SHC_CONNECT_RETRY_MS) {
    assert(ShcConnectWaitDone(&wait, now) == 0 && ShcConnectWaitDue(&wait, now));
    ShcConnectWaitRecord(&wait, now, 0);
  }
  assert(ShcConnectWaitDone(&wait, 1000) == -1 && !ShcConnectWaitDue(&wait, 1000));

  // A deadline already passed (the host's overall wait ran out): no test.
  ShcConnectWaitInit(&wait, 5000, 4000);
  assert(ShcConnectWaitDone(&wait, 5000) == -1 && !ShcConnectWaitDue(&wait, 5000));
}

}  // namespace

int main() {
  TestSha256();
  TestSession();
  TestLaunch();
  TestInviteAction();
  TestInviteFor();
  TestLobbyCheck();
  TestTitleTexts();
  TestChangeStatusMessage();
  TestServiceCallMessage();
  TestLobbyWatch();
  TestAchievements();
  TestStatsReceivedUser();
  TestNextProgram();
  TestConnectWait();
  return 0;
}
