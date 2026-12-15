// SPDX-License-Identifier: GPL-3.0-or-later
#include "package.h"
#include "panel.h"
#include <QtWidgets>
#include "discovery.h"
#ifdef Q_OS_MACOS
#include <hidapi_darwin.h>
#endif
#include <atomic>

using namespace usb;
namespace {
struct Device {
    QByteArray path;
    Session meta;
    QString name;
};
class Studio : public QWidget {
    QComboBox devices, history;
    QLabel status, identity, metrics, packageCount, origin, passthrough, coverage, chosen, reportNote;
    QPlainTextEdit reports, descriptor;
    Panel panel;
    Highlight highlight;
    QList<QByteArray> shown; // reports in the list, oldest first
    QPushButton scan{"Refresh"}, record{"Record input"}, stop{"Stop"}, open{"Open package"},
        save{"Create diagnostic package"}, diff{"Compare"}, remove{"Remove"};
    QProgressBar progress;
    QCheckBox vendor{"Advanced · Include vendor-defined input"};
    QList<Device> available;
    Bundle sessions;
    QThread* reader = nullptr;
    QTabWidget* tabs = nullptr;
    std::atomic<bool> cancel{false}, snapshotPending{false};
    bool dirty = false;
    void message(QString s) { QMessageBox::information(this, "USB Studio", s); }
    void refresh() {
        devices.clear();
        available.clear();
        auto* list = hid_enumerate(0, 0);
        for (auto* h = list; h; h = h->next) {
            if (!selectable(list, h, vendor.isChecked()))
                continue;
            Device d;
            d.path = h->path;
            d.name =
                h->product_string ? QString::fromWCharArray(h->product_string) : "USB controller";
            auto& m = d.meta;
            m.vid = h->vendor_id;
            m.pid = h->product_id;
            m.page = h->usage_page;
            m.usage = h->usage;
            m.version = h->release_number;
            m.interfaceNumber = h->interface_number;
            m.platform = QSysInfo::prettyProductName();
            devices.addItem(QString("%1   %2   ·   Interface %3")
                                .arg(d.name, m.identity())
                                .arg(m.interfaceNumber));
            available.append(d);
        }
        hid_free_enumeration(list);
        if (available.isEmpty())
            devices.addItem("No eligible USB controllers detected");
        status.setText(
            available.isEmpty()
                ? "Connect a USB controller, then refresh. You can also open a saved package."
                : "Choose a USB collection. Record another interface to include it in the same "
                  "file.");
        buttons();
    }
    void buttons() {
        bool idle = !reader, selected = history.currentIndex() >= 0;
        for (auto* b : {&open, &scan})
            b->setEnabled(idle);
        vendor.setEnabled(idle);
        devices.setEnabled(idle && !available.isEmpty());
        history.setEnabled(idle && selected);
        stop.setEnabled(!idle);
        record.setEnabled(idle && !available.isEmpty() && sessions.size() < MaxSessions);
        for (auto* b : {&save, &diff, &remove})
            b->setEnabled(idle && selected);
    }
    void display() {
        int index = history.currentIndex();
        if (index < 0) {
            identity.setText("Waiting for a capture");
            metrics.setText("Record up to 60 seconds of input or open an existing file.");
            origin.clear();
            reports.clear();
            descriptor.clear();
            packageCount.clear();
            showControls(nullptr, {});
            buttons();
            return;
        }
        const auto& s = sessions.at(index);
        identity.setText(s.identity());
        metrics.setText(s.stats());
        origin.setText(s.platform + "   ·   " + s.status.section('\n', 0, 0).left(90));

        packageCount.setText(QString("Package includes %1 capture(s)").arg(sessions.size()));
        descriptor.setPlainText(QString("Report descriptor   ·   %1   ·   %2 bytes\n\n%3\n\n%4")
                                    .arg(s.source)
                                    .arg(s.descriptor.size())
                                    .arg(QString::fromLatin1(s.descriptor.toHex(' ')), s.status));
        auto c = controls(s);
        showControls(c.observer, c.directInput);
        setPassthrough(s, c.passthrough);
        reportList(s);
        buttons();
    }
    // A new control layout, with nothing chosen.
    void showControls(std::shared_ptr<const hid::Observer> o, hid::DirectInput map) {
        panel.setControls(o, std::move(map));
        passthrough.clear();
        chosen.setText(o ? "Click a control for its report bits, usage and DirectInput member."
                         : QString());
        highlight = {};
        reportNote.clear();
        snapshot(o);
    }
    void setPassthrough(const Session& s, const hid::Passthrough& p) {
        passthrough.setText(passthroughText(s, p));
        QStringList open;
        for (auto& rule : p.notChecked)
            open.append("• " + QString::fromStdString(rule));
        passthrough.setToolTip(open.isEmpty() ? QString()
                                              : "Not checked on this computer:\n" + open.join("\n"));
    }
    void snapshot(std::shared_ptr<const hid::Observer> o) {
        coverage.setText(o ? QString::fromStdString(hid::coverageText(o->coverage())) : QString());
    }
    // Mark the chosen control's bytes in every listed report of its report ID.
    void mark() {
        QList<QTextEdit::ExtraSelection> marks;
        QTextCharFormat format;
        format.setBackground(QColor("#2b6359"));
        format.setForeground(QColor("#ffffff"));
        auto block = reports.document()->firstBlock().next();
        for (int i = 0; highlight.any && i < shown.size() && block.isValid();
             i++, block = block.next()) {
            auto& bytes = shown[i];
            if (highlight.report >= 0 && (bytes.isEmpty() || quint8(bytes[0]) != highlight.report))
                continue;
            int start = block.text().lastIndexOf("     ") + 5;
            for (int b = highlight.first; b <= highlight.last && b < qMin(64, int(bytes.size())); b++) {
                QTextCursor c(block);
                c.setPosition(block.position() + start + 3 * b);
                c.setPosition(block.position() + start + 3 * b + 2, QTextCursor::KeepAnchor);
                marks.append({c, format});
            }
        }
        reports.setExtraSelections(marks);
    }
    void reportList(const Session& s, int offset = 0) {
        QString text = "    #       Time (ms)    Bytes     Input (first 64 bytes)\n";
        shown.clear();
        for (int i = qMax(0, int(s.frames.size()) - 100); i < s.frames.size(); i++) {
            auto& f = s.frames[i];
            shown.append(f.bytes);
            text += QString("%1     %2     %3     %4\n")
                        .arg(offset + i + 1, 5)
                        .arg(f.us / 1000., 10, 'f', 3)
                        .arg(f.bytes.size(), 4)
                        .arg(QString::fromLatin1(f.bytes.left(64).toHex(' ')));
        }
        reports.setPlainText(text);
        mark();
        reports.verticalScrollBar()->setValue(reports.verticalScrollBar()->maximum());
    }
    void select(int n) {
        QSignalBlocker block(history);
        history.clear();
        history.setPlaceholderText("No captures yet");
        for (auto& s : sessions)
            history.addItem(QString("%1   /   %2   ·   %3 reports")
                                .arg(history.count() + 1)
                                .arg(s.identity())
                                .arg(s.frames.size()));
        history.setCurrentIndex(n);
        display();
    }
    void recordInput() {
        if (reader || devices.currentIndex() < 0 || available.isEmpty())
            return;
        auto d = available.at(devices.currentIndex());
        if (QMessageBox::question(this, "Record this USB input?",
                                  "Record up to 60 seconds from the selected HID path? Move each "
                                  "control, hold combinations, then release.\n\nReports may "
                                  "contain private data, including sibling collections on the same "
                                  "path. Avoid typing while recording. Nothing is uploaded.",
                                  QMessageBox::Yes | QMessageBox::Cancel,
                                  QMessageBox::Cancel) != QMessageBox::Yes)
            return;
        cancel = false;
        snapshotPending = false;
        progress.setValue(0);
        status.setText("Opening device…");
        auto data = std::make_shared<Session>(d.meta);
        reader = QThread::create([this, data, d, includeVendor = vendor.isChecked()] {
            auto& s = *data;
            std::unique_ptr<hid_device, decltype(&hid_close)> dev(hid_open_path(d.path.constData()),
                                                                  hid_close);
            if (!dev) {
                s.status = "Cannot open device. Check access and reconnect.";
                return;
            }
            auto* info = hid_get_device_info(dev.get());
            // hid_get_device_info may only describe the primary usage. Recheck the
            // selected collection and all siblings against a fresh enumeration instead.
            auto* current = hid_enumerate(s.vid, s.pid);
            bool exact = confirmCollection(current, d.path, s, includeVendor);
            hid_free_enumeration(current);
            if (!exact || !info || !info->path || d.path != info->path ||
                info->vendor_id != s.vid || info->product_id != s.pid ||
                info->interface_number != s.interfaceNumber) {
                s.status = "Device or collection changed. Refresh and retry.";
                return;
            }
            unsigned char buf[16385];
            int len = hid_get_report_descriptor(dev.get(), buf, sizeof buf);
            if (len > 0 && len < int(sizeof buf)) {
                s.descriptor = QByteArray(reinterpret_cast<char*>(buf), len);
#ifdef Q_OS_WIN
                s.source = "reconstructed";
#else
                s.source = "OS-provided";
#endif
            }
            // The panel follows every report here; the UI only receives snapshots.
            auto l = hid::parse(reinterpret_cast<const uint8_t*>(s.descriptor.constData()),
                                size_t(s.descriptor.size()));
            auto map = hid::directInput(l);
            auto live = std::make_shared<hid::Observer>(std::move(l));
            auto pass = hid::passthrough(reinterpret_cast<const uint8_t*>(s.descriptor.constData()),
                                         size_t(s.descriptor.size()), 0, s.vid, s.pid);
            QMetaObject::invokeMethod(
                this,
                [this, snap = std::make_shared<const hid::Observer>(*live), map, pass, meta = s] {
                    showControls(snap, map);
                    setPassthrough(meta, pass);
                },
                Qt::QueuedConnection);
            QElapsedTimer clock;
            clock.start();
            qint64 next = 0, nextPanel = 0;
            s.status = "Time limit";
            while (clock.elapsed() < 60000) {
                if (cancel) {
                    s.status = "Stopped by user";
                    break;
                }
                int n = hid_read_timeout(dev.get(), buf, MaxInput + 1, 25);
                if (n < 0) {
                    bool present = false;
                    auto* devices = hid_enumerate(s.vid, s.pid);
                    for (auto* h = devices; h; h = h->next)
                        if (h->path && d.path == h->path)
                            present = true;
                    hid_free_enumeration(devices);
                    s.status =
                        present ? "Read failed or device disconnected" : "Device disconnected";
                    break;
                }
                auto us = clock.nsecsElapsed() / 1000;
                if (us > 60000000)
                    break;
                if (n && !s.add(us, QByteArray(reinterpret_cast<char*>(buf), n))) {
                    s.status = "Capture limit reached";
                    break;
                }
                if (n)
                    live->feed(buf, size_t(n));
                // At most one snapshot waits for the UI, so a slow repaint never
                // queues work behind the reader.
                if (n && us >= nextPanel && !snapshotPending.exchange(true)) {
                    nextPanel = us + 16000;
                    QMetaObject::invokeMethod(
                        this,
                        [this, snap = std::make_shared<const hid::Observer>(*live)] {
                            snapshotPending = false;
                            panel.setSnapshot(snap);
                            snapshot(snap);
                        },
                        Qt::QueuedConnection);
                }
                if (us >= next) {
                    next = us + 125000;
                    auto last = s.frames.mid(qMax(0, int(s.frames.size()) - 32));
                    QMetaObject::invokeMethod(
                        this,
                        [this, last, us, count = s.frames.size(), desc = s.descriptor] {
                            progress.setValue(us / 100000);
                            metrics.setText(QString("%1 reports   ·   %2 / 60 seconds")
                                                .arg(count)
                                                .arg(us / 1000000));
                            Session preview;
                            preview.descriptor = desc;
                            preview.frames = last;
                            reportList(preview, count - last.size());
                        },
                        Qt::QueuedConnection);
                }
            }
        });
        connect(reader, &QThread::finished, this, [this, data] {
            reader->deleteLater();
            reader = nullptr;
            progress.setValue(0);
            if (data->frames.isEmpty() && data->descriptor.isEmpty()) {
                display();
                status.setText(data->status);
                return;
            }
            sessions.append(std::move(*data));
            dirty = true;
            select(sessions.size() - 1);
            status.setText("Capture added. Record another interface or create one package "
                           "containing all listed captures.");
        });
        identity.setText(d.meta.identity());
        metrics.clear();
        reports.clear();
        showControls(nullptr, {});
        descriptor.clear();
        packageCount.clear();
        origin.setText("Recording locally");
        status.setText(
            "Move each control. Include presses, holds, releases and neutral positions.");
        buttons();
        reader->start();
    }
    bool discard() {
        return !dirty ||
               QMessageBox::question(this, "Unsaved input", "Discard the unsaved captures?",
                                     QMessageBox::Discard | QMessageBox::Cancel,
                                     QMessageBox::Cancel) == QMessageBox::Discard;
    }
    void loadFile(bool compareOnly, QString path = {}) {
        if (path.isEmpty())
            path = QFileDialog::getOpenFileName(this, "Open recording", {},
                                                "USB recordings (*.playdenhid *.pusb)");
        if (path.isEmpty())
            return;
        QFile file(path);
        Bundle loaded;
        if (!file.open(QIODevice::ReadOnly) || file.size() > MaxFile ||
            !unpack(file.read(MaxFile + 1), loaded)) {
            message("This recording is invalid, too large or from an unsupported version.");
            return;
        }
        if (compareOnly) {
            int i = 0;
            if (loaded.size() > 1) {
                bool ok = false;
                i = QInputDialog::getInt(this, "Compare", "Capture number", 1, 1, loaded.size(), 1,
                                         &ok) -
                    1;
                if (!ok)
                    return;
            }
            message(usb::compare(sessions.at(history.currentIndex()), loaded[i]) +
                    "\n\nUse the same deterministic input sequence for byte comparisons. Hand "
                    "movements differ.");
            return;
        }
        if (!discard())
            return;
        sessions = std::move(loaded);
        dirty = false;
        select(0);
        status.setText("Opened locally. Select a capture to inspect it.");
    }
    void savePackage() {
        if (sessions.isEmpty())
            return;
        auto& s = sessions.at(history.currentIndex());
        auto b = pack(sessions);
        if (b.isEmpty()) {
            message("Package too large. Remove a capture or shorten the recording.");
            return;
        }
        auto prompt = QString("Include all %1 listed captures in one file?\n\nThe file contains "
                              "raw reports, the OS version and available descriptors. No paths, "
                              "product strings or "
                              "serial fields are added. Vendor data may still contain private "
                              "information. Share only with someone you trust.")
                          .arg(sessions.size());
        if (QMessageBox::question(this, "Review export", prompt,
                                  QMessageBox::Save | QMessageBox::Cancel,
                                  QMessageBox::Cancel) != QMessageBox::Save)
            return;
        auto ext = ".playdenhid";
        auto path = QFileDialog::getSaveFileName(
            this, "Save locally", "USB-" + s.identity().left(9).replace(':', '-') + ext,
            "Playden HID (*.playdenhid)");
        if (path.isEmpty())
            return;
        if (!path.endsWith(ext, Qt::CaseInsensitive)) {
            path += ext;
            if (QFile::exists(path)) {
                message("That file already exists. Choose another name.");
                return;
            }
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(b) != b.size() || !file.commit()) {
            message("Could not save this file.");
            return;
        }
        dirty = false;
        status.setText("Saved locally. Send only the .playdenhid file.");
    }
    void closeEvent(QCloseEvent* e) override {
        if (reader) {
            cancel = true;
            e->ignore();
            return;
        }
        if (!discard())
            e->ignore();
    }

