#pragma once
#include "mainline_dht.hpp"
#include "mainline_scrape_estimate.hpp"
#include "original_torrent_identity.hpp"
#include <map>
#include <memory>
#include <chrono>
#include <algorithm>
#include <optional>
#include <span>
#include <vector>

namespace biglybtc::storage {struct LibrarySourceSnapshot;class ConfigFile;}
namespace biglybtc::engine {
inline constexpr std::size_t MaximumSavedScrapeTargets=8192;
inline constexpr std::size_t MaximumSavedTrackerResponses=MaximumSavedScrapeTargets*8;
namespace detail {class ManagedStorage;}
// Borrowed only during this synchronous metadata authentication call. The sole
// owner supplies SAME-lease storage/token and its accepted checked active
// sample; this value never prepares storage or grants transfer/discovery rights.
struct ManagedMainlineScrapeObservation {
  const detail::ManagedStorage* storage=nullptr;
  std::uint64_t admission=0;
  bool wholeComplete=false;
};
// Passive query authority, never a payload claim or transfer permission. Scope
// binds selected raw/full identity, current policy and optional actual admission.
class SavedTrackerMetadataCache;
enum class SavedTrackerPurpose {MainlineBackup,RegularHttp,RegularUdp,RegularSavedTiers,ActiveSingleUdpTier,History};
struct SavedMainlineTracker {std::string url,responseKey;unsigned tier=0;};
struct SavedMainlineScrapeTarget {
  core::TorrentHash hash;
  storage::OriginalFullInfoHashes full;
  std::string scope;
  bool noSeeds=false;
  std::uint64_t admission=0; // Zero denotes a saved row without a live owner.
  std::string trackerResponseKey{}; // Empty is the established trackerless path.
  std::string configuredTracker{};
  // Original declared tier/URL order; the owner applies its retained Java seed.
  // Active announcer multi-URL selection remains outside this saved-only seam.
  std::vector<SavedMainlineTracker> configuredTrackers{};
  bool dormantPrivateSeed=false;
  bool completePrivateSeedResume=false;
  bool publishedStopped=false; // Publish supplies a stopped scrape only.
  bool pluginPeerSource=true;
};
// Resolve a member only from a freshly authenticated complete URL inventory.
std::optional<SavedMainlineScrapeTarget> selectConfiguredMainlineTracker(
    const SavedMainlineScrapeTarget&,std::string_view responseKey);
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error>
readSavedMainlineScrapeTargets(const storage::ProfileLease&);
// History only resolves retained responses for one hash. Never use it for dispatch.
// Combines saved queued75 with actual active Downloading/Seeding observations
// whose current explicit mlDHT enableannounce Java-int value is zero. Saved
// row state alone can never manufacture the active branch. RegularHttp also
// authenticates genuinely supplied normal admissions without DHT permission;
// the owner must bind their actual token/handle and sole effective protocol URL.
// RegularUdp has the same regular permission contract for a sole UDP URL.
// RegularSavedTiers supplies saved queued rows only, with one shared group scope.
// ActiveSingleUdpTier authenticates actual admissions with exactly one original
// announce-list tier of2..8 UDP URLs. It supplies passive selection/count scope,
// never dispatch authority for regular/Mainline scrapes.
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error>
readCurrentMainlineScrapeTargets(const storage::ProfileLease&,
    std::span<const ManagedMainlineScrapeObservation>,bool configuredCandidates=false,
    std::vector<std::string>* authenticatedInventoryHashes=nullptr,
    SavedTrackerPurpose purpose=SavedTrackerPurpose::MainlineBackup,
    const core::TorrentHash* onlyHash=nullptr,SavedTrackerMetadataCache* cache=nullptr,
    bool* stoppedPublicationKnown=nullptr);
// Request-time validation may restrict metadata reads to one hash; the full
// inventory is still checked for duplicate identities and concurrent changes.
// The optional inventory output is assigned only after successful full saved
// inventory authentication/CAS. It is sorted by hex hash and includes ineligible/stopped rows, allowing
// RAM-only manager lifetime cleanup without treating lost permission as removal.
// Pure metadata memo, bounded to five purposes per saved torrent. No lease,
// storage handle or network permission is retained. Request validation bypasses it.
class SavedTrackerMetadataCache final {
 struct Entry {
   std::string fingerprint;
   std::optional<SavedMainlineScrapeTarget> target;
   // Only saved, non-published background targets have no live inputs.
   std::weak_ptr<const storage::LibrarySourceSnapshot> savedSource;
   std::string savedStamps;
 };
 std::map<std::string,Entry> entries_;std::optional<std::pair<std::uint64_t,std::uint64_t>> profile_;
 std::size_t hits_=0,misses_=0,maxColdReads_=256;
 std::chrono::milliseconds budget_{25};
 // Sorted inventory for an entirely stopped snapshot. Tracker publication
 // and managed observations are checked separately on each background poll.
 std::optional<std::vector<std::string>> stoppedHashes_;
 std::string sourceStamp_;
 bool inventoryPruned_=false;
 std::shared_ptr<const storage::ConfigFile> inventory_;
 std::shared_ptr<const storage::LibrarySourceSnapshot> source_;
 friend std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error> readCurrentMainlineScrapeTargets(const storage::ProfileLease&,std::span<const ManagedMainlineScrapeObservation>,bool,std::vector<std::string>*,SavedTrackerPurpose,const core::TorrentHash*,SavedTrackerMetadataCache*,bool*);
public:
 explicit SavedTrackerMetadataCache(std::size_t reads=256,std::chrono::milliseconds budget=std::chrono::milliseconds{25}):maxColdReads_(std::max<std::size_t>(1,reads)),budget_(std::max(std::chrono::milliseconds{1},budget)){}
 std::size_t hits()const noexcept{return hits_;}std::size_t misses()const noexcept{return misses_;}
 std::size_t size()const noexcept{return entries_.size();}
};
// Pure injected monotone clock/random-word scheduling. No sampler or timer.
// Initial 60..119s, repeat 1200..1799s; check cadence10s, startup100s.
class QueuedMainlineScrapes final {
public:
  explicit QueuedMainlineScrapes(std::int64_t startedMillis=0)
      :checkAt_(startedMillis<0||startedMillis>INT64_MAX-100000?INT64_MAX:startedMillis+100000){}
  static std::int64_t delayMillis(bool initial,std::uint32_t random) noexcept;
  bool checkDue(std::int64_t now) noexcept;
  std::expected<void,storage::Error> reconcile(std::span<const SavedMainlineScrapeTarget>,
      std::int64_t now,std::uint32_t random);
  std::optional<SavedMainlineScrapeTarget> due(std::int64_t now) const;
  bool started(const core::TorrentHash&,std::string_view scope,std::uint64_t round,std::int64_t wall);
  void completed(std::uint64_t,const std::optional<MainlineDhtScrape>&,
      const std::optional<SavedMainlineScrapeTarget>& fresh,std::int64_t now,std::uint32_t random,
      std::int64_t completedWallMillis=0);
  void revoke(const core::TorrentHash&) noexcept;
  bool revoked(const core::TorrentHash&)const noexcept;
  void settled(const core::TorrentHash&); // Explicit freshly authenticated saved-command success.
  void unavailable() noexcept {rows_.clear();} // Failed read never clears tombstones.
  std::vector<MainlineScrapeEstimate> estimates() const;
  std::optional<MainlineScrapeEstimate> retainedEstimate(const core::TorrentHash&,std::uint64_t admission) const;
  std::vector<MainlineScrapeEstimate> queuedTrackerlessEstimates(std::int64_t wallMillis) const;
  std::optional<MainlineScrapeEstimate> queuedTrackerlessEstimate(const core::TorrentHash&,
      std::int64_t wallMillis) const;
  std::optional<std::uint64_t> active()const noexcept{return active_;}
  std::optional<SavedMainlineScrapeTarget> activeTarget()const;
private:
  struct Item {
    SavedMainlineScrapeTarget target;
    std::int64_t due=0,wall=0;
    std::optional<MainlineScrapeEstimate> value;
    std::uint64_t completedRound=0;
    bool hasFreshTrackerlessEstimate(std::int64_t wallMillis) const noexcept;
  };
  std::map<std::string,Item> rows_;
  std::map<std::string,std::string> revoked_;
  std::optional<std::uint64_t> active_;
  std::string activeKey_,activeScope_;
  std::int64_t checkAt_=0,lastNow_=0;
  bool revokedOverflow_=false;
};
} // namespace biglybtc::engine
