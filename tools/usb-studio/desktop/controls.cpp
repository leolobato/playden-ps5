// SPDX-License-Identifier: GPL-3.0-or-later
#include "package.h"
#include "fixture.h"
namespace usb {
// Preview only variable fields with unambiguous desktop usages. Never rewrite reports.
static qint64 signExtend(quint32 value, unsigned bits) {
    return (value & (quint32(1) << (bits - 1))) ? qint64(value) - (qint64(1) << bits) : value;
}
QString preview(const QByteArray& descriptor, const QByteArray& report) {
    HlbLayout layout{};
    auto* p = reinterpret_cast<const uint8_t*>(descriptor.constData());
    auto* b = reinterpret_cast<const uint8_t*>(report.constData());
    if (!hlb_descriptor(p, descriptor.size(), &layout) || !hlb_packet(&layout, b, report.size()) ||
        (descriptor.size() == 21 && p[0] == 6 && p[1] == 0 && p[2] == 255))
        return "See Input reports for raw data. This layout has no control preview.";
    unsigned width = 0, count = 0, id = 0, page = 0, offset = layout.id[0] ? 8 : 0, first = 0;
    qint64 low = 0, high = 0;
    QList<unsigned> usages;
    QStringList axes, pressed;
    int buttons = 0;
    for (int i = 0; i < descriptor.size();) {
        unsigned tag = p[i++], len = tag & 3;
        if (len == 3)
            len = 4;
        quint32 v = 0;
        for (unsigned j = 0; j < len; j++)
            v |= quint32(p[i++]) << (8 * j);
        switch (tag & 0xfc) {
        case 0x04:
            page = v;
            break;
        case 0x08:
            usages.append(v);
            break;
        case 0x18:
            first = v;
            break;
        case 0x28:
            if (first)
                for (unsigned j = first; j <= v; j++)
                    usages.append(j);
            break;
        case 0x14:
            low = signExtend(v, len * 8);
            break;
        case 0x24:
            high = low < 0 ? signExtend(v, len * 8) : v;
            break;
        case 0x74:
            width = v;
            break;
        case 0x94:
            count = v;
            break;
        case 0x84:
            id = v;
            break;
        case 0x80:
            if (!id || id == b[0]) {
                for (unsigned j = 0; j < count; j++, offset += width) {
                    if ((v & 3) != 2 || usages.isEmpty())
                        continue;
                    auto usage = usages[qMin(int(j), int(usages.size()) - 1)];
                    quint32 bits = 0;
                    for (unsigned k = 0; k < width; k++) {
                        unsigned pos = offset + k;
                        if (pos >= report.size() * 8)
                            return "Incomplete report";
                        bits |= quint32((b[pos / 8] >> (pos % 8)) & 1) << k;
                    }
                    auto value = low < 0 ? signExtend(bits, width) : qint64(bits);
                    if (page == 9) {
                        buttons++;
                        if (value)
                            pressed.append(QString::number(usage));
                    } else if (page == 1 && usage >= 48 && usage <= 57) {
                        static const char* labels[] = {"X",  "Y",      "Z",    "Rx",    "Ry",
                                                       "Rz", "Slider", "Dial", "Wheel", "Hat"};
                        axes.append(QString("%1 %2    [%3 … %4]")
                                        .arg(labels[usage - 48], -9)
                                        .arg(value, 8)
                                        .arg(low)
                                        .arg(high));
                    }
                }
            }
            [[fallthrough]];
        case 0xa0:
        case 0xc0:
            usages.clear();
            first = 0;
            break;
        }
    }
    if (buttons)
        axes.prepend(QString("%1 buttons    Held  %2\n")
                         .arg(buttons)
                         .arg(pressed.isEmpty() ? "none" : pressed.join(", ")));
    return axes.isEmpty() ? "See Input reports for raw data." : axes.join("\n");
}
} // namespace usb
