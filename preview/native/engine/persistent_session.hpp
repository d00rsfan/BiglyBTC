#pragma once
#include "biglybtc/tracker_statistics.hpp"
#include "biglybtc/download_action.hpp"

#include "local_session.hpp"
#include "chat_transport_factory.hpp"
#include "managed_download.hpp"
#include "peer_snapshot.hpp"
#include <biglybtc/peer_set_predicate.hpp>
#include "torrent_inspection.hpp"
#include "file_merge_status.hpp"
#include "durable_completion_receipt.hpp"
#include "history_reconstruction_receipt.hpp"
#include "magnet_intake.hpp"
#include "coexist_queue.hpp"
#include "original_torrent_identity.hpp"
#include "live_settings.hpp"
#include "tag_manager_startup.hpp"
#include "prepared_tag_rate_source.hpp"
#include "mainline_scrape_estimate.hpp"
#include "azureus_torrent.hpp"
#include "subscription_seed_runtime.hpp"
#include "biglybtc/runtime_metrics.hpp"
#include "biglybtc/peer_payload_ledger.hpp"
#include "biglybtc/effective_rate_limits.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace biglybtc::storage {struct IntakeHistoryOutcome;class TorrentIntakeMetadata;struct ProfileBackupTransferStatistics;}
namespace biglybtc::search {class DiscoveredSubscriptionPublication;}

