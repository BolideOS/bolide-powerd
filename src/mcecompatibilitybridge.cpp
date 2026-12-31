#include "mcecompatibilitybridge.h"
#include "kernelwakelock.h"

#include "batterymonitor.h"
#include "displaybrightness.h"
#include "displaycontroller.h"
#include "monotonic.h"
#include "radiocontroller.h"

#include <QDBusConnectionInterface>
#include <QCryptographicHash>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusVariant>
#include <QDebug>
#include <QFile>
#include <utility>

namespace {

qint64 keepaliveTimeMs()
{
    timespec now{};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0)
        return -1;
    return static_cast<qint64>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

QByteArray cpuKeepaliveWakeName(const QString &sender, const QString &context)
{
    const QByteArray identity = sender.toUtf8() + '\0' + context.toUtf8();
    return QByteArrayLiteral("bolide_mce_cpu-keepalive_") +
        QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex();
}

const auto kPowerdService = QStringLiteral("org.bolideos.powerd");
const auto kMceService = QStringLiteral("com.nokia.mce");
const auto kVolandService = QStringLiteral("com.nokia.voland");
const auto kMceRequestPath = QStringLiteral("/com/nokia/mce/request");
const auto kMceSignalPath = QStringLiteral("/com/nokia/mce/signal");
const auto kMceRequestInterface = QStringLiteral("com.nokia.mce.request");
const auto kMceSignalInterface = QStringLiteral("com.nokia.mce.signal");
constexpr int kVisualLeaseMs = 60000;
constexpr int kRtcWakeHandoffMs = 5000;
constexpr int kMinBlankingLeaseMs = 1000;
constexpr int kMaxBlankingLeaseMs = 300000;

const auto kAod =
    QStringLiteral("/system/osso/dsm/display/use_low_power_mode");
const auto kTilt =
    QStringLiteral("/system/osso/dsm/display/wrist_sensor_enabled");
const auto kTap =
    QStringLiteral("/system/osso/dsm/powerkey/actions_gesture4");
const auto kBlank =
    QStringLiteral("/system/osso/dsm/display/inhibit_blank_mode");
const auto kLockBlank =
    QStringLiteral("/system/osso/dsm/locks/tklock_blank_disable");
const auto kBrightness =
    QStringLiteral("/system/osso/dsm/display/display_brightness");
// Read only. Without it clients take the maximum to be 0.
const auto kMaxBrightness = QStringLiteral(
    "/system/osso/dsm/display/max_display_brightness_levels");

constexpr quint32 kMaster = 1U << 0;
constexpr quint32 kCellular = 1U << 1;
constexpr quint32 kWlan = 1U << 2;
constexpr quint32 kBluetooth = 1U << 3;
constexpr quint32 kNfc = 1U << 4;
constexpr quint32 kAllRadios =
    kMaster | kCellular | kWlan | kBluetooth | kNfc;

bool callerOwnsService(
    const QDBusConnection &connection, const QString &caller,
    const QString &service)
{
    QDBusConnectionInterface *busInterface = connection.interface();
    if (!busInterface)
        return false;
    const QDBusReply<QString> owner = busInterface->serviceOwner(service);
    return owner.isValid() && owner.value() == caller;
}

QString requestIntrospection()
{
    return QStringLiteral(R"XML(
 <interface name="com.nokia.mce.request">
  <method name="get_display_status"><arg direction="out" type="s" name="display_state_curr"/></method>
  <method name="req_display_state_on"/>
  <method name="req_display_state_dim"/>
  <method name="req_display_state_off"/>
  <method name="req_display_state_lpm"/>
  <method name="req_display_blanking_pause"/>
  <method name="req_display_cancel_blanking_pause"/>
  <method name="get_display_blanking_pause_allowed"><arg direction="out" type="b" name="allowed"/></method>
  <method name="get_display_blanking_pause"><arg direction="out" type="s" name="blanking_pause"/></method>
  <method name="get_display_blanking_inhibit"><arg direction="out" type="s" name="blanking_inhibit"/></method>
  <method name="get_display_blanking_policy"><arg direction="out" type="s" name="blanking_policy"/></method>
  <method name="notification_begin_req"><arg direction="in" type="s" name="name"/><arg direction="in" type="i" name="duration"/><arg direction="in" type="i" name="extend"/></method>
  <method name="notification_end_req"><arg direction="in" type="s" name="name"/><arg direction="in" type="i" name="linger"/></method>
  <method name="get_battery_level"><arg direction="out" type="i" name="battery_level"/></method>
  <method name="get_battery_state"><arg direction="out" type="s" name="battery_state"/></method>
  <method name="get_battery_status"><arg direction="out" type="s" name="battery_status"/></method>
  <method name="get_charger_state"><arg direction="out" type="s" name="charger_state"/></method>
  <method name="get_charger_type"><arg direction="out" type="s" name="charger_type"/></method>
  <method name="get_usb_cable_state"><arg direction="out" type="s" name="cable_state"/></method>
  <method name="get_charging_state"><arg direction="out" type="s" name="charging_state"/></method>
  <method name="get_radio_states"><arg direction="out" type="u" name="states"/></method>
  <method name="req_radio_states_change"><arg direction="in" type="u" name="states"/><arg direction="in" type="u" name="mask"/></method>
  <method name="get_tklock_mode"><arg direction="out" type="s" name="mode"/></method>
  <method name="req_tklock_mode_change"><arg direction="in" type="s" name="mode"/></method>
  <method name="get_inactivity_status"><arg direction="out" type="b" name="inactive"/></method>
  <method name="get_touch_input_policy"><arg direction="out" type="s" name="policy"/></method>
  <method name="get_keypad_input_policy"><arg direction="out" type="s" name="policy"/></method>
  <method name="get_call_state"><arg direction="out" type="s" name="call_state"/><arg direction="out" type="s" name="call_type"/></method>
  <method name="get_memory_level"><arg direction="out" type="s" name="level"/></method>
  <method name="get_psm_state"><arg direction="out" type="b" name="active"/></method>
  <method name="get_lpm_available"><arg direction="out" type="b" name="available"/></method>
  <method name="set_lpm_supported"><arg direction="out" type="b" name="enabled"/></method>
  <method name="req_cpu_keepalive_wakeup"><arg direction="out" type="b" name="success"/></method>
  <method name="req_cpu_keepalive_period"><arg direction="in" type="s" name="context"/><arg direction="out" type="i" name="period"/></method>
  <method name="req_cpu_keepalive_start"><arg direction="in" type="s" name="context"/><arg direction="out" type="b" name="success"/></method>
  <method name="req_cpu_keepalive_stop"><arg direction="in" type="s" name="context"/><arg direction="out" type="b" name="success"/></method>
  <method name="get_config"><arg direction="in" type="s" name="key"/><arg direction="out" type="v" name="value"/></method>
  <method name="set_config"><arg direction="in" type="s" name="key"/><arg direction="in" type="v" name="value"/><arg direction="out" type="b" name="success"/></method>
  <method name="get_config_all"><arg direction="out" type="a{sv}" name="values"/></method>
  <method name="reset_config"><arg direction="in" type="s" name="key"/><arg direction="out" type="i" name="count"/></method>
  <method name="get_version"><arg direction="out" type="s" name="version"/></method>
 </interface>
)XML");
}

QString signalIntrospection()
{
    return QStringLiteral(R"XML(
 <interface name="com.nokia.mce.signal">
  <signal name="display_status_ind"><arg type="s" name="display_state_curr"/></signal>
  <signal name="system_inactivity_ind"><arg type="b" name="inactive"/></signal>
  <signal name="battery_level_ind"><arg type="i" name="battery_level"/></signal>
  <signal name="battery_state_ind"><arg type="s" name="battery_state"/></signal>
  <signal name="battery_status_ind"><arg type="s" name="battery_status"/></signal>
  <signal name="charger_state_ind"><arg type="s" name="charger_state"/></signal>
  <signal name="charger_type_ind"><arg type="s" name="charger_type"/></signal>
  <signal name="usb_cable_state_ind"><arg type="s" name="cable_state"/></signal>
  <signal name="radio_states_ind"><arg type="u" name="states"/></signal>
  <signal name="tklock_mode_ind"><arg type="s" name="mode"/></signal>
  <signal name="touch_input_policy_ind"><arg type="s" name="policy"/></signal>
  <signal name="keypad_input_policy_ind"><arg type="s" name="policy"/></signal>
  <signal name="alarm_ui_feedback_ind"><arg type="s" name="event"/></signal>
  <signal name="config_change_ind"><arg type="s" name="key"/><arg type="v" name="value"/></signal>
 </interface>
)XML");
}

} // namespace

