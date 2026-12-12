// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "managed_download.hpp"
#include "rpc_tracker_observation.hpp"
#include <libtorrent/socket.hpp>
#include <map>
#include <algorithm>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
namespace biglybtc::engine::detail {
// Presentation of actual announce alerts, scoped by URL, listener and hash
// protocol. A failed IPv6 attempt cannot revoke a working IPv4 announce, or a
// backup tracker revoke a working primary. No network permission comes from it.
class ManagedTrackerHealth final {
public:
  enum class Outcome { Announcing, Reply, Error, Skipped };
  struct Snapshot { int state=0; std::string detail;int peers=-1; };
  void observe(std::string url,libtorrent::tcp::endpoint local,unsigned protocol,
      Outcome outcome,std::string detail={},int peers=-1,
      std::optional<RpcTrackerError> rpcError={},std::int64_t rpcStamp=-1) {
    const Key key{std::move(url),std::move(local),protocol};
    auto found=entries_.find(key);
    if(found==entries_.end()) {
      if(entries_.size()>=256){overflow_=true;return;}
      found=entries_.emplace(key,Entry{}).first;
    }
    auto& entry = found->second;
    if (rpcStamp >= rpcEpoch_ && std::ranges::find(rpcUrls_, std::get<0>(key)) != rpcUrls_.end()) {
      if (outcome == Outcome::Announcing) { entry.rpcDispatch = rpcStamp; }
      if (outcome == Outcome::Reply || outcome == Outcome::Error) {
        entry.rpcTerminal = rpcStamp;
        entry.rpcTerminalDispatch = std::exchange(entry.rpcDispatch, -1);
        if (outcome == Outcome::Reply && rpcError) { entry.rpcPeers = peers; }
        entry.rpcSucceeded = outcome == Outcome::Reply;
        entry.rpcError = std::move(rpcError);
      }
    }
    // A refresh has not yet invalidated the preceding successful announce.
    if(outcome==Outcome::Announcing&&entry.outcome==Outcome::Reply){return;}
    entry.outcome = outcome;
    entry.detail = std::move(detail);
    entry.sequence = ++sequence_;
    entry.peers = std::max(-1,peers);
  }
  void setRpcTrackerUrls(const std::vector<std::string>& urls, std::int64_t epoch) {
    // replace_trackers can retain in-flight requests for URLs in both lists.
    // Their terminal alert carries the completion time but no request epoch.
    rpcGap_ = std::ranges::any_of(urls, [&](const auto& url) {
      return std::ranges::find(rpcUrls_, url) != rpcUrls_.end();
    });
    rpcUrls_ = urls;
    clearRpcOutcomes(epoch);
  }
  void restartRpcAnnouncer(std::int64_t epoch) {
    if (std::ranges::any_of(entries_, [](const auto& row) { return row.second.rpcDispatch >= 0; })) {
      loseRpcOutcome();
    }
    clearRpcOutcomes(epoch);
  }
  void loseRpcOutcome() noexcept { rpcGap_ = !rpcUrls_.empty(); }
private:
  void clearRpcOutcomes(std::int64_t epoch) {
    rpcEpoch_ = epoch;
    for (auto& [key, entry] : entries_) {
      (void)key;
      entry.rpcDispatch = entry.rpcTerminalDispatch = entry.rpcTerminal = -1;
      entry.rpcPeers = -1;
      entry.rpcError.reset();
    }
  }
public:
  std::optional<RpcTrackerError> rpcError() const {
    if (rpcUrls_.empty()) { return RpcTrackerError{}; }
    if (rpcGap_ || overflow_) { return std::nullopt; }
    std::optional<RpcTrackerError> result;
    for (const auto& [key, entry] : entries_) {
      (void)key;
      if (entry.rpcTerminal < 0) { continue; }
      // A set of SDK route results cannot prove Java's helper selection.
      if (rpcUrls_.size() != 1 || entry.rpcTerminalDispatch < 0 || entry.rpcTerminalDispatch > entry.rpcTerminal) {
        return std::nullopt;
      }
      const auto& current = entry.rpcError;
      if (!current || (result && result->code != current->code)) { return std::nullopt; }
      if (!result) { result = current; }
      else if (result->message != current->message) { result->message.reset(); }
    }
    return result.value_or(RpcTrackerError{});
  }
  std::optional<RpcTrackerAnnounces> rpcTrackerTerminals() const {
    RpcTrackerAnnounces result;
    if (rpcUrls_.empty()) { return result; }
    if (rpcGap_ || overflow_) { return {}; }
    for (const auto& url : rpcUrls_) { result.try_emplace(url); }
    for (const auto& [key, entry] : entries_) {
      if (entry.rpcTerminal < 0) { continue; }
      if (entry.rpcTerminalDispatch < 0 || entry.rpcTerminalDispatch > entry.rpcTerminal) { return {}; }
      auto& latest = result.at(std::get<0>(key));
      if (entry.rpcTerminal < latest.completedNanos) {
        continue;
      }
      if (entry.rpcTerminal == latest.completedNanos) {
        // Equal clock values from different routes do not establish which
        // route supplied the latest terminal. Its ordering time is still known.
        latest = RpcTrackerAnnounce{.completedNanos = latest.completedNanos};
        continue;
      }
      latest = RpcTrackerAnnounce{.completedNanos = entry.rpcTerminal};
      if (entry.rpcError) {
        latest.peers = entry.rpcPeers;
        latest.succeeded = entry.rpcSucceeded;
        latest.result = entry.rpcError->message;
        const auto& endpoint = std::get<1>(key);
        latest.localAddress = endpoint.address().to_string();
        latest.localPort = endpoint.port();
        latest.protocol = std::get<2>(key);
      }
    }
    return result;
  }
  Snapshot routeSnapshot(const std::string& url,const libtorrent::tcp::endpoint& local,unsigned protocol)const {
    const auto found=entries_.find(Key{url,local,protocol});if(found==entries_.end()){return {};}
    const auto& entry=found->second;
    return {entry.outcome==Outcome::Reply?2:entry.outcome==Outcome::Announcing?1:entry.outcome==Outcome::Skipped?4:3,
      entry.outcome==Outcome::Skipped?"No matching local route; request was not sent":entry.detail,entry.peers};
  }
  Snapshot snapshot()const {
    if(overflow_){return {3,"Tracker status capacity exceeded"};}
    bool pending=false;const Entry* error=nullptr;const Entry* reply=nullptr;bool skipped=false;
    for(const auto& [key,value]:entries_) {
      (void)key;
      if(value.outcome==Outcome::Reply&&(!reply||value.sequence>reply->sequence)){reply=&value;}
      if(value.outcome==Outcome::Announcing){pending=true;}
      if(value.outcome==Outcome::Error&&(!error||value.sequence>error->sequence)){error=&value;}
      skipped|=value.outcome==Outcome::Skipped;
    }
    if(reply){return {2,{},reply->peers};}
    if(pending){return {1,{}};}
    if(error){return {3,error->detail};}
    if(skipped){return {3,"No matching local route for tracker announce; request was not sent"};}
    return {};
  }
private:
  using Key=std::tuple<std::string,libtorrent::tcp::endpoint,unsigned>;
  struct Entry {
    Outcome outcome=Outcome::Announcing; std::string detail; unsigned long long sequence=0; int peers=-1;
    std::int64_t rpcDispatch=-1, rpcTerminalDispatch=-1, rpcTerminal=-1;
    int rpcPeers = -1;
    bool rpcSucceeded = false;
    std::optional<RpcTrackerError> rpcError{};
  };
  std::map<Key,Entry> entries_;unsigned long long sequence_=0;bool overflow_=false;
  std::vector<std::string> rpcUrls_;
  std::int64_t rpcEpoch_=0;
  bool rpcGap_=false;
};
}
