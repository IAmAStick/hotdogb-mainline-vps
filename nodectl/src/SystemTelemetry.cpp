#include "SystemTelemetry.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTextStream>

#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace {

constexpr int kHistorySamples = 60;

QString formatGiB(double gib, bool oneDecimal) {
    if (oneDecimal) {
        return QString::number(gib, 'f', 1);
    }
    return QString::number(std::round(gib), 'f', 0);
}

QString detectOsKernel() {
    QString distro = QStringLiteral("Arch ARM");
    QFile osRel(QStringLiteral("/etc/os-release"));
    if (osRel.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString text = QString::fromUtf8(osRel.readAll());
        if (text.contains(QStringLiteral("Alpine"), Qt::CaseInsensitive)) {
            distro = QStringLiteral("Alpine ARM");
        } else if (text.contains(QStringLiteral("Debian"), Qt::CaseInsensitive)) {
            distro = QStringLiteral("Debian ARM");
        } else if (text.contains(QStringLiteral("Arch"), Qt::CaseInsensitive)) {
            distro = QStringLiteral("Arch ARM");
        }
    }

    struct utsname uts {};
    QString kernel = QStringLiteral("7.0");
    if (uname(&uts) == 0) {
        const QString rel = QString::fromLatin1(uts.release);
        const QStringList parts = rel.split(QLatin1Char('.'));
        if (parts.size() >= 2) {
            kernel = parts[0] + QLatin1Char('.') + parts[1];
        } else if (!rel.isEmpty()) {
            kernel = rel;
        }
    }
    return QStringLiteral("%1 · Linux %2").arg(distro, kernel);
}

QString detectHostName() {
    char buf[128] = {};
    if (gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
        return QString::fromLatin1(buf);
    }
    return QStringLiteral("hotdogb-vps");
}

} // namespace

SystemTelemetry::SystemTelemetry(QObject *parent)
    : QObject(parent)
    , m_osKernelText(detectOsKernel())
    , m_hostName(detectHostName())
{
    m_cpuHistory.reserve(kHistorySamples);
    for (int i = 0; i < kHistorySamples; ++i) {
        m_cpuHistory.append(0);
    }

    m_backlightDir = findBacklightDir();
    if (!m_backlightDir.isEmpty()) {
        const int maxB = readFirstLine(m_backlightDir + QStringLiteral("/max_brightness")).toInt();
        if (maxB > 0) {
            m_maxBrightness = maxB;
        }
    }

    m_brightnessDebounce.setSingleShot(true);
    m_brightnessDebounce.setInterval(35);
    connect(&m_brightnessDebounce, &QTimer::timeout, this, [this]() {
        if (m_pendingBrightnessPct < 0) return;
        const int pct = std::clamp(m_pendingBrightnessPct, 1, 100);
        m_pendingBrightnessPct = -1;
        const int raw = std::max(1, static_cast<int>(std::round(pct * m_maxBrightness / 100.0)));
        m_savedRawBrightness = raw;
        applyBrightnessNow(raw);
    });

    m_volumeDebounce.setSingleShot(true);
    m_volumeDebounce.setInterval(60);
    connect(&m_volumeDebounce, &QTimer::timeout, this, [this]() {
        if (m_pendingVolumePct < 0) return;
        const int pct = std::clamp(m_pendingVolumePct, 0, 100);
        m_pendingVolumePct = -1;
        const QString volArg = QString::number(pct / 100.0, 'f', 2);
        runWpctl({QStringLiteral("set-volume"), QStringLiteral("@DEFAULT_AUDIO_SINK@"), volArg}, false);
        if (pct > 0 && m_audioMuted) {
            m_audioMuted = false;
            runWpctl({QStringLiteral("set-mute"), QStringLiteral("@DEFAULT_AUDIO_SINK@"), QStringLiteral("0")}, false);
            emit deviceControlChanged();
        }
    });

    connect(&m_fastTimer, &QTimer::timeout, this, &SystemTelemetry::pollFast);
    connect(&m_slowTimer, &QTimer::timeout, this, &SystemTelemetry::pollSlow);

    readChargeConfig();
    readBacklight();
    if (m_brightnessPercent == 0) {
        const int restore = std::max(40, static_cast<int>(std::round(0.45 * m_maxBrightness)));
        m_savedRawBrightness = restore;
        applyBrightnessNow(restore);
        readBacklight();
    }
    readBootSlot();
    pollFast();
    pollSlow();

    m_fastTimer.start(1000);
    m_slowTimer.start(5000);
}