namespace biglybtc::engine {
class ProfileTagRates;

struct AccountingIdentity {
  std::uint64_t applicationRun = 0;
  std::uint64_t profileSession = 0;
  std::uint64_t engineEpoch = 0;
  bool operator==(const AccountingIdentity&) const = default;
};
// Passive endpoint subset from one current owned admission. No bitfields are
// retained and no negative peer-set census/limiter authority is supplied.
struct PeerSetEndpoints {
 AccountingIdentity identity;
 core::TorrentHash hash;
 std::uint64_t admission=0;
 std::vector<core::tags::peer_sets::Endpoint> endpoints;
};
// A settled observation of every ordinary retained Public admission in this
// SDK session. Peer handles remain distinct across different downloads.
struct PeerSetCensus {
  AccountingIdentity identity;
  std::vector<PeerSetEndpoints> torrents;
};
enum class AccountingState { Starting, Idle, Active, Retiring, Closing, Closed, Uncertified };
enum class AccountingError {
  InvalidIdentity, WrongThread, ActiveOperation, Closing, Deadline,
  CounterMapping, CounterResponseLost, CounterInvalid, CounterRegression,
  StorageFenceLost, OwnerResetRequired, Memory, Engine, DependencyUnqualified
};
struct ApplicationPeerObservation {
  AccountingIdentity identity;
  std::uint64_t sequence = 0;
  AccountingState state = AccountingState::Starting;
  // All measurements from the SAME persistent LT session. No operation sums.
  std::optional<core::EngineStatistics> observed;
  // Actual owner lifetime, separate from EngineStatistics first-observation time.
  std::int64_t ownerElapsedNanoseconds = 0;
  core::SessionRateLimits rateLimits{};
};

using ApplicationObservationSink = std::function<void(ApplicationPeerObservation)>;

// Passive last actual listener error. Numeric fields retain provider enum/error
// values; no endpoint, remote text or authority is exposed by this witness.
struct ListenerFailureObservation {
  std::uint64_t sequence=0;
  int socketType=-1,operation=-1,errorCode=0;
  bool handledAsMixedAccept=false;
};

struct NetworkPolicy;
struct PendingMagnet;
class PendingMetadataSource;
// Last authenticated regular library response. This owns values only and
// supplies no new admission, scheduler/peer permission or synthetic queue epoch.
struct LibraryTrackerResponse {
  core::TorrentHash hash;
  core::QueueOriginalScrapeResponse response;
  std::int64_t observedWallMillis=0;
  std::uint64_t admission=0; // Zero is saved-only; nonzero requires this exact live owner.
  bool completePrivateSeedResume=false;
  std::optional<std::pair<std::string, RpcTrackerScrape>> stoppedTrackerScrape{};
};
// Actual retained per-URL tracker observation for one live managed admission.
// It is not a best-active selection, regular scrape/queue permission or rank.
struct ManagedTrackerUrlResponse {
  std::string url;
  core::QueueOriginalScrapeResponse response;
  std::int64_t observedWallMillis=0;
  std::uint64_t sequence=0;
};
struct TrackerAnnounceObservation {
  core::TorrentHash hash;
  std::uint64_t admission;
  std::string trackerMessage;
  bool completed;
  std::uint64_t outcomeSequence=0;
  std::uint64_t httpRequestNonce=0;
};
struct TrackerAnnounceObservations {
  std::vector<TrackerAnnounceObservation> results;
  bool incomplete, earlierOutcomesUnobserved;
};
struct MainlineScrapeCandidateStatus {
  core::TorrentHash hash;
  std::uint64_t admission;
};
struct MainlineDiscoveryStatus {
  enum class State { Disabled, Running, Unavailable, Closed };
  State state=State::Disabled;
  std::uint64_t lookups=0, announces=0, deliveredPeers=0;
  std::optional<storage::Error> failure{};
  bool checkpointLoaded=false, checkpointSaved=false;
  std::size_t legacyHints=0;
  std::optional<storage::Error> checkpointFailure{};
  // Optional source-bound PORT bridge; counters describe accepted provider wire events.
  bool portBridgeAvailable=false,portHintsLost=false;
  std::uint64_t portHintsObserved=0,portHintsAccepted=0,portHintsRejected=0;
  std::optional<storage::Error> queuedScrapeFailure{};
  bool originalIdentityRequested=false,originalIdentityActive=false,originalIdentityJoined=false;
  std::uint64_t originalIdentityAdoptions=0,originalIdentityRetirements=0;
  std::vector<MainlineScrapeCandidateStatus> admittedScrapeCandidates{};
};
namespace detail { class PersistentCall; class PersistentOperation; }
class MixedManagedSource;
class MixedI2pTransport;
class PersistentSession;
// Only the source-bound successful retirement protocol may mint a settled
// checkpoint. It is NOT epoch-final while a later admission is possible.
// Copying a receipt cannot turn a last-observed tail into settled evidence.
class SettledPeerCounters final {
public:
  const AccountingIdentity& identity() const noexcept { return identity_; }
  const core::EngineCounters& counters() const noexcept { return counters_; }
  std::uint64_t sequence() const noexcept { return sequence_; }
private:
  friend class PersistentSession;
  SettledPeerCounters(AccountingIdentity, core::EngineCounters, std::uint64_t) noexcept;
  AccountingIdentity identity_;
  core::EngineCounters counters_;
  std::uint64_t sequence_;
};
struct RetirementReceipt {
  // Nonzero admission attempt, including repeats of the same info hash.
  std::uint64_t operation = 0;
  // A lifetime/retirement barrier, NOT partfile metadata durability. Existing
  // explicit payload fsync and compatible state publication remain mandatory.
  bool storageReleased = false;
  std::optional<SettledPeerCounters> peerCounters;
  // No value means no diagnostics failure; presence never fabricates a seal.
  std::optional<AccountingError> accountingFailure;
};
// Explicit omission of profile checkpoints. A successful lifetime join is
// NOT a saved-piece/counter/durability/normal-retirement certificate.
struct CloseWithoutCheckpointReceipt {
  bool sessionJoined=false,storageReleased=false;
  std::optional<AccountingError> diagnostic;
};
struct CloseReceipt {
  RetirementReceipt retirement;
  // Epoch-final evidence requires this successful explicit close (permanently
  // closed admission gate), joined==true, storageReleased and peerCounters.
  bool sessionJoined = false;
  std::optional<storage::Error> checkpointFailure{};
};

// Confined to the existing Host executor's worker thread from creation through
// destruction. The service outlives individual continuation operations. The
// managed path retains multiple torrents in the same LT session. The legacy
// continuation path remains exclusive and reuses the same absolute counters.
// No raw session/handle is exposed to the UI or callers; all pop_alerts go through
// one internal pump. No original profile or new public network is implied.
class PersistentSession final {
public:
  // Default builds reject reuse before creating any LT session. Only a private
  // reviewed source/runtime binding enables the pending qualification path.
  std::expected<ChatTransportFactory,storage::Error> chatTransport(const storage::ProfileLease&,bool ownedLoopback=false);
  static std::expected<std::unique_ptr<PersistentSession>, AccountingError> create(AccountingIdentity);
  ~PersistentSession(); // Fallback abort+join only; never promises an exact seal.
  PersistentSession(const PersistentSession&) = delete;
  PersistentSession& operator=(const PersistentSession&) = delete;
  PersistentSession(PersistentSession&&) = delete;
  PersistentSession& operator=(PersistentSession&&) = delete;

