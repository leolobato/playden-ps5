// SPDX-License-Identifier: GPL-3.0-or-later
#include "../tools/usb-studio/desktop/hid.h"
#include <cstdio>
#include <cstring>
#include <string>

extern "C" int pw_contract_reports(const uint8_t* descriptor, unsigned length, unsigned packet_size, uint16_t vid,
                                   uint16_t pid);

#define CHECK(condition)                                                                                     \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #condition);                           \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (false)

using Bytes = std::vector<uint8_t>;
static Bytes hex(const char* text) {
    std::string s;
    for (; *text; text++)
        if (*text != ' ')
            s += *text;
    Bytes b;
    for (size_t i = 0; i + 1 < s.size(); i += 2)
        b.push_back(uint8_t(std::stoul(s.substr(i, 2), nullptr, 16)));
    return b;
}
static Bytes operator+(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}
static hid::Layout parse(const Bytes& b) { return hid::parse(b.data(), b.size()); }
static hid::Passthrough check(const Bytes& b, unsigned packet = 0, uint16_t vid = 0, uint16_t pid = 0) {
    return hid::passthrough(b.data(), b.size(), packet, vid, pid);
}
static const hid::Field* field(const hid::Layout& l, uint16_t page, uint16_t usage) {
    for (auto& f : l.inputs)
        if (f.page == page && f.usage == usage)
            return &f;
    return nullptr;
}
static std::string di(const hid::Layout& l, uint16_t page, uint16_t usage) {
    auto* f = field(l, page, usage);
    return f ? hid::directInput(hid::directInput(l), l, *f) : "missing";
}
// Radio report: 24 button bits, then eight 16-bit axes.
static Bytes radioReport(uint32_t buttons, int axis = -1, unsigned value = 1024) {
    Bytes r(19, 0);
    r[0] = uint8_t(buttons), r[1] = uint8_t(buttons >> 8), r[2] = uint8_t(buttons >> 16);
    for (int i = 0; i < 8; i++) {
        unsigned v = i == axis ? value : 1024;
        r[3 + 2 * i] = uint8_t(v), r[4 + 2 * i] = uint8_t(v >> 8);
    }
    return r;
}

