#include "queued_mainline_scrape.hpp"
#include "network_policy.hpp"
#include "library_view.hpp"
#include "managed_storage.hpp"
#include "managed_tracker_responses.hpp"
#include "queue_positions.hpp"
#include "original_filename_policy.hpp"
#include "biglybtc/saved_dnd.hpp"
#include "biglybtc/saved_services.hpp"
#include "download_archive.hpp"
#include "torrent_state.hpp"
#include "state_file_io.hpp"
#include "original_torrent_identity_lt.hpp"
#include <libtorrent/torrent_info.hpp>
#include <openssl/evp.h>
#include <algorithm>
#include <array>
#include <limits>
#include <set>
#include <QScopeGuard>
#include "biglybtc/unique_dictionary.hpp"

namespace biglybtc::engine {
namespace {
using Node=core::Node;using Code=storage::ErrorCode;
std::unexpected<storage::Error> error(Code code,const char* text){return std::unexpected(storage::Error{code,text});}
bool unique(const Node& dict){return core::hasUniqueDictionaryKeys(dict);}
bool validList(const Node* value){
  return !value||(value->type==Node::Type::List&&value->children.size()<=16&&std::ranges::all_of(value->children,[](const auto& item){return item.type==Node::Type::Bytes&&item.bytes.size()<=128;}));
}
bool listIncludes(const Node* value,std::string_view needle,bool absent){
  if(!value){return absent;}
  if(value->type!=Node::Type::List||value->children.size()>16){return false;}
  bool present=false;
  for(const auto& item:value->children){if(item.type!=Node::Type::Bytes){return false;}present=present||item.bytes==needle;}return present;
}
bool withoutRealTracker(const core::Document& source,const core::TorrentHash& key){
  std::string hex=key.hex();std::ranges::transform(hex,hex.begin(),[](unsigned char c){return c>='A'&&c<='Z'?static_cast<char>(c+32):static_cast<char>(c);});
  const auto lowerMarker="dht://"+hex+".dht/announce";
  std::ranges::transform(hex,hex.begin(),[](unsigned char c){return c>='a'&&c<='f'?static_cast<char>(c-32):static_cast<char>(c);});
  const auto marker="dht://"+hex+".dht/announce";
  const auto allowed=[&](const Node& url){
    // Java's empty decentralized URL is also serialized as "dht:".
    return url.type==Node::Type::Bytes&&(url.bytes.empty()||url.bytes=="dht:"||url.bytes=="dht://"
        ||url.bytes==marker||url.bytes==lowerMarker);
  };
  if(const auto* announce=source.find("announce");announce&&!allowed(*announce)){return false;}
  if(const auto* tiers=source.find("announce-list")){
    if(tiers->type!=Node::Type::List||tiers->children.size()>64){return false;}
    for(const auto& tier:tiers->children){if(tier.type!=Node::Type::List||tier.children.size()>64){return false;}
      for(const auto& url:tier.children){if(!allowed(url)){return false;}}}
  }return true;
}
std::optional<std::string> singleConfiguredTracker(const core::Document& source){
  std::optional<std::string> one;bool valid=true;
  const auto take=[&](const Node& node){
    if(node.type!=Node::Type::Bytes||node.bytes.size()>2048){valid=false;return;}
    if(node.bytes.empty()){return;}
    if(node.bytes.find('\0')!=std::string::npos||(!node.bytes.starts_with("http://")&&!node.bytes.starts_with("https://")&&!node.bytes.starts_with("udp://"))||(one&&*one!=node.bytes)){valid=false;return;}one=node.bytes;
  };
  if(const auto* primary=source.find("announce")){take(*primary);}
  if(const auto* tiers=source.find("announce-list")){
    if(tiers->type!=Node::Type::List||tiers->children.size()>64){return {};}
    for(const auto& tier:tiers->children){if(tier.type!=Node::Type::List||tier.children.size()>64){return {};}for(const auto& url:tier.children){take(url);}}
  }return valid?one:std::nullopt;
}
struct TrackerUrl {std::string url;unsigned tier;};
std::optional<std::vector<TrackerUrl>> configuredTrackerTiers(const core::Document& source){
  // Keep every previously accepted single-URL representation unchanged.
  if(const auto one=singleConfiguredTracker(source)){return std::vector<TrackerUrl>{{*one,0}};}
  std::vector<TrackerUrl> urls;
  const auto take=[&](const Node& node,unsigned tier)->bool{
    if(node.type!=Node::Type::Bytes||node.bytes.size()>2048||node.bytes.empty()
        ||node.bytes.find('\0')!=std::string::npos
        ||(!node.bytes.starts_with("http://")&&!node.bytes.starts_with("https://")&&!node.bytes.starts_with("udp://"))){return false;}
    urls.push_back({std::string(node.bytes),tier});return urls.size()<=8;
  };
  const auto* tiers=source.find("announce-list");
  if(tiers&&tiers->type!=Node::Type::List){return {};}
  if(tiers&&!tiers->children.empty()){
    if(tiers->children.size()>64){return {};}
    unsigned index=0;
    for(const auto& tier:tiers->children){
      if(tier.type!=Node::Type::List||tier.children.size()>64){return {};}
      for(const auto& url:tier.children){if(!take(url,index)){return {};}}++index;
    }
    // TOTorrentDeserialiseImpl adds a valid primary as a final singleton set
    // when it is absent (case-insensitively) from announce-list.
    if(const auto* primary=source.find("announce")){
      if(primary->type!=Node::Type::Bytes){return {};}
      const auto same=[](std::string_view a,std::string_view b){
        const auto lower=[](unsigned char c){return c>='A'&&c<='Z'?static_cast<unsigned char>(c+32):c;};
        return a.size()==b.size()&&std::ranges::equal(a,b,[&](unsigned char x,unsigned char y){return lower(x)==lower(y);});
      };
      if(!primary->bytes.empty()&&!std::ranges::any_of(urls,[&](const auto& url){return same(url.url,primary->bytes);})&&!take(*primary,index)){return {};}
    }
  }else{
    const auto* primary=source.find("announce");if(!primary||!take(*primary,0)){return {};}
  }
  if(urls.empty()){return {};}
  if(urls.size()>1&&std::ranges::any_of(urls,[](const auto& url){return std::ranges::any_of(url.url,[](unsigned char c){return c<=32||c>=127;});})){return {};}
  // Repeated aliases of the identical URL share one response and no ordering
  // choice. Preserve the established active/single-URL behavior in that case.
  if(std::ranges::all_of(urls,[&](const auto& url){return url.url==urls.front().url;})){urls.resize(1);}
  return urls;
}
std::optional<std::string> digest(std::string_view bytes){
  std::array<unsigned char,32> out{};unsigned count=0;
  if(EVP_Digest(bytes.data(),bytes.size(),out.data(),&count,EVP_sha256(),nullptr)!=1||count!=out.size()){return {};}
  constexpr char hex[]="0123456789abcdef";std::string result;result.reserve(64);
  for(auto value:out){result+=hex[value>>4];result+=hex[value&15];}return result;
}
void append(std::string& scope,std::string_view value){scope+=std::to_string(value.size())+":";scope+=value;}

struct PublishedScrapes {
  bool omitNeverStarted = true;
  std::map<std::string, std::int64_t> stoppedRows;
};

std::optional<PublishedScrapes> publishedScrapes(const storage::ProfileLease& lease) {
  const auto saving = storage::detail::stateStampAt(lease.directoryHandle(), "tracker.config.saving");
  if (!saving || *saving || storage::hasPendingArchiveRestore(lease)) { return {}; }
  const auto tracker = storage::ConfigFile::load(lease, "tracker.config");
  if (!tracker && tracker.error().code == Code::Missing) { return PublishedScrapes{}; }
  if (!tracker || tracker->recoverySource() != storage::RecoverySource::Primary) { return {}; }
  const auto rows = core::readSavedHosting(tracker->document());
  if (!rows) { return {}; }
  const auto settingsSaving = storage::detail::stateStampAt(lease.directoryHandle(), "biglybt.config.saving");
  if (!settingsSaving || *settingsSaving) { return {}; }
  const auto settings = storage::ConfigFile::load(lease, "biglybt.config");
  if ((!settings && settings.error().code != Code::Missing)
      || (settings && settings->recoverySource() != storage::RecoverySource::Primary)) { return {}; }
  const auto flag = [&](const char* name) {
    const auto* node = settings ? settings->document().find(name) : nullptr;
    return !node || (node->type == Node::Type::Integer && node->integer == 1);
  };
  for (const auto* name : {"Tracker Client Scrape Stopped Enable", "Tracker Client Scrape Never Started Disable"}) {
    const auto* node = settings ? settings->document().find(name) : nullptr;
    if (node && node->type != Node::Type::Integer) { return {}; }
  }
  if (!flag("Tracker Client Scrape Stopped Enable")) { return PublishedScrapes{}; }
  PublishedScrapes result{flag("Tracker Client Scrape Never Started Disable"), {}};
  for (const auto& row : rows->records) {
    if (row.status != 3 || row.persistent != true || row.passive != false || row.duplicateIdentity || !row.hash) { continue; }
    const auto hash = core::TorrentHash::parse(*row.hash);
    if (hash && hash->bytes().size() == 20) { result.stoppedRows.emplace(hash->hex(), row.dateAdded.value_or(0)); }
  }
  return result;
}

std::optional<std::vector<TrackerUrl>> publishedTracker(const core::Document& source) {
  const auto* primary = source.find("announce");
  if (primary && primary->type != Node::Type::Bytes) { return {}; }
  if (!primary || primary->bytes.empty()) {
    auto urls = configuredTrackerTiers(source);
    if (urls) { urls->resize(1); }
    return urls;
  }
  const auto url = primary->bytes;
  if (url.size() > 2048 || url.contains('\0') ||
      (!url.starts_with("http://") && !url.starts_with("https://") && !url.starts_with("udp://"))) { return {}; }
  return std::vector<TrackerUrl>{{std::string(url), 0}};
}

std::expected<bool,storage::Error> activeScrapeOnly(const Node& attributes){
  const auto* options=attributes.find("pluginoptions");if(!options){return false;}
  if(!unique(*options)){return error(Code::InvalidFormat,"Ambiguous active Mainline plugin options");}
  const auto* plugin=options->find("mldht");if(!plugin){return false;}
  if(!unique(*plugin)){return error(Code::InvalidFormat,"Ambiguous active mlDHT options");}
  const auto* enabled=plugin->find("enableannounce");if(!enabled){return false;}
  if(enabled->type!=Node::Type::Integer){return error(Code::InvalidFormat,"Invalid active mlDHT announce option");}
  return static_cast<std::uint32_t>(enabled->integer)==0; // Java Number.intValue().
}
std::int64_t later(std::int64_t now,std::int64_t delay){return now>INT64_MAX-delay?INT64_MAX:now+delay;}
}

// One projection per immutable inventory and state-cache pair. Row pointers
// refer only to the owned snapshot. Keep iteration in original library order.
struct SavedTrackerMetadataCache::InventoryIndex {
  struct Row {
    const storage::LibraryItem* item;
    std::string hex;
    const Node* savedRow;
    const Node* cached;
    bool paused;
    bool nativeIntent;
  };
  std::shared_ptr<const storage::LibrarySourceSnapshot> source;
  std::vector<Row> rows;
  std::map<std::string, std::size_t> positions;
  std::vector<std::string> hashes;
  bool allStopped = true;
  bool hasStopped = false;

