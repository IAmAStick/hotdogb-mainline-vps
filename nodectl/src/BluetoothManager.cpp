#include "BluetoothManager.h"

#include <QRegularExpression>
#include <QVariantMap>

#include <utility>

BluetoothManager::BluetoothManager(QObject *parent)
    : QObject(parent)
{
    connect(&m_pollTimer, &QTimer::timeout, this, &BluetoothManager::refresh);
    m_scanTimeout.setSingleShot(true);
    m_scanTimeout.setInterval(30000);
    connect(&m_scanTimeout, &QTimer::timeout, this, &BluetoothManager::stopScan);

    refresh();
    m_pollTimer.start(5000);
}

BluetoothManager::~BluetoothManager() {
    stopScan();
}

void BluetoothManager::refresh() {
    pollAdapter();
    pollDevices();
}

QString BluetoothManager::kindFromIcon(const QString &icon) {
    const QString s = icon.toLower();
    if (s.contains(QStringLiteral("keyboard"))) return QStringLiteral("Keyboard");
    if (s.contains(QStringLiteral("mouse"))) return QStringLiteral("Mouse");
    if (s.contains(QStringLiteral("headset")) || s.contains(QStringLiteral("headphone"))) return QStringLiteral("Audio");
    if (s.contains(QStringLiteral("audio"))) return QStringLiteral("Speaker");
    if (s.contains(QStringLiteral("gaming")) || s.contains(QStringLiteral("joypad"))) return QStringLiteral("Controller");
    if (s.contains(QStringLiteral("phone"))) return QStringLiteral("Phone");
    if (s.contains(QStringLiteral("computer"))) return QStringLiteral("Computer");
    return QStringLiteral("Device");
}

bool BluetoothManager::isLikelyUnnamedMac(const QString &name, const QString &mac) {
    if (name.isEmpty()) return true;
    QString normalizedMac = mac;
    normalizedMac.replace(QLatin1Char(':'), QLatin1Char('-'));
    return name.compare(mac, Qt::CaseInsensitive) == 0 ||
           name.compare(normalizedMac, Qt::CaseInsensitive) == 0;
}

void BluetoothManager::pollAdapter() {
    if (m_adapterRunning) return;
    m_adapterRunning = true;

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int exitCode, QProcess::ExitStatus) {
                m_adapterRunning = false;
                const QString out = QString::fromUtf8(proc->readAllStandardOutput());
                proc->deleteLater();

                const bool powered = (exitCode == 0) && out.contains(QStringLiteral("Powered: yes"));
                if (powered != m_powered) {
                    m_powered = powered;
                    emit stateChanged();
                }
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc]() {
        m_adapterRunning = false;
        if (m_powered) {
            m_powered = false;
            emit stateChanged();
        }
        proc->deleteLater();
    });
    proc->start(QStringLiteral("bluetoothctl"), {QStringLiteral("show")});
}

void BluetoothManager::pollDevices() {
    if (m_devicesRunning) return;
    m_devicesRunning = true;

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int exitCode, QProcess::ExitStatus) {
                m_devicesRunning = false;
                const QString out = QString::fromUtf8(proc->readAllStandardOutput());
                proc->deleteLater();
                if (exitCode != 0) return;

                static const QRegularExpression re(QStringLiteral(R"(^Device\s+([0-9A-Fa-f:]{17})\s+(.+)$)"));
                QStringList seenMacs;
                for (const QString &line : out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
                    const auto m = re.match(line.trimmed());
                    if (!m.hasMatch()) continue;
                    const QString mac = m.captured(1).toUpper();
                    const QString name = m.captured(2).trimmed();
                    seenMacs.append(mac);
                    auto &dev = m_devices[mac];
                    dev.mac = mac;
                    dev.name = name;
                }

                // Prune removed devices
                for (auto it = m_devices.begin(); it != m_devices.end(); ) {
                    if (!seenMacs.contains(it.key())) {
                        it = m_devices.erase(it);
                    } else {
                        ++it;
                    }
                }

                if (seenMacs.isEmpty()) {
                    rebuildLists();
                } else {
                    inspectDevices(seenMacs);
                }
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc]() {
        m_devicesRunning = false;
        proc->deleteLater();
    });
    proc->start(QStringLiteral("bluetoothctl"), {QStringLiteral("devices")});
}

