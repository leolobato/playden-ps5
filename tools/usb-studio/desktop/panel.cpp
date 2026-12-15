// SPDX-License-Identifier: GPL-3.0-or-later
#include "panel.h"
#include <climits>
#include <cmath>

namespace usb {
namespace {
const QColor Back("#0b1420"), Faint("#16273a"), Dim("#2c4056"), Text("#c5d6e7"), Muted("#8294a8"),
    Accent("#85ebcd"), Seen("#2b6359"), Dark("#102637");
QString q(const std::string& s) { return QString::fromStdString(s); }
QString range(qint64 low, qint64 high) {
    return low == high ? QString::number(low) : QString("%1 to %2").arg(low).arg(high);
}
} // namespace

Panel::Panel() {
    timer.setInterval(16);
    connect(&timer, &QTimer::timeout, this, [this] {
        if (!dirty)
            return;
        dirty = false;
        setMinimumHeight(draw(nullptr));
        QWidget::update();
    });
    timer.start();
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
}
void Panel::setControls(std::shared_ptr<const hid::Observer> o, hid::DirectInput map) {
    observer = std::move(o);
    directInput = std::move(map);
    chosen.reset();
    hits.clear(); // indexes of the old layout
    live = false;
    dirty = true;
}
void Panel::setSnapshot(std::shared_ptr<const hid::Observer> o) {
    observer = std::move(o);
    live = true;
    dirty = true;
    if (chosen)
        choose(*chosen); // refresh the details with the new observations
}
void Panel::clear() { setControls(nullptr, {}); }
void Panel::choose(int field) {
    if (observer && field >= 0 && field < int(observer->fields.size()))
        choose(Hit{QRect(), Field, field, 0});
}
void Panel::resizeEvent(QResizeEvent* e) {
    QWidget::resizeEvent(e);
    setMinimumHeight(draw(nullptr));
}
void Panel::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), Back);
    draw(&p);
}
const Panel::Hit* Panel::at(QPoint pos) const {
    for (auto& h : hits)
        if (h.rect.contains(pos))
            return &h;
    return nullptr;
}
void Panel::mousePressEvent(QMouseEvent* e) {
    if (auto* h = observer ? at(e->position().toPoint()) : nullptr)
        choose(*h);
}
bool Panel::event(QEvent* e) {
    if (e->type() == QEvent::ToolTip) {
        auto* help = static_cast<QHelpEvent*>(e);
        if (auto* h = observer ? at(help->pos()) : nullptr)
            QToolTip::showText(help->globalPos(), tip(*h), this);
        else
            QToolTip::hideText();
        return true;
    }
    return QWidget::event(e);
}
bool Panel::valid(const Hit& h) const {
    if (!observer)
        return false;
    auto& o = *observer;
    if (h.target == Field)
        return h.index >= 0 && h.index < int(o.fields.size());
    if (h.target == ArrayButton)
        return h.index >= 0 && h.index < int(o.arrayButtons.size());
    auto it = o.bytes.find(h.key);
    return it != o.bytes.end() && h.index >= 0 && h.index < int(it->second.size());
}
QString Panel::tip(const Hit& h) const {
    if (!valid(h))
        return {};
    auto& o = *observer;
    if (h.target == Field)
        return details(o, directInput, h.index).replace("   ·   ", "\n");
    if (h.target == ArrayButton) {
        auto& b = o.arrayButtons.at(h.index);
        return QString("Button %1 (button array)\n%2\nDirectInput %3")
            .arg(b.usage)
            .arg(b.stat.high > 0 ? QString("pressed during the capture") : QString("never pressed"))
            .arg(q(hid::arrayTarget(directInput, b.item, b.index)));
    }
    auto& b = o.bytes.at(h.key).at(h.index).stat;
    return QString("%1 byte %2\nseen 0x%3 to 0x%4, %5 changes")
        .arg(h.key < 0 ? QString("Report") : QString("Report %1").arg(h.key))
        .arg(h.index)
        .arg(b.low, 2, 16, QChar('0'))
        .arg(b.high, 2, 16, QChar('0'))
        .arg(b.changes);
}
void Panel::choose(const Hit& hit) {
    if (!valid(hit))
        return;
    Hit h = hit; // hit may be chosen itself
    chosen = h;
    dirty = true;
    if (!selected || !observer)
        return;
    auto& o = *observer;
    auto& l = *o.layout;
    Highlight hl;
    hl.any = true;
    int id = l.numbered ? 1 : 0;
    auto bytesOf = [&](const hid::Field& f) {
        hl.report = l.numbered ? f.report : -1;
        hl.first = id + int(f.bit / 8);
        hl.last = id + int((f.bit + f.size - 1) / 8);
    };
    if (h.target == Field) {
        bytesOf(l.inputs.at(h.index));
        selected(details(o, directInput, h.index), hl);
    } else if (h.target == ArrayButton) {
        auto& b = o.arrayButtons.at(h.index);
        int first = INT_MAX, last = -1;
        for (auto& f : l.inputs)
            if (f.item == b.item) {
                bytesOf(f);
                first = qMin(first, hl.first);
                last = qMax(last, hl.last);
            }
        hl.first = first;
        hl.last = last;
        selected(tip(h).replace("\n", "   ·   "), hl);
    } else {
        hl.report = h.key;
        hl.first = hl.last = h.index;
        selected(tip(h).replace("\n", "   ·   "), hl);
    }
}

