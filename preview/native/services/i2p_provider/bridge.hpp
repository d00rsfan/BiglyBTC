// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "profile_source.hpp"
#include "../i2cp_channel/channel.hpp"
#include "../i2p_dht/actor.hpp"
#include "subscription_version_read.hpp"
#include <QObject>
#include <chrono>
#include <memory>
#include <functional>

namespace biglybtc::app {class OwnedMixedI2pService;}
namespace biglybtc::services::i2p::provider {
class OwnedTorrent;
class PendingMagnetSource;
class ContactExchange;
// Explicit optional private SAM-shaped endpoint, never a system SAM service.
// All calls/destruction are on the same QObject thread as InitialChannel.
class Bridge final:public QObject {
  Q_OBJECT
public:
  struct Ports {std::uint16_t peer=6881,localPeer=6881;};
  enum class Phase {Idle,Preparing,Ready,Withdrawn};
  struct Observation {Phase phase=Phase::Idle;std::uint64_t generation=0,admission=0;Hash publicIdentity{};std::uint16_t port=0;std::size_t sockets=0,streams=0,knownPeers=0;std::uint64_t rejectedClients=0;};
  Bridge(std::shared_ptr<ProfileSource>,i2cp::InitialChannel&,QObject* parent=nullptr);
  ~Bridge()override;
  bool begin(Ports,std::uint64_t admission);
  void close(); // Sockets/stream authority withdrawn before external I/O join.
  const char* failureReason()const noexcept; // Fixed public reason, no command/key bytes.
  void joinSource(); // Lifetime caller only, after close; may wait for OS I/O.
  Observation observation()const noexcept; // No capability/key/private config.
signals:
  void changed(); // Queued, coalesced, deletion/restart safe.
private:
  static constexpr std::size_t MaximumDiscoveryJobs = 32;
  friend class OwnedTorrent;
  friend class OwnedProfile;
  // Trusted owned tag-source transaction only. Stop on Qt,join on Host I/O,
  // restart on Qt after the full current source/SDK batch is published.
  bool pauseSourceValidation();
  bool resumeSourceValidation();
  friend class biglybtc::app::OwnedMixedI2pService;
  struct Impl;std::unique_ptr<Impl> impl_;
  // Private ephemeral capability is transferred only into the exact measured
  // provider hook. Not exposed by a public config/read/observation interface.
  bool beginDiscovery(const dht::Actor::Options&,std::shared_ptr<ContactExchange> ={},
      const i2cp::InitialChannel::Options* publicationRouter=nullptr,dht::AzureusBridgeRelay={},
      std::optional<dht::Actor::Options> mixedPublication={});
  bool discover(std::shared_ptr<ProfileSource>,const core::TorrentHash&,const dht::Id&,
      std::uint64_t admission,bool seeding,std::function<bool(const Hash&,std::uint64_t)>);
  bool discover(std::shared_ptr<PendingMagnetSource>,const core::TorrentHash&,const dht::Id&,
      std::uint64_t admission,bool seeding,std::function<bool(const Hash&,std::uint64_t)>);
  bool discoverSubscription(std::shared_ptr<SubscriptionSource>,std::uint64_t admission,bool servePayload,
      std::function<bool(const Hash&,std::uint64_t)>);
  bool discoverSubscriptionUpgrade(std::shared_ptr<SubscriptionSource>,const core::TorrentHash&,
      std::uint64_t admission,std::function<bool(const Hash&,std::uint64_t)>);
  bool discoverSubscriptionFromAssociation(std::uint64_t request,const search::DiscoveredSubscriptionPublication&,
      const core::TorrentHash&,std::uint64_t admission,std::function<bool(const Hash&,std::uint64_t)>);
  bool subscriptionAssociationCurrent(std::uint64_t request,const search::DiscoveredSubscriptionPublication&) const;
  bool subscriptionDiscoveryWindowElapsed(std::uint64_t admission,
      std::chrono::steady_clock::time_point now) const;
  std::optional<search::I2pSubscriptionUpgrade> takeSubscriptionUpgrade();
  using AssociationHints = SubscriptionAssociationRead::Outcome;
  std::optional<std::uint64_t> findSubscriptionAssociations(const core::TorrentHash&,std::uint64_t admission);
  std::optional<std::uint64_t> findStoppedSubscriptionAssociations(std::shared_ptr<StoppedSubscriptionTarget>);
  std::expected<std::optional<AssociationHints>,storage::Error> takeSubscriptionAssociations(std::uint64_t request);
  void cancelSubscriptionAssociations(std::uint64_t request);
  void cancelDiscovery(std::uint64_t admission);
  bool installProvider(std::function<bool(void*)>);
  bool installMixedProvider(std::function<bool(void*)>);
  bool event(QEvent*)override;
};
}
