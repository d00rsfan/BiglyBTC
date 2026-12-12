// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/bencode.hpp"
#include "rpc_tracker_observation.hpp"
#include <libtorrent/extensions.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/pex_flags.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <vector>

namespace biglybtc::engine::detail {

struct CachedTrackerPeer {
  libtorrent::tcp::endpoint endpoint;
  libtorrent::pex_flags_t flags{};
};

#ifndef TORRENT_DISABLE_EXTENSIONS
class TrackerCacheFailures final {
public:
  using Clock = std::chrono::steady_clock;

  void configure(std::span<const std::string> urls) {
    for (const auto& url : urls) { trackers_.try_emplace(url); }
  }

  void reset() {
    route_.reset();
    started_ = {};
    ambiguous_ = false;
    for (auto& [url, state] : trackers_) { static_cast<void>(url); state = State{}; }
  }

  void clear() { trackers_.clear(); reset(); }

  void sent(std::string_view url, const libtorrent::tcp::endpoint& route, Clock::time_point now) {
    const auto found = trackers_.find(url);
    if (found == trackers_.end() || ambiguous_) { return; }
    if (!route.port() || route.address().is_unspecified() ||
        (route_ && *route_ != route)) { ambiguous_ = true; return; }
    if (!route_) { route_ = route; started_ = now; }
    found->second = State{true, false};
  }

  bool finished(std::string_view url, const libtorrent::tcp::endpoint& route, bool failed, Clock::time_point now) {
    const auto match = trackers_.find(url);
    if (ambiguous_ || !route_ || *route_ != route || match == trackers_.end() || !match->second.pending) {
      return false;
    }
    match->second = State{false, failed};
    return failed && now - started_ >= std::chrono::seconds(15) &&
        std::ranges::all_of(trackers_, [](const auto& entry) { return entry.second.failed; });
  }

private:
  struct State { bool pending = false, failed = false; };
  std::map<std::string, State, std::less<>> trackers_;
  std::optional<libtorrent::tcp::endpoint> route_;
  Clock::time_point started_{};
  bool ambiguous_ = false;
};

class TrackerPeerCache final : public libtorrent::torrent_plugin {
public:
  static constexpr int DefaultLimit = 512;
  static constexpr int MaximumLimit = 4096;
  static constexpr int OfflineBatch = 10;

  TrackerPeerCache(int limit, bool ipv6) : limit_(limit), ipv6_(ipv6) {}

  void restore(const core::Node* cache) {
    if (!limit_ || !cache || cache->type != core::Node::Type::Dictionary) { return; }
    const auto* peers = cache->find("tracker_peers");
    if (!peers || peers->type != core::Node::Type::List || peers->children.size() > MaximumLimit) { return; }
    for (const auto& entry : peers->children) {
      if (const auto peer = decode(entry)) { static_cast<void>(remember(*peer)); }
    }
  }

  std::optional<std::string> checkpoint(const core::Node* prior) const {
    std::vector<CachedTrackerPeer> learned;
    {
      std::scoped_lock lock(mutex_);
      if (!dirty_ || lost_) { return {}; }
      learned = peers_;
    }
    auto cache = core::Document::parse("de");
    if (prior) {
      if (prior->type != core::Node::Type::Dictionary) { return {}; }
      auto bytes = core::encodeValue(*prior);
      if (!bytes) { return {}; }
      cache = core::Document::parse(std::move(*bytes));
    }
    if (!cache) { return {}; }
    std::map<libtorrent::tcp::endpoint, std::string> oldPeers;
    std::string list = "l";
    std::size_t preserved = 0;
    if (const auto* saved = cache->find("tracker_peers")) {
      if (saved->type != core::Node::Type::List || saved->children.size() > MaximumLimit) { return {}; }
      for (const auto& entry : saved->children) {
        auto bytes = core::encodeValue(entry);
        if (!bytes) { return {}; }
        if (const auto peer = decode(entry)) {
          oldPeers.insert_or_assign(peer->endpoint, std::move(*bytes));
        } else {
          list += *bytes;
          ++preserved;
        }
      }
    }
    if (preserved + learned.size() > MaximumLimit) { return {}; }
    for (const auto& peer : learned) {
      if (const auto saved = oldPeers.find(peer.endpoint); saved != oldPeers.end()) {
        list += saved->second;
        continue;
      }
      const auto address = peer.endpoint.address().to_string();
      list += "d2:ip" + std::to_string(address.size()) + ':' + address +
          "4:porti" + std::to_string(peer.endpoint.port()) + "e4:proti" +
          (peer.flags & libtorrent::pex_encryption ? "2" : "1") + "e3:src7:Trackere";
    }
    list += 'e';
    if (!cache->replaceValue("tracker_peers", std::move(list))) { return {}; }
    return cache->serialize();
  }