  std::expected<void, storage::Error> build() {
    const auto& library = source->view;
    if (!library.inventoryIssues.empty() || !library.cacheIssues.empty() || library.cacheWarning) {
      return error(Code::InvalidFormat, "Ambiguous saved Mainline scrape authority");
    }
    std::set<std::string> pauses;
    for (const auto& pause : library.pauses) {
      if (!pauses.insert(pause.hash.hex()).second) { return error(Code::Conflict, "Duplicate saved Mainline pause"); }
    }
    std::map<std::string_view, const Node*, std::less<>> attributes;
    if (source->cacheDocument) {
      const auto* entries = source->cacheDocument->document().find("state");
      if (entries && entries->type == Node::Type::List) {
        for (const auto& entry : entries->children) {
          const auto* hash = entry.find("hash");
          if (hash && hash->type == Node::Type::Bytes) { attributes.insert_or_assign(hash->bytes, &entry); }
        }
      }
    }
    const auto& inventory = *source->inventoryDocument;
    const auto* downloads = inventory.find("downloads");
    rows.reserve(library.items.size());
    for (const auto& item : library.items) {
      const auto& saved = item.saved;
      allStopped &= saved.originalState == 70;
      hasStopped |= saved.originalState == 70;
      if (!saved.hash) { continue; }
      auto hex = saved.hash->hex();
      if (!positions.emplace(hex, rows.size()).second) { return error(Code::Conflict, "Duplicate saved Mainline identity"); }
      const Node* raw = nullptr;
      if (saved.legacyKey) {
        const auto offset = saved.sourceIndex * 2 + 1;
        if (offset < inventory.root().children.size()) { raw = &inventory.root().children[offset]; }
      } else if (downloads && downloads->type == Node::Type::List && saved.sourceIndex < downloads->children.size()) {
        raw = &downloads->children[saved.sourceIndex];
      }
      const auto bytes = saved.hash->bytes();
      const auto cached = attributes.find(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
      const bool paused = pauses.contains(hex);
      if (raw && !unique(*raw)) { raw = nullptr; }
      const bool nativeIntent = raw && (raw->find("BiglyBTC.verifiedSeeding") || raw->find("BiglyBTC.allocationMode"));
      rows.push_back({&item, std::move(hex), raw, cached == attributes.end() ? nullptr : cached->second, paused, nativeIntent});
    }
    hashes.reserve(positions.size());
    for (const auto& entry : positions) { hashes.push_back(entry.first); }
    return {};
  }

  // Never use background stat stamps for request dispatch or completion.
  bool matches(const storage::ProfileLease& lease, const core::Document& current) const {
    if (source->inventoryDocument->originalBytes() != current.originalBytes()) { return false; }
    namespace files = storage::detail;
    const auto active = files::openStateDirectory(lease.directoryHandle(), "active");
    if (!active) { return false; }
    const auto cacheBytes = files::readStateFile(active->get(), "cache.dat", storage::compatibleConfigLimits().inputBytes);
    if (!cacheBytes) { return false; }
    if (!*cacheBytes) { return !source->cacheDocument; }
    return source->cacheDocument && source->cacheDocument->originalBytes() == **cacheBytes;
  }
};

std::optional<SavedMainlineScrapeTarget> selectConfiguredMainlineTracker(
    const SavedMainlineScrapeTarget& target,std::string_view responseKey){
  if(target.configuredTrackers.empty()){
    return target.trackerResponseKey==responseKey?std::optional{target}:std::nullopt;
  }
  const auto member=std::ranges::find(target.configuredTrackers,responseKey,&SavedMainlineTracker::responseKey);
  if(member==target.configuredTrackers.end()||target.admission){return {};}
  auto selected=target;selected.configuredTracker=member->url;selected.trackerResponseKey=member->responseKey;
  std::string scope;append(scope,target.scope);append(scope,member->url);append(scope,member->responseKey);
  auto hash=digest(scope);if(!hash){return {};}selected.scope=std::move(*hash);return selected;
}
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error>
readSavedMainlineScrapeTargets(const storage::ProfileLease& lease){
  return readCurrentMainlineScrapeTargets(lease,{});
}
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error>
readCurrentMainlineScrapeTargets(const storage::ProfileLease& lease,
    std::span<const ManagedMainlineScrapeObservation> observations,bool configuredCandidates,
    std::vector<std::string>* authenticatedInventoryHashes,SavedTrackerPurpose purpose,const core::TorrentHash* onlyHash,
    SavedTrackerMetadataCache* cache,bool* stoppedPublicationKnown){
  try{
    const bool history=purpose==SavedTrackerPurpose::History;
    if(history&&(!onlyHash||!observations.empty()||authenticatedInventoryHashes||cache)){
      return error(Code::InvalidFormat,"History requires a single passive tracker lookup");
    }
    if(!history&&purpose!=SavedTrackerPurpose::MainlineBackup&&purpose!=SavedTrackerPurpose::RegularHttp&&purpose!=SavedTrackerPurpose::RegularUdp&&purpose!=SavedTrackerPurpose::RegularSavedTiers&&purpose!=SavedTrackerPurpose::ActiveSingleUdpTier){return error(Code::InvalidFormat,"Invalid saved tracker purpose");}
    auto* const indexCache = cache;
    if (onlyHash) { cache = nullptr; } // No target hits, cold-read budget or stamp shortcuts for requests.
    const bool regular=purpose!=SavedTrackerPurpose::MainlineBackup;
    if(observations.size()>MaximumSavedScrapeTargets){return error(Code::Unsupported,"Active Mainline scrape target bound");}
    std::map<std::string,const ManagedMainlineScrapeObservation*> active;
    std::set<std::uint64_t> admissions;
    for(const auto& observation:observations){
      if(!observation.storage||!observation.admission
          ||observation.storage->purpose()!=detail::ManagedStoragePurpose::Download
          ||observation.storage->identity().originalKey.bytes().size()!=20
          ||!admissions.insert(observation.admission).second
          ||!active.emplace(observation.storage->identity().originalKey.hex(),&observation).second){
        return error(Code::Conflict,"Ambiguous managed Mainline scrape observation");
      }
    }
    auto sourceAccess=lease.sourceAccess();if(!sourceAccess){return std::unexpected(sourceAccess.error());}
    namespace files = storage::detail;
    if (!lease.valid()) { return error(Code::Conflict, "Saved scrape profile lease is unavailable"); }
    const auto root = lease.directoryHandle();
    const auto profile = files::stateStamp(root);
    if (!profile || !profile->directory) { return error(Code::Conflict, "Saved scrape profile lease is unavailable"); }
    // Pin the active directory only for this scan. Every primary is still
    // inspected separately and the binding is checked before publishing.
    files::StateDescriptor scanDirectory;
    std::optional<files::StateStamp> scanIdentity;
    const auto fileStamp = [&](std::string_view path, bool required) -> std::optional<std::string> {
      auto parent = root;
      files::StateDescriptor transientDirectory;
      if (path.starts_with("active/")) {
        if (!scanIdentity) {
          auto opened = files::openStateDirectory(root, "active");
          if (!opened) {
            if (!required && opened.error().code == Code::Missing) { return "missing"; }
            return {};
          }
          if (required) {
            const auto held = files::stateStamp(opened->get());
            if (!held || !held->directory) { return {}; }
            scanIdentity = *held;
            scanDirectory = std::move(*opened);
          } else {
            transientDirectory = std::move(*opened);
          }
        }
        parent = scanIdentity ? scanDirectory.get() : transientDirectory.get();
        path.remove_prefix(std::string_view("active/").size());
      }
      const auto named = files::stateStampAt(parent, std::string(path));
      if (!named) { return {}; }
      if (!*named) { return required ? std::nullopt : std::optional<std::string>{"missing"}; }
      const auto& value = **named;
      if (!value.regular || !value.owned || value.links != 1 || value.size < 0) { return {}; }
      std::string out;
      out.reserve(160);
      for (const auto part : {value.device, value.inode, static_cast<std::uint64_t>(value.mode),
          value.owner, value.links, static_cast<std::uint64_t>(value.size),
          static_cast<std::uint64_t>(value.modified.tv_sec), static_cast<std::uint64_t>(value.modified.tv_nsec),
          static_cast<std::uint64_t>(value.changed.tv_sec), static_cast<std::uint64_t>(value.changed.tv_nsec)}) {
        append(out, std::to_string(part));
      }
      return out;
    };
    if (indexCache) {
      const auto binding = std::pair{profile->device, profile->inode};
      if (indexCache->profile_ != binding) {
        indexCache->entries_.clear();
        indexCache->index_.reset();
        indexCache->sourceStamp_.clear();
        indexCache->profile_ = binding;
      }
    }
    const auto sourceStamp=[&]()->std::optional<std::string>{std::string value;for(const auto* leaf:{"downloads.config","downloads.config.saving","downloads.config.bak","active/cache.dat"}){auto stamp=fileStamp(leaf,false);if(!stamp){return {};}append(value,*stamp);}return value;};
    auto currentSourceStamp=cache?sourceStamp():std::optional<std::string>{};if(cache&&!currentSourceStamp){cache=nullptr;}
    using InventoryIndex = SavedTrackerMetadataCache::InventoryIndex;
    std::shared_ptr<const InventoryIndex> index;
    if (cache && cache->index_ && cache->sourceStamp_ == *currentSourceStamp) {
      index = cache->index_;
    } else {
      auto loaded = storage::ConfigFile::load(lease, "downloads.config");
      if (!loaded) { return std::unexpected(loaded.error()); }
      if (loaded->recoverySource() != storage::RecoverySource::Primary) {
        return error(Code::Conflict, "Recover saved inventory before Mainline scraping");
      }
      if (onlyHash && indexCache && indexCache->index_ && indexCache->index_->matches(lease, loaded->document())) {
        index = indexCache->index_;
      } else {
        auto source = storage::readLibrarySource(lease);
        if (!source) { return std::unexpected(source.error()); }
        if (!source->inventoryDocument || source->inventoryDocument->originalBytes() != loaded->document().originalBytes()) {
          return error(Code::Conflict, "Saved Mainline inventory changed during indexing");
        }
        auto fresh = std::make_shared<InventoryIndex>();
        fresh->source = std::make_shared<const storage::LibrarySourceSnapshot>(std::move(*source));
        if (auto built = fresh->build(); !built) { return std::unexpected(built.error()); }
        index = std::move(fresh);
      }
    }
    if (indexCache && index == indexCache->index_) { ++indexCache->indexHits_; }
    const auto& librarySource = index->source;
    std::span<const InventoryIndex::Row> rows(index->rows);
    if (onlyHash) {
      const auto found = index->positions.find(onlyHash->hex());
      rows = found == index->positions.end() ? rows.first(0) : rows.subspan(found->second, 1);
    }
    const bool monitorStopped = purpose == SavedTrackerPurpose::RegularHttp || purpose == SavedTrackerPurpose::RegularUdp;
    const bool hasStopped = onlyHash ? !rows.empty() && rows.front().item->saved.originalState == 70 : index->hasStopped;
    const auto publication = monitorStopped && hasStopped ? publishedScrapes(lease) : PublishedScrapes{};
    if (stoppedPublicationKnown && !publication) { *stoppedPublicationKnown = false; }
    // A stopped download may still be published. Always read tracker.config
    // above and never use this shortcut for request validation or history.
    if (cache && index == cache->index_ && index->allStopped && active.empty() && publication && publication->stoppedRows.empty()) {
      auto store = storage::TorrentStateStore::open(lease);
      if (!store) { return std::unexpected(store.error()); }
      if (sourceStamp() != currentSourceStamp) {
        return error(Code::Conflict,"Saved tracker sources changed during background scan");
      }
      if (authenticatedInventoryHashes) { *authenticatedInventoryHashes = index->hashes; }
      return std::vector<SavedMainlineScrapeTarget>{};
    }
    const auto published = publication.value_or(PublishedScrapes{});
    auto store=storage::TorrentStateStore::open(lease);if(!store){return std::unexpected(store.error());}
    std::vector<SavedMainlineScrapeTarget> result;
    std::optional<storage::OriginalFilenameContext> filenameContext;
    std::optional<bool> defaultPublic;
    std::string configStamp;
    if(cache){
      for(const auto* name:{"biglybt.config","biglybt.config.saving","biglybt.config.bak"}){const auto stamp=fileStamp(name,false);if(!stamp){cache=nullptr;break;}append(configStamp,*stamp);}
    }
    struct Update {std::string key; SavedTrackerMetadataCache::Entry entry;};
    std::vector<Update> updates;bool memoFailed=false,pendingMetadata=false;std::size_t coldReads=0;std::chrono::steady_clock::duration spent{};
    for (const auto& indexed : rows) {
      const auto& row = *indexed.item;
      const auto& key = *row.saved.hash;
      const auto& hex = indexed.hex;
      const auto admitted=active.find(hex);
      const auto* observation=admitted==active.end()?nullptr:admitted->second;
      const auto publishedRow = published.stoppedRows.find(hex);
      const bool publishedStopped = !observation && row.saved.originalState == 70 && publishedRow != published.stoppedRows.end();
      if(!row.saved.persistent||(indexed.paused&&!publishedStopped&&!history)||(purpose==SavedTrackerPurpose::RegularSavedTiers&&observation)
          ||(purpose==SavedTrackerPurpose::ActiveSingleUdpTier&&!observation)){continue;}
      if(observation){
        // Current checked Downloading/Seeding comes from the owner, not this
        // persisted number. Stop/error/unknown saved intent still withdraws it.
        if(row.saved.originalState!=0&&row.saved.originalState!=50
            &&row.saved.originalState!=60&&row.saved.originalState!=75){continue;}
      }else if(!history&&!publishedStopped&&(row.saved.startup!=core::StartupState::Queued||row.saved.originalState!=75||row.saved.forceStart)){continue;}
      if(result.size()==MaximumSavedScrapeTargets){return error(Code::Unsupported,"Saved Mainline scrape target bound");}
      const auto* savedRow = indexed.savedRow;
      if(!savedRow){return error(Code::InvalidFormat,"Ambiguous saved Mainline row");}
      // Actual native intake intent belongs to downloads.config, not attrs.
      // Pending/released verification and allocation remain separate consumers.
      if(indexed.nativeIntent){continue;}
      const auto* cached = indexed.cached;
      std::optional<std::string> fingerprint;
      const auto memoKey=hex+":"+std::to_string(static_cast<int>(purpose));
      std::string savedStamps;
      if(cache){if(const auto stamp=fileStamp("active/"+hex+".dat",true)){
        std::string input;input.reserve(stamp->size()+configStamp.size()+48);append(input,*stamp);append(input,configStamp);append(input,configuredCandidates?"configured":"trackerless");
        // On the same immutable inventory/cache snapshot the remaining
        // saved inputs below are unchanged. Still stat each primary and
        // compare configuration and mode. Never shortcut live observations
        // or rows dependent on publication in tracker.config.
        if(!observation&&!publishedStopped){
          const auto hit=cache->entries_.find(memoKey);
          if(hit!=cache->entries_.end()&&hit->second.savedStamps==input
              &&hit->second.savedSource.lock()==librarySource){
            ++cache->hits_;
            if(hit->second.target){result.push_back(*hit->second.target);}
            continue;
          }
          savedStamps=input;
        }
        // Statistics/queue positions do not alter scrape authority. Bind every
        // saved intent/path/selection field consumed by the classifier.
        append(input,row.saved.torrentFile);append(input,row.saved.saveDirectory);append(input,row.saved.saveFile?"file:"+*row.saved.saveFile:"no-file");append(input,row.saved.legacySavePath?"legacy":"current");append(input,std::to_string(row.saved.originalState));append(input,row.saved.completedBytes?std::to_string(*row.saved.completedBytes):"unknown");
        if (publishedStopped) {
          append(input, std::to_string(publishedRow->second));
          append(input, std::to_string(row.saved.downloaded.value_or(0)));
        }
        for(const auto* field:{"file_priorities","file_priorities_c","creationTime"}){const auto* value=savedRow->find(field);if(value){const auto encoded=core::encodeValue(*value,storage::compatibleConfigLimits());if(!encoded){return error(Code::InvalidFormat,"Invalid cached file selection");}append(input,*encoded);}else{append(input,"");}}
        for(const auto* field:{"attributes","azp","azpp"}){const auto* value=cached?cached->find(field):nullptr;if(value){const auto& rawCache=librarySource->cacheDocument->document().originalBytes();append(input,std::string_view(rawCache).substr(value->begin,value->end-value->begin));}else{append(input,"");}}
        if(observation){append(input,std::to_string(observation->admission));append(input,observation->wholeComplete?"complete":"partial");append(input,observation->storage->capturedQueueMappingScope());for(const auto& policy:observation->storage->capturedFilePolicy()){append(input,std::to_string(policy.priority));append(input,policy.skipped?"skipped":"selected");}}else{append(input,"saved");}
        fingerprint=digest(input);
      }}
      if(cache&&fingerprint){const auto hit=cache->entries_.find(memoKey);if(hit!=cache->entries_.end()&&hit->second.fingerprint==*fingerprint){++cache->hits_;if(hit->second.target){result.push_back(*hit->second.target);}
        // A stats-only inventory edit can retain the fingerprint. Rebind
        // the shortcut only after the normal end-of-scan source check.
        if(!savedStamps.empty()&&!memoFailed){
          try{updates.push_back({memoKey,{*fingerprint,hit->second.target,librarySource,std::move(savedStamps)}});}
          catch(...){memoFailed=true;updates.clear();}
        }
        continue;}}
      if(cache&&(coldReads>=cache->maxColdReads_||spent>=cache->budget_)){pendingMetadata=true;continue;}
      if(cache){++coldReads;++cache->misses_;}const auto started=std::chrono::steady_clock::now();
      const auto before=result.size();const auto record=qScopeGuard([&]()noexcept{if(cache){spent+=std::chrono::steady_clock::now()-started;}if(!cache||!fingerprint||memoFailed){return;}try{updates.push_back({memoKey,{*fingerprint,result.size()>before?std::optional{result.back()}:std::nullopt,librarySource,std::move(savedStamps)}});}catch(...){memoFailed=true;updates.clear();}});
      auto state=store->load(lease,key);if(!state){return std::unexpected(state.error());}
      if(state->recoveredBackup()){continue;}
      auto doc=state->document();
      if(!publishedStopped&&cached){
        for(const auto& [from,to]:{std::pair{"attributes","attributes"},std::pair{"azp","azureus_properties"},std::pair{"azpp","azureus_private_properties"}}){
          if(const auto* section=cached->find(from)){
            if(section->type!=Node::Type::Dictionary){return error(Code::InvalidFormat,"Invalid cached state properties");}
            const auto& bytes=librarySource->cacheDocument->document().originalBytes();
            if(!doc.replaceValue(to,bytes.substr(section->begin,section->end-section->begin))){return error(Code::InvalidFormat,"Cached attributes exceed edit limits");}
          }
        }
      }
      const auto* info=doc.find("info");const auto* attrs=doc.find("attributes");
      if(!unique(doc.root())||!info||!unique(*info)||!attrs||!unique(*attrs)){return error(Code::InvalidFormat,"Invalid saved Mainline metadata/attributes");}
      if(const auto* privateFlag=info->find("private")){if(privateFlag->type!=Node::Type::Integer||(!regular&&privateFlag->integer!=0)){continue;}}
      if(!validList(attrs->find("networks"))||!validList(attrs->find("peersources"))||!validList(attrs->find("peersourcesdenied"))){return error(Code::InvalidFormat,"Invalid saved Mainline permission list");}
      if(!attrs->find("networks")){
        // Legacy rows have no explicit Public selection. Authenticate their
        // default against the same settings generation as the tracker route.
        if(!defaultPublic){
          auto settings=storage::ConfigFile::load(lease,"biglybt.config");
          if(!settings&&settings.error().code!=Code::Missing){return std::unexpected(settings.error());}
          const auto* enabled=settings?settings->document().find("Network Selection Default.Public"):nullptr;
          defaultPublic=!enabled||(enabled->type==Node::Type::Integer&&enabled->integer!=0);
        }
        if(!*defaultPublic){continue;}
      }
      if(!listIncludes(attrs->find("networks"),"Public",true)||(!regular&&(!listIncludes(attrs->find("peersources"),"DHT",true)
          ||listIncludes(attrs->find("peersourcesdenied"),"DHT",false)))){continue;}
      if(const auto* azureus=doc.find("azureus_properties")){
        if(!unique(*azureus)){return error(Code::InvalidFormat,"Invalid saved Mainline backup permission");}
        if(!regular){if(const auto* backup=azureus->find("dht_backup_enable");backup&&(backup->type!=Node::Type::Integer||backup->integer!=1)){continue;}}
      }
      if(const auto* flags=attrs->find("flags");flags&&(flags->type!=Node::Type::Integer||(!regular&&(static_cast<std::uint64_t>(flags->integer)&0x200u)))){continue;}
      std::optional<std::vector<TrackerUrl>> configured;
      if(!withoutRealTracker(doc,key)){
        if(!configuredCandidates){continue;}configured=publishedStopped?publishedTracker(doc):configuredTrackerTiers(doc);
        // Unsupported siblings cannot hide a primary that was scraped while published.
        if(history&&!configured){configured=publishedTracker(doc);}
        // This returns an authenticated candidate, not network permission.
        // The sole owner additionally requires its actual library response.
        if(!configured||!listIncludes(attrs->find("peersources"),"Tracker",true)
            ||listIncludes(attrs->find("peersourcesdenied"),"Tracker",false)){continue;}
      }
      if(regular&&!configured){continue;}
      if(observation&&configured&&configured->size()>1&&purpose!=SavedTrackerPurpose::ActiveSingleUdpTier){continue;}
      if(purpose==SavedTrackerPurpose::ActiveSingleUdpTier){
        const auto* tiers=doc.find("announce-list");
        if(!configured||configured->size()<2||configured->size()>8||!tiers||tiers->type!=Node::Type::List||tiers->children.size()!=1
            ||tiers->children.front().type!=Node::Type::List||tiers->children.front().children.size()!=configured->size()
            ||std::ranges::any_of(*configured,[](const auto& url){return url.tier!=0||!url.url.starts_with("udp://");})){continue;}
        std::set<std::string> urls;for(const auto& url:*configured){urls.insert(url.url);}if(urls.size()!=configured->size()){continue;}
      }
      if(observation&&!regular){
        const auto permitted=activeScrapeOnly(*attrs);if(!permitted){return std::unexpected(permitted.error());}
        if(!*permitted){continue;} // Normal active announce mode is not a passive scrape.
      }
      const auto encoded=doc.serialize();libtorrent::error_code ec;
      libtorrent::torrent_info metadata(libtorrent::span<const char>(encoded.data(),encoded.size()),ec,libtorrent::from_span);
      if(ec){return error(Code::InvalidFormat,"Saved scrape metadata is not accepted by the engine");}
      auto identity=storage::originalTorrentIdentityFromLibtorrent(doc,metadata);
      if(!identity){return std::unexpected(identity.error());}
      auto bound=storage::validateOriginalTorrentKey(*identity,key,true);if(!bound){return std::unexpected(bound.error());}
      if(!filenameContext){auto context=storage::readOriginalFilenameContext(lease);if(!context){return std::unexpected(context.error());}filenameContext=std::move(*context);}
      auto layout=compat::originalLayout(doc,100000,filenameContext->conversions,filenameContext->decoderShowAll);
      if(!layout){return std::unexpected(storage::Error{Code::Unsupported,layout.error().message});}
      if (publishedStopped && published.omitNeverStarted && row.saved.downloaded.value_or(0) <= 0) {
        auto facts = core::readSavedDndFacts(attrs);
        if (!facts.skippedBytesPresent || facts.skippedBytes == -1) {
          // Java reconstructs missing skip counters from the saved files.
          const auto selection = compat::originalFilePolicy(*savedRow, layout->files.size());
          if (selection && std::ranges::none_of(*selection, &compat::FilePolicy::skipped)) {
            facts.skippedBytesPresent = true;
            facts.skippedBytes = 0;
          }
        }
        if (core::projectSavedDndProgress(layout->bytes, row.saved.completedBytes, facts)
            .percentThousandths.value_or(0) <= 0) { continue; }
      }
      bool noSeeds=false;
      std::string mapping;
      if(observation){
        const auto& files=*observation->storage;const auto& captured=files.capturedDownload();
        const auto& capturedIdentity=files.identity();
        // A fresh passive permission cannot turn an already discovery-enabled
        // admission into both consumers. Route changes require normal readmission.
        if(!regular&&(files.mainlinePolicy().discover||files.mainlinePolicy().announce)){continue;}
        const auto params=files.parameters();if(!params.ti){continue;}
        if(purpose==SavedTrackerPurpose::ActiveSingleUdpTier){
          const auto urls=detail::singleTierUdpResponseUrls(params);
          if(!configured||!urls||urls->size()!=configured->size()
              ||std::ranges::any_of(*configured,[&](const auto& member){return std::ranges::find(*urls,member.url)==urls->end();})){continue;}
        }else if(regular){const auto url=detail::singleEffectiveTracker(params);
          if(!configured||configured->size()!=1||!url||*url!=configured->front().url
              ||(purpose==SavedTrackerPurpose::RegularUdp?!url->starts_with("udp://"):(!url->starts_with("http://")&&!url->starts_with("https://")))){continue;}}
        const auto subject=storage::originalTorrentInfoSubject(doc);if(!subject){return std::unexpected(subject.error());}
        const auto section=params.ti->info_section();
        if(captured.hash!=row.saved.hash||!captured.persistent
            ||captured.torrentFile!=row.saved.torrentFile||captured.saveDirectory!=row.saved.saveDirectory
            ||captured.saveFile!=row.saved.saveFile||captured.legacySavePath!=row.saved.legacySavePath
            ||capturedIdentity.originalKey!=identity->originalKey||capturedIdentity.selected!=identity->selected
            ||capturedIdentity.full!=identity->full
            ||std::string_view(section.data(),static_cast<std::size_t>(section.size()))!=*subject){continue;}
        auto currentMapping=storage::originalQueueMappingScope(doc);if(!currentMapping){return std::unexpected(currentMapping.error());}
        const auto currentPolicy=compat::originalFilePolicy(*savedRow,files.capturedSavedFilePolicy().size());
        if(files.capturedQueueMappingScope().empty()||*currentMapping!=files.capturedQueueMappingScope()
            ||!currentPolicy||!std::ranges::equal(*currentPolicy,files.capturedSavedFilePolicy())){continue;}
        mapping=std::move(*currentMapping);noSeeds=observation->wholeComplete;
      }else if(!regular){
        if(!row.saved.completedBytes||*row.saved.completedBytes<0||*row.saved.completedBytes>layout->bytes){continue;}
        const auto progress=core::projectSavedDndProgress(layout->bytes,row.saved.completedBytes,core::readSavedDndFacts(attrs));
        if(*row.saved.completedBytes==layout->bytes&&!progress.controllerNoDiskCompleteIncludingDnd){continue;}
        noSeeds=progress.controllerNoDiskCompleteIncludingDnd.value_or(false);
      }
      // Saved targets use the original no-DiskManager query preference;
      // active targets use the SAME accepted whole-complete sample. Neither
      // branch grants a piece/resume bit or any seeding/transfer authority.
      // Full32 input stays a reader policy; BEP5 queries always use original20.
      if(key.bytes().size()!=20){continue;}
      auto raw=storage::originalTorrentInfoSubject(doc);if(!raw){return std::unexpected(raw.error());}
      std::string scope;if(regular){append(scope,"saved-regular-http");}append(scope,std::to_string(profile->device));append(scope,std::to_string(profile->inode));append(scope,key.hex());append(scope,identity->selected==storage::OriginalSelectedHash::V1?"v1":"v2");append(scope,*raw);append(scope,noSeeds?"noseed1":"noseed0");append(scope,row.saved.torrentFile);
      append(scope,row.saved.saveDirectory);append(scope,row.saved.saveFile.value_or(""));
      for(auto name:{"networks","peersources","peersourcesdenied","pluginoptions"}){
        if(const auto* value=attrs->find(name)){auto encodedValue=core::encodeValue(*value,storage::compatibleConfigLimits());if(!encodedValue){return error(Code::InvalidFormat,"Scrape scope exceeds encoding bound");}append(scope,*encodedValue);}else{append(scope,"");}
      }
      if(const auto* az=doc.find("azureus_properties")){auto value=core::encodeValue(*az,storage::compatibleConfigLimits());if(!value){return error(Code::InvalidFormat,"Scrape source scope exceeds encoding bound");}append(scope,*value);}
      // Stopped publication keeps its raw dispatch policy, but its response
      // must belong to the same cached library generation as a later admission.
      const auto* cachedAttrs=!cached?nullptr:cached->find("attributes");
      const auto generation=detail::readMainlineLibraryGeneration(*savedRow,cachedAttrs?cachedAttrs:attrs);
      if(configured){
        if(!generation){continue;}
        if(generation->creationTime){append(scope,"created:"+std::to_string(*generation->creationTime));}
        if(generation->addedTime){append(scope,"added:"+std::to_string(*generation->addedTime));}
        append(scope,configured->size()==1?"single-configured-tracker":"ordered-configured-tracker-tiers");
        for(const auto& url:*configured){append(scope,url.url);if(configured->size()>1){append(scope,std::to_string(url.tier));}}
        if(configured->size()>1){
          for(const auto name:{"announce","announce-list"}){
            if(const auto* value=doc.find(name)){const auto bytes=core::encodeValue(*value,storage::compatibleConfigLimits());if(!bytes){return error(Code::InvalidFormat,"Tracker tier source exceeds bound");}append(scope,*bytes);}else{append(scope,"");}
          }
        }
      }
      if(observation){append(scope,regular?"active-regular-http":"active-mldht-scrape");append(scope,std::to_string(observation->admission));append(scope,mapping);}
      if(purpose==SavedTrackerPurpose::RegularUdp){append(scope,"regular-udp-v1");}
      if(purpose==SavedTrackerPurpose::RegularSavedTiers){append(scope,"regular-saved-tiers-v1");}
      if(purpose==SavedTrackerPurpose::ActiveSingleUdpTier){append(scope,"active-single-udp-tier-counts-v1");}
      if (publishedStopped) { append(scope, "published-stopped"); append(scope, std::to_string(publishedRow->second)); }
      auto hashed=digest(scope);if(!hashed){return error(Code::Io,observation?"Cannot authenticate managed Mainline scope":"Cannot authenticate saved Mainline scope");}
      std::string responseKey;std::vector<SavedMainlineTracker> trackers;
      if(configured){
        for(const auto& url:*configured){
          const auto runtimeUrl=history?existingTrackerRuntimeUrl(url.url):url.url;
          const auto ownerKey=detail::originalTrackerResponseKey(lease,*identity,*raw,runtimeUrl,generation);if(!ownerKey){return error(Code::Io,"Cannot bind configured tracker response");}
          trackers.push_back({url.url,*ownerKey,url.tier});
        }
        responseKey=trackers.front().responseKey;
      }
      const auto first=configured?configured->front().url:std::string{};
      if(trackers.size()==1){trackers.clear();} // Keep the established single-URL scope/API.
      const auto* resume=doc.find("resume");const auto* data=resume?resume->find("data"):nullptr;
      const auto* valid=data?data->find("valid"):nullptr;const auto* pieces=data?data->find("resume data"):nullptr;
      const bool httpTrackers=configured&&!configured->empty()&&std::ranges::all_of(*configured,[](const auto& tracker){
        return tracker.url.starts_with("http://")||tracker.url.starts_with("https://");
      });
      // The HTTP tracker uses the original selected 20-byte key for v1 and v2.
      const bool dormantPrivateSeed=regular&&!publishedStopped&&!observation&&metadata.priv()
          &&(identity->selected==storage::OriginalSelectedHash::V1||(!identity->full.v1&&httpTrackers));
      // This saved classification only enables listener observation after startup.
      // The managed owner independently authenticates and verifies payload at admission.
      const bool completeResume=dormantPrivateSeed&&row.saved.completedBytes==layout->bytes&&resume&&data&&unique(*resume)
          &&unique(*data)&&valid&&valid->type==Node::Type::Integer&&valid->integer==1
          &&pieces&&pieces->type==Node::Type::Bytes&&pieces->bytes.size()==static_cast<std::size_t>(metadata.num_pieces())
          &&!pieces->bytes.empty()&&std::ranges::all_of(pieces->bytes,[](char value){return value==1;});
      const bool pluginPeerSource=listIncludes(attrs->find("peersources"),"Plugin",true);
      result.push_back({key,identity->full,std::move(*hashed),noSeeds,observation?observation->admission:0,std::move(responseKey),first,std::move(trackers),dormantPrivateSeed,completeResume,publishedStopped,pluginPeerSource});
    }
    if (cache) {
      if (sourceStamp() != currentSourceStamp) {
        return error(Code::Conflict, "Saved tracker sources changed during background scan");
      }
      if (scanIdentity) {
        const auto current = files::stateStampAt(root, "active");
        if (!current || !*current || !files::sameStateDirectory(*scanIdentity, **current)) {
          return error(Code::Conflict, "Active state directory changed during background scan");
        }
      }
    }
    else{auto current=storage::ConfigFile::load(lease,"downloads.config");
      if(!current||current->recoverySource()!=storage::RecoverySource::Primary||current->document().originalBytes()!=librarySource->inventoryDocument->originalBytes()){return error(Code::Conflict,"Saved Mainline inventory changed while authenticating targets");}
    }
    // Commit memo updates only after the complete inventory/CAS succeeds.
    // An error or partial traversal must never turn unreadable state into a cached skip.
    if (indexCache && index != indexCache->index_) {
      indexCache->sourceStamp_ = cache ? *currentSourceStamp : std::string{};
      indexCache->index_ = index;
      indexCache->inventoryPruned_ = false;
    }
    if(cache&&!memoFailed){
      if(!cache->inventoryPruned_){
        std::erase_if(cache->entries_,[&](const auto& entry){return !index->positions.contains(entry.first.substr(0,entry.first.find(':')));});
        cache->inventoryPruned_=true;
      }
      for(auto& update:updates){if(cache->entries_.contains(update.key)||cache->entries_.size()<MaximumSavedScrapeTargets*5){cache->entries_.insert_or_assign(std::move(update.key),std::move(update.entry));}}
    }
    if(pendingMetadata){return error(Code::Busy,"Background tracker metadata scan is pending");}
    if (authenticatedInventoryHashes) { *authenticatedInventoryHashes = index->hashes; }
    return result;
  }catch(...){return error(Code::Io,"Cannot read saved Mainline scrape authority");}
}
std::int64_t QueuedMainlineScrapes::delayMillis(bool initial,std::uint32_t random)noexcept{
  return initial?60000+static_cast<std::int64_t>(random%60)*1000:1200000+static_cast<std::int64_t>(random%600)*1000;
}
bool QueuedMainlineScrapes::checkDue(std::int64_t now)noexcept{
  if(now<lastNow_){rows_.clear();active_.reset();activeKey_.clear();checkAt_=INT64_MAX;return false;}
  lastNow_=now;if(now<checkAt_){return false;}checkAt_=later(now,10000);return true;
}
std::expected<void,storage::Error> QueuedMainlineScrapes::reconcile(std::span<const SavedMainlineScrapeTarget> targets,
    std::int64_t now,std::uint32_t random){
  if(targets.size()>MaximumSavedScrapeTargets||now<0){return error(Code::InvalidFormat,"Invalid saved scrape target inventory");}
  std::set<std::string> incoming;
  for(const auto& target:targets){if(target.hash.bytes().size()!=20||target.scope.size()!=64||!incoming.insert(target.hash.hex()).second){return error(Code::InvalidFormat,"Ambiguous saved scrape target");}}
  // Eligible-target absence is not a manual acknowledgement: it may just
  // reflect a disabled route/source. Only explicit freshly read settlement
  // clears a tombstone. The cap counts outstanding unacknowledged revokes.
  if(revokedOverflow_){rows_.clear();return error(Code::Busy,"Mainline outstanding manual revocation bound");}
  std::map<std::string,Item> next;
  for(const auto& target:targets){
    const auto key=target.hash.hex();const auto revoked=revoked_.find(key);
    if(revoked!=revoked_.end()&&(revoked->second=="*"||revoked->second==target.scope)){continue;}
    auto old=rows_.find(key);
    if(old!=rows_.end()&&old->second.target.scope==target.scope){next.emplace(key,std::move(old->second));}
    else{next.emplace(key,Item{target,later(now,delayMillis(true,random++)),0,{}});}
  }
  rows_=std::move(next);return {};
}
std::optional<SavedMainlineScrapeTarget> QueuedMainlineScrapes::due(std::int64_t now)const{
  if(active_){return {};}
  const Item* earliest=nullptr;
  for(const auto& [key,row]:rows_){(void)key;if(row.due<=now&&(!earliest||row.due<earliest->due)){earliest=&row;}}
  return earliest?std::optional{earliest->target}:std::nullopt;
}
bool QueuedMainlineScrapes::started(const core::TorrentHash& hash,std::string_view scope,std::uint64_t round,std::int64_t wall){
  const auto found=rows_.find(hash.hex());
  if(active_||!round||wall<0||found==rows_.end()||found->second.target.scope!=scope){return false;}
  active_=round;activeKey_=hash.hex();activeScope_=scope;found->second.wall=wall;return true;
}
std::optional<SavedMainlineScrapeTarget> QueuedMainlineScrapes::activeTarget()const{
  const auto row=rows_.find(activeKey_);return active_&&row!=rows_.end()&&row->second.target.scope==activeScope_?std::optional{row->second.target}:std::nullopt;
}
void QueuedMainlineScrapes::completed(std::uint64_t round,const std::optional<MainlineDhtScrape>& result,
    const std::optional<SavedMainlineScrapeTarget>& fresh,std::int64_t now,std::uint32_t random,
    std::int64_t completedWallMillis){
  if(!active_||*active_!=round){return;}
  const auto found=rows_.find(activeKey_);
  if(found!=rows_.end()){
    auto& row=found->second;row.due=later(now,delayMillis(false,random));
    row.completedRound=round;
    if(fresh&&fresh->hash==row.target.hash&&fresh->full==row.target.full&&fresh->admission==row.target.admission&&fresh->scope==activeScope_
        &&row.target.scope==activeScope_&&result&&result->round==round
        &&std::equal(fresh->hash.bytes().begin(),fresh->hash.bytes().end(),reinterpret_cast<const std::byte*>(result->hash.data()))
        &&result->dialect==services::mainline_scrape::Dialect::OriginalBFse
        &&(result->summary.seeds>0||result->summary.peers>0)){
      row.value=MainlineScrapeEstimate{row.target.hash,row.target.scope,round,row.wall,result->summary,completedWallMillis};
    }else if(!fresh||fresh->scope!=activeScope_){row.value.reset();}
  }
  active_.reset();activeKey_.clear();activeScope_.clear();
}
void QueuedMainlineScrapes::revoke(const core::TorrentHash& hash)noexcept{
  try{
    const auto key=hash.hex();const auto row=rows_.find(key);
    if(!revoked_.contains(key)&&revoked_.size()==MaximumSavedScrapeTargets){revokedOverflow_=true;rows_.clear();return;}
    revoked_.insert_or_assign(key,row==rows_.end()?"*":row->second.target.scope);
    if(row!=rows_.end()){rows_.erase(row);}
    if(activeKey_==key){active_.reset();activeKey_.clear();activeScope_.clear();}
  }catch(...){revokedOverflow_=true;rows_.clear();active_.reset();activeKey_.clear();activeScope_.clear();}
}
bool QueuedMainlineScrapes::revoked(const core::TorrentHash& hash)const noexcept{
  try{return revokedOverflow_||revoked_.contains(hash.hex());}catch(...){return true;}
}
void QueuedMainlineScrapes::settled(const core::TorrentHash& hash){
  const auto key=hash.hex();revoked_.erase(key);rows_.erase(key);
  if(activeKey_==key){active_.reset();activeKey_.clear();activeScope_.clear();}
}
std::vector<MainlineScrapeEstimate> QueuedMainlineScrapes::estimates()const{
  std::vector<MainlineScrapeEstimate> result;for(const auto& [key,row]:rows_){(void)key;if(row.value){result.push_back(*row.value);}}return result;
}
std::optional<MainlineScrapeEstimate> QueuedMainlineScrapes::retainedEstimate(
    const core::TorrentHash& hash,std::uint64_t admission)const{
  const auto found=rows_.find(hash.hex());
  if(found==rows_.end()||found->second.target.admission!=admission||revoked(hash)){return {};}
  return found->second.value;
}
bool QueuedMainlineScrapes::Item::hasFreshTrackerlessEstimate(std::int64_t wallMillis) const noexcept {
  constexpr std::int64_t maximumAgeMillis=30*60*1000;
  return !target.admission&&target.trackerResponseKey.empty()&&value&&value->round==completedRound
      &&value->counts.responses>0&&value->startedWallMillis>0&&wallMillis>=value->startedWallMillis
      &&wallMillis-value->startedWallMillis<=maximumAgeMillis;
}
std::vector<MainlineScrapeEstimate> QueuedMainlineScrapes::queuedTrackerlessEstimates(std::int64_t wallMillis) const {
  std::vector<MainlineScrapeEstimate> result;
  for(const auto& [key,row]:rows_){(void)key;if(row.hasFreshTrackerlessEstimate(wallMillis)){result.push_back(*row.value);}}
  return result;
}
std::optional<MainlineScrapeEstimate> QueuedMainlineScrapes::queuedTrackerlessEstimate(
    const core::TorrentHash& hash,std::int64_t wallMillis) const {
  const auto row=rows_.find(hash.hex());
  return row!=rows_.end()&&row->second.hasFreshTrackerlessEstimate(wallMillis)?row->second.value:std::nullopt;
}
} // namespace biglybtc::engine
