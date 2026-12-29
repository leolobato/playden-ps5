/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "shc.h"

static size_t Length(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}

int ShcTextEqual(const char* a, const char* b) {
  while (*a && *a == *b) ++a, ++b;
  return *a == *b;
}

int ShcTextEqualPrefix(const char* text, const char* prefix) {
  while (*prefix)
    if (*text++ != *prefix++) return 1;
  return 0;
}

static int Key(const char* line, size_t eq, const char* key) {
  if (Length(key) != eq) return 0;
  for (size_t i = 0; i < eq; ++i)
    if (line[i] != key[i]) return 0;
  return 1;
}

/* Decimal digits only; 0 for anything else, which no field accepts. */
static uint64_t Number(const char* s, size_t n) {
  uint64_t value = 0;
  if (!n || n > 20) return 0;
  for (size_t i = 0; i < n; ++i) {
    if (s[i] < '0' || s[i] > '9') return 0;
    value = value * 10 + (uint64_t)(s[i] - '0');
  }
  return value;
}

static void Copy(char* out, size_t cap, const char* s, size_t n) {
  if (n >= cap) {
    out[0] = 0;  /* too long: the field stays empty and the session is refused */
    return;
  }
  for (size_t i = 0; i < n; ++i) out[i] = s[i];
  out[n] = 0;
}

static int LowerHex(const char* text, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) return 0;
  return 1;
}

static int Is(const char* value, size_t n, const char* word) { return Key(value, n, word); }

static int Invites(const char* value, size_t n) {
  if (Is(value, n, "join")) return SHC_INVITES_JOIN;
  if (Is(value, n, "ask")) return SHC_INVITES_ASK;
  if (Is(value, n, "show")) return SHC_INVITES_SHOW;
  return SHC_INVITES_OFF;
}

int ShcParseSession(const char* text, size_t n, ShcSession* session) {
  memset(session, 0, sizeof *session);
  session->persona = SHC_PERSONA_ONLINE;
  size_t at = 0;
  while (at < n) {
    size_t end = at;
    while (end < n && text[end] != '\n' && text[end] != '\r') ++end;
    const char* line = text + at;
    const size_t length = end - at;
    size_t eq = 0;
    while (eq < length && line[eq] != '=') ++eq;
    if (eq < length) {
      const char* value = line + eq + 1;
      const size_t vn = length - eq - 1;
      if (Key(line, eq, "app_id")) session->app_id = (uint32_t)Number(value, vn);
      else if (Key(line, eq, "steam_id")) session->steam_id = Number(value, vn);
      else if (Key(line, eq, "account_name")) Copy(session->account, sizeof session->account, value, vn);
      else if (Key(line, eq, "refresh_token")) Copy(session->token, sizeof session->token, value, vn);
      else if (Key(line, eq, "keep")) session->keep = Number(value, vn) != 0;
      else if (Key(line, eq, "chain")) session->chain = Is(value, vn, "1");
      else if (Key(line, eq, "invites")) session->invites = Invites(value, vn);
      else if (Key(line, eq, "persona")) session->persona = Is(value, vn, "invisible") ? SHC_PERSONA_INVISIBLE : SHC_PERSONA_ONLINE;
      else if (Key(line, eq, "adapters")) session->adapters_off = Is(value, vn, "off");
      else if (Key(line, eq, "notice")) session->notice = Is(value, vn, "1");
      else if (Key(line, eq, "client_sha256") && vn == 64 && LowerHex(value, vn)) Copy(session->client_sha256, sizeof session->client_sha256, value, vn);
      else if (Key(line, eq, "service_sha256") && vn == 64 && LowerHex(value, vn)) Copy(session->service_sha256, sizeof session->service_sha256, value, vn);
    }
    at = end + 1;
  }
  return session->app_id && session->steam_id && session->account[0] && session->token[0];
}

void ShcWipeSession(ShcSession* session) {
  volatile uint8_t* p = (volatile uint8_t*)session;
  for (size_t i = 0; i < sizeof *session; ++i) p[i] = 0;
}

int ShcSessionAfterRead(const ShcSession* session, int taken_over) {
  if (taken_over) return SHC_SESSION_DELETE;
  if (session->keep) return SHC_SESSION_KEEP;
  return session->chain ? SHC_SESSION_PASS_ON : SHC_SESSION_DELETE;
}