QString MceCompatibilityBridge::requestPath()
{
    return kMceRequestPath;
}

QString MceCompatibilityBridge::signalPath()
{
    return kMceSignalPath;
}

QString MceCompatibilityBridge::serviceName()
{
    return kMceService;
}

MceCompatibilityBridge::MceCompatibilityBridge(
    const QDBusConnection &bus, DisplayController *display,
    BatteryMonitor *battery, RadioController *radios,
    QObject *parent, QString wakeLockDirectory)
    : QDBusVirtualObject(parent)
    , m_bus(bus)
    , m_display(display)
    , m_battery(battery)
    , m_radios(radios)
    , m_wakeLockDirectory(std::move(wakeLockDirectory))
{
    m_config.insert(kAod, false);
    m_config.insert(kTilt, false);
    m_config.insert(kTap, QString());
    m_config.insert(kBlank, 0);
    m_config.insert(kLockBlank, 0);
    m_config.insert(kMaxBrightness, int(DisplayBrightness::kMaxPercent));

    if (m_display) {
        connect(m_display, &DisplayController::displayStateChanged,
                this, &MceCompatibilityBridge::onDisplayStateChanged);
        connect(m_display, &DisplayController::operationFinished,
                this, &MceCompatibilityBridge::onDisplayOperationFinished);
        // A press that blanks a lit display is still the power-key answer to
        // a ringing alarm, which the presenter turns into a snooze.
        connect(m_display, &DisplayController::physicalButtonBlankedDisplay,
                this, &MceCompatibilityBridge::notePhysicalWakeInput);
    }
    if (m_battery) {
        connect(m_battery, &BatteryMonitor::levelChanged,
                this, &MceCompatibilityBridge::onBatteryChanged);
        connect(m_battery, &BatteryMonitor::chargingChanged,
                this, &MceCompatibilityBridge::onBatteryChanged);
        connect(m_battery, &BatteryMonitor::chargerConnectedChanged,
                this,
                &MceCompatibilityBridge::onChargerConnectedChanged);
    }
    if (m_radios) {
        // The idle shutdown turns the user's request off without a request
        // from the shell, whose toggle has to follow it.
        auto announceRadioStates = [this] {
            emitSignal(QStringLiteral("radio_states_ind"), {radioStates()});
        };
        connect(m_radios, &RadioController::radioIdleShutdown, this,
                announceRadioStates);
        connect(m_radios, &RadioController::radioScheduledStart, this,
                announceRadioStates);
    }
    m_bus.connect(
        QString(), QStringLiteral("/com/nokia/time"),
        QStringLiteral("com.nokia.time"), QStringLiteral("wakeup_event"),
        QStringLiteral(""), this, SLOT(onTimedWakeup()));
    m_bus.connect(
        QString(), QStringLiteral("/com/nokia/time"),
        QStringLiteral("com.nokia.time"),
        QStringLiteral("next_bootup_event"), QStringLiteral("ii"),
        this, SLOT(onTimedNextBootupEvent(int,int,QDBusMessage)));
    m_bus.connect(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameOwnerChanged"), QStringLiteral("sss"),
        this, SLOT(onClientOwnerChanged(QString,QString,QString)));
}