void BluetoothManager::inspectDevices(const QStringList &macs) {
    // Batch all `info <MAC>` queries in a single bluetoothctl stdin pass (fast, 1 subprocess!)
    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int, QProcess::ExitStatus) {
                const QString out = QString::fromUtf8(proc->readAllStandardOutput());
                proc->deleteLater();

                static const QRegularExpression devRe(QStringLiteral(R"(Device\s+([0-9A-Fa-f:]{17}))"));
                QString curMac;
                for (const QString &rawLine : out.split(QLatin1Char('\n'))) {
                    const QString line = rawLine.trimmed();
                    const auto dm = devRe.match(line);
                    if (dm.hasMatch() && line.startsWith(QStringLiteral("Device "))) {
                        curMac = dm.captured(1).toUpper();
                        continue;
                    }
                    if (curMac.isEmpty() || !m_devices.contains(curMac)) continue;

                    auto &dev = m_devices[curMac];
                    if (line.startsWith(QStringLiteral("Alias:"))) {
                        const QString alias = line.mid(6).trimmed();
                        if (!alias.isEmpty()) dev.name = alias;
                    } else if (line.startsWith(QStringLiteral("Icon:"))) {
                        dev.kind = kindFromIcon(line.mid(5).trimmed());
                    } else if (line.startsWith(QStringLiteral("Paired:"))) {
                        dev.paired = line.contains(QStringLiteral("yes"));
                    } else if (line.startsWith(QStringLiteral("Connected:"))) {
                        dev.connected = line.contains(QStringLiteral("yes"));
                    } else if (line.startsWith(QStringLiteral("UUID: Human Interface Device"))) {
                        dev.transport = QStringLiteral("Bluetooth HID");
                    } else if (line.startsWith(QStringLiteral("UUID: Generic Attribute")) && dev.transport == QStringLiteral("Bluetooth")) {
                        dev.transport = QStringLiteral("Bluetooth LE");
                    }
                }
                rebuildLists();
            });
    connect(proc, &QProcess::errorOccurred, proc, &QObject::deleteLater);

    proc->start(QStringLiteral("bluetoothctl"), {});
    QByteArray script;
    for (const QString &mac : macs) {
        script.append("info ");
        script.append(mac.toLatin1());
        script.append('\n');
    }
    script.append("quit\n");
    proc->write(script);
    proc->closeWriteChannel();
}

void BluetoothManager::rebuildLists() {
    QVariantList paired;
    QVariantList avail;

    for (const auto &dev : std::as_const(m_devices)) {
        QVariantMap row;
        row.insert(QStringLiteral("mac"), dev.mac);
        row.insert(QStringLiteral("name"), dev.name);
        row.insert(QStringLiteral("connected"), dev.connected);
        row.insert(QStringLiteral("busy"), m_busyMacs.contains(dev.mac));

        if (dev.paired) {
            const QString stateStr = dev.connected ? QStringLiteral("Connected") : QStringLiteral("Paired");
            row.insert(QStringLiteral("meta"), QStringLiteral("%1 · %2").arg(dev.kind, stateStr));
            if (dev.connected) {
                paired.prepend(row); // Connected devices float to top
            } else {
                paired.append(row);
            }
        } else if (!isLikelyUnnamedMac(dev.name, dev.mac)) {
            row.insert(QStringLiteral("meta"), QStringLiteral("%1 · %2").arg(dev.kind, dev.transport));
            avail.append(row);
        }
    }

    m_pairedDevices = paired;
    m_availableDevices = avail;
    emit devicesChanged();
}

