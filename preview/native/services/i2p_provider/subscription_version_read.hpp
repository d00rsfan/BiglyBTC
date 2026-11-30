// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../i2p_dht/actor.hpp"
#include "subscription_peer_metadata.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace biglybtc::services::i2p::provider {

// The first association for each short ID is the version used for a new lookup.
// These hints do not establish a subscription identity or admit a download.
class SubscriptionAssociationRead final {
public:
  using Outcome = std::vector<search::SubscriptionAssociationHint>;

  explicit SubscriptionAssociationRead(dht::Actor& actor) noexcept : actor_(actor) {}
  SubscriptionAssociationRead(const SubscriptionAssociationRead&) = delete;
  SubscriptionAssociationRead& operator=(const SubscriptionAssociationRead&) = delete;
  ~SubscriptionAssociationRead() { cancel(); }

  bool start(const dht::Id&, unsigned timeoutMilliseconds);
  void advance();
  void cancel() noexcept;
  bool active() const noexcept { return operation_ != 0; }
  std::optional<Outcome> take() noexcept { return std::exchange(outcome_,{}); }

private:
  dht::Actor& actor_;
  dht::Id key_{};
  std::uint64_t operation_ = 0;
  std::optional<Outcome> outcome_;
};

// Composes one source-authorized version lookup and signed DDB metadata read.
// All calls stay on the owning Actor's QObject thread. The owner cancels when
// its signed profile selection or route changes.
class SubscriptionVersionRead final {
public:
  using Clock=std::chrono::steady_clock;
  struct Outcome {
    search::SignedSubscriptionPresence presence;
    std::string metainfo;
  };

  struct PeerRoute {
    i2cp::InitialChannel& channel;
    std::uint16_t localPort, peerPort;
    std::function<void(std::uint64_t)> retire;
  };

  explicit SubscriptionVersionRead(dht::Actor& actor) noexcept : actor_(actor) {}
  SubscriptionVersionRead(dht::Actor& actor,PeerRoute route) : actor_(actor),peerRoute_(std::move(route)) {}
  ~SubscriptionVersionRead();
  SubscriptionVersionRead(const SubscriptionVersionRead&)=delete;
  SubscriptionVersionRead& operator=(const SubscriptionVersionRead&)=delete;

  bool startFromAssociation(std::string publicKey,std::uint32_t currentVersion,
      const dht::Id& associationKey,Clock::time_point deadline);
  void advance();
  void cancel() noexcept;
  bool active()const noexcept { return operation_!=0||peer_.has_value(); }
  std::optional<Outcome> take() noexcept { return std::exchange(outcome_,{}); }

private:
  struct Candidate {
    dht::Contact reporter;
    search::SignedSubscriptionPresence presence;
  };
  struct PeerAttempt {
    Hash destination;
    Clock::time_point deadline;
    std::uint64_t lookup=0,stream=0;
    std::optional<SubscriptionPeerMetadata> metadata{};
  };
  enum class Phase { Association, Presence, TorrentContacts, Metainfo, PeerLookup, PeerExchange };

  bool beginPeerLookup();
  bool beginPeerExchange();
  bool advancePeerExchange();
  void clearPeer() noexcept;
  void complete(search::SignedSubscriptionPresence,std::string);


  bool beginLookup(const dht::Id&,std::uint8_t maximum,Phase);
  bool beginMetainfo();
  bool beginTorrentContactLookup();
  void rememberReporter(const dht::Contact&,const search::SignedSubscriptionPresence&);
  void selectReporters(const dht::Snapshot&);
  void selectTorrentReporters(const dht::Snapshot&);
  bool selectVersion(const dht::Snapshot&);

  dht::Actor& actor_;
  std::uint64_t operation_=0;
  std::uint32_t version_=0;
  Clock::time_point deadline_{};
  Clock::time_point reporterDeadline_{},ddbDeadline_{};
  std::string publicKey_;
  dht::Id key_{};
  std::vector<Candidate> reporters_;
  std::vector<Candidate> attempted_;
  std::vector<search::SignedSubscriptionPresence> signedVersions_;
  std::size_t nextReporter_=0;
  std::size_t nextTorrentLookup_=0;
  std::optional<PeerRoute> peerRoute_;
  std::vector<Hash> peerCandidates_;
  std::size_t nextPeerLookup_=0,nextPeer_=0;
  std::optional<PeerAttempt> peer_;
  Phase phase_=Phase::Presence;
  std::optional<Outcome> outcome_;
};

} // namespace biglybtc::services::i2p::provider