  // Explicit application/profile startup only, never Statistics navigation.
  // The held profile lease must outlive this owner when Mainline caching is enabled.
  // Bind the held lease and initialize the same isolated LT session used by
  // prepare(); no torrent, synthetic sample, new pump or final receipt is made.
  // create() stays lazy/source-guarded for existing independent API callers.
  std::expected<void, AccountingError> startIdle(const storage::ProfileLease&);

  // Configure before startIdle/admission. No live routing-policy mutation.
  std::expected<void, storage::Error> configureNetwork(const NetworkPolicy&);
  // Actual immutable Host startup fact;no source-effect or writer grant.
  std::expected<void,storage::Error> configureTagManagerStartup(const storage::TagManagerStartupMode&);
  // Before startup,bind the same Host-profile controller used by private SDKs.
  // Closing this session releases its cohort entry rather than the common root.
  std::expected<void,storage::Error> configureCommonTagRateOwner(
      const storage::ProfileLease&,std::shared_ptr<ProfileTagRates>);
  std::optional<storage::Error> tagRateFailure()const;
  std::expected<storage::PreparedTagRateSource,storage::Error> prepareTagRateSource(
      const storage::ProfileLease&,const storage::ManualTagStore&,const storage::ManualTagSnapshot&,
      std::span<const std::int32_t>);
  // Actual current-source effects,outside FS,after membership CAS/before actions.
  std::expected<void,storage::Error> synchronizeSavedTagRates();


  // Explicit bootstrap authority for owned/private deployments; empty means no routers.
  // Must be configured before startup. No provider, DNS or sockets are touched here.
  // Explicit Host opt-in before startIdle. Retains the SAME OFD lease and
  // original source; a failed restore latches optional discovery unavailable.
  // Does not acquire another owner, write original files or start a service.
  std::expected<void, storage::Error> configureOriginalMainlineIdentity(const storage::ProfileLease&);
  std::expected<void, storage::Error> configureMainlineBootstrap(std::vector<std::pair<std::string,int>>);
  MainlineDiscoveryStatus mainlineDiscovery() const;
  // Worker-only actual checked admissions. Separate from mlDHT enable/announce.
  std::vector<AzureusTorrentTarget> azureusTorrentTargets();
  std::vector<SwarmMergeSearchTarget> swarmMergeSearches(std::span<const AzureusTorrentTarget>);
  std::expected<std::size_t,storage::Error> acceptAzureusPeers(std::span<const AzureusPeerBatch>);
  void revokeAzureusTorrent(const core::TorrentHash&)noexcept;