MceCompatibilityBridge::~MceCompatibilityBridge()
{
    stop();
}

void MceCompatibilityBridge::setBrightness(DisplayBrightness *brightness)
{
    m_brightness = brightness;
    if (m_brightness)
        m_config.insert(kBrightness, m_brightness->percent());
    else
        m_config.remove(kBrightness);
}

bool MceCompatibilityBridge::active() const
{
    return m_active;
}

bool MceCompatibilityBridge::start()
{
    if (m_active)
        return true;
    if (!m_bus.isConnected()) {
        qCritical() << "MCE compatibility bridge: D-Bus disconnected";
        return false;
    }
    if (!ownsPowerdService()) {
        qCritical()
            << "MCE compatibility bridge: shared connection does not own"
            << kPowerdService;
        return false;
    }
    if (!m_bus.registerVirtualObject(kMceRequestPath, this) ||
        !m_bus.registerVirtualObject(kMceSignalPath, this)) {
        m_bus.unregisterObject(kMceRequestPath);
        m_bus.unregisterObject(kMceSignalPath);
        qCritical() << "MCE compatibility bridge: cannot register objects"
                    << m_bus.lastError().message();
        return false;
    }
    if (!m_bus.registerService(kMceService)) {
        m_bus.unregisterObject(kMceRequestPath);
        m_bus.unregisterObject(kMceSignalPath);
        qCritical() << "MCE compatibility bridge: cannot own"
                    << kMceService << m_bus.lastError().message();
        return false;
    }
    m_active = true;
    if (m_brightness) {
        m_brightness->apply();
        // The shell reads its settings before the renderer, and therefore
        // this bridge, is available, so it would otherwise keep a default.
        emitSignal(
            QStringLiteral("config_change_ind"),
            {kBrightness,
             QVariant::fromValue(QDBusVariant(m_brightness->percent()))});
    }
    onDisplayStateChanged();
    publishBatteryState();
    if (m_battery && m_battery->chargerConnected())
        showChargerNotice();
    qInfo() << "MCE compatibility bridge owns" << kMceService;
    return true;
}

void MceCompatibilityBridge::stop()
{
    if (!m_active)
        return;
    m_active = false;
    const auto cpuOwners = m_cpuKeepaliveSessions.keys();
    for (const QString &sender : cpuOwners)
        clearCpuKeepaliveOwner(sender);
    if (m_display) {
        for (auto it = m_leaseIds.constBegin();
             it != m_leaseIds.constEnd(); ++it)
            m_display->releaseInputLease(it.key(), it.value());
    }
    for (auto it = m_pendingLeaseOwners.constBegin();
         it != m_pendingLeaseOwners.constEnd(); ++it)
        m_releaseRequested.insert(it.value());
    m_leaseIds.clear();
    m_bus.unregisterService(kMceService);
    m_bus.unregisterObject(kMceRequestPath);
    m_bus.unregisterObject(kMceSignalPath);
}

bool MceCompatibilityBridge::ownsPowerdService() const
{
    QDBusConnectionInterface *dbus = m_bus.interface();
    if (!dbus)
        return false;
    const QDBusReply<QString> owner =
        dbus->serviceOwner(kPowerdService);
    return owner.isValid() && owner.value() == m_bus.baseService();
}

QJsonObject MceCompatibilityBridge::diagnostics() const
{
    const qint64 now = keepaliveTimeMs();
    int cpuSessions = 0;
    for (const auto &sessions : m_cpuKeepaliveSessions) {
        for (qint64 deadline : sessions) {
            if (deadline > now)
                ++cpuSessions;
        }
    }
    QJsonObject result{
        {QStringLiteral("active"), m_active},
        {QStringLiteral("wake_lock_acquisitions"),
         static_cast<double>(m_wakeLockAcquisitions)},
        {QStringLiteral("wake_lock_failures"),
         static_cast<double>(m_wakeLockFailures)},
        {QStringLiteral("imminent_alarm_owners"), m_alarmQueueOwners.size()},
        {QStringLiteral("cpu_keepalive_sessions"), cpuSessions},
        {QStringLiteral("cpu_keepalive_clock_fault"), now < 0},
        {QStringLiteral("display_leases"), m_leaseIds.size()},
        {QStringLiteral("pending_display_leases"),
         m_pendingLeaseOwners.size()}};
    if (!m_wakeLockFailure.isEmpty())
        result[QStringLiteral("wake_lock_failure")] = m_wakeLockFailure;
    return result;
}

