#include "manual_tag_store.hpp"
#include "profile_backup.hpp"
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "owner.hpp"
#include "profile_settings_update.hpp"
#include "coexist_queue.hpp"
#include "pending_magnet_source.hpp"
#include "subscription_seed_runtime.hpp"
#include "subscription_seed_values.hpp"
#include "../i2p_dht/actor.hpp"
#include "biglybtc/queue_policy.hpp"
#include "biglybtc/tag_runtime_registry.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace biglybtc::engine {class ProfileTagRates;}
namespace biglybtc::services::i2p::provider {
// One original pure identity, I2CP connection, Streaming manager, bridge and
// measured provider session. Each member has its own storage/counter lifetime.
class OwnedProfile final:public QObject {
public:
  using Phase=OwnedTorrent::Phase;
  using Options=OwnedTorrent::Options;
  struct Rates {int download=0,upload=0,seedingUpload=0;bool seedingOnly=false;};
  struct Observation {
    core::TorrentHash hash;
    OwnedTorrent::Observation torrent;
    std::optional<std::int64_t> cumulativeReceived{},cumulativeSent{};
    std::shared_ptr<const core::SavedDownload> backupBaseline{};
    std::optional<std::int64_t> lastActiveTagMillis{};
    std::optional<std::array<core::tags::runtime::Membership, 15>> downloadTagMembers{};
    bool queued=false,selectedComplete=false;
    bool completionPositionUnavailable=false;
    int downloadLimit=0,uploadLimit=0;
    int globalDownloadLimit=0,globalUploadLimit=0;
    std::uint32_t loopbackPeerClasses=0;
    std::uint32_t queueUnavailable=0;
  };
  using Retained=engine::RetainedPayloads;
  class Prepared final {
  public:
    ~Prepared();
  private:
    friend class OwnedProfile;
    struct Impl;explicit Prepared(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
  };
  class QueueState final {
  public:
    ~QueueState();
  private:
    friend class OwnedProfile;
    struct Impl;explicit QueueState(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
  };
  // SDK construction precedes payload preparation and requires no outer
  // source gate. Optional expected configuration only narrows the accepted
  // source;it is rechecked under the gate immediately before storage work.
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> prepare(
      const storage::ProfileLease&,const core::TorrentHash&,const Retained& external={},
      const storage::TagManagerStartupMode* startup=nullptr,
      std::optional<std::string_view> expectedConfiguration=std::nullopt);
  // Explicit common tag owner,used synchronously on the I/O worker only.
  // The controller reference is never retained or invoked by the socket turn.
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> prepareWithTagRates(
      const storage::ProfileLease&,const core::TorrentHash&,engine::ProfileTagRates&,
      const Retained& external={},const storage::TagManagerStartupMode* startup=nullptr,
      std::optional<std::string_view> expectedConfiguration=std::nullopt);
  // Pending-first pure bootstrap uses the SAME key1 session and disk sandbox.
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> preparePendingWithTagRates(
      const storage::ProfileLease&,const engine::PendingMagnet&,engine::ProfileTagRates&,
      const storage::TagManagerStartupMode* startup=nullptr,std::optional<std::string_view> expectedConfiguration={});
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> preparePending(
      const storage::ProfileLease&,const engine::PendingMagnet&,
      const storage::TagManagerStartupMode* startup=nullptr,
      std::optional<std::string_view> expectedConfiguration=std::nullopt);
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> prepareSubscription(
      const storage::ProfileLease&,const core::TorrentHash&,engine::HeldSubscriptionSeedResolver,
      const storage::TagManagerStartupMode* startup=nullptr,
      std::optional<std::string_view> expectedConfiguration=std::nullopt);
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> prepareStoppedSubscriptionDiscovery(
      const storage::ProfileLease&,const core::TorrentHash&,const storage::TagManagerStartupMode*,std::string_view expectedConfiguration);
  std::expected<std::shared_ptr<StoppedSubscriptionTarget>,storage::Error> prepareStoppedSubscriptionTarget(const core::TorrentHash&);
  std::expected<std::uint64_t,storage::Error> findStoppedSubscriptionAssociations(std::shared_ptr<StoppedSubscriptionTarget>);
  class PreparedSubscription final {
  public:
    ~PreparedSubscription();
  private:
    friend class OwnedProfile;
    struct Impl;
    explicit PreparedSubscription(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
  };
  std::expected<std::unique_ptr<PreparedSubscription>,storage::Error> prepareSubscriptionSeed(
      const core::TorrentHash&,engine::HeldSubscriptionSeedResolver); // Host I/O.
  std::expected<void,storage::Error> addSubscriptionSeed(std::unique_ptr<PreparedSubscription>); // Owner Qt.
  std::vector<core::TorrentHash> retainSubscriptionSeeds(std::span<const core::TorrentHash>,
      std::optional<std::chrono::steady_clock::time_point> rotateAt = {}); // Owner Qt.
  bool subscriptionSeedLoaded(const core::TorrentHash&) const;
  std::optional<search::I2pSubscriptionUpgrade> takeSubscriptionUpgrade(); // Owner Qt, current source only.
  std::expected<void,storage::Error> downloadSubscriptionUpgrade(
      const std::array<char,20>& previous,std::uint32_t version); // Confirmed offer, owner Qt.
  std::optional<std::expected<std::string,storage::Error>> takeSubscriptionUpgradePayload();
  std::expected<std::uint64_t,storage::Error> findSubscriptionAssociations(const core::TorrentHash&);
  std::expected<std::optional<std::vector<search::SubscriptionAssociationHint>>,storage::Error>
      takeSubscriptionAssociations(std::uint64_t request);
  void cancelSubscriptionAssociations(std::uint64_t request);
  std::expected<void,storage::Error> downloadDiscoveredSubscription(std::uint64_t request,
      const search::DiscoveredSubscriptionPublication&,std::string metainfo);
  std::optional<std::expected<std::string,storage::Error>> takeDiscoveredSubscriptionPayload(std::uint64_t request);
  bool subscriptionSeedSlotAvailable(std::chrono::steady_clock::time_point now) const; // Owner Qt, passive SDK observation.
  class TagSourceUpdate final {
  public:~TagSourceUpdate();
  private:friend class OwnedProfile;struct Impl;
    explicit TagSourceUpdate(std::unique_ptr<Impl>);std::unique_ptr<Impl> impl_;
  };
  // One synchronous service-owned transaction. No controller reference is kept.
  enum class TagSourceUse {Unbound,Attached};
  std::expected<TagSourceUse,storage::Error> preflightTagSourceUpdate(engine::ProfileTagRates&); // Host I/O,unlocked.
  std::expected<std::unique_ptr<TagSourceUpdate>,storage::Error> beginTagSourceUpdate(); // Private Qt.
  std::expected<void,storage::Error> joinTagSourceUpdate(TagSourceUpdate&); // Host I/O,no FS gate.
  std::expected<storage::ManualTagCommit,storage::Error> applyRateOnlyMembership(TagSourceUpdate&,
      engine::ProfileTagRates&,storage::ManualTagStore&,const storage::ManualTagSnapshot&,
      const core::TorrentHash&,std::span<const storage::ManualTagMembershipEdit>,
      const std::function<std::expected<void,storage::Error>(const storage::ProfileSourceAccess&)>&,
      std::stop_token={},std::optional<std::pair<std::uint64_t,std::uint64_t>> expectedOwner={});
  std::expected<void,storage::Error> prepareTagSourceUpdate(TagSourceUpdate&,engine::ProfileTagRates&); // Host I/O,after CAS.
  bool finishTagSourceUpdate(std::unique_ptr<TagSourceUpdate>); // Private Qt;false closes.
  struct MagnetObservation {
    core::TorrentHash hash;std::uint64_t admission=0,generation=0;
    bool retained=false,metadataReady=false,cancelled=false,retiring=false;
    std::optional<storage::Error> failure;
  };
  class PreparedMagnet final {
  public:~PreparedMagnet();
  private:friend class OwnedProfile;struct Impl;explicit PreparedMagnet(std::unique_ptr<Impl>);std::unique_ptr<Impl> impl_;
  };
  std::expected<std::unique_ptr<PreparedMagnet>,storage::Error> prepareMagnetWithTagRates(
      const engine::PendingMagnet&,engine::ProfileTagRates&);
  std::expected<std::unique_ptr<PreparedMagnet>,storage::Error> prepareMagnet(const engine::PendingMagnet&); // Worker IO.
  bool configureContactExchange(std::shared_ptr<ContactExchange>); // Qt, before begin; owning mailbox only.
  bool configureDiscovery(const dht::Actor::Options&,std::optional<dht::Actor::Options> mixedPublication={});
  std::expected<void,storage::Error> startMagnet(std::unique_ptr<PreparedMagnet>); // Qt, no IO.
  bool cancelMagnet(const core::TorrentHash&,std::chrono::steady_clock::time_point); // Qt.
  std::vector<MagnetObservation> magnetObservations(); // Qt.
  // Actual complete metainfo only after matching removal, weak expiry and an
  // executor/alert fence. The worker imports via publishPendingMagnet afterward.
  std::expected<std::string,storage::Error> takeCompletedMetadata(const core::TorrentHash&); // Qt.
  std::expected<void,storage::Error> releaseMagnet(const core::TorrentHash&); // Worker IO, after retirement.
  std::expected<void,storage::Error> publishPendingMagnet(const core::TorrentHash&,
      const std::function<std::expected<void,storage::Error>()>&);
  ~OwnedProfile()override;
  // External Host worker only: filesystem/key/source preparation/publication.
  std::expected<std::unique_ptr<Prepared>,storage::Error> prepareTorrent(
      const core::TorrentHash&,const Retained&);
  std::expected<std::unique_ptr<Prepared>,storage::Error> prepareTorrentWithTagRates(
      const core::TorrentHash&,const Retained&,engine::ProfileTagRates&,
      std::optional<std::string_view> expectedConfiguration=std::nullopt);
  // Original construction IO worker only; FS-only, no Qt/SDK dispatch.
  // The Host serializes member insertion/removal; only retained state changes.
  std::expected<bool,storage::Error> rebaseCategory(const storage::ProfileLease&,const core::TorrentHash&);
  std::expected<void,storage::Error> checkpoint(const core::TorrentHash&);
  std::expected<void,storage::Error> publish(const core::TorrentHash&,
      const std::function<std::expected<void,storage::Error>()>&);
  std::expected<void,storage::Error> publishPositions(
      const std::function<std::expected<void,storage::Error>()>&);
  std::expected<void,storage::Error> publishSettings(ProfileSettingsUpdate,
      const std::function<std::expected<void,storage::Error>()>&);
  std::expected<std::unique_ptr<QueueState>,storage::Error> readQueueState();
  // Host-worker read/validation only; gate released before the Qt/SDK turn.
  std::expected<std::uint64_t,storage::Error> validateExternalQueueSource();
  // Same QObject thread only; no filesystem calls or caller callbacks.
  bool begin(const Options&,core::QueuePolicy,Rates);
  Retained retained()const;
  bool configureExternalQueue(bool);
  std::expected<bool,storage::Error> pauseForProfileBackup();
  void resumeAfterProfileBackup() noexcept;
  class BackupCapture final {
  public:
    ~BackupCapture();
  private:
    friend class OwnedProfile;
    struct Impl;
    explicit BackupCapture(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
  };
  // The Qt owner requests and confirms the SDK cache flush. The profile
  // worker samples the corresponding saved state using the same member.
  std::unique_ptr<BackupCapture> beginProfileBackupCapture(); // Owner Qt.
  bool settleProfileBackupCapture(BackupCapture&,bool cancelled); // Owner Qt.
  std::vector<storage::ProfileBackupTransferStatistics> readProfileBackupCapture(
      const BackupCapture&,std::stop_token); // Host I/O.
  std::expected<engine::ExternalQueueSnapshot,storage::Error> externalQueueSnapshot();
  bool externalQueueCurrent(std::uint64_t,std::span<const engine::ExternalQueueDecision>)const;
  std::expected<bool,storage::Error> applyExternalQueue(std::uint64_t,
      std::span<const engine::ExternalQueueDecision>,std::uint32_t,core::QueueAction,
      std::optional<std::uint64_t> validatedSource={});
  std::expected<void,storage::Error> applyExternalQueuePositions(
      std::span<const std::pair<engine::QueueBinding,std::uint32_t>>);
  std::expected<void,storage::Error> applyExternalRateLimits(const core::SessionRateLimits&);
  std::optional<core::SessionRateLimits> liveRateLimits() const;
  bool applyQueueState(std::unique_ptr<QueueState>);
  std::vector<core::TorrentHash> completedForceStarts()const;
  void acknowledgeCompletion(const core::TorrentHash&);
  std::expected<void,storage::Error> add(std::unique_ptr<Prepared>);
  bool retire(const core::TorrentHash&,std::chrono::steady_clock::time_point);
  OwnedTorrent::RetirementObservation retirement(const core::TorrentHash&);
  std::expected<void,storage::Error> release(const core::TorrentHash&);
  std::vector<Observation> observations();
  // Explicit passive query on the owner thread only; no polling/IO/effect permit.
  std::vector<std::array<std::uint8_t,20>> peerIds(const core::TorrentHash&)const;
  // Connected BitTorrent peers of one current private admission. No addresses
  // or peer identifiers cross the owner boundary.
  std::optional<std::size_t> peerSetCount(const core::TorrentHash&,
      std::uint64_t admission,std::uint64_t generation)const;
  Phase phase()const noexcept;
  std::uint64_t generation() const noexcept;
  bool sourceCurrent()const noexcept;
  void revokeSource()noexcept; // Atomic source revocation; no Qt or SDK wait.
  void close();
  void join(); // External lifetime only, after close.
private:
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> prepareSession(
      const storage::ProfileLease&,const storage::TagManagerStartupMode*,std::shared_ptr<void> runtimePin);
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> preparePendingImpl(
      const storage::ProfileLease&,const engine::PendingMagnet&,const storage::TagManagerStartupMode*,
      std::optional<std::string_view>,engine::ProfileTagRates*);
  static std::expected<std::unique_ptr<OwnedProfile>,storage::Error> prepareImpl(
      const storage::ProfileLease&,const core::TorrentHash&,const Retained&,
      const storage::TagManagerStartupMode*,std::optional<std::string_view>,engine::ProfileTagRates*);
  struct Impl;explicit OwnedProfile(std::unique_ptr<Impl>);
  std::unique_ptr<Impl> impl_;
  bool event(QEvent*)override;
};
}
