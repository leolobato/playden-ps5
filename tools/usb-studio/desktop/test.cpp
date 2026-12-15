// SPDX-License-Identifier: GPL-3.0-or-later
#include "package.h"
#include "fixture.h"
#include "discovery.h"
#include <cstdio>
using namespace usb;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%d: %s\n", __LINE__, #x);                                             \
            return 1;                                                                              \
        }                                                                                          \
    } while (false)
int main(int argc, char** argv) {
    CHECK(!eligible(0xff00, 1));
    CHECK(eligible(1, 5) && !blocksPath(1, 0) && !eligible(1, 0) && blocksPath(1, 6) &&
          blocksPath(1, 2));
    char a[] = "receiver", other[] = "keyboard";
    hid_device_info vendor{}, kbd{};
    vendor.vendor_id = 42;
    vendor.product_id = 10;
    vendor.path = a;
    vendor.bus_type = HID_API_BUS_USB;
    vendor.usage_page = 0xff00;
    vendor.usage = 1;
    CHECK(!selectable(&vendor, &vendor, false) && selectable(&vendor, &vendor, true));
    kbd = vendor;
    kbd.path = other;
    kbd.usage_page = 1;
    kbd.usage = 6;
    vendor.next = &kbd;
    CHECK(!selectable(&vendor, &vendor, true));
    vendor.usage_page = 1;
    vendor.usage = 5;
    CHECK(selectable(&vendor, &vendor, false));
    kbd.path = a;
    CHECK(!selectable(&vendor, &vendor, true));
    kbd.usage = 0;
    CHECK(selectable(&vendor, &vendor, false));
    kbd.usage = 4;
    Session secondary;
    secondary.vid = 42;
    secondary.pid = 10;
    secondary.interfaceNumber = 0;
    secondary.page = 1;
    secondary.usage = 4;
    CHECK(confirmCollection(&vendor, a, secondary, false));
    kbd.usage = 2;
    CHECK(!confirmCollection(&vendor, a, secondary, true));
    if (argc == 2) {
        QFile live(QString::fromLocal8Bit(argv[1]));
        Bundle opened;
        CHECK(live.open(QIODevice::ReadOnly) && unpack(live.readAll(), opened));
        CHECK(opened.size() == 1 && opened.first().frames.size() == 415 &&
              opened.first().descriptor.size() == 56);
        QString reason;
        CHECK(fixture(opened.first(), reason).size() == 9198);
    }
    Session s;
    s.vid = 0xcafe;
    s.pid = 0x4c10;
    s.usage = 5;
    s.page = 1;
    s.platform = "macOS";
    s.source = "OS-provided";
    s.status = "Fixture";
    s.descriptor = QByteArray::fromHex("05010905a101a1000509190129181500250195187501810205010930093"
                                       "109320933093409350936093716000026ff07751095088102c0c0");
    CHECK(QCryptographicHash::hash(s.descriptor, QCryptographicHash::Sha256).toHex() ==
          "74a5fcc5d482a69596293a154bcf9b401fbcc1bf1fd44d36053f3a2f847f0454");
    if (argc == 3) {
        QFile input(argv[1]);
        CHECK(input.open(QIODevice::ReadOnly));
        qint64 start = 0;
        while (!input.atEnd()) {
            auto parts = input.readLine().trimmed().split('\t');
            if (parts.size() != 5 || parts[1] != "in")
                continue;
            if (!start)
                start = parts[0].toLongLong();
            CHECK(s.add((parts[0].toLongLong() - start) * 1000, QByteArray::fromHex(parts.last())));
        }
    } else
        for (int i = 0; i < 415; i++)
            CHECK(s.add(i * 50000, QByteArray(19, char(i / 5))));
    CHECK(s.frames.size() == 415);
    QByteArray sample(19, 0);
    sample[2] = char(128);
    sample[4] = 4;
    auto values = preview(s.descriptor, sample);
    CHECK(values.contains("24 buttons") && values.contains("Held  24") && values.contains("1024") &&
          values.contains("Dial"));
    QString why;
    auto bin = fixture(s, why);
    CHECK(bin.size() == 12 + 56 + 415 * 22 && bin[4] == 0 && bin.mid(12, 56) == s.descriptor);
    auto b = pack({s});
    if (argc == 3) {
        QFile out(argv[2]);
        CHECK(out.open(QIODevice::WriteOnly) && out.write(b) == b.size());
    }
    Bundle result;
    CHECK(unpack(b, result) && result.size() == 1 && fixture(result.first(), why) == bin);
    CHECK(compare(s, result.first()).contains("Identical"));
    auto newer = b;
    auto manifest = newer.indexOf("\"studio\": \"2.0\"");
    CHECK(manifest >= 0);
    newer[manifest + 11] = '3';
    auto name = newer.indexOf("manifest.json");
    auto start = name + 13;
    auto end = newer.indexOf("PK\x01\x02", start);
    auto hash =
        ~hlb_crc(~0u, reinterpret_cast<const uint8_t*>(newer.constData() + start), end - start);
    for (int at : {int(name - 30 + 14), int(newer.lastIndexOf("manifest.json") - 46 + 16)})
        qToLittleEndian<quint32>(hash, newer.data() + at);
    CHECK(unpack(newer, result));
    CHECK(!unpack(b.chopped(1), result));
    b[40] = char(b[40] ^ 1);
    CHECK(!unpack(b, result));
    auto t = s;
    t.source = "reconstructed";
    CHECK(fixture(t, why)[4] == 1);
    t.descriptor.clear();
    t.source = "unavailable";
    CHECK(fixture(t, why)[4] == 2);
    CHECK(unpack(pack({s, t}), result) && result.size() == 2);
    Session wide;
    wide.page = 1;
    wide.usage = 5;
    CHECK(wide.add(0, QByteArray(64, 'x')) && fixture(wide, why).size() == 100);
    CHECK(wide.add(1, QByteArray(65, 'x')) && fixture(wide, why).isEmpty());
    CHECK(!unpack(b + QByteArray("extra"), result));
    CHECK(t.add(30000000, QByteArray(33, 'x')) && fixture(t, why).isEmpty());
    CHECK(!t.add(0, "x"));
    CHECK(!t.add(60000001, "x"));
    t.usage = 6;
    CHECK(pack({t}).isEmpty());
    HlbLayout layout{};
    auto keyboard = QByteArray::fromHex("05010906a101050719002965750895088102c0");
    CHECK(!hlb_descriptor((const uint8_t*)keyboard.data(), keyboard.size(), &layout));
    auto multi = QByteArray::fromHex("05010904a1018501093075089501810285020931751095018102c0");
    CHECK(hlb_descriptor((const uint8_t*)multi.data(), multi.size(), &layout));
    Session padded;
    padded.source = "reconstructed";
    padded.descriptor = multi;
    CHECK(padded.add(0, QByteArray::fromHex("010300")));
    CHECK(fixture(padded, why).endsWith(QByteArray::fromHex("020103")));
    CHECK(padded.frames.first().bytes.size() == 3);
    padded.frames[0].bytes[2] = 1;
    CHECK(fixture(padded, why).isEmpty());
    auto expanded = s;
    expanded.descriptor.replace(0, 2, QByteArray::fromHex("060100"));
    CHECK(preview(expanded.descriptor, sample).contains("1024"));
    expanded.descriptor.insert(expanded.descriptor.size() - 2,
                               QByteArray::fromHex("0930750895019102"));
    auto reduced = fixture(expanded, why);
    CHECK(!reduced.isEmpty() && reduced[4] == 1);
    uint8_t p[] = {1, 0, 0};
    CHECK(hlb_packet(&layout, p, 2) && !hlb_packet(&layout, p, 3));
    p[0] = 2;
    CHECK(hlb_packet(&layout, p, 3));
    CHECK(unpack(
        "PUSB1 1 CAFE:4C10:0001:0005 0003:0000:0000:0000:0000 - 20 0 0 0 0 0 1\n10 0 0000FF\n",
        result));
    CHECK(result.first().frames.first().bytes.toHex() == "00ff" && unpack(pack(result), result));
    return 0;
}
