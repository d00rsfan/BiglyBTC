// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "profile.hpp"
#include "profile_backup.hpp"
#include "manual_tag_store.hpp"
#include "../engine/coexist_queue.hpp"
#include "../engine/subscription_seed_runtime.hpp"
#include "../services/i2p_provider/profile_settings_update.hpp"
#include "subscription_seed_values.hpp"
#include "library_commands.hpp"
#include "biglybtc/library.hpp"
#include "biglybtc/download_action.hpp"
#include "biglybtc/tag_runtime_registry.hpp"
#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace biglybtc::storage {class TagManagerStartupMode;}
namespace biglybtc::engine {struct PendingMagnet;struct PendingMagnetStatus;class ProfileTagRates;}
namespace biglybtc::app {
struct I2pDiscoverySeed {
  std::array<std::uint8_t,20> nodeId{};
  std::array<std::uint8_t,32> destinationHash{};
  std::uint16_t queryPort=0;std::vector<std::uint8_t> destination;
};
struct I2pDiscoveryOptions {
  std::array<std::uint8_t,20> nodeId{};std::uint16_t queryPort=0;
  std::vector<I2pDiscoverySeed> seeds;
  // Explicit node policy request; actual source-held grants remain mandatory.
  bool inbound=false,inboundSleeping=false,inboundSuspended=false,routingMaintenance=false;
};
struct I2pServiceOptions {
  std::uint16_t routerPort=7654;
  std::vector<std::pair<std::string,std::string>> sessionOptions;
  std::uint16_t peerPort=6881;
  // Coexistence is an explicit Host mode, not new network/source authority.
  // It requires the union controller before the first possible admission.
  bool publicCoexistence=false,externalQueue=false;
  std::optional<I2pDiscoveryOptions> discovery; // Explicit routing hints; no peer/source authority.
};
// All calls and destruction belong to the external Host worker that called
// start(). Blocking Qt/provider observations and joins must never run on GUI.
class OwnedI2pService final {
public:
  enum class Phase {Prepared,Starting,Active,Withdrawn,Retiring};
  struct Observation {
    Phase phase=Phase::Prepared;
    std::array<std::uint8_t,32> publicIdentity{};
    std::uint64_t admission=0,generation=0;
    std::int64_t verifiedBytes=0,payloadDownloaded=-1,payloadUploaded=-1;
    int downloadRate=0,uploadRate=0,peers=0,seeds=0;
    std::optional<std::int64_t> cumulativeReceived{},cumulativeSent{};
    std::shared_ptr<const core::SavedDownload> backupBaseline{};
    std::optional<std::int64_t> lastActiveTagMillis{};
    std::optional<std::array<core::tags::runtime::Membership, 15>> downloadTagMembers{};
    bool checked=false,seeding=false,current=false,joined=false,queued=false,selectedComplete=false;
    bool completionPositionUnavailable=false;
    int downloadLimit=0,uploadLimit=0;
    int globalDownloadLimit=0,globalUploadLimit=0;
    std::uint32_t loopbackPeerClasses=0;
    std::uint32_t queueUnavailable=0;
    std::uint64_t trackerAnnounces=0,trackerReplies=0,trackerErrors=0;
    std::string failure;
  };
  static bool available()noexcept;
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> start(
      const storage::ProfileLease&,const core::TorrentHash&,I2pServiceOptions={},
      const engine::RetainedPayloads& external={},
      const storage::TagManagerStartupMode* startup=nullptr);
  // Explicit common-controller preparation on the calling Host worker. The
  // controller reference is consumed synchronously and is never retained.
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startWithTagRates(
      const storage::ProfileLease&,const core::TorrentHash&,engine::ProfileTagRates&,
      I2pServiceOptions={},const engine::RetainedPayloads& external={},
      const storage::TagManagerStartupMode* startup=nullptr);
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startPendingWithTagRates(
      const storage::ProfileLease&,const engine::PendingMagnet&,engine::ProfileTagRates&,I2pServiceOptions={},
      const storage::TagManagerStartupMode* startup=nullptr);
  std::expected<storage::ManualTagCommit,storage::Error> changeRateMembership(engine::ProfileTagRates&,
      storage::ManualTagStore&,const storage::ManualTagSnapshot&,const core::TorrentHash&,
      std::span<const storage::ManualTagMembershipEdit>,
      const std::function<std::expected<void,storage::Error>(const storage::ProfileSourceAccess&)>& validate={},
      std::stop_token={},std::optional<std::pair<std::uint64_t,std::uint64_t>> expectedOwner={});
  std::expected<void,storage::Error> addMagnetWithTagRates(const engine::PendingMagnet&,engine::ProfileTagRates&);
  std::expected<void,storage::Error> commandWithTagRates(const core::TorrentHash&,core::DownloadAction,
      engine::ProfileTagRates&,const engine::RetainedPayloads& external={});
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startPending(
      const storage::ProfileLease&,const engine::PendingMagnet&,I2pServiceOptions={},
      const storage::TagManagerStartupMode* startup=nullptr);
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startSubscription(
      const storage::ProfileLease&,const core::TorrentHash&,engine::HeldSubscriptionSeedResolver,I2pServiceOptions,
      const storage::TagManagerStartupMode* startup);
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startStoppedSubscriptionDiscovery(
      const storage::ProfileLease&,const core::TorrentHash&,I2pServiceOptions,const storage::TagManagerStartupMode*);
  std::expected<std::uint64_t,storage::Error> findStoppedSubscriptionAssociations(const core::TorrentHash&);
  void updateSubscriptionSeeds(std::span<const core::TorrentHash>,const engine::HeldSubscriptionSeedResolver&);
  std::optional<search::I2pSubscriptionUpgrade> takeSubscriptionUpgrade();
  std::expected<void,storage::Error> downloadSubscriptionUpgrade(const std::array<char,20>& previous,std::uint32_t version);
  std::optional<std::expected<std::string,storage::Error>> takeSubscriptionUpgradePayload();
  std::expected<std::uint64_t,storage::Error> findSubscriptionAssociations(const core::TorrentHash&);
  std::expected<std::optional<std::vector<search::SubscriptionAssociationHint>>,storage::Error>
      takeSubscriptionAssociations(std::uint64_t request);
  void cancelSubscriptionAssociations(std::uint64_t request);
  std::expected<void,storage::Error> downloadDiscoveredSubscription(std::uint64_t request,
      const search::DiscoveredSubscriptionPublication&,std::string metainfo);
  std::optional<std::expected<std::string,storage::Error>> takeDiscoveredSubscriptionPayload(std::uint64_t request);
  std::expected<void,storage::Error> addMagnet(const engine::PendingMagnet&);
  std::expected<void,storage::Error> cancelMagnet(const core::TorrentHash&);
  std::vector<engine::PendingMagnetStatus> pendingMagnets()const;
  std::expected<std::string,storage::Error> takeCompletedMetadata(const core::TorrentHash&);
  std::expected<void,storage::Error> releaseMagnet(const core::TorrentHash&);
  std::expected<void,storage::Error> publishPendingMagnet(const core::TorrentHash&,
      const std::function<std::expected<void,storage::Error>()>&);
  ~OwnedI2pService();
  OwnedI2pService(const OwnedI2pService&)=delete;
  OwnedI2pService& operator=(const OwnedI2pService&)=delete;
  struct TorrentObservation {core::TorrentHash hash;Observation value;};
  Observation observation()const;
  std::vector<TorrentObservation> observations()const;
  // Optional passive peer view, at most4 real handshake IDs; caller worker only.
  std::vector<std::array<std::uint8_t,20>> peerIds(const core::TorrentHash&)const;
  // Connected BitTorrent peers of one current private admission. No addresses
  // or peer identifiers cross the owner boundary.
  std::optional<std::size_t> peerSetCount(const core::TorrentHash&,
      std::uint64_t admission,std::uint64_t generation)const;
  std::expected<void,storage::Error> add(const core::TorrentHash&,const engine::RetainedPayloads& external={});
  std::expected<void,storage::Error> addWithTagRates(const core::TorrentHash&,
      engine::ProfileTagRates&,const engine::RetainedPayloads& external={});
  // Original Host I/O worker only. Quiesce both private source readers,run
  // one real source/CAS callback,apply SDK effects and publish the full batch.
  // Controller reference is used synchronously;ordinary writers remain strict.
  std::expected<void,storage::Error> updateTagSource(engine::ProfileTagRates&,
      const std::function<std::expected<void,storage::Error>()>&);
  std::expected<void,storage::Error> stop(const core::TorrentHash&);
  std::expected<void,storage::Error> command(const core::TorrentHash&,core::DownloadAction,const engine::RetainedPayloads& external={});
  std::expected<void,storage::Error> move(const core::TorrentHash&,core::DownloadAction,
      std::span<const storage::LibraryCompletionPool>);
  // Internal Host worker publication; no UI/user observer may be called here.
  std::expected<void,storage::Error> publish(const core::TorrentHash&,
      const std::function<std::expected<void,storage::Error>()>&);
  // Host worker FS-only. May run inside publish()'s held source/mutex turn;
  // does not reenter that mutex, dispatch Qt, touch SDK or confer a new grant.
  std::expected<bool,storage::Error> rebaseCategory(const storage::ProfileLease&,const core::TorrentHash&);
  std::expected<void,storage::Error> publishPositions(const engine::SourceMutation&);
  std::expected<void,storage::Error> publishSettings(services::i2p::provider::ProfileSettingsUpdate,
      const std::function<std::expected<void,storage::Error>()>&);
  std::expected<void,storage::Error> configureExternalQueue(bool);
  std::expected<bool,storage::Error> pauseForProfileBackup();
  void resumeAfterProfileBackup() noexcept;
  std::vector<storage::ProfileBackupTransferStatistics> captureProfileBackupProgress(std::stop_token);
  std::expected<engine::ExternalQueueSnapshot,storage::Error> externalQueueSnapshot();
  std::expected<bool,storage::Error> applyExternalQueue(std::uint64_t,
      std::span<const engine::ExternalQueueDecision>,std::uint32_t,core::QueueAction);
  std::expected<void,storage::Error> applyExternalQueuePositions(
      std::span<const std::pair<engine::QueueBinding,std::uint32_t>>);
  std::expected<void,storage::Error> applyExternalRateLimits(const core::SessionRateLimits&);
  std::optional<core::SessionRateLimits> liveRateLimits() const;
  engine::RetainedPayloads retainedPayloads()const;
  // Five-second actual retirement, external join, then exact saved checkpoint.
  // Failure retains recheck state; callers must not change saved intent.
  // Provider/source joins and checkpoint IO may block on this Host worker.
  bool sourceCurrent()const noexcept; // No Qt/SDK/I/O.
  void revoke()noexcept; // Atomic source-only withdrawal; no Qt/SDK dispatch.
  std::optional<storage::Error> contactCacheDiagnostic()const; // Existing external Host worker only.
  std::expected<void,storage::Error> close();
  // Explicit terminal drain: no member checkpoint or final contact-cache save.
  // Actual Qt/SourcePermit/SDK joins still precede storage/lease destruction.
  std::expected<void,storage::Error> closeWithoutCheckpoint();
  bool joined()const noexcept; // Actual terminal lifetime fact; Host worker only.
private:
  template<class Prepare>
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startPrepared(
      const storage::ProfileLease&,I2pServiceOptions,Prepare&&,bool needsDiscovery=false,
      const engine::PendingMagnet* firstIntent=nullptr);
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startPendingImpl(
      const storage::ProfileLease&,const engine::PendingMagnet&,I2pServiceOptions,
      const storage::TagManagerStartupMode*,engine::ProfileTagRates*);
  std::expected<void,storage::Error> addMagnetImpl(const engine::PendingMagnet&,engine::ProfileTagRates*);
  std::expected<void,storage::Error> commandImpl(const core::TorrentHash&,core::DownloadAction,
      const engine::RetainedPayloads&,engine::ProfileTagRates*);
  static std::expected<std::unique_ptr<OwnedI2pService>,storage::Error> startImpl(
      const storage::ProfileLease&,const core::TorrentHash&,I2pServiceOptions,
      const engine::RetainedPayloads&,const storage::TagManagerStartupMode*,engine::ProfileTagRates*);
  std::expected<void,storage::Error> addImpl(const core::TorrentHash&,
      const engine::RetainedPayloads&,engine::ProfileTagRates*);
  struct Impl;explicit OwnedI2pService(std::unique_ptr<Impl>);
  std::unique_ptr<Impl> impl_;
};
}
