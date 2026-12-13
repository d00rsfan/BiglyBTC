// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "original_torrent_identity.hpp"
#include "rpc_tracker_observation.hpp"
#include "biglybtc/shared_udp_witness.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <functional>
#include <optional>
#include <span>
#include <vector>
namespace biglybtc::engine {
inline constexpr std::size_t MaximumAzureusTorrentTargets=8192,MaximumAzureusPeerHints=256;
inline constexpr unsigned MaximumAzureusScrapePeers=8,MaximumAzureusActiveScrapes=3;
enum class AzureusPresence { None, Decentralised, Tracker };
constexpr std::chrono::milliseconds presenceDelay(AzureusPresence mode,std::uint32_t random) {
  using namespace std::chrono_literals;
  return mode==AzureusPresence::Decentralised ? 2min+std::chrono::milliseconds(random%300000)
      : 5min+std::chrono::milliseconds(random%1800000);
}
struct PresenceGeneration {
  std::optional<std::int64_t> creation{},added{};
  bool operator==(const PresenceGeneration&)const=default;
};
struct AzureusTorrentTarget {
  core::TorrentHash hash;
  storage::OriginalFullInfoHashes full;
  std::uint64_t admission=0;
  std::uint16_t tcpPort=0,udpPort=0;
  bool seeding=false,crypto=false,trackerHealthy=false;
  std::optional<std::uint32_t> swarmSize;
  std::uint32_t selection=0;
  std::shared_ptr<std::atomic<bool>> live;
  std::uint64_t scrapeSequence=0;
  bool subscriptionSeed=false;
  bool scrapeOnly=false;
  AzureusPresence presence=AzureusPresence::None;
  std::chrono::steady_clock::time_point presenceDue{};
  PresenceGeneration generation{};
  bool operator==(const AzureusTorrentTarget&)const=default;
};
struct AzureusPeer {
  core::SharedUdpEndpoint tcp;
  std::uint16_t udpPort=0;
  bool crypto=false,seeding=false;
  bool operator==(const AzureusPeer&)const=default;
};
enum class PresenceDecision { Denied, Allowed, Suppressed, Published, Capped };
enum class PresenceOperation { Lookup, Claim, Publish };
struct AzureusSavedScrape {
  AzureusPresence presence;
  bool createdHere=false,newlyCreated=false;
  PresenceGeneration generation{};
  core::TorrentHash hash;
  storage::OriginalFullInfoHashes full;
};
struct AzureusPeerBatch {
  core::TorrentHash hash;std::uint64_t admission=0;
  std::shared_ptr<std::atomic<bool>> live;
  std::vector<AzureusPeer> peers;
  std::optional<RpcAzureusDht> lookup{};
};
struct SwarmMergeSearchTarget {
  core::TorrentHash hash;
  std::int64_t fileSize=0;
  std::string fileName;
  std::shared_ptr<const std::atomic<bool>> live;
};
struct AzureusTorrentObservation {
  std::uint64_t lookups=0,publications=0,withdrawals=0,discoveredPeers=0,deliveredPeers=0,contactSaves=0;
  std::size_t eligible=0,pending=0,readyNetworks=0;
  bool closed=false;std::string state;
  bool operator==(const AzureusTorrentObservation&)const=default;
};
std::string encodeAzureusPeer(std::uint16_t tcpPort,std::uint16_t udpPort,std::uint16_t dhtPort,bool crypto);
std::optional<AzureusPeer> decodeAzureusPeer(std::string_view,std::uint8_t flags,
    core::SharedUdpEndpoint originator,bool ownedLoopback=false);
// Serialized profile-worker-only memo. Every check samples named file identities;
// only unchanged documents are reused. No payload, network or completion grant.
class AzureusTorrentSources final {
public:
  static std::expected<std::unique_ptr<AzureusTorrentSources>,storage::Error> create(const storage::ProfileLease&);
  ~AzureusTorrentSources();
  std::expected<bool,storage::Error> check(const AzureusTorrentTarget&,bool withdrawing=false);
  std::expected<PresenceDecision,storage::Error> checkPresence(
      const AzureusTorrentTarget&,PresenceOperation,
      const std::function<std::expected<void,storage::Error>()>& reserveVersion={});
  bool permitsHistory(const core::TorrentHash&,const storage::OriginalFullInfoHashes&,
      const PresenceGeneration&);
  std::expected<bool,storage::Error> checkPeerDelivery(const AzureusTorrentTarget&);
  std::expected<std::vector<AzureusSavedScrape>,storage::Error> savedScrapes();
  std::size_t parses()const noexcept;
private:
  std::expected<bool,storage::Error> checkCurrent(const AzureusTorrentTarget&, bool withdrawing, bool deliveringPeers);
  struct Impl;explicit AzureusTorrentSources(std::unique_ptr<Impl>);
  std::unique_ptr<Impl> impl_;
};
}