void MceCompatibilityBridge::notePhysicalWakeInput()
{
    emitSignal(
        QStringLiteral("alarm_ui_feedback_ind"),
        {QStringLiteral("powerkey")});
}

QString MceCompatibilityBridge::introspect(const QString &path) const
{
    if (path == kMceRequestPath)
        return requestIntrospection();
    if (path == kMceSignalPath)
        return signalIntrospection();
    return {};
}

bool MceCompatibilityBridge::handleMessage(
    const QDBusMessage &message, const QDBusConnection &connection)
{
    if (!m_active || message.type() != QDBusMessage::MethodCallMessage ||
        message.path() != kMceRequestPath ||
        message.interface() != kMceRequestInterface) {
        return false;
    }
    return handleRequest(message, connection);
}

QString MceCompatibilityBridge::keyArgument(const QVariant &argument) const
{
    if (argument.userType() == qMetaTypeId<QDBusObjectPath>())
        return argument.value<QDBusObjectPath>().path();
    return argument.toString();
}

QVariant MceCompatibilityBridge::valueArgument(
    const QVariant &argument) const
{
    if (argument.userType() == qMetaTypeId<QDBusVariant>())
        return argument.value<QDBusVariant>().variant();
    return argument;
}

bool MceCompatibilityBridge::reply(
    const QDBusMessage &message, const QDBusConnection &connection,
    const QVariantList &arguments)
{
    connection.send(message.createReply(arguments));
    return true;
}

bool MceCompatibilityBridge::error(
    const QDBusMessage &message, const QDBusConnection &connection,
    const QString &name, const QString &detail)
{
    connection.send(message.createErrorReply(name, detail));
    return true;
}

