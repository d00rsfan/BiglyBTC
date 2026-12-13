// SPDX-License-Identifier: GPL-2.0-or-later
#include "azureus_torrent.hpp"
#include "file_operation_io.hpp"
#include "biglybtc/torrent_intake_options.hpp"
#include "library_view.hpp"
#include "state_file_io.hpp"
#include "torrent_state.hpp"
#include "original_torrent_identity_lt.hpp"
#include <libtorrent/torrent_info.hpp>
#include <algorithm>
#include <map>
#include <set>
namespace biglybtc::engine {
namespace {
using storage::Error;using storage::ErrorCode;using core::Node;
std::unexpected<Error> error(const char* text){return std::unexpected(Error{ErrorCode::InvalidFormat,text});}
std::string stamp(storage::detail::StateHandle directory, const std::string& name) {
  const auto named = storage::detail::stateStampAt(directory, name);
  if (!named || !*named) { return {}; }
  const auto& snapshot = **named;
  if (!snapshot.regular || !snapshot.owned || snapshot.links != 1) { return {}; }
#ifdef _WIN32
  const auto witness = storage::detail::openStateWitness(directory, name);
  if (!witness || !storage::fileop::nonOwnerWritesBlocked(witness->get())) { return {}; }
  const auto held = storage::detail::stateStamp(witness->get());
  if (!held || !storage::detail::sameStateSnapshot(snapshot, *held)) { return {}; }
#else
  if ((snapshot.mode & 0002) != 0) { return {}; }
#endif
  return std::to_string(snapshot.device) + ':' + std::to_string(snapshot.inode)
      + ':' + std::to_string(snapshot.mode) + ':' + std::to_string(snapshot.size)
      + ':' + std::to_string(snapshot.modified.tv_sec) + ':' + std::to_string(snapshot.modified.tv_nsec)
      + ':' + std::to_string(snapshot.changed.tv_sec) + ':' + std::to_string(snapshot.changed.tv_nsec);
}
bool unique(const Node& value){if(value.type!=Node::Type::Dictionary||value.children.size()%2){return false;}std::set<std::string_view> keys;for(std::size_t i=0;i<value.children.size();i+=2){if(value.children[i].type!=Node::Type::Bytes||!keys.insert(value.children[i].bytes).second){return false;}}return true;}
std::optional<bool> boolean(const Node* node,bool fallback){if(!node){return fallback;}if(node->type!=Node::Type::Integer){return {};}return static_cast<std::uint32_t>(node->integer)!=0;}
bool acceptsAnnouncedPeers(const Node* attributes) {
  const auto* options = attributes ? attributes->find("pluginoptions") : nullptr;
  if (!options) { return true; }
  if (!unique(*options)) { return false; }
  const auto* tracker = options->find("azbpdhdtracker");
  return !tracker || (unique(*tracker) && boolean(tracker->find("enableannounce"), true).value_or(false));
}
std::optional<bool> listHas(const Node* node,std::string_view key,bool fallback){if(!node){return fallback;}if(node->type!=Node::Type::List||node->children.size()>16){return {};}
 bool found=false;for(const auto& item:node->children){if(item.type!=Node::Type::Bytes){return {};}found|=item.bytes==key;}return found;}
}
struct AzureusTorrentSources::Impl {
 std::shared_ptr<const storage::ProfileLease> lease;std::string baseStamp;std::size_t parses=0;
 std::shared_ptr<const storage::ConfigFile> config;std::optional<storage::LibrarySourceSnapshot> library;
 std::map<std::string,const storage::LibraryItem*> rows;std::set<std::string> duplicates,paused;
 std::map<std::string,const Node*> cache;
 struct Publication {
   PresenceGeneration generation;
   std::weak_ptr<std::atomic<bool>> live;
   bool enabled;
 };
 std::map<std::string,Publication> published;
 const std::int64_t started=std::chrono::duration_cast<std::chrono::milliseconds>(
     std::chrono::system_clock::now().time_since_epoch()).count();
 std::set<std::string> created;
 struct Metadata {
   std::string stamp;
   AzureusPresence presence=AzureusPresence::None;
   std::optional<std::int64_t> added;
   bool history=false,ready=false,allowed=false,decentralised=false,requested=false,acceptsPeers=false,passive=false;
   storage::OriginalFullInfoHashes full;
 };
 std::map<std::string,Metadata> metadata;
 std::map<std::string,AzureusSavedScrape> savedScrapeCandidates;
 std::string savedScrapeCursor;
 std::expected<const Metadata*,Error> inspect(const core::TorrentHash&,bool defaultDht);
 bool queuedOrPaused(const std::string& key,const storage::LibraryItem& row)const {
   return row.saved.startup==core::StartupState::Queued || paused.contains(key);
 }
 std::expected<void,Error> refresh(){
   const auto root=lease->directoryHandle();const auto configStamp=stamp(root,"biglybt.config"),inventoryStamp=stamp(root,"downloads.config");
   if(configStamp.empty()||inventoryStamp.empty()){return error("Current primary DHT tracker settings/inventory required");}
   const auto active = storage::detail::openStateDirectory(root, "active");
   if (!active) { return error("Original active-state directory unavailable"); }
   const auto cacheStamp = stamp(active->get(), "cache.dat");
   const auto next=configStamp+'|'+inventoryStamp+'|'+cacheStamp;
   if(next==baseStamp&&config&&library){return {};}
   auto cfg=storage::ConfigFile::load(*lease,"biglybt.config");auto source=storage::readLibrarySource(*lease);
   if(!cfg||!source||cfg->recoverySource()!=storage::RecoverySource::Primary||!unique(cfg->document().root())||source->view.cacheWarning){return error("Cannot authenticate current DHT tracker source");}
   if(stamp(root,"biglybt.config")!=configStamp||stamp(root,"downloads.config")!=inventoryStamp){return error("DHT tracker source changed while reading");}
   config=std::make_shared<storage::ConfigFile>(std::move(*cfg));library=std::move(*source);rows.clear();duplicates.clear();paused.clear();cache.clear();metadata.clear();
   for(const auto& row:library->view.items){if(row.saved.hash){const auto key=row.saved.hash->hex();if(!rows.emplace(key,&row).second){duplicates.insert(key);}}}
   for(const auto& row:library->view.pauses){paused.insert(row.hash.hex());}
   created.clear();
   if(const auto* list=config->document().find("my.created.torrents");list&&list->type==Node::Type::List){
     for(const auto& item:list->children){
       if(item.type!=Node::Type::Bytes||item.bytes.size()!=20){continue;}
       if(const auto hash=core::TorrentHash::parse(item.bytes)){created.insert(hash->hex());}
     }
   }
   std::erase_if(published,[&](const auto& entry){
     const auto row=rows.find(entry.first);
     return row==rows.end()||duplicates.contains(entry.first)||!row->second->saved.persistent||
         row->second->saved.creationTime!=entry.second.generation.creation;
   });
   // Keep the scan cursor across ordinary profile saves. Network operations
   // still revalidate the full identity and permissions before each effect.
   std::erase_if(savedScrapeCandidates,[&](const auto& entry){
     const auto row=rows.find(entry.first);
     if(row==rows.end()||duplicates.contains(entry.first)||!row->second->saved.persistent){return true;}
     const bool queued=queuedOrPaused(entry.first,*row->second);
     return entry.second.presence==AzureusPresence::None ? !queued :
         queued||row->second->saved.startup!=core::StartupState::Stopped;
   });
   if(library->cacheDocument){const auto* list=library->cacheDocument->document().find("state");if(list&&list->type==Node::Type::List){for(const auto& item:list->children){const auto* key=item.find("hash");if(key&&key->type==Node::Type::Bytes){const auto hash=core::TorrentHash::parse(key->bytes);if(hash){cache.insert_or_assign(hash->hex(),&item);}}}}}
   baseStamp=next;++parses;return {};
 }
};
AzureusTorrentSources::AzureusTorrentSources(std::unique_ptr<Impl> value):impl_(std::move(value)){}
AzureusTorrentSources::~AzureusTorrentSources()=default;
std::expected<std::unique_ptr<AzureusTorrentSources>,Error> AzureusTorrentSources::create(const storage::ProfileLease& lease){auto held=lease.retain();if(!held){return std::unexpected(held.error());}auto out=std::make_unique<Impl>();out->lease=std::move(*held);return std::unique_ptr<AzureusTorrentSources>(new AzureusTorrentSources(std::move(out)));}
std::size_t AzureusTorrentSources::parses()const noexcept{return impl_->parses;}
std::expected<bool,Error> AzureusTorrentSources::check(const AzureusTorrentTarget& target,bool withdrawing){
 return checkCurrent(target, withdrawing, false);
}
std::expected<bool,Error> AzureusTorrentSources::checkPeerDelivery(const AzureusTorrentTarget& target) {
 return checkCurrent(target, false, true);
}
std::expected<const AzureusTorrentSources::Impl::Metadata*,Error> AzureusTorrentSources::Impl::inspect(
    const core::TorrentHash& hash,bool defaultDht) {
 const auto key=hash.hex();
 const auto active = storage::detail::openStateDirectory(lease->directoryHandle(), "active");
 if (!active) { return nullptr; }
 const auto fileStamp = stamp(active->get(), key + ".dat");
 if (fileStamp.empty()) { return nullptr; }
 auto& memo=metadata[key];if(memo.stamp!=fileStamp||!memo.ready){
   auto store=storage::TorrentStateStore::open(*lease);if(!store){return std::unexpected(store.error());}auto state=store->load(*lease,hash);if(!state||state->recoveredBackup()){return nullptr;}
   auto document=state->document();const auto cached=cache.find(key);
   if(cached!=cache.end()){for(auto [from,to]:{std::pair{"attributes","attributes"},{"azp","azureus_properties"},{"azpp","azureus_private_properties"}}){if(const auto* field=cached->second->find(from)){auto encoded=core::encodeValue(*field,storage::compatibleConfigLimits());if(field->type!=Node::Type::Dictionary||!encoded||!document.replaceValue(to,std::move(*encoded))){return nullptr;}}}}
   const auto* subject=document.find("info");if(!unique(document.root())||!subject||!unique(*subject)){return nullptr;}
   libtorrent::error_code ec;const auto raw=document.serialize();libtorrent::torrent_info info(libtorrent::span<const char>(raw.data(),raw.size()),ec,libtorrent::from_span);if(ec){return nullptr;}
   const auto identity=storage::originalTorrentIdentityFromLibtorrent(document,info);
   if(!identity||!storage::validateOriginalTorrentKey(*identity,hash,true)||info.priv()){return nullptr;}
   const auto* attributes=document.find("attributes"),*properties=document.find("azureus_properties");
   if((attributes&&!unique(*attributes))||(properties&&!unique(*properties))){return nullptr;}
   const auto* networks=attributes?attributes->find("networks"):nullptr;
   const auto publicNetwork=listHas(networks,"Public",true),dht=listHas(attributes?attributes->find("peersources"):nullptr,"DHT",defaultDht),denied=listHas(attributes?attributes->find("peersourcesdenied"):nullptr,"DHT",false);
   const auto* announce=document.find("announce");const bool decentralised=announce&&announce->type==Node::Type::Bytes&&announce->bytes.starts_with("dht:");
   const auto backup=boolean(properties?properties->find("dht_backup_enable"):nullptr,true),requested=boolean(properties?properties->find("dht_backup_requested"):nullptr,false);
   memo.allowed=publicNetwork&&*publicNetwork&&dht&&denied&&backup&&requested
       &&(decentralised||(*backup&&*dht&&!*denied));
   memo.acceptsPeers = acceptsAnnouncedPeers(attributes);
   const auto& settings=config->document();
   const auto i2p=listHas(networks,"I2P",boolean(settings.find("Network Selection Default.I2P"),false).value_or(true));
   const auto tor=listHas(networks,"Tor",boolean(settings.find("Network Selection Default.Tor"),false).value_or(true));
   const auto publicDefault=boolean(settings.find("Network Selection Default.Public"),true);
   const bool publicOnly=hash.bytes().size()==20&&publicNetwork&&*publicNetwork&&
       (networks||publicDefault.value_or(false))&&i2p&&!*i2p&&tor&&!*tor&&dht&&*dht&&denied&&!*denied;
   const auto flags=core::originalDownloadFlags(attributes);
   const bool eligible=publicOnly&&flags&& !(*flags&core::OriginalMetadataDownloadFlag);
   memo.passive=eligible&&decentralised;
   memo.presence=AzureusPresence::None;
   const auto* parameters=attributes?attributes->find("parameters"):nullptr;
   const auto* added=parameters?parameters->find("stats.download.added.time"):nullptr;
   const bool validTime=(!parameters||unique(*parameters))&&
       (!added||(added->type==Node::Type::Integer&&added->integer>=0));
   memo.history=validTime&&memo.allowed&&flags&&!(*flags&core::OriginalMetadataDownloadFlag);
   memo.added=validTime&&added?std::optional{added->integer}:std::nullopt;
   if(const auto prior=published.find(key);prior!=published.end()&&validTime&&
       prior->second.generation.added!=memo.added){published.erase(prior);}
   const auto* cacheValue=attributes?attributes->find("scrapecache"):nullptr;
   const auto packed=cacheValue?static_cast<std::uint64_t>(cacheValue->integer):0;
   const bool small=!cacheValue||(cacheValue->type==Node::Type::Integer&&
       (cacheValue->integer==-1||((packed>>32)&0xffffff)+(packed&0xffffff)<=30));
   const auto onlyDht=boolean(settings.find("dhtplugin.track.only.decentralised"),false);
   if(validTime&&eligible&&(small||created.contains(key))&&memo.allowed&&(decentralised||onlyDht==false)){
     memo.presence=decentralised?AzureusPresence::Decentralised:AzureusPresence::Tracker;
   }
   memo.decentralised=decentralised;memo.requested=requested&&*requested;memo.full=identity->full;memo.ready=true;memo.stamp=fileStamp;++parses;
 }
 return &memo;
}
std::expected<bool,Error> AzureusTorrentSources::checkCurrent(
    const AzureusTorrentTarget& target, bool withdrawing, bool deliveringPeers) {
 if(!target.live||(!withdrawing&&!target.live->load())||!target.admission){return false;}
 if(!target.scrapeOnly&&target.presence!=AzureusPresence::None){return false;}
 if(target.scrapeOnly&&(withdrawing||deliveringPeers||target.subscriptionSeed||
     target.tcpPort||target.udpPort||target.seeding)){return false;}
 if(!target.scrapeOnly&&(!target.tcpPort||!target.udpPort)){return false;}
 auto access=impl_->lease->sourceAccess();if(!access){return std::unexpected(access.error());}auto fresh=impl_->refresh();if(!fresh){return std::unexpected(fresh.error());}
 const auto& config=impl_->config->document();const auto enabled=boolean(config.find("Plugin.DHT.dht.enabled"),true),defaultDht=boolean(config.find("Peer Source Selection Default.DHT"),true);
 if(!enabled||!*enabled||!defaultDht){return false;}
 const auto key=target.hash.hex();const auto row=impl_->rows.find(key);
 if(row==impl_->rows.end()||impl_->duplicates.contains(key)||!row->second->saved.persistent){return false;}
 if(target.scrapeOnly){
   const bool queued=impl_->queuedOrPaused(key,*row->second);
   if(!queued&&row->second->saved.startup!=core::StartupState::Stopped){return false;}
   const auto metadata=impl_->inspect(target.hash,*defaultDht);
   if(!metadata){return std::unexpected(metadata.error());}
   if(!*metadata||(*metadata)->full!=target.full){return false;}
   if(target.generation!=PresenceGeneration{row->second->saved.creationTime,(*metadata)->added}){return false;}
   if(queued){return (*metadata)->passive&&target.presence==AzureusPresence::None;}
   return target.presence!=AzureusPresence::None&&target.presence==(*metadata)->presence;
 }
 if(!withdrawing&&(impl_->paused.contains(key)||row->second->saved.startup==core::StartupState::Stopped)){return false;}
 const auto encryption=boolean(config.find("network.transport.encrypted.require"),false);if(!encryption||*encryption!=target.crypto){return false;}
 const auto* port=config.find("TCP.Listen.Port");if(port&&(port->type!=Node::Type::Integer||port->integer!=target.tcpPort)){return false;}
 const auto metadata=impl_->inspect(target.hash,*defaultDht);
 if(!metadata){return std::unexpected(metadata.error());}
 if(!*metadata){return false;}
 const auto& memo=**metadata;
 if (memo.full != target.full || !memo.allowed || (deliveringPeers && !memo.acceptsPeers)) { return false; }
 if(withdrawing||memo.decentralised||memo.requested){return true;}
 const auto offline=boolean(config.find("Plugin.DHT Tracker.dhttracker.tracknormalwhenoffline"),true),limited=boolean(config.find("Plugin.DHT Tracker.dhttracker.tracklimitedwhenonline"),true);
 if(!offline||!limited){return false;}if(!*offline||!target.trackerHealthy){return true;}
 return *limited&&target.swarmSize&&(*target.swarmSize<=16||target.selection%*target.swarmSize<16);
}

bool AzureusTorrentSources::permitsHistory(const core::TorrentHash& hash,
    const storage::OriginalFullInfoHashes& full,const PresenceGeneration& generation){
 const auto access=impl_->lease->sourceAccess();
 if(!access||!impl_->refresh()){return false;}
 const auto& config=impl_->config->document();
 const auto defaultDht=boolean(config.find("Peer Source Selection Default.DHT"),true);
 if(!defaultDht||!boolean(config.find("Plugin.DHT.dht.enabled"),true).value_or(false)){return false;}
 const auto key=hash.hex();
 const auto row=impl_->rows.find(key);
 if(row==impl_->rows.end()||impl_->duplicates.contains(key)||!row->second->saved.persistent||
     row->second->saved.creationTime!=generation.creation){return false;}
 const auto metadata=impl_->inspect(hash,*defaultDht);
 return metadata&&*metadata&&(*metadata)->history&&(*metadata)->full==full&&
     (*metadata)->added==generation.added;
}

std::expected<PresenceDecision,Error> AzureusTorrentSources::checkPresence(
    const AzureusTorrentTarget& target,PresenceOperation operation,
    const std::function<std::expected<void,storage::Error>()>& reserveVersion){
 if(target.presence==AzureusPresence::None||!target.scrapeOnly){return PresenceDecision::Denied;}
 const auto valid=check(target);
 if(!valid){return std::unexpected(valid.error());}
 if(!*valid){return PresenceDecision::Denied;}
 const auto key=target.hash.hex();
 const auto& settings=impl_->config->document();
 const auto proxy=boolean(settings.find("Enable.Proxy"),false);
 const auto socks=boolean(settings.find("Enable.SOCKS"),false);
 const bool enabled=proxy&&socks&&!(*proxy&&*socks);
 auto& published=impl_->published;
 if(operation==PresenceOperation::Publish){
   const auto at=published.find(key);
   return enabled&&at!=published.end()&&at->second.enabled&&at->second.live.lock()==target.live
       ?PresenceDecision::Allowed:PresenceDecision::Denied;
 }
 if(published.contains(key)){return PresenceDecision::Published;}
 if(!impl_->created.contains(key)){
   const auto* limit=settings.find("Plugin.DHT Tracker.dhttracker.presencepubmax");
   if(limit&&limit->type!=Node::Type::Integer){return PresenceDecision::Denied;}
   const auto maximum=limit?limit->integer:30;
   // Java checks the set size before adding, with a strict greater-than test.
   if(maximum>0&&published.size()>static_cast<std::uint64_t>(maximum)){return PresenceDecision::Capped;}
 }
 if(operation==PresenceOperation::Lookup){return PresenceDecision::Allowed;}
 if(operation!=PresenceOperation::Claim){return PresenceDecision::Denied;}
 if(enabled){
   if(!reserveVersion){return PresenceDecision::Denied;}
   const auto reserved=reserveVersion();
   if(!reserved){return std::unexpected(reserved.error());}
 }
 // A suppressed put still consumes the one presence opportunity for this download.
 published.emplace(key,Impl::Publication{target.generation,target.live,enabled});
 return enabled?PresenceDecision::Allowed:PresenceDecision::Suppressed;
}

std::expected<std::vector<AzureusSavedScrape>,Error> AzureusTorrentSources::savedScrapes() {
 const auto access=impl_->lease->sourceAccess();if(!access){return std::unexpected(access.error());}
 const auto fresh=impl_->refresh();if(!fresh){return std::unexpected(fresh.error());}
 const auto& settings=impl_->config->document();
 const auto enabled=boolean(settings.find("Plugin.DHT.dht.enabled"),true);
 const auto defaultDht=boolean(settings.find("Peer Source Selection Default.DHT"),true);
 if(!enabled.value_or(false)||!defaultDht){return std::vector<AzureusSavedScrape>{};}
 auto at=impl_->rows.upper_bound(impl_->savedScrapeCursor);
 if(at==impl_->rows.end()){at=impl_->rows.begin();}
 for(std::size_t examined=0;at!=impl_->rows.end()&&examined<64;++examined,++at){
   const auto& [key,row]=*at;
   impl_->savedScrapeCursor=key;
   if(!row->saved.hash||!row->saved.persistent||impl_->duplicates.contains(key)||
       (!impl_->queuedOrPaused(key,*row)&&row->saved.startup!=core::StartupState::Stopped)){
     impl_->savedScrapeCandidates.erase(key);
     continue;
   }
   const auto metadata=impl_->inspect(*row->saved.hash,*defaultDht);
   if(!metadata){return std::unexpected(metadata.error());}
   const bool queued=impl_->queuedOrPaused(key,*row);
   if(*metadata&&(queued?(*metadata)->passive:(*metadata)->presence!=AzureusPresence::None)){
     auto& candidates=impl_->savedScrapeCandidates;
     if(queued&&candidates.size()==MaximumAzureusTorrentTargets&&!candidates.contains(key)){
       const auto stopped=std::ranges::find_if(candidates,[](const auto& entry){
         return entry.second.presence!=AzureusPresence::None;
       });
       if(stopped!=candidates.end()){candidates.erase(stopped);}
     }
     if(candidates.size()<MaximumAzureusTorrentTargets||candidates.contains(key)){
       const bool own=!queued&&impl_->created.contains(key);
       impl_->savedScrapeCandidates.insert_or_assign(key,AzureusSavedScrape{
           queued?AzureusPresence::None:(*metadata)->presence,own,
           own&&row->saved.creationTime.value_or((*metadata)->added.value_or(0))>impl_->started,
           PresenceGeneration{row->saved.creationTime,(*metadata)->added},
           *row->saved.hash,(*metadata)->full});
     }
   }else{impl_->savedScrapeCandidates.erase(key);}
 }
 if(at==impl_->rows.end()){impl_->savedScrapeCursor.clear();}
 std::vector<AzureusSavedScrape> result;
 result.reserve(impl_->savedScrapeCandidates.size());
 for(const auto& [key,row]:impl_->savedScrapeCandidates){static_cast<void>(key);result.push_back(row);}
 return result;
}
}
