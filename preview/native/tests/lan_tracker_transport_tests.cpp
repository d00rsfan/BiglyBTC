// SPDX-License-Identifier: GPL-2.0-or-later
#include "lan_tracker_transport.hpp"
#include <QCoreApplication>
#include <QNetworkProxy>
#include <QTest>
#include <array>
#include <iostream>

int main(int argc, char** argv) {
  QCoreApplication application(argc, argv);
  using namespace biglybtc::lan;
  using namespace std::chrono_literals;
  const auto firstAddress = QHostAddress(QStringLiteral("127.0.0.1"));
  const auto secondAddress = QHostAddress(QStringLiteral("127.0.0.2"));
  const auto strangerAddress = QHostAddress(QStringLiteral("127.0.0.3"));
  QUdpSocket firstPort, secondPort;
  firstPort.setProxy(QNetworkProxy::NoProxy);
  secondPort.setProxy(QNetworkProxy::NoProxy);
  if (!firstPort.bind(firstAddress, 0) || !secondPort.bind(secondAddress, 0)) { return 1; }
  const auto firstListen = firstPort.localPort();
  const auto secondListen = secondPort.localPort();
  firstPort.close();
  secondPort.close();

  const Instance own{"downloader", "BiglyBTC", firstAddress, firstAddress, 33001, 33002, 33003};
  const Instance seed{"seeder", "BiglyBTC", secondAddress, secondAddress, 34001, 34002, 34003};
  auto first = TrackerTransport::open(own, 0, {{secondAddress, secondListen}}, {}, 1000, firstListen);
  auto second = TrackerTransport::open(seed, 0, {{firstAddress, firstListen}}, {}, 4000, secondListen);
  if (!first || !second) { return 1; }
  const auto now = TrackerRounds::Time{} + 1h;
  const std::string hash(20, 'a');
  const std::string other(20, 'b');
  const std::array firstTargets{TrackerTarget{hash, 17, false}, TrackerTarget{other, 99, false}};
  const std::array secondTargets{TrackerTarget{hash, 32, true}};
  if (!first->updateTargets(firstTargets, now) || !second->updateTargets(secondTargets, now)) { return 1; }
  bool firstDiscovered = false, secondDiscovered = false, sawIncoming = false;
  if (!QTest::qWaitFor([&] {
    const auto fromFirst = first->poll(now);
    const auto fromSecond = second->poll(now);
    firstDiscovered |= fromFirst.instances == 1;
    secondDiscovered |= fromSecond.instances == 1;
    for (const auto& offered : fromSecond.incoming) {
      sawIncoming |= offered.admission == 32 && offered.peer.address == firstAddress && offered.peer.tcp == own.tcp;
    }
    return firstDiscovered && secondDiscovered && sawIncoming;
  }, 3000)) {
    std::cerr << "The owned LAN listeners did not exchange tracking packets\n";
    return 1;
  }
  // Drain replies while the 2.5-second response window is open.
  QTest::qWait(20);
  static_cast<void>(first->poll(now + 100ms));
  static_cast<void>(second->poll(now + 100ms));
  const auto results = first->poll(now + 3s).completed;
  if (results.size() != 2 || results.front().hash != hash || results.front().admission != 17 ||
      results.front().announcePeers != 1 || results.front().seeders != 1 || results.front().peers.size() != 1 ||
      results.front().peers.front().address != secondAddress || results.front().peers.front().tcp != seed.tcp ||
      results.back().hash != other || results.back().announcePeers != 0 || !results.back().peers.empty()) { return 1; }

  QUdpSocket stranger;
  stranger.setProxy(QNetworkProxy::NoProxy);
  if (!stranger.bind(strangerAddress, 0)) { return 1; }
  const auto unapproved = encodeMessage({MessageKind::Alive,
      {"stranger", {}, strangerAddress, strangerAddress, 35001, 35002, 35003}, true, 0, {}});
  if (!unapproved || stranger.writeDatagram(unapproved->data(), static_cast<qint64>(unapproved->size()),
      firstAddress, firstListen) < 0) { return 1; }
  QTest::qWait(20);
  if (first->poll(now + 4s).instances != 1) { return 1; }
  second->close();
  if (!QTest::qWaitFor([&] { return first->poll(now + 4s).instances == 0; }, 3000)) { return 1; }
  std::cout << "Owned UDP listeners qualified discovery, matched and unrelated torrents, admission and retirement\n";
}
