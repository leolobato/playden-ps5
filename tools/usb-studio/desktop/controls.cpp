// SPDX-License-Identifier: GPL-3.0-or-later
#include "package.h"
namespace usb {
static QString str(const std::string& s) { return QString::fromStdString(s); }
hid::Layout layout(const Session& s) {
    return hid::parse(reinterpret_cast<const uint8_t*>(s.descriptor.constData()),
                      size_t(s.descriptor.size()));
}
Controls controls(const Session& s) {
    Controls c;
    auto l = layout(s);
    c.directInput = hid::directInput(l);
    c.passthrough = hid::passthrough(reinterpret_cast<const uint8_t*>(s.descriptor.constData()),
                                     size_t(s.descriptor.size()), 0, s.vid, s.pid);
    auto o = std::make_shared<hid::Observer>(std::move(l));
    for (auto& f : s.frames)
        o->feed(reinterpret_cast<const uint8_t*>(f.bytes.constData()), size_t(f.bytes.size()));
    c.observer = std::move(o);
    return c;
}
QString passthroughText(const Session& s, const hid::Passthrough& p) {
    if (s.descriptor.isEmpty())
        return "USB passthrough check: needs the report descriptor, which this capture doesn't "
               "have.";
    QString text;
    if (p.result == hid::Passthrough::Skip)
        text = "Playden's USB passthrough would skip this device: " + str(p.rule) + ".";
    else {
        text = p.result == hid::Passthrough::Pass
                   ? QString("Playden's USB passthrough would pass this device through.")
                   : QString("The report descriptor meets Playden's USB passthrough rules. "
                             "Some device rules can only be checked on the PS5 (largest report "
                             "%1 bytes).")
                         .arg(p.largestReport);
        text += " Games that read only XInput don't see a passed-through device.";
        if (s.vid)
            text += QString(" To use only this device, add PW_USB_HID=%1:%2 to the game's Environment "
                            "variables in Playden.")
                        .arg(QString("%1").arg(s.vid, 4, 16, QChar('0')).toUpper(),
                             QString("%1").arg(s.pid, 4, 16, QChar('0')).toUpper());
    }
    if (s.source == "reconstructed")
        text += " Windows rebuilt this descriptor, so the device's own may differ.";
    return text;
}
static QString range(qint64 low, qint64 high) {
    return low == high ? QString::number(low) : QString("%1 to %2").arg(low).arg(high);
}
QString details(const hid::Observer& o, const hid::DirectInput& map, int index) {
    auto& l = *o.layout;
    auto& f = l.inputs.at(index);
    auto& st = o.fields.at(index);
    unsigned first = f.bit + (l.numbered ? 8 : 0);
    unsigned last = first + f.size - 1;
    auto where = f.size == 1             ? QString("bit %1 of byte %2").arg(first % 8).arg(first / 8)
                 : first / 8 == last / 8 ? QString("bits %1 to %2 of byte %3")
                                               .arg(first % 8)
                                               .arg(last % 8)
                                               .arg(first / 8)
                                         : QString("bits %1 to %2, bytes %3 to %4")
                                               .arg(first)
                                               .arg(last)
                                               .arg(first / 8)
                                               .arg(last / 8);
    QString name = f.kind == hid::Kind::Array
                       ? QString("Array of %1 to %2")
                             .arg(str(hid::usageName(f.page, f.usage)),
                                  str(hid::usageName(f.page, f.usageMax)))
                       : str(hid::usageName(f.page, f.usage));
    auto text = QString("%1   ·   %2   ·   %3   ·   %4   ·   usage %5:%6   ·   logical %7")
                    .arg(name, hid::kindName(f.kind))
                    .arg(l.numbered ? QString("report %1").arg(f.report) : QString("unnumbered report"))
                    .arg(where)
                    .arg(str(hid::hex4(f.page)), str(hid::hex4(f.usage)))
                    .arg(range(f.min, f.max));
    text += st.any ? QString("   ·   seen %1, %2 changes").arg(range(st.low, st.high)).arg(st.changes)
                   : QString("   ·   not in any report yet");
    auto target = hid::directInput(map, l, f);
    if (!target.empty())
        text += "   ·   DirectInput " + str(target);
    return text;
}
QJsonObject controlMap(const Session& s, const Controls& c) {
    auto& o = *c.observer;
    auto& l = *o.layout;
    auto p = c.passthrough;
    QJsonObject pass{{"result", s.descriptor.isEmpty()                     ? "unknown"
                                : p.result == hid::Passthrough::Skip      ? "skip"
                                : p.result == hid::Passthrough::Pass      ? "pass"
                                                                          : "descriptor-only"},
                     {"rule", str(p.rule)},
                     {"largestInputReport", int(p.largestReport)},
                     {"mirrors", "prospero-win wine/ps5/input/pw_usb_hid.c 991fd803"}};
    QJsonArray notChecked;
    for (auto& r : p.notChecked)
        notChecked.append(str(r));
    pass["notChecked"] = notChecked;
    QJsonArray list;
    for (size_t i = 0; i < l.inputs.size(); i++) {
        auto& f = l.inputs[i];
        auto& st = o.fields[i];
        QJsonObject e{{"reportId", f.report},
                      {"bitOffset", qint64(f.bit)},
                      {"bitSize", qint64(f.size)},
                      {"usagePage", f.page},
                      {"usage", f.usage},
                      {"name", str(hid::usageName(f.page, f.usage))},
                      {"logicalMin", qint64(f.min)},
                      {"logicalMax", qint64(f.max)},
                      {"kind", hid::kindName(f.kind)},
                      {"changes", qint64(st.changes)},
                      {"seen", st.seen()},
                      {"directInput", str(hid::directInput(c.directInput, l, f))}};
        if (st.any) {
            e["observedMin"] = qint64(st.low);
            e["observedMax"] = qint64(st.high);
        }
        if (f.relative())
            e["relative"] = true;
        if (f.nullState())
            e["nullState"] = true;
        if (f.kind == hid::Kind::Array) {
            e["usageMax"] = f.usageMax;
            QJsonArray pressed;
            for (auto& b : o.arrayButtons)
                if (b.item == f.item && b.stat.high > 0 && f.slot == 0)
                    pressed.append(b.usage);
            e["usagesSeen"] = pressed;
        }
        if (f.kind == hid::Kind::Hat) {
            QJsonArray directions;
            for (int d = 0; d < 8; d++)
                if (o.hats[i] & (1 << d))
                    directions.append(d * 45);
            e["directionsSeen"] = directions;
        }
        list.append(e);
    }
    auto others = [&](const std::vector<hid::Field>& fields) {
        QJsonArray a;
        for (auto& f : fields)
            if (f.kind != hid::Kind::Padding)
                a.append(QJsonObject{{"reportId", f.report},
                                     {"bitOffset", qint64(f.bit)},
                                     {"bitSize", qint64(f.size)},
                                     {"usagePage", f.page},
                                     {"usage", f.usage}});
        return a;
    };
    QJsonArray vendor;
    for (auto& [key, bytes] : o.bytes) {
        if (!o.byteGrid(key))
            continue;
        QJsonArray cells;
        for (int i = 0; i < int(bytes.size()); i++) {
            auto& b = bytes[i].stat;
            if (b.any)
                cells.append(QJsonObject{{"offset", i},
                                         {"observedMin", qint64(b.low)},
                                         {"observedMax", qint64(b.high)},
                                         {"changes", qint64(b.changes)}});
        }
        vendor.append(QJsonObject{{"reportId", key < 0 ? QJsonValue() : QJsonValue(key)},
                                  {"bytes", cells}});
    }
    auto cov = o.coverage();
    QJsonObject wine{{"stateReport", c.directInput.stateReport},
                     {"truncated", c.directInput.truncated}};
    return {{"schema", "playdenhid-controls/1"},
            {"descriptor", s.descriptor.isEmpty() ? "unavailable"
                           : !l.ok                ? "unreadable: " + str(l.error)
                                                  : "parsed"},
            {"descriptorWarning", str(l.ok ? l.error : "")},
            {"numberedReports", l.numbered},
            {"bitOffsets", "counted after the report ID byte"},
            {"directInputFormat", "DIJOYSTATE2, as Wine 11.17 maps it"},
            {"passthrough", pass},
            {"directInputDevice", wine},
            {"coverage", QJsonObject{{"buttons", QJsonArray{int(cov.buttonsSeen), int(cov.buttons)}},
                                     {"axes", QJsonArray{int(cov.axesSeen), int(cov.axes)}},
                                     {"hatDirections",
                                      QJsonArray{int(cov.hatSeen), int(cov.hatDirections)}}}},
            {"controls", list},
            {"outputs", others(l.outputs)},
            {"features", others(l.features)},
            {"vendor_bytes", vendor}};
}
} // namespace usb
