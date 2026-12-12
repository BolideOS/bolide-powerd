#include "powersupplyobserver.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QSocketNotifier>
#include <QtEndian>
#include <cerrno>
#include <cstring>
#include <linux/filter.h>
#include <linux/netlink.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr int kMaxSupplies = 8;
constexpr int kMaxHeaderBytes = 480;
constexpr int kMaxMessageBytes = 4096;
constexpr int kReceiveBudget = 8;
constexpr int kActionPrefixBytes = 7; // "change@" or "remove@"
constexpr int kMaxHeaderComparisons = kMaxHeaderBytes / 4 + 3;
static_assert(2 * kMaxHeaderComparisons + 1 <= 255, "BPF jump bound");
static_assert(2 * kMaxSupplies * (2 * kMaxHeaderComparisons + 3) + 1 <=
              BPF_MAXINSNS, "BPF program bound");

QString socketError(const QString &reason, int error)
{
    return reason + QStringLiteral(": ") +
        QString::fromLocal8Bit(std::strerror(error));
}

int readFlag(const QByteArray &field, int valueOffset)
{
    if (field.size() != valueOffset + 1)
        return -1;
    const char value = field.at(valueOffset);
    return value == '0' || value == '1' ? value - '0' : -1;
}

qint64 bootTimeMs()
{
    timespec now = {};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0)
        return -1;
    return qint64(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

void matchHeader(std::vector<sock_filter> &filter, const QByteArray &header)
{
    // A kobject datagram starts with a NUL-terminated "action@DEVPATH".
    // Reject other events in the socket, before they can schedule powerd.
    const size_t start = filter.size();
    filter.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0));
    filter.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K,
                              static_cast<quint32>(header.size()), 0, 0));
    for (int offset = 0; offset < header.size();) {
        const bool word = header.size() - offset >= 4;
        const quint32 value = word
            ? qFromBigEndian<quint32>(header.constData() + offset)
            : static_cast<quint8>(header.at(offset));
        const auto load = static_cast<quint16>(
            BPF_LD | BPF_ABS | (word ? BPF_W : BPF_B));
        filter.push_back(BPF_STMT(load, static_cast<quint32>(offset)));
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, 0, 0));
        offset += word ? 4 : 1;
    }
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, 0xffffffffU));
    // The header bound keeps the forward jump within the classic BPF byte.
    // Each failed comparison skips the rest of this header, including ACCEPT.
    for (size_t i = start + 1; i + 1 < filter.size(); i += 2)
        filter[i].jf = static_cast<quint8>(filter.size() - i - 1);
}

} // namespace

PowerSupplyObserver::PowerSupplyObserver(QObject *parent)
    : QObject(parent)
{
}

PowerSupplyObserver::~PowerSupplyObserver()
{
    closeListener();
}

void PowerSupplyObserver::start(
    const QStringList &chargerPaths, const QString &batteryPath)
{
    start(chargerPaths, batteryPath, QStringLiteral("/sys"), -1);
}

