/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "framer.h"

#include <QDebug>
#include <QJsonDocument>

namespace {

constexpr char kSingle = 0x00;
constexpr char kStart = 0x01;
constexpr char kContinue = 0x02;
constexpr char kEnd = 0x03;

QJsonObject decode(const QByteArray &bytes)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (!document.isObject()) {
        qWarning() << "Framer: dropped a message that is not a JSON object:"
                   << error.errorString();
        return {};
    }
    return document.object();
}

} // namespace

int Framer::frameBytes(int mtu)
{
    return mtu > 3 ? qBound(kDefaultFrameBytes, mtu - 3, 512)
                   : kDefaultFrameBytes;
}

QList<QByteArray> Framer::encode(const QJsonObject &message, int frameBytes)
{
    const QByteArray payload =
        QJsonDocument(message).toJson(QJsonDocument::Compact);
    const int room = frameBytes - 1;
    if (payload.size() <= room)
        return {kSingle + payload};

    QList<QByteArray> frames;
    for (int offset = 0; offset < payload.size(); offset += room) {
        const char header = offset == 0 ? kStart
            : offset + room >= payload.size() ? kEnd : kContinue;
        frames.append(header + payload.mid(offset, room));
    }
    return frames;
}

QJsonObject FrameAssembler::add(const QByteArray &frame)
{
    if (frame.isEmpty())
        return {};
    const char header = frame.at(0);
    if (header == kSingle) {
        reset();
        return decode(frame.mid(1));
    }
    if (header == kStart) {
        m_buffer.clear();
        m_active = true;
    } else if ((header != kContinue && header != kEnd) || !m_active) {
        // The rest of a message whose start was lost or refused.
        reset();
        return {};
    }
    if (m_buffer.size() + frame.size() - 1 > Framer::kMaxMessageBytes) {
        qWarning() << "Framer: dropped a message over the size limit";
        reset();
        return {};
    }
    m_buffer.append(frame.constData() + 1, frame.size() - 1);
    if (header != kEnd)
        return {};
    const QByteArray message = m_buffer;
    reset();
    return decode(message);
}

void FrameAssembler::reset()
{
    m_buffer.clear();
    m_active = false;
}
