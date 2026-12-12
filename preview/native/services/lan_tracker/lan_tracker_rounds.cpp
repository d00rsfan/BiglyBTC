// SPDX-License-Identifier: GPL-2.0-or-later
#include "lan_tracker_rounds.hpp"
#include <algorithm>
#include <limits>

namespace biglybtc::lan {
namespace {
constexpr std::size_t MaximumMembers = 256;
constexpr std::size_t MaximumPending = 64;
constexpr auto MemberLifetime = std::chrono::minutes(75);
constexpr auto ReplyWindow = std::chrono::milliseconds(2500);
}

TrackerRounds::TrackerRounds(std::string localId, std::int64_t initialRequest)
    : localId_(std::move(localId)), nextRequest_(initialRequest) {}

bool TrackerRounds::receive(const Message& message, const QHostAddress& source, Time now) {
  if (message.origin.id.empty() || message.origin.id == localId_ || source.isNull() ||
      source.isMulticast() || source == QHostAddress::AnyIPv4 || source == QHostAddress::AnyIPv6 ||
      source.protocol() != message.origin.internal.protocol()) { return false; }
  expireMembers(now);
  auto member = members_.find(message.origin.id);
  if (member != members_.end() && member->second.address != source) { return false; }
  if (message.kind == MessageKind::Bye) {
    if (member == members_.end()) { return false; }
    members_.erase(member);
    for (auto& [request, round] : pending_) {
      (void)request;
      round.replies.erase(message.origin.id);
    }
    return true;
  }
  const bool trackReply = message.kind == MessageKind::TrackReply;
  const auto round = pending_.find(message.request);
  if (trackReply && (message.subject != localId_ || round == pending_.end() || now >= round->second.deadline)) {
    return false;
  }
  if (message.kind == MessageKind::SearchReply &&
      (message.subject != localId_ || !search_ || message.request != search_->first || now >= search_->second)) {
    return false;
  }
  if (member == members_.end()) {
    if (members_.size() >= MaximumMembers) { return false; }
    member = members_.emplace(message.origin.id, Member{source, now}).first;
  }
  member->second.lastSeen = now;
  if (trackReply) {
    // The address claimed in the payload cannot redirect peer traffic.
    round->second.replies.try_emplace(message.origin.id,
        DiscoveredPeer{source, message.origin.tcp, message.origin.udp, message.seed});
  }
  return true;
}

std::size_t TrackerRounds::instanceCount(Time now) {
  expireMembers(now);
  return members_.size();
}

std::optional<std::int64_t> TrackerRounds::beginSearch(Time now) {
  if (search_ && now < search_->second) { return {}; }
  const auto request = requestId();
  if (request) { search_ = std::pair{*request, now + ReplyWindow}; }
  return request;
}

std::optional<std::int64_t> TrackerRounds::begin(std::string hash, std::uint64_t admission, bool seeding, Time now) {
  if (hash.size() != 20 || !admission || pending_.size() >= MaximumPending ||
      std::ranges::any_of(pending_, [&](const auto& entry) {
        return entry.second.hash == hash;
      })) { return {}; }
  const auto request = requestId();
  if (request) { pending_.emplace(*request, Pending{std::move(hash), admission, seeding, now + ReplyWindow, {}}); }
  return request;
}

std::optional<std::int64_t> TrackerRounds::requestId() {
  if (nextRequest_ < 0 || nextRequest_ == std::numeric_limits<std::int64_t>::max()) { return {}; }
  return nextRequest_++;
}

std::vector<RoundResult> TrackerRounds::complete(Time now) {
  std::vector<RoundResult> results;
  for (auto entry = pending_.begin(); entry != pending_.end();) {
    auto& round = entry->second;
    if (now < round.deadline) { ++entry; continue; }
    RoundResult result{.hash = std::move(round.hash), .admission = round.admission, .peers = {}};
    for (auto& [id, peer] : round.replies) {
      (void)id;
      if (peer.seed) { ++result.seeders; }
      else { ++result.leechers; }
      // Java counts a seed returned to a downloader in getPeers().
      // Both roles count toward the corresponding swarm total.
      if (peer.seed && !round.seeding) { ++result.announcePeers; }
      if (peer.tcp && (!peer.seed || !round.seeding)) { result.peers.push_back(std::move(peer)); }
    }
    results.push_back(std::move(result));
    entry = pending_.erase(entry);
  }
  return results;
}

void TrackerRounds::revoke(std::string_view hash, std::uint64_t admission) {
  std::erase_if(pending_, [&](const auto& entry) {
    return entry.second.hash == hash && entry.second.admission == admission;
  });
}

void TrackerRounds::expireMembers(Time now) {
  std::erase_if(members_, [&](const auto& entry) { return now - entry.second.lastSeen > MemberLifetime; });
}

} // namespace biglybtc::lan
