/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "microcoresync.h"
#include "healthstore.h"
#include "batterymonitor.h"

#include <QDir>
#include <QFile>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QBluetoothUuid>
#include <QTimer>
#include <QCryptographicHash>
#include <QBluetoothAddress>
#include <QLowEnergyDescriptorData>
#include <QLowEnergyCharacteristicData>
#include <QDebug>

// ─── UUIDs — must match mc/microcore/lib/modules/watch/data/asteroid_sync_protocol.dart ───
static const QString kBase       = QStringLiteral("0000%1-0000-0000-0000-00a57e401d05");
static QBluetoothUuid svcUuid()   { return QBluetoothUuid(kBase.arg(QStringLiteral("a001"))); }
static QBluetoothUuid ctrlUuid()  { return QBluetoothUuid(kBase.arg(QStringLiteral("a002"))); }
static QBluetoothUuid dataUuid()  { return QBluetoothUuid(kBase.arg(QStringLiteral("a003"))); }
static QBluetoothUuid stateUuid() { return QBluetoothUuid(kBase.arg(QStringLiteral("a004"))); }

// Chunked framing headers.
static const quint8 kFrameSingle = 0x00;
static const quint8 kFrameStart  = 0x01;
static const quint8 kFrameCont   = 0x02;
static const quint8 kFrameEnd    = 0x03;

// ─── Construction / lifecycle ───────────────────────────────────────────────