void PowerSupplyObserver::start(
    const QStringList &chargerPaths, const QString &batteryPath,
    const QString &sysfsRoot, int testSocket)
{
    if (m_state != QLatin1String("not_started"))
        return;
    m_fd = testSocket;
    m_kernelSenderRequired = testSocket < 0;

    const int supplyCount =
        chargerPaths.size() + (batteryPath.isEmpty() ? 0 : 1);
    if (supplyCount > kMaxSupplies) {
        fail(QStringLiteral("unsupported"), QStringLiteral("too-many-supplies"));
        return;
    }
    const QString devices = sysfsRoot + QStringLiteral("/devices/");
    QStringList observedPaths = chargerPaths;
    if (!batteryPath.isEmpty() && !observedPaths.contains(batteryPath))
        observedPaths.append(batteryPath);
    for (const QString &path : observedPaths) {
        const bool battery = path == batteryPath;
        const bool online = QFileInfo::exists(path + QStringLiteral("/online"));
        const bool present = QFileInfo::exists(path + QStringLiteral("/present"));
        const bool capacity =
            QFileInfo::exists(path + QStringLiteral("/capacity"));
        const bool status =
            QFileInfo::exists(path + QStringLiteral("/status"));
        if ((!battery && !online && !present) ||
            (battery && !capacity && !status)) {
            m_unobservableSupplies.append(QFileInfo(path).fileName());
            continue;
        }
        const QFileInfo node(QFileInfo(path).canonicalFilePath());
        const QString canonical = node.filePath();
        if (!canonical.startsWith(devices) ||
            node.dir().dirName() != QLatin1String("power_supply")) {
            fail(QStringLiteral("unsupported"), QStringLiteral("unmapped-supply-path"));
            return;
        }
        const QByteArray devpath = QFile::encodeName(canonical.mid(sysfsRoot.size()));
        if (kActionPrefixBytes + devpath.size() + 1 > kMaxHeaderBytes) {
            fail(QStringLiteral("unsupported"), QStringLiteral("supply-path-too-long"));
            return;
        }
        m_supplies.insert(
            devpath, {node.fileName(), online, present, battery});
    }
    if (m_supplies.isEmpty()) {
        fail(QStringLiteral("unsupported"),
             batteryPath.isEmpty()
                 ? QStringLiteral("no-online-or-present-supply")
                 : QStringLiteral("no-observable-power-supply"));
        return;
    }
    if (m_kernelSenderRequired) {
        m_fd = ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        NETLINK_KOBJECT_UEVENT);
        if (m_fd < 0) {
            fail(QStringLiteral("fault"), socketError(QStringLiteral("uevent-socket"), errno));
            return;
        }
    }
    if (!attachFilter()) {
        fail(QStringLiteral("fault"), socketError(QStringLiteral("uevent-filter"), errno));
        return;
    }
    if (m_kernelSenderRequired) {
        sockaddr_nl endpoint = {};
        endpoint.nl_family = AF_NETLINK;
        endpoint.nl_groups = 1; // Kernel multicast, not rebroadcast udev events.
        if (::bind(m_fd, reinterpret_cast<const sockaddr *>(&endpoint),
                   sizeof(endpoint)) < 0) {
            fail(QStringLiteral("fault"), socketError(QStringLiteral("uevent-bind"), errno));
            return;
        }
    }

    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated,
            this, &PowerSupplyObserver::drain);
    m_state = QStringLiteral("listening");
}

bool PowerSupplyObserver::attachFilter() const
{
    std::vector<sock_filter> filter;
    for (auto it = m_supplies.constBegin(); it != m_supplies.constEnd(); ++it) {
        matchHeader(filter, QByteArrayLiteral("change@") + it.key() + '\0');
        matchHeader(filter, QByteArrayLiteral("remove@") + it.key() + '\0');
    }
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, 0));
    const sock_fprog program = {static_cast<unsigned short>(filter.size()), filter.data()};
    return ::setsockopt(m_fd, SOL_SOCKET, SO_ATTACH_FILTER,
                        &program, sizeof(program)) == 0;
}

void PowerSupplyObserver::drain()
{
    char buffer[kMaxMessageBytes];
    for (int i = 0; i < kReceiveBudget && m_fd >= 0; ++i) {
        sockaddr_nl source = {};
        socklen_t sourceSize = sizeof(source);
        const ssize_t size = ::recvfrom(
            m_fd, buffer, sizeof(buffer), MSG_DONTWAIT | MSG_TRUNC,
            reinterpret_cast<sockaddr *>(&source), &sourceSize);
        if (size < 0) {
            const int error = errno;
            if (error == EINTR)
                continue;
            if (error != EAGAIN && error != EWOULDBLOCK)
                fail(QStringLiteral("fault"), socketError(QStringLiteral("uevent-receive"), error));
            return;
        }
        if (m_kernelSenderRequired &&
            (sourceSize != sizeof(source) || source.nl_family != AF_NETLINK ||
             source.nl_pid != 0))
            continue;
        if (size > kMaxMessageBytes) {
            fail(QStringLiteral("fault"), QStringLiteral("uevent-truncated"));
            return;
        }
        observe(QByteArray::fromRawData(buffer, static_cast<int>(size)));
    }
}