size_t ShcAliveStamp(int64_t now, char* out, size_t cap) {
  static const char kKey[] = "alive=";
  char digits[24];
  int count = 0;
  size_t n = 0;
  uint64_t value = (uint64_t)now;
  if (!cap) return 0;
  out[0] = 0;
  if (now < 0) return 0;
  do digits[count++] = (char)('0' + value % 10), value /= 10;
  while (value);
  if (sizeof kKey - 1 + (size_t)count + 1 >= cap) return 0;
  for (size_t i = 0; i < sizeof kKey - 1; ++i) out[n++] = kKey[i];
  while (count) out[n++] = digits[--count];
  out[n++] = '\n';
  out[n] = 0;
  return n;
}

int64_t ShcFileTimeToUnix(uint64_t filetime) {
  static const uint64_t kTicksPerSecond = 10000000u;
  uint64_t quotient = 0, remainder = 0;
  for (int bit = 63; bit >= 0; --bit) {
    remainder = (remainder << 1) | ((filetime >> bit) & 1u);
    if (remainder >= kTicksPerSecond) {
      remainder -= kTicksPerSecond;
      quotient |= (uint64_t)1 << bit;
    }
  }
  return (int64_t)quotient - 11644473600LL;
}

int ShcAliveFresh(const char* text, size_t n, int64_t now, int64_t* gap) {
  int64_t alive = -1;
  size_t at = 0;
  if (gap) *gap = -1;
  while (at < n) {
    size_t end = at;
    while (end < n && text[end] != '\n' && text[end] != '\r') ++end;
    const char* line = text + at;
    const size_t length = end - at;
    size_t eq = 0;
    while (eq < length && line[eq] != '=') ++eq;
    if (eq < length && Key(line, eq, "alive")) {
      const uint64_t number = Number(line + eq + 1, length - eq - 1);
      if (number && number < ((uint64_t)1 << 62)) alive = (int64_t)number;
    }
    at = end + 1;
  }
  if (alive < 0) return 0;
  if (gap) *gap = now - alive;
  return now >= alive && now - alive <= SHC_NEXT_MAX_GAP_SECONDS;
}

int ShcParseLaunch(const char* text, size_t n, int64_t now, ShcLaunch* launch) {
  int written = 0;
  int64_t at_time = 0;
  memset(launch, 0, sizeof *launch);
  size_t at = 0;
  while (at < n) {
    size_t end = at;
    while (end < n && text[end] != '\n' && text[end] != '\r') ++end;
    const char* line = text + at;
    const size_t length = end - at;
    size_t eq = 0;
    while (eq < length && line[eq] != '=') ++eq;
    if (eq < length) {
      const char* value = line + eq + 1;
      const size_t vn = length - eq - 1;
      const uint64_t number = Number(value, vn);
      if (Key(line, eq, "written") && number && number < ((uint64_t)1 << 62)) {
        written = 1;
        at_time = (int64_t)number;
      } else if (Key(line, eq, "connect_lobby") && number) {
        launch->connect_lobby = number;
      } else if (Key(line, eq, "invite") && number && launch->invite_count < SHC_LAUNCH_MAX_INVITES) {
        int seen = 0;
        for (int i = 0; i < launch->invite_count; ++i) seen |= launch->invites[i] == number;
        if (!seen) launch->invites[launch->invite_count++] = number;
      }
    }
    at = end + 1;
  }
  if (!written || at_time - now > SHC_LAUNCH_MAX_AGE_SECONDS || now - at_time > SHC_LAUNCH_MAX_AGE_SECONDS ||
      (!launch->connect_lobby && !launch->invite_count)) {
    memset(launch, 0, sizeof *launch);
    return 0;
  }
  return 1;
}

int ShcInviteAction(int invites, int title_can_ask, int title_can_show) {
  switch (invites) {
    case SHC_INVITES_JOIN: return SHC_INVITE_JOIN;
    case SHC_INVITES_ASK: return title_can_ask ? SHC_INVITE_ASK : SHC_INVITE_IGNORE;
    case SHC_INVITES_SHOW: return title_can_show ? SHC_INVITE_SHOW : SHC_INVITE_IGNORE;
    default: return SHC_INVITE_IGNORE;
  }
}