MicrocoreSync::MicrocoreSync(HealthStore *store,
                             BatteryMonitor *battery,
                             const QString &configDir,
                             QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_battery(battery)
    , m_configDir(configDir)
    , m_inboxDir(configDir + QLatin1String("/microcore-inbox"))
{
    QDir().mkpath(m_inboxDir);
}

MicrocoreSync::~MicrocoreSync()
{
    stop();
}

bool MicrocoreSync::start()
{
    if (m_running) return true;

    if (!buildServer()) {
        qWarning() << "MicrocoreSync: buildServer failed";
        stop();
        return false;
    }
    m_running = true;

    // Advertising is gated on setBleAllowed(). Don't auto-start.
    qInfo() << "MicrocoreSync: started (advertising gated on active profile BLE state)";
    return true;
}

void MicrocoreSync::stop()
{
    m_running = false;
    if (m_controller)
        m_controller->disconnect(this);
    if (m_service)
        m_service->disconnect(this);
    stopAdvertising();
    if (m_controller &&
        m_controller->state() != QLowEnergyController::UnconnectedState)
        m_controller->disconnectFromDevice();
    delete m_service;
    m_service = nullptr;
    delete m_controller;
    m_controller = nullptr;
    m_controlCh = {};
    m_dataCh = {};
    m_stateCh = {};
    m_clientConnected = false;
    m_controlReasm.reset();
    m_dataReasm.reset();
    m_pendingSyncRanges.clear();
}

void MicrocoreSync::setBleAllowed(bool allowed)
{
    if (m_bleAllowed == allowed) return;
    m_bleAllowed = allowed;
    if (!m_running) return;

    if (allowed) {
        qInfo() << "MicrocoreSync: BLE allowed by profile — starting advertising";
        startAdvertising();
    } else {
        qInfo() << "MicrocoreSync: BLE disallowed by profile — stopping advertising + disconnect";
        stopAdvertising();
        if (m_controller &&
            m_controller->state() != QLowEnergyController::UnconnectedState) {
            m_controller->disconnectFromDevice();
        }
    }
}

int MicrocoreSync::pendingItems() const
{
    return m_pendingItems;
}

// ─── GATT server construction ───────────────────────────────────────────────

bool MicrocoreSync::buildServer()
{
    // Peripheral role on the local Bluetooth adapter.
    m_controller = QLowEnergyController::createPeripheral(this);
    if (!m_controller) {
        qWarning() << "MicrocoreSync: createPeripheral returned null";
        return false;
    }

    connect(m_controller, QOverload<QLowEnergyController::Error>::of(&QLowEnergyController::error),
            this, &MicrocoreSync::onControllerError);
    connect(m_controller, &QLowEnergyController::stateChanged,
            this, &MicrocoreSync::onControllerStateChanged);

    // ── Characteristics ──────────────────────────────────────────────────
    // Client Characteristic Configuration Descriptor (CCCD) — BLE requires this
    // for every notifiable characteristic so the central can enable notifications.
    QLowEnergyDescriptorData cccd(
        QBluetoothUuid::ClientCharacteristicConfiguration,
        QByteArray(2, 0));
    cccd.setWritePermissions(true);

    // Control characteristic (write + notify).
    QLowEnergyCharacteristicData ctrlData;
    ctrlData.setUuid(ctrlUuid());
    ctrlData.setProperties(QLowEnergyCharacteristic::Write
                         | QLowEnergyCharacteristic::WriteNoResponse
                         | QLowEnergyCharacteristic::Notify);
    ctrlData.setValueLength(0, 512);
    ctrlData.addDescriptor(cccd);

    // Data channel (write + notify).
    QLowEnergyCharacteristicData dataData;
    dataData.setUuid(dataUuid());
    dataData.setProperties(QLowEnergyCharacteristic::Write
                         | QLowEnergyCharacteristic::WriteNoResponse
                         | QLowEnergyCharacteristic::Notify);
    dataData.setValueLength(0, 512);
    dataData.addDescriptor(cccd);

    // Watch state (read-only snapshot).
    QLowEnergyCharacteristicData stateData;
    stateData.setUuid(stateUuid());
    stateData.setProperties(QLowEnergyCharacteristic::Read);
    stateData.setValue(buildWatchStateBlob());

    // ── Service ──────────────────────────────────────────────────────────
    QLowEnergyServiceData svcData;
    svcData.setType(QLowEnergyServiceData::ServiceTypePrimary);
    svcData.setUuid(svcUuid());
    svcData.addCharacteristic(ctrlData);
    svcData.addCharacteristic(dataData);
    svcData.addCharacteristic(stateData);

    m_service = m_controller->addService(svcData, this);
    if (!m_service) {
        qWarning() << "MicrocoreSync: addService failed";
        return false;
    }

    connect(m_service, &QLowEnergyService::characteristicChanged,
            this, [this](const QLowEnergyCharacteristic &c, const QByteArray &v) {
        // On a peripheral this fires when the central writes to a characteristic.
        if (c.uuid() == ctrlUuid())  onControlWritten(c, v);
        else if (c.uuid() == dataUuid()) onDataWritten(c, v);
    });

    m_controlCh = m_service->characteristic(ctrlUuid());
    m_dataCh    = m_service->characteristic(dataUuid());
    m_stateCh   = m_service->characteristic(stateUuid());
    return true;
}

void MicrocoreSync::startAdvertising()
{
    if (!m_controller || m_advertising) return;
    if (!m_bleAllowed) return;

    QLowEnergyAdvertisingData adv;
    adv.setDiscoverability(QLowEnergyAdvertisingData::DiscoverabilityGeneral);
    adv.setLocalName(QStringLiteral("BolideOS Watch"));
    adv.setServices({svcUuid()});

    QLowEnergyAdvertisingParameters params;
    params.setMode(QLowEnergyAdvertisingParameters::AdvInd);
    // Low-duty-cycle advertising to keep the radio budget small when no phone
    // is around. 1000–2000 ms intervals are conservative; BlueZ will cap.
    params.setInterval(1000, 2000);

    m_controller->startAdvertising(params, adv, adv);
    m_advertising = true;
}

void MicrocoreSync::stopAdvertising()
{
    if (!m_controller) {
        m_advertising = false;
        return;
    }
    m_controller->stopAdvertising();
    m_advertising = false;
}

// ─── Controller events ──────────────────────────────────────────────────────

void MicrocoreSync::onControllerError(QLowEnergyController::Error e)
{
    qWarning() << "MicrocoreSync: controller error" << e
               << m_controller->errorString();
    if (m_controller->state() !=
        QLowEnergyController::AdvertisingState) {
        m_advertising = false;
    }
}

void MicrocoreSync::onControllerStateChanged(QLowEnergyController::ControllerState s)
{
    m_advertising = s == QLowEnergyController::AdvertisingState;
    const bool wasConnected = m_clientConnected;
    m_clientConnected = (s == QLowEnergyController::ConnectedState);
    if (m_clientConnected && !wasConnected) {
        qInfo() << "MicrocoreSync: phone connected";
        m_controlReasm.reset();
        m_dataReasm.reset();
        refreshWatchState();
        emit clientConnected();
    } else if (!m_clientConnected && wasConnected) {
        qInfo() << "MicrocoreSync: phone disconnected";
        m_controlReasm.reset();
        m_dataReasm.reset();
        emit clientDisconnected();
        if (s == QLowEnergyController::UnconnectedState ||
            s == QLowEnergyController::ClosingState) {
            stopAdvertising();
            QTimer::singleShot(0, this, [this]() {
                if (m_bleAllowed && m_running && !m_clientConnected)
                    startAdvertising();
            });
        }
    }
}

// ─── Framing ────────────────────────────────────────────────────────────────

QJsonObject MicrocoreSync::feedFrame(Reassembler &r, const QByteArray &frame)
{
    if (frame.isEmpty()) return {};
    const quint8 header  = static_cast<quint8>(frame.at(0));
    const QByteArray pay = frame.mid(1);

    auto decode = [](const QByteArray &bytes) -> QJsonObject {
        QJsonParseError err{};
        const auto doc = QJsonDocument::fromJson(bytes, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            qWarning() << "MicrocoreSync: bad JSON —" << err.errorString();
            return {};
        }
        return doc.object();
    };

    static constexpr int kMaxReassemblyBytes = 65536; // 64 KB

    switch (header) {
    case kFrameSingle:
        return decode(pay);
    case kFrameStart:
        r.buffer = pay;
        r.active = true;
        return {};
    case kFrameCont:
        if (!r.active) { qWarning() << "CONT without START"; return {}; }
        if (r.buffer.size() + pay.size() > kMaxReassemblyBytes) {
            qWarning() << "MicrocoreSync: reassembly buffer overflow, dropping";
            r.reset();
            return {};
        }
        r.buffer.append(pay);
        return {};
    case kFrameEnd: {
        if (!r.active) { qWarning() << "END without START"; return {}; }
        r.buffer.append(pay);
        const auto obj = decode(r.buffer);
        r.reset();
        return obj;
    }
    default:
        qWarning() << "MicrocoreSync: unknown frame header" << header;
        return {};
    }
}

void MicrocoreSync::sendFramedOnControl(const QJsonObject &msg)
{
    if (!m_service || !m_clientConnected) return;
    sendFramed(m_service, m_controlCh, msg);
}

void MicrocoreSync::sendFramedOnData(const QJsonObject &msg)
{
    if (!m_service || !m_clientConnected) return;
    sendFramed(m_service, m_dataCh, msg);
}

void MicrocoreSync::sendFramed(QLowEnergyService *svc,
                               const QLowEnergyCharacteristic &ch,
                               const QJsonObject &msg)
{
    const QByteArray payload = QJsonDocument(msg).toJson(QJsonDocument::Compact);
    const int maxPayload = qMax(1, m_effectivePayload);

    if (payload.size() <= maxPayload) {
        QByteArray frame;
        frame.reserve(1 + payload.size());
        frame.append(static_cast<char>(kFrameSingle));
        frame.append(payload);
        svc->writeCharacteristic(ch, frame); // notifies subscribed central
        return;
    }

    int offset = 0;
    while (offset < payload.size()) {
        const int remaining = payload.size() - offset;
        const int chunkSize = qMin(remaining, maxPayload);
        const bool isFirst = (offset == 0);
        const bool isLast  = (offset + chunkSize) >= payload.size();
        const quint8 h = isFirst ? kFrameStart : (isLast ? kFrameEnd : kFrameCont);

        QByteArray frame;
        frame.reserve(1 + chunkSize);
        frame.append(static_cast<char>(h));
        frame.append(payload.mid(offset, chunkSize));
        svc->writeCharacteristic(ch, frame);
        offset += chunkSize;
    }
}

// ─── Incoming characteristic writes ────────────────────────────────────────

void MicrocoreSync::onControlWritten(const QLowEnergyCharacteristic &, const QByteArray &v)
{
    const QJsonObject msg = feedFrame(m_controlReasm, v);
    if (!msg.isEmpty()) handleControlMessage(msg);
}

void MicrocoreSync::onDataWritten(const QLowEnergyCharacteristic &, const QByteArray &v)
{
    const QJsonObject msg = feedFrame(m_dataReasm, v);
    if (!msg.isEmpty()) handleDataMessage(msg);
}

// ─── Message dispatch ──────────────────────────────────────────────────────

void MicrocoreSync::handleControlMessage(const QJsonObject &msg)
{
    const QString type = msg.value(QStringLiteral("type")).toString();
    qInfo() << "MicrocoreSync: control msg type=" << type;

    if (type == QLatin1String("request_data")) {
        handleRequestData(msg);
    } else if (type == QLatin1String("ack")) {
        handleAck(msg);
    } else if (type == QLatin1String("sync_complete") ||
               type == QLatin1String("sync_completed")) {
        refreshWatchState(); // pendingItems may have changed after prune.
        emit syncCompleted();
    } else if (type == QLatin1String("push_weather")
            || type == QLatin1String("push_profile")) {
        persistInbox(type.mid(5), msg); // "push_xxx" → "xxx"
        sendFramedOnControl(QJsonObject{
            {QStringLiteral("type"),  QStringLiteral("watch_ack")},
            {QStringLiteral("of"),    type},
            {QStringLiteral("ts"),    QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
    } else if (type == QLatin1String("sync_start")) {
        sendFramedOnControl(QJsonObject{{QStringLiteral("type"), QStringLiteral("sync_ready")}});
    } else {
        qInfo() << "MicrocoreSync: ignoring unknown control msg" << type;
    }
}

void MicrocoreSync::handleDataMessage(const QJsonObject &msg)
{
    const QString type = msg.value(QStringLiteral("type")).toString();
    qInfo() << "MicrocoreSync: data msg type=" << type
            << "size=" << QJsonDocument(msg).toJson(QJsonDocument::Compact).size();

    if (type == QLatin1String("push_workouts")) {
        persistInbox(QStringLiteral("workouts"), msg);
        sendFramedOnData(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("watch_ack")},
            {QStringLiteral("of"),   type},
            {QStringLiteral("ts"),   QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
    } else {
        qInfo() << "MicrocoreSync: ignoring unknown data msg" << type;
    }
}

void MicrocoreSync::handleRequestData(const QJsonObject &msg)
{
    const QString category = msg.value(QStringLiteral("category")).toString();
    const QString sinceStr = msg.value(QStringLiteral("since")).toString();

    qint64 sinceMs = 0;
    if (!sinceStr.isEmpty()) {
        const auto dt = QDateTime::fromString(sinceStr, Qt::ISODate);
        if (dt.isValid()) sinceMs = dt.toMSecsSinceEpoch();
    }

    // Use the stored sync watermark as a floor so we never re-send
    // data the phone has already acknowledged.
    if (m_store) {
        if (!m_store->isOpen()) m_store->open();
        qint64 watermark = m_store->syncWatermark(category);
        if (watermark > sinceMs) sinceMs = watermark;
        // Except rows stored late: the phone's mark is past them already.
        const qint64 backfill = m_store->syncBackfill(category);
        if (backfill > 0 && backfill < sinceMs) sinceMs = backfill;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    // A full response ends at its last row rather than at now.
    qint64 toMs = nowMs;
    QJsonObject resp;
    if      (category == QLatin1String("hr"))                resp = buildHrResponse(sinceMs, toMs);
    else if (category == QLatin1String("steps"))             resp = buildStepsResponse(sinceMs, toMs);
    else if (category == QLatin1String("sleep"))             resp = buildSleepResponse(sinceMs, toMs);
    else if (category == QLatin1String("measurements"))      resp = buildMeasurementsResponse(sinceMs, toMs);
    else if (category == QLatin1String("workout_sessions"))  resp = buildWorkoutSessionsResponse(sinceMs, toMs);
    else {
        sendFramedOnControl(QJsonObject{
            {QStringLiteral("type"),     QStringLiteral("error")},
            {QStringLiteral("category"), category},
            {QStringLiteral("reason"),   QStringLiteral("unknown_category")}});
        return;
    }

    const QString rangeId =
        registerSyncRange(category, sinceMs, toMs, resp);
    m_pendingSyncRanges[rangeId].truncated = toMs < nowMs;
    const SyncRange range = m_pendingSyncRanges.value(rangeId);
    resp[QStringLiteral("category")] = category;
    resp[QStringLiteral("range_id")] = rangeId;
    resp[QStringLiteral("from_ms")] = static_cast<double>(range.fromMs);
    resp[QStringLiteral("to_ms")] = static_cast<double>(range.toMs);
    if (resp.value(QStringLiteral("samples")).isArray())
        resp[QStringLiteral("item_count")] =
            resp.value(QStringLiteral("samples")).toArray().size();
    else if (resp.value(QStringLiteral("days")).isArray())
        resp[QStringLiteral("item_count")] =
            resp.value(QStringLiteral("days")).toArray().size();
    else if (resp.value(QStringLiteral("nights")).isArray())
        resp[QStringLiteral("item_count")] =
            resp.value(QStringLiteral("nights")).toArray().size();
    else if (resp.value(QStringLiteral("entries")).isArray())
        resp[QStringLiteral("item_count")] =
            resp.value(QStringLiteral("entries")).toArray().size();
    else if (resp.value(QStringLiteral("sessions")).isArray())
        resp[QStringLiteral("item_count")] =
            resp.value(QStringLiteral("sessions")).toArray().size();
    resp[QStringLiteral("checksum")] = range.checksum;
    // Large payloads always go on the data channel.
    sendFramedOnData(resp);
}

QString MicrocoreSync::registerSyncRange(
    const QString &category, qint64 fromMs, qint64 toMs,
    const QJsonObject &response)
{
    const QByteArray payload =
        QJsonDocument(response).toJson(QJsonDocument::Compact);
    const QString checksum = QString::fromLatin1(
        QCryptographicHash::hash(
            payload, QCryptographicHash::Sha256).toHex());
    const QString rangeId = QString::fromLatin1(
        QCryptographicHash::hash(
            (category + QLatin1Char('|') +
             QString::number(fromMs) + QLatin1Char('|') +
             QString::number(toMs) + QLatin1Char('|') +
             checksum).toUtf8(),
            QCryptographicHash::Sha256).toHex().left(32));
    SyncRange range;
    range.category = category;
    range.fromMs = fromMs;
    range.toMs = toMs;
    range.checksum = checksum;
    range.issuedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_pendingSyncRanges[rangeId] = range;

    const qint64 cutoff =
        range.issuedAtMs - 15 * 60 * 1000;
    for (auto it = m_pendingSyncRanges.begin();
         it != m_pendingSyncRanges.end();) {
        if (it->issuedAtMs < cutoff)
            it = m_pendingSyncRanges.erase(it);
        else
            ++it;
    }
    while (m_pendingSyncRanges.size() > 32)
        m_pendingSyncRanges.erase(m_pendingSyncRanges.begin());
    return rangeId;
}

void MicrocoreSync::handleAck(const QJsonObject &msg)
{
    const QString category = msg.value(QStringLiteral("category")).toString();
    const QString rangeId =
        msg.value(QStringLiteral("range_id")).toString();
    const QString checksum =
        msg.value(QStringLiteral("checksum")).toString();
    if (rangeId.isEmpty()) {
        // The current phone app acknowledges a category without naming the
        // range: take it as the last response sent for that category.
        QString latest;
        for (auto it = m_pendingSyncRanges.constBegin();
             it != m_pendingSyncRanges.constEnd(); ++it) {
            if (it->category == category &&
                (latest.isEmpty() || it->issuedAtMs >
                     m_pendingSyncRanges.value(latest).issuedAtMs)) {
                latest = it.key();
            }
        }
        if (!latest.isEmpty() && m_store &&
            (m_store->isOpen() || m_store->open())) {
            settleBackfill(m_pendingSyncRanges.take(latest));
        }
        return;
    }
    auto pending = m_pendingSyncRanges.constFind(rangeId);
    if (pending == m_pendingSyncRanges.constEnd()) {
        qWarning() << "MicrocoreSync: ignoring ACK for unknown range";
        return;
    }
    const qint64 acknowledgedTo =
        msg.value(QStringLiteral("to_ms")).toVariant().toLongLong();
    if (category != pending->category ||
        checksum != pending->checksum ||
        acknowledgedTo != pending->toMs) {
        qWarning() << "MicrocoreSync: ignoring mismatched ACK range";
        return;
    }
    if (!m_store) {
        qWarning() << "MicrocoreSync: ACK matched but store unavailable";
        return;
    }
    if (!m_store->isOpen() && !m_store->open()) {
        qWarning() << "MicrocoreSync: ACK watermark persistence failed";
        return;
    }
    if (!m_store->setSyncWatermark(category, pending->toMs)) {
        qWarning() << "MicrocoreSync: ACK watermark commit failed";
        return;
    }
    qInfo() << "MicrocoreSync: watermark" << category
            << "->" << pending->toMs;
    settleBackfill(*pending);
    m_pendingSyncRanges.remove(rangeId);
    m_lastClientAckMs = QDateTime::currentMSecsSinceEpoch();
    refreshWatchState();
}

void MicrocoreSync::settleBackfill(const SyncRange &range)
{
    m_store->clearSyncBackfill(
        range.category, range.fromMs, range.issuedAtMs);
    if (range.truncated)
        m_store->noteSyncBackfill(range.category, range.toMs);
}

// ─── Inbox persistence ─────────────────────────────────────────────────────

void MicrocoreSync::persistInbox(const QString &category, const QJsonObject &msg)
{
    const qint64 ts = QDateTime::currentMSecsSinceEpoch();
    const QString path = QStringLiteral("%1/%2-%3.json")
                             .arg(m_inboxDir, category, QString::number(ts));
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning() << "MicrocoreSync: cannot write inbox file" << path;
        return;
    }
    f.write(QJsonDocument(msg).toJson(QJsonDocument::Compact));
    f.close();
    emit inboxMessageReceived(category);
}

// ─── DB-backed response builders ───────────────────────────────────────────
//
// These ONLY READ from HealthStore. They never touch SensorController.
// If HealthMonitor hasn't written any samples because the active profile
// disables that metric, the response is legitimately empty — the phone
// should accept that as "no data in the requested window".

QJsonObject MicrocoreSync::buildHrResponse(
    qint64 sinceMs, qint64 &toMs) const
{
    QJsonArray samples;
    if (m_store && m_store->isOpen()) {
        const qint64 fromMs = (sinceMs > 0) ? sinceMs : toMs - qint64(7) * 86400 * 1000;
        // Cap at 5000 samples per sync to keep BLE transfer bounded.
        const QJsonArray raw = m_store->querySamples(
            QStringLiteral("hr"), fromMs, toMs, 5000);
        if (raw.size() >= 5000)
            toMs = raw.last().toObject()
                       .value(QStringLiteral("ts")).toVariant().toLongLong();
        for (const auto &v : raw) {
            const auto obj = v.toObject();
            samples.append(QJsonObject{
                {QStringLiteral("t"),
                 QDateTime::fromMSecsSinceEpoch(obj.value(QStringLiteral("ts")).toVariant().toLongLong())
                     .toUTC().toString(Qt::ISODate)},
                {QStringLiteral("v"), obj.value(QStringLiteral("value")).toDouble()}});
        }
    }
    return QJsonObject{
        {QStringLiteral("type"),    QStringLiteral("data_hr")},
        {QStringLiteral("samples"), samples}};
}

QJsonObject MicrocoreSync::buildStepsResponse(
    qint64 sinceMs, qint64 &toMs) const
{
    // Aggregate the "steps" metric into per-day totals. HealthStore stores
    // step counter deltas as samples; we sum within each local calendar day.
    QJsonArray days;
    if (m_store && m_store->isOpen()) {
        const qint64 fromMs = (sinceMs > 0) ? sinceMs : toMs - qint64(30) * 86400 * 1000;
        const QJsonArray raw = m_store->querySamples(
            QStringLiteral("steps"), fromMs, toMs, 10000);
        if (raw.size() >= 10000)
            toMs = raw.last().toObject()
                       .value(QStringLiteral("ts")).toVariant().toLongLong();

        QMap<QString, double> byDate;
        for (const auto &v : raw) {
            const auto obj = v.toObject();
            const qint64 ts = obj.value(QStringLiteral("ts")).toVariant().toLongLong();
            const QString date = QDateTime::fromMSecsSinceEpoch(ts)
                                     .toLocalTime().date().toString(Qt::ISODate);
            byDate[date] += obj.value(QStringLiteral("value")).toDouble();
        }
        for (auto it = byDate.cbegin(); it != byDate.cend(); ++it) {
            days.append(QJsonObject{
                {QStringLiteral("date"),  it.key()},
                {QStringLiteral("steps"), qRound(it.value())}});
        }
    }
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("data_steps")},
        {QStringLiteral("days"), days}};
}

QJsonObject MicrocoreSync::buildSleepResponse(qint64, qint64) const
{
    // bolide-powerd does not compute sleep — that's bolide-fitness's
    // SleepTracker via its own D-Bus. Return empty; the phone accepts this.
    return QJsonObject{
        {QStringLiteral("type"),   QStringLiteral("data_sleep")},
        {QStringLiteral("nights"), QJsonArray{}}};
}

QJsonObject MicrocoreSync::buildMeasurementsResponse(qint64, qint64) const
{
    // Manual measurements are entered via bolide-fitness on the watch.
    // Not available from HealthStore. Return empty.
    return QJsonObject{
        {QStringLiteral("type"),    QStringLiteral("data_measurements")},
        {QStringLiteral("entries"), QJsonArray{}}};
}

QJsonObject MicrocoreSync::buildWorkoutSessionsResponse(
    qint64 sinceMs, qint64 toMs) const
{
    QJsonArray sessions;
    if (m_store && m_store->isOpen()) {
        const QJsonArray recent = m_store->recentWorkouts(500);
        for (const QJsonValue &value : recent) {
            const QJsonObject session = value.toObject();
            const qint64 endMs = session.value(
                QStringLiteral("end_timestamp_ms")).toVariant().toLongLong();
            if (endMs >= sinceMs && endMs <= toMs)
                sessions.append(session);
        }
    }
    return QJsonObject{
        {QStringLiteral("type"),     QStringLiteral("data_workout_session")},
        {QStringLiteral("sessions"), sessions}};
}

// ─── WatchState characteristic ─────────────────────────────────────────────

QByteArray MicrocoreSync::buildWatchStateBlob() const
{
    QJsonObject state{
        {QStringLiteral("bat"),    m_battery ? m_battery->level() : -1},
        {QStringLiteral("uptime"), static_cast<qint64>(
            QDateTime::currentMSecsSinceEpoch() / 1000)},
        {QStringLiteral("pending"), QJsonObject{
            {QStringLiteral("hr"),    m_pendingItems}}}};
    return QJsonDocument(state).toJson(QJsonDocument::Compact);
}

void MicrocoreSync::refreshWatchState()
{
    if (!m_service || !m_stateCh.isValid()) return;
    m_service->writeCharacteristic(m_stateCh, buildWatchStateBlob());
}
