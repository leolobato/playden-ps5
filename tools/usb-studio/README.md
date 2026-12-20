# Playden USB Studio

USB Studio records input from a selected USB HID controller on macOS, Windows or Linux.
You can send **one .playdenhid file** to a maintainer. Normal play on PS5 does not depend
on running this program.

The macOS download is for Apple silicon Macs with macOS 12 or later. It isn't notarized, so
macOS may refuse to open it the first time. Open it once, then choose **Open Anyway** for
PlaydenUSBStudio under System Settings › Privacy & Security (on macOS 12, System Preferences ›
Security & Privacy › General) and confirm.

## Record a device

1. Plug the device directly into the computer in the mode you use for the game.
   For an original PC reference, run the native build for that computer.
2. Select **Refresh**, choose the controller and click **Record input**. If several identical
   receivers appear, disconnect the others first.
3. Leave the controls idle briefly. Move each axis through its full range, press and release
   each button, try combinations and return to neutral. Click **Stop** within 60 seconds.
   Captures also end on disconnect. The report counter includes repeated values.
   **Latest input** shows every control the device declares. Controls you have moved are marked,
   and the line above the panel counts the buttons, axes and hat directions seen so far.
4. To include another interface or mode, record it separately in the same window.
   Inspect each entry in the capture list. **Remove** excludes an entry from the package.
5. Click **Create diagnostic package**. Save the file and send that single file along with
   a description of the device, firmware, mode and symptom.

Everything stays local until you share it. The file contains all listed captures, raw report
bytes and available report descriptors. It omits USB serial fields, strings and local paths.
Vendor-defined bytes may still reveal sensitive information. Avoid typing or using other
functions on the same receiver during capture. Review the report data before sharing.

Studio lists USB gamepad, joystick, multi-axis, simulation, sport and game usages.
Vendor collections are hidden unless you opt in under Advanced. Studio excludes vendor paths
when the same VID/PID advertises a keyboard, mouse or other protected collection.
Paths that also advertise system input are excluded. Recording uses HIDAPI in shared mode
on macOS and the hidraw backend on Linux. If access fails, check the selected mode and OS
permissions. Do not grant blanket access to all input devices.

## Inspect a package

Open a saved package with **Open package**. The reports tab displays the last 100 events, up to 64 bytes each.
The full file preserves the captured data, including the OS version. **Compare** checks payloads in sequence order
and lists the controls that moved in only one of the two captures.
A different start time or hand gesture can produce differences without any packet loss.
The timestamps measure delivery to Studio. They cannot establish end-to-end USB latency.

### Latest input

The panel is drawn from the report descriptor before any input arrives:

- Buttons are numbered tiles. Usage page 9 buttons, 1-bit fields on other pages and button
  arrays all appear as tiles. A tile is lit while held and marked once it has changed.
- Axes and other values show a bar over the logical range, the current value and the lowest
  and highest values seen. X/Y and Rx/Ry also appear as sticks.
- Hat switches show eight directions around a centre, the null state.
- Vendor-defined reports, reports the descriptor doesn't declare and captures without a
  descriptor appear as a byte grid. Each byte shows its value and its observed range.
- Click a control to see its report ID, bits, usage and range. Its bytes are highlighted on
  the reports tab.

The DirectInput column shows the `DIJOYSTATE2` member a game reads, as Wine 11.17 maps it.
This is the Wine revision prospero-win builds. The mapping follows `dlls/hidparse.sys` and
`dlls/dinput/joystick_hid.c`. Each HID usage gets a type: Throttle, Slider and Dial become
`rglSlider`, Rudder becomes `lRz` and Wheel becomes `lZ`. Slots are taken in Wine's object
order. One Input item lists its usages last first, so a Slider/Dial pair gives Dial
`rglSlider[0]`. A usage Wine calls an unknown axis reaches no `DIJOYSTATE2` member.

The line above the panel runs Playden's USB passthrough rules on the report descriptor. Those
rules come from prospero-win `wine/ps5/input/pw_usb_hid.c`. The descriptor needs one Generic
Desktop joystick or game pad application. It must not use long items or Push/Pop. Report IDs
run 1 to 255. Fields are 1 to 32 bits and every input report is 1024 bytes or less. The desktop
HID APIs don't expose the USB configuration, so Studio can't check the HID interface or the
interrupt endpoint and its packet size. It shows the largest input report instead.
`desktop/hid.h` keeps these rules in one function. The Playden host test `usb_studio_hid` compiles the pinned
`pw_usb_hid.c` and compares the two, so it fails when prospero-win changes a rule.

