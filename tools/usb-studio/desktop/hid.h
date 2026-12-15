// SPDX-License-Identifier: GPL-3.0-or-later
// Report descriptor parser, Playden passthrough check, DirectInput map and input
// observer. Plain C++17 so the Playden host suite can test it without Qt.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace hid {
enum {
    MaxDescriptor = 4096,
    MaxReportBytes = 1024, // a whole report, report ID included
    MaxStack = 32,
    MaxFields = 16384,     // all fields of a descriptor, every report and type
    MaxArrayUsages = 1024, // usages one array item can select
    MaxObjects = 4096      // DirectInput objects Studio models
};
enum class Main { Input, Output, Feature };
enum class Kind { Button, Axis, Hat, Array, Vendor, Padding };

struct Collection {
    uint8_t type;
    uint16_t page, usage;
};
// One usage entry as Wine's hidparse keeps it: a single usage or one range.
struct Usage {
    uint16_t page, min, max;
};
// One main item, in descriptor order.
struct Item {
    Main main;
    uint8_t report;
    uint32_t bit;  // offset of the first field, after the report ID byte
    uint32_t size; // bits per field
    uint32_t count;
    uint32_t flags; // main item data: 1 constant, 2 variable, 4 relative, 0x40 null state
    int64_t min, max;
    std::vector<Usage> usages;
    std::vector<Collection> path;
    bool variable() const { return flags & 2; }
    bool constant() const { return flags & 1; }
};
// One field slot of a main item: a variable value or one array slot.
struct Field {
    Main main;
    uint8_t report;
    uint32_t bit, size;
    uint16_t page, usage, usageMax; // array slots: first and last selectable usage
    int64_t min, max;
    uint32_t flags;
    int item, slot;
    Kind kind;
    bool variable() const { return flags & 2; }
    bool relative() const { return flags & 4; }
    bool nullState() const { return flags & 0x40; }
};
struct Layout {
    bool ok = false;
    std::string error; // why parsing stopped, or a warning when ok
    std::vector<Item> items;
    std::vector<Field> inputs, outputs, features;
    std::map<uint8_t, uint32_t> inputBits;         // per report ID, without the ID byte
    std::map<uint8_t, std::vector<int>> byReport;  // input field indexes per report ID
    std::map<int, std::vector<Usage>> arrayUsages; // input array item: usages in index order
    std::vector<Collection> applications;
    bool numbered = false, pushPop = false, longItems = false;
    unsigned inputBytes(uint8_t id) const {
        auto it = inputBits.find(id);
        return it == inputBits.end() ? 0 : (it->second + 7) / 8 + (id != 0);
    }
};

inline int64_t signExtend(uint32_t v, unsigned bytes) {
    if (!bytes || bytes >= 4)
        return int32_t(v);
    unsigned bits = bytes * 8;
    return (v & (1u << (bits - 1))) ? int64_t(v) - (int64_t(1) << bits) : int64_t(v);
}

inline Kind classify(const Item& item, uint16_t page, uint16_t usage) {
    if (item.usages.empty() || item.constant() || (!page && !usage))
        return Kind::Padding;
    if (page >= 0xff00 || item.size > 32)
        return Kind::Vendor;
    if (!item.variable())
        return Kind::Array;
    if (page == 9 || item.size == 1)
        return Kind::Button;
    if (page == 1 && usage == 0x39)
        return Kind::Hat;
    return Kind::Axis;
}

// The usages an array item selects, in index order (Logical Minimum selects the first).
inline std::vector<Usage> arrayList(const std::vector<Usage>& usages) {
    std::vector<Usage> list;
    for (auto& u : usages)
        for (uint32_t v = u.min; v <= u.max && list.size() < MaxArrayUsages; v++)
            list.push_back({u.page, uint16_t(v), uint16_t(v)});
    return list;
}

