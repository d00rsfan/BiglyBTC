// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "owned_engine_fixture.hpp"
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QtEndian>
#include <QtTest>
#include <libtorrent/bdecode.hpp>

namespace biglybtc::test::pex_fixture {
namespace lt = libtorrent;

inline QByteArray frame(const QByteArray& body) {
  QByteArray prefix(4, '\0');
  qToBigEndian<quint32>(body.size(), prefix.data());
  return prefix + body;
}

inline QByteArray extended(int type, const lt::entry& fields) {
  return frame(QByteArray(1, char(20)) + char(type) + QByteArray::fromStdString(biglybtc::test::encoded(fields)));
}

inline int openReporter(QTcpSocket& reporter, quint16 port, const QByteArray& hash, const QByteArray& peerId) {
  reporter.setProxy(QNetworkProxy::NoProxy);
  reporter.connectToHost(QHostAddress::LocalHost, port);
  require(reporter.waitForConnected(3000), "Connect the loopback reporter");
  QByteArray hello("\x13" "BitTorrent protocol", 20);
  QByteArray reserved(8, '\0');
  reserved[5] = 0x10;
  hello += reserved + hash + peerId;
  require(hello.size() == 68 && reporter.write(hello) == hello.size(), "Send the ordinary extension handshake");
  lt::entry capabilities;
  capabilities["m"]["ut_pex"] = 9;
  reporter.write(extended(0, capabilities));
  QByteArray replies;
  int pexId = 0;
  require(QTest::qWaitFor([&] {
    replies += reporter.readAll();
    for (qsizetype pos = 68; replies.size() - pos >= 6;) {
      const auto size = qFromBigEndian<quint32>(replies.constData() + pos);
      if (replies.size() - pos - 4 < size) { break; }
      if (size >= 2 && replies.at(pos + 4) == 20 && replies.at(pos + 5) == 0) {
        const auto* begin = replies.constData() + pos + 6;
        lt::bdecode_node packet;
        lt::error_code error;
        if (!lt::bdecode(begin, begin + size - 2, packet, error)) {
          pexId = packet.dict_find_dict("m").dict_find_int_value("ut_pex", 0);
          return pexId > 0;
        }
      }
      pos += 4 + size;
    }
    return false;
  }, 4000), "Negotiate PEX with the actual SDK peer");
  return pexId;
}
}
