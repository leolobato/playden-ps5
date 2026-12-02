/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Playden's 32-bit Steam CEG host: steam-ceg.exe for the folder that holds Valve's Steam client files.
 *
 * Used in place of 64-bit steam.exe for games whose executables carry Steam CEG DRM (STEAM_DRM_IPC). Valve's
 * bin\SteamService.dll is 32-bit (PE32) and runs the dynamic CEG collector module that Valve's DRMS server requires
 * before returning the completed per-account executable. Running 32-bit steamclient.dll and bin\SteamService.dll
 * in-process lets Playden complete CEG binaries directly on the console, then answer the game's STEAM_DRM_IPC
 * startup handshake from the same Wine server ([helper]).
 *
 * Files, all in the game's bottle:
 *   C:\playden\online-session.txt       read once, then deleted unless it says keep=1 (runtime/online_session.h); with
 *                                       chain=1 left to the program the launcher starts, as host.c does
 *   C:\playden\online-session.next.txt  that program's session; its host takes it and deletes it
 *   C:\playden\online-session.next.alive  "alive=<Unix seconds>" while the file above is held (core/shc.h)
 *   C:\playden\steam-host.ready         written when the game may start: "ok", or "failed <reason>"
 *   C:\playden\steam-host.log           what happened; never a token
 *   C:\playden\steam-host.ready.notify  when present (Logging = Verbose): one line per step
 *   C:\playden\steam-host.no-sign-in    test switch: client loads and ready is written without signing in
 *
 * No C runtime: kernel32 and advapi32 only (kernel32_x86.def, advapi32_x86.def). */

#include <stddef.h>
#include <stdint.h>

#include "shc.h"

#define kClientDll L"steamclient.dll"
#define kServiceDll L"bin\\SteamService.dll"

/* ---- Win32 ------------------------------------------------------------------------------------- */

typedef int BOOL;
typedef unsigned long DWORD;
typedef void* HANDLE;
typedef uint16_t WCHAR;
#define WINAPI __stdcall
#define IMPORT __declspec(dllimport)

typedef struct {
  void* debug_info;
  long lock_count;
  long recursion_count;
  HANDLE owning_thread;
  HANDLE lock_semaphore;
  uintptr_t spin_count;
} CRITICAL_SECTION;