  // Last accepted saved-target estimates; no LT/profile IO or rank authority.
  std::vector<MainlineScrapeEstimate> mainlineScrapeEstimates() const;
  struct SavedTrackerSwarm {
    core::QueueSwarm swarm;
    std::int64_t observedWallMillis=0;
    bool dormantDemandConfirmed=false;
    bool completePrivateSeedResume=false;
    bool azureus=false;
  };
  // Restrict profile revalidation to downloads the queue is considering.
  std::map<std::string,SavedTrackerSwarm> savedTrackerSwarms(
      const std::map<std::string,core::TorrentHash>* candidates=nullptr) const;
  std::vector<LibraryTrackerResponse> libraryTrackerResponses() const; // Passive last successful worker refresh, no IO/drain.
  // My Tracker consumes the current per-torrent result. A stopped recording
  // needs its current saved Publish and route authority even when cached.
  std::optional<LibraryTrackerResponse> publishedTrackerResponse(const core::TorrentHash&) const;
  std::expected<std::optional<LibraryTrackerResponse>, storage::Error> stoppedPublishedTrackerResponse(
      const core::TorrentHash&) const;
  void revokeMainlineScrape(const core::TorrentHash&) noexcept;
  // Call only after a successful explicit saved-intent/controller transaction.
  std::expected<void,storage::Error> rearmMainlineScrape(const core::TorrentHash&);
  // Optional trusted same-worker FS hook; configure before metadata admission.
  // Its retained SAME-OFD lifetime is not a new download/source capability.
  std::expected<void,storage::Error> configureMagnetCompletionHook(
      const storage::ProfileLease&,MagnetCompletionHook);
  void clearMagnetCompletionHook()noexcept;
  // Host calls pure prepareLiveSettings BEFORE persistence, this method only
  // AFTER successful save. Routing changes remain pending for owner recreation.
  // Before startIdle this caches safe values without creating an LT session.
  std::expected<LiveSettingsResult, storage::Error> applyLiveSettings(
      const NetworkPolicy&, std::optional<LiveQueueLimits> queues = {});
  // Actual get_settings projection; worker-only/no engine creation or alert pop.
  std::optional<LiveSettingsSnapshot> liveSettings() const noexcept;
  // Optional original-rule controller. Pure validation precedes activation;
  // it uses this owner's sole pump and never enables a second LT scheduler.
  // Rank saved incomplete downloads alongside live owners. Only position and
  // size policies can decide their order without per-handle observations.
  struct DormantSeed {
    core::TorrentHash hash;
    std::optional<core::QueueSwarm> swarm;
    std::int64_t retiredWallMillis = 0;
    bool privateV1 = false;
  };
  // Return policy-queued seeds after durable checkpoint, history and handle release.
  std::vector<DormantSeed> retireQueuedSeeds();
  void watchDormantSeedDemand(std::span<const core::TorrentHash>);
  bool publicSubscriptionSeedsAvailable() const;
  bool refreshPublicSubscriptionSeeds(std::span<const SubscriptionSeedHash>, const SubscriptionSeedResolver&);
  std::expected<void,storage::Error> downloadPublicSubscription(const storage::ProfileLease&,
      const search::DiscoveredSubscriptionPublication&,std::string metainfo,const core::SharedUdpEndpoint& contributor,
      std::stop_token,std::chrono::steady_clock::time_point deadline,std::span<const AzureusPeer> peers = {});
  std::optional<std::expected<std::string,storage::Error>> takePublicSubscriptionPayload();
  void cancelPublicSubscriptionDownload();
  std::vector<core::TorrentHash> selectRestoredDownloads(std::vector<ExternalQueueRow>);
  std::expected<void, storage::Error> configureQueuePolicy(const core::QueuePolicy&, int configuredSmoothingSeconds=30);
  void setLocalRpcEtaSampling(bool enabled) noexcept;
  std::optional<core::QueuePolicy> queuePolicy() const;
  std::expected<void,storage::Error> configureFileMerge(const core::FileMergeSettings&);
  void setFileMergeWake(std::function<void()>);
  std::expected<void,AccountingError> stepFileMerge();
  FileMergeStatus fileMergeStatus()const;
  bool fileMergeNeedsTick()const;

  // One asynchronous file-relative read. Requests belong to this owning worker
  // and the exact retained download admission. Returns a ticket for polling.
  struct VerifiedFileSelection {
    AccountingIdentity engine;
    core::TorrentHash hash;
    std::uint64_t admission;
    std::size_t file;
  };
  std::expected<VerifiedFileSelection, storage::Error> selectVerifiedFile(const core::TorrentHash&, std::size_t file) const;

  struct VerifiedFileInfo {
    std::uint64_t bytes;
    std::string name;
  };
  std::expected<std::uint64_t, storage::Error> verifiedFileSize(const VerifiedFileSelection&) const;
  std::expected<VerifiedFileInfo, storage::Error> verifiedFileInfo(const VerifiedFileSelection&) const;

  struct VerifiedFileReadTicket {
    AccountingIdentity engine;
    std::uint64_t request=0;
  };
  std::expected<VerifiedFileReadTicket,storage::Error> requestVerifiedFileRead(
      const core::TorrentHash&,std::uint64_t admission,std::size_t file,
      std::uint64_t offset,std::uint32_t maximum);
  std::expected<std::optional<std::vector<char>>,storage::Error> takeVerifiedFileRead(
      const VerifiedFileReadTicket&,const core::TorrentHash&,std::uint64_t admission);
  bool cancelVerifiedFileRead(const VerifiedFileReadTicket&,const core::TorrentHash&,std::uint64_t admission);
  bool verifiedFileSourceCurrent(const AccountingIdentity&, const core::TorrentHash&, std::uint64_t admission) const;

