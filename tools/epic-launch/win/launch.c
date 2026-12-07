/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Playden's Epic cold-start launcher: epic-launch.exe.
 *
 * Runs as the first program of an Epic game's [launcher] exec-chain profile. Reads C:\playden\epic-launch.txt,
 * resolves USB-portable relative paths from its own module location (<game_root>\.playden-epic\epic-launch.exe),
 * refreshes the shared Epic session file (Z:\data\playden\user\epic\session) and writes the rotated token back
 * atomically, requests a single-use exchange code (and optional .ovt ownership token), queues the real game
 * executable via CreateProcessW for the PS5 title shell's exec chain, wipes every secret in memory, and exits.
 *
 * Freestanding 64-bit Windows PE: kernel32, ntdll and winhttp only. Never logs tokens, codes, user IDs or args. */

#include <stddef.h>
#include <stdint.h>

#include "elc.h"

typedef int BOOL;
typedef unsigned long DWORD;
typedef uint16_t WCHAR;
typedef void* HANDLE;
typedef void* HINTERNET;
typedef long NTSTATUS;

#define WINAPI __stdcall
#define IMPORT __declspec(dllimport)

typedef struct {
  DWORD cb;
  WCHAR* lpReserved;
  WCHAR* lpDesktop;
  WCHAR* lpTitle;
  DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
  uint16_t wShowWindow, cbReserved2;
  uint8_t* lpReserved2;
  HANDLE hStdInput, hStdOutput, hStdError;
} STARTUPINFOW;

typedef struct {
  HANDLE hProcess;
  HANDLE hThread;
  DWORD dwProcessId;
  DWORD dwThreadId;
} PROCESS_INFORMATION;