// Usages follow Wine's hidparse: a range replaces the usages before it, and a
// usage after a range starts a new list. Ordinary descriptors behave as the spec says.
inline Layout parse(const uint8_t* p, size_t n) {
    Layout l;
    if (n > MaxDescriptor) {
        l.error = "Report descriptor longer than 4096 bytes";
        return l;
    }
    struct Globals {
        uint16_t page = 0;
        uint32_t min = 0, max = 0, size = 0, count = 0;
        unsigned minBytes = 0, maxBytes = 0;
        uint8_t report = 0;
    } g;
    std::vector<Globals> stack;
    std::vector<Usage> usages;
    bool range = false;
    std::vector<Collection> path;
    std::map<std::pair<int, uint8_t>, uint32_t> bits;
    size_t fields = 0;
    auto locals = [&] {
        usages.clear();
        range = false;
    };
    for (size_t i = 0; i < n;) {
        unsigned tag = p[i++];
        if (tag == 0xfe) {
            if (n - i < 2 || n - i - 2 < p[i]) {
                l.error = "Descriptor ends inside a long item";
                return l;
            }
            l.longItems = true;
            i += 2 + p[i];
            continue;
        }
        unsigned len = tag & 3;
        if (len == 3)
            len = 4;
        if (len > n - i) {
            l.error = "Descriptor ends inside an item";
            return l;
        }
        uint32_t v = 0;
        for (unsigned j = 0; j < len; j++)
            v |= uint32_t(p[i++]) << (8 * j);
        uint16_t page = len == 4 ? uint16_t(v >> 16) : g.page;
        switch (tag & 0xfc) {
        case 0x04: g.page = uint16_t(v); break;
        case 0x14: g.min = v, g.minBytes = len; break;
        case 0x24: g.max = v, g.maxBytes = len; break;
        case 0x74: g.size = v; break;
        case 0x94: g.count = v; break;
        case 0x84:
            if (!v || v > 255) {
                l.error = "Report ID outside 1 to 255";
                return l;
            }
            g.report = uint8_t(v);
            l.numbered = true;
            break;
        case 0xa4:
            l.pushPop = true;
            if (stack.size() == MaxStack) {
                l.error = "Too many nested Push items";
                return l;
            }
            stack.push_back(g);
            break;
        case 0xb4:
            l.pushPop = true;
            if (stack.empty()) {
                l.error = "Pop without Push";
                return l;
            }
            g = stack.back();
            stack.pop_back();
            break;
        case 0x08:
            if (range)
                usages.clear();
            range = false;
            if (usages.size() < 256)
                usages.push_back({page, uint16_t(v), uint16_t(v)});
            break;
        case 0x18:
            if (!range)
                usages.assign(1, {page, uint16_t(v), 0});
            else
                usages[0].page = page, usages[0].min = uint16_t(v);
            range = true;
            break;
        case 0x28:
            if (!range)
                usages.assign(1, {page, 0, uint16_t(v)});
            else
                usages[0].page = page, usages[0].max = uint16_t(v);
            range = true;
            break;
        case 0xa0: {
            if (path.size() == MaxStack) {
                l.error = "Collections nested too deeply";
                return l;
            }
            Collection c{uint8_t(v), usages.empty() ? g.page : usages[0].page,
                         usages.empty() ? uint16_t(0) : usages[0].min};
            if (path.empty())
                l.applications.push_back(c);
            path.push_back(c);
            locals();
            break;
        }
        case 0xc0:
            if (path.empty()) {
                l.error = "End Collection without a collection";
                return l;
            }
            path.pop_back();
            locals();
            break;
        case 0x80:
        case 0x90:
        case 0xb0: {
            Main main = (tag & 0xfc) == 0x80 ? Main::Input
                        : (tag & 0xfc) == 0x90 ? Main::Output
                                               : Main::Feature;
            auto& total = bits[{int(main), g.report}];
            uint64_t add = uint64_t(g.size) * g.count;
            if (total + add + (g.report ? 8 : 0) > MaxReportBytes * 8) {
                l.error = "Report " + std::to_string(g.report) + " is longer than 1024 bytes";
                return l;
            }
            uint32_t fieldCount = g.size ? g.count : 0;
            if (fields + fieldCount > MaxFields) {
                l.error = "Descriptor declares more than 16384 fields";
                return l;
            }
            fields += fieldCount;
            Item item{main, g.report, total, g.size, g.count, v, 0, 0, usages, path};
            // A negative Logical Minimum makes the range signed; otherwise it is unsigned.
            item.min = signExtend(g.min, g.minBytes);
            item.max = item.min < 0 ? signExtend(g.max, g.maxBytes) : int64_t(g.max);
            total += uint32_t(add);
            if (main == Main::Input && add)
                l.inputBits[g.report] = total;
            int index = int(l.items.size());
            auto& out = main == Main::Input    ? l.inputs
                        : main == Main::Output ? l.outputs
                                               : l.features;
            std::vector<Usage> list;
            if (!item.variable() && !usages.empty()) {
                list = arrayList(usages);
                if (main == Main::Input)
                    l.arrayUsages[index] = list;
            }
            for (uint32_t j = 0; j < fieldCount; j++) {
                Field f{main, g.report, item.bit + j * g.size, g.size, 0, 0, 0, item.min,
                        item.max, v, index, int(j), Kind::Padding};
                if (!list.empty()) {
                    f.page = list.front().page;
                    f.usage = list.front().min;
                    f.usageMax = list.back().min;
                } else if (!usages.empty()) {
                    if (range) {
                        auto& u = usages[0];
                        f.page = u.page;
                        f.usage = uint16_t(u.min + j <= u.max ? u.min + j : u.max);
                    } else {
                        auto& u = usages[j < usages.size() ? j : usages.size() - 1];
                        f.page = u.page;
                        f.usage = u.min;
                    }
                    f.usageMax = f.usage;
                }
                f.kind = classify(item, f.page, f.usage);
                if (main == Main::Input)
                    l.byReport[g.report].push_back(int(out.size()));
                out.push_back(f);
            }
            l.items.push_back(std::move(item));
            locals();
            break;
        }
        default:
            break; // physical, unit, designator, string and delimiter items
        }
    }
    l.ok = true;
    if (!path.empty())
        l.error = "A collection is not closed";
    return l;
}