int ShcInviteFor(uint64_t game_id, uint32_t session_app, uint32_t* app) {
  const uint32_t named = (game_id >> 24 & 0xffu) == 0 ? (uint32_t)(game_id & 0xffffffu) : 0;
  if (app) *app = named;
  if (!game_id) return SHC_INVITE_FOR_CHECK;
  return named && named == session_app ? SHC_INVITE_FOR_GAME : SHC_INVITE_FOR_OTHER;
}

int ShcLobbyCheckStart(ShcLobbyCheck* check, uint64_t inviter, uint64_t lobby, uint64_t now) {
  const int replaced = check->lobby != 0;
  check->inviter = inviter;
  check->lobby = lobby;
  check->due = now + SHC_LOBBY_CHECK_MS;
  check->checked = lobby;
  return replaced;
}

int ShcLobbyCheckAnswer(ShcLobbyCheck* check, uint64_t lobby, uint64_t member, int success, uint64_t* inviter) {
  if (!check->lobby || lobby != check->lobby || member != lobby) return 0;
  if (inviter) *inviter = check->inviter;
  check->lobby = 0;
  return success ? SHC_INVITE_FOR_GAME : SHC_INVITE_FOR_OTHER;
}

int ShcLobbyCheckExpired(ShcLobbyCheck* check, uint64_t now, uint64_t* inviter, uint64_t* lobby) {
  if (!check->lobby || now < check->due) return 0;
  if (inviter) *inviter = check->inviter;
  if (lobby) *lobby = check->lobby;
  check->lobby = 0;
  return 1;
}

int ShcLobbyChecked(const ShcLobbyCheck* check, uint64_t lobby) { return lobby && lobby == check->checked; }

void ShcLobbyCheckJoined(ShcLobbyCheck* check, uint64_t lobby) {
  if (lobby == check->checked) check->checked = 0;
}

typedef struct {
  char* out;
  size_t cap, n;
} Text;
static void Add(Text* text, const char* s) {
  for (; *s && text->n + 1 < text->cap; ++s) text->out[text->n++] = (uint8_t)*s < 0x20 || *s == 0x7f ? ' ' : *s;
  if (text->cap) text->out[text->n] = 0;
}
static void AddNumber(Text* text, uint64_t value) {
  char digits[24];
  int n = 0;
  do digits[n++] = (char)('0' + value % 10), value /= 10;
  while (value);
  while (n && text->n + 1 < text->cap) text->out[text->n++] = digits[--n];
  if (text->cap) text->out[text->n] = 0;
}

void ShcInviteText(int kind, const char* name, char* out, size_t cap) {
  Text text = {out, cap, 0};
  int visible = 0;
  if (!cap) return;
  out[0] = 0;
  for (const char* s = name ? name : ""; *s; ++s) visible |= (uint8_t)*s > ' ' && *s != 0x7f;
  if (kind == SHC_TEXT_JOINING) {
    Add(&text, "Joining ");
    Add(&text, visible ? name : "a friend");
    Add(&text, "'s game.");
    return;
  }
  Add(&text, visible ? name : "A friend");
  Add(&text, " invited you to their game.");
  if (kind == SHC_TEXT_ASK) {
    Add(&text, " Press L3 + R3 within ");
    AddNumber(&text, SHC_QUESTION_SECONDS);
    Add(&text, " seconds to join.");
  }
}

void ShcInvitedText(int count, char* out, size_t cap) {
  Text text = {out, cap, 0};
  if (!cap) return;
  out[0] = 0;
  Add(&text, "Invited ");
  AddNumber(&text, (uint64_t)(count > 0 ? count : 0));
  Add(&text, count == 1 ? " friend to your game." : " friends to your game.");
}

void ShcOnlineText(uint32_t persona, const char* name, char* out, size_t cap) {
  Text text = {out, cap, 0};
  int visible = 0;
  if (!cap) return;
  out[0] = 0;
  for (const char* s = name ? name : ""; *s; ++s) visible |= (uint8_t)*s > ' ' && *s != 0x7f;
  const int invisible = persona == SHC_PERSONA_INVISIBLE;
  Add(&text, invisible ? "Signed in to Steam" : "Online on Steam");
  if (visible) {
    Add(&text, " as ");
    Add(&text, name);
  }
  Add(&text, invisible ? ", invisible to friends." : ".");
}