  // Prioritize the piece containing a blocked media read. The returned ID
  // belongs to that response and may be supplied again while it is waiting.
  std::expected<std::uint64_t, storage::Error> prioritizeVerifiedFileRead(
      const VerifiedFileSelection&, std::uint64_t offset, std::uint64_t response = 0);
  void releaseVerifiedFileReadPriority(const VerifiedFileSelection&, std::uint64_t response) noexcept;

  struct FileChannelSeek {
    AccountingIdentity engine;
    core::TorrentHash hash;
    std::uint64_t admission;
    std::size_t file;
    std::uint64_t offset;
    std::uint64_t bytesPerSecond;
    std::uint32_t bufferMilliseconds=60000,minimumPieces=5;
    std::int32_t delayMilliseconds=0;
  };
  struct FileChannelWindowStatus {
    std::uint32_t firstPiece=0,plannedPieces=0,scheduledPieces=0;
  };
  std::expected<FileChannelWindowStatus,storage::Error> seekFileChannel(const FileChannelSeek&);
  std::expected<void,storage::Error> closeFileChannel(
      const AccountingIdentity&,const core::TorrentHash&,std::uint64_t admission);
  // Explicit Host union controller; configure before the first managed admission.
  // Snapshot does not evaluate a plan or perform filesystem writes. Queue must
  // settle on BOTH providers before the Host submits either provider's Run.
  std::expected<void,storage::Error> configureExternalQueue(bool);
  std::expected<ExternalQueueSnapshot,storage::Error> externalQueueSnapshot();
  std::expected<bool,storage::Error> applyExternalQueue(std::uint64_t sequence,
      std::span<const ExternalQueueDecision>,std::uint32_t unavailableInputs,core::QueueAction phase);
  std::expected<void,storage::Error> applyExternalQueuePositions(
      std::span<const std::pair<QueueBinding,std::uint32_t>>);
  std::expected<void,storage::Error> applyExternalRateLimits(const core::SessionRateLimits&);
  RetainedPayloads retainedPayloads() const;
  static bool mixedNetworksAvailable()noexcept;
  std::expected<void,storage::Error> configureMixedNetworks();
  // Trusted worker-only filesystem binder, run under target publication after
  // sole storage preparation and before its actual handle is added.
  using MixedSourceBinding=std::function<std::expected<void,storage::Error>(std::shared_ptr<const MixedManagedSource>)>;
  std::expected<void,storage::Error> configureMixedSourceBinding(MixedSourceBinding);
  std::expected<std::shared_ptr<const MixedManagedSource>,storage::Error> mixedSource(const core::TorrentHash&)const;
  std::expected<std::shared_ptr<MixedI2pTransport>,storage::Error> mixedTransport();
  // Host-worker IO only. The callbacks wrap synchronous source mutations, never
  // session startup, handle methods, blocking SDK barriers or caller observers.
  std::expected<void,storage::Error> configureSourcePublication(TargetPublication,PositionsPublication);
  // Worker-affine, nonblocking admission/control. The sole poll pump advances
  // checking, transfer, flush/removal and compatible checkpoints for every hash.
  std::expected<void, storage::Error> startManaged(const storage::ProfileLease&, const ManagedDownloadOptions&, const RetainedPayloads& external = {});
  // The profile owner supplies the live Host preference. Normal Public policy
  // still qualifies this URL. It is never written to torrent state.
  std::expected<void, storage::Error> startManaged(const storage::ProfileLease&,
      const ManagedDownloadOptions&, const RetainedPayloads&, std::string_view libraryHostAnnounce);
  std::expected<void, storage::Error> updateLibraryHostAnnounce(const storage::ProfileLease&,
      const core::TorrentHash&, std::string_view announce);
  std::expected<void, storage::Error> pauseManaged(const core::TorrentHash&, bool paused);
  std::expected<void, storage::Error> queueManaged(const core::TorrentHash&, bool forceStart, bool queued);
  std::expected<void, storage::Error> stopManaged(const core::TorrentHash&, bool acknowledgeRetiredFailure = false);
  // Internal FS-only refresh after a real category commit. Selects this exact
  // retained admission; false means no active storage. No SDK/Qt dispatch.
  std::expected<bool,storage::Error> rebaseCategory(const storage::ProfileLease&,const core::TorrentHash&);
  std::expected<bool,storage::Error> rebaseSwarmTags(const storage::ProfileLease&,const core::TorrentHash&);
  // Release retained path descriptors/obsolete overlay only after successful
  // flush, exact handle removal and compatible checkpoint. Owner counters stay.
  std::expected<void, storage::Error> forgetManaged(const core::TorrentHash&, bool removePeerHints = false);
  // Called by the owner after a committed library removal or archive transition.
  void discardTrackerHistory(const core::TorrentHash&) noexcept;
  // A changed shared payload can invalidate its checkpoint after the read-only
  // SDK owner was removed. Release only that exact detached seeding admission.
  std::expected<void, storage::Error> forgetRevokedSharedSeed(const core::TorrentHash&, std::uint64_t admission);
  // Uses THIS actual owner, not a caller-supplied empty retained list. Stop
  // first; certified source retirement releases obsolete descriptors through
  // forgetManaged. New companion remains stopped and is never auto-admitted.
  std::expected<core::TorrentHash, storage::Error> createHybridCompanion(
      storage::ProfileLease&, const core::TorrentHash&, storage::OriginalSelectedHash, std::stop_token = {},storage::IntakeHistoryOutcome* history=nullptr);
  bool retainsDownload(const std::string& key)const;
  std::vector<ManagedDownloadStatus> managedDownloads() const;
  // Owner thread only. Receipts come from the live tracker admission.
  void observeTrackerAnnounces(bool enabled) noexcept;
  TrackerAnnounceObservations takeTrackerAnnounces();
  bool trackerRemovalObservationCurrent(const TrackerAnnounceObservation&) const noexcept;
  std::expected<void, storage::Error> stopManagedForTrackerRemoval(const TrackerAnnounceObservation&);
  bool retainsSubscriptionIdentity(const storage::OriginalTorrentIdentity&) const;
  std::vector<storage::ProfileBackupTransferStatistics> backupTransferStatistics(std::stop_token stop={});
  std::expected<bool,storage::Error> pauseForProfileBackup();
  void resumeAfterProfileBackup() noexcept;
  // Worker-only live owner check for genuine saved-share registration. Neither
  // a copied status nor caller-supplied completion can authorise publication.
  // Full read-only check of an actual retired library member; never a Native
  // verified-seed grant, network admission, payload create/repair or restart.
  std::expected<void,storage::Error> startManagedRecheck(const storage::ProfileLease&,
      const core::TorrentHash&,std::stop_token = {});
  std::expected<void,storage::Error> cancelManagedRecheck(const core::TorrentHash&);
  // Clear only the force flag; preserve the current manual pause and intent.
  std::expected<void,storage::Error> clearManagedForceStart(const core::TorrentHash&);
  std::expected<void,storage::Error> validateSharedSeed(const storage::ProfileLease&,
      const storage::TorrentIntakeMetadata&,const std::filesystem::path& destination) const;
  // Existing worker only, one private actual checkpoint event at a time.
  // No status query, SDK call or startup scan. Consume before next issuance;
  // normal joined close remains readable, poison/NoCP suppress all events.
  // Explicit optional-history interest on the actual worker/profile OFD,
  // before managed admissions. No callbacks/SDK effects or retrospective events.
  // Direct clients that never register retain default restart/forget semantics.
  std::expected<void,storage::Error> configureHistoryCompletions(const storage::ProfileLease&);
  std::expected<std::optional<storage::CompletionHistoryOutcome>,storage::Error> takeHistoryCompletion();
  // Worker-only auxiliary abandonment after history is paused/unavailable.
  // No filesystem/SDK effects; no replay after explicit history Reload.
  void discardHistoryCompletions()noexcept;
  // Explicit history Reset only: complete idle normal-owner saved backend.
  // No SDK call, intake event, live-row assumption or filesystem write.
  bool historyReconstructionAvailable()const noexcept;
  std::expected<storage::HistoryReconstructionReceipt,storage::Error> prepareHistoryReconstruction(
      const storage::ProfileLease&,std::stop_token={},
      std::chrono::steady_clock::time_point=std::chrono::steady_clock::time_point::max());