// ---------------------------------------------------------------------------
// Would Playden pass this device through?
//
// Mirrors prospero-win wine/ps5/input/pw_usb_hid.c at the pin in
// dependencies.lock.json (48a8b0a1): reports() for the report descriptor, and
// pw_usb_hid_open_all(), find_interface() and reserved() for the device. Keep every
// rule in this one function. The Playden host test usb_studio_hid (tests/usb_studio_hid_test.cpp
// with tests/usb_studio_pw_contract.c) compiles the pinned pw_usb_hid.c and compares
// verdicts, so it fails when prospero-win changes a descriptor rule.
// ---------------------------------------------------------------------------
enum { PwPacketMax = 1024, PwDescriptorMax = 4096 };
struct Passthrough {
    enum Result { Pass, Skip, Unchecked } result = Unchecked;
    std::string rule;                    // the first failed rule, for Skip
    std::vector<std::string> notChecked; // rules the desktop could not run
    unsigned largestReport = 0;          // bytes, including any report ID
};
inline std::string hex4(unsigned v) {
    char b[8];
    std::snprintf(b, sizeof b, "%04X", v & 0xffff);
    return b;
}
// Devices reserved() lets through even though the PS5 attached its own driver.
inline bool pwDriverExempt(uint16_t vid, uint16_t pid) {
    return (vid == 0x1209 && pid == 0x4f54) ||
           (vid == 0xcafe && (pid == 0x4c10 || pid == 0x4c15 || pid == 0x4c20));
}
// packetSize: the interrupt IN endpoint's wMaxPacketSize, or 0 when unknown.
// vid: 0 when the device is unknown (an imported capture without its IDs).
inline Passthrough passthrough(const uint8_t* d, size_t length, unsigned packetSize = 0,
                               uint16_t vid = 0, uint16_t pid = 0) {
    Passthrough r;
    auto skip = [&](std::string why) {
        r.result = Passthrough::Skip;
        r.rule = std::move(why);
        return r;
    };
    if (vid == 0x054c)
        return skip("Sony devices are left to the PS5");
    if (!length)
        return skip("No report descriptor");
    if (length > PwDescriptorMax)
        return skip("Report descriptor longer than 4096 bytes");
    if (packetSize > PwPacketMax)
        return skip("Endpoint packets larger than 1024 bytes");
    uint32_t page = 0, usage = 0, size = 0, count = 0, id = 0, minimum = 0;
    unsigned depth = 0, apps = 0, inputs = 0;
    bool range = false, control = false, pointer = false;
    std::vector<uint32_t> bits(256, 0);
    for (size_t i = 0; i < length;) {
        unsigned tag = d[i++], n = tag & 3;
        uint32_t v = 0;
        if (n == 3)
            n = 4;
        if (tag == 0xfe)
            return skip("Uses a long item");
        if (n > length - i)
            return skip("Descriptor ends inside an item");
        for (unsigned j = 0; j < n; j++)
            v |= uint32_t(d[i++]) << (8 * j);
        switch (tag & 0xfc) {
        case 0x04:
            if (v > 0xffff)
                return skip("Usage page above 0xFFFF");
            page = v;
            break;
        case 0x08:
        case 0x18:
        case 0x28: {
            unsigned group = n == 4 ? v >> 16 : page, code = v & 0xffff;
            if (!depth) {
                if (usage)
                    return skip("Two top-level usages before a collection");
                if (group != 1 || (tag & 0xfc) != 0x08)
                    return skip("Top-level usage is not on the Generic Desktop page");
                if (code != 4 && code != 5)
                    return skip("Top-level application is not a joystick or game pad");
                usage = code;
            }
            // Only controller controls: a game pad application could otherwise carry
            // keys, consumer controls or system usages.
            if (group == 1) {
                if (code != 1 && code != 4 && code != 5 && !(code >= 0x30 && code <= 0x3e) &&
                    !(code >= 0x90 && code <= 0x93))
                    return skip("Uses Generic Desktop usage 0x" + hex4(code) + ", which isn't a controller control");
            } else if (group != 2 && group != 4 && group != 5 && group != 9)
                return skip("Uses a usage on page 0x" + hex4(group) + ", which isn't a controller page");
            if (depth && group == 1 && code < 0x30) {
                if (code != 1)
                    return skip("Nests a joystick or game pad usage");
                pointer = true;
            } else
                control = true;
            if ((tag & 0xfc) == 0x18) {
                if (range || (group == 1 && code < 0x30))
                    return skip("Usage range Playden can't follow");
                minimum = (group << 16) | code;
                range = true;
            } else if ((tag & 0xfc) == 0x28) {
                if (!range || (minimum >> 16) != group || code < (minimum & 0xffff) ||
                    (group == 1 && (minimum & 0xffff) <= 0x3e && code >= 0x90))
                    return skip("Usage range Playden can't follow");
                range = false;
            }
            break;
        }
        case 0xa0:
            if (!depth) {
                if (apps++)
                    return skip("More than one top-level collection");
                if (v != 1)
                    return skip("Top-level collection is not an application");
                if (!usage)
                    return skip("Top-level application is not a joystick or game pad");
            } else if (v != 0 && v != 2)
                return skip("Nested collection is not physical or logical");
            depth++;
            break;
        case 0xc0:
            if (!depth)
                return skip("End Collection without a collection");
            depth--;
            break;
        case 0x74: size = v; break;
        case 0x94: count = v; break;
        case 0x84:
            if (!v || v > 255)
                return skip("Report ID outside 1 to 255");
            if (bits[0])
                return skip("Report ID after input without a report ID");
            id = v;
            break;
        case 0x14: case 0x24: case 0x34: case 0x44: case 0x54: case 0x64:
        case 0x90: case 0xb0: break; // ranges, units, output and feature
        case 0xa4:
        case 0xb4: return skip("Uses Push or Pop");
        default: {
            char text[8];
            std::snprintf(text, sizeof(text), "0x%02X", tag);
            return skip(std::string("Uses item ") + text + ", which Playden doesn't accept");
        }
        case 0x80:
            if (pointer)
                return skip("An input field uses the Pointer usage");
            if (!(v & 1) && !control)
                return skip("An input field has no controller usage");
            if (!(v & 1) && !(v & 2))
                return skip("An input field is an array");
            if (!depth)
                return skip("Input item outside a collection");
            if (!size || size > 32)
                return skip("Input field size outside 1 to 32 bits");
            if (!count || count > PwPacketMax * 8 || bits[id] + size * count > PwPacketMax * 8)
                return skip("Input report longer than 1024 bytes");
            bits[id] += size * count;
            inputs++;
            break;
        }
        if (!(tag & 0x0c)) { // main items consume local usages
            if (range)
                return skip("Usage range Playden can't follow");
            control = pointer = false;
            usage = 0;
        }
    }
    if (depth)
        return skip("A collection is not closed");
    if (!inputs)
        return skip("No input items");
    for (unsigned i = 0; i < 256; i++) {
        if (!bits[i])
            continue;
        unsigned bytes = (bits[i] + 7) / 8 + (i != 0);
        if (bytes > r.largestReport)
            r.largestReport = bytes;
        // No endpoint carries more than 1024 bytes, so this fails whatever its size.
        if (bytes > (packetSize ? packetSize : unsigned(PwPacketMax)))
            return skip("Report " + std::to_string(i) + " needs " + std::to_string(bytes) +
                        " bytes, more than the endpoint's " +
                        (packetSize ? std::to_string(packetSize) + "-byte" : std::string("largest")) +
                        " packets");
    }
    // The desktop HID APIs don't expose the USB descriptors pw_usb_hid_open_all() and
    // find_interface() read, nor whether the PS5 attaches its own driver.
    r.notChecked = {"device class 0, HID or miscellaneous, with one configuration",
                    "exactly one HID interface, alternate setting 0, no boot subclass or protocol",
                    "interrupt IN endpoint with 1 to 1024-byte packets"};
    if (packetSize)
        r.notChecked.pop_back();
    else
        r.notChecked.push_back("every report fits one endpoint packet (largest is " +
                               std::to_string(r.largestReport) + " bytes)");
    if (!pwDriverExempt(vid, pid))
        r.notChecked.push_back("the PS5 has no driver of its own on it (Playden skips driver-backed "
                               "devices other than EdgeTX radios, 1209:4F54)");
    r.result = r.notChecked.empty() ? Passthrough::Pass : Passthrough::Unchecked;
    return r;
}

