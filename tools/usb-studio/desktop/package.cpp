// SPDX-License-Identifier: GPL-3.0-or-later
#include "package.h"
#include "fixture.h"
#include "../capture.h"

namespace usb {
static void u16(QByteArray& b, quint16 v) { b.append(char(v)).append(char(v >> 8)); }
static void u32(QByteArray& b, quint32 v) {
    u16(b, v);
    u16(b, v >> 16);
}
static quint32 crc(const QByteArray& b) {
    return ~hlb_crc(~0u, reinterpret_cast<const uint8_t*>(b.constData()), b.size());
}
static QString sha(const QByteArray& b) {
    return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex());
}
static QByteArray json(QJsonObject o) { return QJsonDocument(o).toJson(QJsonDocument::Indented); }
bool eligible(quint16 page, quint16 usage, bool vendor) {
    return usage && ((page == 1 && (usage == 4 || usage == 5 || usage == 8)) || page == 2 ||
                     page == 4 || page == 5 || (vendor && page >= 0xff00));
}
bool Session::add(quint32 us, QByteArray data) {
    if (data.isEmpty() || data.size() > MaxInput || bytes + data.size() > 8 * 1024 * 1024 ||
        frames.size() >= MaxRecords || us > 60000000 ||
        (!frames.isEmpty() && frames.last().us > us))
        return false;
    bytes += data.size();
    frames.append(Frame{us, std::move(data)});
    return true;
}
QString Session::identity() const {
    return QString("%1:%2   ·   %3:%4")
        .arg(vid, 4, 16, QChar('0'))
        .arg(pid, 4, 16, QChar('0'))
        .arg(page, 4, 16, QChar('0'))
        .arg(usage, 4, 16, QChar('0'))
        .toUpper();
}
static QJsonObject timing(const Session& s) {
    QList<quint32> gaps;
    for (int i = 1; i < s.frames.size(); i++)
        gaps.append(s.frames[i].us - s.frames[i - 1].us);
    std::sort(gaps.begin(), gaps.end());
    return {{"reports", int(s.frames.size())},
            {"durationUs", s.frames.isEmpty() ? 0 : int(s.frames.last().us - s.frames.first().us)},
            {"maxGapUs", gaps.isEmpty() ? 0 : int(gaps.last())},
            {"p99GapUs", gaps.isEmpty() ? 0 : int(gaps[(gaps.size() * 99 - 1) / 100])}};
}
QString Session::stats() const {
    auto t = timing(*this);
    return QString("%1 reports   ·   %2 s   ·   p99 gap %3 ms   ·   max %4 ms")
        .arg(frames.size())
        .arg(t["durationUs"].toDouble() / 1e6, 0, 'f', 2)
        .arg(t["p99GapUs"].toDouble() / 1000)
        .arg(t["maxGapUs"].toDouble() / 1000);
}
// Keep the full descriptor in the package. For replay, remove output and feature
// items with their local usages, retaining all global state that later input depends on.
// Unsupported item types, push/pop and long items still force the opaque fallback.
static QByteArray inputDescriptor(const QByteArray& descriptor) {
    QByteArray result, segment, globals;
    for (int i = 0; i < descriptor.size();) {
        unsigned tag = quint8(descriptor[i]);
        int size = (tag & 3) == 3 ? 5 : 1 + (tag & 3);
        if (tag == 0xfe || i + size > descriptor.size())
            return {};
        auto item = descriptor.mid(i, size);
        i += size;
        if ((tag & 12) != 0) {
            segment += item;
            if ((tag & 12) != 8)
                globals += item;
            continue;
        }
        if ((tag & 0xfc) == 0x90 || (tag & 0xfc) == 0xb0) {
            result += globals;
        } else {
            if (item == QByteArray::fromHex("a100") && segment == QByteArray::fromHex("0901"))
                segment.clear();
            result += segment;
            result += item;
        }
        segment.clear();
        globals.clear();
    }
    return segment.isEmpty() ? result : QByteArray{};
}
QByteArray fixture(const Session& s, QString& reason) {
    reason = "Offline only — need 1 to 30,000 reports";
    if (s.frames.isEmpty() || s.frames.size() > HlbMaxReports)
        return {};
    auto desc = s.descriptor;
    HlbLayout layout{};
    bool exact =
        hlb_descriptor(reinterpret_cast<const uint8_t*>(desc.constData()), desc.size(), &layout);
    int kind = s.source == "reconstructed" ? 1 : 0;
    if (!exact && !desc.isEmpty()) {
        auto input = inputDescriptor(desc);
        if (hlb_descriptor(reinterpret_cast<const uint8_t*>(input.constData()), input.size(),
                           &layout)) {
            desc = input;
            kind = 1;
            exact = true;
        }
    }
    if (!exact) {
        const int len = s.frames.first().bytes.size();
        reason = "Offline only — variable or oversized opaque reports";
        if (len > HlbMaxPacket || !len)
            return {};
        desc = QByteArray::fromHex("0600ff0901a101750895000902150026ff008102c0");
        desc[10] = char(len);
        kind = 2;
        if (!hlb_descriptor(reinterpret_cast<const uint8_t*>(desc.constData()), desc.size(),
                            &layout))
            return {};
    }
    QByteArray body = desc;
    for (auto& f : s.frames) {
        auto payload = f.bytes;
        if (s.source == "reconstructed" && kind != 2 && layout.count > 1) {
            // Windows pads numbered input to the largest buffer. Remove only
            // confirmed zero suffixes in replay, never alter the source observation.
            auto largest = *std::max_element(layout.length, layout.length + layout.count);
            for (unsigned k = 0; k < layout.count; k++) {
                if (payload.size() == largest && quint8(payload.front()) == layout.id[k] &&
                    payload.mid(layout.length[k]) == QByteArray(largest - layout.length[k], 0))
                    payload.truncate(layout.length[k]);
            }
        }
        if (!hlb_packet(&layout, reinterpret_cast<const uint8_t*>(payload.constData()),
                        payload.size())) {
            reason = "Offline only — report length or ID mismatch";
            return {};
        }
        u16(body, (f.us - s.frames.first().us + 500) / 1000);
        body.append(char(payload.size())).append(payload);
    }
    reason = kind == 2   ? "Opaque vendor replay · synthetic layout"
             : kind == 1 ? "Game controller · reconstructed layout"
                         : "Game controller · captured layout";
    QByteArray h("HLB1");
    h.append(char(kind)).append(char(desc.size()));
    u16(h, s.frames.size());
    u32(h, crc(h + body));
    return h + body;
}
// A strict, stored ZIP subset. Only our own fixed paths are consumed. Never extract to disk.
using Files = QMap<QByteArray, QByteArray>;
static QByteArray zip(const Files& files) {
    QByteArray out, dir;
    for (auto it = files.begin(); it != files.end(); ++it) {
        auto& b = it.value();
        auto& name = it.key();
        QByteArray fields;
        u16(fields, 20);
        u16(fields, 0);
        u16(fields, 0);
        u16(fields, 0);
        u16(fields, 33);
        u32(fields, crc(b));
        u32(fields, b.size());
        u32(fields, b.size());
        u16(fields, name.size());
        u16(fields, 0);
        u32(dir, 0x02014b50);
        u16(dir, 20);
        dir += fields;
        dir += QByteArray(10, 0);
        u32(dir, out.size());
        dir += name;
        u32(out, 0x04034b50);
        out += fields;
        out += name;
        out += b;
    }
    int pos = out.size();
    out += dir;
    u32(out, 0x06054b50);
    u32(out, 0);
    u16(out, files.size());
    u16(out, files.size());
    u32(out, dir.size());
    u32(out, pos);
    u16(out, 0);
    return out;
}
static bool unzip(const QByteArray& b, Files& files) {
    if (b.size() < 22)
        return false;
    const auto* data = b.constData();
    auto word = [&](qsizetype offset) { return qFromLittleEndian<quint16>(data + offset); };
    auto dword = [&](qsizetype offset) { return qFromLittleEndian<quint32>(data + offset); };
    const qsizetype end = b.size() - 22;
    if (dword(end) != 0x06054b50 || dword(end + 4) || word(end + 20))
        return false;
    const unsigned entries = word(end + 10);
    if (!entries || entries > 65 || word(end + 8) != entries)
        return false;
    const qsizetype directory = dword(end + 16);
    if (directory + dword(end + 12) != end)
        return false;
    qsizetype local = 0, central = directory;
    for (unsigned i = 0; i < entries; i++) {
        if (local + 30 > directory || central + 46 > end || dword(local) != 0x04034b50 ||
            dword(central) != 0x02014b50)
            return false;
        // No compression, encryption, extra fields or external paths. Match both
        // directory records without depending on the ZIP writer's timestamps.
        if (dword(local + 6) || dword(central + 8) || word(local + 28) || word(central + 30) ||
            word(central + 32) || word(central + 34) || dword(central + 42) != local)
            return false;
        const qsizetype size = dword(local + 18), len = word(local + 26);
        if (!len || len > 96 || local + 30 + len + size > directory || central + 46 + len > end ||
            word(central + 28) != len || dword(local + 22) != size || dword(central + 20) != size ||
            dword(central + 24) != size)
            return false;
        auto key = b.mid(local + 30, len);
        if (files.contains(key) || key.contains("..") || key.startsWith('/') ||
            key != b.mid(central + 46, len))
            return false;
        auto payload = b.mid(local + 30 + len, size);
        if (dword(local + 14) != dword(central + 16) || crc(payload) != dword(local + 14))
            return false;
        files.insert(key, std::move(payload));
        local += 30 + len + size;
        central += 46 + len;
    }
    return local == directory && central == end && files.contains("manifest.json");
}
QByteArray pack(const Bundle& sessions) {
    if (sessions.isEmpty() || sessions.size() > MaxSessions)
        return {};
    Files files;
    QJsonArray index;
    qsizetype total = 0;
    for (const auto& s : sessions) {
        if (!eligible(s.page, s.usage, true) || s.descriptor.size() > 16384 ||
            s.status.size() > 131072)
            return {};
        auto root = "interfaces/" + QByteArray::number(index.size()) + "/";
        QByteArray records;
        for (const auto& f : s.frames) {
            u32(records, f.us);
            u16(records, f.bytes.size());
            records += f.bytes;
        }
        QString replay;
        auto bin = fixture(s, replay);
        if (!bin.isEmpty())
            files[root + "replay.hidlab"] = bin;
        if (!s.descriptor.isEmpty())
            files[root + "report.bin"] = s.descriptor;
        if (!s.legacy.isEmpty())
            files[root + "windows.pusb"] = s.legacy;
        files[root + "reports.bin"] = records;
        files[root + "timing.json"] = json(timing(s));
        files[root + "controls.json"] = json(controlMap(s, controls(s)));
        index.append(QJsonObject{{"path", QString::fromLatin1(root)},
                                 {"vid", s.vid},
                                 {"pid", s.pid},
                                 {"version", s.version},
                                 {"usagePage", s.page},
                                 {"usage", s.usage},
                                 {"interface", s.interfaceNumber},
                                 {"platform", s.platform},
                                 {"reportDescriptor", s.source},
                                 {"status", s.status},
                                 {"replay", replay}});
        total += records.size() + bin.size() + s.legacy.size() + s.descriptor.size() +
                 files.value(root + "timing.json").size() +
                 files.value(root + "controls.json").size();
        if (total > MaxFile)
            return {};
    }
    QJsonObject hashes;
    for (auto it = files.begin(); it != files.end(); ++it)
        hashes.insert(QString::fromLatin1(it.key()), sha(it.value()));
    files["manifest.json"] = json({{"schema", "playdenhid/1.1"},
                                   {"studio", "2.1"},
                                   {"interfaces", index},
                                   {"sha256", hashes},
                                   {"deviceDescriptor", "unavailable"},
                                   {"configurationDescriptor", "unavailable"},
                                   {"strings", "excluded"},
                                   {"framing", "HID input, no unnumbered prefix"},
                                   {"clock", "monotonic observation, microseconds"}});
    auto b = zip(files);
    return b.size() <= MaxFile ? b : QByteArray{};
}
static bool legacy(const QByteArray& bytes, Session& s) {
    studio::Trace t;
    if (!studio::decode(bytes.toStdString(), t))
        return false;
    auto parts = QString::fromStdString(t.key).split(':');
    s.vid = parts[0].toUShort(nullptr, 16);
    s.pid = parts[1].toUShort(nullptr, 16);
    s.page = parts[2].toUShort(nullptr, 16);
    s.usage = parts[3].toUShort(nullptr, 16);
    if (!eligible(s.page, s.usage, true))
        return false;
    s.legacy = bytes;
    s.platform = t.wine ? "Wine" : "Windows";
    s.status = "Imported PUSB1 · " + QString::fromStdString(studio::summary(t));
    auto api = t.counts[studio::Read] ? studio::Read : studio::Raw;
    for (auto& e : t.events)
        if (e.api == api) {
            auto p = QByteArray::fromHex(QByteArray::fromStdString(e.hex));
            if (p.startsWith('\0'))
                p.remove(0, 1);
            if (!s.add(e.us, p))
                return false;
        }
    return true;
}
bool unpack(const QByteArray& b, Bundle& sessions) {
    if (b.size() > MaxFile)
        return false;
    Bundle result;
    if (b.startsWith("PUSB1 ")) {
        Session s;
        if (!legacy(b, s))
            return false;
        sessions = {s};
        return true;
    }
    Files f;
    if (!unzip(b, f))
        return false;
    if (f.value("manifest.json").size() > 2 * 1024 * 1024)
        return false;
    auto manifest = QJsonDocument::fromJson(f.value("manifest.json")).object();
    auto list = manifest["interfaces"].toArray();
    // 1.1 adds controls.json. Studio recomputes it, so its contents are never trusted.
    auto schema = manifest["schema"].toString();
    if (list.isEmpty() || list.size() > MaxSessions ||
        (schema != "playdenhid/1" && schema != "playdenhid/1.1"))
        return false;
    auto hashes = manifest["sha256"].toObject();
    if (hashes.size() != f.size() - 1)
        return false;
    for (auto it = f.begin(); it != f.end(); ++it)
        if (it.key() != "manifest.json" &&
            hashes.value(QString::fromLatin1(it.key())) != sha(it.value()))
            return false;
    QSet<QByteArray> allowed{"manifest.json"};
    for (auto item : list) {
        auto root = "interfaces/" + QByteArray::number(result.size()) + "/";
        auto m = item.toObject();
        if (m["path"] != QString::fromLatin1(root) || !f.contains(root + "reports.bin") ||
            !f.contains(root + "timing.json"))
            return false;
        for (auto name :
             {"reports.bin", "report.bin", "timing.json", "windows.pusb", "replay.hidlab"})
            allowed.insert(root + name);
        if (schema != "playdenhid/1")
            allowed.insert(root + "controls.json");
        for (auto name : {"vid", "pid", "version", "usagePage", "usage"}) {
            auto v = m[name].toInt(-1);
            if (v < 0 || v > 65535)
                return false;
        }
        auto number = m["interface"].toInt(-2);
        if (number < -1 || number > 255)
            return false;
        Session s;
        s.vid = m["vid"].toInt();
        s.pid = m["pid"].toInt();
        s.version = m["version"].toInt();
        s.page = m["usagePage"].toInt();
        s.usage = m["usage"].toInt();
        s.interfaceNumber = m["interface"].toInt();
        s.platform = m["platform"].toString();
        s.source = m["reportDescriptor"].toString();
        s.status = m["status"].toString();
        s.descriptor = f.value(root + "report.bin");
        s.legacy = f.value(root + "windows.pusb");
        if (!eligible(s.page, s.usage, true) || s.descriptor.size() > 16384 ||
            s.platform.size() > 128 || s.status.size() > 131072)
            return false;
        if (s.source != "OS-provided" && s.source != "reconstructed" && s.source != "unavailable")
            return false;
        if ((s.source == "unavailable") != s.descriptor.isEmpty())
            return false;
        if (!s.legacy.isEmpty()) {
            Session original;
            if (!legacy(s.legacy, original) || s.identity() != original.identity() ||
                s.platform != original.platform || !s.descriptor.isEmpty())
                return false;
        }
        auto stream = f.value(root + "reports.bin");
        for (qsizetype pos = 0; pos < stream.size();) {
            if (pos + 6 > stream.size())
                return false;
            auto p = stream.constData() + pos;
            int len = qFromLittleEndian<quint16>(p + 4);
            if (pos + 6 + len > stream.size() ||
                !s.add(qFromLittleEndian<quint32>(p), stream.mid(pos + 6, len)))
                return false;
            pos += 6 + len;
        }
        // Preserve the observations. Timing and replay files are regenerated on export.
        const auto meta = QJsonDocument::fromJson(f.value(root + "timing.json")).object();
        if (meta["reports"].toInt(-1) != s.frames.size())
            return false;
        result.append(std::move(s));
    }
    // A compatible writer may use different version strings, wording or JSON formatting.
    for (auto it = f.cbegin(); it != f.cend(); ++it)
        if (!allowed.contains(it.key()))
            return false;
    sessions = std::move(result);
    return true;
}
// Coverage of both captures, and the controls only one of them moved.
static QString coverage(const Session& a, const Session& b) {
    auto ca = controls(a), cb = controls(b);
    auto& oa = *ca.observer;
    auto& ob = *cb.observer;
    QString r = QString("\nThis capture:   %1\nOther capture:  %2")
                    .arg(QString::fromStdString(hid::coverageText(oa.coverage())),
                         QString::fromStdString(hid::coverageText(ob.coverage())));
    if (a.descriptor != b.descriptor || oa.fields.size() != ob.fields.size())
        return r;
    QStringList onlyA, onlyB;
    auto note = [&](const QString& name, bool a, bool b) {
        if (a && !b)
            onlyA.append(name);
        else if (b && !a)
            onlyB.append(name);
    };
    for (size_t i = 0; i < oa.fields.size(); i++) {
        auto& f = oa.layout->inputs[i];
        auto name = QString::fromStdString(hid::usageName(f.page, f.usage));
        if (f.kind == hid::Kind::Button || f.kind == hid::Kind::Axis)
            note(name, oa.fields[i].seen(), ob.fields[i].seen());
        else if (f.kind == hid::Kind::Hat)
            for (int d = 0; d < 8; d++)
                note(QString("%1 %2°").arg(name).arg(d * 45), oa.hats[i] & (1 << d),
                     ob.hats[i] & (1 << d));
    }
    for (size_t i = 0; i < oa.arrayButtons.size() && i < ob.arrayButtons.size(); i++)
        note(QString::fromStdString(hid::usageName(9, oa.arrayButtons[i].usage)),
             oa.arrayButtons[i].stat.high > 0, ob.arrayButtons[i].stat.high > 0);
    auto list = [](QStringList names) {
        if (names.size() > 12)
            names = names.mid(0, 12) << "…";
        return names.join(", ");
    };
    if (!onlyA.isEmpty())
        r += "\nMoved only in this capture: " + list(onlyA);
    if (!onlyB.isEmpty())
        r += "\nMoved only in the other capture: " + list(onlyB);
    return r;
}
QString compare(const Session& a, const Session& b) {
    if (a.vid != b.vid || a.pid != b.pid || a.page != b.page || a.usage != b.usage)
        return "Identity or usage differs. Check device mode.";
    if (a.frames.isEmpty() || b.frames.isEmpty())
        return "No comparable reports.";
    QString r = a.descriptor.isEmpty() || b.descriptor.isEmpty() ? "Descriptor unavailable"
                : a.descriptor == b.descriptor                   ? "Descriptors equal"
                                                                 : "Descriptors differ";
    r += QString("\nReports %1 / %2\n").arg(a.frames.size()).arg(b.frames.size());
    int i = 0, n = qMin(a.frames.size(), b.frames.size());
    while (i < n && a.frames[i].bytes == b.frames[i].bytes)
        i++;
    r += i < n ? QString("First byte difference at report %1").arg(i + 1)
         : a.frames.size() == b.frames.size() ? QString("Identical observed input sequence")
                                              : QString("One sequence ends early");
    return r + coverage(a, b);
}
} // namespace usb