  // Passive worker-only copy of the current rich library response. No RPC,
  // callback draining, status query or new permission; exact admission required.
  std::optional<core::QueueOriginalScrapeResponse> managedTrackerResponse(
      const core::TorrentHash&, std::uint64_t admission) const;
  // Passive worker-only URL-labelled observations from the same rich provider
  // ring. No drain, RPC, current-announcer inference or additional IO.
  std::vector<ManagedTrackerUrlResponse> managedTrackerUrlResponses(
      const core::TorrentHash&, std::uint64_t admission) const;
  // Narrow original single-helper selection: one saved tier of numeric UDP
  // URLs, current URL from actual dispatch alerts, same retained response.
  // Passive counts only; this does not enable a regular/Mainline scrape.
  std::optional<ManagedTrackerUrlResponse> managedActiveUdpTrackerResponse(
      const core::TorrentHash&, std::uint64_t admission) const;
  // Last accepted bits for diagnostics only; copies never grant release.
  std::vector<std::uint8_t> verifiedSeedPieces(const core::TorrentHash&) const;
  bool managedAvailable() const noexcept;
  std::optional<unsigned short> tcpListenPort() const noexcept;
  // Already-persisted original pending intent. Metadata uses a non-filesystem
  // disk route in this SAME session; actual validated metadata is imported only
  // after its exact handle has retired. The held profile path is authenticated.
  std::expected<void, storage::Error> startMagnet(storage::ProfileLease&, const PendingMagnet&,
      const std::filesystem::path& profile);
  using PendingMetadataBinding=std::function<std::expected<void,storage::Error>(std::shared_ptr<const PendingMetadataSource>)>;
  // Worker reserve only; binder MUST enter fresh narrow pending publication.
  // Session creation completes before binder; no SDK add or second writer.
  std::expected<std::shared_ptr<const PendingMetadataSource>,storage::Error> prepareMagnetMetadata(
      storage::ProfileLease&,const PendingMagnet&,const std::filesystem::path&,PendingMetadataBinding);
  // After the actual source graph registered+authorized the reserved tuple.
  std::expected<void,storage::Error> activatePreparedMagnet(const core::TorrentHash&);
  // Retire a mixed metadata source failure without cancelling its original row.
  std::expected<void,storage::Error> withdrawPreparedMagnet(const core::TorrentHash&,storage::Error reason);
  std::expected<std::string,storage::Error> takeCompletedMagnetMetadata(const core::TorrentHash&);
  std::expected<void,storage::Error> releasePreparedMagnet(const core::TorrentHash&);
  std::expected<void, storage::Error> cancelMagnet(const core::TorrentHash&);
  std::vector<PendingMagnetStatus> pendingMagnets() const;
  std::expected<void, storage::Error> reorderManaged(std::span<const core::TorrentHash>);
  std::expected<bool, storage::Error> moveManagedQueue(const storage::ProfileLease&,
      std::span<const core::TorrentHash>,core::DownloadAction);

