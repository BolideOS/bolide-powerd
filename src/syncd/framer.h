/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef FRAMER_H
#define FRAMER_H

#include <QByteArray>
#include <QJsonObject>
#include <QList>

// Carries JSON messages over characteristic values. The first byte of a frame
// says whether it is a whole message (0), its start (1), middle (2) or end (3).
namespace Framer {

constexpr int kMaxMessageBytes = 65536;
// What fits in a value when the connection's MTU is not known.
constexpr int kDefaultFrameBytes = 20;

// The largest value an ATT notification or write can carry. A GATT value is
// never longer than 512 bytes, whatever the MTU.
int frameBytes(int mtu);
QList<QByteArray> encode(const QJsonObject &message, int frameBytes);

} // namespace Framer

// Puts the frames of one characteristic together again. A broken message is
// dropped; the next start begins afresh.
class FrameAssembler
{
public:
    // The message this frame completes, or an empty object.
    QJsonObject add(const QByteArray &frame);
    void reset();

private:
    QByteArray m_buffer;
    bool m_active = false;
};

#endif // FRAMER_H