QString SystemTelemetry::batteryBadgeText() const {
    if (!m_acOnline) {
        return QStringLiteral("Battery");
    }
    return m_charging ? QStringLiteral("Charging") : QStringLiteral("Holding");
}

QString SystemTelemetry::batteryOverviewSub() const {
    if (!m_acOnline) {
        return QStringLiteral("Discharging · %1% cap").arg(m_chargeLimit);
    }
    return QStringLiteral("%1 · %2% cap")
        .arg(m_charging ? QStringLiteral("Charging") : QStringLiteral("Holding"))
        .arg(m_chargeLimit);
}

QString SystemTelemetry::batteryDeviceSub() const {
    if (!m_acOnline) {
        return QStringLiteral("Running on battery power");
    }
    if (m_charging) {
        return QStringLiteral("Charging from USB-C power");
    }
    return QStringLiteral("USB-C power  ·  AC bypass");
}

QString SystemTelemetry::powerSourceText() const {
    return m_acOnline ? QStringLiteral("USB-C power") : QStringLiteral("Battery power");
}

QString SystemTelemetry::readFirstLine(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return QString::fromUtf8(f.readLine()).trimmed();
}

QString SystemTelemetry::findBacklightDir() {
    QDir dir(QStringLiteral("/sys/class/backlight"));
    const QStringList entries = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : entries) {
        const QString full = dir.filePath(name);
        if (QFileInfo::exists(full + QStringLiteral("/brightness"))) {
            return full;
        }
    }
    return {};
}

QString SystemTelemetry::findChargerDir() {
    const QStringList candidates = {
        QStringLiteral("/sys/class/power_supply/pm8150b-charger"),
        QStringLiteral("/sys/class/power_supply/pm8150b_charger"),
        QStringLiteral("/sys/class/power_supply/SMB2_charger"),
    };
    for (const QString &c : candidates) {
        if (QDir(c).exists()) {
            return c;
        }
    }
    QDir ps(QStringLiteral("/sys/class/power_supply"));
    for (const QString &name : ps.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString full = ps.filePath(name);
        const QString type = readFirstLine(full + QStringLiteral("/type"));
        if (type.startsWith(QStringLiteral("USB"), Qt::CaseInsensitive) ||
            type.compare(QStringLiteral("Mains"), Qt::CaseInsensitive) == 0) {
            return full;
        }
    }
    return {};
}

void SystemTelemetry::pollFast() {
    readCpu();
    readGpu();
    readSocTemp();
    readLoadAvg();
    readMemory();
    readBattery();
    emit fastChanged();
}

void SystemTelemetry::pollSlow() {
    readStorage();
    readUptime();
    readNetworkLocal();
    readSshSessions();
    readDisplayPort();
    readChargeConfig();
    if (!m_screenAsleep && m_pendingBrightnessPct < 0) {
        readBacklight();
    }
    pollWifiAsync();
    pollTailscaleAsync();
    if (m_pendingVolumePct < 0) {
        pollAudioAsync();
    }
    emit slowChanged();
}

void SystemTelemetry::readCpu() {
    const QString line = readFirstLine(QStringLiteral("/proc/stat"));
    if (!line.startsWith(QStringLiteral("cpu "))) {
        return;
    }
    const QStringList parts = line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    if (parts.size() < 5) {
        return;
    }
    quint64 total = 0;
    for (int i = 1; i < parts.size(); ++i) {
        total += parts[i].toULongLong();
    }
    const quint64 idle = parts[4].toULongLong() + (parts.size() > 5 ? parts[5].toULongLong() : 0);

    if (m_hasPrevCpu && total > m_prevTotal) {
        const quint64 deltaTotal = total - m_prevTotal;
        const quint64 deltaIdle = (idle >= m_prevIdle) ? (idle - m_prevIdle) : 0;
        const double busy = 100.0 * static_cast<double>(deltaTotal - deltaIdle) / static_cast<double>(deltaTotal);
        m_cpuPercent = std::clamp(static_cast<int>(std::round(busy)), 0, 100);
    }
    m_prevIdle = idle;
    m_prevTotal = total;
    m_hasPrevCpu = true;

    if (m_cpuHistory.size() >= kHistorySamples) {
        m_cpuHistory.removeFirst();
    }
    m_cpuHistory.append(m_cpuPercent);
}