  // Stable owner-level observation sink/mailbox is connected outside the ctor.
  // UI callback failure/coalescing must not disable counter retention or sealing.
  std::expected<void, AccountingError> setObservationSink(ApplicationObservationSink);
  void clearObservationSink() noexcept;
  // Worker-only passive snapshot. No discovery, state writes or new alert pump.
  // Call on demand: SDK peer_info includes piece bitfields, so hidden views must
  // not request it. Rows and availability bins are bounded and own all storage.
  std::expected<PeerSnapshot,storage::Error> inspectPeers(std::size_t maximum=20000,std::string_view selectedHash={}) const;
  std::expected<RpcPayloadActivity, storage::Error> inspectRpcPayloadActivity(
      const core::TorrentHash&, std::uint64_t admission) const;
  std::expected<std::vector<LivePeer>, storage::Error> inspectRpcPeers(
      const core::TorrentHash&, std::uint64_t admission, std::size_t maximum,
      std::size_t& remainingVisits) const;
  std::expected<PeerTransferActivity, storage::Error> inspectPeerTransferActivity(
      const core::TorrentHash&, std::uint64_t admission, std::size_t& remainingConnections) const;
  // Demand-only,one selected Public admission; <=512 peers/2MiB estimated SDK
  // piece data. Refuse the whole result on quota/identity/lifetime loss.
  std::expected<PeerSetEndpoints,storage::Error> inspectPeerSetEndpoints(
      const core::TorrentHash&,std::uint64_t admission,std::size_t maximum=512)const;
  // Complete, bounded, demand-only sample of the authenticated Public session.
  // Refuses pending transfers, unavailable routes and changing peer rosters.
  std::expected<PeerSetCensus,storage::Error> inspectPeerSetCensus(
      const storage::ProfileLease&,std::size_t maximum=512)const;
  std::expected<void,storage::Error> requestTorrentTracker(const core::TorrentHash&,std::uint64_t admission,bool scrape);
  std::optional<ConsolePieces> inspectConsolePieces(const core::TorrentHash&) const;
  std::expected<TorrentInspection,storage::Error> inspectTorrent(const core::TorrentHash&,InspectionSection,int firstPiece=0) const;

