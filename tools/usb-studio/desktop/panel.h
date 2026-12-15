// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "package.h"
#include <QtWidgets>
#include <functional>
#include <optional>

namespace usb {
// Bytes of a full report (including any report ID) to highlight in the report list.
struct Highlight {
    bool any = false;
    int report = -1; // report ID, or -1 for unnumbered reports
    int first = 0, last = 0;
};
// Every control the descriptor declares, drawn before input arrives and updated from
// observer snapshots. Repaints at most about 60 times a second.
class Panel : public QWidget {
  public:
    Panel();
    // A new layout: forgets the chosen control.
    void setControls(std::shared_ptr<const hid::Observer>, hid::DirectInput);
    // New observations for the same layout.
    void setSnapshot(std::shared_ptr<const hid::Observer>);
    void clear();
    // Choose the n-th input field, as a click would.
    void choose(int field);
    std::function<void(QString details, Highlight)> selected;

  protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    bool event(QEvent*) override;
    void resizeEvent(QResizeEvent*) override;

  private:
    enum Target { Field, ArrayButton, Byte };
    struct Hit {
        QRect rect;
        Target target;
        int index, key;
    };
    int draw(QPainter*); // lays out, paints when given a painter, returns the height
    void choose(const Hit&);
    const Hit* at(QPoint) const;
    QString tip(const Hit&) const;
    bool valid(const Hit&) const;
    std::shared_ptr<const hid::Observer> observer;
    hid::DirectInput directInput;
    QVector<Hit> hits;
    std::optional<Hit> chosen;
    QTimer timer;
    bool dirty = false, live = false; // live: snapshots from a recording
};
} // namespace usb