void ShcQuestionLine(uint64_t id, const char* question, char* out, size_t cap) {
  Text text = {out, cap, 0};
  if (!cap) return;
  out[0] = 0;
  AddNumber(&text, id);
  Add(&text, " ");
  AddNumber(&text, SHC_QUESTION_SECONDS);
  Add(&text, " ");
  if (cap < 2) return;
  text.cap = cap - 1; /* room for the line end */
  Add(&text, question);
  out[text.n++] = '\n';
  out[text.n] = 0;
}

int ShcParseAnswer(const char* text, size_t n, uint64_t* id, int* accepted) {
  size_t end = 0, digits = 0;
  while (end < n && text[end] != '\n' && text[end] != '\r') ++end;
  while (digits < end && text[digits] >= '0' && text[digits] <= '9') ++digits;
  if (!digits || digits + 1 >= end || text[digits] != ' ') return 0;
  const uint64_t value = Number(text, digits);
  if (!value) return 0;
  if (Key(text + digits + 1, end - digits - 1, "accepted")) *accepted = 1;
  else if (Key(text + digits + 1, end - digits - 1, "expired")) *accepted = 0;
  else return 0;
  *id = value;
  return 1;
}

size_t ShcChangeStatusMessage(uint32_t state, uint8_t* out, size_t cap) {
  const uint32_t emsg = 716u | 0x80000000u; /* ClientChangeStatus, protobuf */
  size_t n = 0;
  uint8_t body[8];
  size_t body_n = 0;
  body[body_n++] = 0x08; /* field 1, varint: persona_state */
  do {
    uint8_t byte = (uint8_t)(state & 0x7f);
    state >>= 7;
    body[body_n++] = (uint8_t)(byte | (state ? 0x80 : 0));
  } while (state);
  if (cap < 8 + body_n) return 0;
  for (int i = 0; i < 4; ++i) out[n++] = (uint8_t)(emsg >> (8 * i));
  for (int i = 0; i < 4; ++i) out[n++] = 0; /* header length */
  for (size_t i = 0; i < body_n; ++i) out[n++] = body[i];
  return n;
}

size_t ShcServiceCallMessage(const char* method, uint8_t* out, size_t cap) {
  const uint32_t emsg = 151u | 0x80000000u; /* ServiceMethodCallFromClient, protobuf */
  size_t n = 0, length = 0;
  while (method && method[length]) ++length;
  if (!length || length > 127 || cap < 8 + 2 + length) return 0;
  for (int i = 0; i < 4; ++i) out[n++] = (uint8_t)(emsg >> (8 * i));
  out[n++] = (uint8_t)(2 + length); /* header length */
  for (int i = 0; i < 3; ++i) out[n++] = 0;
  out[n++] = 0x62; /* field 12, bytes: target_job_name */
  out[n++] = (uint8_t)length;
  for (size_t i = 0; i < length; ++i) out[n++] = (uint8_t)method[i];
  return n;
}

int ShcLobbySeen(ShcLobbyWatch* watch, uint64_t lobby) {
  if (!lobby) return 0;
  watch->last = lobby;
  if (watch->first) return 0;
  watch->first = lobby;
  return 1;
}

/* ---- Achievements ------------------------------------------------------------------------------ */

int ShcParseAchievementStored(const void* data, size_t size, ShcAchievement* achievement) {
  const uint8_t* bytes = (const uint8_t*)data;
  uint64_t game_id = 0;
  size_t n = 0;
  memset(achievement, 0, sizeof *achievement);
  if (!data || size < 148) return 0;
  memcpy(&game_id, bytes, 8);
  achievement->app_id = (uint32_t)(game_id & 0xffffffu);
  while (n < SHC_ACHIEVEMENT_NAME_MAX && bytes[9 + n]) ++n;
  memcpy(achievement->name, bytes + 9, n);
  achievement->name[n] = 0;
  memcpy(&achievement->progress, bytes + 140, 4);
  memcpy(&achievement->max_progress, bytes + 144, 4);
  achievement->unlocked = !achievement->progress && !achievement->max_progress;
  return n != 0;
}