  std::optional<ApplicationPeerObservation> latest() const;
  // Worker-only optional last accepted stats snapshot. No request or engine creation.
  std::shared_ptr<const core::RuntimeMetrics> diagnostics() const noexcept;
  // Worker-only owned scalar copy; never drains alerts or changes listener policy.
  std::optional<ListenerFailureObservation> lastListenerFailure() const noexcept;
  // Passive, lossy per-peer observations only. No IO/request, complete tail,
  // country mapping, aggregate byte total or accounting certification.
  std::optional<core::PeerPayloadSnapshot> peerPayloads() const noexcept;
  std::array<std::string,2> publicAddresses() const;
  // Passive read, with the same isolation policy as this owner.
  std::optional<core::TrackerStatistics> trackerStatistics() const noexcept;
  // Cleared before each admitted call, so failed preparation cannot expose an
  // earlier operation receipt. Returns owned scalar evidence only.
  std::optional<RetirementReceipt> lastRetirement() const;
  // Called by a coalesced worker poll while idle; active waits pump internally.
  // Requests at most one stats response and does no file/profile writes.
  std::expected<void, AccountingError> poll();

  // Explicit owner-thread close before the GUI disappears. No new admissions.
  // Deadline bounds certification effort, not an OS/LT thread-join guarantee.
  // Failure returns uncertified; no destructor callback or inferred final0.
  CloseReceipt close(std::chrono::steady_clock::time_point deadline) noexcept;
  // Observation only; exceptions/reentry never alter checkpoint authority.
  using CloseProgressSink=std::function<void(std::size_t,std::size_t)>;
  enum class CloseInventoryMode { Individual, BatchPublic };
  // BatchPublic requires the trusted Host to have retired non-Public source
  // owners. Existing publication callbacks must remain pure guard boundaries.
  CloseReceipt close(std::chrono::steady_clock::time_point deadline,CloseProgressSink,
      CloseInventoryMode = CloseInventoryMode::Individual) noexcept;
  // Actual retained ownership is sufficient to stop; no profile/source
  // revalidation grants new effects. Never calls Native profile publishers.
  // Deadline bounds flush effort only. The final SDK/actor join may outlive it.
  CloseWithoutCheckpointReceipt closeWithoutCheckpoint(std::chrono::steady_clock::time_point deadline)noexcept;
private:
  std::expected<FileChannelWindowStatus,storage::Error> seekFileChannelWindow(
      const FileChannelSeek&, std::uint64_t response);
  std::expected<void, storage::Error> releaseManagedDescriptors(const core::TorrentHash&,
      bool removePeerHints, std::optional<std::uint64_t> revokedShare);
  friend class detail::PersistentCall;
  friend class detail::PersistentOperation;
  std::expected<void,storage::Error> startManagedImpl(const storage::ProfileLease&,
      const ManagedDownloadOptions&,const RetainedPayloads&,bool,std::stop_token,std::string_view libraryHostAnnounce = {});
  std::expected<bool,storage::Error> rebaseMetadata(
      const storage::ProfileLease&,const core::TorrentHash&,bool swarmTags);
  struct Impl;
  explicit PersistentSession(std::unique_ptr<Impl>) noexcept;
  std::unique_ptr<Impl> impl_;
  friend std::expected<LocalReport, storage::Error> continueLocal(PersistentSession&,
      const storage::ProfileLease&, const LocalOptions&);
};

// New opt-in persistent path. Existing convenience API remains available for
// independent generated/CLI callers; its owner must still close/join explicitly.
// Success requires the SAME original payload/state completion prerequisites plus
// the matching storage-retirement fence. Stats failure alone is diagnosed, not
// translated into fake download failure or a fabricated exact final count.
std::expected<LocalReport, storage::Error> continueLocal(PersistentSession&,
    const storage::ProfileLease&, const LocalOptions&);

} // namespace biglybtc::engine
