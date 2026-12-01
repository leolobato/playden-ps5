// SPDX-License-Identifier: GPL-3.0-or-later
//
// usdpatch: shows or rewrites the Windows version fields of KUSER_SHARED_DATA in a running Wine session, the way
// wineboot's create_user_shared_data() fills them. On the PS5 wineboot never runs, so a title sees them as 0.
// Usage: usdpatch.exe show | zero | win10. Run it inside the session (bottle) the game will use, before the game.
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string.h>

NTSTATUS NTAPI NtOpenSection(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *);

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "show";
    volatile BYTE *ro = (volatile BYTE *)0x7ffe0000;
    printf("before build=%lu product=%lu valid=%u major=%lu minor=%lu\n", *(ULONG *)(ro + 0x260), *(ULONG *)(ro + 0x264),
           ro[0x268], *(ULONG *)(ro + 0x26c), *(ULONG *)(ro + 0x270));
    if (!strcmp(mode, "show")) return 0;

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\KernelObjects\\__wine_user_shared_data");
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &name, OBJ_OPENIF, NULL, NULL);
    HANDLE h;
    NTSTATUS s = NtOpenSection(&h, SECTION_ALL_ACCESS, &attr);
    if (s) { printf("open section failed %08lx\n", (unsigned long)s); return 1; }
    BYTE *rw = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0x1000);
    CloseHandle(h);
    if (!rw) { printf("map failed %lu\n", GetLastError()); return 1; }
    int zero = !strcmp(mode, "zero");
    *(ULONG *)(rw + 0x260) = zero ? 0 : 19045;
    *(ULONG *)(rw + 0x264) = zero ? 0 : 1;
    rw[0x268] = zero ? 0 : 1;
    *(ULONG *)(rw + 0x26c) = zero ? 0 : 10;
    *(ULONG *)(rw + 0x270) = 0;
    UnmapViewOfFile(rw);
    printf("after  build=%lu product=%lu valid=%u major=%lu minor=%lu\n", *(ULONG *)(ro + 0x260), *(ULONG *)(ro + 0x264),
           ro[0x268], *(ULONG *)(ro + 0x26c), *(ULONG *)(ro + 0x270));
    return 0;
}