int Panel::draw(QPainter* p) {
    hits.clear();
    const int W = qMax(width(), 360), M = 14;
    int y = M;
    QFont base = font(), small = font(), bold = font();
    if (base.pointSizeF() > 0)
        small.setPointSizeF(base.pointSizeF() * 0.8);
    else // a font set in pixels has no point size
        small.setPixelSize(qMax(8, base.pixelSize() * 4 / 5));
    bold.setBold(true);
    auto header = [&](const QString& title, const QString& right = {}) {
        if (p) {
            p->setFont(bold);
            p->setPen(Muted);
            p->drawText(QRect(M, y, W - 2 * M, 20), Qt::AlignLeft | Qt::AlignVCenter, title);
            if (!right.isEmpty()) {
                p->setFont(small);
                p->drawText(QRect(M, y, W - 2 * M, 20), Qt::AlignRight | Qt::AlignVCenter, right);
            }
            p->setFont(base);
        }
        y += 28;
    };
    auto isChosen = [&](Target t, int index, int key) {
        return chosen && chosen->target == t && chosen->index == index && chosen->key == key;
    };
    if (!observer) {
        if (p) {
            p->setPen(Muted);
            p->drawText(QRect(M, M, W - 2 * M, 60), Qt::AlignLeft | Qt::TextWordWrap,
                        "Record a device or open a package. Every control its descriptor "
                        "declares appears here and lights up as you move it.");
        }
        return 90;
    }
    auto& o = *observer;
    auto& l = *o.layout;
    QVector<int> buttons, axes, hats, arrays;
    for (int i = 0; i < int(l.inputs.size()); i++) {
        auto& f = l.inputs[i];
        switch (f.kind) {
        case hid::Kind::Button: buttons.append(i); break;
        case hid::Kind::Axis: axes.append(i); break;
        case hid::Kind::Hat: hats.append(i); break;
        case hid::Kind::Array: {
            bool tiles = false;
            for (auto& b : o.arrayButtons)
                tiles = tiles || b.item == f.item;
            if (!tiles)
                arrays.append(i);
            break;
        }
        default: break;
        }
    }
    auto target = [&](int i) { return q(hid::directInput(directInput, l, l.inputs[i])); };

    // Buttons: a numbered tile each, lit while held, marked once it changed.
    if (!buttons.isEmpty() || !o.arrayButtons.empty()) {
        header("Buttons", "Hover or click for bits and DirectInput");
        const int tw = 46, th = 34, gap = 6;
        int x = M;
        auto tile = [&](const QString& label, const hid::Stat& st, Hit hit) {
            if (x + tw > W - M) {
                x = M;
                y += th + gap;
            }
            hit.rect = QRect(x, y, tw, th);
            hits.append(hit);
            if (p) {
                bool lit = st.any && st.value != 0, mark = st.seen() || st.high > 0;
                bool pick = isChosen(hit.target, hit.index, hit.key);
                p->setPen(QPen(pick ? Qt::white : lit || mark ? Accent : Dim, pick ? 2 : 1));
                p->setBrush(lit ? Accent : mark ? Seen : Faint);
                p->drawRoundedRect(hit.rect.adjusted(0, 0, -1, -1), 5, 5);
                p->setPen(lit ? Dark : mark ? Text : Muted);
                p->drawText(hit.rect, Qt::AlignCenter, label);
            }
            x += tw + gap;
        };
        for (int i : buttons) {
            auto& f = l.inputs[i];
            tile(f.page == 9 ? QString::number(f.usage) : q(hid::usageName(f.page, f.usage)).left(6),
                 o.fields[i], {QRect(), Field, i, 0});
        }
        for (int k = 0; k < int(o.arrayButtons.size()); k++)
            tile(QString::number(o.arrayButtons[k].usage), o.arrayButtons[k].stat,
                 {QRect(), ArrayButton, k, 0});
        y += th + 20;
    }

    // Axes and other values: logical range, seen range and the current value.
    if (!axes.isEmpty()) {
        header("Axes and values", "DirectInput: DIJOYSTATE2, as Wine 11.17 maps it");
        const int nameW = 104, valueW = 190, diW = 150, rowH = 26;
        for (int i : axes) {
            auto& f = l.inputs[i];
            auto& st = o.fields[i];
            QRect row(M, y, W - 2 * M, rowH);
            hits.append({row, Field, i, 0});
            if (p) {
                if (isChosen(Field, i, 0))
                    p->fillRect(row, Faint);
                p->setPen(st.seen() ? Text : Muted);
                p->drawText(QRect(M + 4, y, nameW, rowH), Qt::AlignLeft | Qt::AlignVCenter,
                            q(hid::usageName(f.page, f.usage)));
                QRect bar(M + nameW, y + 8, qMax(40, W - 2 * M - nameW - valueW - diW - 16), rowH - 16);
                qint64 lo = f.min, hi = f.max;
                if (st.any)
                    lo = qMin(lo, st.low), hi = qMax(hi, st.high);
                double span = double(qMax<qint64>(1, hi - lo));
                auto pos = [&](qint64 v) { return bar.left() + int(double(v - lo) / span * bar.width()); };
                p->setPen(Qt::NoPen);
                p->setBrush(Faint);
                p->drawRoundedRect(bar, 3, 3);
                if (st.any) {
                    p->setBrush(st.seen() ? Seen : Dim);
                    int a = pos(st.low), b = pos(st.high);
                    p->drawRoundedRect(QRect(a, bar.top(), qMax(3, b - a), bar.height()), 3, 3);
                    p->setBrush(Accent);
                    p->drawRect(QRect(pos(st.value) - 1, y + 4, 3, rowH - 8));
                }
                p->setPen(st.any ? Text : Muted);
                p->drawText(QRect(bar.right() + 10, y, valueW, rowH), Qt::AlignLeft | Qt::AlignVCenter,
                            st.any ? QString("%1   seen %2").arg(st.value).arg(range(st.low, st.high))
                                   : QString("no input yet"));
                p->setPen(Muted);
                p->drawText(QRect(W - M - diW, y, diW - 4, rowH), Qt::AlignRight | Qt::AlignVCenter,
                            target(i));
            }
            y += rowH;
        }
        y += 18;

        // X/Y and Rx/Ry as sticks.
        auto find = [&](uint16_t usage) {
            for (int i : axes)
                if (l.inputs[i].page == 1 && l.inputs[i].usage == usage)
                    return i;
            return -1;
        };
        QVector<std::pair<int, int>> sticks;
        for (auto [a, b] : {std::pair<uint16_t, uint16_t>{0x30, 0x31}, {0x33, 0x34}})
            if (find(a) >= 0 && find(b) >= 0)
                sticks.append({find(a), find(b)});
        if (!sticks.isEmpty()) {
            const int size = 108;
            int x = M;
            for (auto [ix, iy] : sticks) {
                QRect box(x, y, size, size);
                if (p) {
                    auto& fx = l.inputs[ix];
                    auto& fy = l.inputs[iy];
                    auto& sx = o.fields[ix];
                    auto& sy = o.fields[iy];
                    auto px = [&](qint64 v) {
                        double t = double(v - fx.min) / qMax<qint64>(1, fx.max - fx.min);
                        return box.left() + int(qBound(0.0, t, 1.0) * size);
                    };
                    auto py = [&](qint64 v) {
                        double t = double(v - fy.min) / qMax<qint64>(1, fy.max - fy.min);
                        return box.top() + int(qBound(0.0, t, 1.0) * size);
                    };
                    p->setPen(Dim);
                    p->setBrush(Faint);
                    p->drawRect(box);
                    p->drawLine(box.center().x(), box.top(), box.center().x(), box.bottom());
                    p->drawLine(box.left(), box.center().y(), box.right(), box.center().y());
                    if (sx.any && sy.any) {
                        p->setPen(Qt::NoPen);
                        p->setBrush(QColor(Seen.red(), Seen.green(), Seen.blue(), 150));
                        p->drawRect(QRect(QPoint(px(sx.low), py(sy.low)), QPoint(px(sx.high), py(sy.high))));
                        p->setBrush(Accent);
                        p->drawEllipse(QPoint(px(sx.value), py(sy.value)), 6, 6);
                    }
                    p->setPen(Muted);
                    p->drawText(QRect(x, y + size + 2, size, 20), Qt::AlignCenter,
                                q(hid::usageName(1, fx.usage) + " / " + hid::usageName(1, fy.usage)));
                }
                x += size + 24;
            }
            y += size + 34;
        }
    }

    // Hat switches: eight directions around a centre (the null state).
    if (!hats.isEmpty()) {
        header("Hat switches");
        const int size = 108;
        int x = M;
        for (int n = 0; n < hats.size(); n++) {
            int i = hats[n];
            auto& f = l.inputs[i];
            auto& st = o.fields[i];
            if (x + size > W - M) {
                x = M;
                y += size + 34;
            }
            QRect box(x, y, size, size);
            hits.append({box, Field, i, 0});
            if (p) {
                if (isChosen(Field, i, 0))
                    p->fillRect(box.adjusted(-4, -4, 4, 4), Faint);
                int current = st.any ? hid::hatDirection(f, st.value) : -2;
                bool fourWay = f.max - f.min + 1 == 4;
                auto dot = [&](QPoint c, bool lit, bool seen) {
                    p->setPen(QPen(lit || seen ? Accent : Dim, 1));
                    p->setBrush(lit ? Accent : seen ? Seen : Faint);
                    p->drawEllipse(c, 10, 10);
                };
                QPoint c = box.center();
                for (int d = 0; d < 8; d++) {
                    if (fourWay && d % 2)
                        continue;
                    double a = d * 0.78539816339744831; // 45 degrees
                    QPoint at(c.x() + int(std::sin(a) * 40), c.y() - int(std::cos(a) * 40));
                    dot(at, current == d, o.hats[i] & (1 << d));
                }
                dot(c, current == -1, o.hats[i] & 0x100);
                p->setPen(Muted);
                p->drawText(QRect(x - 20, y + size + 2, size + 40, 20), Qt::AlignCenter,
                            QString("Hat %1 · %2").arg(n + 1).arg(target(i)));
            }
            x += size + 48;
        }
        y += size + 34;
    }

    // Arrays that hold usages other than buttons.
    if (!arrays.isEmpty()) {
        header("Arrays");
        for (int i : arrays) {
            auto& f = l.inputs[i];
            auto& st = o.fields[i];
            QRect row(M, y, W - 2 * M, 24);
            hits.append({row, Field, i, 0});
            if (p) {
                if (isChosen(Field, i, 0))
                    p->fillRect(row, Faint);
                QString now = "none";
                if (st.any && st.value >= f.min && st.value <= f.max)
                    now = q(hid::usageName(f.page, uint16_t(f.usage + (st.value - f.min))));
                p->setPen(st.seen() ? Text : Muted);
                p->drawText(row.adjusted(4, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter,
                            QString("%1 to %2, slot %3:   %4")
                                .arg(q(hid::usageName(f.page, f.usage)), q(hid::usageName(f.page, f.usageMax)))
                                .arg(f.slot + 1)
                                .arg(now));
            }
            y += 24;
        }
        y += 18;
    }

    // Vendor-defined or undecodable reports: bytes light up as they change.
    for (auto& [key, list] : o.bytes) {
        if (!o.byteGrid(key))
            continue;
        bool declared = false;
        for (auto& f : l.inputs)
            declared = declared || (key >= 0 && f.report == key);
        QString title = l.inputs.empty() ? QString("Reports without a usable descriptor")
                        : key < 0        ? QString("Unnumbered reports")
                                         : QString("Report %1").arg(key);
        if (!l.inputs.empty() && key >= 0)
            title += declared ? " · vendor-defined" : " · not in the descriptor";
        header(title, "Bytes light up as they change");
        const int cw = 50, ch = 40, gap = 4, shown = qMin(int(list.size()), 256);
        int x = M;
        for (int k = 0; k < shown; k++) {
            if (x + cw > W - M) {
                x = M;
                y += ch + gap;
            }
            QRect cell(x, y, cw, ch);
            hits.append({cell, Byte, k, key});
            if (p) {
                auto& b = list[k];
                bool recent = live && b.stat.changes && o.reports - b.changedAt < 6;
                bool pick = isChosen(Byte, k, key);
                p->setPen(QPen(pick ? Qt::white : b.stat.changes ? Accent : Dim, pick ? 2 : 1));
                p->setBrush(recent ? Accent : b.stat.changes ? Seen : Faint);
                p->drawRoundedRect(cell.adjusted(0, 0, -1, -1), 4, 4);
                p->setPen(recent ? Dark : b.stat.any ? Text : Muted);
                p->drawText(cell.adjusted(0, 3, 0, -ch / 2), Qt::AlignCenter,
                            b.stat.any ? QString("%1").arg(b.stat.value, 2, 16, QChar('0')).toUpper()
                                       : QString("–"));
                p->setFont(small);
                p->drawText(cell.adjusted(0, ch / 2, 0, -2), Qt::AlignCenter,
                            b.stat.changes ? QString("%1–%2")
                                                 .arg(b.stat.low, 2, 16, QChar('0'))
                                                 .arg(b.stat.high, 2, 16, QChar('0'))
                                                 .toUpper()
                                           : QString("byte %1").arg(k));
                p->setFont(base);
            }
            x += cw + gap;
        }
        y += ch + 10;
        if (shown < int(list.size())) {
            if (p) {
                p->setPen(Muted);
                p->drawText(QRect(M, y, W - 2 * M, 20), Qt::AlignLeft,
                            QString("First %1 of %2 bytes shown; the package keeps all of them.")
                                .arg(shown)
                                .arg(list.size()));
            }
            y += 22;
        }
        y += 14;
    }
    if (buttons.isEmpty() && axes.isEmpty() && hats.isEmpty() && arrays.isEmpty() &&
        o.arrayButtons.empty() && o.bytes.empty()) {
        if (p) {
            p->setPen(Muted);
            p->drawText(QRect(M, y, W - 2 * M, 40), Qt::AlignLeft | Qt::TextWordWrap,
                        l.inputs.empty() ? "No input yet. Without a report descriptor, bytes "
                                           "appear here as reports arrive."
                                         : "This descriptor declares no input controls.");
        }
        y += 44;
    }
    return y + M;
}
} // namespace usb