IMPORT BOOL WINAPI CloseHandle(HANDLE);
IMPORT HANDLE WINAPI CreateEventW(void*, BOOL, BOOL, const WCHAR*);
IMPORT HANDLE WINAPI CreateFileW(const WCHAR*, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
IMPORT HANDLE WINAPI CreateSemaphoreW(void*, long, long, const WCHAR*);
IMPORT HANDLE WINAPI CreateThread(void*, size_t, DWORD (WINAPI*)(void*), void*, DWORD, DWORD*);
IMPORT BOOL WINAPI DeleteFileW(const WCHAR*);
IMPORT void WINAPI EnterCriticalSection(CRITICAL_SECTION*);
IMPORT void WINAPI ExitProcess(unsigned);
IMPORT DWORD WINAPI GetCurrentProcessId(void);
IMPORT DWORD WINAPI GetLastError(void);
IMPORT DWORD WINAPI GetModuleFileNameW(HANDLE, WCHAR*, DWORD);
IMPORT HANDLE WINAPI GetModuleHandleW(const WCHAR*);
IMPORT void* WINAPI GetProcAddress(HANDLE, const char*);
IMPORT void WINAPI GetSystemTimeAsFileTime(uint64_t*);
IMPORT uint64_t WINAPI GetTickCount64(void);
IMPORT void WINAPI InitializeCriticalSection(CRITICAL_SECTION*);
IMPORT void WINAPI LeaveCriticalSection(CRITICAL_SECTION*);
IMPORT HANDLE WINAPI LoadLibraryW(const WCHAR*);
IMPORT BOOL WINAPI MoveFileExW(const WCHAR*, const WCHAR*, DWORD);
IMPORT HANDLE WINAPI OpenEventW(DWORD, BOOL, const WCHAR*);
IMPORT BOOL WINAPI ReadFile(HANDLE, void*, DWORD, DWORD*, void*);
IMPORT BOOL WINAPI ReleaseSemaphore(HANDLE, long, long*);
IMPORT BOOL WINAPI SetCurrentDirectoryW(const WCHAR*);
IMPORT BOOL WINAPI SetDllDirectoryW(const WCHAR*);
IMPORT BOOL WINAPI SetEnvironmentVariableW(const WCHAR*, const WCHAR*);
IMPORT BOOL WINAPI SetEvent(HANDLE);
IMPORT void WINAPI SetLastError(DWORD);
IMPORT DWORD WINAPI SleepEx(DWORD, BOOL);
IMPORT void* WINAPI VirtualAlloc(void*, size_t, DWORD, DWORD);
IMPORT BOOL WINAPI VirtualProtect(void*, size_t, DWORD, DWORD*);
IMPORT DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
IMPORT BOOL WINAPI WriteFile(HANDLE, const void*, DWORD, DWORD*, void*);

IMPORT long WINAPI RegCloseKey(HANDLE);
IMPORT long WINAPI RegCreateKeyExW(HANDLE, const WCHAR*, DWORD, WCHAR*, DWORD, DWORD, void*, HANDLE*, DWORD*);
IMPORT long WINAPI RegOpenKeyExW(HANDLE, const WCHAR*, DWORD, DWORD, HANDLE*);
IMPORT long WINAPI RegQueryValueExW(HANDLE, const WCHAR*, DWORD*, DWORD*, void*, DWORD*);
IMPORT long WINAPI RegSetValueExW(HANDLE, const WCHAR*, DWORD, DWORD, const void*, DWORD);

#define GENERIC_READ 0x80000000ul
#define GENERIC_WRITE 0x40000000ul
#define FILE_SHARE_READ 1ul
#define FILE_SHARE_WRITE 2ul
#define FILE_SHARE_DELETE 4ul
#define FILE_APPEND_DATA 4ul
#define CREATE_ALWAYS 2ul
#define OPEN_EXISTING 3ul
#define INVALID_HANDLE ((HANDLE)(intptr_t)-1)
#define MOVEFILE_REPLACE_EXISTING 1ul
#define HKEY_CURRENT_USER ((HANDLE)(uintptr_t)0x80000001u)
#define HKEY_LOCAL_MACHINE ((HANDLE)(uintptr_t)0x80000002u)
#define KEY_READ 0x20019ul
#define KEY_SET_VALUE 2ul
#define KEY_WOW64_64KEY 0x0100ul
#define REG_SZ 1ul
#define REG_DWORD 4ul

void* memcpy(void* dst, const void* src, size_t n) {
  uint8_t* d = dst;
  const uint8_t* s = src;
  while (n--) *d++ = *s++;
  return dst;
}
void* memset(void* dst, int value, size_t n) {
  volatile uint8_t* d = dst; /* volatile: wiping a token must not be optimised away */
  while (n--) *d++ = (uint8_t)value;
  return dst;
}
int _fltused = 0;

/* ---- Text and logging -------------------------------------------------------------------------- */

static HANDLE g_log = INVALID_HANDLE;
static uint64_t g_started;
static WCHAR g_dir[520];
static ShcSession g_session;

static size_t Length(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}
static size_t WideLength(const WCHAR* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}
static int Join(WCHAR* out, size_t cap, const WCHAR* a, const WCHAR* b) {
  const size_t an = WideLength(a), bn = WideLength(b);
  if (an + bn + 1 > cap) return 0;
  memcpy(out, a, an * sizeof(WCHAR));
  memcpy(out + an, b, (bn + 1) * sizeof(WCHAR));
  return 1;
}
static void Widen(WCHAR* out, size_t cap, const char* s) {
  size_t i = 0;
  for (; s[i] && i + 1 < cap; ++i) out[i] = (WCHAR)(uint8_t)s[i];
  out[i] = 0;
}
static int EqualText(const char* a, const char* b) {
  size_t i = 0;
  for (; a[i] && b[i]; ++i)
    if (a[i] != b[i]) return 0;
  return a[i] == b[i];
}
static int WideEqI(const WCHAR* a, const WCHAR* b) {
  if (!a || !b) return 0;
  for (size_t i = 0;; ++i) {
    WCHAR ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (WCHAR)(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = (WCHAR)(cb + 32);
    if (ca != cb) return 0;
    if (!ca) return 1;
  }
}

typedef struct {
  char text[512];
  size_t n;
} Line;
static void Put(Line* l, const char* s) {
  while (*s && l->n + 2 < sizeof l->text) l->text[l->n++] = *s++;
}
static void PutWide(Line* l, const WCHAR* s) {
  for (size_t i = 0; s[i] && l->n + 2 < sizeof l->text; ++i)
    l->text[l->n++] = (s[i] >= 32 && s[i] < 127) ? (char)s[i] : '?';
}
static void PutNumber(Line* l, uint64_t v) {
  char d[24];
  int n = 0;
  do d[n++] = (char)('0' + (unsigned)(v % 10)), v /= 10;
  while (v);
  while (n && l->n + 2 < sizeof l->text) l->text[l->n++] = d[--n];
}
static void Emit(Line* l) {
  DWORD written = 0;
  l->text[l->n++] = '\n';
  if (g_log != INVALID_HANDLE) WriteFile(g_log, l->text, (DWORD)l->n, &written, 0);
  l->n = 0;
}
static void Log(const char* s) {
  Line l = {{0}, 0};
  Put(&l, s);
  Emit(&l);
}
static void LogValue(const char* s, uint64_t v) {
  Line l = {{0}, 0};
  Put(&l, s);
  PutNumber(&l, v);
  Emit(&l);
}

static void Step(const char* text) {
  HANDLE file = CreateFileW(L"C:\\playden\\steam-host.ready.notify", FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
  if (file != INVALID_HANDLE) {
    DWORD written = 0;
    WriteFile(file, text, (DWORD)Length(text), &written, 0);
    WriteFile(file, "\n", 1, &written, 0);
    CloseHandle(file);
  }
}

static void Ready(const char* status) {
  static int done;
  DWORD written = 0;
  HANDLE file;
  if (done) return;
  done = 1;
  file = CreateFileW(L"C:\\playden\\steam-host.ready.tmp", GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
  if (file != INVALID_HANDLE) {
    WriteFile(file, status, (DWORD)Length(status), &written, 0);
    WriteFile(file, "\n", 1, &written, 0);
    CloseHandle(file);
    MoveFileExW(L"C:\\playden\\steam-host.ready.tmp", L"C:\\playden\\steam-host.ready", MOVEFILE_REPLACE_EXISTING);
  }
  {
    Line l = {{0}, 0};
    Put(&l, "ready: ");
    Put(&l, status);
    Put(&l, " at ms=");
    PutNumber(&l, GetTickCount64() - g_started);
    Emit(&l);
  }
}

static void DropNextSession(void);

static void Fail(const char* reason) {
  Line l = {{0}, 0};
  ShcWipeSession(&g_session);
  DropNextSession();
  Put(&l, "failed ");
  Put(&l, reason);
  l.text[l.n] = 0;
  Log(l.text);
  Step(l.text);
  Ready(l.text);
  ExitProcess(0);
}

/* ---- Session & SHA-256 verification ------------------------------------------------------------ */

/* The session Playden hands over, and the one a launcher's host leaves to the program the launcher starts: the same
 * steps as host.c (core/shc.h ShcSessionAfterRead). */
#define kHandoffPath L"C:\\playden\\online-session.txt"
#define kNextPath L"C:\\playden\\online-session.next.txt"
#define kAlivePath L"C:\\playden\\online-session.next.alive"
#define kAliveTemporaryPath L"C:\\playden\\online-session.next.alive.tmp"

static int g_passing_on;
static uint64_t g_alive_due;

static int64_t UnixNow(void) {
  uint64_t ticks = 0; /* FILETIME: 100 ns since 1601 */
  GetSystemTimeAsFileTime(&ticks);
  return ShcFileTimeToUnix(ticks);
}

static int WriteAlive(void) {
  char text[40];
  DWORD written = 0;
  const size_t n = ShcAliveStamp(UnixNow(), text, sizeof text);
  HANDLE file;
  int ok;
  if (!n) return 0;
  file = CreateFileW(kAliveTemporaryPath, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
  if (file == INVALID_HANDLE) return 0;
  ok = WriteFile(file, text, (DWORD)n, &written, 0) && written == n;
  CloseHandle(file);
  ok = ok && MoveFileExW(kAliveTemporaryPath, kAlivePath, MOVEFILE_REPLACE_EXISTING);
  if (!ok) DeleteFileW(kAliveTemporaryPath);
  return ok;
}

static void DropNextSession(void) {
  g_passing_on = 0;
  DeleteFileW(kNextPath);
  DeleteFileW(kAlivePath);
  DeleteFileW(kAliveTemporaryPath);
}

static void KeepAlive(void) {
  const uint64_t now = GetTickCount64();
  if (!g_passing_on || now < g_alive_due) return;
  g_alive_due = now + SHC_NEXT_STAMP_SECONDS * 1000u;
  if (!WriteAlive()) LogValue("session: the next program's stamp was NOT written, error=", GetLastError());
}

static HANDLE OpenNextSession(void) {
  static char stamp[64];
  DWORD read = 0;
  int64_t gap = -1;
  int fresh = 0;
  HANDLE file = CreateFileW(kNextPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
  HANDLE alive;
  if (file == INVALID_HANDLE) {
    DeleteFileW(kAlivePath);
    return INVALID_HANDLE;
  }
  alive = CreateFileW(kAlivePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
  if (alive != INVALID_HANDLE) {
    if (!ReadFile(alive, stamp, sizeof stamp - 1, &read, 0)) read = 0;
    CloseHandle(alive);
    fresh = ShcAliveFresh(stamp, read, UnixNow(), &gap);
  }
  {
    Line l = {{0}, 0};
    Put(&l, fresh ? "session: taken from the launcher's host, its stamp is seconds old: "
                  : "session: a launcher's left one removed, not for this start; its stamp is seconds old: ");
    if (gap < 0) Put(&l, "none");
    else if (gap > 1000000) Put(&l, "many");
    else PutNumber(&l, (uint64_t)gap);
    Emit(&l);
  }
  if (!fresh) {
    CloseHandle(file);
    DropNextSession();
    return INVALID_HANDLE;
  }
  return file;
}

static int ReadSession(void) {
  static char text[8192];
  DWORD read = 0;
  int ok, after, taken_over = 0;
  HANDLE file = CreateFileW(kHandoffPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
  if (file == INVALID_HANDLE) {
    file = OpenNextSession();
    taken_over = file != INVALID_HANDLE;
  }
  if (file == INVALID_HANDLE) return 0;
  if (!ReadFile(file, text, sizeof text - 1, &read, 0)) read = 0;
  CloseHandle(file);
  ok = ShcParseSession(text, read, &g_session);
  after = ShcSessionAfterRead(&g_session, taken_over);
  if (!ok && after == SHC_SESSION_PASS_ON) after = SHC_SESSION_DELETE;
  memset(text, 0, sizeof text);
  if (taken_over) {
    if (!DeleteFileW(kNextPath)) LogValue("session: the next program's file was NOT deleted, error=", GetLastError());
    else Log("session: taken from the launcher's host, file deleted");
    DropNextSession();
  } else if (after == SHC_SESSION_PASS_ON) {
    /* As host.c: the file leaves Playden's name before the stamp is written. */
    DeleteFileW(kAlivePath);
    if (MoveFileExW(kHandoffPath, kNextPath, MOVEFILE_REPLACE_EXISTING) && WriteAlive()) {
      g_passing_on = 1;
      g_alive_due = GetTickCount64() + SHC_NEXT_STAMP_SECONDS * 1000u;
      Log("session: read, held for the program the launcher starts");
    } else {
      LogValue("session: could not hold it for the program the launcher starts, error=", GetLastError());
      DeleteFileW(kHandoffPath);
      DropNextSession();
    }
  } else {
    if (after == SHC_SESSION_DELETE) DeleteFileW(kHandoffPath);
    DropNextSession();
  }
  return ok;
}

/* Verifies path against expected SHA-256 and returns the FILE_SHARE_READ-only handle in *keep_open so the file
 * cannot be opened for write while LoadLibraryW maps it. Caller closes *keep_open after LoadLibraryW. */
static int FileMatchesSha256(const WCHAR* path, const char* expected, HANDLE* keep_open) {
  static uint8_t buffer[16384];
  ShcSha256 sha;
  uint8_t raw[32];
  char digest[65];
  DWORD read = 0;
  HANDLE file;
  *keep_open = INVALID_HANDLE;
  if (!expected[0]) {
    Log("verify: no expected SHA-256 in session");
    return 0;
  }
  file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
  if (file == INVALID_HANDLE) {
    LogValue("verify: cannot open DLL, error=", GetLastError());
    return 0;
  }
  ShcSha256Init(&sha);
  while (ReadFile(file, buffer, sizeof buffer, &read, 0) && read > 0) ShcSha256Update(&sha, buffer, read);
  ShcSha256Final(&sha, raw);
  ShcHex(raw, digest);
  if (!EqualText(digest, expected)) {
    CloseHandle(file);
    return 0;
  }
  *keep_open = file;
  return 1;
}

/* ---- Registry & environment -------------------------------------------------------------------- */

static void SetRegValue(HANDLE root, const WCHAR* key, const WCHAR* name, DWORD type, const void* data, DWORD size) {
  HANDLE h = 0;
  if (RegCreateKeyExW(root, key, 0, 0, 0, KEY_SET_VALUE, 0, &h, 0) != 0) return;
  RegSetValueExW(h, name, 0, type, data, size);
  RegCloseKey(h);
}
static void SetRegText(HANDLE root, const WCHAR* key, const WCHAR* name, const WCHAR* value) {
  SetRegValue(root, key, name, REG_SZ, value, (DWORD)((WideLength(value) + 1) * sizeof(WCHAR)));
}
static void SetRegDword(HANDLE root, const WCHAR* key, const WCHAR* name, DWORD value) {
  SetRegValue(root, key, name, REG_DWORD, &value, sizeof value);
}

static void EnsureMachineGuid(DWORD wow64_flag) {
  static const WCHAR kCrypto[] = L"SOFTWARE\\Microsoft\\Cryptography";
  static const WCHAR kFallbackGuid[] = L"4ff91f48-afc8-48c4-bcc6-a64f97d29ad9";
  HANDLE hk = 0;
  DWORD sz = 0, ty = 0;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kCrypto, 0, KEY_READ | wow64_flag, &hk) == 0) {
    const long qr = RegQueryValueExW(hk, L"MachineGuid", 0, &ty, 0, &sz);
    RegCloseKey(hk);
    if (qr == 0 && sz > sizeof(WCHAR)) return;
  }
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kCrypto, 0, 0, 0, KEY_SET_VALUE | wow64_flag, 0, &hk, 0) == 0) {
    RegSetValueExW(hk, L"MachineGuid", 0, REG_SZ, kFallbackGuid,
                   (DWORD)((WideLength(kFallbackGuid) + 1) * sizeof(WCHAR)));
    RegCloseKey(hk);
  }
}

static void SetEnvironment(void) {
  static WCHAR slashes[520], num[24], acct[160];
  {
    Line d = {{0}, 0};
    PutNumber(&d, g_session.app_id);
    d.text[d.n] = 0;
    Widen(num, 24, d.text);
  }
  Widen(acct, 160, g_session.account);
  for (size_t i = 0; g_dir[i]; ++i) slashes[i] = g_dir[i] == '\\' ? '/' : g_dir[i];
  slashes[WideLength(g_dir)] = 0;
  SetEnvironmentVariableW(L"SteamPath", g_dir);
  SetEnvironmentVariableW(L"ValvePlatformMutex", slashes);
  SetEnvironmentVariableW(L"SteamAppId", num);
  SetEnvironmentVariableW(L"SteamGameId", num);
  SetEnvironmentVariableW(L"SteamUser", acct);
  SetEnvironmentVariableW(L"SteamAppUser", acct);
  SetEnvironmentVariableW(L"SteamClientLaunch", L"1");
  SetEnvironmentVariableW(L"SteamEnv", L"1");
  SetEnvironmentVariableW(L"STEAM_ENABLE_SHADER_CACHE_MANAGEMENT", L"0");
}

static void WriteRegistry(void) {
  static const WCHAR kSteam[] = L"Software\\Valve\\Steam";
  static const WCHAR kActive[] = L"Software\\Valve\\Steam\\ActiveProcess";
  static WCHAR path[600], acct[160];
  if (Join(path, 600, g_dir, L"\\steamclient.dll")) SetRegText(HKEY_CURRENT_USER, kActive, L"SteamClientDll", path);
  if (Join(path, 600, g_dir, L"\\steamclient64.dll"))
    SetRegText(HKEY_CURRENT_USER, kActive, L"SteamClientDll64", path);
  SetRegDword(HKEY_CURRENT_USER, kActive, L"pid", GetCurrentProcessId());
  SetRegText(HKEY_CURRENT_USER, kActive, L"Universe", L"Public");
  SetRegText(HKEY_CURRENT_USER, kSteam, L"SteamPath", g_dir);
  if (Join(path, 600, g_dir, L"\\steam-ceg.exe")) SetRegText(HKEY_CURRENT_USER, kSteam, L"SteamExe", path);
  Widen(acct, 160, g_session.account);
  SetRegText(HKEY_CURRENT_USER, kSteam, L"AutoLoginUser", acct);
  SetRegText(HKEY_LOCAL_MACHINE, kSteam, L"InstallPath", g_dir);
  SetRegDword(HKEY_LOCAL_MACHINE, kSteam, L"SteamPID", GetCurrentProcessId());
  SetRegText(HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Valve\\Steam", L"InstallPath", g_dir);
  EnsureMachineGuid(0);
  EnsureMachineGuid(KEY_WOW64_64KEY);
}

/* ---- Minimal PS5 32-bit Wine shims ------------------------------------------------------------- */

static volatile int g_in_ceg = 0;
static uint8_t* g_tramp_page = 0;
static size_t g_tramp_used = 0;

static void PatchJmp(void* target, void* dest) {
  uint8_t* fn = (uint8_t*)target;
  DWORD old = 0;
  if (!fn) return;
  if (VirtualProtect(fn, 16, 0x40 /* PAGE_EXECUTE_READWRITE */, &old)) {
    const intptr_t rel = (intptr_t)dest - (intptr_t)(fn + 5);
    fn[0] = 0xe9;
    memcpy(fn + 1, &rel, 4);
    VirtualProtect(fn, 16, old, &old);
  }
}

static void* PatchTrampoline(void* target, void* dest) {
  uint8_t* fn = (uint8_t*)target;
  DWORD old = 0;
  if (!fn) return 0;
  /* Standard 5-byte hotpatch prologue: mov edi,edi; push ebp; mov ebp,esp */
  if (!(fn[0] == 0x8b && fn[1] == 0xff && fn[2] == 0x55 && fn[3] == 0x8b && fn[4] == 0xec)) return 0;
  if (!g_tramp_page) {
    g_tramp_page = (uint8_t*)VirtualAlloc(0, 4096, 0x3000 /* MEM_COMMIT|MEM_RESERVE */, 0x40 /* RWX */);
    if (!g_tramp_page) return 0;
  }
  uint8_t* tr = g_tramp_page + g_tramp_used;
  g_tramp_used += 16;
  memcpy(tr, fn, 5);
  tr[5] = 0xe9;
  const intptr_t back = (intptr_t)(fn + 5) - (intptr_t)(tr + 10);
  memcpy(tr + 6, &back, 4);
  if (VirtualProtect(fn, 16, 0x40, &old)) {
    const intptr_t rel = (intptr_t)dest - (intptr_t)(fn + 5);
    fn[0] = 0xe9;
    memcpy(fn + 1, &rel, 4);
    VirtualProtect(fn, 16, old, &old);
    return tr;
  }
  return 0;
}

/* Fallback adapter listing when nsiproxy's \\.\Nsi device is absent (32-bit process on PS5 Wine). */
static DWORD WINAPI FallbackGetAdaptersAddresses(DWORD fam, DWORD flags, void* res, uint8_t* buf, DWORD* sz) {
  (void)fam;
  (void)flags;
  (void)res;
  if (!sz) return 87;
  if (!buf || *sz < 512) {
    *sz = 512;
    return 111 /* ERROR_BUFFER_OVERFLOW */;
  }
  memset(buf, 0, 512);
  uint8_t* sa = buf + 384;
  uint8_t* ua = buf + 416;
  *(uint16_t*)(sa + 0) = 2; /* AF_INET */
  sa[4] = 10;
  sa[5] = 0;
  sa[6] = 0;
  sa[7] = 1;
  *(DWORD*)(ua + 0) = 48;
  *(void**)(ua + 12) = sa;
  *(DWORD*)(ua + 16) = 16;
  *(DWORD*)(ua + 20) = 3;
  *(DWORD*)(ua + 24) = 3;
  *(DWORD*)(ua + 28) = 4;
  *(DWORD*)(ua + 32) = 0xffffffffu;
  *(DWORD*)(ua + 36) = 0xffffffffu;
  *(DWORD*)(ua + 40) = 0xffffffffu;
  ua[44] = 24;
  *(DWORD*)(buf + 0) = 376;
  *(DWORD*)(buf + 4) = 1;
  *(const char**)(buf + 12) = "{4FF91F48-AFC8-48C4-BCC6-A64F97D29AD9}";
  *(void**)(buf + 16) = ua;
  *(const WCHAR**)(buf + 32) = L"";
  *(const WCHAR**)(buf + 36) = L"PS5 Ethernet";
  *(const WCHAR**)(buf + 40) = L"Ethernet";
  buf[44] = 0x02;
  buf[45] = 0x50;
  buf[46] = 0x53;
  buf[47] = 0x35;
  buf[48] = 0x00;
  buf[49] = 0x01;
  *(DWORD*)(buf + 52) = 6;
  *(DWORD*)(buf + 60) = 1500;
  *(DWORD*)(buf + 64) = 6;
  *(DWORD*)(buf + 68) = 1;
  return 0;
}

static DWORD WINAPI FallbackGetAdaptersInfo(uint8_t* buf, DWORD* sz) {
  if (!sz) return 87;
  if (!buf || *sz < 640) {
    *sz = 640;
    return 111;
  }
  memset(buf, 0, 640);
  *(DWORD*)(buf + 4) = 1;
  memcpy(buf + 8, "{4FF91F48-AFC8-48C4-BCC6-A64F97D29AD9}", 38);
  memcpy(buf + 268, "PS5 Ethernet", 12);
  *(DWORD*)(buf + 400) = 6;
  buf[404] = 0x02;
  buf[405] = 0x50;
  buf[406] = 0x53;
  buf[407] = 0x35;
  buf[408] = 0x00;
  buf[409] = 0x01;
  *(DWORD*)(buf + 412) = 1;
  *(DWORD*)(buf + 416) = 6;
  return 0;
}

/* Exact in-RAM directory listing cache for Valve's CEG collector, which otherwise enumerates C:\windows\* and
 * C:\windows\system32\* ~5,500 times (~38 s on PS5 Wine → ~5 s cached). Active only while g_in_ceg is set. */
typedef HANDLE (WINAPI* FindFirstExOrigFn)(const WCHAR*, int, void*, int, void*, DWORD);
typedef BOOL (WINAPI* FindNextOrigFn)(HANDLE, void*);
typedef BOOL (WINAPI* FindCloseOrigFn)(HANDLE);
static FindFirstExOrigFn g_orig_fffe = 0;
static FindNextOrigFn g_orig_fnf = 0;
static FindCloseOrigFn g_orig_fc = 0;

#define FIND_DATA_SZ 592 /* sizeof(WIN32_FIND_DATAW) */
typedef struct {
  WCHAR pattern[64];
  uint8_t* entries;
  uint32_t count;
  uint32_t cap;
  int loaded;
  int truncated;
} DirCache;
static DirCache g_dc[2] = {
    {L"C:\\windows\\*", 0, 0, 0, 0, 0},
    {L"C:\\windows\\system32\\*", 0, 0, 0, 0, 0},
};
typedef struct {
  int active;
  int dc_idx;
  uint32_t pos;
} CachedFindHandle;
#define MAX_FH 32
static CachedFindHandle g_fh[MAX_FH];
static CRITICAL_SECTION g_dc_lock;

/* Caller holds g_dc_lock. Populates the snapshot completely before publishing loaded = 1. */
static void LoadDirCacheLocked(int idx) {
  DirCache* dc = &g_dc[idx];
  uint8_t tmp[FIND_DATA_SZ];
  HANDLE h = g_orig_fffe(dc->pattern, 0, tmp, 0, 0, 0);
  if (h == INVALID_HANDLE) {
    dc->loaded = 1;
    return;
  }
  dc->cap = 2048;
  dc->entries = (uint8_t*)VirtualAlloc(0, (size_t)dc->cap * FIND_DATA_SZ, 0x3000, 0x04 /* PAGE_READWRITE */);
  if (!dc->entries) {
    g_orig_fc(h);
    dc->truncated = 1;
    dc->loaded = 1;
    return;
  }
  do {
    if (dc->count >= dc->cap) {
      dc->truncated = 1;
      break;
    }
    memcpy(dc->entries + (size_t)dc->count * FIND_DATA_SZ, tmp, FIND_DATA_SZ);
    ++dc->count;
  } while (g_orig_fnf(h, tmp));
  g_orig_fc(h);
  dc->loaded = 1;
}

static HANDLE WINAPI CachedFindFirstExW(const WCHAR* path, int info_lvl, void* data, int search_op, void* filter,
                                        DWORD flags) {
  if (g_in_ceg && path && data && g_orig_fnf && g_orig_fc &&
      (info_lvl == 0 || info_lvl == 1) && search_op == 0 && !filter && flags == 0) {
    for (int i = 0; i < 2; ++i) {
      if (WideEqI(path, g_dc[i].pattern)) {
        EnterCriticalSection(&g_dc_lock);
        if (!g_dc[i].loaded) LoadDirCacheLocked(i);
        if (g_dc[i].truncated) {
          LeaveCriticalSection(&g_dc_lock);
          break; /* fall back to Wine for faithful enumeration */
        }
        if (g_dc[i].count == 0) {
          LeaveCriticalSection(&g_dc_lock);
          SetLastError(2);
          return INVALID_HANDLE;
        }
        for (int s = 0; s < MAX_FH; ++s) {
          if (!g_fh[s].active) {
            g_fh[s].active = 1;
            g_fh[s].dc_idx = i;
            g_fh[s].pos = 1;
            memcpy(data, g_dc[i].entries, FIND_DATA_SZ);
            LeaveCriticalSection(&g_dc_lock);
            return (HANDLE)(uintptr_t)(0x7f000000u | (unsigned)s);
          }
        }
        LeaveCriticalSection(&g_dc_lock);
      }
    }
  }
  return g_orig_fffe(path, info_lvl, data, search_op, filter, flags);
}

static BOOL WINAPI CachedFindNextW(HANDLE h, void* data) {
  const uintptr_t v = (uintptr_t)h;
  if ((v & 0xffffff00u) == 0x7f000000u) {
    const unsigned s = (unsigned)(v & 0xffu);
    EnterCriticalSection(&g_dc_lock);
    if (s < MAX_FH && g_fh[s].active) {
      DirCache* dc = &g_dc[g_fh[s].dc_idx];
      if (g_fh[s].pos < dc->count) {
        memcpy(data, dc->entries + (size_t)g_fh[s].pos * FIND_DATA_SZ, FIND_DATA_SZ);
        ++g_fh[s].pos;
        LeaveCriticalSection(&g_dc_lock);
        return 1;
      }
      LeaveCriticalSection(&g_dc_lock);
      SetLastError(18 /* ERROR_NO_MORE_FILES */);
      return 0;
    }
    LeaveCriticalSection(&g_dc_lock);
  }
  return g_orig_fnf(h, data);
}

static BOOL WINAPI CachedFindClose(HANDLE h) {
  const uintptr_t v = (uintptr_t)h;
  if ((v & 0xffffff00u) == 0x7f000000u) {
    const unsigned s = (unsigned)(v & 0xffu);
    EnterCriticalSection(&g_dc_lock);
    if (s < MAX_FH) g_fh[s].active = 0;
    LeaveCriticalSection(&g_dc_lock);
    return 1;
  }
  return g_orig_fc(h);
}

static void InstallShims(void) {
  HANDLE kb = GetModuleHandleW(L"kernelbase.dll");
  HANDLE nsi = CreateFileW(L"\\\\.\\Nsi", 0, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
  if (nsi != INVALID_HANDLE) {
    CloseHandle(nsi);
  } else if (!g_session.adapters_off) {
    HANDLE iphlp = LoadLibraryW(L"iphlpapi.dll");
    if (iphlp) {
      PatchJmp(GetProcAddress(iphlp, "GetAdaptersAddresses"), (void*)FallbackGetAdaptersAddresses);
      PatchJmp(GetProcAddress(iphlp, "GetAdaptersInfo"), (void*)FallbackGetAdaptersInfo);
      Log("adapters: installed iphlpapi fallback (no \\\\.\\Nsi)");
    }
  }
  if (kb) {
    g_orig_fffe = (FindFirstExOrigFn)PatchTrampoline(GetProcAddress(kb, "FindFirstFileExW"), (void*)CachedFindFirstExW);
    g_orig_fnf = (FindNextOrigFn)PatchTrampoline(GetProcAddress(kb, "FindNextFileW"), (void*)CachedFindNextW);
    g_orig_fc = (FindCloseOrigFn)PatchTrampoline(GetProcAddress(kb, "FindClose"), (void*)CachedFindClose);
  }
}

/* ---- STEAM_DRM_IPC responder ------------------------------------------------------------------- */

typedef struct {
  uint16_t len;
  uint16_t max;
  WCHAR* buf;
} NtUnicodeString;
typedef struct {
  uint32_t len;
  HANDLE root;
  NtUnicodeString* name;
  uint32_t attr;
  void* sd;
  void* sqos;
} NtObjectAttributes;
typedef struct {
  NtUnicodeString name;
  NtUnicodeString type_name;
} NtObjDirInfo;
typedef long (WINAPI* NtOpenDirFn)(HANDLE*, DWORD, NtObjectAttributes*);
typedef long (WINAPI* NtQueryDirFn)(HANDLE, void*, DWORD, uint8_t, uint8_t, DWORD*, DWORD*);

static int WideHasPrefix(const WCHAR* s, size_t n, const WCHAR* p) {
  for (size_t i = 0; p[i]; ++i)
    if (i >= n || s[i] != p[i]) return 0;
  return 1;
}

static HANDLE FindAckEventInDir(NtOpenDirFn open_dir, NtQueryDirFn query_dir, const WCHAR* dir_path) {
  static uint8_t buf[1024];
  static WCHAR ev_name[260];
  NtUnicodeString udir = {(uint16_t)(WideLength(dir_path) * 2), (uint16_t)((WideLength(dir_path) + 1) * 2),
                          (WCHAR*)dir_path};
  NtObjectAttributes oa = {sizeof oa, 0, &udir, 0, 0, 0};
  HANDLE dir = 0;
  DWORD ctx = 0, ret_len = 0;
  uint8_t restart = 1;
  if (open_dir(&dir, 1, &oa) != 0 || !dir) return 0;
  while (query_dir(dir, buf, sizeof buf, 1, restart, &ctx, &ret_len) == 0) {
    NtObjDirInfo* info = (NtObjDirInfo*)buf;
    const size_t chars = info->name.len / 2;
    restart = 0;
    if (info->name.buf && chars < 259 && WideHasPrefix(info->name.buf, chars, L"STEAM_START_ACK_EVENT")) {
      memcpy(ev_name, info->name.buf, chars * sizeof(WCHAR));
      ev_name[chars] = 0;
      CloseHandle(dir);
      return OpenEventW(2 /* EVENT_MODIFY_STATE */, 0, ev_name);
    }
  }
  CloseHandle(dir);
  return 0;
}

static HANDLE g_ipc_ready_ev;
static volatile int g_ipc_ready_ok;

static DWORD WINAPI DrmIpcThread(void* unused) {
  HANDLE ntdll = GetModuleHandleW(L"ntdll.dll");
  NtOpenDirFn open_dir = ntdll ? (NtOpenDirFn)GetProcAddress(ntdll, "NtOpenDirectoryObject") : 0;
  NtQueryDirFn query_dir = ntdll ? (NtQueryDirFn)GetProcAddress(ntdll, "NtQueryDirectoryObject") : 0;
  HANDLE consume = CreateSemaphoreW(0, 0, 512, L"STEAM_DIPC_CONSUME");
  /* Valve's CEG stub spells this semaphore "SREAM_DIPC_PRODUCE". */
  HANDLE produce = CreateSemaphoreW(0, 1, 512, L"SREAM_DIPC_PRODUCE");
  (void)unused;
  if (!open_dir || !query_dir || !consume || !produce) {
    if (consume) CloseHandle(consume);
    if (produce) CloseHandle(produce);
    Log("drm-ipc: failed to initialize");
    if (g_ipc_ready_ev) SetEvent(g_ipc_ready_ev);
    return 0;
  }
  g_ipc_ready_ok = 1;
  Log("drm-ipc: responder ready");
  if (g_ipc_ready_ev) SetEvent(g_ipc_ready_ev);
  for (;;) {
    HANDLE ev = 0;
    long prev = 0;
    if (WaitForSingleObject(consume, 0xffffffffu) != 0) break;
    ev = FindAckEventInDir(open_dir, query_dir, L"\\BaseNamedObjects\\Session\\1");
    if (!ev) ev = FindAckEventInDir(open_dir, query_dir, L"\\BaseNamedObjects");
    if (ev) {
      SetEvent(ev);
      CloseHandle(ev);
      Log("drm-ipc: acknowledged game handshake");
    } else {
      Log("drm-ipc: no ack event found");
    }
    ReleaseSemaphore(produce, 1, &prev);
  }
  CloseHandle(consume);
  CloseHandle(produce);
  return 0;
}

/* ---- Steam client callbacks & 32-bit vtable calls ---------------------------------------------- */

typedef struct {
  int user;
  int id;
  void* data;
  int size;
} CallbackMessage;

enum {
  kEngineCreateGlobalUser = 2,
  kEngineGetUser = 8,

  kUserLogOn = 1,
  kUserLogOff = 3,
  kUserLoggedOn = 4,
  kUserSetLoginToken = 56,
  kUserRequestCustomBinaries = 71,

  kCbDrmDownloadFinished = 1020025, /* 0xf9079 */
};

static BOOL (__cdecl* g_get_cb)(int, CallbackMessage*, int*);
static void (__cdecl* g_free_cb)(int);
static int g_pipe;
static ShcCegWait g_ceg_wait;

static void* Slot(void* obj, int index) { return (*(void***)obj)[index]; }

static void Pump(void) {
  CallbackMessage m;
  int call = 0;
  KeepAlive();
  if (!g_get_cb || !g_free_cb) return;
  for (int i = 0; i < 256 && g_get_cb(g_pipe, &m, &call); ++i) {
    if (m.id == kCbDrmDownloadFinished) {
      const uint32_t er = (m.data && m.size >= 4) ? *(const uint32_t*)m.data : 2u;
      ShcCegWaitRecord(&g_ceg_wait, er);
      LogValue("ceg: download finished, EResult=", er);
    }
    g_free_cb(g_pipe);
  }
}

static int WaitLoggedOn(void* user, uint64_t deadline) {
  typedef uint8_t (__thiscall* LoggedOnFn)(void*);
  LoggedOnFn fn = (LoggedOnFn)Slot(user, kUserLoggedOn);
  while (GetTickCount64() < deadline) {
    Pump();
    if (fn(user)) return 1;
    SleepEx(50, 1);
  }
  return 0;
}

/* ---- Entry point ------------------------------------------------------------------------------- */

void WINAPI Entry(void) {
  static WCHAR client_path[600], service_path[600];
  HANDLE svc, client, client_hold = INVALID_HANDLE, service_hold = INVALID_HANDLE;
  void *engine, *user;
  int user_handle, err = 0, logged_on = 0;
  DWORD n, cut = 0;
  const uint64_t started = GetTickCount64();
  /* Single overall budget coordinated with kSteamCegHostWaitSeconds (90 s), leaving headroom for Wine startup. */
  const uint64_t overall = started + 75000u;
  g_started = started;
  InitializeCriticalSection(&g_dc_lock);

  g_log = CreateFileW(L"C:\\playden\\steam-host.log", GENERIC_WRITE, FILE_SHARE_READ, 0, CREATE_ALWAYS, 0, 0);
  DeleteFileW(L"C:\\playden\\steam-host.ready");
  n = GetModuleFileNameW(0, g_dir, 512);
  for (DWORD i = 0; i < n; ++i)
    if (g_dir[i] == '\\' || g_dir[i] == '/') cut = i;
  g_dir[cut] = 0;
  {
    Line l = {{0}, 0};
    Put(&l, "start: playden-steam-ceg-host pid=");
    PutNumber(&l, GetCurrentProcessId());
    Put(&l, " folder=");
    PutWide(&l, g_dir);
    Emit(&l);
  }

  if (!ReadSession()) Fail("no Steam session from Playden");
  LogValue("session: app=", g_session.app_id);

  if (!Join(client_path, 600, g_dir, L"\\" kClientDll) || !Join(service_path, 600, g_dir, L"\\" kServiceDll))
    Fail("path too long");
  if (!FileMatchesSha256(client_path, g_session.client_sha256, &client_hold) ||
      !FileMatchesSha256(service_path, g_session.service_sha256, &service_hold)) {
    if (client_hold != INVALID_HANDLE) CloseHandle(client_hold);
    if (service_hold != INVALID_HANDLE) CloseHandle(service_hold);
    Fail("Valve's client files changed since Playden installed them");
  }

  SetEnvironment();
  WriteRegistry();
  InstallShims();
  SetCurrentDirectoryW(g_dir);
  SetDllDirectoryW(g_dir);

  /* Start Valve's 32-bit SteamService.dll in-process so RequestCustomBinaries can run its collector. */
  svc = LoadLibraryW(service_path);
  CloseHandle(service_hold);
  if (!svc) {
    CloseHandle(client_hold);
    LogValue("service: cannot load SteamService.dll, error=", GetLastError());
    Fail("Valve's Steam service did not load");
  }
  {
    typedef void* (__cdecl* StartFn)(const char*);
    StartFn start = (StartFn)GetProcAddress(svc, "SteamService_StartThread");
    if (start) {
      Line nm = {{0}, 0};
      Put(&nm, "SteamClientService_");
      PutNumber(&nm, GetCurrentProcessId());
      nm.text[nm.n] = 0;
      void* ok = start(nm.text);
      LogValue("service: StartThread=", (uintptr_t)ok);
    } else {
      Log("service: no SteamService_StartThread export");
    }
  }

  client = LoadLibraryW(client_path);
  CloseHandle(client_hold);
  if (!client) {
    LogValue("client: cannot load steamclient.dll, error=", GetLastError());
    Fail("Valve's client did not load");
  }
  {
    typedef void* (__cdecl* CreateIfaceFn)(const char*, int*);
    typedef int (__thiscall* CreateGlobalFn)(void*, int*);
    typedef void* (__thiscall* GetIfaceFn)(void*, int, int);
    CreateIfaceFn create = (CreateIfaceFn)GetProcAddress(client, "CreateInterface");
    g_get_cb = (BOOL (__cdecl*)(int, CallbackMessage*, int*))GetProcAddress(client, "Steam_BGetCallback");
    g_free_cb = (void (__cdecl*)(int))GetProcAddress(client, "Steam_FreeLastCallback");
    engine = create ? create("CLIENTENGINE_INTERFACE_VERSION005", &err) : 0;
    if (!engine || !g_get_cb || !g_free_cb) {
      ShcWipeSession(&g_session);
      Fail("Valve's client has no engine interface");
    }
    user_handle = ((CreateGlobalFn)Slot(engine, kEngineCreateGlobalUser))(engine, &g_pipe);
    if (!user_handle || !g_pipe) {
      ShcWipeSession(&g_session);
      Fail("Valve's client made no user");
    }
    user = ((GetIfaceFn)Slot(engine, kEngineGetUser))(engine, user_handle, g_pipe);
    if (!user) {
      ShcWipeSession(&g_session);
      Fail("Valve's client has no user interface");
    }
  }
  LogValue("client: global user pipe=", (unsigned)g_pipe);
  Step("Steam: client loaded");

  {
    HANDLE probe = CreateFileW(L"C:\\playden\\steam-host.no-sign-in", GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING,
                               0, 0);
    if (probe != INVALID_HANDLE) {
      CloseHandle(probe);
      ShcWipeSession(&g_session);
      Log("logon: skipped, steam-host.no-sign-in is there");
      Ready("ok no sign-in");
      for (;;) {
        Pump();
        SleepEx(50, 1);
      }
    }
  }

  {
    typedef void (__thiscall* SetTokenFn)(void*, const char*, const char*);
    typedef void (__thiscall* LogOnFn)(void*, uint64_t);
    typedef void (__thiscall* LogOffFn)(void*);
    ((SetTokenFn)Slot(user, kUserSetLoginToken))(user, g_session.token, g_session.account);
    Step("Steam: signing in");
    ((LogOnFn)Slot(user, kUserLogOn))(user, g_session.steam_id);
    logged_on = WaitLoggedOn(user, started + 30000u < overall ? started + 30000u : overall);
    memset(g_session.token, 0, sizeof g_session.token);
    if (!logged_on) {
      ((LogOffFn)Slot(user, kUserLogOff))(user);
      Fail("sign-in timed out");
    }
  }
  LogValue("logon: signed in at ms=", GetTickCount64() - g_started);
  Step("Steam: signed in");
  WriteRegistry();

  if (g_session.app_id) {
    /* Complete any stripped CEG binaries via Valve's DRMS before the game starts. */
    g_in_ceg = 1;
    {
      typedef int (__thiscall* ReqFn)(void*, uint32_t, uint8_t, uint8_t, uint32_t*);
      ReqFn request = (ReqFn)Slot(user, kUserRequestCustomBinaries);
      const uint64_t now = GetTickCount64();
      const uint64_t retry_dl = now + 10000u < overall ? now + 10000u : overall;
      uint32_t jobs = 0;
      int er = 0;
      for (;;) {
        jobs = 0;
        er = request(user, g_session.app_id, 0, 1, &jobs);
        if (er != 9 /* k_EResultFileNotFound while app info settles */ || GetTickCount64() >= retry_dl) break;
        for (int i = 0; i < 10; ++i) {
          Pump();
          SleepEx(50, 1);
        }
      }
      {
        Line l = {{0}, 0};
        Put(&l, "ceg: RequestCustomBinaries er=");
        PutNumber(&l, (uint32_t)er);
        Put(&l, " jobs=");
        PutNumber(&l, jobs);
        Put(&l, " at ms=");
        PutNumber(&l, GetTickCount64() - g_started);
        Emit(&l);
      }
      ShcCegWaitInit(&g_ceg_wait, er == 1 ? jobs : 0);
      if (er == 1 && jobs > 0) {
        Step("Steam: preparing game files");
        while (GetTickCount64() < overall && !ShcCegWaitDone(&g_ceg_wait)) {
          Pump();
          SleepEx(50, 1);
        }
      }
      {
        const char* ceg_err = ShcCegWaitOutcome(er, &g_ceg_wait);
        g_in_ceg = 0;
        if (ceg_err) {
          LogValue("ceg: failed first_error=", g_ceg_wait.first_error);
          Fail(ceg_err);
        }
      }
    }
  }

  {
    DWORD tid = 0;
    HANDLE th;
    g_ipc_ready_ev = CreateEventW(0, 1, 0, 0);
    th = g_ipc_ready_ev ? CreateThread(0, 0, DrmIpcThread, 0, 0, &tid) : 0;
    if (!th || WaitForSingleObject(g_ipc_ready_ev, 5000u) != 0 || !g_ipc_ready_ok) {
      if (th) CloseHandle(th);
      if (g_ipc_ready_ev) CloseHandle(g_ipc_ready_ev);
      Fail("could not start DRM IPC responder");
    }
    CloseHandle(th);
    CloseHandle(g_ipc_ready_ev);
    g_ipc_ready_ev = 0;
  }
  Ready("ok");
  Step("Steam: ready");
  for (;;) {
    Pump();
    SleepEx(50, 1);
  }
}