bool MceCompatibilityBridge::handleRequest(
    const QDBusMessage &message, const QDBusConnection &connection)
{
    const QString method = message.member();
    const QVariantList arguments = message.arguments();

    if (method == QLatin1String("get_display_status"))
        return reply(message, connection, {displayStatus()});
    if (method == QLatin1String("req_display_state_on") ||
        method == QLatin1String("req_display_state_dim")) {
        if (callerOwnsService(
                connection, message.service(), kVolandService)) {
            beginDisplayLease(
                leaseOwnerForSender(
                    message.service(), QStringLiteral("display-on")),
                QStringLiteral("mce-display-request"),
                kVisualLeaseMs);
        }
        if (m_display)
            m_display->requestDisplayState(true);
        return reply(message, connection);
    }
    if (method == QLatin1String("req_display_state_off") ||
        method == QLatin1String("req_display_state_lpm")) {
        endDisplayLease(
            leaseOwnerForSender(
                message.service(), QStringLiteral("display-on")));
        if (m_display)
            m_display->requestDisplayState(false);
        return reply(message, connection);
    }
    if (method == QLatin1String("req_trigger_powerkey_event")) {
        if (m_display) {
            m_display->notePhysicalWakeInput(monotonicNanoseconds());
            m_display->requestDisplayState(true);
        }
        return reply(message, connection);
    }
    if (method == QLatin1String("get_inactivity_status"))
        return reply(message, connection,
                     {!m_display || !m_display->displayOn()});
    if (method == QLatin1String("get_display_blanking_pause_allowed") ||
        method == QLatin1String("get_lpm_available"))
        return reply(message, connection, {false});
    if (method == QLatin1String("set_lpm_supported"))
        return reply(message, connection, {false});
    if (method == QLatin1String("get_display_blanking_pause"))
        return reply(message, connection,
                     {QStringLiteral("none")});
    if (method == QLatin1String("get_display_blanking_inhibit"))
        return reply(message, connection,
                     {QStringLiteral("disabled")});
    if (method == QLatin1String("get_display_blanking_policy"))
        return reply(message, connection,
                     {!m_leaseIds.isEmpty()
                          ? QStringLiteral("notification")
                          : QStringLiteral("default")});
    if (method == QLatin1String("req_display_blanking_pause")) {
        beginDisplayLease(
            leaseOwnerForSender(message.service(), QStringLiteral("blank")),
            QStringLiteral("blanking-pause"), kVisualLeaseMs);
        return reply(message, connection);
    }
    if (method == QLatin1String("req_display_cancel_blanking_pause")) {
        endDisplayLease(
            leaseOwnerForSender(message.service(), QStringLiteral("blank")));
        return reply(message, connection);
    }
    if (method == QLatin1String("notification_begin_req")) {
        if (arguments.size() != 3)
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("notification name and durations required"));
        const QString name = arguments.at(0).toString();
        const int duration = qBound(
            kMinBlankingLeaseMs, arguments.at(1).toInt() +
                arguments.at(2).toInt(), kMaxBlankingLeaseMs);
        if (name.isEmpty())
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("notification name is empty"));
        beginDisplayLease(
            leaseOwnerForSender(message.service(), name),
            QStringLiteral("mce-notification:") + name, duration);
        return reply(message, connection);
    }
    if (method == QLatin1String("notification_end_req")) {
        if (arguments.isEmpty())
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("notification name required"));
        endDisplayLease(
            leaseOwnerForSender(
                message.service(), arguments.first().toString()));
        return reply(message, connection);
    }

    if (method == QLatin1String("get_battery_level"))
        return reply(message, connection,
                     {m_battery ? m_battery->level() : -1});
    if (method == QLatin1String("get_battery_state"))
        return reply(message, connection, {batteryState()});
    if (method == QLatin1String("get_battery_status"))
        return reply(message, connection, {batteryStatus()});
    if (method == QLatin1String("get_charger_state"))
        return reply(message, connection, {chargerState()});
    if (method == QLatin1String("get_charger_type") ||
        method == QLatin1String("get_charging_state"))
        return reply(message, connection, {
            method == QLatin1String("get_charger_type")
                ? chargerType() : batteryState()});
    if (method == QLatin1String("get_usb_cable_state"))
        return reply(message, connection, {cableState()});
    if (method == QLatin1String("req_charger_state") ||
        method == QLatin1String("req_charger_type") ||
        method == QLatin1String("req_battery_level")) {
        return error(
            message, connection,
            QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
            QStringLiteral("power-supply state is read-only"));
    }

    if (method == QLatin1String("get_radio_states"))
        return reply(message, connection, {radioStates()});
    if (method == QLatin1String("req_radio_states_change")) {
        if (arguments.size() != 2)
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("states and mask required"));
        if (!requestRadioChange(
                arguments.at(0).toUInt(), arguments.at(1).toUInt()))
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.Failed"),
                         QStringLiteral("radio transition rejected"));
        emitSignal(QStringLiteral("radio_states_ind"), {radioStates()});
        return reply(message, connection);
    }

    if (method == QLatin1String("get_tklock_mode"))
        return reply(message, connection, {m_tklockMode});
    if (method == QLatin1String("req_tklock_mode_change")) {
        if (arguments.isEmpty() || arguments.first().toString().isEmpty())
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("touch-lock mode required"));
        m_tklockMode = arguments.first().toString();
        emitSignal(QStringLiteral("tklock_mode_ind"), {m_tklockMode});
        return reply(message, connection);
    }
    if (method == QLatin1String("get_touch_input_policy") ||
        method == QLatin1String("get_keypad_input_policy")) {
        return reply(
            message, connection,
            {m_display && m_display->displayOn()
                 ? QStringLiteral("enabled")
                 : QStringLiteral("disabled")});
    }
    if (method == QLatin1String("get_call_state"))
        return reply(message, connection,
                     {QStringLiteral("none"), QStringLiteral("normal")});
    if (method == QLatin1String("get_memory_level"))
        return reply(message, connection, {QStringLiteral("normal")});
    if (method == QLatin1String("get_psm_state"))
        return reply(message, connection, {false});
    if (method == QLatin1String("get_suspend_stats"))
        return reply(message, connection, {qlonglong(0), qlonglong(0)});
    if (method == QLatin1String("req_cpu_keepalive_period"))
        return reply(message, connection, {60});
    if (method == QLatin1String("req_cpu_keepalive_start") ||
        method == QLatin1String("req_cpu_keepalive_stop")) {
        if (arguments.size() > 1 ||
            (!arguments.isEmpty() &&
             arguments.first().userType() != QMetaType::QString)) {
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("keepalive context must be a string"));
        }
        const QString context = arguments.isEmpty()
            ? QStringLiteral("undefined") : arguments.first().toString();
        return reply(message, connection,
                     {setCpuKeepalive(message.service(), context,
                         method == QLatin1String("req_cpu_keepalive_start"))});
    }
    if (method == QLatin1String("req_cpu_keepalive_wakeup"))
        return reply(message, connection,
                     {acquireTimedWakeLock(
                         QStringLiteral("dsme-wakeup"), kRtcWakeHandoffMs)});

    if (method == QLatin1String("get_config")) {
        if (arguments.isEmpty())
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("config key required"));
        const QString key = keyArgument(arguments.first());
        const QVariant value = configValue(key);
        if (!value.isValid())
            return error(message, connection,
                         QStringLiteral("com.nokia.mce.GConf.Error"),
                         QStringLiteral("unknown config key"));
        return reply(
            message, connection,
            {QVariant::fromValue(QDBusVariant(value))});
    }
    if (method == QLatin1String("get_config_all"))
        return reply(message, connection, {configValues()});
    if (method == QLatin1String("set_config")) {
        if (arguments.size() != 2)
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("config key and value required"));
        const QString key = keyArgument(arguments.at(0));
        const QVariant value = valueArgument(arguments.at(1));
        const bool success =
            setConfigValue(key, value, message.service());
        return reply(message, connection, {success});
    }
    if (method == QLatin1String("reset_config")) {
        if (arguments.isEmpty())
            return error(message, connection,
                         QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"),
                         QStringLiteral("config key required"));
        const QString keyish = arguments.first().toString();
        int count = 0;
        for (auto it = m_config.begin(); it != m_config.end(); ++it) {
            if (!it.key().contains(keyish) || it.key() == kMaxBrightness)
                continue;
            const QVariant reset =
                it.key() == kAod ? QVariant(false)
                : it.key() == kTilt ? QVariant(false)
                : it.key() == kTap ? QVariant(QString())
                : it.key() == kBrightness
                    ? QVariant(DisplayBrightness::kDefaultPercent)
                : QVariant(0);
            if (it.value() != reset) {
                it.value() = reset;
                if (it.key() == kBrightness && m_brightness)
                    m_brightness->setPercent(reset.toInt());
                ++count;
            }
        }
        return reply(message, connection, {count});
    }
    if (method == QLatin1String("get_version"))
        return reply(message, connection,
                     {QStringLiteral("bolide-powerd-mce-compat-1")});

    return error(
        message, connection,
        QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod"),
        QStringLiteral("unsupported MCE compatibility method: ") + method);
}

