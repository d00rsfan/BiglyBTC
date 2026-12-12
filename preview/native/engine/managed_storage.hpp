#pragma once

#include "biglybtc/library.hpp"
#include "biglybtc/swarm_file_merge.hpp"
#include <functional>
#include "biglybtc/file_policy.hpp"
#include "biglybtc/torrent_layout.hpp"
#include "biglybtc/existing_piece_goal.hpp"
#include "biglybtc/queue_file_priority.hpp"
#include "profile.hpp"
#include "profile_backup.hpp"
#include "biglybtc/torrent_intake_options.hpp"
#include "original_torrent_identity.hpp"
#include "mainline_library_generation.hpp"
#include "managed_payload_claim.hpp"

#include <libtorrent/add_torrent_params.hpp>
#include <cstdint>
#include <memory>
#include <map>
#include <filesystem>
#include <vector>
#include <span>
#include <string>
#include <stop_token>

namespace biglybtc::engine {
struct NetworkPolicy;
class OwnedI2pPolicy;
class MixedPublicPolicy;
namespace detail {

class OriginalDiskFiles;
class ManagedClaimIndex;
class ManagedCheckpointInventory;
struct ManagedPayloadCounterBridge;

// Reuse the validated projection of the saved inventory while the owner
// reads the same immutable ConfigFile snapshot for multiple admissions.
class ManagedAdmissionInventory final {
public:
  core::SavedDownload select(const core::Document&, const core::TorrentHash&);
private:
  std::optional<core::Document> source_;
  std::map<std::string,core::SavedDownload> index_;
};


struct ManagedMainlinePolicy {
  bool discover=false, announce=false;
  bool operator==(const ManagedMainlinePolicy&) const = default;
};
struct ManagedBadPayloadBytes { std::int64_t discarded=0,hashFailed=0; };
struct SavedPayloadActivity {
  std::optional<std::int32_t> receivedIdleSeconds;
  std::optional<std::int32_t> sentIdleSeconds;
  std::int64_t stoppedWallMillis = 0;
};

struct ManagedQueueMetadata {
  std::int64_t position = 1, downloaded = 0, uploaded = 0, discarded = 0, hashFailed = 0;
  std::int64_t secondsDownloading = 0, secondsSeeding = 0;
  std::optional<std::int32_t> minimumShareRatio, maximumShareRatio;
  std::int32_t secondsSinceUpload=-1;
  std::int32_t secondsSinceDownload=-1;
  std::optional<std::string> aggregateScrapeCache;
  std::optional<std::int64_t> legacyScrapeCache;
  std::optional<std::vector<std::array<unsigned char,32>>> trackerOrder;
  // Absent loss marker is not current counter proof; an actual V3 epoch is still required.
  // Original no-DiskManager classification for queue ranking only. This is
  // neither a verified piece map nor permission to serve payload.
  bool savedSelectedComplete=false;
  bool badPayloadCountersLost=false;
  std::optional<std::string> badCounterLossSource{};
  std::optional<std::string> legacyHashFailsSource{};
  std::optional<std::string> transferTotalsLossSource{};
};

// Storage prerequisite only: the future owner must independently hold checking
// until actual all-piece verification and fresh saved-intent CAS. This is not
// seed_mode, verified resume, permission to auto-resume or an engine admission.
enum class ManagedStoragePurpose { Download, VerifyExistingReadOnly, VerifySelectedReadOnly, RecheckReadOnly, AllocateOnly };
struct ManagedAllocationProgress { std::int64_t completedBytes=0,totalBytes=0;bool complete=false; };
// Retained actual matched checked-state event, independent of later final
// piece status at stop. Internal metadata input, never a GUI/payload grant.
struct ManagedHistoryCompletionEvent {std::int64_t wallMillis=0;bool complete=false,checkedIncompleteObserved=false;};

// Owns authenticated payload descriptors/state for ONE managed admission. The
// caller retains the same profile lease for preparation, engine use and save.
class ManagedStorage final {
public:
  static std::expected<ManagedStorage,storage::Error> prepare(
      const storage::ProfileLease&,const core::TorrentHash&,const NetworkPolicy&,
      std::span<const ManagedPayloadClaim> claimed={},
      std::span<const storage::OriginalTorrentIdentity> retainedIdentities={},
      std::shared_ptr<const ManagedPayloadCounterBridge> swarmBridge={},
      ManagedStoragePurpose purpose=ManagedStoragePurpose::Download,std::stop_token = {},
      ManagedAdmissionInventory* = nullptr,const ManagedClaimIndex* = nullptr);
  // Separate minted I2P-only policy; ordinary prepare/global policy unchanged.
  static std::expected<ManagedStorage,storage::Error> prepareOwnedI2p(
      const storage::ProfileLease&,const core::TorrentHash&,const OwnedI2pPolicy&,
      std::span<const ManagedPayloadClaim> claimed={},
      std::span<const storage::OriginalTorrentIdentity> retainedIdentities={});
  static std::expected<ManagedStorage,storage::Error> prepareMixedPublic(
      const storage::ProfileLease&,const core::TorrentHash&,const NetworkPolicy&,
      const MixedPublicPolicy&,std::span<const ManagedPayloadClaim>,
      std::span<const storage::OriginalTorrentIdentity>,
      std::shared_ptr<const ManagedPayloadCounterBridge>,ManagedStoragePurpose);
  std::string preparedStateSnapshot()const;
  const core::Node* savedPublicTrackerPeerCache() const;
  bool permitsLanDiscovery(bool defaultPluginSource) const;
  bool originalPluginPeerSourceEnabled(bool defaultPluginSource) const;
  std::string_view originalResumeDecision()const noexcept;
  // Internal checkpoint metadata result only; neither getter mints a receipt.
  bool historyCompletionRecorded()const noexcept;
  std::optional<std::int64_t> historyCheckpointBytes()const noexcept;
  std::optional<storage::ErrorCode> historyCompletionProblem()const noexcept;

