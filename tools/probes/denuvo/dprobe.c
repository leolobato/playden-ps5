// SPDX-License-Identifier: GPL-3.0-or-later
//
// dprobe: reports the parts of the Windows environment that copy protection reads, so the PS5 runtime can be
// compared with CrossOver. Usage: dprobe.exe <test>; tests: safe (everything that can't kill the process),
// rawsys, int2e, rawsys-thread, umip. Every line goes to stderr, flushed, prefixed "PROBE ", and to the file named by an
// optional second argument (default: dprobe-<test>.txt next to the exe).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

static FILE *out_file;

static void say(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "PROBE %s\n", buf);
    fflush(stderr);
    if (out_file) { fprintf(out_file, "PROBE %s\n", buf); fflush(out_file); }
}

static uint32_t fnv(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

typedef NTSTATUS (NTAPI *qsi_fn)(ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS (NTAPI *qip_fn)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS (NTAPI *sit_fn)(HANDLE, ULONG, PVOID, ULONG);

static HMODULE ntdll;
static qsi_fn pNtQuerySystemInformation;
static qip_fn pNtQueryInformationProcess;

/* ---------- exceptions ---------- */

static volatile LONG last_code;
static volatile ULONG_PTR last_addr;
static volatile DWORD64 last_dr6;
static volatile int skip_bytes;
static volatile int veh_hits;

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    veh_hits++;
    last_code = ep->ExceptionRecord->ExceptionCode;
    last_addr = (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress;
    last_dr6 = ep->ContextRecord->Dr6;
    CONTEXT *c = ep->ContextRecord;
    switch (last_code)
    {
    case EXCEPTION_SINGLE_STEP:
        c->EFlags &= ~0x100u;
        c->Dr7 = 0;
        c->EFlags |= 0x10000u; /* RF */
        return EXCEPTION_CONTINUE_EXECUTION;
    case STATUS_GUARD_PAGE_VIOLATION:
        return EXCEPTION_CONTINUE_EXECUTION; /* guard is gone, the read reruns */
    default:
        if (skip_bytes >= 0)
        {
            if (last_code == EXCEPTION_BREAKPOINT && c->Rip != last_addr)
                say("exc note: breakpoint Rip=%p ExceptionAddress=%p", (void *)c->Rip, (void *)last_addr);
            c->Rip = last_addr + skip_bytes;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
}

static void exc_case(const char *name, void (*fn)(void), int skip)
{
    last_code = 0; last_addr = 0; last_dr6 = 0; veh_hits = 0; skip_bytes = skip;
    fn();
    say("exc %-10s code=%08lx hits=%d addr=%p fn=%p dr6=%llx", name, (unsigned long)last_code, veh_hits,
        (void *)last_addr, (void *)fn, (unsigned long long)last_dr6);
}

static void do_int3(void) { __asm__ volatile("int3\n\tnop"); }
static void do_int2d(void) { __asm__ volatile("int $0x2d\n\tnop\n\tnop"); }
static void do_ud2(void) { __asm__ volatile("ud2\n\tnop"); }
static void do_hlt(void) { __asm__ volatile("hlt\n\tnop"); }
static void do_tf(void)
{
    __asm__ volatile("pushfq\n\torq $0x100,(%%rsp)\n\tpopfq\n\tnop\n\tnop" ::: "memory", "cc");
}
static void do_icebp(void) { __asm__ volatile(".byte 0xf1\n\tnop"); }

static __attribute__((noinline)) int hw_target(int x) { return x * 3 + 1; }
static void do_hwbp(void)
{
    CONTEXT c = {0};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    c.Dr0 = (DWORD64)hw_target;
    c.Dr7 = 1;
    BOOL ok = SetThreadContext(GetCurrentThread(), &c);
    CONTEXT r = {0};
    r.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    GetThreadContext(GetCurrentThread(), &r);
    say("hwbp set=%d readback dr0=%llx dr7=%llx", ok, (unsigned long long)r.Dr0, (unsigned long long)r.Dr7);
    volatile int v = hw_target(2);
    (void)v;
    c.Dr0 = 0; c.Dr7 = 0;
    SetThreadContext(GetCurrentThread(), &c);
}
static void do_guard(void)
{
    volatile char *p = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD);
    if (!p) { say("guard alloc failed %lu", GetLastError()); return; }
    char x = p[0];
    (void)x;
    VirtualFree((void *)p, 0, MEM_RELEASE);
}

static void test_exceptions(void)
{
    PVOID h = AddVectoredExceptionHandler(1, veh);
    exc_case("int3", do_int3, 1);
    exc_case("int2d", do_int2d, 2);
    exc_case("ud2", do_ud2, 2);
    exc_case("hlt", do_hlt, 1);
    exc_case("trapflag", do_tf, 0);
    exc_case("icebp", do_icebp, 1);
    exc_case("hwbp", do_hwbp, 0);
    exc_case("guard", do_guard, 0);
    RemoveVectoredExceptionHandler(h);

    PEB *peb = (PEB *)__readgsqword(0x60);
    say("peb BeingDebugged=%d NtGlobalFlag=%08lx", peb->BeingDebugged, *(ULONG *)((char *)peb + 0xbc));
    ULONG_PTR port = 0; HANDLE dobj = 0; ULONG flags = 0;
    NTSTATUS s1 = pNtQueryInformationProcess(GetCurrentProcess(), 7, &port, sizeof port, NULL);
    NTSTATUS s2 = pNtQueryInformationProcess(GetCurrentProcess(), 0x1e, &dobj, sizeof dobj, NULL);
    NTSTATUS s3 = pNtQueryInformationProcess(GetCurrentProcess(), 0x1f, &flags, sizeof flags, NULL);
    say("dbg port=%llx(%08lx) object=%p(%08lx) flags=%lu(%08lx) IsDebuggerPresent=%d", (unsigned long long)port,
        (unsigned long)s1, dobj, (unsigned long)s2, flags, (unsigned long)s3, IsDebuggerPresent());
    sit_fn pSit = (sit_fn)GetProcAddress(ntdll, "NtSetInformationThread");
    say("hide-from-debugger status=%08lx", (unsigned long)pSit(GetCurrentThread(), 0x11, NULL, 0));
}

/* ---------- fingerprint ---------- */

static void cpuid_line(unsigned leaf, unsigned sub)
{
    int r[4];
    __cpuidex(r, leaf, sub);
    say("cpuid %08x.%u eax=%08x ebx=%08x ecx=%08x edx=%08x", leaf, sub, r[0], r[1], r[2], r[3]);
}

static void smbios_strings(const uint8_t *t, const uint8_t **strs, int max)
{
    const uint8_t *s = t + t[1];
    int n = 0;
    while (*s && n < max) { strs[n++] = s; s += strlen((const char *)s) + 1; }
    while (n < max) strs[n++] = (const uint8_t *)"";
}

static void test_smbios(void)
{
    UINT n = GetSystemFirmwareTable('RSMB', 0, NULL, 0);
    say("fw RSMB size=%u err=%lu", n, GetLastError());
    if (n)
    {
        uint8_t *b = malloc(n);
        GetSystemFirmwareTable('RSMB', 0, b, n);
        uint32_t len = *(uint32_t *)(b + 4);
        say("fw RSMB version=%u.%u len=%u hash=%08x", b[1], b[2], len, fnv(b + 8, len));
        const uint8_t *t = b + 8, *end = b + 8 + len;
        while (t + 4 <= end && t[0] != 127)
        {
            const uint8_t *s[8];
            smbios_strings(t, s, 8);
            if (t[0] == 0) say("smbios bios vendor='%s' version='%s'", s[t[4] - 1 < 8 ? t[4] - 1 : 0], s[t[5] - 1 < 8 ? t[5] - 1 : 0]);
            if (t[0] == 1)
            {
                const uint8_t *u = t + 8;
                say("smbios system maker='%s' product='%s' serial='%s' uuid=%02x%02x%02x%02x-%02x%02x-...-%02x%02x",
                    t[4] ? s[t[4] - 1] : (const uint8_t *)"", t[5] ? s[t[5] - 1] : (const uint8_t *)"",
                    t[7] ? s[t[7] - 1] : (const uint8_t *)"", u[0], u[1], u[2], u[3], u[4], u[5], u[14], u[15]);
            }
            if (t[0] == 2) say("smbios board maker='%s' product='%s' serial='%s'", t[4] ? s[t[4] - 1] : (const uint8_t *)"",
                               t[5] ? s[t[5] - 1] : (const uint8_t *)"", t[7] ? s[t[7] - 1] : (const uint8_t *)"");
            if (t[0] == 4) say("smbios cpu version='%s'", t[0x10] ? s[t[0x10] - 1] : (const uint8_t *)"");
            const uint8_t *nx = t + t[1];
            while (nx + 1 < end && (nx[0] || nx[1])) nx++;
            t = nx + 2;
        }
        free(b);
    }
    n = EnumSystemFirmwareTables('ACPI', NULL, 0);
    say("fw ACPI enum size=%u err=%lu", n, GetLastError());
    n = GetSystemFirmwareTable('FIRM', 0xC0000, NULL, 0);
    say("fw FIRM size=%u err=%lu", n, GetLastError());
}

static void reg_str(HKEY root, const char *path, const char *name)
{
    char buf[256] = {0};
    DWORD sz = sizeof buf - 1, type = 0;
    LSTATUS s = RegGetValueA(root, path, name, RRF_RT_ANY | RRF_SUBKEY_WOW6464KEY, &type, buf, &sz);
    if (s == 0 && type == REG_DWORD) say("reg %s\\%s = dword %lu", path, name, *(DWORD *)buf);
    else if (s == 0 && type == REG_BINARY) say("reg %s\\%s = binary %lu bytes hash=%08x", path, name, sz, fnv(buf, sz));
    else say("reg %s\\%s = '%s' (status %ld type %lu)", path, name, s == 0 ? buf : "", (long)s, type);
}

static void test_fingerprint(void)
{
    char vendor[13] = {0};
    int r[4];
    __cpuid(r, 0);
    memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[3], 4); memcpy(vendor + 8, &r[2], 4);
    say("cpu vendor='%s' maxleaf=%x", vendor, r[0]);
    cpuid_line(1, 0);
    __cpuid(r, 1);
    say("cpu hypervisor-bit=%d", (r[2] >> 31) & 1);
    cpuid_line(7, 0);
    char brand[49] = {0};
    for (int i = 0; i < 3; i++) { __cpuid(r, 0x80000002 + i); memcpy(brand + 16 * i, r, 16); }
    say("cpu brand='%s'", brand);
    __cpuid(r, 0x40000000);
    char hv[13] = {0};
    memcpy(hv, &r[1], 4); memcpy(hv + 4, &r[2], 4); memcpy(hv + 8, &r[3], 4);
    say("cpu hv leaf max=%x vendor='%s'", r[0], hv);

    unsigned long long t0 = __rdtsc();
    for (int i = 0; i < 1000; i++) __cpuid(r, 0);
    unsigned long long t1 = __rdtsc();
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    unsigned long long a = __rdtsc();
    Sleep(50);
    unsigned long long b = __rdtsc();
    QueryPerformanceCounter(&q1);
    say("timing cpuid=%llu cycles avg, qpf=%lld, rdtsc per ms=%llu, qpc ms=%lld", (t1 - t0) / 1000, f.QuadPart,
        (b - a) / 50, (q1.QuadPart - q0.QuadPart) * 1000 / f.QuadPart);

    test_smbios();

    char vname[MAX_PATH], fsname[MAX_PATH];
    DWORD serial = 0, maxlen = 0, fsflags = 0;
    BOOL ok = GetVolumeInformationA("C:\\", vname, sizeof vname, &serial, &maxlen, &fsflags, fsname, sizeof fsname);
    say("volume C: ok=%d serial=%08lx fs='%s' label='%s' flags=%08lx", ok, serial, ok ? fsname : "", ok ? vname : "", fsflags);
    char exe[MAX_PATH], root[MAX_PATH];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    say("exe path '%s'", exe);
    if (GetVolumePathNameA(exe, root, sizeof root))
    {
        ok = GetVolumeInformationA(root, vname, sizeof vname, &serial, &maxlen, &fsflags, fsname, sizeof fsname);
        say("volume of exe '%s' ok=%d serial=%08lx fs='%s'", root, ok, serial, ok ? fsname : "");
    }
    HANDLE d = CreateFileA("\\\\.\\PhysicalDrive0", 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    say("PhysicalDrive0 open=%d err=%lu", d != INVALID_HANDLE_VALUE, GetLastError());
    if (d != INVALID_HANDLE_VALUE)
    {
        STORAGE_PROPERTY_QUERY q = {StorageDeviceProperty, PropertyStandardQuery};
        char out[1024] = {0};
        DWORD got = 0;
        BOOL io = DeviceIoControl(d, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, out, sizeof out, &got, NULL);
        STORAGE_DEVICE_DESCRIPTOR *sd = (void *)out;
        say("PhysicalDrive0 query=%d err=%lu bytes=%lu serial='%s'", io, GetLastError(), got,
            io && sd->SerialNumberOffset ? out + sd->SerialNumberOffset : "");
        CloseHandle(d);
    }
    d = CreateFileA("\\\\.\\C:", 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    say("\\\\.\\C: open=%d err=%lu", d != INVALID_HANDLE_VALUE, GetLastError());
    if (d != INVALID_HANDLE_VALUE) CloseHandle(d);

    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Cryptography", "MachineGuid");
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "ProductId");
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "InstallDate");
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuild");
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DigitalProductId");
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", "SystemManufacturer");
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", "SystemProductName");
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", "BaseBoardProduct");
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString");
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "~MHz");

    char name[256];
    DWORD nl = sizeof name;
    say("computer name ok=%d '%s'", GetComputerNameA(name, &nl), name);
    nl = sizeof name;
    say("user name ok=%d '%s'", GetUserNameA(name, &nl), name);

    ULONG bl = 0;
    DWORD ar = GetAdaptersInfo(NULL, &bl);
    say("adapters size status=%lu need=%lu", ar, bl);
    if (bl)
    {
        IP_ADAPTER_INFO *ai = malloc(bl);
        if (GetAdaptersInfo(ai, &bl) == 0)
            for (IP_ADAPTER_INFO *p = ai; p; p = p->Next)
                say("adapter '%s' type=%u mac-len=%u mac=%02x:%02x:%02x:%02x:%02x:%02x", p->Description, p->Type,
                    p->AddressLength, p->Address[0], p->Address[1], p->Address[2], p->Address[3], p->Address[4], p->Address[5]);
        free(ai);
    }

    static const struct { ULONG cls; const char *name; ULONG size; } q[] = {
        {0x00, "Basic", 64}, {0x01, "Processor", 12}, {0x0b, "Module", 0x10000}, {0x23, "KernelDebugger", 2},
        {0x5a, "BootEnvironment", 64}, {0x67, "CodeIntegrity", 8}, {0x95, "KernelDebuggerEx", 3},
        {0x9f, "HypervisorSharedPage?", 8}, {0xa3, "SecureBoot", 2}, {0x4c, "FirmwareTable(no buf)", 0},
    };
    for (unsigned i = 0; i < sizeof q / sizeof q[0]; i++)
    {
        uint8_t buf[0x10000] = {0};
        ULONG ret = 0;
        if (q[i].cls == 0x67) *(ULONG *)buf = 8;
        NTSTATUS s = pNtQuerySystemInformation(q[i].cls, q[i].size ? buf : NULL, q[i].size, &ret);
        say("nqsi %02lx %-22s status=%08lx ret=%lu first=%02x%02x%02x%02x %02x%02x%02x%02x", q[i].cls, q[i].name,
            (unsigned long)s, ret, buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
    }

    volatile uint8_t *usd = (volatile uint8_t *)0x7ffe0000;
    say("usd TickCountMultiplier=%lx NtBuildNumber=%lu NtProductType=%lu ProductTypeIsValid=%u Major=%lu Minor=%lu",
        *(ULONG *)(usd + 0x4), *(ULONG *)(usd + 0x260), *(ULONG *)(usd + 0x264), usd[0x268], *(ULONG *)(usd + 0x26c),
        *(ULONG *)(usd + 0x270));
    say("usd KdDebuggerEnabled=%u SafeBootMode=%u ActiveProcessorCount=%lu NumberOfPhysicalPages=%lu QpcFrequency=%lld",
        usd[0x2d4], usd[0x2ec], *(ULONG *)(usd + 0x3c0), *(ULONG *)(usd + 0x2e8), *(LONGLONG *)(usd + 0x300));
    say("usd ProcessorFeatures hash=%08x Cookie=%08lx SystemCall=%lx", fnv((void *)(usd + 0x274), 64),
        *(ULONG *)(usd + 0x330), *(ULONG *)(usd + 0x308));
    say("usd ntdll syscall slot 0x7ffe1000 = %p", *(void **)0x7ffe1000);
    say("wine_get_version export=%p", GetProcAddress(ntdll, "wine_get_version"));
}

/* ---------- ntdll stubs ---------- */

static const char *stub_names[] = {"NtQuerySystemInformation", "NtQueryInformationProcess", "NtProtectVirtualMemory",
                                   "NtClose", "NtCreateFile", "NtTerminateProcess"};

static int stub_number(const uint8_t *p)
{
    for (int i = 0; i < 16; i++)
        if (p[i] == 0xb8) return *(const int *)(p + i + 1);
    return -1;
}

static void hex32(const uint8_t *p, char *out)
{
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", p[i]);
}

static void test_stubs(void)
{
    char path[MAX_PATH];
    GetSystemDirectoryA(path, sizeof path);
    strcat(path, "\\ntdll.dll");
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD fsz = f == INVALID_HANDLE_VALUE ? 0 : GetFileSize(f, NULL);
    uint8_t *file = fsz ? malloc(fsz) : NULL;
    DWORD got = 0;
    if (file) ReadFile(f, file, fsz, &got, NULL);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    say("ntdll file '%s' size=%lu read=%lu mem base=%p", path, fsz, got, ntdll);

    IMAGE_NT_HEADERS *nt = (void *)((uint8_t *)ntdll + ((IMAGE_DOS_HEADER *)ntdll)->e_lfanew);
    for (unsigned i = 0; i < sizeof stub_names / sizeof stub_names[0]; i++)
    {
        uint8_t *m = (uint8_t *)GetProcAddress(ntdll, stub_names[i]);
        char hx[80];
        hex32(m, hx);
        DWORD rva = (DWORD)(m - (uint8_t *)ntdll);
        const char *match = "no-file";
        if (file && got == fsz)
        {
            IMAGE_NT_HEADERS *fnt = (void *)(file + ((IMAGE_DOS_HEADER *)file)->e_lfanew);
            IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(fnt);
            match = "rva-not-in-file";
            for (int s = 0; s < fnt->FileHeader.NumberOfSections; s++)
                if (rva >= sec[s].VirtualAddress && rva < sec[s].VirtualAddress + sec[s].SizeOfRawData)
                {
                    uint8_t *fp = file + sec[s].PointerToRawData + (rva - sec[s].VirtualAddress);
                    match = memcmp(fp, m, 32) ? "DIFFERS-from-file" : "same-as-file";
                }
        }
        say("stub %-26s rva=%lx num=%d %s bytes=%s", stub_names[i], rva, stub_number(m), match, hx);
    }
    (void)nt;
    free(file);
}

/* ---------- memory ---------- */

static volatile int av_hit;
static LONG CALLBACK av_veh(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
    {
        av_hit = 1;
        ep->ContextRecord->Rip += 3; /* movzbl (%rcx),%eax is 3 bytes: see probe_read */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static __attribute__((noinline)) void probe_read(volatile uint8_t *p)
{
    __asm__ volatile("movzbl (%0),%%eax\n\tnop\n\tnop\n\tnop" :: "c"(p) : "eax", "memory");
}

static void test_memory(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    say("mem page=%lu granularity=%lu min=%p max=%p cpus=%lu", si.dwPageSize, si.dwAllocationGranularity,
        si.lpMinimumApplicationAddress, si.lpMaximumApplicationAddress, si.dwNumberOfProcessors);
    HMODULE self = GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (void *)((uint8_t *)self + ((IMAGE_DOS_HEADER *)self)->e_lfanew);
    say("image loaded=%p preferred=%llx dllchars=%04x", self, (unsigned long long)nt->OptionalHeader.ImageBase,
        nt->OptionalHeader.DllCharacteristics);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        MEMORY_BASIC_INFORMATION mbi;
        VirtualQuery((uint8_t *)self + sec[i].VirtualAddress, &mbi, sizeof mbi);
        say("section %-8.8s rva=%lx vq base=%p size=%llx prot=%lx type=%lx", sec[i].Name, sec[i].VirtualAddress,
            mbi.BaseAddress, (unsigned long long)mbi.RegionSize, mbi.Protect, mbi.Type);
    }
    say("ntdll loaded=%p kernel32=%p", ntdll, GetModuleHandleA("kernel32.dll"));

    uint8_t *p = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD old;
    BOOL pr = VirtualProtect(p + 4096, 4096, PAGE_NOACCESS, &old);
    PVOID h = AddVectoredExceptionHandler(1, av_veh);
    int r[3];
    for (int i = 0; i < 3; i++) { av_hit = 0; probe_read(p + 4096 * i); r[i] = av_hit; }
    say("4k-noaccess protect=%d read page0 av=%d page1 av=%d page2 av=%d (want 0 1 0)", pr, r[0], r[1], r[2]);
    MEMORY_BASIC_INFORMATION mbi;
    VirtualQuery(p + 4096, &mbi, sizeof mbi);
    say("4k-noaccess vq base=%p size=%llx prot=%lx", mbi.BaseAddress, (unsigned long long)mbi.RegionSize, mbi.Protect);
    RemoveVectoredExceptionHandler(h);
    VirtualFree(p, 0, MEM_RELEASE);

    void *fixed = VirtualAlloc((void *)0x180000000ull, 65536, MEM_RESERVE, PAGE_NOACCESS);
    say("reserve at 0x180000000 -> %p err=%lu", fixed, GetLastError());
    if (fixed) VirtualFree(fixed, 0, MEM_RELEASE);
}


/* ---------- UMIP-protected instructions (sgdt/sidt/sldt/smsw/str) ---------- */

static volatile int umip_len;
static LONG CALLBACK umip_veh(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    say("umip exception code=%08lx at %p params=%lu info0=%llx info1=%llx", (unsigned long)r->ExceptionCode,
        r->ExceptionAddress, r->NumberParameters, (unsigned long long)r->ExceptionInformation[0],
        (unsigned long long)r->ExceptionInformation[1]);
    ep->ContextRecord->Rip = (DWORD64)r->ExceptionAddress + umip_len;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void test_umip(void)
{
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } d;
    uint64_t v;
    PVOID h = AddVectoredExceptionHandler(1, umip_veh);
    /* the memory form with a register base: 0f 01 /0 (sgdt [rax]) is 3 bytes */
    memset(&d, 0xcc, sizeof d); umip_len = 3;
    __asm__ volatile("sgdt (%0)" :: "a"(&d) : "memory");
    say("umip sgdt limit=%x base=%llx", d.limit, (unsigned long long)d.base);
    memset(&d, 0xcc, sizeof d); umip_len = 3;
    __asm__ volatile("sidt (%0)" :: "a"(&d) : "memory");
    say("umip sidt limit=%x base=%llx", d.limit, (unsigned long long)d.base);
    v = 0xcccc; umip_len = 3; /* 0f 00 c0: sldt eax */
    __asm__ volatile("sldt %%rax" : "+a"(v));
    say("umip sldt value=%llx", (unsigned long long)v);
    v = 0xcccc; umip_len = 4; /* 48 0f 01 e0: smsw rax */
    __asm__ volatile("smsw %%rax" : "+a"(v));
    say("umip smsw value=%llx", (unsigned long long)v);
    v = 0xcccc; umip_len = 3; /* 0f 00 c8: str eax */
    __asm__ volatile("str %%rax" : "+a"(v));
    say("umip str value=%llx", (unsigned long long)v);
    RemoveVectoredExceptionHandler(h);
}

/* ---------- raw syscalls ---------- */

static LONG CALLBACK sys_veh(EXCEPTION_POINTERS *ep)
{
    say("rawsys exception code=%08lx at %p rax=%llx", (unsigned long)ep->ExceptionRecord->ExceptionCode,
        ep->ExceptionRecord->ExceptionAddress, (unsigned long long)ep->ContextRecord->Rax);
    return EXCEPTION_CONTINUE_SEARCH;
}

static NTSTATUS raw_syscall4(int num, ULONG cls, void *buf, ULONG len, ULONG *ret)
{
    NTSTATUS st;
    register ULONG64 r10 __asm__("r10") = cls;
    register ULONG64 rdx __asm__("rdx") = (ULONG64)buf;
    register ULONG64 r8 __asm__("r8") = len;
    register ULONG64 r9 __asm__("r9") = (ULONG64)ret;
    __asm__ volatile("sub $0x28,%%rsp\n\tsyscall\n\tadd $0x28,%%rsp"
                     : "=a"(st), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9)
                     : "a"(num)
                     : "rcx", "r11", "memory");
    return st;
}

static NTSTATUS int2e_syscall4(int num, ULONG cls, void *buf, ULONG len, ULONG *ret)
{
    NTSTATUS st;
    register ULONG64 r10 __asm__("r10") = cls;
    register ULONG64 rdx __asm__("rdx") = (ULONG64)buf;
    register ULONG64 r8 __asm__("r8") = len;
    register ULONG64 r9 __asm__("r9") = (ULONG64)ret;
    __asm__ volatile("sub $0x28,%%rsp\n\tint $0x2e\n\tadd $0x28,%%rsp"
                     : "=a"(st), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9)
                     : "a"(num)
                     : "rcx", "r11", "memory");
    return st;
}

static void test_rawsys(int use_int2e)
{
    uint8_t *stub = (uint8_t *)pNtQuerySystemInformation;
    int num = stub_number(stub);
    uint8_t ref[64] = {0}, raw[64] = {0};
    ULONG rl = 0, xl = 0;
    NTSTATUS s = pNtQuerySystemInformation(0, ref, 64, &rl);
    say("rawsys reference via ntdll status=%08lx ret=%lu cpus=%u", (unsigned long)s, rl, ref[56]);
    say("rawsys issuing %s with number %d (0x%x) now", use_int2e ? "int 0x2e" : "syscall", num, num);
    PVOID h = AddVectoredExceptionHandler(1, sys_veh);
    s = use_int2e ? int2e_syscall4(num, 0, raw, 64, &xl) : raw_syscall4(num, 0, raw, 64, &xl);
    RemoveVectoredExceptionHandler(h);
    say("rawsys returned status=%08lx ret=%lu same-as-ref=%d", (unsigned long)s, xl, memcmp(ref, raw, 64) == 0);
}

static DWORD WINAPI rawsys_thread(void *arg)
{
    test_rawsys((int)(INT_PTR)arg);
    return 0;
}

int main(int argc, char **argv)
{
    ntdll = GetModuleHandleA("ntdll.dll");
    pNtQuerySystemInformation = (qsi_fn)GetProcAddress(ntdll, "NtQuerySystemInformation");
    pNtQueryInformationProcess = (qip_fn)GetProcAddress(ntdll, "NtQueryInformationProcess");
    const char *t = argc > 1 ? argv[1] : "safe";
    if (argc <= 1)
    {
        /* no arguments (a launcher run on the console): the exe name picks the test, e.g. dprobe-rawsys.exe */
        static const char *named[] = {"rawsys-thread", "rawsys", "int2e", "umip"};
        char self[MAX_PATH];
        GetModuleFileNameA(NULL, self, sizeof self);
        const char *base = strrchr(self, '\\') ? strrchr(self, '\\') + 1 : self;
        for (unsigned i = 0; i < sizeof named / sizeof named[0]; i++)
            if (strstr(base, named[i])) { t = named[i]; break; }
    }
    if (argc > 2) out_file = fopen(argv[2], "a");
    else
    {
        char path[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, path, sizeof path);
        char *slash = strrchr(path, '\\');
        if (n && slash && (size_t)(slash - path) + 32 < sizeof path)
        {
            snprintf(slash + 1, sizeof path - (slash + 1 - path), "dprobe-%s.txt", t);
            out_file = fopen(path, "a");
        }
    }
    say("start dprobe v2 test=%s pid=%lu", t, GetCurrentProcessId());
    if (!strcmp(t, "safe"))
    {
        test_stubs();
        test_memory();
        test_fingerprint();
        test_exceptions();
    }
    else if (!strcmp(t, "rawsys")) test_rawsys(0);
    else if (!strcmp(t, "int2e")) test_rawsys(1);
    else if (!strcmp(t, "umip")) test_umip();
    else if (!strcmp(t, "rawsys-thread"))
    {
        HANDLE th = CreateThread(NULL, 0, rawsys_thread, (void *)0, 0, NULL);
        DWORD w = WaitForSingleObject(th, 10000);
        say("rawsys-thread wait=%lu", w);
    }
    else say("unknown test");
    say("end test=%s", t);
    return 0;
}
