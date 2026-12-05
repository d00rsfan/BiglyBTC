// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QtEndian>

namespace biglybtc::test {

inline QByteArray netbiosNameReply(const QByteArray& query, QByteArrayView name, bool compressed = false) {
  if (query.size() != 50 || name.size() > 15) { return {}; }
  auto packet = QByteArray::fromHex("000084000000000100000000");
  packet.replace(0, 2, query.first(2));
  if (compressed) {
    packet[5] = 1;
    packet += query.sliced(12);
    packet += QByteArray::fromHex("c00c");
  } else {
    packet += query.sliced(12, 34);
  }
  packet += QByteArray::fromHex("00210001000000000000");
  const auto lengthOffset = packet.size() - 2;
  const auto dataOffset = packet.size();
  packet += char(name.empty() ? 0 : 2);
  if (!name.empty()) {
    packet += name.toByteArray().leftJustified(15);
    packet += QByteArray::fromHex("000400");
    packet += QByteArray("WORKGROUP").leftJustified(15);
    packet += QByteArray::fromHex("008400");
  }
  packet += QByteArray(46, '\0');
  qToBigEndian(static_cast<std::uint16_t>(packet.size() - dataOffset), packet.data() + lengthOffset);
  return packet;
}

} // namespace biglybtc::test
