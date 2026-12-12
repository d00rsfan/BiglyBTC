// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "lan_tracker_rounds.hpp"
#include <QNetworkInterface>
#include <QUdpSocket>
#include <memory>
#include <span>

namespace biglybtc::lan {

struct UdpEndpoint {
  QHostAddress address;
  quint16 port = 16680;
};

struct TrackerTarget {
  std::string hash;
  std::uint64_t admission;
  bool seeding;
};

struct IncomingPeer {
  std::string hash;
  std::uint64_t admission;
  DiscoveredPeer peer;
};

struct TrackerPoll {
  std::size_t instances = 0;
  std::vector<RoundResult> completed;
  std::vector<IncomingPeer> incoming;
};

class TrackerTransport final {
public:
  static constexpr std::size_t MaximumTargets = 256;

  static std::unique_ptr<TrackerTransport> open(Instance, quint16 listenPort,
      std::vector<UdpEndpoint> explicitPeers, std::optional<QNetworkInterface> multicast,
      std::int64_t initialRequest, quint16 groupPort = 16680);
  ~TrackerTransport();

  quint16 port() const { return socket_.localPort(); }
  bool updateTargets(std::span<const TrackerTarget>, TrackerRounds::Time);
  TrackerPoll poll(TrackerRounds::Time);
  bool tracking(std::string_view hash, std::uint64_t admission) const;
  std::optional<TrackerRounds::Time> next(std::string_view hash, std::uint64_t admission) const;
  void close(bool announce = true) noexcept;

private:
  struct Target {
    std::uint64_t admission;
    bool seeding;
    TrackerRounds::Time next;
    bool announced = false;
    std::map<std::string, TrackerRounds::Time, std::less<>> offered;
  };

  TrackerTransport(Instance, std::vector<UdpEndpoint>, std::int64_t initialRequest);
  bool send(Message, const UdpEndpoint&);
  bool broadcast(const Message&);
  void read(QUdpSocket&, bool group, TrackerRounds::Time, TrackerPoll&);
  bool authorized(const QNetworkDatagram&, bool group) const;

  Instance local_;
  std::vector<UdpEndpoint> explicitPeers_;
  std::optional<QNetworkInterface> multicast_;
  std::optional<QNetworkAddressEntry> subnet_;
  QUdpSocket socket_, groupSocket_;
  TrackerRounds rounds_;
  std::map<std::string, Target, std::less<>> targets_;
  std::optional<TrackerRounds::Time> nextAlive_;
  quint16 groupPort_ = 0;
};

} // namespace biglybtc::lan