  // Actual committed category metadata only; prepared owner/lease stays exact.
  // FS/pure only, safe inside a trusted publication boundary (no SDK waits).
  std::expected<void,storage::Error> rebaseCategory(const storage::ProfileLease&);
  std::expected<void,storage::Error> rebaseSwarmTags(const storage::ProfileLease&);
  // Validated committed physical afterimage, never pending native resume.
  std::string_view categoryStateSnapshot() const noexcept;
  ManagedStorage(ManagedStorage&&) noexcept;
  ManagedStorage& operator=(ManagedStorage&&) noexcept;
  ManagedStorage(const ManagedStorage&) = delete;
  ManagedStorage& operator=(const ManagedStorage&) = delete;
  ~ManagedStorage();
  libtorrent::add_torrent_params parameters() const;
  using MergeRead=std::function<std::expected<std::vector<char>,storage::Error>(std::stop_token)>;
  using MergeVerifier=std::function<bool(std::span<const char>)>;
  bool eligibleForSwarmMerge() const noexcept;
  std::vector<core::MergeFile> mergeFiles() const;
  // Read-only independent IO snapshots, never a content/verification certificate.
  std::expected<MergeRead,storage::Error> prepareMergeRead(const storage::ProfileLease&,std::uint64_t offset,std::uint32_t bytes) const;
  std::expected<MergeVerifier,storage::Error> prepareMergeVerifier(int piece);
  using VerifiedFileRead=std::function<std::expected<std::vector<char>,storage::Error>(std::stop_token)>;
  // Small reads stop at a single piece. Bulk reads return the authenticated
  // prefix of the requested range. Callers keep the admission current.
  static constexpr std::uint32_t MaximumVerifiedFileChunk=512*1024;
  std::expected<VerifiedFileRead,storage::Error> prepareVerifiedFileRead(
      const storage::ProfileLease&,std::size_t file,std::uint64_t offset,std::uint32_t maximum);
  std::optional<std::int64_t> mergedBytes() const noexcept;
  std::expected<void,storage::Error> recordMergedBytes(std::int64_t);