  RpcTrackerPeerCache sample(bool enabled) const {
    std::scoped_lock lock(mutex_);
    return {used_, lost_ ? -1 : static_cast<int>(peers_.size()), enabled};
  }

  void resetUsage() {
    std::scoped_lock lock(mutex_);
    used_ = 0;
  }

  // A failed announce can use only a bounded batch of observed endpoints.
  // Copy before dispatch, which can reenter the peer observer on the SDK worker.
  void supply(const libtorrent::torrent_handle& handle, int wanted) {
    if (wanted <= 0) { return; }
    std::vector<CachedTrackerPeer> batch;
    {
      std::scoped_lock lock(mutex_);
      if (lost_) { return; }
      const auto count = std::min(static_cast<std::size_t>(wanted), peers_.size());
      batch.assign(peers_.begin(), peers_.begin() + count);
      std::rotate(peers_.begin(), peers_.begin() + count, peers_.end());
    }
    for (const auto& peer : batch) {
      handle.connect_peer(peer.endpoint, libtorrent::peer_info::tracker, peer.flags);
      std::scoped_lock lock(mutex_);
      if (used_ != std::numeric_limits<std::int64_t>::max()) { ++used_; }
    }
  }

private:
  std::optional<CachedTrackerPeer> decode(const core::Node& entry) const {
    if (entry.type != core::Node::Type::Dictionary) { return {}; }
    const auto* host = entry.find("ip");
    const auto* port = entry.find("port");
    const auto* source = entry.find("src");
    const auto* protocol = entry.find("prot");
    if (!host || host->type != core::Node::Type::Bytes || host->bytes.size() > 45 ||
        host->bytes.find_first_of(std::string_view{"%\0", 2}) != std::string::npos ||
        !port || port->type != core::Node::Type::Integer || port->integer <= 0 || port->integer > 65535 ||
        (source && (source->type != core::Node::Type::Bytes || source->bytes != "Tracker")) ||
        (protocol && (protocol->type != core::Node::Type::Integer ||
            (protocol->integer != 1 && protocol->integer != 2)))) { return {}; }
    libtorrent::error_code error;
    const auto address = libtorrent::make_address(host->bytes, error);
    if (error || (!ipv6_ && address.is_v6()) || address.is_unspecified() || address.is_multicast()) { return {}; }
    const auto flags = protocol && protocol->integer == 2
        ? libtorrent::pex_encryption : libtorrent::pex_flags_t{};
    return CachedTrackerPeer{{address, static_cast<unsigned short>(port->integer)}, flags};
  }

  bool remember(const CachedTrackerPeer& peer) {
    if (!limit_ || !peer.endpoint.port() || peer.endpoint.address().is_unspecified() ||
        peer.endpoint.address().is_multicast() || (!ipv6_ && peer.endpoint.address().is_v6())) { return false; }
    const auto existing = std::ranges::find(peers_, peer.endpoint, &CachedTrackerPeer::endpoint);
    auto newest = peer;
    if (existing != peers_.end()) {
      newest.flags |= existing->flags;
      if (existing == peers_.end() - 1 && existing->flags == newest.flags) { return false; }
      peers_.erase(existing);
    } else if (peers_.size() == static_cast<std::size_t>(limit_)) {
      peers_.erase(peers_.begin());
    }
    peers_.push_back(newest);
    return true;
  }

  void on_add_peer(const libtorrent::tcp::endpoint& endpoint, libtorrent::peer_source_flags_t source,
      libtorrent::add_peer_flags_t flags) override {
    if (source != libtorrent::peer_info::tracker || (flags & filtered)) { return; }
    std::scoped_lock lock(mutex_);
    if (!limit_ || lost_) { return; }
    try {
      dirty_ = remember({endpoint}) || dirty_;
    }
    catch (...) { lost_ = true; }
  }

  const int limit_;
  const bool ipv6_;
  mutable std::mutex mutex_;
  std::vector<CachedTrackerPeer> peers_;
  std::int64_t used_ = 0;
  bool lost_ = false;
  bool dirty_ = false;
};
#endif

} // namespace biglybtc::engine::detail
