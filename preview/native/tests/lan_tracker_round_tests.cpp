// SPDX-License-Identifier: GPL-2.0-or-later
#include "lan_tracker_rounds.hpp"
#include <iostream>

int main() {
  using namespace biglybtc::lan;
  using namespace std::chrono_literals;
  const auto now = TrackerRounds::Time{} + 1h;
  const auto seedSource = QHostAddress(QStringLiteral("10.3.0.3"));
  const auto leecherSource = QHostAddress(QStringLiteral("10.3.0.4"));
  const auto falseSource = QHostAddress(QStringLiteral("10.3.0.5"));
  const auto claimed = QHostAddress(QStringLiteral("10.3.0.99"));
  const Instance seed{"seed", {}, claimed, claimed, 40001, 40002, 40003};
  const Instance leecher{"leecher", {}, claimed, claimed, 40004, 40005, 40006};
  TrackerRounds discovery("local-instance", 7);
  const auto search = discovery.beginSearch(now);
  if (search != 7 || discovery.beginSearch(now + 1s)) { return 1; }
  discovery.receive({MessageKind::SearchReply, seed, false, *search, "other-instance"}, seedSource, now);
  if (discovery.instanceCount(now) != 0) { return 1; }
  discovery.receive({MessageKind::SearchReply, seed, false, *search, "local-instance"}, seedSource, now + 1ms);
  if (discovery.instanceCount(now + 1ms) != 1) { return 1; }
  const std::string hash(20, 'a');
  const auto request = discovery.begin(hash, 41, false, now + 1s);
  if (request != 8 || discovery.begin(hash, 42, false, now + 1s)) { return 1; }
  discovery.receive({MessageKind::TrackReply, seed, false, *request, "local-instance", true}, falseSource, now + 1s);
  discovery.receive({MessageKind::TrackReply, seed, false, *request, "local-instance", true}, seedSource, now + 1s);
  discovery.receive({MessageKind::TrackReply, seed, false, *request, "local-instance", false}, seedSource, now + 2s);
  discovery.receive({MessageKind::TrackReply, leecher, false, *request, "local-instance"}, leecherSource, now + 2s);
  if (!discovery.complete(now + 3s).empty()) { return 1; }
  auto results = discovery.complete(now + 3500ms);
  if (results.size() != 1 || results.front().hash != hash || results.front().admission != 41 ||
      results.front().announcePeers != 1 || results.front().seeders != 1 || results.front().leechers != 1 ||
      results.front().peers.size() != 2 || results.front().peers.back().address != seedSource) {
    std::cerr << "LAN track reply correlation, deduplication or numeric source differs\n";
    return 1;
  }
  const auto restarted = discovery.begin(hash, 42, true, now + 4s);
  if (restarted != 9) { return 1; }
  discovery.revoke(hash, 41);
  discovery.receive({MessageKind::TrackReply, seed, false, *request, "local-instance", true}, seedSource, now + 4s);
  discovery.receive({MessageKind::TrackReply, seed, false, *restarted, "local-instance", true}, seedSource, now + 4s);
  discovery.receive({MessageKind::TrackReply, leecher, false, *restarted, "local-instance"}, leecherSource, now + 5s);
  results = discovery.complete(now + 7s);
  if (results.size() != 1 || results.front().admission != 42 || results.front().announcePeers != 0 ||
      results.front().seeders != 1 || results.front().leechers != 1 || results.front().peers.size() != 1 ||
      results.front().peers.front().address != leecherSource) { return 1; }
  const auto cancelled = discovery.begin(hash, 43, false, now + 8s);
  if (cancelled != 10) { return 1; }
  discovery.revoke(hash, 43);
  discovery.receive({MessageKind::TrackReply, seed, false, *cancelled, "local-instance", true}, seedSource, now + 8s);
  if (!discovery.complete(now + 11s).empty()) { return 1; }
  discovery.receive({MessageKind::Bye, seed, false, 0, {}}, falseSource, now + 11s);
  if (discovery.instanceCount(now + 11s) != 2) { return 1; }
  discovery.receive({MessageKind::Bye, seed, false, 0, {}}, seedSource, now + 11s);
  if (discovery.instanceCount(now + 11s) != 1 || discovery.instanceCount(now + 76min) != 0) { return 1; }
  std::cout << "LAN discovery and tracker rounds passed correlation, retirement and expiry checks\n";
}