QString MceCompatibilityBridge::displayStatus() const
{
    if (!m_display || !m_display->displayOn() ||
        m_display->displayState() == QLatin1String("lpm"))
        return QStringLiteral("off");
    return m_display->displayState() ==
            QStringLiteral("dim")
        ? QStringLiteral("dimmed") : QStringLiteral("on");
}

QString MceCompatibilityBridge::batteryStatus() const
{
    if (!m_battery || m_battery->level() < 0)
        return QStringLiteral("unknown");
    // "full" also at the charge limit: lipstick would otherwise take the falling
    // level for a charger that is too weak and show a warning.
    if ((m_battery->level() >= 100 && m_battery->charging()) ||
        m_battery->heldAtChargeLimit())
        return QStringLiteral("full");
    if (m_battery->level() <= 5)
        return QStringLiteral("empty");
    if (m_battery->level() <= 20)
        return QStringLiteral("low");
    return QStringLiteral("ok");
}

QString MceCompatibilityBridge::batteryState() const
{
    if (!m_battery)
        return QStringLiteral("unknown");
    if (m_battery->charging())
        return m_battery->level() >= 100
            ? QStringLiteral("full") : QStringLiteral("charging");
    return m_battery->chargerConnected()
        ? QStringLiteral("not_charging") : QStringLiteral("discharging");
}

QString MceCompatibilityBridge::chargerState() const
{
    if (!m_battery)
        return QStringLiteral("unknown");
    return m_battery->chargerConnected()
        ? QStringLiteral("on") : QStringLiteral("off");
}

QString MceCompatibilityBridge::chargerType() const
{
    return m_battery
        ? m_battery->chargerType() : QStringLiteral("unknown");
}

QString MceCompatibilityBridge::cableState() const
{
    if (!m_battery)
        return QStringLiteral("unknown");
    return m_battery->chargerConnected()
        ? QStringLiteral("connected") : QStringLiteral("disconnected");
}

quint32 MceCompatibilityBridge::radioStates() const
{
    if (!m_radios)
        return 0;
    const RadioConfig config = m_radios->currentConfig();
    quint32 states = 0;
    // A profile's radio "On" only enables periodic sync, so Bluetooth and
    // Wi-Fi report what was actually requested through req_radio_states_change.
    if (m_radios->bleRequested())
        states |= kBluetooth;
    if (m_radios->wifiRequested())
        states |= kWlan;
    if (m_radios->airplaneMode())
        return states;
    if (config.lte.state != LteState::Off)
        states |= kCellular;
    if (config.nfc.state == RadioState::On)
        states |= kNfc;
    // Master is the radio kill switch (airplane mode off), not "any radio on".
    return states | kMaster;
}

bool MceCompatibilityBridge::requestRadioChange(
    quint32 values, quint32 mask)
{
    if (!m_radios)
        return false;
    if ((mask & ~kAllRadios) != 0)
        return false;
    bool success = true;
    if (mask & kMaster) {
        const bool airplane = !(values & kMaster);
        success = m_radios->setAirplaneMode(airplane) && success;
        if (airplane) {
            success = m_radios->setLteState(QStringLiteral("off")) && success;
            success = m_radios->setNfcState(false) && success;
        }
    }
    if (mask & kWlan)
        success = m_radios->setWifiState(values & kWlan) && success;
    if (mask & kBluetooth)
        success = m_radios->setBleState(values & kBluetooth) && success;
    if (mask & kCellular) {
        const QString state = (values & kCellular)
            ? QStringLiteral("always") : QStringLiteral("off");
        success = m_radios->setLteState(state) && success;
    }
    if (mask & kNfc)
        success = m_radios->setNfcState(values & kNfc) && success;
    return success;
}

QVariant MceCompatibilityBridge::configValue(const QString &key) const
{
    return m_config.value(key);
}

bool MceCompatibilityBridge::setConfigValue(
    const QString &key, const QVariant &value, const QString &sender)
{
    if (!m_config.contains(key) || key == kMaxBrightness)
        return false;
    QVariant normalized = value;
    if (key == kAod || key == kTilt)
        normalized = value.toBool();
    else if (key == kTap)
        normalized = value.toString();
    else if (key == kBrightness) {
        // Clients pass -1 for "level unknown". Taking that as the darkest
        // level would leave a screen nobody can read.
        bool ok = false;
        const int percent = value.toInt(&ok);
        if (!ok || percent <= 0) {
            qWarning() << "MCE compatibility bridge: refused brightness"
                       << value << "from" << sender;
            emitSignal(
                QStringLiteral("config_change_ind"),
                {key, QVariant::fromValue(QDBusVariant(m_config.value(key)))});
            return false;
        }
        normalized = DisplayBrightness::clampPercent(percent);
    }
    else
        normalized = value.toInt();
    if (key == kBrightness && m_brightness)
        m_brightness->setPercent(normalized.toInt());
    if (key == kBlank || key == kLockBlank) {
        const QString leaseOwner =
            QStringLiteral("mce-config:%1:%2").arg(sender, key);
        if (normalized.toInt() != 0)
            beginDisplayLease(
                leaseOwner, QStringLiteral("mce-config"), kVisualLeaseMs);
        else
            endDisplayLease(leaseOwner);
    }
    m_config.insert(key, normalized);
    emitSignal(
        QStringLiteral("config_change_ind"),
        {key, QVariant::fromValue(QDBusVariant(normalized))});
    return true;
}