uint64_t ShcStatsReceivedUser(const void* data, size_t size) {
  uint64_t user = 0;
  if (!data || size < 20) return 0;
  memcpy(&user, (const uint8_t*)data + (size >= 24 ? 16 : 12), 8);
  return user;
}

uint64_t ShcFnv1a64(const char* text) {
  uint64_t hash = 14695981039346656037ULL;
  for (const char* s = text ? text : ""; *s; ++s) hash = (hash ^ (uint8_t)*s) * 1099511628211ULL;
  return hash;
}

int ShcAchievementFirst(ShcAchievementsShown* shown, const char* name) {
  const uint64_t hash = ShcFnv1a64(name);
  for (int i = 0; i < shown->count; ++i)
    if (shown->hashes[i] == hash) return 0;
  if (shown->count < SHC_ACHIEVEMENTS_TRACKED) shown->hashes[shown->count++] = hash;
  return 1;
}

static void TrimUtf8(char* out, size_t* n) {
  size_t end = *n, start = end;
  while (start > 0 && ((uint8_t)out[start - 1] & 0xc0) == 0x80) --start;
  if (start > 0 && (uint8_t)out[start - 1] >= 0xc0) {
    const uint8_t lead = (uint8_t)out[start - 1];
    const size_t need = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : 2;
    if (end - (start - 1) < need) {
      out[start - 1] = 0;
      *n = start - 1;
    }
  }
}

void ShcAchievementText(const char* name, char* out, size_t cap) {
  Text text = {out, cap, 0};
  int visible = 0;
  if (!cap) return;
  out[0] = 0;
  for (const char* s = name ? name : ""; *s; ++s) visible |= (uint8_t)*s > ' ' && *s != 0x7f;
  if (!visible) {
    Add(&text, "Achievement unlocked.");
    return;
  }
  Add(&text, "Achievement unlocked: ");
  Add(&text, name);
  TrimUtf8(out, &text.n);
}

static void AddFieldLimited(Text* text, const char* value, size_t max_bytes) {
  const size_t start = text->n;
  for (const char* s = value ? value : ""; *s && text->n - start < max_bytes && text->n + 1 < text->cap; ++s) {
    uint8_t c = (uint8_t)*s;
    if (c < 0x20 || c == 0x7f || c == '\t') c = ' ';
    text->out[text->n++] = (char)c;
  }
  text->out[text->n] = 0;
  TrimUtf8(text->out, &text->n);
}

void ShcTrophyLine(int platinum, const char* title, const char* desc, const char* icon, char* out, size_t cap) {
  Text text = {out, cap, 0};
  int visible = 0;
  if (!cap) return;
  out[0] = 0;
  for (const char* s = title ? title : ""; *s; ++s) visible |= (uint8_t)*s > ' ' && *s != 0x7f;
  Add(&text, platinum ? "platinum" : "unlock");
  if (text.n + 1 < text.cap) text.out[text.n++] = '\t';
  text.out[text.n] = 0;
  AddFieldLimited(&text, visible ? title : "Achievement unlocked", 240);
  if (text.n + 1 < text.cap) text.out[text.n++] = '\t';
  text.out[text.n] = 0;
  AddFieldLimited(&text, desc ? desc : "", 384);
  if (text.n + 1 < text.cap) text.out[text.n++] = '\t';
  text.out[text.n] = 0;
  AddFieldLimited(&text, icon ? icon : "", 256);
}

/* ---- Minimal freestanding RGBA -> PNG encoder (stored zlib deflate) ---------------------------- */

static void PutBe32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static uint32_t Crc32Update(uint32_t crc, const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
  }
  return crc;
}

static size_t WriteChunk(uint8_t* out, size_t cap, size_t pos, const char type[4], const uint8_t* data, uint32_t len) {
  if (pos + 12 + len > cap) return 0;
  PutBe32(out + pos, len);
  memcpy(out + pos + 4, type, 4);
  if (len) memcpy(out + pos + 8, data, len);
  {
    uint32_t crc = 0xffffffffu;
    crc = Crc32Update(crc, out + pos + 4, 4 + len);
    PutBe32(out + pos + 8 + len, crc ^ 0xffffffffu);
  }
  return pos + 12 + len;
}