IMPORT BOOL WINAPI CloseHandle(HANDLE);
IMPORT BOOL WINAPI CreateDirectoryW(const WCHAR*, void*);
IMPORT HANDLE WINAPI CreateFileW(const WCHAR*, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
IMPORT BOOL WINAPI CreateProcessW(const WCHAR*, WCHAR*, void*, void*, BOOL, DWORD, void*, const WCHAR*, STARTUPINFOW*,
                                  PROCESS_INFORMATION*);
IMPORT BOOL WINAPI DeleteFileW(const WCHAR*);
IMPORT void WINAPI ExitProcess(unsigned);
IMPORT BOOL WINAPI FlushFileBuffers(HANDLE);
IMPORT DWORD WINAPI GetLastError(void);
IMPORT DWORD WINAPI GetModuleFileNameW(HANDLE, WCHAR*, DWORD);
IMPORT void WINAPI GetSystemTimeAsFileTime(uint64_t*);
IMPORT uint64_t WINAPI GetTickCount64(void);
IMPORT BOOL WINAPI MoveFileExW(const WCHAR*, const WCHAR*, DWORD);
IMPORT BOOL WINAPI ReadFile(HANDLE, void*, DWORD, DWORD*, void*);
IMPORT DWORD WINAPI SleepEx(DWORD, BOOL);
IMPORT BOOL WINAPI WriteFile(HANDLE, const void*, DWORD, DWORD*, void*);

IMPORT NTSTATUS WINAPI NtSetInformationProcess(HANDLE, uint32_t, const void*, uint32_t);
IMPORT NTSTATUS WINAPI NtQueryInformationProcess(HANDLE, uint32_t, void*, uint32_t, uint32_t*);

IMPORT HINTERNET WINAPI WinHttpOpen(const WCHAR*, DWORD, const WCHAR*, const WCHAR*, DWORD);
IMPORT HINTERNET WINAPI WinHttpConnect(HINTERNET, const WCHAR*, uint16_t, DWORD);
IMPORT HINTERNET WINAPI WinHttpOpenRequest(HINTERNET, const WCHAR*, const WCHAR*, const WCHAR*, const WCHAR*,
                                           const WCHAR**, DWORD);
IMPORT BOOL WINAPI WinHttpAddRequestHeaders(HINTERNET, const WCHAR*, DWORD, DWORD);
IMPORT BOOL WINAPI WinHttpSendRequest(HINTERNET, const WCHAR*, DWORD, void*, DWORD, DWORD, uintptr_t);
IMPORT BOOL WINAPI WinHttpReceiveResponse(HINTERNET, void*);
IMPORT BOOL WINAPI WinHttpQueryHeaders(HINTERNET, DWORD, const WCHAR*, void*, DWORD*, DWORD*);
IMPORT BOOL WINAPI WinHttpQueryDataAvailable(HINTERNET, DWORD*);
IMPORT BOOL WINAPI WinHttpReadData(HINTERNET, void*, DWORD, DWORD*);
IMPORT BOOL WINAPI WinHttpCloseHandle(HINTERNET);
IMPORT BOOL WINAPI WinHttpSetTimeouts(HINTERNET, int, int, int, int);

#define GENERIC_READ 0x80000000ul
#define GENERIC_WRITE 0x40000000ul
#define FILE_SHARE_READ 1ul
#define FILE_SHARE_WRITE 2ul
#define FILE_SHARE_DELETE 4ul
#define CREATE_NEW 1ul
#define CREATE_ALWAYS 2ul
#define OPEN_EXISTING 3ul
#define INVALID_HANDLE ((HANDLE)(intptr_t)-1)
#define CURRENT_PROCESS ((HANDLE)(intptr_t)-1)
#define MOVEFILE_REPLACE_EXISTING 1ul
#define ERROR_FILE_NOT_FOUND 2ul
#define ERROR_PATH_NOT_FOUND 3ul

#define WINHTTP_ACCESS_TYPE_NO_PROXY 1ul
#define WINHTTP_FLAG_SECURE 0x00800000ul
#define WINHTTP_ADDREQ_FLAG_ADD 0x20000000ul
#define WINHTTP_ADDREQ_FLAG_REPLACE 0x80000000ul
#define WINHTTP_QUERY_STATUS_CODE 19ul
#define WINHTTP_QUERY_FLAG_NUMBER 0x20000000ul

#define PW_TITLE_NOTIFY_PROCESS_INFO 0x50574D02u
#define PW_TITLE_INVITE_PROCESS_INFO 0x50574D03u
#define PW_TITLE_NOTIFY_VERSION 1u
#define PW_TITLE_INVITE_NONE 0u
#define PW_TITLE_INVITE_ACCEPTED 1u

struct pw_title_notify {
  uint32_t version;
  uint32_t reserved;
  char text[1024];
};

struct pw_title_invite {
  uint32_t version;
  uint32_t timeout_ms;
  uint32_t answer;
  uint32_t reserved;
};

void* memcpy(void* dst, const void* src, size_t n) {
  uint8_t* d = (uint8_t*)dst;
  const uint8_t* s = (const uint8_t*)src;
  while (n--) *d++ = *s++;
  return dst;
}

void* memset(void* dst, int value, size_t n) {
  volatile uint8_t* d = (volatile uint8_t*)dst;
  while (n--) *d++ = (uint8_t)value;
  return dst;
}

int _fltused = 0;

static HANDLE g_log = INVALID_HANDLE;
static uint64_t g_start_ms = 0;

static size_t CStrLen(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}

static int CStrEq(const char* a, const char* b) {
  size_t i = 0;
  while (a[i] && b[i]) {
    if (a[i] != b[i]) return 0;
    ++i;
  }
  return a[i] == b[i];
}

/* Converts UTF-8 to UTF-16LE into `out` (returns code units excluding NUL, or 0 on overflow). */
static size_t Utf8ToWide(const char* utf8, WCHAR* out, size_t cap) {
  size_t i = 0, w = 0;
  if (cap == 0) return 0;
  while (utf8[i]) {
    uint8_t b0 = (uint8_t)utf8[i];
    uint32_t cp = 0;
    if (b0 < 0x80u) {
      cp = b0;
      i += 1;
    } else if ((b0 & 0xE0u) == 0xC0u && utf8[i + 1]) {
      cp = ((uint32_t)(b0 & 0x1Fu) << 6) | ((uint32_t)utf8[i + 1] & 0x3Fu);
      i += 2;
    } else if ((b0 & 0xF0u) == 0xE0u && utf8[i + 1] && utf8[i + 2]) {
      cp = ((uint32_t)(b0 & 0x0Fu) << 12) | (((uint32_t)utf8[i + 1] & 0x3Fu) << 6) | ((uint32_t)utf8[i + 2] & 0x3Fu);
      i += 3;
    } else if ((b0 & 0xF8u) == 0xF0u && utf8[i + 1] && utf8[i + 2] && utf8[i + 3]) {
      cp = ((uint32_t)(b0 & 0x07u) << 18) | (((uint32_t)utf8[i + 1] & 0x3Fu) << 12) |
           (((uint32_t)utf8[i + 2] & 0x3Fu) << 6) | ((uint32_t)utf8[i + 3] & 0x3Fu);
      i += 4;
    } else {
      cp = '?';
      i += 1;
    }
    if (cp < 0x10000u) {
      if (w + 1 >= cap) return 0;
      out[w++] = (WCHAR)cp;
    } else {
      if (w + 2 >= cap) return 0;
      cp -= 0x10000u;
      out[w++] = (WCHAR)(0xD800u + (cp >> 10));
      out[w++] = (WCHAR)(0xDC00u + (cp & 0x3FFu));
    }
  }
  out[w] = 0;
  return w;
}

/* Converts UTF-16LE into UTF-8 `out` (returns bytes excluding NUL, or 0 on overflow). */
static size_t WideToUtf8(const WCHAR* w, char* out, size_t cap) {
  size_t i = 0, u = 0;
  if (cap == 0) return 0;
  while (w[i]) {
    uint32_t cp = w[i++];
    if (cp >= 0xD800u && cp <= 0xDBFFu && w[i] >= 0xDC00u && w[i] <= 0xDFFFu) {
      cp = 0x10000u + (((cp - 0xD800u) << 10) | (w[i++] - 0xDC00u));
    }
    if (cp < 0x80u) {
      if (u + 1 >= cap) return 0;
      out[u++] = (char)cp;
    } else if (cp < 0x800u) {
      if (u + 2 >= cap) return 0;
      out[u++] = (char)(0xC0u | (cp >> 6));
      out[u++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
      if (u + 3 >= cap) return 0;
      out[u++] = (char)(0xE0u | (cp >> 12));
      out[u++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
      out[u++] = (char)(0x80u | (cp & 0x3Fu));
    } else {
      if (u + 4 >= cap) return 0;
      out[u++] = (char)(0xF0u | (cp >> 18));
      out[u++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
      out[u++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
      out[u++] = (char)(0x80u | (cp & 0x3Fu));
    }
  }
  out[u] = 0;
  return u;
}

typedef struct {
  char buf[384];
  size_t n;
} LogLine;

static void LogPut(LogLine* l, const char* s) {
  while (*s && l->n + 2 < sizeof(l->buf)) l->buf[l->n++] = *s++;
}

static void LogNum(LogLine* l, uint64_t v) {
  char rev[24];
  int k = 0;
  do {
    rev[k++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0);
  while (k > 0 && l->n + 2 < sizeof(l->buf)) l->buf[l->n++] = rev[--k];
}

static void LogFlush(LogLine* l) {
  DWORD written = 0;
  l->buf[l->n++] = '\n';
  if (g_log != INVALID_HANDLE) WriteFile(g_log, l->buf, (DWORD)l->n, &written, 0);
  l->n = 0;
}

static void LogStep(const char* step, uint64_t a, const char* b_label, uint64_t b) {
  LogLine l = {{0}, 0};
  LogPut(&l, "ms=");
  LogNum(&l, GetTickCount64() - g_start_ms);
  LogPut(&l, " ");
  LogPut(&l, step);
  LogNum(&l, a);
  if (b_label) {
    LogPut(&l, " ");
    LogPut(&l, b_label);
    LogNum(&l, b);
  }
  LogFlush(&l);
}

static void LogText(const char* text) {
  LogLine l = {{0}, 0};
  LogPut(&l, "ms=");
  LogNum(&l, GetTickCount64() - g_start_ms);
  LogPut(&l, " ");
  LogPut(&l, text);
  LogFlush(&l);
}

static int64_t UnixNow(void) {
  uint64_t ft = 0;
  GetSystemTimeAsFileTime(&ft);
  return (int64_t)(ft / 10000000ull) - 11644473600ll;
}

static void TitleNotify(const char* message) {
  struct pw_title_notify n;
  memset(&n, 0, sizeof(n));
  n.version = PW_TITLE_NOTIFY_VERSION;
  size_t len = CStrLen(message);
  if (len >= sizeof(n.text)) len = sizeof(n.text) - 1;
  memcpy(n.text, message, len);
  n.text[len] = 0;
  NTSTATUS st = NtSetInformationProcess(CURRENT_PROCESS, PW_TITLE_NOTIFY_PROCESS_INFO, &n, sizeof(n));
  LogStep("title_notify status=", (uint64_t)(uint32_t)st, "bytes=", len);
}

/* Offers L3+R3 retry for 15s when supported by the title shell; returns 1 if player accepted. */
static int OfferRetryPrompt(const char* prompt) {
  struct pw_title_invite inv;
  memset(&inv, 0, sizeof(inv));
  inv.version = PW_TITLE_NOTIFY_VERSION;
  inv.timeout_ms = 15000u;
  TitleNotify(prompt);
  if (NtSetInformationProcess(CURRENT_PROCESS, PW_TITLE_INVITE_PROCESS_INFO, &inv, sizeof(inv)) != 0) {
    SleepEx(3500, 0);
    return 0;
  }
  for (int tick = 0; tick < 160; ++tick) {
    uint32_t retlen = 0;
    memset(&inv, 0, sizeof(inv));
    inv.version = PW_TITLE_NOTIFY_VERSION;
    if (NtQueryInformationProcess(CURRENT_PROCESS, PW_TITLE_INVITE_PROCESS_INFO, &inv, sizeof(inv), &retlen) != 0) {
      return 0;
    }
    if (inv.answer == PW_TITLE_INVITE_ACCEPTED) {
      LogText("retry_prompt accepted=1");
      return 1;
    }
    if (inv.answer != PW_TITLE_INVITE_NONE) break;
    SleepEx(100, 0);
  }
  LogText("retry_prompt accepted=0");
  return 0;
}

static int ReadWholeFile(const WCHAR* path, char* buf, size_t cap, size_t* out_size, DWORD* out_err) {
  *out_size = 0;
  *out_err = 0;
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
                         0, 0);
  if (h == INVALID_HANDLE) {
    *out_err = GetLastError();
    return 0;
  }
  DWORD got = 0;
  BOOL ok = ReadFile(h, buf, (DWORD)(cap - 1), &got, 0);
  *out_err = ok ? 0 : GetLastError();
  CloseHandle(h);
  if (!ok) return 0;
  buf[got] = 0;
  *out_size = got;
  return 1;
}

static int WriteAtomicFile(const WCHAR* path, const void* bytes, size_t size) {
  static WCHAR tmp[320];
  size_t n = 0;
  while (path[n] && n + 6 < 320) {
    tmp[n] = path[n];
    ++n;
  }
  if (path[n]) return 0;
  /* Find folder separator to name .session.tmp in the same directory so MoveFileExW is atomic. */
  size_t slash = n;
  while (slash > 0 && tmp[slash - 1] != '\\' && tmp[slash - 1] != '/') --slash;
  const char suffix[] = ".session.tmp";
  if (slash + sizeof(suffix) >= 320) return 0;
  for (size_t i = 0; suffix[i]; ++i) tmp[slash + i] = (WCHAR)suffix[i];
  tmp[slash + sizeof(suffix) - 1] = 0;

  DeleteFileW(tmp);
  /* A new file only: one left behind (by another user, or opened to everyone) never receives a credential. */
  HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, 0, CREATE_NEW, 0, 0);
  if (h == INVALID_HANDLE) {
    LogStep("atomic_write open_err=", GetLastError(), 0, 0);
    return 0;
  }
  DWORD written = 0;
  BOOL ok = size == 0 ? 1 : WriteFile(h, bytes, (DWORD)size, &written, 0);
  ok = ok && (written == (DWORD)size) && FlushFileBuffers(h);
  CloseHandle(h);
  if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
    LogStep("atomic_write rename_err=", GetLastError(), 0, 0);
    DeleteFileW(tmp);
    return 0;
  }
  return 1;
}

/* Performs one HTTPS request via WinHTTP into `resp_buf` (up to `resp_cap - 1` bytes). Returns 1 on transport success
 * and sets `*http_status`. */
static int HttpsRequest(const ElcClientConfig* cfg, const char* host_utf8, const WCHAR* method, const char* path_utf8,
                        const char* extra_headers_utf8, const void* body, size_t body_len, char* resp_buf,
                        size_t resp_cap, size_t* resp_len, DWORD* http_status) {
  static WCHAR ua_w[256], host_w[160], path_w[512], hdr_w[16384];
  char ua_utf8[256];
  *resp_len = 0;
  *http_status = 0;

  size_t uat = 0;
  const char* p1 = "UELauncher/";
  const char* p2 = " Windows/10.0.19041.1.256.64bit";
  while (*p1 && uat + 1 < sizeof(ua_utf8)) ua_utf8[uat++] = *p1++;
  for (size_t i = 0; cfg->egl_version[i] && uat + 1 < sizeof(ua_utf8); ++i) ua_utf8[uat++] = cfg->egl_version[i];
  while (*p2 && uat + 1 < sizeof(ua_utf8)) ua_utf8[uat++] = *p2++;
  ua_utf8[uat] = 0;

  if (!Utf8ToWide(ua_utf8, ua_w, 256) || !Utf8ToWide(host_utf8, host_w, 160) || !Utf8ToWide(path_utf8, path_w, 512)) {
    return 0;
  }

  uint64_t t0 = GetTickCount64();
  HINTERNET session = WinHttpOpen(ua_w, WINHTTP_ACCESS_TYPE_NO_PROXY, 0, 0, 0);
  if (!session) {
    LogStep("winhttp_open err=", GetLastError(), 0, 0);
    return 0;
  }
  WinHttpSetTimeouts(session, 10000, 10000, 15000, 20000);

  HINTERNET conn = WinHttpConnect(session, host_w, 443, 0);
  HINTERNET req = conn ? WinHttpOpenRequest(conn, method, path_w, 0, 0, 0, WINHTTP_FLAG_SECURE) : 0;
  int ok = 0;
  if (!req) {
    LogStep("winhttp_req err=", GetLastError(), 0, 0);
    goto out;
  }

  if (extra_headers_utf8 && extra_headers_utf8[0]) {
    if (!Utf8ToWide(extra_headers_utf8, hdr_w, 16384)) goto out;
    if (!WinHttpAddRequestHeaders(req, hdr_w, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
      ElcWipe(hdr_w, sizeof(hdr_w));
      goto out;
    }
    ElcWipe(hdr_w, sizeof(hdr_w));
  }

  if (!WinHttpSendRequest(req, 0, 0, (void*)body, (DWORD)body_len, (DWORD)body_len, 0) ||
      !WinHttpReceiveResponse(req, 0)) {
    LogStep("winhttp_send err=", GetLastError(), "ms=", GetTickCount64() - t0);
    goto out;
  }

  DWORD status = 0, status_sz = sizeof(status);
  if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &status, &status_sz, 0)) {
    goto out;
  }
  *http_status = status;

  size_t total = 0;
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail)) goto out;
    if (avail == 0) break;
    if (total + avail >= resp_cap) goto out;
    DWORD got = 0;
    if (!WinHttpReadData(req, resp_buf + total, avail, &got)) goto out;
    if (got == 0) break;
    total += got;
  }
  resp_buf[total] = 0;
  *resp_len = total;
  ok = 1;
  LogStep("winhttp_done status=", status, "ms=", GetTickCount64() - t0);

