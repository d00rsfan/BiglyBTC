// SPDX-License-Identifier: GPL-2.0-or-later
#include "lan_tracker_transport.hpp"
#include <QNetworkDatagram>
#include <QNetworkProxy>
#include <algorithm>

namespace biglybtc::lan {
namespace {
using namespace std::chrono_literals;
constexpr std::size_t MaximumExplicitPeers = 64;
constexpr int MaximumDatagramsPerPoll = 64;
constexpr auto AlivePeriod = 30min;
constexpr auto AnnouncePeriod = 5min;
constexpr auto DuplicateWindow = 30s;
const QHostAddress Group(QStringLiteral("239.255.67.250"));

bool usable(const QHostAddress& address) {
  return address.protocol() == QAbstractSocket::IPv4Protocol && !address.isMulticast() &&
      address != QHostAddress::AnyIPv4 && address != QHostAddress::Broadcast;
}

std::optional<QNetworkAddressEntry> findSubnet(const QNetworkInterface& interface, const QHostAddress& local) {
  if (!interface.isValid() || !interface.flags().testFlag(QNetworkInterface::IsUp) ||
      !interface.flags().testFlag(QNetworkInterface::CanMulticast)) { return {}; }
  for (const auto& address : interface.addressEntries()) {
    if (address.ip() == local && address.prefixLength() > 0) { return address; }
  }
  return {};
}
}

TrackerTransport::TrackerTransport(Instance local, std::vector<UdpEndpoint> peers, std::int64_t initialRequest)
    : local_(std::move(local)), explicitPeers_(std::move(peers)), rounds_(local_.id, initialRequest) {}

std::unique_ptr<TrackerTransport> TrackerTransport::open(Instance local, quint16 listenPort,
    std::vector<UdpEndpoint> peers, std::optional<QNetworkInterface> multicast,
    std::int64_t initialRequest, quint16 groupPort) {
  if (!usable(local.internal) || peers.size() > MaximumExplicitPeers || (peers.empty() && !multicast) ||
      (multicast && !groupPort) ||
      std::ranges::any_of(peers, [](const auto& peer) { return !usable(peer.address) || !peer.port; }) ||
      !encodeMessage({MessageKind::Alive, local, false, 0, {}})) { return {}; }
  auto tracker = std::unique_ptr<TrackerTransport>(
      new TrackerTransport(std::move(local), std::move(peers), initialRequest));
  const auto bindMode = multicast
      ? QAbstractSocket::BindMode(QAbstractSocket::ShareAddress | QAbstractSocket::ReuseAddressHint)
      : QAbstractSocket::BindMode(QAbstractSocket::DontShareAddress);
  tracker->socket_.setProxy(QNetworkProxy::NoProxy);
  if (!tracker->socket_.bind(tracker->local_.internal, listenPort, bindMode)) { return {}; }
  tracker->groupPort_ = groupPort;
  if (groupPort) {
    const auto address = multicast ? QHostAddress(QHostAddress::AnyIPv4) : tracker->local_.internal;
    tracker->groupSocket_.setProxy(QNetworkProxy::NoProxy);
    if (!tracker->groupSocket_.bind(address, groupPort, bindMode)) { return {}; }
  }
  if (multicast) {
    tracker->subnet_ = findSubnet(*multicast, tracker->local_.internal);
    if (!tracker->subnet_ ||
        !tracker->groupSocket_.joinMulticastGroup(Group, *multicast)) { return {}; }
    tracker->socket_.setMulticastInterface(*multicast);
    tracker->socket_.setSocketOption(QAbstractSocket::MulticastTtlOption, 1);
    tracker->multicast_ = std::move(multicast);
  }
  return tracker;
}

TrackerTransport::~TrackerTransport() { close(); }

bool TrackerTransport::updateTargets(std::span<const TrackerTarget> targets, TrackerRounds::Time now) {
  if (targets.size() > MaximumTargets || !port()) { return false; }
  decltype(targets_) next;
  for (const auto& target : targets) {
    if (target.hash.size() != 20 || !target.admission) { return false; }
    if (!next.emplace(target.hash, Target{target.admission, target.seeding, now, false, {}}).second) { return false; }
  }
  for (auto& [hash, target] : targets_) {
    const auto current = next.find(hash);
    if (current == next.end() || current->second.admission != target.admission ||
        current->second.seeding != target.seeding) {
      rounds_.revoke(hash, target.admission);
    } else { current->second = std::move(target); }
  }
  targets_.swap(next);
  return true;
}

bool TrackerTransport::tracking(std::string_view hash, std::uint64_t admission) const {
  const auto found = targets_.find(hash);
  return found != targets_.end() && found->second.admission == admission;
}

std::optional<TrackerRounds::Time> TrackerTransport::next(std::string_view hash, std::uint64_t admission) const {
  const auto found = targets_.find(hash);
  if (found == targets_.end() || found->second.admission != admission || !found->second.announced) { return {}; }
  return found->second.next;
}

TrackerPoll TrackerTransport::poll(TrackerRounds::Time now) {
  TrackerPoll result;
  if (!port()) { return result; }
  if (multicast_ && findSubnet(QNetworkInterface::interfaceFromIndex(multicast_->index()), local_.internal) != subnet_) {
    close(false);
    return result;
  }
  if (!nextAlive_ || now >= *nextAlive_) {
    static_cast<void>(broadcast({MessageKind::Alive, local_, false, 0, {}}));
    if (const auto search = rounds_.beginSearch(now)) {
      static_cast<void>(broadcast({MessageKind::Search, local_, false, *search, {}}));
    }
    nextAlive_ = now + AlivePeriod;
  }
  read(socket_, false, now, result);
  if (groupPort_) { read(groupSocket_, true, now, result); }
  result.instances = rounds_.instanceCount(now);
  result.completed = rounds_.complete(now);
  if (result.instances == 0) { return result; }
  for (auto& [hash, target] : targets_) {
    if (now < target.next) { continue; }
    const auto request = rounds_.begin(hash, target.admission, target.seeding, now);
    if (!request) { continue; }
    if (broadcast({MessageKind::Track, local_, false, *request, hash, target.seeding})) {
      target.next = now + AnnouncePeriod;
      target.announced = true;
    } else {
      rounds_.revoke(hash, target.admission);
      target.next = now + 1s;
    }
  }
  return result;
}

bool TrackerTransport::send(Message message, const UdpEndpoint& target) {
  const auto bytes = encodeMessage(message);
  if (!bytes) { return false; }
  return socket_.writeDatagram(bytes->data(), static_cast<qint64>(bytes->size()), target.address, target.port)
      == static_cast<qint64>(bytes->size());
}

bool TrackerTransport::broadcast(const Message& message) {
  bool sent = multicast_ && send(message, {Group, groupPort_});
  auto direct = message;
  direct.explicitPeer = true;
  for (const auto& peer : explicitPeers_) { sent = send(direct, peer) || sent; }
  return sent;
}

bool TrackerTransport::authorized(const QNetworkDatagram& datagram, bool group) const {
  const auto source = datagram.senderAddress();
  if (!datagram.isValid() || !usable(source) || datagram.senderPort() <= 0) { return false; }
  if ((!group || datagram.destinationAddress() == local_.internal) &&
      std::ranges::any_of(explicitPeers_, [&](const auto& peer) { return peer.address == source; })) {
    return true;
  }
  return multicast_ && subnet_ && datagram.interfaceIndex() == static_cast<unsigned>(multicast_->index()) &&
      (!group || datagram.destinationAddress() == Group) && source.isInSubnet(subnet_->ip(), subnet_->prefixLength());
}

void TrackerTransport::read(QUdpSocket& socket, bool group, TrackerRounds::Time now, TrackerPoll& result) {
  for (int i = 0; i < MaximumDatagramsPerPoll && socket.hasPendingDatagrams(); ++i) {
    const auto datagram = socket.receiveDatagram(4097);
    if (!authorized(datagram, group)) { continue; }
    const auto data = datagram.data();
    const auto message = decodeMessage(std::string_view(data.constData(), static_cast<std::size_t>(data.size())));
    if (!message || message->origin.id == local_.id) { continue; }
    const auto source = datagram.senderAddress();
    if (!rounds_.receive(*message, source, now)) { continue; }
    const UdpEndpoint response{source, static_cast<quint16>(datagram.senderPort())};
    if (message->kind == MessageKind::Search) {
      static_cast<void>(send({MessageKind::SearchReply, local_, message->explicitPeer,
          message->request, message->origin.id}, response));
    } else if (message->kind == MessageKind::Track) {
      const auto target = targets_.find(message->subject);
      if (target == targets_.end()) { continue; }
      static_cast<void>(send({MessageKind::TrackReply, local_, message->explicitPeer,
          message->request, message->origin.id, target->second.seeding}, response));
      auto& offered = target->second.offered;
      std::erase_if(offered, [now](const auto& entry) { return now - entry.second >= DuplicateWindow; });
      if (message->origin.tcp && (!message->seed || !target->second.seeding) &&
          offered.size() < MaximumTargets && offered.try_emplace(message->origin.id, now).second) {
        result.incoming.push_back({target->first, target->second.admission,
            {source, message->origin.tcp, message->origin.udp, message->seed}});
      }
    }
  }
}

void TrackerTransport::close(bool announce) noexcept {
  if (port()) {
    if (announce && nextAlive_) {
      try { static_cast<void>(broadcast({MessageKind::Bye, local_, false, 0, {}})); } catch (...) {}
    }
    nextAlive_.reset();
    groupSocket_.close();
    socket_.close();
  }
}

} // namespace biglybtc::lan
