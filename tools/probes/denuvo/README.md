# dprobe

Research probe from the Denuvo investigation. It prints the parts of the
Windows environment that copy protection reads, so the PS5 runtime kit can be compared with CrossOver.

    x86_64-w64-mingw32-gcc -O1 -Wall -Wno-multichar -o dprobe.exe dprobe.c -liphlpapi -ladvapi32

`dprobe.exe [test] [log file]` (without arguments the exe name picks the test, e.g. `dprobe-rawsys.exe`, else `safe`; default log `dprobe-<test>.txt` next to the exe): `safe` (ntdll stubs, memory, fingerprint, exceptions), `rawsys` (a raw `syscall`
instruction with the number read from ntdll's stub), `int2e`, `rawsys-thread`. Lines start with `PROBE`; on the
console they reach the title log through stderr.

`usdpatch.exe show|zero|win10` rewrites the Windows version fields of KUSER_SHARED_DATA in a running Wine session (as
wineboot does), to reproduce the console's zeroed fields under CrossOver.

    x86_64-w64-mingw32-gcc -O1 -Wall -o usdpatch.exe usdpatch.c -lntdll