void SystemTelemetry::readGpu() {
    // 1. KGSL style: "<busy> <total>"
    const QString kgsl = readFirstLine(QStringLiteral("/sys/class/kgsl/kgsl-3d0/gpubusy"));
    if (!kgsl.isEmpty()) {
        const QStringList p = kgsl.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        if (p.size() >= 2 && p[1].toDouble() > 0.0) {
            m_gpuPercent = std::clamp(static_cast<int>(std::round(100.0 * p[0].toDouble() / p[1].toDouble())), 0, 100);
            return;
        }
    }

    // 2. DRM gpu_busy_percent
    const QString drmBusy = readFirstLine(QStringLiteral("/sys/class/drm/card0/device/gpu_busy_percent"));
    if (!drmBusy.isEmpty()) {
        bool ok = false;
        const int v = drmBusy.toInt(&ok);
        if (ok) {
            m_gpuPercent = std::clamp(v, 0, 100);
            return;
        }
    }

    // 3. Adreno devfreq (e.g., /sys/class/devfreq/*gpu*/load -> "12@257000000Hz" or cur_freq / max_freq)
    QDir df(QStringLiteral("/sys/class/devfreq"));
    for (const QString &name : df.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!name.contains(QStringLiteral("gpu"), Qt::CaseInsensitive) &&
            !name.contains(QStringLiteral("2c00000"), Qt::CaseInsensitive)) {
            continue;
        }
        const QString base = df.filePath(name);
        const QString load = readFirstLine(base + QStringLiteral("/load"));
        if (!load.isEmpty()) {
            const QString left = load.section(QLatin1Char('@'), 0, 0).trimmed();
            bool ok = false;
            const int pct = left.toInt(&ok);
            if (ok) {
                m_gpuPercent = std::clamp(pct, 0, 100);
                return;
            }
        }
        const double cur = readFirstLine(base + QStringLiteral("/cur_freq")).toDouble();
        const double minF = readFirstLine(base + QStringLiteral("/min_freq")).toDouble();
        const double maxF = readFirstLine(base + QStringLiteral("/max_freq")).toDouble();
        if (maxF > minF && cur >= minF) {
            const double ratio = (cur - minF) / (maxF - minF);
            m_gpuPercent = std::clamp(static_cast<int>(std::round(ratio * 100.0)), 0, 100);
            return;
        }
    }
    m_gpuPercent = 0;
}

void SystemTelemetry::readSocTemp() {
    QDir thermal(QStringLiteral("/sys/class/thermal"));
    int maxCpuMilli = -1;
    int fallbackMilli = -1;

    const QStringList zones = thermal.entryList({QStringLiteral("thermal_zone*")}, QDir::Dirs);
    for (const QString &z : zones) {
        const QString base = thermal.filePath(z);
        const QString type = readFirstLine(base + QStringLiteral("/type")).toLower();
        bool ok = false;
        const int temp = readFirstLine(base + QStringLiteral("/temp")).toInt(&ok);
        if (!ok || temp <= 0 || temp > 130000) {
            continue;
        }
        if (type.startsWith(QStringLiteral("cpu")) || type.contains(QStringLiteral("cpuss"))) {
            maxCpuMilli = std::max(maxCpuMilli, temp);
        } else if (fallbackMilli < 0 && !type.contains(QStringLiteral("batt"))) {
            fallbackMilli = temp;
        }
    }

    const int chosen = (maxCpuMilli > 0) ? maxCpuMilli : fallbackMilli;
    if (chosen > 0) {
        m_socTempC = static_cast<int>(std::round(chosen / 1000.0));
    }
}

void SystemTelemetry::readLoadAvg() {
    const QString line = readFirstLine(QStringLiteral("/proc/loadavg"));
    const QStringList p = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (p.size() >= 3) {
        m_loadAvgText = QStringLiteral("%1 · %2 · %3").arg(p[0], p[1], p[2]);
    }
}

void SystemTelemetry::readMemory() {
    QFile f(QStringLiteral("/proc/meminfo"));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return;
    }
    double memTotalKB = 0, memAvailKB = 0, swapTotalKB = 0, swapFreeKB = 0;
    QTextStream in(&f);
    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.startsWith(QStringLiteral("MemTotal:"))) {
            memTotalKB = line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).value(1).toDouble();
        } else if (line.startsWith(QStringLiteral("MemAvailable:"))) {
            memAvailKB = line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).value(1).toDouble();
        } else if (line.startsWith(QStringLiteral("SwapTotal:"))) {
            swapTotalKB = line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).value(1).toDouble();
        } else if (line.startsWith(QStringLiteral("SwapFree:"))) {
            swapFreeKB = line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).value(1).toDouble();
        }
    }

    if (memTotalKB > 0) {
        const double totalGB = memTotalKB / (1024.0 * 1024.0);
        const double usedGB = std::max(0.0, (memTotalKB - memAvailKB) / (1024.0 * 1024.0));
        m_memoryRatio = std::clamp(usedGB / totalGB, 0.0, 1.0);
        m_memoryText = QStringLiteral("%1 / %2 GB").arg(formatGiB(usedGB, true), formatGiB(totalGB, true));
    }

    if (swapTotalKB > 0) {
        const double totalGB = swapTotalKB / (1024.0 * 1024.0);
        const double usedGB = std::max(0.0, (swapTotalKB - swapFreeKB) / (1024.0 * 1024.0));
        m_swapRatio = std::clamp(usedGB / totalGB, 0.0, 1.0);
        m_swapText = QStringLiteral("%1 / %2 GB").arg(formatGiB(usedGB, true), formatGiB(totalGB, true));
    } else {
        m_swapRatio = 0.0;
        m_swapText = QStringLiteral("0.0 / 0.0 GB");
    }
}

