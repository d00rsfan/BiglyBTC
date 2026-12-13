#pragma once
#include "biglybtc/torrent_intake_trackers.hpp"

#include "biglybtc/library.hpp"
#include "biglybtc/engine_statistics.hpp"
#include "biglybtc/target_traffic.hpp"
#include "mainline_library_generation.hpp"
#include "original_torrent_identity.hpp"
#include "profile.hpp"
#include "rpc_tracker_observation.hpp"

#include <chrono>
#include <functional>
#include <stop_token>

namespace biglybtc::engine {

class PersistentSession;

enum class LocalStage { StatePrepared, Checked, Flushed, CompletionLinked, CompletionSaved, InventorySaved };
using LocalTargetTraffic = core::TargetTraffic;

struct LocalProgress {
  enum class Phase { Checking, Downloading, Flushing } phase;
  std::int64_t completedBytes;
  std::int64_t downloadRate;
  std::int64_t uploadRate;
  int pieces;
  int totalPieces;
  // Actual same-snapshot rates for the command target; absent is unknown.
  std::optional<LocalTargetTraffic> targetTraffic{};
};
struct LocalOptions {
  std::filesystem::path profile;
  core::TorrentHash hash;
  unsigned short peerPort;
  std::chrono::seconds timeout{90};
  std::stop_token stop{};
  void (*observer)(LocalStage) = nullptr;
  std::function<void(const LocalProgress&)> progress{};
  // Optional per-owned-engine observations, separate from saved/client totals.
  std::function<void(const core::EngineStatistics&)> statistics{};
};
struct LocalReport {
  int reusedPieces;
  std::int64_t received;
  std::int64_t bytes;
  std::filesystem::path payload;
};
struct TorrentFileDetails {
  int index;
  std::string path;
  std::int64_t bytes;
  std::int32_t priority;
  bool skipped;
  bool padding;
};
struct TorrentFileStatistics {
  std::int64_t downloaded;
  bool wanted;
  std::int32_t priority;
};
struct TorrentRateLimits {
  std::int32_t download;
  std::int32_t upload;
};
struct TorrentDetails {
  std::string name;
  std::optional<std::string> displayName;
  std::int64_t bytes;
  int files;
  int pieces;
  std::vector<TorrentFileDetails> entries{};
  int pieceLength=0;bool privateTorrent=false;
  std::string comment{},creator{};std::int64_t created=0;
  std::vector<std::pair<std::string,int>> trackers{};
  bool originalMultifile=false;
  std::optional<std::vector<TorrentFileStatistics>> fileStatistics{};
  std::optional<TorrentRateLimits> rateLimits{};
  std::optional<bool> restoredCompletion{};
  std::optional<core::TorrentIntakeTrackerFields> storedTrackers{};
  bool storedTrackerSetsComplete=false;
  bool trackerHelperActive=false;
  std::optional<RpcTrackerAnnounces> trackerTerminals{std::in_place};
  RpcTrackerScrapes stoppedTrackerScrapes{};
  std::optional<RpcTrackerPeerCache> rpcTrackerPeerCache{};
  std::optional<RpcLanTracker> rpcLanTracker{};
  std::optional<RpcWebSeeds> rpcWebSeeds{};
  std::optional<RpcMainlineScrape> rpcMainlineScrape{};
  // A background presence result belongs to the core scrape, not the RPC peer source.
  std::optional<RpcAzureusDht> azureusPresenceScrape{};
  std::optional<RpcAzureusDht> rpcAzureusDht{};
  RpcPex rpcPex{};
  RpcIncomingConnections rpcIncoming{};
  std::optional<std::vector<std::string>> rpcFileNames{};
  std::optional<std::vector<bool>> rpcFileWanted{};
  std::optional<std::vector<std::string>> absoluteFilePaths{};
  bool metadataDownload = false;
  std::int64_t metadataSize = -1, metadataDownloaded = 0;
  struct MainlineHistorySource {
    storage::OriginalFullInfoHashes full;
    detail::MainlineLibraryGeneration generation;
  };
  std::optional<MainlineHistorySource> mainlineHistorySource{};
};

struct TorrentDetailQuery {
  bool fileStatistics = false;
  bool rateLimits = false;
  bool restoredCompletion = false;
  bool storedTrackers = false;
  bool fileNames = false;
  std::optional<std::size_t> fileRowsLimit{};
  bool fileMetadata = false;
  bool fileWanted = false;
  bool metadataFileProgress = false;
  bool absoluteFilePaths = false;
  bool mainlineHistory = false;
  bool defaultPluginPeers = true;
};

// Experimental linear continuation. No discovery, tracker, web-seed,
// proxy, router or external endpoint is enabled. Unsupported policy/layout is an
// explicit error; production multi-network session support remains separate work.
std::expected<LocalReport, storage::Error> continueLocal(const LocalOptions& options);
std::expected<LocalReport, storage::Error> continueLocal(const storage::ProfileLease& lease,
    const LocalOptions& options);
// Opt-in owner: absolute counters/session survive this operation; the original
// convenience overloads keep their independent ephemeral-session behavior.
std::expected<LocalReport, storage::Error> continueLocal(PersistentSession& owner,
    const storage::ProfileLease& lease, const LocalOptions& options);
std::expected<TorrentDetails, storage::Error> queryTorrent(const storage::ProfileLease& lease,
    const core::TorrentHash& hash, TorrentDetailQuery = {});

} // namespace biglybtc::engine
