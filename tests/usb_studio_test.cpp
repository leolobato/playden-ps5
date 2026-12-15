// SPDX-License-Identifier: GPL-3.0-or-later
#include "../tools/usb-studio/capture.h"
#include <cstdio>

#define CHECK(condition)                                                                                     \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #condition);                           \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (false)

int main() {
    using namespace studio;
    Trace a, b;
    a.key = "CAFE:4C10:0001:0005";
    a.layout = "0014:0000:0000:0001:0008";
    a.objects = "-";
    unsigned char data[20] = {};
    for (unsigned i = 0; i < 415; i++) {
        data[1] = i / 5;
        CHECK(a.add(i * 50000, Raw, data, sizeof data));
        CHECK(a.add(i * 50000 + 1000, Read, data, sizeof data));
    }
    a.elapsed = 20750000;
    auto bytes = encode(a);
    CHECK(decode(bytes, b));
    CHECK(b.counts[Raw] == 415 && b.counts[Read] == 415);
    CHECK(summary(b).find("50000 / 50000") != std::string::npos);
    CHECK(compare(a, b).find("Raw Input  415 / 415  Identical sequence") != std::string::npos);
    CHECK(compare(a, b).find("DirectInput states  0 / 0  Inconclusive") != std::string::npos);
    b.events.erase(b.events.begin() + 10);
    b.counts[Raw]--;
    CHECK(compare(a, b).find("Raw Input  415 / 414  First difference at 10") != std::string::npos);
    CHECK(compare(a, b).find("HID ReadFile  415 / 415  Identical sequence") != std::string::npos);
    b.full = true;
    CHECK(compare(a, b).find("Identical") == std::string::npos);
    b.key = "1234:0000:0001:0005";
    CHECK(compare(a, b).find("Different identity") != std::string::npos);
    b.key = a.key;
    b.layout = "-";
    CHECK(compare(a, b).find("Layout unavailable") != std::string::npos);
    b.layout = "0001:0000:0000:0000:0001";
    CHECK(compare(a, b).find("Layout differs") != std::string::npos);
    Verdict v;
    compare(a, b, v);
    CHECK(v == Verdict::Difference);
    b = a;
    b.errors[Raw] = 1;
    b.errors[Read] = 2;
    compare(a, b, v);
    CHECK(v == Verdict::Inconclusive);
    b = a;
    b.events[0].hex[0] = 'A';
    compare(a, b, v);
    CHECK(v == Verdict::Difference);
    b = a;
    compare(a, b, v);
    CHECK(v == Verdict::Match);
    CHECK(!decode(bytes + "junk", b));
    CHECK(!decode(bytes.substr(0, bytes.size() - 3), b));
    for (auto invalid : {"1 1 0", "1 1 0Z", "1 3 00", "30000001 1 00", "2 1 00\n1 0 00"}) {
        auto broken = bytes;
        broken.replace(bytes.find('\n') + 1, bytes.find('\n', bytes.find('\n') + 1) - bytes.find('\n') - 1,
                       invalid);
        CHECK(!decode(broken, b));
    }
    CHECK(!a.add(0, Raw, data, maxReport + 1) && a.full);
    CHECK(summary(a).find("CAFE:4C10") != std::string::npos);
    CHECK(summary(a).find("00000000000000000000") == std::string::npos);
    return 0;
}