void SystemTelemetry::readStorage() {
    struct statvfs st {};
    if (statvfs("/", &st) != 0 || st.f_blocks == 0) {
        return;
    }
    const double totalBytes = static_cast<double>(st.f_blocks) * static_cast<double>(st.f_frsize);
    const double freeBytes = static_cast<double>(st.f_bavail) * static_cast<double>(st.f_frsize);
    const double usedBytes = std::max(0.0, totalBytes - freeBytes);
    const double totalGB = totalBytes / (1024.0 * 1024.0 * 1024.0);
    const double usedGB = usedBytes / (1024.0 * 1024.0 * 1024.0);

    m_storageRatio = std::clamp(usedGB / totalGB, 0.0, 1.0);
    m_storageText = QStringLiteral("%1 / %2 GB").arg(formatGiB(usedGB, true), formatGiB(totalGB, false));
}

void SystemTelemetry::readUptime() {
    const QString line = readFirstLine(QStringLiteral("/proc/uptime"));
    const double secs = line.section(QLatin1Char(' '), 0, 0).toDouble();
    const qint64 totalMinutes = static_cast<qint64>(secs / 60.0);
    const qint64 days = totalMinutes / (60 * 24);
    const qint64 hours = (totalMinutes / 60) % 24;
    const qint64 mins = totalMinutes % 60;

    if (days > 0) {
        m_uptimeText = QStringLiteral("Up %1d %2h").arg(days).arg(hours, 2, 10, QLatin1Char('0'));
    } else {
        m_uptimeText = QStringLiteral("Up %1h %2m").arg(hours).arg(mins, 2, 10, QLatin1Char('0'));
    }
}

void SystemTelemetry::readNetworkLocal() {
    struct ifaddrs *ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0) {
        return;
    }

    QString wifiIp;
    QString ethIp;
    QString usbIp;
    QString otherIp;

    for (struct ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) {
            continue;
        }
        const QString name = QString::fromLatin1(ifa->ifa_name);
        if (name.startsWith(QStringLiteral("docker")) ||
            name.startsWith(QStringLiteral("br-")) ||
            name.startsWith(QStringLiteral("veth")) ||
            name.startsWith(QStringLiteral("tailscale")) ||
            name.startsWith(QStringLiteral("wg"))) {
            continue;
        }

        char addrBuf[INET_ADDRSTRLEN] = {};
        auto *sin = reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr);
        if (!inet_ntop(AF_INET, &sin->sin_addr, addrBuf, sizeof(addrBuf))) {
            continue;
        }
        const QString ip = QString::fromLatin1(addrBuf);
        if (name.startsWith(QStringLiteral("wl"))) {
            wifiIp = ip;
        } else if (name.startsWith(QStringLiteral("en")) || name.startsWith(QStringLiteral("eth"))) {
            ethIp = ip;
        } else if (name.startsWith(QStringLiteral("usb"))) {
            usbIp = ip;
        } else if (otherIp.isEmpty()) {
            otherIp = ip;
        }
    }
    freeifaddrs(ifaddr);

    if (!wifiIp.isEmpty()) {
        m_ipAddress = wifiIp;
        m_online = true;
    } else if (!ethIp.isEmpty()) {
        m_ipAddress = ethIp;
        m_online = true;
    } else if (!usbIp.isEmpty()) {
        m_ipAddress = usbIp;
        m_online = true;
    } else if (!otherIp.isEmpty()) {
        m_ipAddress = otherIp;
        m_online = true;
    } else {
        m_ipAddress = QStringLiteral("Offline");
        m_online = false;
    }
}