out:
  if (req) WinHttpCloseHandle(req);
  if (conn) WinHttpCloseHandle(conn);
  WinHttpCloseHandle(session);
  return ok;
}

static int SpawnChainedGame(const ElcLaunchConfig* cfg, const char* cmdline_utf8) {
  static WCHAR exe_w[320], cwd_w[320], cmd_w[2048];
  if (!Utf8ToWide(cfg->executable, exe_w, 320) || !Utf8ToWide(cmdline_utf8, cmd_w, 2048)) {
    LogText("spawn widen_failed=1");
    return 0;
  }
  const WCHAR* cwd_ptr = 0;
  if (cfg->working_directory[0]) {
    if (!Utf8ToWide(cfg->working_directory, cwd_w, 320)) {
      ElcWipe(cmd_w, sizeof(cmd_w));
      return 0;
    }
    cwd_ptr = cwd_w;
  }

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);

  BOOL ok = CreateProcessW(exe_w, cmd_w, 0, 0, 0, 0, 0, cwd_ptr, &si, &pi);
  DWORD err = ok ? 0 : GetLastError();
  ElcWipe(cmd_w, sizeof(cmd_w));
  if (ok) {
    if (pi.hThread) CloseHandle(pi.hThread);
    if (pi.hProcess) CloseHandle(pi.hProcess);
    LogText("spawn queued=1");
    return 1;
  }
  LogStep("spawn failed err=", err, 0, 0);
  return 0;
}

