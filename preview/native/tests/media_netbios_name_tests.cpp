// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_netbios_name.hpp"
#include "media_netbios_fixture.hpp"

#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QtEndian>
#include <QtTest>

namespace {
using namespace biglybtc::media;
using namespace std::chrono_literals;
constexpr auto originalQuery = "11220000000100000000000020434b4141414141414141414141414141414141414141414141414141414141410000210001";

QByteArray answer(std::uint16_t transaction, bool compressed = false, bool empty = false) {
  return biglybtc::test::netbiosNameReply(makeNetbiosNameQuery(transaction),
      empty ? QByteArrayView{} : QByteArrayView("MEDIA-SERVER"), compressed);
}
} // namespace

class MediaNetbiosNameTests final : public QObject {
  Q_OBJECT
private slots:
  void pinnedNodeStatusCodec() {
    QCOMPARE(makeNetbiosNameQuery(0x1122).toHex(), originalQuery);
    const auto packet = answer(0x1122);
    QCOMPARE(decodeNetbiosName(packet, 0x1122), std::optional{QStringLiteral("MEDIA-SERVER")});
    QCOMPARE(decodeNetbiosName(answer(0x1122, true), 0x1122), std::optional{QStringLiteral("MEDIA-SERVER")});
    QCOMPARE(decodeNetbiosName(answer(0x1122, false, true), 0x1122), std::optional{QString{}});
    QVERIFY(!decodeNetbiosName(packet, 0x1123));
    for (qsizetype size = 0; size < packet.size(); ++size) {
      QVERIFY(!decodeNetbiosName(QByteArrayView(packet).first(size), 0x1122));
    }
    auto wrongCount = packet;
    wrongCount[56] = 33;
    QVERIFY(!decodeNetbiosName(wrongCount, 0x1122));
  }

  void actualEndpointAndNegativeCache() {
    const QHostAddress loopback(QHostAddress::LocalHost);
    std::optional<MediaLanEndpoint> endpoint;
    for (const auto& interface : QNetworkInterface::allInterfaces()) {
      endpoint = MediaLanEndpoint::fromInterface(interface.index(), loopback);
      if (endpoint) { break; }
    }
    QVERIFY(endpoint);
    QUdpSocket peer;
    QUdpSocket other;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    QVERIFY(other.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    MediaNetbiosName names(*endpoint);
    QVERIFY(!names.request(QHostAddress::AnyIPv4, peer.localPort(), 1s));
    QVERIFY(!names.request(QHostAddress("127.0.0.2"), peer.localPort(), 1s));
    QVERIFY(!names.observeMediaClient(loopback, "Mozilla/5.0", peer.localPort()));
    QVERIFY(!names.observeMediaClient(loopback, QByteArray("UPnP/1.0").leftJustified(513, ' '), peer.localPort()));
    auto* sender = names.findChild<QUdpSocket*>();
    QVERIFY(sender && sender->bind(loopback, 0, QUdpSocket::DontShareAddress));
    QVERIFY(names.observeMediaClient(loopback, "Linux/2.6 UPnP/1.0", peer.localPort()));
    QVERIFY(!names.name(loopback, peer.localPort()) && !peer.hasPendingDatagrams());
    sender->close();
    QVERIFY(names.observeMediaClient(loopback, "Linux/2.6 UPnP/1.0 DLNADOC/1.50", peer.localPort()));
    QVERIFY(names.observeMediaClient(loopback, "Linux/2.6 upnp/1.0", peer.localPort()));
    QVERIFY(names.request(loopback, other.localPort(), 100ms));
    QVERIFY(names.observeMediaClient(loopback, "upnp/1.0", other.localPort()));
    QTRY_VERIFY_WITH_TIMEOUT(peer.hasPendingDatagrams(), 1500);
    const auto request = peer.receiveDatagram();
    QCOMPARE(request.senderAddress(), QHostAddress(QHostAddress::LocalHost));
    QCOMPARE(request.interfaceIndex(), static_cast<uint>(endpoint->interfaceIndex()));
    QCOMPARE(request.data().size(), 50);
    const auto transaction = qFromBigEndian<std::uint16_t>(request.data().constData());
    QCOMPARE(request.data(), makeNetbiosNameQuery(transaction));
    QVERIFY(other.writeDatagram(answer(transaction), request.senderAddress(), request.senderPort()) > 0);
    QVERIFY(peer.writeDatagram(answer(transaction ^ 1), request.senderAddress(), request.senderPort()) > 0);
    QTest::qWait(25);
    QVERIFY(!names.name(loopback, peer.localPort()) && !other.hasPendingDatagrams());
    QVERIFY(peer.writeDatagram(answer(transaction), request.senderAddress(), request.senderPort()) > 0);
    QTRY_COMPARE_WITH_TIMEOUT(names.name(loopback, peer.localPort()), std::optional{QStringLiteral("MEDIA-SERVER")}, 1500);
    QVERIFY(!names.name(QHostAddress("127.0.0.2"), peer.localPort()));
    QVERIFY(names.request(QHostAddress::LocalHost, peer.localPort(), 1s));
    QVERIFY(names.request(QHostAddress::LocalHost, other.localPort(), 100ms));
    QTRY_VERIFY_WITH_TIMEOUT(other.hasPendingDatagrams(), 1000);
    other.receiveDatagram();
    QTRY_COMPARE_WITH_TIMEOUT(names.name(loopback, other.localPort()), std::optional{QString{}}, 1500);
    QVERIFY(names.request(QHostAddress::LocalHost, other.localPort(), 100ms));
    QTest::qWait(25);
    QVERIFY(!peer.hasPendingDatagrams() && !other.hasPendingDatagrams());
    names.clear();
    QVERIFY(!names.name(loopback, peer.localPort()) && !names.name(loopback, other.localPort()));
  }
};

QTEST_GUILESS_MAIN(MediaNetbiosNameTests)
#include "media_netbios_name_tests.moc"