void SystemTelemetry::readSshSessions() {
    auto countPort22 = [](const QString &path) -> int {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            return 0;
        }
        int count = 0;
        QTextStream in(&f);
        in.readLine(); // skip header
        while (!in.atEnd()) {
            const QString line = in.readLine().trimmed();
            const QStringList cols = line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
            if (cols.size() < 4) {
                continue;
            }
            // Local address is hexIP:hexPort, state 01 == TCP_ESTABLISHED
            const QString localPort = cols[1].section(QLatin1Char(':'), 1, 1);
            if (localPort.compare(QStringLiteral("0016"), Qt::CaseInsensitive) == 0 && cols[3] == QStringLiteral("01")) {
                ++count;
            }
        }
        return count;
    };
    m_sshSessions = countPort22(QStringLiteral("/proc/net/tcp")) + countPort22(QStringLiteral("/proc/net/tcp6"));
}

void SystemTelemetry::readBattery() {
    const QString gaugeDir = QStringLiteral("/sys/class/power_supply/bq27411-0");
    const QString chargerDir = findChargerDir();

    const QString capStr = readFirstLine(gaugeDir + QStringLiteral("/capacity"));
    if (!capStr.isEmpty()) {
        m_batteryPercent = std::clamp(capStr.toInt(), 0, 100);
    }

    const QString tempStr = readFirstLine(gaugeDir + QStringLiteral("/temp"));
    if (!tempStr.isEmpty()) {
        m_batteryTempC = static_cast<int>(std::round(tempStr.toDouble() / 10.0));
    }

    const QString gaugeStatus = readFirstLine(gaugeDir + QStringLiteral("/status"));
    const QString chgOnline = chargerDir.isEmpty() ? QString() : readFirstLine(chargerDir + QStringLiteral("/online"));
    const QString chgStatus = chargerDir.isEmpty() ? QString() : readFirstLine(chargerDir + QStringLiteral("/status"));

    m_acOnline = (chgOnline == QStringLiteral("1")) ||
                 (gaugeStatus == QStringLiteral("Charging")) ||
                 (gaugeStatus == QStringLiteral("Full"));
    m_charging = (chgStatus == QStringLiteral("Charging")) || (gaugeStatus == QStringLiteral("Charging"));

    double watts = 0.0;
    const QString powerNow = readFirstLine(gaugeDir + QStringLiteral("/power_now"));
    if (!powerNow.isEmpty() && powerNow.toDouble() != 0.0) {
        watts = std::abs(powerNow.toDouble()) / 1e6;
    } else {
        double uA = readFirstLine(gaugeDir + QStringLiteral("/current_now")).toDouble();
        double uV = readFirstLine(gaugeDir + QStringLiteral("/voltage_now")).toDouble();
        if (std::abs(uA) < 1.0 && !chargerDir.isEmpty()) {
            uA = readFirstLine(chargerDir + QStringLiteral("/current_now")).toDouble();
            uV = readFirstLine(chargerDir + QStringLiteral("/voltage_now")).toDouble();
        }
        if (uV > 0.0) {
            watts = std::abs(uA * uV) / 1e12;
        }
    }
    m_powerDrawText = QStringLiteral("%1 W").arg(QString::number(watts, 'f', 1));
}

void SystemTelemetry::readChargeConfig() {
    const QStringList paths = {
        QStringLiteral("/etc/hotdogb-charge.conf"),
        QStringLiteral("/etc/hotdogb-charge-guard.conf"),
    };
    int newLimit = m_chargeLimit;
    int newCutoff = m_thermalCutoffC;

    for (const QString &path : paths) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            continue;
        }
        QTextStream in(&f);
        while (!in.atEnd()) {
            const QString line = in.readLine().trimmed();
            if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
                continue;
            }
            const QString key = line.section(QLatin1Char('='), 0, 0).trimmed();
            QString val = line.section(QLatin1Char('='), 1).trimmed();
            val.remove(QLatin1Char('"')).remove(QLatin1Char('\''));
            bool ok = false;
            const int iv = val.toInt(&ok);
            if (!ok) continue;

            if (key == QStringLiteral("HIGH_PCT") && iv >= 20 && iv <= 100) {
                newLimit = iv;
            } else if (key == QStringLiteral("MAX_TEMP_DC") && iv >= 300 && iv <= 600) {
                newCutoff = static_cast<int>(std::round(iv / 10.0));
            }
        }
        break;
    }

    if (newLimit != m_chargeLimit || newCutoff != m_thermalCutoffC) {
        m_chargeLimit = newLimit;
        m_thermalCutoffC = newCutoff;
        emit deviceControlChanged();
    }
}