  std::vector<std::int64_t> inspectFileProgress(std::span<const std::uint8_t>) const;
  std::optional<bool> fileDeleted(std::size_t index) const noexcept;
  ManagedMainlinePolicy mainlinePolicy() const noexcept;
  ManagedStoragePurpose purpose() const noexcept;
  // Immutable NEED mask, never observed/verified data. Full stays all pieces.
  std::span<const std::uint8_t> existingVerificationPieces() const noexcept;
  // Owner-thread pure named-fd snapshot check, safe alongside read-only disk
  // jobs. No codec/failure-cache access, queue release or verified-piece proof.
  std::expected<void,storage::Error> validateExistingSnapshot() const;
  std::vector<std::uint8_t> recheckHashOutcomes() const;
  std::int64_t recheckScannedBytes() const;
  bool recheckSaveAttempted() const noexcept;
  std::expected<void,storage::Error> checkpointRecheck(const storage::ProfileLease&,
      std::span<const std::uint8_t> verifiedPieces,bool allComplete);
  // Existing worker only, bounded real zero/read work. No LT handle or piece
  // authority; read-only purposes reject these entry points before any IO.
  ManagedAllocationProgress allocationProgress() const noexcept;
  std::expected<ManagedAllocationProgress,storage::Error> advanceAllocation(std::size_t byteBudget=4*1024*1024);
  std::expected<void,storage::Error> settleAllocation(const storage::ProfileLease&,bool successful);
  // Actual read-only checked share geometry and same-OFD payload snapshot.
  std::expected<void,storage::Error> validateSharedSeedSource(
      const storage::ProfileLease&,const compat::OriginalLayout&,
      const std::filesystem::path& destination) const;
  const ManagedQueueMetadata& queueMetadata() const;
  void observeOriginalTransferReady(std::int64_t verified, std::int64_t received, std::int64_t sent) noexcept;
  bool originalTransferPrefixKnown() const noexcept;
  // Captured original mapping for passive same-admission group authority.
  const core::SavedDownload& capturedDownload() const;
  const std::optional<MainlineLibraryGeneration>& mainlineLibraryGeneration() const;
  // A backup owner supplies the verified map captured before its SDK cache
  // flush. These bytes are staged only for the separate backup directory.
  std::optional<storage::ProfileBackupResumeImage> prepareBackupResume(
      const storage::ProfileLease&,std::span<const std::uint8_t>) const;
  // Effective live policy and the separately retained strict saved projection.
  std::span<const compat::FilePolicy> capturedFilePolicy() const noexcept;
  const compat::OriginalLayout& capturedFileLayout() const noexcept;
  std::span<const compat::FilePolicy> capturedSavedFilePolicy() const noexcept;
  const std::string& capturedQueueMappingScope() const noexcept;
  std::shared_ptr<OriginalDiskFiles> mappedFiles() const;
  std::int64_t originalBytes() const noexcept;
  bool originalProgressRequiresPieces() const noexcept;
  std::expected<core::QueueFilePriorityStats,core::QueueFilePriorityError> filePriorityStatistics(
      std::span<const std::uint8_t>) const noexcept;
  std::expected<std::int64_t,storage::Error> verifiedOriginalBytes(std::span<const std::uint8_t>) const;
  std::span<const ManagedPayloadClaim> claims() const noexcept;
  const storage::OriginalTorrentIdentity& identity() const;
  // Only after this exact handle's save-resume flush + storage weak-expiration
  // removal fence. Totals are this admission's actual payload byte deltas;
  // they are checked and added to the captured saved cumulative counters.
  // allComplete must be actual is_seeding, never selected-files is_finished.
  // mapClassified additionally requires this admission's checked alert and a
  // current checked piece map; an interrupted check must leave unknown pieces.
  // retainUnclassifiedOriginal is owner-only: no checked alert, resume rejection
  // or hash failure, after flush/join. Unchanged checked input bits may survive
  // a paused admission; fresh payload proofs are still mandatory here.
  bool supportsBatchedCheckpoint()const;
  std::expected<void,storage::Error> checkpoint(const storage::ProfileLease&,
      std::span<const std::uint8_t> verifiedPieces,bool allComplete,
      std::int64_t downloaded,std::int64_t uploaded,
      std::int64_t secondsDownloading = 0, std::int64_t secondsSeeding = 0,
      std::optional<std::int32_t> secondsSinceUpload = {},
      std::optional<ManagedBadPayloadBytes> badPayloadBytes = {},
      bool badPayloadComplete = true,std::optional<ManagedHistoryCompletionEvent> historyEvent = {},
      bool mapClassified = false,bool retainUnclassifiedOriginal = false,
      ManagedCheckpointInventory* batch = nullptr, std::optional<std::int64_t> lastActiveTagMillis = {},
      std::optional<SavedPayloadActivity> payloadActivity = {},
      std::optional<std::string> trackerCache = {});
private:
  static std::expected<ManagedStorage,storage::Error> prepareImpl(
      const storage::ProfileLease&,const core::TorrentHash&,const NetworkPolicy&,
      std::span<const ManagedPayloadClaim>,std::span<const storage::OriginalTorrentIdentity>,
      std::shared_ptr<const ManagedPayloadCounterBridge>,ManagedStoragePurpose,const OwnedI2pPolicy*,const MixedPublicPolicy* = nullptr,
      std::stop_token = {},ManagedAdmissionInventory* = nullptr,const ManagedClaimIndex* = nullptr);
  std::expected<void,storage::Error> beginAllocation(const storage::ProfileLease&);
  std::expected<void,storage::Error> rebaseMetadata(const storage::ProfileLease&,bool swarmTags);
  struct Impl;
  explicit ManagedStorage(std::unique_ptr<Impl>);
  std::unique_ptr<Impl> impl_;
};

} // namespace detail
} // namespace biglybtc::engine