static ElcLaunchConfig g_cfg;
static ElcClientConfig g_client;
static ElcSession g_session;
static ElcRefreshAnswer g_refresh;
/* Large enough for the Windows asset list of an account with a few thousand items (about 350 bytes each). */
static char g_io_buf[2 * 1024 * 1024];
static char g_hdr_buf[16384];
static char g_form_buf[16384];
static char g_cmd_buf[ELC_MAX_CMDLINE];

/* An offline-capable game starts without Epic's arguments whenever its sign-in can't be used, with `notice` (if any)
 * saying why; other games show `notice` and start nothing. Exits either way. */
static void StartOfflineOrExit(const char* mode, const char* offline_notice, const char* notice) {
  if (g_cfg.can_run_offline && !g_cfg.ownership_token) {
    LogText(mode);
    if (offline_notice) TitleNotify(offline_notice);
    if (ElcFormatOfflineCommandLine(&g_cfg, g_cmd_buf, sizeof(g_cmd_buf))) SpawnChainedGame(&g_cfg, g_cmd_buf);
  } else {
    TitleNotify(notice);
  }
  if (g_log != INVALID_HANDLE) CloseHandle(g_log);
  ExitProcess(0);
}

void Entry(void) {
  g_start_ms = GetTickCount64();
  CreateDirectoryW(L"C:\\playden", 0);
  g_log = CreateFileW(L"C:\\playden\\epic-launch.log", GENERIC_WRITE, FILE_SHARE_READ, 0, CREATE_ALWAYS, 0, 0);
  LogText("epic-launch start");

  /* Clean up any previous ownership token (and the temporary file a cut-short write leaves) before anything else. */
  DeleteFileW(L"C:\\playden\\epic.ovt");
  DeleteFileW(L"C:\\playden\\.session.tmp");

  size_t n = 0;
  DWORD io_err = 0;
  if (!ReadWholeFile(L"C:\\playden\\epic-launch.txt", g_io_buf, 16384, &n, &io_err) ||
      !ElcParseLaunchConfig(g_io_buf, n, &g_cfg)) {
    LogStep("config invalid err=", io_err, 0, 0);
    TitleNotify("This game's Epic launch settings are missing. Open Playden and repair or reinstall it.");
    if (g_log != INVALID_HANDLE) CloseHandle(g_log);
    ExitProcess(1);
  }

  if (!g_cfg.executable[0]) {
    static WCHAR mod_w[320];
    static char mod_utf8[ELC_MAX_PATH];
    DWORD mlen = GetModuleFileNameW(0, mod_w, 320);
    if (mlen == 0 || mlen >= 320 || !WideToUtf8(mod_w, mod_utf8, sizeof(mod_utf8)) ||
        !ElcResolveRelativePaths(&g_cfg, mod_utf8)) {
      LogText("module_path resolve_failed=1");
      TitleNotify("This game's folder could not be resolved. Open Playden and check its storage drive.");
      if (g_log != INVALID_HANDLE) CloseHandle(g_log);
      ExitProcess(1);
    }
  }

  ElcDefaultClientConfig(&g_client);
  if (g_cfg.config_path[0]) {
    static WCHAR cfg_w[320];
    if (Utf8ToWide(g_cfg.config_path, cfg_w, 320) &&
        ReadWholeFile(cfg_w, g_io_buf, 16384, &n, &io_err)) {
      int merged = ElcMergeClientConfigJson(g_io_buf, n, &g_client);
      ElcWipe(g_io_buf, 16384);
      LogStep("remote_config merged=", (uint64_t)merged, 0, 0);
    }
  }

  static WCHAR session_w[320];
  if (!Utf8ToWide(g_cfg.session_path, session_w, 320)) {
    LogText("session_path widen_failed=1");
    ExitProcess(1);
  }

retry_launch:
  if (!ReadWholeFile(session_w, g_io_buf, 16384, &n, &io_err)) {
    LogStep("session_read missing err=", io_err, 0, 0);
    /* Signed out (no file) or unreadable: an offline-capable game starts quietly. */
    StartOfflineOrExit("mode=offline_signed_out", 0,
                       "Sign in to Epic in Playden (Settings > Accounts > Epic) and turn on Stay signed in.");
  }

  int parsed_sess = ElcParseSession(g_io_buf, n, &g_session);
  ElcWipe(g_io_buf, 16384);
  if (!parsed_sess || !g_session.kept) {
    LogStep("session_parse valid=", (uint64_t)parsed_sess, "kept=", (uint64_t)g_session.kept);
    ElcWipeSession(&g_session);
    /* Not kept for Home starts, or damaged: an offline-capable game still starts. */
    StartOfflineOrExit(parsed_sess ? "mode=offline_unkept" : "mode=offline_unreadable_session", 0,
                       "Sign in to Epic in Playden (Settings > Accounts > Epic) and turn on Stay signed in.");
  }

  /* Refresh the launcher session (if a race happened, re-read the shared file once and retry). */
  DWORD status = 0;
  int http_ok = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    size_t hlen = ElcBuildBasicAuthHeader(g_client.launcher_id, g_client.launcher_secret, g_hdr_buf, sizeof(g_hdr_buf));
    const char ct[] = "Content-Type: application/x-www-form-urlencoded\r\n";
    for (size_t i = 0; ct[i] && hlen + 1 < sizeof(g_hdr_buf); ++i) g_hdr_buf[hlen++] = ct[i];
    g_hdr_buf[hlen] = 0;

    size_t flen = ElcBuildRefreshForm(g_session.refresh_token, g_form_buf, sizeof(g_form_buf));
    http_ok = HttpsRequest(&g_client, g_client.account_host, L"POST", "/account/api/oauth/token", g_hdr_buf, g_form_buf,
                           flen, g_io_buf, 65536, &n, &status);
    ElcWipe(g_hdr_buf, sizeof(g_hdr_buf));
    ElcWipe(g_form_buf, sizeof(g_form_buf));

    if (http_ok && status == 200) break;
    if (http_ok && (status == 400 || status == 401) && attempt == 0) {
      static ElcSession latest;
      size_t ln = 0;
      if (ReadWholeFile(session_w, g_form_buf, sizeof(g_form_buf), &ln, &io_err) &&
          ElcParseSession(g_form_buf, ln, &latest)) {
        ElcWipe(g_form_buf, sizeof(g_form_buf));
        if (!CStrEq(latest.refresh_token, g_session.refresh_token)) {
          g_session = latest;
          ElcWipeSession(&latest);
          LogText("refresh_race_retry=1");
          continue;
        }
        ElcWipeSession(&latest);
      }
      ElcWipe(g_form_buf, sizeof(g_form_buf));
    }
    break;
  }

  if (!http_ok || status == 429 || status >= 500) {
    ElcWipe(g_io_buf, 65536);
    ElcWipeSession(&g_session);
    if (g_cfg.ownership_token) {
      if (OfferRetryPrompt("Epic needs to be online to start this game. Press L3 + R3 within 15s to retry.")) {
        goto retry_launch;
      }
    } else if (g_cfg.can_run_offline) {
      LogText("mode=offline_outage");
      TitleNotify("Epic can't be reached. Starting offline.");
      if (ElcFormatOfflineCommandLine(&g_cfg, g_cmd_buf, sizeof(g_cmd_buf))) {
        SpawnChainedGame(&g_cfg, g_cmd_buf);
      }
    } else if (OfferRetryPrompt("Can't reach Epic. Press L3 + R3 within 15s to retry, or wait to exit.")) {
      goto retry_launch;
    }
    if (g_log != INVALID_HANDLE) CloseHandle(g_log);
    ExitProcess(0);
  }

  ElcParseRefreshJson(g_io_buf, n, &g_refresh);
  ElcWipe(g_io_buf, 65536);

  if (status != 200 || !g_refresh.ok) {
    int corrective = g_refresh.corrective_action;
    ElcWipeRefresh(&g_refresh);
    ElcWipeSession(&g_session);
    if (corrective) {
      StartOfflineOrExit("mode=offline_terms",
                         "Open Playden (Settings > Accounts > Epic) to accept Epic's updated terms. Starting offline.",
                         "Open Playden (Settings > Accounts > Epic) to accept Epic's updated terms.");
    } else if (status >= 400 && status < 500) {
      DeleteFileW(session_w);
      StartOfflineOrExit("mode=offline_rejected",
                         "Your Epic sign-in expired. Starting offline. Sign in again in Playden (Settings > Accounts > Epic).",
                         "Your Epic sign-in expired. Sign in again in Playden (Settings > Accounts > Epic).");
    }
    StartOfflineOrExit("mode=offline_signin_failed", "Epic sign-in failed. Starting offline.",
                       "Epic sign-in failed. Try again from Playden.");
  }

  /* Persist rotated refresh token atomically back to the shared session file. */
  {
    uint64_t next_gen =
        CStrEq(g_session.account_id, g_refresh.account_id) ? g_session.generation : (g_session.generation + 1u);
    /* Epic may leave displayName out of a refresh: the same account keeps its stored name. */
    static char stored_name[ELC_MAX_NAME];
    const int same_account = CStrEq(g_session.account_id, g_refresh.account_id);
    size_t i = 0;
    for (i = 0; i + 1 < sizeof(stored_name) && g_session.display_name[i]; ++i) stored_name[i] = g_session.display_name[i];
    stored_name[i] = 0;
    ElcWipeSession(&g_session);
    for (i = 0; g_refresh.account_id[i]; ++i) g_session.account_id[i] = g_refresh.account_id[i];
    const char* name = g_refresh.display_name[0] ? g_refresh.display_name : (same_account ? stored_name : "");
    for (i = 0; name[i]; ++i) g_session.display_name[i] = name[i];
    ElcWipe(stored_name, sizeof(stored_name));
    for (i = 0; g_refresh.refresh_token[i]; ++i) g_session.refresh_token[i] = g_refresh.refresh_token[i];
    g_session.refresh_expires_at = UnixNow() + (int64_t)g_refresh.refresh_expires;
    g_session.generation = next_gen;
    g_session.kept = 1;

    size_t rendered = ElcRenderSession(&g_session, g_form_buf, sizeof(g_form_buf));
    int saved = rendered > 0 && WriteAtomicFile(session_w, g_form_buf, rendered);
    ElcWipe(g_form_buf, sizeof(g_form_buf));
    LogStep("session_save ok=", (uint64_t)saved, 0, 0);
    /* Epic just replaced the sign-in that is saved; without the new one Playden asks to sign in again next time. */
    if (!saved) TitleNotify("Playden couldn't save your Epic sign-in. If Playden asks you to sign in to Epic, sign in again.");
  }

  /* Account B ownership & selected DLC check when the active Epic account differs from the installing account. */
  if (g_cfg.installed_account_id[0] && !CStrEq(g_session.account_id, g_cfg.installed_account_id)) {
    size_t ha = 0;
    const char bp[] = "Authorization: bearer ";
    for (size_t i = 0; bp[i]; ++i) g_hdr_buf[ha++] = bp[i];
    for (size_t i = 0; g_refresh.access_token[i] && ha + 4 < sizeof(g_hdr_buf); ++i) {
      g_hdr_buf[ha++] = g_refresh.access_token[i];
    }
    g_hdr_buf[ha++] = '\r';
    g_hdr_buf[ha++] = '\n';
    g_hdr_buf[ha] = 0;

    int asset_ok = HttpsRequest(&g_client, g_client.launcher_host, L"GET",
                                "/launcher/api/public/assets/Windows?label=Live", g_hdr_buf, 0, 0, g_io_buf,
                                sizeof(g_io_buf), &n, &status);
    ElcWipe(g_hdr_buf, sizeof(g_hdr_buf));
    if (!asset_ok || status != 200) {
      ElcWipe(g_io_buf, sizeof(g_io_buf));
      ElcWipeRefresh(&g_refresh);
      ElcWipeSession(&g_session);
      TitleNotify("Can't verify Epic game ownership right now. Check your connection and try again.");
      if (g_log != INVALID_HANDLE) CloseHandle(g_log);
      ExitProcess(0);
    }
    if (!ElcAssetsContainCatalogId(g_io_buf, n, g_cfg.catalog_item_id)) {
      ElcWipe(g_io_buf, sizeof(g_io_buf));
      ElcWipeRefresh(&g_refresh);
      ElcWipeSession(&g_session);
      TitleNotify("This game belongs to another Epic account. Sign in with the account that owns it in Playden.");
      if (g_log != INVALID_HANDLE) CloseHandle(g_log);
      ExitProcess(0);
    }
    for (size_t d = 0; d < g_cfg.selected_dlc_count; ++d) {
      if (!ElcAssetsContainCatalogId(g_io_buf, n, g_cfg.selected_dlc[d])) {
        ElcWipe(g_io_buf, sizeof(g_io_buf));
        ElcWipeRefresh(&g_refresh);
        ElcWipeSession(&g_session);
        TitleNotify("Your Epic account doesn't own all installed DLC. Open Manage DLC in Playden to update it.");
        if (g_log != INVALID_HANDLE) CloseHandle(g_log);
        ExitProcess(0);
      }
    }
    ElcWipe(g_io_buf, sizeof(g_io_buf));
    LogText("account_switch_entitlements ok=1");
  }

  /* Request single-use exchange code. */
  char exchange_code[256] = {0};
  {
    size_t ha = 0;
    const char bp[] = "Authorization: bearer ";
    for (size_t i = 0; bp[i]; ++i) g_hdr_buf[ha++] = bp[i];
    for (size_t i = 0; g_refresh.access_token[i] && ha + 4 < sizeof(g_hdr_buf); ++i) {
      g_hdr_buf[ha++] = g_refresh.access_token[i];
    }
    g_hdr_buf[ha++] = '\r';
    g_hdr_buf[ha++] = '\n';
    g_hdr_buf[ha] = 0;

    int ex_ok = HttpsRequest(&g_client, g_client.account_host, L"GET", "/account/api/oauth/exchange", g_hdr_buf, 0, 0,
                             g_io_buf, 65536, &n, &status);
    ElcWipe(g_hdr_buf, sizeof(g_hdr_buf));
    int parsed_ex = ex_ok && status == 200 && ElcParseExchangeJson(g_io_buf, n, exchange_code, sizeof(exchange_code));
    ElcWipe(g_io_buf, 65536);
    if (!parsed_ex) {
      ElcWipeRefresh(&g_refresh);
      ElcWipeSession(&g_session);
      if (g_cfg.can_run_offline && !g_cfg.ownership_token) {
        TitleNotify("Epic exchange failed. Starting offline.");
        if (ElcFormatOfflineCommandLine(&g_cfg, g_cmd_buf, sizeof(g_cmd_buf))) SpawnChainedGame(&g_cfg, g_cmd_buf);
      } else {
        TitleNotify("Epic couldn't issue a launch code. Try again in a moment.");
      }
      if (g_log != INVALID_HANDLE) CloseHandle(g_log);
      ExitProcess(0);
    }
  }

  /* Phase 6: request .ovt ownership token when required. */
  const char* ovt_win_path = 0;
  if (g_cfg.ownership_token) {
    char ovt_path_api[256];
    size_t pa = 0;
    const char pfx[] = "/ecommerceintegration/api/public/platforms/EPIC/identities/";
    const char sfx[] = "/ownershipToken";
    for (size_t i = 0; pfx[i]; ++i) ovt_path_api[pa++] = pfx[i];
    for (size_t i = 0; g_session.account_id[i]; ++i) ovt_path_api[pa++] = g_session.account_id[i];
    for (size_t i = 0; sfx[i]; ++i) ovt_path_api[pa++] = sfx[i];
    ovt_path_api[pa] = 0;

    size_t fa = 0;
    const char fpfx[] = "nsCatalogItemId=";
    for (size_t i = 0; fpfx[i]; ++i) g_form_buf[fa++] = fpfx[i];
    for (size_t i = 0; g_cfg.namespace_id[i]; ++i) g_form_buf[fa++] = g_cfg.namespace_id[i];
    g_form_buf[fa++] = '%';
    g_form_buf[fa++] = '3';
    g_form_buf[fa++] = 'A';
    for (size_t i = 0; g_cfg.catalog_item_id[i]; ++i) g_form_buf[fa++] = g_cfg.catalog_item_id[i];
    g_form_buf[fa] = 0;

    size_t ha = 0;
    const char bp[] = "Content-Type: application/x-www-form-urlencoded\r\nAuthorization: bearer ";
    for (size_t i = 0; bp[i]; ++i) g_hdr_buf[ha++] = bp[i];
    for (size_t i = 0; g_refresh.access_token[i] && ha + 4 < sizeof(g_hdr_buf); ++i) {
      g_hdr_buf[ha++] = g_refresh.access_token[i];
    }
    g_hdr_buf[ha++] = '\r';
    g_hdr_buf[ha++] = '\n';
    g_hdr_buf[ha] = 0;

    int ovt_ok = HttpsRequest(&g_client, g_client.ecommerce_host, L"POST", ovt_path_api, g_hdr_buf, g_form_buf, fa,
                              g_io_buf, 262144, &n, &status);
    ElcWipe(g_hdr_buf, sizeof(g_hdr_buf));
    ElcWipe(g_form_buf, sizeof(g_form_buf));
    const int fetched = ovt_ok && status == 200 && n > 0;
    if (!fetched || !WriteAtomicFile(L"C:\\playden\\epic.ovt", g_io_buf, n)) {
      /* The status and size only: the body is the token, or Epic's error naming the account. HttpsRequest sets the
       * status before it reads the body, so a read that failed still shows what Epic answered. */
      LogStep(fetched ? "ovt_write_failed bytes=" : "ovt_failed status=", fetched ? n : status, "ok=", ovt_ok);
      ElcWipe(g_io_buf, 262144);
      ElcWipe(exchange_code, sizeof(exchange_code));
      ElcWipeRefresh(&g_refresh);
      ElcWipeSession(&g_session);
      TitleNotify(fetched ? "Playden couldn't save this game's Epic ownership token. Try again in a moment."
                          : "Epic needs to be online to start this game.");
      if (g_log != INVALID_HANDLE) CloseHandle(g_log);
      ExitProcess(0);
    }
    ElcWipe(g_io_buf, 262144);
    ovt_win_path = "C:\\playden\\epic.ovt";
    LogStep("ovt_written bytes=", n, 0, 0);
  }

  size_t cmd_len = ElcFormatOnlineCommandLine(&g_cfg, &g_session, exchange_code, ovt_win_path, g_cmd_buf,
                                              sizeof(g_cmd_buf));
  ElcWipe(exchange_code, sizeof(exchange_code));
  ElcWipeRefresh(&g_refresh);
  ElcWipeSession(&g_session);
  ElcWipe(&g_client, sizeof(g_client));

  if (cmd_len == 0) {
    if (ovt_win_path) DeleteFileW(L"C:\\playden\\epic.ovt");
    LogText("cmdline_format failed=1");
    TitleNotify("This game's launch arguments are too long.");
    if (g_log != INVALID_HANDLE) CloseHandle(g_log);
    ExitProcess(1);
  }

  const int spawned = SpawnChainedGame(&g_cfg, g_cmd_buf);
  ElcWipe(g_cmd_buf, sizeof(g_cmd_buf));
  /* No game will read the token: it goes now rather than waiting for Playden's next start. */
  if (!spawned && ovt_win_path) DeleteFileW(L"C:\\playden\\epic.ovt");
  LogText("epic-launch exit");
  if (g_log != INVALID_HANDLE) CloseHandle(g_log);
  ExitProcess(0);
}