void SystemTelemetry::readBacklight() {
    if (m_backlightDir.isEmpty()) {
        m_backlightDir = findBacklightDir();
        if (m_backlightDir.isEmpty()) return;
    }
    const int maxB = readFirstLine(m_backlightDir + QStringLiteral("/max_brightness")).toInt();
    if (maxB > 0) {
        m_maxBrightness = maxB;
    }
    bool ok = false;
    const int cur = readFirstLine(m_backlightDir + QStringLiteral("/brightness")).toInt(&ok);
    if (ok && m_maxBrightness > 0) {
        const int pct = std::clamp(static_cast<int>(std::round(100.0 * cur / m_maxBrightness)), 0, 100);
        if (cur > 0) {
            m_savedRawBrightness = cur;
        }
        if (pct != m_brightnessPercent) {
            m_brightnessPercent = pct;
            emit deviceControlChanged();
        }
    }
}

void SystemTelemetry::readDisplayPort() {
    QDir drm(QStringLiteral("/sys/class/drm"));
    const QStringList entries = drm.entryList({QStringLiteral("card*-DP-*")}, QDir::Dirs);
    for (const QString &entry : entries) {
        const QString base = drm.filePath(entry);
        const QString st = readFirstLine(base + QStringLiteral("/status"));
        if (st == QStringLiteral("connected")) {
            m_dpConnected = true;
            const QString mode = readFirstLine(base + QStringLiteral("/modes"));
            QString formattedMode = mode.isEmpty() ? QStringLiteral("External display") : mode;
            formattedMode.replace(QLatin1Char('x'), QStringLiteral("×"));
            if (!formattedMode.contains(QStringLiteral("Hz"))) {
                formattedMode += QStringLiteral(" @ 60 Hz");
            }
            m_dpStatusText = formattedMode + QStringLiteral(" · KDE Plasma");
            return;
        }
    }
    m_dpConnected = false;
    m_dpStatusText = QStringLiteral("Disconnected · USB-C Alt-Mode");
}

void SystemTelemetry::readBootSlot() {
    const QString cmdline = readFirstLine(QStringLiteral("/proc/cmdline"));
    QString slot = QStringLiteral("A");
    if (cmdline.contains(QStringLiteral("androidboot.slot_suffix=_b"))) {
        slot = QStringLiteral("B");
    } else if (cmdline.contains(QStringLiteral("androidboot.slot_suffix=_a"))) {
        slot = QStringLiteral("A");
    }
    m_bootSlotText = QStringLiteral("Slot %1 · Verified").arg(slot);
}

void SystemTelemetry::pollWifiAsync() {
    if (m_wifiRunning) return;
    m_wifiRunning = true;

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int, QProcess::ExitStatus) {
                m_wifiRunning = false;
                const QString out = QString::fromUtf8(proc->readAllStandardOutput());
                proc->deleteLater();

                QString ssid;
                for (const QString &line : out.split(QLatin1Char('\n'))) {
                    const QString trimmed = line.trimmed();
                    if (trimmed.startsWith(QStringLiteral("SSID:"))) {
                        ssid = trimmed.mid(5).trimmed();
                        break;
                    }
                }
                const QString next = ssid.isEmpty()
                    ? (m_online ? QStringLiteral("Ethernet / USB LAN") : QStringLiteral("Wi-Fi disconnected"))
                    : ssid;
                if (next != m_wifiSsid) {
                    m_wifiSsid = next;
                    emit slowChanged();
                }
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc]() {
        m_wifiRunning = false;
        proc->deleteLater();
    });
    proc->start(QStringLiteral("iw"), {QStringLiteral("dev"), QStringLiteral("wlan0"), QStringLiteral("link")});
}

void SystemTelemetry::pollTailscaleAsync() {
    if (m_tailscaleRunning) return;
    m_tailscaleRunning = true;

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int exitCode, QProcess::ExitStatus) {
                m_tailscaleRunning = false;
                const QByteArray raw = proc->readAllStandardOutput();
                proc->deleteLater();

                bool connected = false;
                QString text = QStringLiteral("Tailscale offline");
                if (exitCode == 0) {
                    const QJsonDocument doc = QJsonDocument::fromJson(raw);
                    const QString state = doc.object().value(QStringLiteral("BackendState")).toString();
                    if (state == QStringLiteral("Running")) {
                        connected = true;
                        text = QStringLiteral("Tailscale connected");
                    } else if (!state.isEmpty()) {
                        text = QStringLiteral("Tailscale ") + state.toLower();
                    }
                }
                if (connected != m_tailscaleConnected || text != m_tailscaleText) {
                    m_tailscaleConnected = connected;
                    m_tailscaleText = text;
                    emit slowChanged();
                }
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc]() {
        m_tailscaleRunning = false;
        if (m_tailscaleConnected) {
            m_tailscaleConnected = false;
            m_tailscaleText = QStringLiteral("Tailscale not installed");
            emit slowChanged();
        }
        proc->deleteLater();
    });
    proc->start(QStringLiteral("tailscale"), {QStringLiteral("status"), QStringLiteral("--json")});
}