void PowerSupplyObserver::observe(const QByteArray &message)
{
    const int endOfHeader = message.indexOf('\0');
    if (endOfHeader < kActionPrefixBytes)
        return;
    const QByteArray devpath = QByteArray::fromRawData(
        message.constData() + kActionPrefixBytes, endOfHeader - kActionPrefixBytes);
    auto it = m_supplies.find(devpath);
    if (it == m_supplies.end())
        return;
    if (message.startsWith("remove@")) {
        fail(QStringLiteral("fault"), QStringLiteral("observed-supply-removed"));
        return;
    }
    if (!message.startsWith("change@"))
        return;

    Supply &supply = it.value();
    ++supply.events;
    supply.observedBoottimeMs = bootTimeMs();
    supply.connected = -1;
    constexpr char onlineKey[] = "POWER_SUPPLY_ONLINE=";
    constexpr char presentKey[] = "POWER_SUPPLY_PRESENT=";
    bool subsystem = false;
    bool seenOnline = false;
    bool seenPresent = false;
    bool seenCapacity = false;
    bool seenStatus = false;
    int online = -1;
    int present = -1;
    for (int begin = endOfHeader + 1; begin < message.size();) {
        const int end = message.indexOf('\0', begin);
        if (end < 0)
            return;
        const QByteArray field = QByteArray::fromRawData(message.constData() + begin,
                                                         end - begin);
        if (field == "SUBSYSTEM=power_supply") {
            subsystem = true;
        } else if (supply.hasOnline && field.startsWith(onlineKey)) {
            if (seenOnline)
                return;
            seenOnline = true;
            online = readFlag(field, sizeof(onlineKey) - 1);
        } else if (supply.hasPresent && field.startsWith(presentKey)) {
            if (seenPresent)
                return;
            seenPresent = true;
            present = readFlag(field, sizeof(presentKey) - 1);
        } else if (supply.battery &&
                   field.startsWith("POWER_SUPPLY_CAPACITY=")) {
            seenCapacity = true;
        } else if (supply.battery &&
                   field.startsWith("POWER_SUPPLY_STATUS=")) {
            seenStatus = true;
        }
        begin = end + 1;
    }
    if (!subsystem)
        return;
    if (supply.battery) {
        if (!seenCapacity && !seenStatus)
            return;
        supply.connected = 1;
        emit supplyChanged();
        return;
    }
    if ((supply.hasOnline && online < 0) ||
        (supply.hasPresent && present < 0))
        return;
    supply.connected = online == 1 || present == 1;
    emit chargerStateObserved(
        supply.name, supply.connected != 0,
        supply.observedBoottimeMs);
}

void PowerSupplyObserver::fail(const QString &state, const QString &reason)
{
    m_state = state;
    m_reason = reason;
    closeListener();
    qWarning() << "Power-supply charger observer:" << state << reason
               << "(legacy battery/display handling unchanged)";
}

void PowerSupplyObserver::closeListener()
{
    if (m_notifier)
        m_notifier->setEnabled(false);
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

QJsonObject PowerSupplyObserver::diagnostics() const
{
    QJsonObject result{{QStringLiteral("source"), QStringLiteral("kernel_power_supply")},
                       {QStringLiteral("state"), m_state}};
    if (!m_reason.isEmpty())
        result[QStringLiteral("reason")] = m_reason;
    if (!m_unobservableSupplies.isEmpty())
        result[QStringLiteral("unobservable_supplies")] =
            QJsonArray::fromStringList(m_unobservableSupplies);
    if (m_state != QLatin1String("listening"))
        return result;

    QJsonObject supplies;
    for (const Supply &supply : m_supplies) {
        QJsonObject entry{
            {QStringLiteral("state"), supply.connected >= 0
                ? QStringLiteral("observed") : supply.events > 0
                ? QStringLiteral("invalid_event") : QStringLiteral("awaiting_event")},
            {QStringLiteral("events"), static_cast<double>(supply.events)},
        };
        if (supply.battery)
            entry[QStringLiteral("type")] = QStringLiteral("battery");
        else
            entry[QStringLiteral("type")] = QStringLiteral("charger");
        if (!supply.battery && supply.connected >= 0)
            entry[QStringLiteral("charger_connected")] = supply.connected != 0;
        if (supply.observedBoottimeMs >= 0)
            entry[QStringLiteral("observed_boottime_ms")] =
                static_cast<double>(supply.observedBoottimeMs);
        supplies[supply.name] = entry;
    }
    result[QStringLiteral("supplies")] = supplies;
    return result;
}