// ---------------------------------------------------------------------------
// DirectInput, as Wine 11.17 (490f6d5d, the revision prospero-win builds) reports a
// HID joystick through dlls/dinput/joystick_hid.c to a game reading DIJOYSTATE2.
// - dlls/hidparse.sys: each Input item gives one caps entry per usage entry, stored in
//   reverse declaration order. 1-bit and array fields are buttons. Vendor pages and
//   fields without a usage give no objects.
// - enum_objects(): value objects first (caps order, usage_min..usage_max), then buttons.
// - object_usage_to_guid() picks the GUID; c_dfDIJoystick2 slots then take the first
//   unclaimed object with that GUID (device.c match_device_object()). The velocity,
//   acceleration and force slider rows reuse the DIJOFS_SLIDER offsets.
// - device.c enum_objects_count() keeps the report ID of the first object; only that
//   report updates the state. Buttons are read by Button page usage, 1 to 127.
// ---------------------------------------------------------------------------
enum class Guid { X, Y, Z, Rx, Ry, Rz, Slider, Pov, Button, Unknown };
inline Guid wineGuid(uint16_t page, uint16_t usage, bool button) {
    if (button)
        return page == 9 ? Guid::Button : Guid::Unknown;
    if (page == 2) {
        switch (usage) {
        case 0xc8: return Guid::X;      // steering
        case 0xc4: return Guid::Y;      // accelerator
        case 0xc5:                      // brake
        case 0xba: return Guid::Rz;     // rudder
        case 0xbb: return Guid::Slider; // throttle
        }
    } else if (page == 1) {
        switch (usage) {
        case 0x30: return Guid::X;
        case 0x31: return Guid::Y;
        case 0x32:
        case 0x38: return Guid::Z; // Z, Wheel
        case 0x33: return Guid::Rx;
        case 0x34: return Guid::Ry;
        case 0x35: return Guid::Rz;
        case 0x36:
        case 0x37: return Guid::Slider; // Slider, Dial
        case 0x39: return Guid::Pov;
        }
    }
    return Guid::Unknown;
}
struct DirectInput {
    std::map<std::pair<int, int>, std::string> variables; // variable fields: (item, slot)
    std::map<std::pair<int, int>, std::string> array; // array items: (item, usage index)
    int stateReport = -1;                             // the report Wine reads, -1 none
    bool truncated = false;                           // more objects than MaxObjects
};
inline DirectInput directInput(const Layout& l) {
    struct Object {
        int item, key;
        bool isArray;
        uint16_t page, usage;
        uint8_t report;
        Guid guid;
        bool button, pov;
        bool claimed = false;
        std::string member;
    };
    DirectInput out;
    std::vector<Object> values, buttons;
    auto add = [&](const Object& o) {
        if (values.size() + buttons.size() >= MaxObjects) {
            out.truncated = true;
            return;
        }
        (o.button ? buttons : values).push_back(o);
    };
    for (int pass = 0; pass < 2; pass++) {
        for (int index = 0; index < int(l.items.size()); index++) {
            auto& item = l.items[index];
            if (item.main != Main::Input || !item.count || !item.size || item.usages.empty())
                continue;
            bool button = item.size == 1 || !item.variable();
            if (button != (pass == 1))
                continue;
            // Array keys index the usage list front to back.
            std::vector<int> start;
            int next = 0;
            for (auto& u : item.usages) {
                start.push_back(next);
                next += u.max >= u.min ? u.max - u.min + 1 : 0;
            }
            int entries = int(item.usages.size());
            for (int e = entries - 1; e >= 0 && !out.truncated; e--) {
                auto& u = item.usages[e];
                if (!u.page && !u.min && !u.max)
                    continue;
                for (uint32_t usage = u.min; usage <= u.max && !out.truncated; usage++) {
                    int key;
                    if (!item.variable())
                        key = start[e] + int(usage - u.min);
                    else if (u.max > u.min)
                        key = int(usage - u.min); // a range: one slot per usage
                    else
                        key = e; // single usages: one slot each
                    if (item.variable() && key >= int(item.count))
                        key = -1; // an object without a field
                    if (u.page >= 0xff00 || u.page == 0x0f)
                        continue; // vendor and force-feedback pages give no state objects
                    auto guid = wineGuid(u.page, uint16_t(usage), button);
                    add({index, key, !item.variable(), u.page, uint16_t(usage), item.report, guid,
                         button, guid == Guid::Pov});
                }
            }
        }
    }
    auto claim = [](std::vector<Object>& list, Guid guid, bool pov) -> Object* {
        for (auto& o : list)
            if (!o.claimed && o.guid == guid && o.pov == pov)
                return o.claimed = true, &o;
        return nullptr;
    };
    auto name = [](Object* o, std::string member) {
        if (o)
            o->member = std::move(member);
    };
    static const char* axes[] = {"X", "Y", "Z", "Rx", "Ry", "Rz"};
    for (int i = 0; i < 6; i++)
        name(claim(values, Guid(i), false), std::string("l") + axes[i]);
    for (int i = 0; i < 2; i++)
        name(claim(values, Guid::Slider, false), "rglSlider[" + std::to_string(i) + "]");
    for (int i = 0; i < 4; i++)
        name(claim(values, Guid::Pov, true), "rgdwPOV[" + std::to_string(i) + "]");
    int b = 0;
    for (auto& o : buttons)
        if (b < 128) {
            o.claimed = true;
            o.member = "rgbButtons[" + std::to_string(b) + "]" + (b >= 32 ? " (DIJOYSTATE2 only)" : "");
            b++;
        }
    for (const char* aspect : {"V", "A", "F"}) {
        for (int i = 0; i < 6; i++)
            name(claim(values, Guid(i), false), std::string("l") + aspect + axes[i]);
        for (int i = 0; i < 2; i++)
            name(claim(values, Guid::Slider, false),
                 "rglSlider[" + std::to_string(i) + "] (shared with another slider)");
    }
    // Wine keeps the report ID of the first object it counts.
    for (auto* list : {&values, &buttons})
        for (auto& o : *list)
            if (out.stateReport < 0 || (!out.stateReport && o.report))
                out.stateReport = o.report;
    for (auto* list : {&values, &buttons})
        for (auto& o : *list) {
            std::string member = o.member;
            if (!o.claimed)
                member = o.guid == Guid::Unknown && !o.button ? "none (Wine names it an unknown axis)"
                                                              : "none (no DIJOYSTATE2 slot left)";
            else if (o.report != out.stateReport)
                member += ", never updated: Wine reads only report " + std::to_string(out.stateReport);
            else if (o.button && (o.page != 9 || !o.usage || o.usage >= 128))
                member += ", never updated: Wine reads Button usages 1 to 127";
            if (o.key >= 0)
                (o.isArray ? out.array : out.variables)[{o.item, o.key}] = member;
        }
    return out;
}
// The member for one input field.
inline std::string directInput(const DirectInput& map, const Layout& l, const Field& f) {
    if (f.kind == Kind::Padding)
        return "";
    if (f.page >= 0xff00)
        return "none (vendor page)";
    if (f.kind == Kind::Array) {
        auto it = l.arrayUsages.find(f.item);
        if (it == l.arrayUsages.end() || it->second.empty())
            return "";
        auto first = map.array.find({f.item, 0});
        auto last = map.array.find({f.item, int(it->second.size()) - 1});
        if (first == map.array.end() || last == map.array.end())
            return map.truncated ? "none (more objects than Studio models)" : "";
        return first->second == last->second ? first->second : first->second + " to " + last->second;
    }
    auto it = map.variables.find({f.item, f.slot});
    if (it != map.variables.end())
        return it->second;
    return map.truncated ? "none (more objects than Studio models)" : "none (repeats this usage)";
}
inline std::string arrayTarget(const DirectInput& map, int item, int index) {
    auto it = map.array.find({item, index});
    return it == map.array.end() ? "none" : it->second;
}