void SystemTelemetry::pollAudioAsync() {
    if (m_audioRunning) return;
    m_audioRunning = true;

    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc](int exitCode, QProcess::ExitStatus) {
                m_audioRunning = false;
                const QString out = QString::fromUtf8(proc->readAllStandardOutput()).trimmed();
                proc->deleteLater();
                if (exitCode != 0 || out.isEmpty()) return;

                // Output format: "Volume: 0.35" or "Volume: 0.35 [MUTED]"
                static const QRegularExpression re(QStringLiteral(R"(Volume:\s*([0-9.]+))"));
                const auto m = re.match(out);
                if (!m.hasMatch()) return;

                const int vol = std::clamp(static_cast<int>(std::round(m.captured(1).toDouble() * 100.0)), 0, 100);
                const bool muted = out.contains(QStringLiteral("[MUTED]"), Qt::CaseInsensitive);
                if (vol != m_volumePercent || muted != m_audioMuted) {
                    m_volumePercent = vol;
                    m_audioMuted = muted;
                    emit deviceControlChanged();
                }
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc]() {
        m_audioRunning = false;
        proc->deleteLater();
    });

    if (geteuid() == 0) {
        struct passwd *pw = getpwnam(m_audioUser.toUtf8().constData());
        const QString uidStr = pw ? QString::number(pw->pw_uid) : QStringLiteral("1000");
        proc->start(QStringLiteral("runuser"), {
            QStringLiteral("-u"), m_audioUser, QStringLiteral("--"),
            QStringLiteral("env"),
            QStringLiteral("XDG_RUNTIME_DIR=/run/user/") + uidStr,
            QStringLiteral("wpctl"), QStringLiteral("get-volume"), QStringLiteral("@DEFAULT_AUDIO_SINK@")
        });
    } else {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        if (!env.contains(QStringLiteral("XDG_RUNTIME_DIR"))) {
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), QStringLiteral("/run/user/%1").arg(getuid()));
        }
        proc->setProcessEnvironment(env);
        proc->start(QStringLiteral("wpctl"), {QStringLiteral("get-volume"), QStringLiteral("@DEFAULT_AUDIO_SINK@")});
    }
}

void SystemTelemetry::runWpctl(const QStringList &args, bool refreshAfter) {
    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, refreshAfter](int, QProcess::ExitStatus) {
                proc->deleteLater();
                if (refreshAfter) {
                    pollAudioAsync();
                }
            });
    connect(proc, &QProcess::errorOccurred, proc, &QObject::deleteLater);

    if (geteuid() == 0) {
        struct passwd *pw = getpwnam(m_audioUser.toUtf8().constData());
        const QString uidStr = pw ? QString::number(pw->pw_uid) : QStringLiteral("1000");
        QStringList full = {
            QStringLiteral("-u"), m_audioUser, QStringLiteral("--"),
            QStringLiteral("env"),
            QStringLiteral("XDG_RUNTIME_DIR=/run/user/") + uidStr,
            QStringLiteral("wpctl")
        };
        full.append(args);
        proc->start(QStringLiteral("runuser"), full);
    } else {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        if (!env.contains(QStringLiteral("XDG_RUNTIME_DIR"))) {
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), QStringLiteral("/run/user/%1").arg(getuid()));
        }
        proc->setProcessEnvironment(env);
        proc->start(QStringLiteral("wpctl"), args);
    }
}

void SystemTelemetry::runPrivileged(const QString &program, const QStringList &args) {
    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), proc, &QObject::deleteLater);
    connect(proc, &QProcess::errorOccurred, proc, &QObject::deleteLater);
    if (geteuid() == 0) {
        proc->start(program, args);
    } else {
        QStringList sudoArgs = {QStringLiteral("-n"), program};
        sudoArgs.append(args);
        proc->start(QStringLiteral("sudo"), sudoArgs);
    }
}