size_t ShcEncodePngRgba(uint32_t width, uint32_t height, const uint8_t* rgba, uint8_t* out, size_t cap) {
  static const uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  uint8_t ihdr[13];
  size_t row_bytes, raw_bytes, blocks, idat_len, total, pos;
  uint32_t adler_a = 1, adler_b = 0;
  size_t idat_start;
  if (!rgba || !out || !width || !height || width > SHC_PNG_MAX_DIM || height > SHC_PNG_MAX_DIM) return 0;
  row_bytes = 1u + (size_t)width * 4u;
  raw_bytes = row_bytes * (size_t)height;
  blocks = (raw_bytes + 65534u) / 65535u;
  idat_len = 2u + blocks * 5u + raw_bytes + 4u;
  total = 8u + (12u + 13u) + (12u + idat_len) + 12u;
  if (cap < total) return 0;

  memcpy(out, kSig, 8);
  pos = 8;

  PutBe32(ihdr, width);
  PutBe32(ihdr + 4, height);
  ihdr[8] = 8; /* bit depth */
  ihdr[9] = 6; /* RGBA */
  ihdr[10] = 0;
  ihdr[11] = 0;
  ihdr[12] = 0;
  pos = WriteChunk(out, cap, pos, "IHDR", ihdr, 13);
  if (!pos) return 0;

  /* IDAT header */
  idat_start = pos;
  PutBe32(out + pos, (uint32_t)idat_len);
  memcpy(out + pos + 4, "IDAT", 4);
  pos += 8;
  /* zlib header: CMF=0x78 (deflate, 32K window), FLG=0x01 (check bits, no dict) */
  out[pos++] = 0x78;
  out[pos++] = 0x01;

  /* Emit raw scanlines split into stored deflate blocks of at most 65535 bytes. */
  {
    size_t remaining = raw_bytes;
    size_t raw_off = 0;
    while (remaining > 0) {
      const uint16_t chunk = remaining > 65535u ? 65535u : (uint16_t)remaining;
      const uint16_t nchunk = (uint16_t)~chunk;
      const uint8_t bfinal = remaining <= 65535u ? 1u : 0u;
      out[pos++] = bfinal; /* BTYPE=00 (stored) */
      out[pos++] = (uint8_t)(chunk & 0xffu);
      out[pos++] = (uint8_t)(chunk >> 8);
      out[pos++] = (uint8_t)(nchunk & 0xffu);
      out[pos++] = (uint8_t)(nchunk >> 8);
      for (uint16_t i = 0; i < chunk; ++i) {
        const size_t row = raw_off / row_bytes;
        const size_t col = raw_off % row_bytes;
        const uint8_t byte = col == 0 ? 0u : rgba[row * (size_t)width * 4u + (col - 1u)];
        out[pos++] = byte;
        adler_a = (adler_a + byte) % 65521u;
        adler_b = (adler_b + adler_a) % 65521u;
        ++raw_off;
      }
      remaining -= chunk;
    }
  }
  PutBe32(out + pos, (adler_b << 16) | adler_a);
  pos += 4;
  {
    uint32_t crc = 0xffffffffu;
    crc = Crc32Update(crc, out + idat_start + 4, 4 + idat_len);
    PutBe32(out + pos, crc ^ 0xffffffffu);
    pos += 4;
  }

  pos = WriteChunk(out, cap, pos, "IEND", 0, 0);
  return pos;
}

/* ---- SHA-256 (FIPS 180-4) ---------------------------------------------------------------------- */

static const uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t Rotr(uint32_t v, int n) { return v >> n | v << (32 - n); }

static void Block(ShcSha256* hash, const uint8_t* p) {
  uint32_t w[64], s[8];
  for (int i = 0; i < 16; ++i)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; ++i) {
    const uint32_t a = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t b = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + a + w[i - 7] + b;
  }
  for (int i = 0; i < 8; ++i) s[i] = hash->state[i];
  for (int i = 0; i < 64; ++i) {
    const uint32_t e1 = Rotr(s[4], 6) ^ Rotr(s[4], 11) ^ Rotr(s[4], 25);
    const uint32_t choose = (s[4] & s[5]) ^ (~s[4] & s[6]);
    const uint32_t t1 = s[7] + e1 + choose + kRound[i] + w[i];
    const uint32_t e0 = Rotr(s[0], 2) ^ Rotr(s[0], 13) ^ Rotr(s[0], 22);
    const uint32_t majority = (s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]);
    const uint32_t t2 = e0 + majority;
    s[7] = s[6], s[6] = s[5], s[5] = s[4], s[4] = s[3] + t1;
    s[3] = s[2], s[2] = s[1], s[1] = s[0], s[0] = t1 + t2;
  }
  for (int i = 0; i < 8; ++i) hash->state[i] += s[i];
}