// ---------------------------------------------------------------------------
// Names for standard usages. Never device-specific, never typed by the player.
// ---------------------------------------------------------------------------
inline std::string usageName(uint16_t page, uint16_t usage) {
    if (page == 9)
        return "Button " + std::to_string(usage);
    if (page == 1) {
        static const char* desktop[] = {"X",      "Y",     "Z",     "Rx",    "Ry",    "Rz",
                                        "Slider", "Dial",  "Wheel", "Hat",   nullptr, "Start",
                                        "Select", nullptr, nullptr, nullptr, "Vx",    "Vy",
                                        "Vz",     "Vbrx",  "Vbry",  "Vbrz",  "Vno"};
        if (usage >= 0x30 && usage <= 0x46 && desktop[usage - 0x30])
            return desktop[usage - 0x30];
        if (usage >= 0x90 && usage <= 0x93) {
            static const char* dpad[] = {"D-pad up", "D-pad down", "D-pad right", "D-pad left"};
            return dpad[usage - 0x90];
        }
    }
    if (page == 2) {
        switch (usage) {
        case 0xb0: return "Aileron";
        case 0xb8: return "Elevator";
        case 0xba: return "Rudder";
        case 0xbb: return "Throttle";
        case 0xc4: return "Accelerator";
        case 0xc5: return "Brake";
        case 0xc6: return "Clutch";
        case 0xc8: return "Steering";
        }
    }
    return hex4(page) + ":" + hex4(usage);
}
inline const char* kindName(Kind k) {
    static const char* names[] = {"button", "axis", "hat", "array", "vendor", "padding"};
    return names[int(k)];
}