void SystemTelemetry::applyBrightnessNow(int rawValue) {
    if (m_backlightDir.isEmpty()) {
        m_backlightDir = findBacklightDir();
        if (m_backlightDir.isEmpty()) return;
    }
    const QString blPath = m_backlightDir + QStringLiteral("/brightness");
    const QByteArray payload = QByteArray::number(std::clamp(rawValue, 0, m_maxBrightness)) + "\n";

    QFile f(blPath);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        f.write(payload);
        f.close();
        return;
    }

    // Fallback for non-root user with NOPASSWD sudo
    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), proc, &QObject::deleteLater);
    connect(proc, &QProcess::errorOccurred, proc, &QObject::deleteLater);
    proc->start(QStringLiteral("sudo"), {QStringLiteral("-n"), QStringLiteral("tee"), blPath});
    proc->write(payload);
    proc->closeWriteChannel();
}

void SystemTelemetry::setChargeLimit(int pct) {
    if (pct != 50 && pct != 60 && pct != 80) {
        return;
    }
    const int lowPct = std::max(10, pct - 10);
    m_chargeLimit = pct;
    emit deviceControlChanged();
    emit fastChanged();

    const QString confPath = QStringLiteral("/etc/hotdogb-charge.conf");
    QStringList lines;
    QFile existing(confPath);
    if (existing.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream in(&existing);
        while (!in.atEnd()) {
            const QString line = in.readLine();
            if (line.startsWith(QStringLiteral("LOW_PCT=")) || line.startsWith(QStringLiteral("HIGH_PCT="))) {
                continue;
            }
            lines.append(line);
        }
    }
    lines.append(QStringLiteral("LOW_PCT=%1").arg(lowPct));
    lines.append(QStringLiteral("HIGH_PCT=%1").arg(pct));
    const QByteArray content = (lines.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();

    bool wrote = false;
    QFile out(confPath);
    if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        out.write(content);
        out.close();
        wrote = true;
    }

    if (wrote) {
        runPrivileged(QStringLiteral("systemctl"), {QStringLiteral("restart"), QStringLiteral("hotdogb-charge-guard.service")});
    } else {
        auto *proc = new QProcess(this);
        connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [this, proc](int, QProcess::ExitStatus) {
                    proc->deleteLater();
                    runPrivileged(QStringLiteral("systemctl"), {QStringLiteral("restart"), QStringLiteral("hotdogb-charge-guard.service")});
                });
        connect(proc, &QProcess::errorOccurred, proc, &QObject::deleteLater);
        proc->start(QStringLiteral("sudo"), {QStringLiteral("-n"), QStringLiteral("tee"), confPath});
        proc->write(content);
        proc->closeWriteChannel();
    }
}

void SystemTelemetry::setBrightness(int pct) {
    const int clamped = std::clamp(pct, 1, 100);
    if (clamped != m_brightnessPercent) {
        m_brightnessPercent = clamped;
        emit deviceControlChanged();
    }
    m_pendingBrightnessPct = clamped;
    m_brightnessDebounce.start();
}

void SystemTelemetry::setVolume(int pct) {
    const int clamped = std::clamp(pct, 0, 100);
    if (clamped != m_volumePercent) {
        m_volumePercent = clamped;
        emit deviceControlChanged();
    }
    m_pendingVolumePct = clamped;
    m_volumeDebounce.start();
}

void SystemTelemetry::toggleMute() {
    m_audioMuted = !m_audioMuted;
    emit deviceControlChanged();
    runWpctl({QStringLiteral("set-mute"), QStringLiteral("@DEFAULT_AUDIO_SINK@"), m_audioMuted ? QStringLiteral("1") : QStringLiteral("0")}, true);
}

void SystemTelemetry::sleepScreen() {
    if (m_screenAsleep) return;
    if (m_brightnessPercent > 0 && m_maxBrightness > 0) {
        m_savedRawBrightness = std::max(40, static_cast<int>(std::round(m_brightnessPercent * m_maxBrightness / 100.0)));
    }
    m_screenAsleep = true;
    applyBrightnessNow(0);
    emit deviceControlChanged();
}

void SystemTelemetry::wakeScreen() {
    if (!m_screenAsleep) return;
    m_screenAsleep = false;
    const int restore = std::max(40, m_savedRawBrightness);
    applyBrightnessNow(restore);
    m_brightnessPercent = std::clamp(static_cast<int>(std::round(100.0 * restore / std::max(1, m_maxBrightness))), 1, 100);
    emit deviceControlChanged();
}

void SystemTelemetry::rebootHost() {
    runPrivileged(QStringLiteral("systemctl"), {QStringLiteral("reboot")});
}

void SystemTelemetry::powerOffHost() {
    runPrivileged(QStringLiteral("systemctl"), {QStringLiteral("poweroff")});
}
