// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "lan_tracker_message.hpp"
#include <chrono>
#include <map>
#include <vector>

namespace biglybtc::lan {

struct DiscoveredPeer {
  QHostAddress address;
  quint16 tcp = 0, udp = 0;
  bool seed = false;
};

struct RoundResult {
  std::string hash;
  std::uint64_t admission;
  int seeders = 0, leechers = 0, announcePeers = 0;
  std::vector<DiscoveredPeer> peers;
};

class TrackerRounds final {
public:
  using Clock = std::chrono::steady_clock;
  using Time = Clock::time_point;

  explicit TrackerRounds(std::string localId, std::int64_t initialRequest = 0);
  // Called on the transport owner after checking the datagram's receiving
  // interface and numeric source against the active LAN route.
  bool receive(const Message&, const QHostAddress& source, Time now);
  std::size_t instanceCount(Time now);
  std::optional<std::int64_t> beginSearch(Time now);
  std::optional<std::int64_t> begin(std::string hash, std::uint64_t admission, bool seeding, Time now);
  std::vector<RoundResult> complete(Time now);
  void revoke(std::string_view hash, std::uint64_t admission);

private:
  struct Member {
    QHostAddress address;
    Time lastSeen;
  };

  struct Pending {
    std::string hash;
    std::uint64_t admission;
    bool seeding;
    Time deadline;
    std::map<std::string, DiscoveredPeer> replies;
  };

  void expireMembers(Time now);
  std::optional<std::int64_t> requestId();

  std::string localId_;
  std::int64_t nextRequest_;
  std::map<std::string, Member> members_;
  std::map<std::int64_t, Pending> pending_;
  std::optional<std::pair<std::int64_t, Time>> search_;
};

} // namespace biglybtc::lan
