# USB Studio · Win32 API probe

This standalone x64 Windows diagnostic shows the HID input a Windows application can read.
Use it on a PC to document a device or under Wine to check an existing HID bridge.
The diagnostic cannot enable USB passthrough, see another program’s reads or confirm game compatibility.

## Collect a report

1. Plug in the device and select its intended mode. Launch **Playden-USB-Studio.exe** as a normal user.
2. Select a collection by product name and usage. Press **Refresh** after reconnecting.
   If several entries look identical, disconnect the other devices first. The list number can change.
3. Choose **Capture** and confirm. Leave the controls idle briefly, exercise each one,
   hold and release combinations, then return to neutral. Choose **Stop** within 30 seconds.
4. Choose **Save summary**. Include the device model, mode, firmware if known, Windows or
   runtime kit version, and what you did when reporting a problem. Repeat for other relevant collections.

The summary includes public identifiers, input capabilities, observation counts, timing and errors.
It omits product strings, paths, serials and input history. Nothing uploads automatically.
**Save trace** creates a separate sensitive file. Inspect it before sharing. Capture can
continue while another app has focus. Avoid typing or using other functions of the receiver.
Vendor reports can include private data, even when the device identifies as a controller.

## What the results mean

- The picker enumerates Raw Input HID collections for joysticks, gamepads, multi-axis controllers,
  simulation, sport, game and vendor usage pages. Windows may expose devices on other transports too.
  Keyboard, mouse and consumer control collections are excluded. The list is broader than PS5 support.
- **HID ReadFile** counts shared, overlapped reads. **Raw Input** counts the individual reports
  from the selected handle, including batches. Each is a separate observation of input.
  Never add the two counts together. An inaccessible stream can have an error while the other works.
- **DirectInput** requires a matching device path. The app records the initial joystick state
  and subsequent changes. A held button can generate many HID reports and one state change.
  A missing path match is inconclusive. The app never falls back to the first VID/PID match.
- Gaps use local observation times. Windows can batch events and resizing the window can delay
  processing. A long gap alone cannot establish dropped USB transfers or end-to-end delay.
- The tool sends no output or feature reports. A device needing initialization may remain silent.
  The reported layout uses Windows capabilities. The original USB descriptor is unavailable here.

## Compare repeatable captures

Use **Compare files** with two full traces from the same mode and deterministic input sequence.
For a PS5 comparison the runtime kit must already expose the device to Wine. Run the same executable
in the relevant bottle. Integrated Playden setup and automatic transfer are separate work.

Studio compares ordered buffers within each API, including Windows framing and repeated values.
It reports the first observable difference, which can occur after an actual loss among repeated packets.
A different layout, framing, DirectInput axis order or capture start point deserves inspection.
Compare manual gestures qualitatively. The trace is an observation at the API boundary.
It cannot serve as a complete clone of a USB device.

For scripts, redirect stdout and wait for the GUI executable to exit.

```bat
start /wait "" Playden-USB-Studio.exe --compare reference.pusb observed.pusb > comparison.txt
```

Exit 0 means at least one stream matched with no observed differences. Other streams can still be
inconclusive. Exit 1 indicates a layout or sequence difference, 2 an invalid file or argument,
and 3 no comparable stream. Compare files only from trusted sources.

### PUSB1 format

ASCII, single spaces, LF line endings. The header contains the magic, Wine flag, VID/PID/page/usage,
layout, DirectInput objects, elapsed microseconds, limit and removal flags, three error codes and
event count. The identifiers and capability fields are hexadecimal. A dash means unavailable.
Layout starts with input/output/feature byte lengths and button/value cap counts. Comma-separated
input entries carry report ID, usage page, usage bounds and link collection. Value entries add bit
width, count, logical bounds and absolute flag. DirectInput entries give offsets and usages for
available axes and hats. Each event line contains elapsed microseconds, API index (0 ReadFile,
1 Raw Input, 2 DIJOYSTATE2) and uppercase hexadecimal bytes. Limits are 8 KiB per event, 100,000
events, 8 MiB total decoded data and 20 MiB per file. A capture reaching capacity is inconclusive.

## Build and verify

Use MinGW-w64 with C++17 and a SHA-256 command on macOS or Linux. Run from the repository root.

```sh
tools/usb-studio/build.sh
cmake --build --preset homebrew-host --target usb_studio_test
ctest --preset homebrew-host -R '^usb_studio$' --output-on-failure
```

The host preset must already be configured. Building the Windows executable alone requires no PS5 SDK.
The release files are in `build/usb-studio/`. Attach the executable and its SHA-256 file together.
The script produces an unsigned binary. Recompute the digest after any separate signing step.

Run `Playden-USB-Studio.exe --smoke-test` to initialize the controls, enumerate devices and check
the codec without starting a capture. Before distribution, exercise a real device on Windows,
test unplug during capture, confirm an unrelated collection is excluded and compare a known sequence
with one missing report. Check the same build under the target version of the runtime kit separately.