QVariantMap MceCompatibilityBridge::configValues() const
{
    return m_config;
}

void MceCompatibilityBridge::emitSignal(
    const QString &name, const QVariantList &arguments)
{
    if (!m_active)
        return;
    QDBusMessage signal = QDBusMessage::createSignal(
        kMceSignalPath, kMceSignalInterface, name);
    signal.setArguments(arguments);
    if (!m_bus.send(signal))
        qWarning() << "MCE compatibility bridge: failed to emit" << name
                   << m_bus.lastError().message();
}

void MceCompatibilityBridge::onDisplayStateChanged()
{
    const QString state = displayStatus();
    emitSignal(QStringLiteral("display_status_ind"), {state});
    const bool inactive = state == QLatin1String("off");
    emitSignal(QStringLiteral("system_inactivity_ind"), {inactive});
    emitSignal(
        QStringLiteral("touch_input_policy_ind"),
        {inactive ? QStringLiteral("disabled")
                  : QStringLiteral("enabled")});
    emitSignal(
        QStringLiteral("keypad_input_policy_ind"),
        {inactive ? QStringLiteral("disabled")
                  : QStringLiteral("enabled")});
    if (inactive && m_tklockMode != QLatin1String("locked")) {
        m_tklockMode = QStringLiteral("locked");
        emitSignal(QStringLiteral("tklock_mode_ind"), {m_tklockMode});
    }
    // After the signals so a rewrite never delays the wake notification.
    if (m_active && m_brightness && state == QLatin1String("on"))
        m_brightness->apply();
}

void MceCompatibilityBridge::onDisplayOperationFinished(
    quint64 operationId, const QJsonObject &result)
{
    auto owner = m_pendingLeaseOwners.constFind(operationId);
    if (owner == m_pendingLeaseOwners.constEnd())
        return;
    const QString ownerKey = owner.value();
    m_pendingLeaseOwners.remove(operationId);
    if (result.value(QStringLiteral("outcome")).toString() !=
        QLatin1String("applied")) {
        qWarning() << "MCE compatibility lease failed" << ownerKey
                   << result.value(QStringLiteral("error")).toString();
        m_releaseRequested.remove(ownerKey);
        return;
    }
    const QString leaseId =
        result.value(QStringLiteral("lease_id")).toString();
    if (leaseId.isEmpty()) {
        qWarning() << "MCE compatibility lease missing ID" << ownerKey;
        return;
    }
    m_leaseIds.insert(ownerKey, leaseId);
    if (m_releaseRequested.remove(ownerKey))
        endDisplayLease(ownerKey);
}

void MceCompatibilityBridge::onBatteryChanged()
{
    publishBatteryState();
}

void MceCompatibilityBridge::onChargerConnectedChanged(bool connected)
{
    publishBatteryState();
    if (connected)
        showChargerNotice();
}

// Not a lease: one would refuse the screen-off tile while it lasts.
void MceCompatibilityBridge::showChargerNotice()
{
    if (!m_display || !m_active)
        return;
    m_display->requestDisplayState(true);
    m_display->noteUserInteraction();
}

void MceCompatibilityBridge::publishBatteryState()
{
    if (!m_active)
        return;
    const int level = m_battery ? m_battery->level() : -1;
    const QString status = batteryStatus();
    const QString state = batteryState();
    const QString charger = chargerState();
    const QString type = chargerType();
    const QString cable = cableState();
    if (level != m_lastBatteryLevel) {
        emitSignal(QStringLiteral("battery_level_ind"), {level});
        m_lastBatteryLevel = level;
    }
    if (status != m_lastBatteryStatus) {
        emitSignal(QStringLiteral("battery_status_ind"), {status});
        m_lastBatteryStatus = status;
    }
    if (state != m_lastBatteryState) {
        emitSignal(QStringLiteral("battery_state_ind"), {state});
        m_lastBatteryState = state;
    }
    if (charger != m_lastChargerState) {
        emitSignal(QStringLiteral("charger_state_ind"), {charger});
        m_lastChargerState = charger;
    }
    if (type != m_lastChargerType) {
        emitSignal(QStringLiteral("charger_type_ind"), {type});
        m_lastChargerType = type;
    }
    if (cable != m_lastCableState) {
        emitSignal(QStringLiteral("usb_cable_state_ind"), {cable});
        m_lastCableState = cable;
    }
}

void MceCompatibilityBridge::onTimedWakeup()
{
    acquireTimedWakeLock(QStringLiteral("timed-wakeup"));
}

void MceCompatibilityBridge::onTimedNextBootupEvent(
    int nextBootEvent, int nextNonBootEvent,
    const QDBusMessage &message)
{
    const QString sender = message.service();
    if (nextBootEvent == 1 || nextNonBootEvent == 1) {
        if (acquireTimedWakeLock(QStringLiteral("timed-next-boot")))
            m_alarmQueueOwners.insert(sender);
    } else {
        clearAlarmQueueOwner(sender);
    }
}

void MceCompatibilityBridge::onClientOwnerChanged(
    const QString &name, const QString &oldOwner, const QString &newOwner)
{
    Q_UNUSED(oldOwner);
    if (name.startsWith(QLatin1Char(':')) && newOwner.isEmpty())
    {
        clearAlarmQueueOwner(name);
        clearCpuKeepaliveOwner(name);
        clearDisplayLeaseOwner(name);
    }
}