// ---------------------------------------------------------------------------
// Observed input: current value, seen range and changes per field, and per-byte
// statistics for every report. Reads never go past a report's bytes.
// ---------------------------------------------------------------------------
struct Stat {
    int64_t value = 0, low = 0, high = 0;
    uint32_t changes = 0;
    bool any = false;
    void add(int64_t v) {
        if (!any) {
            value = low = high = v;
            any = true;
            return;
        }
        changes += v != value;
        value = v;
        low = v < low ? v : low;
        high = v > high ? v : high;
    }
    bool seen() const { return changes > 0; }
};
struct ByteStat {
    Stat stat;
    uint64_t changedAt = 0; // report number of the last change
};
// A hat value as one of 8 directions (0 north, clockwise) or -1 for the centre.
inline int hatDirection(const Field& f, int64_t v) {
    int64_t span = f.max - f.min + 1;
    if (v < f.min || v > f.max || (span != 8 && span != 4))
        return -1;
    return int((v - f.min) * (span == 4 ? 2 : 1));
}
// A Button page usage selected by a button array.
struct ArrayButton {
    int item, index; // index in the item's usage list
    uint16_t usage;
    Stat stat;
};
struct Observer {
    std::shared_ptr<const Layout> layout; // shared by snapshots
    std::vector<Stat> fields;
    std::vector<uint16_t> hats; // seen directions, bit 8 is the centre
    std::vector<ArrayButton> arrayButtons;
    std::map<int, std::vector<ByteStat>> bytes; // by report ID, -1 when unnumbered
    uint64_t reports = 0;
    enum { MaxByteReports = 32, MaxArrayButtons = 1024 };