void ShcSha256Init(ShcSha256* hash) {
  static const uint32_t kInitial[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  for (int i = 0; i < 8; ++i) hash->state[i] = kInitial[i];
  hash->bytes = 0;
  hash->used = 0;
}

void ShcSha256Update(ShcSha256* hash, const void* data, size_t n) {
  const uint8_t* p = (const uint8_t*)data;
  hash->bytes += n;
  while (n) {
    if (!hash->used && n >= 64) {
      Block(hash, p);
      p += 64, n -= 64;
      continue;
    }
    hash->block[hash->used++] = *p++;
    --n;
    if (hash->used == 64) {
      Block(hash, hash->block);
      hash->used = 0;
    }
  }
}

void ShcSha256Final(ShcSha256* hash, uint8_t digest[32]) {
  const uint64_t bits = hash->bytes * 8;
  uint8_t pad = 0x80;
  ShcSha256Update(hash, &pad, 1);
  pad = 0;
  while (hash->used != 56) ShcSha256Update(hash, &pad, 1);
  for (int i = 7; i >= 0; --i) {
    const uint8_t byte = (uint8_t)(bits >> (8 * i));
    ShcSha256Update(hash, &byte, 1);
  }
  for (int i = 0; i < 8; ++i)
    for (int j = 0; j < 4; ++j) digest[4 * i + j] = (uint8_t)(hash->state[i] >> (24 - 8 * j));
}

void ShcHex(const uint8_t digest[32], char out[65]) {
  static const char kDigits[] = "0123456789abcdef";
  for (int i = 0; i < 32; ++i) {
    out[2 * i] = kDigits[digest[i] >> 4];
    out[2 * i + 1] = kDigits[digest[i] & 15];
  }
  out[64] = 0;
}

void ShcCegWaitInit(ShcCegWait* wait, uint32_t expected_jobs) {
  wait->expected_jobs = expected_jobs;
  wait->completed_jobs = 0;
  wait->first_error = 0;
}

void ShcCegWaitRecord(ShcCegWait* wait, uint32_t eresult) {
  ++wait->completed_jobs;
  if (eresult != 1 && wait->first_error == 0) wait->first_error = eresult ? eresult : 2;
}

int ShcCegWaitDone(const ShcCegWait* wait) { return wait->completed_jobs >= wait->expected_jobs; }

const char* ShcCegWaitOutcome(int request_er, const ShcCegWait* wait) {
  if (request_er != 1) return "Steam could not check game files";
  if (wait->expected_jobs == 0) return 0;
  if (wait->completed_jobs < wait->expected_jobs) return "timed out preparing game files";
  if (wait->first_error != 0) return "Steam could not prepare game files";
  return 0;
}

void ShcConnectWaitInit(ShcConnectWait* wait, uint64_t now, uint64_t deadline) {
  wait->deadline = deadline;
  wait->next_try = now;
  wait->tries = 0;
  wait->refused = 0;
  wait->in_a_row = 0;
}

int ShcConnectWaitDue(const ShcConnectWait* wait, uint64_t now) {
  return ShcConnectWaitDone(wait, now) == 0 && now >= wait->next_try;
}

void ShcConnectWaitRecord(ShcConnectWait* wait, uint64_t now, int taken) {
  ++wait->tries;
  if (taken) {
    ++wait->in_a_row;
  } else {
    ++wait->refused;
    wait->in_a_row = 0;
  }
  wait->next_try = now + SHC_CONNECT_RETRY_MS;
}

int ShcConnectWaitDone(const ShcConnectWait* wait, uint64_t now) {
  if (wait->in_a_row >= SHC_CONNECT_ACCEPTS_NEEDED) return 1;
  return now >= wait->deadline ? -1 : 0;
}