bool MceCompatibilityBridge::setCpuKeepalive(
    const QString &sender, const QString &context, bool start)
{
    const qint64 now = keepaliveTimeMs();
    if (now < 0) {
        ++m_wakeLockFailures;
        m_wakeLockFailure = QStringLiteral("CPU keepalive clock unavailable");
        qWarning() << m_wakeLockFailure;
        return false;
    }
    for (auto owner = m_cpuKeepaliveSessions.begin();
         owner != m_cpuKeepaliveSessions.end();) {
        auto &sessions = owner.value();
        for (auto session = sessions.begin(); session != sessions.end();) {
            if (session.value() <= now)
                session = sessions.erase(session);
            else
                ++session;
        }
        if (sessions.isEmpty())
            owner = m_cpuKeepaliveSessions.erase(owner);
        else
            ++owner;
    }
    if (!start && !m_cpuKeepaliveSessions.value(sender).contains(context))
        return true;

    QString error;
    const QByteArray name = cpuKeepaliveWakeName(sender, context);
    const bool applied = start
        ? KernelWakeLock::acquire(m_wakeLockDirectory, name, 60000, &error)
        : KernelWakeLock::release(m_wakeLockDirectory, name, &error);
    if (!applied) {
        ++m_wakeLockFailures;
        m_wakeLockFailure = error;
        qWarning() << "MCE compatibility CPU keepalive transition failed:"
                   << error;
        return false;
    }
    m_wakeLockFailure.clear();
    if (start) {
        ++m_wakeLockAcquisitions;
        m_cpuKeepaliveSessions[sender].insert(context, now + 60000);
    } else {
        m_cpuKeepaliveSessions[sender].remove(context);
        if (m_cpuKeepaliveSessions.value(sender).isEmpty())
            m_cpuKeepaliveSessions.remove(sender);
    }
    return true;
}

void MceCompatibilityBridge::clearCpuKeepaliveOwner(const QString &sender)
{
    const auto contexts = m_cpuKeepaliveSessions.value(sender).keys();
    for (const QString &context : contexts)
        setCpuKeepalive(sender, context, false);
}

// An app that is closed rarely gets to cancel its blanking pause.
void MceCompatibilityBridge::clearDisplayLeaseOwner(const QString &sender)
{
    const QString prefix = leaseOwnerForSender(sender, QString());
    const QStringList owners =
        m_leaseIds.keys() + m_pendingLeaseOwners.values();
    for (const QString &owner : owners) {
        if (owner.startsWith(prefix))
            endDisplayLease(owner);
    }
}

void MceCompatibilityBridge::clearAlarmQueueOwner(const QString &sender)
{
    if (!m_alarmQueueOwners.remove(sender) || !m_alarmQueueOwners.isEmpty())
        return;
    QString error;
    if (!KernelWakeLock::release(
            m_wakeLockDirectory, QByteArrayLiteral("bolide_mce_timed-next-boot"),
            &error)) {
        ++m_wakeLockFailures;
        m_wakeLockFailure = error;
        qWarning() << "MCE compatibility alarm wake unlock failed:" << error;
    } else {
        m_wakeLockFailure.clear();
    }
}

bool MceCompatibilityBridge::acquireTimedWakeLock(
    const QString &source, int timeoutMs)
{
    const QByteArray name =
        QByteArray("bolide_mce_") +
        source.toUtf8().replace(' ', '_');
    QString error;
    if (!KernelWakeLock::acquire(m_wakeLockDirectory, name, timeoutMs, &error)) {
        ++m_wakeLockFailures;
        m_wakeLockFailure = error;
        qWarning() << "MCE compatibility wake lock failed for" << source
                   << error;
        return false;
    }
    ++m_wakeLockAcquisitions;
    m_wakeLockFailure.clear();
    return true;
}

void MceCompatibilityBridge::beginDisplayLease(
    const QString &owner, const QString &purpose, int ttlMs)
{
    if (!m_display || !m_active)
        return;
    m_releaseRequested.remove(owner);
    const QString existing = m_leaseIds.value(owner);
    if (m_display->holdsInputLease(existing)) {
        m_display->renewInputLease(owner, existing, ttlMs);
        return;
    }
    m_leaseIds.remove(owner);
    for (auto it = m_pendingLeaseOwners.constBegin();
         it != m_pendingLeaseOwners.constEnd(); ++it) {
        if (it.value() == owner)
            return;
    }
    const quint64 operation =
        m_display->acquireInputLease(owner, purpose, ttlMs);
    if (operation != 0)
        m_pendingLeaseOwners.insert(operation, owner);
}

void MceCompatibilityBridge::endDisplayLease(const QString &owner)
{
    const auto lease = m_leaseIds.find(owner);
    if (lease == m_leaseIds.end()) {
        for (auto pending = m_pendingLeaseOwners.constBegin();
             pending != m_pendingLeaseOwners.constEnd(); ++pending) {
            if (pending.value() == owner) {
                m_releaseRequested.insert(owner);
                return;
            }
        }
        return;
    }
    const QString leaseId = lease.value();
    m_leaseIds.erase(lease);
    if (m_display)
        m_display->releaseInputLease(owner, leaseId);
}

QString MceCompatibilityBridge::leaseOwnerForSender(
    const QString &sender, const QString &purpose) const
{
    return QStringLiteral("mce-compat:%1:%2").arg(sender, purpose);
}