    Observer() : Observer(Layout()) {}
    explicit Observer(Layout l) {
        if (!l.ok) {
            l.inputs.clear();
            l.byReport.clear();
            l.arrayUsages.clear();
        }
        layout = std::make_shared<const Layout>(std::move(l));
        fields.resize(layout->inputs.size());
        hats.resize(layout->inputs.size());
        for (auto& [item, list] : layout->arrayUsages)
            for (int i = 0; i < int(list.size()) && arrayButtons.size() < MaxArrayButtons; i++)
                if (list[i].page == 9)
                    arrayButtons.push_back({item, i, list[i].min, {}});
    }
    static bool read(const uint8_t* p, size_t n, uint32_t bit, uint32_t size, uint32_t& out) {
        if (!size || size > 32 || bit + uint64_t(size) > uint64_t(n) * 8)
            return false;
        out = 0;
        for (uint32_t k = 0; k < size; k++) {
            uint32_t pos = bit + k;
            out |= uint32_t((p[pos / 8] >> (pos % 8)) & 1) << k;
        }
        return true;
    }
    static int64_t value(const Field& f, uint32_t raw) {
        if (f.min < 0 && f.size < 32 && (raw & (1u << (f.size - 1))))
            return int64_t(raw) - (int64_t(1) << f.size);
        return f.min < 0 && f.size == 32 ? int64_t(int32_t(raw)) : int64_t(raw);
    }
    void feed(const uint8_t* p, size_t n) {
        if (!n)
            return;
        reports++;
        int key = layout->numbered ? p[0] : -1;
        uint8_t id = layout->numbered ? p[0] : 0;
        // Windows pads numbered reports to the longest one; keep only declared bytes.
        size_t count = n < MaxReportBytes ? n : MaxReportBytes;
        if (unsigned declared = layout->inputBytes(id); declared && declared < count)
            count = declared;
        auto it = bytes.find(key);
        if (it == bytes.end() && bytes.size() < MaxByteReports)
            it = bytes.emplace(key, std::vector<ByteStat>()).first;
        if (it != bytes.end()) {
            auto& list = it->second;
            if (list.size() < count)
                list.resize(count);
            for (size_t i = 0; i < count; i++) {
                auto before = list[i].stat.changes;
                list[i].stat.add(p[i]);
                if (list[i].stat.changes != before)
                    list[i].changedAt = reports;
            }
        }
        auto fieldsOf = layout->byReport.find(id);
        if (fieldsOf == layout->byReport.end())
            return;
        const uint8_t* body = p + (layout->numbered ? 1 : 0);
        size_t size = n - (layout->numbered ? 1 : 0);
        std::map<int, std::set<int>> pressed; // array item: usage indexes held
        std::set<int> incomplete;             // array items missing a slot
        for (int i : fieldsOf->second) {
            auto& f = layout->inputs[i];
            uint32_t raw;
            if (f.kind == Kind::Padding)
                continue;
            if (!read(body, size, f.bit, f.size, raw)) {
                if (f.kind == Kind::Array)
                    incomplete.insert(f.item);
                continue;
            }
            auto v = value(f, raw);
            fields[i].add(v);
            if (f.kind == Kind::Hat) {
                int d = hatDirection(f, v);
                hats[i] |= uint16_t(d < 0 ? 0x100 : 1u << d);
            } else if (f.kind == Kind::Array) {
                auto& slot = pressed[f.item];
                if (v >= f.min && v <= f.max)
                    slot.insert(int(v - f.min));
            }
        }
        // Update an array's buttons only when every slot of it arrived.
        for (auto& b : arrayButtons) {
            auto held = pressed.find(b.item);
            if (held != pressed.end() && !incomplete.count(b.item))
                b.stat.add(held->second.count(b.index) ? 1 : 0);
        }
    }
    // Controls that a player can move, for the coverage line.
    struct Coverage {
        unsigned buttons = 0, buttonsSeen = 0, axes = 0, axesSeen = 0, hatDirections = 0,
                 hatSeen = 0;
    };
    Coverage coverage() const {
        Coverage c;
        for (size_t i = 0; i < layout->inputs.size(); i++) {
            auto& f = layout->inputs[i];
            if (f.kind == Kind::Button) {
                c.buttons++;
                c.buttonsSeen += fields[i].seen();
            } else if (f.kind == Kind::Axis) {
                c.axes++;
                c.axesSeen += fields[i].seen();
            } else if (f.kind == Kind::Hat) {
                int64_t span = f.max - f.min + 1;
                c.hatDirections += span == 4 ? 4 : 8;
                for (unsigned d = 0; d < 8; d++)
                    c.hatSeen += (hats[i] >> d) & 1;
            }
        }
        for (auto& b : arrayButtons) {
            c.buttons++;
            c.buttonsSeen += b.stat.high > 0;
        }
        return c;
    }
    // Reports shown as bytes: vendor fields, no decodable control, or not declared.
    bool byteGrid(int key) const {
        if (layout->inputs.empty() || (key < 0 && layout->numbered))
            return true;
        uint8_t id = key < 0 ? 0 : uint8_t(key);
        auto it = layout->byReport.find(id);
        if (it == layout->byReport.end())
            return true;
        bool decodable = false;
        for (int i : it->second) {
            auto kind = layout->inputs[i].kind;
            if (kind == Kind::Vendor)
                return true;
            decodable = decodable || kind != Kind::Padding;
        }
        return !decodable;
    }
};

inline std::string coverageText(const Observer::Coverage& c) {
    std::vector<std::string> parts;
    if (c.buttons)
        parts.push_back(std::to_string(c.buttonsSeen) + " of " + std::to_string(c.buttons) +
                        " buttons");
    if (c.axes)
        parts.push_back(std::to_string(c.axesSeen) + " of " + std::to_string(c.axes) + " axes");
    if (c.hatDirections)
        parts.push_back((c.hatDirections > 8 ? "hats " : "hat ") + std::to_string(c.hatSeen) +
                        " of " + std::to_string(c.hatDirections) + " directions");
    if (parts.empty())
        return "No buttons, axes or hats to decode.";
    std::string s = "Seen ";
    for (size_t i = 0; i < parts.size(); i++)
        s += (i ? ", " : "") + parts[i];
    return s;
}
} // namespace hid