void BluetoothManager::toggleScan() {
    if (m_scanning) {
        stopScan();
        return;
    }

    auto *proc = new QProcess(this);
    m_scanProc = proc;
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int, QProcess::ExitStatus) {
                if (m_scanProc == proc) {
                    m_scanProc = nullptr;
                }
                proc->deleteLater();
                if (m_scanning) {
                    m_scanning = false;
                    m_pollTimer.setInterval(5000);
                    emit stateChanged();
                }
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        if (m_scanProc == proc) {
            stopScan();
        }
    });

    proc->start(QStringLiteral("bluetoothctl"), {});
    proc->write("power on\nscan on\n");
    m_scanning = true;
    m_pollTimer.setInterval(1500);
    m_scanTimeout.start();
    emit stateChanged();
    pollDevices();
}

void BluetoothManager::stopScan() {
    m_scanTimeout.stop();
    if (QProcess *proc = m_scanProc) {
        m_scanProc = nullptr;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->write("scan off\nquit\n");
            proc->closeWriteChannel();
            if (!proc->waitForFinished(800)) {
                proc->kill();
                proc->waitForFinished(300);
            }
        }
        proc->deleteLater();
    }
    if (m_scanning) {
        m_scanning = false;
        m_pollTimer.setInterval(5000);
        emit stateChanged();
    }
}

void BluetoothManager::runBtAction(const QStringList &args, const QString &mac) {
    if (mac.isEmpty() || m_busyMacs.contains(mac)) return;
    m_busyMacs.insert(mac);
    rebuildLists();

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, mac](int, QProcess::ExitStatus) {
                m_busyMacs.remove(mac);
                proc->deleteLater();
                refresh();
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, mac]() {
        m_busyMacs.remove(mac);
        rebuildLists();
        proc->deleteLater();
    });
    proc->start(QStringLiteral("bluetoothctl"), args);
}

void BluetoothManager::connectDevice(const QString &mac) {
    runBtAction({QStringLiteral("connect"), mac}, mac);
}

void BluetoothManager::disconnectDevice(const QString &mac) {
    runBtAction({QStringLiteral("disconnect"), mac}, mac);
}

void BluetoothManager::forgetDevice(const QString &mac) {
    runBtAction({QStringLiteral("remove"), mac}, mac);
}

void BluetoothManager::pairDevice(const QString &mac) {
    if (mac.isEmpty() || m_busyMacs.contains(mac)) return;
    stopScan();
    m_busyMacs.insert(mac);
    rebuildLists();

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, mac](int, QProcess::ExitStatus) {
                proc->disconnect(this);
                proc->deleteLater();

                auto *trustProc = new QProcess(this);
                connect(trustProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                        [this, trustProc, mac](int, QProcess::ExitStatus) {
                            trustProc->disconnect(this);
                            trustProc->deleteLater();

                            auto *connProc = new QProcess(this);
                            connect(connProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                                    [this, connProc, mac](int, QProcess::ExitStatus) {
                                        connProc->disconnect(this);
                                        m_busyMacs.remove(mac);
                                        connProc->deleteLater();
                                        refresh();
                                    });
                            connect(connProc, &QProcess::errorOccurred, this, [this, connProc, mac]() {
                                connProc->disconnect(this);
                                m_busyMacs.remove(mac);
                                connProc->deleteLater();
                                refresh();
                            });
                            connProc->start(QStringLiteral("bluetoothctl"),
                                            {QStringLiteral("--timeout"), QStringLiteral("15"), QStringLiteral("connect"), mac});
                        });
                connect(trustProc, &QProcess::errorOccurred, this, [this, trustProc, mac]() {
                    trustProc->disconnect(this);
                    m_busyMacs.remove(mac);
                    trustProc->deleteLater();
                    refresh();
                });
                trustProc->start(QStringLiteral("bluetoothctl"),
                                 {QStringLiteral("--timeout"), QStringLiteral("10"), QStringLiteral("trust"), mac});
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, mac]() {
        proc->disconnect(this);
        m_busyMacs.remove(mac);
        rebuildLists();
        proc->deleteLater();
    });

    proc->start(QStringLiteral("bluetoothctl"),
                {QStringLiteral("--agent"), QStringLiteral("NoInputNoOutput"),
                 QStringLiteral("--timeout"), QStringLiteral("20"),
                 QStringLiteral("pair"), mac});
}