  public:
    // For screenshots: show a tab and choose a control, then grab the window.
    void present(int tab, int field) {
        if (tab >= 0 && tab < tabs->count())
            tabs->setCurrentIndex(tab);
        if (field >= 0)
            panel.choose(field);
    }
    Studio() {
        setWindowTitle("Playden USB Studio");
        resize(960, 860);
        setMinimumSize(720, 600);
        setStyleSheet(R"(
            QWidget {background:#121c2c;color:#e9f1fb;font-size:14px}
            QComboBox,QPushButton {background:#25364e;border:1px solid #3c516a;padding:8px 12px;border-radius:6px}
            QPushButton:hover {background:#34516b}
            QPushButton:disabled,QComboBox:disabled {color:#8294a8;background:#1a293c;border-color:#26394d}
            QPushButton:focus,QComboBox:focus {border:2px solid #8ce2d2}
            QPushButton#primary:enabled {background:#85ebcd;color:#102637;font-weight:bold}
            QPlainTextEdit {background:#0b1420;color:#c5d6e7;border:1px solid #2c4056;padding:10px;font-size:13px}
            QTabBar::tab {padding:9px 16px;color:#acbdd2}
            QTabBar::tab:selected {color:#8cead2;border-bottom:2px solid #85ebcd}
            QTabWidget::pane,QProgressBar {border:none;background:#27384b}
            QProgressBar::chunk {background:#85ebcd}
            QLabel#accent {color:#85ebcd;font-weight:bold}
        )");
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(24, 22, 24, 22);
        root->setSpacing(12);
        auto row = [&](std::initializer_list<QWidget*> controls) {
            auto line = new QHBoxLayout;
            root->addLayout(line);
            for (auto* w : controls)
                line->addWidget(w, qobject_cast<QComboBox*>(w) || qobject_cast<QLabel*>(w) ? 1 : 0);
        };
        auto title = new QLabel("Playden USB Studio");
        title->setStyleSheet("font-size:23px;font-weight:bold");
        row({title, &open, &diff});
        row({&devices, &scan, &record, &stop});
        root->addWidget(&vendor);
        connect(&vendor, &QCheckBox::toggled, this, [this](bool on) {
            if (on &&
                QMessageBox::warning(this, "Vendor data",
                                     "Unknown reports can include private keyboard, mouse or "
                                     "headset data. Enable vendor collections for this session?",
                                     QMessageBox::Yes | QMessageBox::Cancel,
                                     QMessageBox::Cancel) != QMessageBox::Yes) {
                QSignalBlocker block(vendor);
                vendor.setChecked(false);
            }
            refresh();
        });
        progress.setRange(0, 600);
        progress.setFixedHeight(3);
        progress.setTextVisible(false);
        progress.setValue(0);
        root->addWidget(&progress);
        row({&history, &remove});
        row({&identity, &origin});
        root->addWidget(&metrics);
        for (auto* l : {&status, &identity, &origin, &metrics, &packageCount}) {
            l->setTextFormat(Qt::PlainText);
            l->setWordWrap(true);
        }
        identity.setObjectName("accent");
        save.setObjectName("primary");
        record.setObjectName("primary");
        tabs = new QTabWidget;
        auto live = new QWidget;
        auto liveLayout = new QVBoxLayout(live);
        liveLayout->setContentsMargins(0, 8, 0, 0);
        auto scroll = new QScrollArea;
        scroll->setWidget(&panel);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        for (auto* w : {&passthrough, &coverage})
            liveLayout->addWidget(w);
        liveLayout->addWidget(scroll, 1);
        liveLayout->addWidget(&chosen);
        auto list = new QWidget;
        auto listLayout = new QVBoxLayout(list);
        listLayout->setContentsMargins(0, 8, 0, 0);
        listLayout->addWidget(&reportNote);
        listLayout->addWidget(&reports, 1);
        tabs->addTab(live, "Latest input");
        tabs->addTab(list, "Input reports");
        tabs->addTab(&descriptor, "Descriptor and diagnostics");
        for (auto* view : {&reports, &descriptor})
            view->setReadOnly(true);
        reports.setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        reports.setLineWrapMode(QPlainTextEdit::NoWrap);
        for (auto* l : {&passthrough, &coverage, &chosen, &reportNote}) {
            l->setTextFormat(Qt::PlainText);
            l->setWordWrap(true);
        }
        coverage.setObjectName("accent");
        chosen.setStyleSheet("color:#acbdd2");
        reportNote.setStyleSheet("color:#acbdd2");
        panel.selected = [this](QString text, Highlight h) {
            chosen.setText(text);
            highlight = h;
            reportNote.setText(
                h.any ? QString("Highlighted: %1 bytes %2 to %3 of the chosen control.")
                            .arg(h.report < 0 ? QString("every report,")
                                              : QString("report %1,").arg(h.report))
                            .arg(h.first)
                            .arg(h.last)
                      : QString());
            mark();
        };
        root->addWidget(tabs, 1);
        root->addWidget(&status);
        row({&packageCount, &save});
        connect(&scan, &QPushButton::clicked, this, [this] { refresh(); });
        connect(&history, &QComboBox::currentIndexChanged, this, [this] { display(); });
        connect(&record, &QPushButton::clicked, this, [this] { recordInput(); });
        connect(&stop, &QPushButton::clicked, this, [this] { cancel = true; });
        connect(&save, &QPushButton::clicked, this, [this] { savePackage(); });
        connect(&open, &QPushButton::clicked, this, [this] { loadFile(false); });
        connect(&diff, &QPushButton::clicked, this, [this] { loadFile(true); });
        connect(&remove, &QPushButton::clicked, this, [this] {
            if (QMessageBox::question(this, "Remove capture", "Remove this recording from memory?",
                                      QMessageBox::Yes | QMessageBox::Cancel,
                                      QMessageBox::Cancel) != QMessageBox::Yes)
                return;
            sessions.removeAt(history.currentIndex());
            dirty = dirty && !sessions.isEmpty();
            select(sessions.size() - 1);
        });
        display();
        refresh();
        auto args = QCoreApplication::arguments();
        if (args.size() >= 2 && (args[1].endsWith(".playdenhid") || args[1].endsWith(".pusb")))
            loadFile(false, args[1]);
    }
    ~Studio() override {
        cancel = true;
        if (reader)
            reader->wait();
    }
};
} // namespace
int main(int argc, char** argv) {
    QApplication app(argc, argv);
    if (hid_init() != 0)
        return 1;
#ifdef Q_OS_MACOS
    hid_darwin_set_open_exclusive(0);
#endif
    int rc;
    {
        Studio window;
        window.show();
        auto args = app.arguments();
        auto option = [&](const char* name) {
            int i = args.indexOf(name);
            return i > 0 && i + 1 < args.size() ? args[i + 1] : QString();
        };
        if (args.contains("--smoke-test"))
            QTimer::singleShot(100, &app, &QCoreApplication::quit);
        if (auto out = option("--capture"); !out.isEmpty()) {
            if (auto size = option("--size").split('x'); size.size() == 2)
                window.resize(size[0].toInt(), size[1].toInt());
            window.present(option("--tab").isEmpty() ? 0 : option("--tab").toInt(),
                           option("--select").isEmpty() ? -1 : option("--select").toInt());
            QTimer::singleShot(400, &app, [&window, out] {
                window.grab().save(out);
                QCoreApplication::quit();
            });
        }
        rc = app.exec();
    }
    hid_exit();
    return rc;
}