int main() {
    // HID Lab "Radio" (EdgeTX Classic layout with a 2047 maximum), as in Studio's package test.
    const Bytes radio = hex("05010905a101a1000509190129181500250195187501810205010930093109320933093409350936"
                            "093716000026ff07751095088102c0c0");
    // EdgeTX 29673f6 radio/src/targets/common/arm/stm32/usbd_hid_joystick.c, the classic
    // HID_JOYSTICK_ReportDesc of 1209:4F54, with its 19-byte HID_IN_PACKET.
    const Bytes edgetx = hex("05010905a101a1000509190129181500250195187501810205010930093109320933093409350936"
                             "093716000026000875109508 8102c0c0");
    // HID Lab vendor counter and multi-collection layouts (vendor page 0xFF00, report IDs).
    const Bytes counter = hex("0600ff0901a101150026ff0075088501950809018102c0");
    const Bytes multi = hex("0600ff0901a101150026ff007508851095060901810285119513090181 02c0"
                            "0601ff0902a101150026ff007508852095 0e0901810285219 51f09018102c0");
    const Bytes keyboard = hex("05010906a101050719e029e715002501750195088102950175088101950625651900296581 00c0");
    // HID Lab "Instrument": seven buttons, one constant padding bit, then X.
    const Bytes instrument = hex("05010904a1010509190129071500250195077501810295018101050109302 6ff00750881 02c0");

    // ---- Parser -----------------------------------------------------------------------
    {
        auto l = parse(radio);
        CHECK(l.ok && l.error.empty() && !l.numbered && l.inputs.size() == 32);
        CHECK(l.applications.size() == 1 && l.applications[0].page == 1 && l.applications[0].usage == 5);
        CHECK(l.inputBytes(0) == 19);
        auto* b24 = field(l, 9, 24);
        CHECK(b24 && b24->bit == 23 && b24->size == 1 && b24->kind == hid::Kind::Button);
        auto* dial = field(l, 1, 0x37);
        CHECK(dial && dial->bit == 24 + 7 * 16 && dial->size == 16 && dial->min == 0 && dial->max == 2047);
        CHECK(dial->kind == hid::Kind::Axis && dial->variable() && !dial->relative());
        auto e = parse(edgetx);
        CHECK(e.ok && field(e, 1, 0x30)->max == 2048 && e.inputBytes(0) == 19);
    }
    {
        // Report IDs and two applications on vendor pages.
        auto l = parse(multi);
        CHECK(l.ok && l.numbered && l.applications.size() == 2);
        CHECK(l.inputBytes(0x10) == 7 && l.inputBytes(0x11) == 20 && l.inputBytes(0x20) == 15 &&
              l.inputBytes(0x21) == 32);
        CHECK(l.inputs.front().kind == hid::Kind::Vendor && l.inputs.front().report == 0x10);
        CHECK(l.inputs.back().report == 0x21 && l.inputs.back().bit == 30 * 8);
    }
    {
        // Push and Pop restore the globals; the X field after Pop is on Generic Desktop.
        auto l = parse(hex("05010904a101a40509190129081500250175019508810 2b4093015002 6ff00750895018102c0"));
        CHECK(l.ok && l.pushPop);
        auto* x = field(l, 1, 0x30);
        CHECK(x && x->bit == 8 && x->max == 255 && x->kind == hid::Kind::Axis);
        CHECK(!parse(hex("b4")).ok);
    }
    {
        // A button array: two 4-bit slots holding the pressed usage, 1..12.
        auto l = parse(hex("05010905a1010509190129 0c1501250c750495028100c0"));
        CHECK(l.ok && l.inputs.size() == 2);
        auto& slot = l.inputs[1];
        CHECK(slot.kind == hid::Kind::Array && slot.bit == 4 && slot.usage == 1 && slot.usageMax == 12);
        hid::Observer o(l);
        CHECK(o.arrayButtons.size() == 12);
        uint8_t none = 0, two = 0x53, one = 0x05;
        o.feed(&none, 1);
        o.feed(&two, 1);
        o.feed(&one, 1);
        CHECK(o.arrayButtons[2].stat.high == 1 && o.arrayButtons[4].stat.value == 1 &&
              o.arrayButtons[2].stat.value == 0 && o.arrayButtons[0].stat.high == 0);
        auto c = o.coverage();
        CHECK(c.buttons == 12 && c.buttonsSeen == 2);
        CHECK(hid::directInput(hid::directInput(l), l, slot) == "rgbButtons[0] to rgbButtons[11]");
    }
    {
        // Signed range and a 4-bit hat with a null state, followed by constant padding.
        auto l = parse(hex("05010904a10109301581257f75089501810209391500250735004 63b0165147504950181427504950181 03c0"));
        CHECK(l.ok && l.inputs.size() == 3);
        auto* x = field(l, 1, 0x30);
        auto* hat = field(l, 1, 0x39);
        CHECK(x && x->min == -127 && x->max == 127);
        CHECK(hat && hat->kind == hid::Kind::Hat && hat->nullState() && hat->bit == 8);
        CHECK(l.inputs[2].kind == hid::Kind::Padding);
        hid::Observer o(l);
        for (Bytes r : {hex("000f"), hex("ff00"), hex("8102"), hex("000f")})
            o.feed(r.data(), r.size());
        CHECK(o.fields[0].low == -127 && o.fields[0].high == 0 && o.fields[0].changes == 3);
        CHECK(o.hats[1] == (0x100 | 1 | 4));
        CHECK(hid::coverageText(o.coverage()) == "Seen 1 of 1 axes, hat 2 of 8 directions");
        CHECK(di(l, 1, 0x39) == "rgdwPOV[0]");
    }
    {
        // Constant padding between the buttons and X.
        auto l = parse(instrument);
        CHECK(l.ok && l.inputs.size() == 9 && l.inputs[7].kind == hid::Kind::Padding && l.inputs[7].bit == 7);
        CHECK(field(l, 1, 0x30)->bit == 8 && field(l, 1, 0x30)->max == 255);
    }
    {
        // Simulation page: throttle and rudder.
        auto l = parse(hex("05010904a101 0502 09bb 09ba 150026ff00750895028102 0501 0938 09 40 150026ff00750895028102c0"));
        CHECK(l.ok && field(l, 2, 0xbb)->kind == hid::Kind::Axis);
        CHECK(hid::usageName(2, 0xbb) == "Throttle" && hid::usageName(1, 0x40) == "Vx");
        CHECK(di(l, 2, 0xbb) == "rglSlider[0]");
        CHECK(di(l, 2, 0xba) == "lRz");
        CHECK(di(l, 1, 0x38) == "lZ");
        CHECK(di(l, 1, 0x40) == "none (Wine names it an unknown axis)");
    }
    {
        // Vendor-only layout: decoded as vendor fields, shown as bytes.
        auto l = parse(counter);
        CHECK(l.ok && l.numbered && l.inputs.size() == 8 && l.inputs[0].kind == hid::Kind::Vendor);
        hid::Observer o(l);
        CHECK(o.byteGrid(1));
        CHECK(hid::directInput(hid::directInput(l), l, l.inputs[0]) == "none (vendor page)");
        hid::Observer radio0(parse(radio));
        CHECK(!radio0.byteGrid(-1));
    }
    {
        // Truncated, oversized and long-item descriptors.
        Bytes truncated(radio.begin(), radio.begin() + 46);
        CHECK(truncated.back() == 0x26);
        CHECK(!parse(truncated).ok && parse(truncated).error == "Descriptor ends inside an item");
        CHECK(!parse(Bytes(4097, 0)).ok);
        CHECK(!parse(hex("05010904a1017508960104 8102c0")).ok);
        auto longItem = parse(hex("fe020001aabb") + radio);
        CHECK(longItem.ok && longItem.longItems && longItem.inputs.size() == 32);
        CHECK(!parse(hex("fe05")).ok);
        Bytes unclosed(radio.begin(), radio.end() - 1);
        CHECK(parse(unclosed).ok && parse(unclosed).error == "A collection is not closed");
    }

    // ---- DirectInput (Wine 11.17) -------------------------------------------------------
    {
        // Wine lists caps of one Input item in reverse declaration order, so Dial takes the
        // first slider slot. Matches HID Lab's PS5 capture: Dial at offset 24, Slider at 28.
        auto l = parse(radio);
        CHECK(di(l, 1, 0x30) == "lX" && di(l, 1, 0x35) == "lRz");
        CHECK(di(l, 1, 0x37) == "rglSlider[0]" && di(l, 1, 0x36) == "rglSlider[1]");
        CHECK(di(l, 9, 1) == "rgbButtons[0]" && di(l, 9, 24) == "rgbButtons[23]");
        // Single button usages in one item enumerate last first.
        auto single = parse(hex("05010904a1010509090109020903150025017501950381029505 8101c0"));
        CHECK(di(single, 9, 3) == "rgbButtons[0]" && di(single, 9, 1) == "rgbButtons[2]");
        // A second X axis gets the velocity slot; 40 buttons reach past DIJOYSTATE's 32.
        auto many = parse(hex("05010904a10109301500 26ff0075089501810209308102 0509190129281500250175019528 8102c0"));
        auto* second = &many.inputs[1];
        CHECK(second->usage == 0x30 && hid::directInput(hid::directInput(many), many, *second) == "lVX");
        CHECK(di(many, 9, 40) == "rgbButtons[39] (DIJOYSTATE2 only)");
        // Repeating one usage across the count gives no further objects.
        auto repeat = parse(hex("05010904a1010930150026ff00750895028102c0"));
        CHECK(hid::directInput(hid::directInput(repeat), repeat, repeat.inputs[1]) == "none (repeats this usage)");
        // Two explicit X usages are two objects; the later one is listed first.
        auto twice = parse(hex("05010904a10109300930150026ff00750895028102c0"));
        CHECK(hid::directInput(hid::directInput(twice), twice, twice.inputs[0]) == "lVX");
        CHECK(hid::directInput(hid::directInput(twice), twice, twice.inputs[1]) == "lX");
        // A third slider reuses a slider offset (data_formats.c DIJOFS_SLIDER for V/A/F sliders).
        auto sliders = parse(hex("05010904a101150026ff00750895010936810209378102 050209bb8102c0"));
        CHECK(di(sliders, 1, 0x36) == "rglSlider[0]" && di(sliders, 1, 0x37) == "rglSlider[1]");
        CHECK(di(sliders, 2, 0xbb) == "rglSlider[0] (shared with another slider)");
        // Wine reads one report: the first object's. Controls in other reports never update.
        auto ids = parse(hex("05010904a101 8501 0930150026ff0075089501 8102 8502 05090901150025017501 9508 8102 c0"));
        auto idMap = hid::directInput(ids);
        CHECK(idMap.stateReport == 1 && di(ids, 1, 0x30) == "lX");
        CHECK(di(ids, 9, 1) == "rgbButtons[0], never updated: Wine reads only report 1");
        // 1-bit usages off the Button page are buttons Wine never sets.
        auto dpad = parse(hex("05010904a10109901500250175019501 8102 7507 8103 c0"));
        CHECK(di(dpad, 1, 0x90) == "rgbButtons[0], never updated: Wine reads Button usages 1 to 127");
        // A huge usage range stops at Studio's object budget instead of filling memory.
        auto huge = parse(hex("05010904a1010509 1901 2affff 15002501750195108102c0"));
        auto hugeMap = hid::directInput(huge);
        CHECK(huge.ok && hugeMap.truncated && di(huge, 9, 1) == "rgbButtons[0]");
        // So does a descriptor that declares too many fields across report IDs.
        auto fields = parse(hex("05010904a1010509190129081500250175018501 96401f 8102 8502 8102 8503 8102 c0"));
        CHECK(!fields.ok && fields.error == "Descriptor declares more than 16384 fields");
    }
    {
        // A constant field with a usage is padding: it can't move, so it doesn't count.
        auto l = parse(hex("05010904a1010930150026ff007508950181030931 8102 c0"));
        CHECK(l.inputs[0].kind == hid::Kind::Padding && l.inputs[1].kind == hid::Kind::Axis);
        CHECK(hid::directInput(hid::directInput(l), l, l.inputs[0]).empty());
        hid::Observer o(l);
        CHECK(hid::coverageText(o.coverage()) == "Seen 0 of 1 axes");
    }
    {
        // A button array with a sparse usage list: index 1 selects Button 5, not Button 2.
        auto l = parse(hex("05010904a1010509090109050909150125037508 9502 8100c0"));
        CHECK(l.arrayUsages.size() == 1 && l.arrayUsages.begin()->second.size() == 3);
        hid::Observer o(l);
        CHECK(o.arrayButtons.size() == 3 && o.arrayButtons[1].usage == 5);
        auto press = hex("0200");
        o.feed(press.data(), press.size());
        CHECK(o.arrayButtons[1].stat.value == 1 && o.arrayButtons[0].stat.value == 0);
        // A report that stops before the second slot leaves the buttons as they were.
        auto cut = hex("00");
        o.feed(cut.data(), cut.size());
        CHECK(o.arrayButtons[1].stat.value == 1 && o.arrayButtons[1].stat.changes == 0);
        auto map = hid::directInput(l);
        CHECK(hid::arrayTarget(map, l.inputs[0].item, 0) == "rgbButtons[2]");
        CHECK(hid::directInput(map, l, l.inputs[0]) == "rgbButtons[2] to rgbButtons[0]");
    }

    // ---- Observer and coverage ---------------------------------------------------------
    {
        hid::Observer o(parse(radio));
        for (int i = 0; i < 5; i++)
            o.feed(radioReport(0).data(), 19);
        CHECK(hid::coverageText(o.coverage()) == "Seen 0 of 24 buttons, 0 of 8 axes");
        for (int axis = 0; axis < 8; axis++)
            for (unsigned v : {0u, 1024u, 2047u, 1024u})
                o.feed(radioReport(0, axis, v).data(), 19);
        for (int b = 0; b < 3; b++) {
            o.feed(radioReport(1u << b).data(), 19);
            o.feed(radioReport(0).data(), 19);
        }
        CHECK(hid::coverageText(o.coverage()) == "Seen 3 of 24 buttons, 8 of 8 axes");
        auto& x = o.fields[24];
        CHECK(x.low == 0 && x.high == 2047 && x.value == 1024 && x.changes == 4);
        // A short report updates only the fields it carries.
        Bytes shortReport(5, 0xff);
        o.feed(shortReport.data(), shortReport.size());
        CHECK(o.fields[0].value == 1 && o.fields[25].value == 1024 && o.fields[24].value == 0xffff);
        CHECK(o.bytes.count(-1) && o.bytes[-1].size() == 19 && o.bytes[-1][0].stat.high == 0xff);
        // No descriptor: every report stays a byte grid.
        hid::Observer raw(parse(Bytes()));
        raw.feed(radioReport(1).data(), 19);
        CHECK(raw.layout->inputs.empty() && raw.byteGrid(-1) && raw.bytes[-1].size() == 19);
    }
    {
        // Windows pads numbered reports to the largest one; trailing zeros are ignored.
        auto l = parse(hex("05010904a101850109301500 26ff0075089501810285020931 75109501 8102c0"));
        hid::Observer o(l);
        auto r = hex("01400000");
        o.feed(r.data(), r.size());
        CHECK(o.fields[0].value == 0x40 && !o.fields[1].any);
    }

    // ---- Passthrough, compared with the pinned prospero-win pw_usb_hid.c ---------------
    struct Case {
        const char* name;
        Bytes d;
        unsigned packet;
        const char* rule; // nullptr: passes
        uint16_t vid = 0, pid = 0;
    };
    // Stage Tour guitar in legacy PlayStation 3 mode (12ba:0100), from its USB Studio capture.
    const Bytes guitar = hex("05010905a101150025013500450175019 50d0509190129 0d8102950381010501"
                             "2507463b017504950165140939814265 00950181012 6ff0046ff0009300931 09"
                             "3209357508950481 02 0600ff0920092109220923092409250926092709280929"
                             "092a092b950c8102 0a2126 9508b102 0a2126 9102 26ff0346ff03092c092d092e"
                             "092f751095048102c0");
    const Bytes joystick = hex("05010904a1010930150026ff00750895018102c0");
    std::vector<Case> cases = {
        {"radio", radio, 64, nullptr},
        {"edgetx", edgetx, 19, nullptr},
        {"edgetx short packet", edgetx, 16, "Report 0 needs 19 bytes, more than the endpoint's 16-byte packets"},
        {"numbered", hex("05010904a101850109301500 26ff0075089501810285020931 81 02c0"), 8, nullptr},
        {"long item", hex("fe020001aabb") + radio, 64, "Uses a long item"},
        {"truncated", Bytes(radio.begin(), radio.begin() + 46), 64, "Descriptor ends inside an item"},
        {"two usages", hex("0501090409 05a1010930150026ff00750895018102c0"), 64, "Two top-level usages before a collection"},
        {"vendor page", counter, 64, "Top-level usage is not on the Generic Desktop page"},
        {"two apps", radio + radio, 64, "More than one top-level collection"},
        {"physical", hex("05010904a1000930150026ff00750895018102c0"), 64, "Top-level collection is not an application"},
        {"keyboard", keyboard, 64, "Top-level application is not a joystick or game pad"},
        {"id zero", hex("05010904a1018500 0930150026ff00750895018102c0"), 64, "Report ID outside 1 to 255"},
        {"id after input", hex("05010904a1010930150026ff007508950181028502 09318102c0"), 64, "Report ID after input without a report ID"},
        {"push", hex("05010904a101a4b40930150026ff00750895018102c0"), 64, "Uses Push or Pop"},
        {"outside", hex("05010904a101c0 0930150026ff00750895018102"), 64, "Top-level application is not a joystick or game pad"},
        {"size zero", hex("05010904a1010930150026ff00750095018102c0"), 64, "Input field size outside 1 to 32 bits"},
        {"size 33", hex("05010904a1010930150026ff00752195018102c0"), 64, "Input field size outside 1 to 32 bits"},
        {"too long", hex("05010904a1010930150026ff007508960104 8102c0"), 1024, "Input report longer than 1024 bytes"},
        {"unclosed", Bytes(joystick.begin(), joystick.end() - 1), 64, "A collection is not closed"},
        {"no input", hex("05010904a101c0"), 64, "No input items"},
        {"stray end", hex("c0") + joystick, 64, "End Collection without a collection"},
        {"oversized", Bytes(4097, 0), 64, "Report descriptor longer than 4096 bytes"},
        // 8192 payload bits plus the ID byte: 1025 bytes, more than any endpoint carries.
        // Rules from prospero-win 48a8b0a1: controller usages only, plain data fields.
        {"pointer collection", hex("05010905a1010901a10009300931150026ff00750895028102c0c0"), 64, nullptr},
        {"padding", hex("05010905a1010930150026ff007508950181027508950181 03c0"), 64, nullptr},
        {"extended usage", hex("05010905a1010b30000100150026ff00750895018102c0"), 64, nullptr},
        {"simulation and game pages", hex("05010905a101050209bb050509371500 26ff0075089502 8102c0"), 64, nullptr},
        {"consumer usage", hex("05010905a101050c09e9150025017501950181027507810 3c0"), 64,
         "Uses a usage on page 0x000C, which isn't a controller page"},
        {"keyboard page", hex("05010905a1010507090415002501750195018102750781 03c0"), 64,
         "Uses a usage on page 0x0007, which isn't a controller page"},
        {"extended consumer", hex("05010905a1010be9000c00150025017501950181027507 8103c0"), 64,
         "Uses a usage on page 0x000C, which isn't a controller page"},
        {"system control", hex("05010905a1010980150025017501950181027507 8103c0"), 64,
         "Uses Generic Desktop usage 0x0080, which isn't a controller control"},
        {"pointer input", hex("05010905a1010901150025017508950181 02c0"), 64, "An input field uses the Pointer usage"},
        {"nested pad", hex("05010905a101a1000905150025017508950181 02c0c0"), 64, "Nests a joystick or game pad usage"},
        {"no usage", hex("05010905a101150026ff00750895018102c0"), 64, "An input field has no controller usage"},
        {"array", hex("05010905a1010509190129081501250875089501 8100c0"), 64, "An input field is an array"},
        {"nested application", hex("05010905a101a1010930150026ff00750895018102c0c0"), 64,
         "Nested collection is not physical or logical"},
        {"report collection", hex("05010905a101a1030930150026ff00750895018102c0c0"), 64,
         "Nested collection is not physical or logical"},
        {"open range", hex("05010905a1010509190115002501750195088102c0"), 64, "Usage range Playden can't follow"},
        {"axes to dpad range", hex("05010905a10119302990150025017501950181027507 8103c0"), 64,
         "Usage range Playden can't follow"},
        {"wide page", hex("05010905a1010700000100 0930150026ff00750895018102c0"), 64, "Usage page above 0xFFFF"},
        {"designator", hex("05010905a10139000930150026ff00750895018102c0"), 64,
         "Uses item 0x39, which Playden doesn't accept"},
        {"numbered 1025", hex("05010904a10185010930150026ff007508960004 8102c0"), 1024,
         "Report 1 needs 1025 bytes, more than the endpoint's 1024-byte packets"},
        // Rules from prospero-win 521150bb: PlayStation 3 instruments keep their vendor fields.
        {"ps3 guitar", guitar, 64, nullptr, 0x12ba, 0x0100},
        {"ps3 drums", guitar, 64, nullptr, 0x12ba, 0x0210},
        {"ps3-style pad", guitar, 64, "Uses a usage on page 0xFF00, which isn't a controller page", 0x1209, 0x0100},
        {"ps3 guitar other page", hex("05010905a101 0601ff0920 150026ff00750895018102c0"), 64,
         "Uses a usage on page 0xFF01, which isn't a controller page", 0x12ba, 0x0100},
    };
    for (auto& c : cases) {
        auto r = check(c.d, c.packet, c.vid, c.pid);
        bool passes = r.result != hid::Passthrough::Skip;
        bool console = pw_contract_reports(c.d.data(), unsigned(c.d.size()), c.packet, c.vid, c.pid) != 0;
        if (passes != console || passes != !c.rule || (c.rule && r.rule != c.rule)) {
            std::fprintf(stderr, "passthrough case %s: studio %d (%s), pw_usb_hid.c %d\n", c.name, passes,
                         r.rule.c_str(), console);
            return 1;
        }
        // Without the endpoint size the descriptor rules still decide.
        auto unknown = check(c.d, 0, c.vid, c.pid);
        if (c.rule && std::strstr(c.rule, "1025 bytes"))
            CHECK(unknown.result == hid::Passthrough::Skip && unknown.rule == "Report 1 needs 1025 bytes, more than the endpoint's largest packets");
        else if (c.rule && std::strstr(c.rule, "packets"))
            CHECK(unknown.result == hid::Passthrough::Unchecked && unknown.largestReport == 19);
        else
            CHECK((unknown.result == hid::Passthrough::Skip) == (c.rule != nullptr));
    }
    auto open = check(radio);
    CHECK(open.result == hid::Passthrough::Unchecked && open.largestReport == 19 && open.notChecked.size() == 4);
    // Device rules pw_usb_hid_open_all() and reserved() apply before the descriptor.
    auto sony = check(radio, 64, 0x054c, 0x0ce6);
    CHECK(sony.result == hid::Passthrough::Skip && sony.rule == "Sony devices are left to the PS5");
    // The PS5 reports its own driver on every HID device, so it decides nothing.
    CHECK(check(edgetx, 19, 0x1209, 0x4f54).notChecked.size() == 2);
    CHECK(check(edgetx, 19, 0x1209, 0x0001).notChecked.size() == 2);
    CHECK(check(Bytes()).result == hid::Passthrough::Skip);
    std::puts("usb_studio_hid: ok");
    return 0;
}
