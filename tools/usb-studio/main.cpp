// SPDX-License-Identifier: GPL-3.0-or-later
#define NOMINMAX
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <commdlg.h>
#include <dinput.h>
#include <shellapi.h>
extern "C" {
#include <hidsdi.h>
}
#include "capture.h"
#include <cstdio>
#include <memory>

namespace {
using namespace studio;
struct Device {
    HANDLE raw;
    RID_DEVICE_INFO_HID info;
    std::wstring path, label;
};
std::vector<Device> devices;
Device selected{};
Trace trace;
HWND window, picker, output, status, buttons[6];
HFONT font;
bool recording = false, registered = false, pending = false, hasState = false;
HANDLE file = INVALID_HANDLE_VALUE;
OVERLAPPED readOp{};
std::vector<BYTE> buffer;
IDirectInput8W* di = nullptr;
IDirectInputDevice8W* pad = nullptr;
DIJOYSTATE2 previous{};
LARGE_INTEGER frequency, origin;
unsigned now() {
    LARGE_INTEGER time;
    QueryPerformanceCounter(&time);
    return unsigned(std::min<LONGLONG>(seconds * 1000000,
                                       (time.QuadPart - origin.QuadPart) * 1000000 / frequency.QuadPart));
}
std::wstring wide(const std::string& str) { return {str.begin(), str.end()}; }
void show(const std::string& text) { SetWindowTextW(output, wide(text).c_str()); }
std::string fields(std::initializer_list<unsigned> values) {
    std::string s;
    char part[16];
    for (unsigned v : values) {
        snprintf(part, sizeof part, "%04X", v);
        if (!s.empty())
            s += ':';
        s += part;
    }
    return s;
}
std::wstring pathOf(HANDLE raw) {
    UINT n = 0;
    GetRawInputDeviceInfoW(raw, RIDI_DEVICENAME, nullptr, &n);
    if (!n || n > 32768)
        return {};
    std::vector<wchar_t> text(n + 1);
    if (GetRawInputDeviceInfoW(raw, RIDI_DEVICENAME, text.data(), &n) == UINT(-1))
        return {};
    return text.data();
}
bool allowed(USHORT page, USHORT usage) {
    // Avoid registering system controls, keyboards, pointers and consumer controls.
    return (page == 1 && (usage == 4 || usage == 5 || usage == 8)) || page == 2 || page == 4 || page == 5 ||
           page >= 0xff00;
}
void scan() {
    SendMessageW(picker, CB_RESETCONTENT, 0, 0);
    devices.clear();
    UINT n = 0;
    GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
    if (n > 4096)
        n = 0;
    std::vector<RAWINPUTDEVICELIST> list(n);
    UINT count = n ? GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST)) : 0;
    if (count > list.size())
        count = 0;
    for (unsigned i = 0; i < count; i++) {
        auto h = list[i].hDevice;
        if (list[i].dwType != RIM_TYPEHID)
            continue;
        RID_DEVICE_INFO r{};
        UINT size = r.cbSize = sizeof r;
        if (GetRawInputDeviceInfoW(h, RIDI_DEVICEINFO, &r, &size) == UINT(-1) || r.dwType != RIM_TYPEHID)
            continue;
        auto d = r.hid;
        if (!allowed(d.usUsagePage, d.usUsage) || !d.usUsage)
            continue;
        auto path = pathOf(h);
        if (path.empty())
            continue;
        wchar_t name[128] = {};
        HANDLE f = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                               nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            if (!HidD_GetProductString(f, name, sizeof(name) - 2))
                name[0] = 0;
            CloseHandle(f);
        }
        auto label = std::to_wstring(devices.size() + 1) + L".   " + (name[0] ? name : L"HID device") +
                     L"     " + wide(fields({d.dwVendorId, d.dwProductId})) + L"    usage " +
                     wide(fields({d.usUsagePage, d.usUsage}));
        devices.push_back({h, d, path, label});
        SendMessageW(picker, CB_ADDSTRING, 0, LPARAM(label.c_str()));
    }
    if (!devices.empty())
        SendMessageW(picker, CB_SETCURSEL, 0, 0);
    EnableWindow(buttons[1], !devices.empty());
    SetWindowTextW(status,
                   devices.empty()
                       ? L"No eligible HID collections. Connect a controller, then refresh."
                       : L"Select one collection. Capture stops after 30 seconds or when you press Stop.");
}
template <class Cap> void describe(PHIDP_PREPARSED_DATA pp, USHORT n) {
    if (!n)
        return;
    if (n > 512) {
        trace.layout = "-";
        return;
    }
    std::vector<Cap> caps(n);
    NTSTATUS result;
    if constexpr (std::is_same_v<Cap, HIDP_BUTTON_CAPS>)
        result = HidP_GetButtonCaps(HidP_Input, caps.data(), &n, pp);
    else
        result = HidP_GetValueCaps(HidP_Input, caps.data(), &n, pp);
    if (result != HIDP_STATUS_SUCCESS || n > caps.size()) {
        trace.layout = "-";
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        auto& c = caps[i];
        trace.layout += "," + fields({c.ReportID, c.UsagePage,
                                      c.IsRange ? unsigned(c.Range.UsageMin) : unsigned(c.NotRange.Usage),
                                      c.IsRange ? unsigned(c.Range.UsageMax) : unsigned(c.NotRange.Usage),
                                      c.LinkCollection});
        if constexpr (std::is_same_v<Cap, HIDP_VALUE_CAPS>)
            trace.layout += ":" + fields({c.BitSize, c.ReportCount, unsigned(c.LogicalMin),
                                          unsigned(c.LogicalMax), c.IsAbsolute});
        if (trace.layout.size() > 65536) {
            trace.layout = "-";
            return;
        }
    }
}
unsigned getLayout() {
    UINT size = 0;
    trace.layout = "-";
    GetRawInputDeviceInfoW(selected.raw, RIDI_PREPARSEDDATA, nullptr, &size);
    if (!size || size > 1024 * 1024)
        return 0;
    std::vector<BYTE> bytes(size);
    if (GetRawInputDeviceInfoW(selected.raw, RIDI_PREPARSEDDATA, bytes.data(), &size) == UINT(-1))
        return 0;
    auto pp = reinterpret_cast<PHIDP_PREPARSED_DATA>(bytes.data());
    HIDP_CAPS caps{};
    if (HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS)
        return 0;
    trace.layout =
        fields({caps.InputReportByteLength, caps.OutputReportByteLength, caps.FeatureReportByteLength,
                caps.NumberInputButtonCaps, caps.NumberInputValueCaps});
    describe<HIDP_BUTTON_CAPS>(pp, caps.NumberInputButtonCaps);
    if (trace.layout != "-")
        describe<HIDP_VALUE_CAPS>(pp, caps.NumberInputValueCaps);
    return caps.InputReportByteLength;
}
BOOL CALLBACK match(const DIDEVICEINSTANCEW* instance, void*) {
    IDirectInputDevice8W* candidate = nullptr;
    if (FAILED(di->CreateDevice(instance->guidInstance, &candidate, nullptr)))
        return DIENUM_CONTINUE;
    DIPROPGUIDANDPATH p{};
    p.diph = {sizeof p, sizeof p.diph, 0, DIPH_DEVICE};
    if (SUCCEEDED(candidate->GetProperty(DIPROP_GUIDANDPATH, &p.diph)) &&
        _wcsicmp(p.wszPath, selected.path.c_str()) == 0) {
        pad = candidate;
        return DIENUM_STOP;
    }
    candidate->Release();
    return DIENUM_CONTINUE;
}
void setupPad() {
    trace.objects = "-";
    if (!di || FAILED(di->EnumDevices(DI8DEVCLASS_GAMECTRL, match, nullptr, DIEDFL_ATTACHEDONLY)) || !pad) {
        trace.errors[State] = ERROR_NOT_FOUND;
        return;
    }
    HRESULT hr = pad->SetDataFormat(&c_dfDIJoystick2);
    if (SUCCEEDED(hr))
        hr = pad->SetCooperativeLevel(window, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
    if (SUCCEEDED(hr))
        hr = pad->Acquire();
    if (FAILED(hr)) {
        trace.errors[State] = hr;
        return;
    }
    for (unsigned i = 0; i < 12; i++) {
        DIDEVICEOBJECTINSTANCEW obj{};
        obj.dwSize = sizeof obj;
        if (SUCCEEDED(pad->GetObjectInfo(&obj, i * 4, DIPH_BYOFFSET))) {
            if (trace.objects == "-")
                trace.objects.clear();
            else
                trace.objects += ",";
            trace.objects += fields({4 * i, obj.wUsagePage, obj.wUsage});
        }
    }
}
void poll() {
    if (!pad || trace.errors[State])
        return;
    DIJOYSTATE2 state{};
    pad->Poll();
    HRESULT hr = pad->GetDeviceState(sizeof state, &state);
    if (FAILED(hr)) {
        trace.errors[State] = hr;
        return;
    }
    if (!hasState || memcmp(&state, &previous, sizeof state)) {
        trace.add(now(), State, reinterpret_cast<BYTE*>(&state), sizeof state);
        previous = state;
        hasState = true;
    }
}
// Keep one read outstanding. Yield after a burst so raw messages and Stop are serviced.
void pump() {
    if (file == INVALID_HANDLE_VALUE || trace.errors[Read])
        return;
    for (int i = 0; i < 64 && !trace.full; i++) {
        DWORD n = 0;
        if (pending) {
            if (!GetOverlappedResult(file, &readOp, &n, FALSE)) {
                auto err = GetLastError();
                if (err == ERROR_IO_INCOMPLETE)
                    return;
                trace.errors[Read] = err;
                if (err == ERROR_DEVICE_NOT_CONNECTED)
                    trace.removed = true;
                pending = false;
                return;
            }
            pending = false;
        } else {
            readOp.Internal = readOp.InternalHigh = 0;
            ResetEvent(readOp.hEvent);
            if (!ReadFile(file, buffer.data(), DWORD(buffer.size()), &n, &readOp)) {
                auto err = GetLastError();
                if (err == ERROR_IO_PENDING)
                    pending = true;
                else {
                    trace.errors[Read] = err;
                    if (err == ERROR_DEVICE_NOT_CONNECTED)
                        trace.removed = true;
                }
                return;
            }
        }
        if (!n || n > buffer.size()) {
            trace.errors[Read] = ERROR_BAD_LENGTH;
            return;
        }
        trace.add(now(), Read, buffer.data(), n);
    }
}
void raw(HRAWINPUT input) {
    constexpr size_t offset = offsetof(RAWINPUT, data.hid.bRawData);
    alignas(RAWINPUT) static BYTE bytes[65536];
    UINT size = sizeof bytes;
    UINT n = GetRawInputData(input, RID_INPUT, bytes, &size, sizeof(RAWINPUTHEADER));
    if (n == UINT(-1) || n < offset) {
        trace.errors[Raw] = ERROR_BAD_LENGTH;
        return;
    }
    auto& packet = *reinterpret_cast<RAWINPUT*>(bytes);
    if (packet.header.dwType != RIM_TYPEHID || packet.header.hDevice != selected.raw)
        return;
    auto& h = packet.data.hid;
    if (!h.dwSizeHid || h.dwSizeHid > maxReport || h.dwCount > (n - offset) / h.dwSizeHid) {
        trace.errors[Raw] = ERROR_BAD_LENGTH;
        return;
    }
    for (unsigned i = 0; i < h.dwCount; i++)
        trace.add(now(), Raw, h.bRawData + i * h.dwSizeHid, h.dwSizeHid);
}
void controls() {
    EnableWindow(picker, !recording);
    for (unsigned i = 0; i < 6; i++)
        EnableWindow(buttons[i],
                     recording ? (i == 2) : (i != 2 && ((i != 3 && i != 4) || !trace.key.empty())));
}
void stop() {
    if (!recording)
        return;
    recording = false;
    trace.elapsed = now();
    if (file != INVALID_HANDLE_VALUE) {
        if (pending) {
            CancelIoEx(file, &readOp);
            DWORD n;
            // Cancellation can race with a successful completion.
            if (GetOverlappedResult(file, &readOp, &n, TRUE) && n && n <= buffer.size())
                trace.add(trace.elapsed, Read, buffer.data(), n);
            pending = false;
        }
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }
    if (registered) {
        RAWINPUTDEVICE rid{selected.info.usUsagePage, selected.info.usUsage, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&rid, 1, sizeof rid);
        registered = false;
    }
    if (pad) {
        pad->Unacquire();
        pad->Release();
        pad = nullptr;
    }
    controls();
    SetWindowTextW(status, L"Stopped. Save summary for diagnostics. Full traces include sensitive input.");
    show(summary(trace));
}
void start() {
    size_t i = SendMessageW(picker, CB_GETCURSEL, 0, 0);
    if (i >= devices.size())
        return;
    selected = devices[i];
    if (pathOf(selected.raw) != selected.path) {
        scan();
        return;
    }
    if (MessageBoxW(window,
                    (std::wstring(L"Record the selected collection locally for up to 30 seconds?\n\n") +
                     selected.label +
                     L"\n\nVendor data can contain private information. Avoid typing during recording. "
                     L"Starting replaces the previous recording.")
                        .c_str(),
                    L"Record input", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
        return;
    if (pathOf(selected.raw) != selected.path) {
        scan();
        return;
    }
    trace = {};
    hasState = false;
    trace.wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
    auto d = selected.info;
    trace.key = fields({d.dwVendorId, d.dwProductId, d.usUsagePage, d.usUsage});
    unsigned size = getLayout();
    if (!size || size > maxReport)
        trace.errors[Read] = ERROR_BAD_LENGTH;
    else {
        buffer.resize(size);
        file = CreateFileW(selected.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            trace.errors[Read] = GetLastError();
    }
    setupPad();
    RAWINPUTDEVICE rid{d.usUsagePage, d.usUsage, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, window};
    registered = RegisterRawInputDevices(&rid, 1, sizeof rid);
    if (!registered)
        trace.errors[Raw] = GetLastError();
    QueryPerformanceCounter(&origin);
    recording = true;
    controls();
    SetFocus(buttons[2]);
    SetWindowTextW(status, L"Recording locally. Move the controls, then press Stop.");
    pump();
}
std::wstring choose(bool save, bool full, const wchar_t* title) {
    wchar_t path[4096] = {};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof dialog;
    dialog.hwndOwner = window;
    dialog.lpstrTitle = title;
    dialog.lpstrFilter = full ? L"Studio trace (*.pusb)\0*.pusb\0" : L"Text summary (*.txt)\0*.txt\0";
    dialog.lpstrDefExt = full ? L"pusb" : L"txt";
    dialog.lpstrFile = path;
    dialog.nMaxFile = 4096;
    dialog.Flags = OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog))
        return path;
    return {};
}
void saveTrace(bool full) {
    if (full && MessageBoxW(window,
                            L"This file contains every recorded report and controller state. Unknown bytes "
                            L"may contain private data. Save locally?",
                            L"Sensitive input", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES)
        return;
    auto path = choose(true, full, L"Save latest recording");
    if (path.empty())
        return;
    auto data = full ? encode(trace) : summary(trace);
    FILE* out = _wfopen(path.c_str(), L"wb");
    bool ok = out && fwrite(data.data(), 1, data.size(), out) == data.size();
    if (out && fclose(out) != 0)
        ok = false;
    SetWindowTextW(status, ok ? L"Saved locally. No data was uploaded."
                              : L"Could not save the file. Check the destination.");
}
bool readTrace(const std::wstring& path, Trace& t) {
    std::unique_ptr<FILE, decltype(&fclose)> f(_wfopen(path.c_str(), L"rb"), fclose);
    if (f && fseek(f.get(), 0, SEEK_END) == 0) {
        long n = ftell(f.get());
        if (n > 0 && n <= 20 * 1024 * 1024 && fseek(f.get(), 0, SEEK_SET) == 0) {
            std::string bytes(n, ' ');
            if (fread(bytes.data(), 1, n, f.get()) == size_t(n) && decode(bytes, t))
                return true;
        }
    }
    return false;
}
bool load(const wchar_t* title, Trace& t) {
    auto path = choose(false, true, title);
    if (path.empty())
        return false;
    if (readTrace(path, t))
        return true;
    MessageBoxW(window, L"Invalid, oversized or unsupported Studio trace.", title, MB_ICONERROR);
    return false;
}
// Headless comparisons use the same bounded parser and comparator as the UI.
int compareArgs() {
    int count = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &count);
    Trace a, b;
    bool ok = args && count == 4 && readTrace(args[2], a) && readTrace(args[3], b);
    if (args)
        LocalFree(args);
    if (!ok)
        return 2;
    Verdict verdict;
    auto result = compare(a, b, verdict);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(out, result.data(), DWORD(result.size()), &written, nullptr);
    }
    return static_cast<int>(verdict);
}
void compareFiles() {
    Trace a, b;
    if (!load(L"Choose reference trace", a) || !load(L"Choose second trace", b))
        return;
    SetWindowTextW(status, L"Comparison only. Save buttons still refer to the latest live recording.");
    show(compare(a, b) +
         "\r\nOnly repeatable sequences support byte comparisons. Hand movements "
         "differ.\r\n\r\nReference\r\n" +
         summary(a) + "\r\nSecond capture\r\n" + summary(b));
}
void layout(int w, int h) {
    MoveWindow(picker, 20, 20, w - 160, 320, TRUE);
    MoveWindow(buttons[0], w - 130, 19, 110, 30, TRUE);
    int step = (w - 32) / 5;
    for (int i = 1; i <= 5; i++)
        MoveWindow(buttons[i], 20 + (i - 1) * step, 65, step - 8, 36, TRUE);
    MoveWindow(status, 20, 118, w - 40, 46, TRUE);
    MoveWindow(output, 20, 165, w - 40, h - 185, TRUE);
}
LRESULT CALLBACK procedure(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {760, 480};
        return 0;
    case WM_SIZE:
        if (output && wp != SIZE_MINIMIZED)
            layout(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED) {
            switch (LOWORD(wp)) {
            case 100:
                if (!recording)
                    scan();
                break;
            case 101:
                if (!recording)
                    start();
                break;
            case 102:
                stop();
                break;
            case 103:
            case 104:
                if (!recording && !trace.key.empty())
                    saveTrace(LOWORD(wp) == 104);
                break;
            case 105:
                if (!recording)
                    compareFiles();
                break;
            }
        }
        return 0;
    case WM_INPUT:
        if (recording && registered && now() < seconds * 1000000)
            raw(HRAWINPUT(lp));
        break;
    case WM_INPUT_DEVICE_CHANGE:
        if (recording && wp == GIDC_REMOVAL && HANDLE(lp) == selected.raw) {
            trace.removed = true;
            stop();
        }
        return 0;
    case WM_CLOSE:
        stop();
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
HWND control(const wchar_t* kind, const wchar_t* text, DWORD style, int id) {
    HWND h = CreateWindowExW(0, kind, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1, window,
                             HMENU(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(h, WM_SETFONT, WPARAM(font), TRUE);
    return h;
}
} // namespace
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR args, int cmd) {
    if (!wcsncmp(args, L"--compare ", 10))
        return compareArgs();
    SetProcessDPIAware();
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpfnWndProc = procedure;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.lpszClassName = L"PlaydenUSBStudio";
    cls.hbrBackground = HBRUSH(COLOR_WINDOW + 1);
    if (!RegisterClassW(&cls))
        return 1;
    window =
        CreateWindowW(cls.lpszClassName, L"Playden USB Studio   /   HID diagnostics", WS_OVERLAPPEDWINDOW,
                      CW_USEDEFAULT, CW_USEDEFAULT, 920, 580, nullptr, nullptr, instance, nullptr);
    if (!window)
        return 2;
    font = CreateFontW(-17, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                       L"Segoe UI");
    picker = control(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 50);
    const wchar_t* labels[] = {L"&Refresh",      L"&Capture",    L"S&top",
                               L"Save &summary", L"Save t&race", L"Compare &files"};
    for (unsigned i = 0; i < 6; i++)
        buttons[i] = control(L"BUTTON", labels[i], BS_PUSHBUTTON | WS_TABSTOP, 100 + i);
    status = control(L"STATIC", L"", 0, 51);
    output = control(L"EDIT", L"",
                     ES_READONLY | ES_MULTILINE | WS_VSCROLL | WS_TABSTOP | WS_BORDER | ES_AUTOVSCROLL, 52);
    RECT r;
    GetClientRect(window, &r);
    layout(r.right, r.bottom);
    QueryPerformanceFrequency(&frequency);
    readOp.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readOp.hEvent || !output || !picker)
        return 3;
    DirectInput8Create(instance, DIRECTINPUT_VERSION, IID_IDirectInput8W, reinterpret_cast<void**>(&di),
                       nullptr);
    controls();
    scan();
    show("USB input diagnostics\r\n\r\n1. Choose a device and press Capture.\r\n2. Exercise its controls, "
         "including releases.\r\n3. Stop and save a summary, or export a full trace for offline "
         "comparison.\r\n\r\nInput only. No driver installation or uploads. A visible device does not "
         "guarantee game support.");
    if (!wcscmp(args, L"--smoke-test")) {
        for (auto b : buttons)
            if (!b)
                return 5;
        Trace a, b;
        BYTE data[] = {0, 1, 2};
        a.key = "1234:5678:0001:0005";
        a.layout = "0003:0000:0000:0000:0000";
        a.objects = "-";
        a.add(0, Read, data, 3);
        if (!decode(encode(a), b) || compare(a, b).find("Identical sequence") == std::string::npos)
            return 4;
        DestroyWindow(window);
    } else {
        ShowWindow(window, cmd);
        SetFocus(picker);
    }
    MSG msg{};
    ULONGLONG refresh = 0;
    while (true) {
        for (unsigned i = 0; i < 128 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); i++) {
            if (msg.message == WM_QUIT) {
                if (di)
                    di->Release();
                CloseHandle(readOp.hEvent);
                DeleteObject(font);
                return 0;
            }
            if (!IsDialogMessageW(window, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (recording && now() >= seconds * 1000000)
            stop();
        if (recording) {
            pump();
            poll();
            trace.elapsed = now();
            if (trace.full || trace.removed || trace.elapsed >= seconds * 1000000)
                stop();
            else if (GetTickCount64() >= refresh) {
                refresh = GetTickCount64() + 200;
                std::ostringstream text;
                text << "Recording   " << trace.elapsed / 1000000 << " / 30 seconds\r\n\r\n";
                for (unsigned i = 0; i < Streams; i++) {
                    text << names[i] << "    " << trace.counts[i];
                    if (trace.errors[i])
                        text << "    unavailable (0x" << std::hex << trace.errors[i] << std::dec << ")";
                    text << "\r\n";
                }
                for (int i = 0; i < Streams; i++) {
                    if (!trace.counts[i])
                        continue;
                    auto it = std::find_if(trace.events.rbegin(), trace.events.rend(),
                                           [i](const Event& e) { return int(e.api) == i; });
                    text << "\r\nLatest " << names[i] << " (up to 32 bytes)\r\n"
                         << it->hex.substr(0, 64) << "\r\n";
                }
                show(text.str());
            }
        }
        MsgWaitForMultipleObjectsEx(pending ? 1 : 0, &readOp.hEvent, recording ? 4 : INFINITE, QS_ALLINPUT,
                                    MWMO_INPUTAVAILABLE);
    }
}
