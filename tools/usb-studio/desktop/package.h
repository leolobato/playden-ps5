// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QtCore>
#include "hid.h"
#include <memory>

namespace usb {
constexpr int MaxFile = 32 * 1024 * 1024, MaxRecords = 100000, MaxSessions = 8, MaxInput = 8192;
struct Frame {
    quint32 us;
    QByteArray bytes;
};
struct Session {
    quint16 vid = 0, pid = 0, page = 0, usage = 0, version = 0;
    int interfaceNumber = -1;
    QString platform, source = "unavailable", status;
    QByteArray descriptor, legacy;
    QList<Frame> frames;
    qsizetype bytes = 0;
    bool add(quint32 us, QByteArray payload);
    QString identity() const;
    QString stats() const;
};
using Bundle = QList<Session>;
bool eligible(quint16 page, quint16 usage, bool vendor = false);
// macOS also lists an unnamed physical collection on the gamepad path.
inline bool blocksPath(quint16 page, quint16 usage, bool vendor = false) {
    return !(page == 1 && usage == 0) && !eligible(page, usage, vendor);
}
QByteArray fixture(const Session&, QString& reason);
QByteArray pack(const Bundle&);
bool unpack(const QByteArray&, Bundle&);
// The control map of one capture, recomputed from its descriptor and reports.
struct Controls {
    std::shared_ptr<const hid::Observer> observer;
    hid::DirectInput directInput;
    hid::Passthrough passthrough;
};
hid::Layout layout(const Session&);
Controls controls(const Session&);
QJsonObject controlMap(const Session&, const Controls&);
QString passthroughText(const Session&, const hid::Passthrough&);
QString details(const hid::Observer&, const hid::DirectInput&, int field);
QString compare(const Session&, const Session&);
} // namespace usb