For Windows-specific Raw Input, ReadFile and DirectInput tests in Wine, keep the separate
[small Win32 diagnostic](WINDOWS-PROBE.md). Studio can import its PUSB1 files. It retains
the original recording, prefers ReadFile over Raw Input and removes the Windows zero prefix
on unnumbered reports. CrossOver can expose a translated device layout.

## Format and physical replay

A .playdenhid file is a stored ZIP with fixed paths, uncompressed entries and a SHA-256 manifest.
The manifest's `schema` is `playdenhid/1` (Studio 2.0) or `playdenhid/1.1` (Studio 2.1, adds
`controls.json`). Studio 2.1 opens both. Studio 2.0 refuses 1.1 files because it rejects
unknown entries. On open, Studio rebuilds the control map from the descriptor and reports
and does not use the stored `controls.json`.
Do not repackage it. The manifest includes interface metadata, provenance, SHA-256 digests
and reasons for unavailable data. Checksums detect corruption and do not authenticate a sender.
Each interfaces/N/ directory contains the following files where available.

| Entry | Contents |
| --- | --- |
| reports.bin | Repeated little-endian uint32 microsecond offset, uint16 byte count and HID input bytes |
| timing.json | Count, duration, p99 and maximum observed gap |
| report.bin | Report descriptor supplied by macOS or Linux, or reconstructed on Windows |
| windows.pusb | Original file for legacy imports only |
| replay.hidlab | Validated input-only fixture for HID Lab 0.2 |
| controls.json | Control map: one entry per input field with report ID, bit offset after the ID byte, size, usage, logical and observed range, kind, change count and DirectInput member. It also holds the passthrough result, coverage and per-byte ranges of undecodable reports. It has no names, serials or paths. |

The desktop HID backend does not expose complete USB device or configuration descriptors.
Unavailable data stays explicit. A package can reproduce observed input, without recreating a
vendor driver, device authentication, arbitrary feature transactions or audio. A controller
may require additional investigation. Up to eight captures fit in a 32 MiB package.
Each capture is limited to 100,000 events, 8 MiB of decoded data and 8 KiB per event.

Maintainers can extract a single replay file without installing a second desktop tool.

```sh
unzip -p sample.playdenhid interfaces/0/replay.hidlab > sample.hidlab
```

Copy it to SD Card/apps_data/hid_lab/ and select **Imported devices** on the Flipper.
Check the filename, then press OK to attach. After Configured, press OK to replay once.
The lab identity is CAFE:4C20. A synthetic vendor replay preserves fixed-length bytes only.
It cannot prove that the original controller will enumerate. A reconstructed fixture can omit
output and feature items or a physical pointer usage. For Windows numbered reports, Studio
trims only verified zero padding beyond a known report length in replay. Legacy imports
without descriptors retain any padding. The package keeps the original observations. Unsupported or variable layouts
remain available for offline analysis even when the package has no Flipper fixture.

HLB1 uses a 12-byte header with magic, layout provenance byte (0 captured, 1 reconstructed,
2 synthetic), descriptor length byte, little-endian uint16 count and little-endian CRC32 over
the first eight bytes and body. The body starts with the descriptor, followed by little-endian
uint16 elapsed milliseconds, byte count and payload for each event. The Flipper parser shares
desktop/fixture.h with hid-lab/flipper/fixture.h. Keep the two copies identical.
The limits are 255 descriptor bytes, 16 input IDs, 64 bytes per packet and 30,000 events.

## Build the desktop app

Use CMake 3.22+, a C++17 compiler and Qt 6.4+ Widgets. Linux also needs pkg-config and libudev
development headers. Windows needs a compiler matching the Qt distribution. The standalone
build fetches hash-pinned HIDAPI 0.15.0. No console SDK is needed.

```sh
cmake -S tools/usb-studio -B build/studio -DCMAKE_BUILD_TYPE=Release
cmake --build build/studio --config Release
ctest --test-dir build/studio -C Release --output-on-failure
```

Set CMAKE_PREFIX_PATH to the Qt installation if needed. For an optional end-to-end import
test, configure with -DSTUDIO_RADIO_PACKAGE=/absolute/path/to/radio.playdenhid using the
415-report Radio recording. The smoke test enumerates devices without starting a recording.
Use macdeployqt or windeployqt with the matching Qt version before distributing a build.
The macOS build targets macOS 12, the minimum the Qt 6.9 frameworks are built for
(STUDIO_MACOS_TARGET in CMakeLists.txt), and the macos_target test checks the built app. Qt frameworks keep their own
minimum, and Homebrew's Qt needs the Mac it was built for. Bundle Qt from the Qt online
installer and run `tools/usb-studio/check-macos-target.sh` on the deployed app before
packaging it. It fails on any file that needs a newer macOS.
The Linux executable requires the matching Qt runtime and udev. Keep Qt dynamically linked
and include dependency notices with redistributable builds.
