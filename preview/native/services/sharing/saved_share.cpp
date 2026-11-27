// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../platform/utf8_path.hpp"
#include "state_directory_listing.hpp"
#include "saved_share.hpp"
#include "../tracker/tracker_transport.hpp"
#include "sharing_internal.hpp"
#include <QHostAddress>
#include <QString>
#include <openssl/evp.h>
#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>
#include <thread>
namespace biglybtc::sharing::detail {
namespace {
constexpr core::Limits ConfigLimits{16*1024*1024,16*1024*1024,200000,64};
bool uniqueSettings(const core::Node& root){if(root.type==core::Node::Type::Dictionary){std::set<std::string_view> keys;for(std::size_t n=0;n<root.children.size();n+=2){if(n+1>=root.children.size()||root.children[n].type!=core::Node::Type::Bytes||!keys.insert(root.children[n].bytes).second){return false;}}}return std::ranges::all_of(root.children,[](const auto& n){return uniqueSettings(n);});}
std::string bytes(const core::Node& root,std::string_view name,std::string fallback={}){const auto* n=root.find(name);if(!n){return fallback;}require(n->type==core::Node::Type::Bytes&&n->bytes.size()<=65536&&n->bytes.find('\0')==n->bytes.npos,Code::Unsupported,"Unsupported sharing text setting");return std::string(n->bytes);}
bool flag(const core::Node& root,std::string_view name,bool fallback){const auto* n=root.find(name);if(!n){return fallback;}require(n->type==core::Node::Type::Integer&&(n->integer==0||n->integer==1),Code::Unsupported,"Unsupported sharing boolean setting");return n->integer!=0;}
std::int64_t number(const core::Node& root,std::string_view name,std::int64_t fallback){const auto* n=root.find(name);if(!n){return fallback;}require(n->type==core::Node::Type::Integer,Code::Unsupported,"Unsupported sharing integer setting");return n->integer;}
std::string trim(std::string text){while(!text.empty()&&static_cast<unsigned char>(text.front())<=32){text.erase(0,1);}while(!text.empty()&&static_cast<unsigned char>(text.back())<=32){text.pop_back();}return text;}
QString utf8(std::string_view text){const auto result=QString::fromUtf8(text.data(),static_cast<qsizetype>(text.size()));require(result.toUtf8().toStdString()==text&&text.find('\0')==text.npos,Code::Unsupported,"Only lossless UTF8 share paths are supported");return result;}
std::string digest(std::string_view input,const EVP_MD* algorithm){std::array<unsigned char,EVP_MAX_MD_SIZE> out{};unsigned size=0;require(EVP_Digest(input.data(),input.size(),out.data(),&size,algorithm,nullptr)==1,Code::Io,"Digest unavailable");constexpr char hex[]="0123456789ABCDEF";std::string result;for(unsigned i=0;i<size;++i){result+=hex[out[i]>>4];result+=hex[out[i]&15];}return result;}
}
bool sameFile(const StateStamp& a, const StateStamp& b) noexcept { return io::sameStateSnapshot(a, b); }
bool sameDirectory(const StateStamp& a, const StateStamp& b) noexcept { return io::sameStateDirectory(a, b); }

namespace {
bool safeState(const StateStamp& file) {
  if (!file.owned) { return false; }
#ifndef _WIN32
  if (file.mode & 0002) { return false; }
#endif
  return true;
}
}

Named named(StateHandle parent, std::string name, std::size_t cap) {
  std::optional<std::size_t> maximum = cap;
#ifdef _WIN32
  if (name == ".azlock") { maximum.reset(); }
#endif
  auto snapshot = take(io::captureProfileFile(parent, name, maximum));
  if (!snapshot.stamp) { return Named{std::move(name), {}, {}, {}, false}; }
  require(safeState(*snapshot.stamp) && snapshot.stamp->size >= 0
      && static_cast<std::uint64_t>(snapshot.stamp->size) <= cap, Code::UnsafePath, "Unsafe sharing source inode or size");
#ifdef _WIN32
  // Mutations recheck the saved file identity against its name under the lease.
  snapshot.releaseWitness();
#endif
  return Named{std::move(name), snapshot.bytes.value_or(""), std::move(snapshot.descriptor), *snapshot.stamp, true};
}

Fd directoryAt(StateHandle parent, std::string_view name, bool create) {
  const auto leaf = platform::pathFromUtf8(name);
  auto opened = io::openDirectoryAt(parent, leaf);
  if (!opened && create && opened.error().code == Code::Missing) {
    opened = io::createStateDirectory(parent, std::string(name));
    if (!opened && opened.error().code == Code::Conflict) { opened = io::openDirectoryAt(parent, leaf); }
  }
  auto result = take(std::move(opened));
  const auto held = take(io::stateStamp(result.get()));
  const auto label = take(io::stateStampAt(parent, leaf));
  require(label && safeState(held) && sameDirectory(held, *label), Code::UnsafePath, "Unsafe sharing directory inode");
  return result;
}

Fd absoluteDirectory(const std::filesystem::path& path) { return take(io::openStatePathDirectory(path)); }

void actualProfile(const storage::ProfileLease& lease, const std::filesystem::path& path) {
  require(lease.valid(), Code::UnsafePath, "Actual held profile required");
  const auto opened = absoluteDirectory(path);
  const auto held = take(io::stateStamp(lease.directoryHandle()));
  const auto label = take(io::stateStamp(opened.get()));
  require(sameDirectory(held, label), Code::Conflict, "Profile namespace changed");
}
CatalogRead loadCatalog(const storage::ProfileLease& lease){
 auto primary=named(lease.directoryHandle(),"sharing.config",ConfigLimits.inputBytes),backup=named(lease.directoryHandle(),"sharing.config.bak",ConfigLimits.inputBytes),saving=named(lease.directoryHandle(),"sharing.config.saving",ConfigLimits.inputBytes);CatalogRead out;out.needsRecovery=saving.present;
 for(const auto* candidate:{&primary,&backup,&saving}){if(!candidate->present){continue;}auto values=readSharingValues(candidate->bytes);if(values){out.values=std::move(*values);out.sourceKind=candidate==&primary?storage::RecoverySource::Primary:candidate==&backup?storage::RecoverySource::Backup:storage::RecoverySource::Saving;out.needsRecovery=out.needsRecovery||out.sourceKind!=storage::RecoverySource::Primary;return out;}}
 require(!primary.present&&!backup.present&&!saving.present,Code::InvalidFormat,"No valid saved sharing candidate");auto empty=readSharingValues("d9:resourceslee");require(bool(empty),Code::InvalidFormat,"Empty sharing catalog failed");out.values=std::move(*empty);return out;
}
SharePolicy policy(const storage::ProfileLease& lease){
 auto file=named(lease.directoryHandle(),"biglybt.config",ConfigLimits.inputBytes),backup=named(lease.directoryHandle(),"biglybt.config.bak",ConfigLimits.inputBytes),saving=named(lease.directoryHandle(),"biglybt.config.saving",ConfigLimits.inputBytes);require(!saving.present&&(file.present||!backup.present),Code::Conflict,"Sharing settings need recovery");auto doc=core::Document::parse(file.present?file.bytes:"de",ConfigLimits);require(bool(doc),Code::InvalidFormat,"Invalid sharing settings");const auto& root=doc->root();require(root.type==core::Node::Type::Dictionary&&uniqueSettings(root),Code::InvalidFormat,"Ambiguous sharing settings dictionary");const auto protocol=tracker::sharingTrackerTransport(bytes(root,"Sharing Protocol","DHT"));
 require(protocol.has_value(),Code::Unsupported,"Configure and start an HTTP, HTTPS, or UDP tracker for sharing first");
 require(trim(bytes(root,"Sharing Torrent Version","1"))=="1"&&!flag(root,"Sharing Torrent Private",false)&&!flag(root,"Sharing Disable RCM",false),Code::Unsupported,"Only ordinary Public v1 sharing policy is supported");require(flag(root,"Sharing Network Selection Global",true),Code::Unsupported,"Share-specific network selection is not supported");require(flag(root,"Network Selection Default.Public",true)&&!flag(root,"Network Selection Default.I2P",false)&&!flag(root,"Network Selection Default.Tor",false),Code::Unsupported,"Sharing requires effective Public-only network defaults");const bool tls=*protocol==tracker::Transport::Https,udp=*protocol==tracker::Transport::Udp;
 require(bytes(root,tls?"Tracker Port SSL Backups":"Tracker Port Backups").empty(),Code::Unsupported,"Tracker backup announce endpoints are not supported");
 const auto* enabled=tls?"Tracker Port SSL Enable":udp?"Tracker Port UDP Enable":"Tracker Port Enable";
 require(flag(root,enabled,!tls&&!udp),Code::Unsupported,"The selected tracker protocol is disabled");
 const auto host=bytes(root,"Tracker IP");
 const auto port=number(root,tls?"Tracker Port SSL":"Tracker Port",tls?7000:6969);
 const QHostAddress numeric(QString::fromStdString(host));
 require(!numeric.isNull()&&numeric.toString().toStdString()==host&&port>0&&port<=65535,
     Code::Unsupported,"Sharing requires the actual configured numeric tracker endpoint");
 SharePolicy out;out.announce=tracker::trackerAnnounce(*protocol,host,static_cast<std::uint16_t>(port),
     udp&&flag(root,"Tracker Password Enable Torrent",false));out.comment=trim(bytes(root,"Sharing Torrent Comment"));out.extraHashes=flag(root,"Sharing Add Hashes",false);out.dhtBackup=flag(root,"Sharing Permit DHT",true);out.conversions=bytes(root,"File.Character.Conversions",std::string(compat::OriginalDefaultFilenameConversions));out.ignore=bytes(root,"File.Torrent.IgnoreFiles",std::string(compat::OriginalDefaultIgnoredTorrentFiles));const auto encoding=bytes(root,"File.Decoder.Default");require(encoding.empty()||encoding=="UTF-8"||encoding=="UTF8",Code::Unsupported,"Only UTF8 sharing creation is supported");return out;
}
Payload payload(const std::filesystem::path& source,core::SavedShareKind kind,const SharePolicy& policy,std::stop_token stop){
 require(kind==core::SavedShareKind::File||kind==core::SavedShareKind::Directory,Code::Unsupported,"Unsupported share kind");require(source.has_filename()&&source.filename()!="."&&source.filename()!="..",Code::UnsafePath,"Invalid share source");auto parent=absoluteDirectory(source.parent_path());Payload out;out.source=source;std::set<QString> ignore;std::size_t pos=0;for(;;){const auto end=policy.ignore.find(';',pos);const auto entry=trim(policy.ignore.substr(pos,end==std::string::npos?end:end-pos));if(!entry.empty()){ignore.insert(utf8(entry).toLower());}if(end==std::string::npos){break;}pos=end+1;}
 std::size_t files = 0, dirs = 0;
 std::function<std::string(StateHandle, const std::string&, const std::string&, unsigned)> scan;
 scan = [&](StateHandle directory, const std::string& name, const std::string& relative, unsigned depth) {
  require(!stop.stop_requested(), Code::Cancelled, "Share preparation cancelled");
  require(depth <= engine::CreateMaximumDepth && out.entries.size() < engine::CreateMaximumFiles + engine::CreateMaximumDirectories,
      Code::Unsupported, "Share tree exceeds creator limits");
  const auto decoded = utf8(name);
  const auto mapped = compat::originalFilenameComponent(name, policy.conversions);
  require(mapped && *mapped == name, Code::Unsupported, "Share filename conversion would change the existing payload path");
  const auto leaf = platform::pathFromUtf8(name);
  const auto before = take(io::stateStampAt(directory, leaf));
  require(before && (before->regular || before->directory), Code::UnsafePath,
      "Share source contains missing, symbolic or special entries");
  out.entries.push_back({relative, *before, before->directory});
  if (before->regular) {
    require(++files <= engine::CreateMaximumFiles && before->size >= 0, Code::Unsupported, "Share file limit exceeded");
    require(!ignore.contains(decoded.toLower()), Code::Unsupported, "This source contains an Original ignored filename unsupported by the current creator");
    require(static_cast<std::uint64_t>(before->size) <= engine::CreateMaximumPayloadBytes - out.bytes, Code::Unsupported,
        "Share byte limit exceeded");
    out.bytes += static_cast<std::uint64_t>(before->size);
    const auto modified = before->modified;
    require(modified.tv_sec >= std::numeric_limits<std::int64_t>::min() / 1000
        && modified.tv_sec < std::numeric_limits<std::int64_t>::max() / 1000, Code::Unsupported,
        "Share timestamp out of range");
    return name + ':' + std::to_string(static_cast<std::int64_t>(modified.tv_sec) * 1000 + modified.tv_nsec / 1000000)
        + ':' + std::to_string(before->size);
  }
  require(++dirs <= engine::CreateMaximumDirectories, Code::Unsupported, "Share directory limit exceeded");
  const auto child = take(io::openDirectoryAt(directory, leaf));
  require(sameFile(*before, take(io::stateStamp(child.get()))), Code::Conflict, "Share directory changed before scanning");
  const auto listed = take(io::listStateDirectoryNames(child.get(), engine::CreateMaximumFiles + engine::CreateMaximumDirectories + 2, stop));
  std::vector<std::string> names;
  for (const auto& entry : listed) {
    if (entry == "." || entry == "..") { continue; }
    auto item = platform::pathToUtf8(entry);
    utf8(item);
    names.push_back(std::move(item));
  }
  std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) {
    return QString::fromUtf8(a).compare(QString::fromUtf8(b), Qt::CaseSensitive) < 0;
  });
  std::string text;
  for (const auto& item : names) {
    const auto sub = scan(child.get(), item, relative.empty() ? item : relative + '/' + item, depth + 1);
    if (!sub.empty()) { text += ':'; text += sub; }
    require(text.size() <= 8 * 1024 * 1024, Code::Unsupported, "Share fingerprint text too large");
  }
  const auto current = take(io::stateStampAt(directory, leaf));
  require(current && sameFile(*before, *current) && sameFile(*before, take(io::stateStamp(child.get()))),
      Code::Conflict, "Share directory changed while scanning");
  return text;
 };
 const auto basename = platform::pathToUtf8(source.filename());
 const auto fingerprintText = scan(parent.get(), basename, kind == core::SavedShareKind::Directory ? std::string{} : basename, 0);
 require(!out.entries.empty()&&out.entries.front().directory==(kind==core::SavedShareKind::Directory),Code::Unsupported,"Chosen share kind does not match actual source");require(out.bytes>0,Code::Unsupported,"Zero-byte shares have no qualified verified-seed proof");auto fingerprint=originalShareFingerprint(fingerprintText);require(bool(fingerprint),Code::Io,"Original share fingerprint unavailable");out.fingerprint=std::move(*fingerprint);return out;
}
bool samePayload(const Payload& a,const Payload& b)noexcept{if(a.source!=b.source||a.bytes!=b.bytes||a.fingerprint!=b.fingerprint||a.entries.size()!=b.entries.size()){return false;}for(std::size_t i=0;i<a.entries.size();++i){if(a.entries[i].relative!=b.entries[i].relative||a.entries[i].directory!=b.entries[i].directory||!sameFile(a.entries[i].identity,b.entries[i].identity)){return false;}}return true;}
bool matchesSavedShareFingerprint(const SharingValues& values,const SharingValueRow& row,const Payload& current) noexcept {
  return row.selected.sourceIndex<values.source->records.size()
      && values.source->records[row.selected.sourceIndex].fingerprint==current.fingerprint;
}
Cache cache(const storage::ProfileLease& lease,std::string_view name){require(supportedShareCacheName(name),Code::UnsafePath,"Unsupported share cache path");const auto split=name.find('/');Cache out;out.shares=directoryAt(lease.directoryHandle(),"shares");out.directory=directoryAt(out.shares.get(),name.substr(0,split));out.sharesIdentity=take(io::stateStamp(out.shares.get()));out.directoryIdentity=take(io::stateStamp(out.directory.get()));out.file=named(out.directory.get(),std::string(name.substr(split+1)),32*1024*1024);require(out.file.present,Code::Missing,"Share torrent cache is missing");return out;}
std::string selectedRaw(const SharingValues& values,std::size_t index){const auto* list=values.source->source->find("resources");require(list&&index<list->children.size(),Code::Conflict,"Share row disappeared");const auto& node=list->children[index];return values.source->source->originalBytes().substr(node.begin,node.end-node.begin);}
std::string sha256(std::string_view input){return digest(input,EVP_sha256());}
} // namespace biglybtc::sharing::detail
namespace biglybtc::sharing {
struct SavedShareHandle::Impl {
 std::shared_ptr<const storage::ProfileLease> lease;std::filesystem::path profile;std::uint64_t session=0;std::thread::id worker;std::stop_token lifetime;bool revoked=false;
 SavedShareDescription description;std::optional<storage::TorrentIntakeMetadata> metadata;detail::SharePolicy policy;detail::Payload payload;detail::Cache cache;detail::Named lock;std::string row;
};
SavedShareHandle::SavedShareHandle(std::shared_ptr<Impl> value)noexcept:impl_(std::move(value)){}
SavedShareHandle::SavedShareHandle(SavedShareHandle&&)noexcept=default;SavedShareHandle& SavedShareHandle::operator=(SavedShareHandle&&)noexcept=default;SavedShareHandle::~SavedShareHandle()=default;
const SavedShareDescription& SavedShareHandle::description()const noexcept{return impl_->description;}
const storage::TorrentIntakeMetadata& SavedShareHandle::metadata()const noexcept{return *impl_->metadata;}
std::expected<SavedShareHandle,storage::Error> SavedShareHandle::read(const storage::ProfileLease& lease,const std::filesystem::path& path,std::uint64_t session,const SavedShareSelector& selected,std::uint64_t generation,std::stop_token lifetime){try{
 using namespace detail;
 require(session&&generation&&!lifetime.stop_requested(),Code::Cancelled,"Share owner is not current");
 auto access=take(lease.sourceAccess());
 require(access.observationsAllowed(),Code::Conflict,"Nested share source observation");
 actualProfile(lease,path);
 auto saved=loadCatalog(lease);
 require(!saved.needsRecovery,Code::Conflict,"Sharing catalog needs recovery");
 const auto found=std::ranges::find(saved.values.rows,selected,&SharingValueRow::selected);
 require(found!=saved.values.rows.end()&&found->removable,Code::Unsupported,"Selected saved share is unavailable");
 auto data=std::make_shared<Impl>();
 data->lease=take(lease.retain());
 data->profile=path;
 data->session=session;
 data->worker=std::this_thread::get_id();
 data->lifetime=lifetime;
 data->lock=named(lease.directoryHandle(),".azlock",4096);
 require(data->lock.present,Code::Conflict,"Actual profile lock namespace is missing");
 data->policy=policy(lease);
 data->payload=payload(platform::pathFromUtf8(selected.file),*found->kind,data->policy,lifetime);
 require(found->available||matchesSavedShareFingerprint(saved.values,*found,data->payload),Code::Conflict,"The non-persistent share changed and needs a new torrent");
 data->cache=cache(lease,selected.cacheFile);data->row=selectedRaw(saved.values,selected.sourceIndex);auto doc=core::Document::parse(data->cache.file.bytes);require(bool(doc),Code::InvalidFormat,"Malformed cached share torrent");const auto* info=doc->find("info"),*announce=doc->find("announce");require(info&&info->type==core::Node::Type::Dictionary&&!info->find("meta version")&&!info->find("file tree")&&info->find("pieces"),Code::Unsupported,"Only genuine pure-v1 share torrents are supported");require(announce&&announce->type==core::Node::Type::Bytes&&announce->bytes==data->policy.announce,Code::Unsupported,"Share announce endpoint differs from configured HTTP sharing policy");require(!info->find("az_salt")&&!doc->find("url-list")&&!doc->find("httpseeds"),Code::Unsupported,"Personal or external-seed sharing metadata is not supported");if(const auto* privacy=info->find("private")){require(privacy->type==core::Node::Type::Integer&&privacy->integer==0,Code::Unsupported,"Private share metadata is not supported");}if(const auto* tiers=doc->find("announce-list")){require(tiers->type==core::Node::Type::List,Code::InvalidFormat,"Invalid share tracker tiers");for(const auto& tier:tiers->children){require(tier.type==core::Node::Type::List,Code::InvalidFormat,"Invalid share tracker tier");for(const auto& url:tier.children){require(url.type==core::Node::Type::Bytes&&url.bytes==data->policy.announce,Code::Unsupported,"Share tracker tiers contain unowned endpoints");}}}
 auto metadata=take(storage::inspectTorrentIntake(path/"shares"/selected.cacheFile,{},data->policy.conversions));require(metadata.hash().hex()==digest(doc->originalBytes().substr(info->begin,info->end-info->begin),EVP_sha1()),Code::Conflict,"Share inspector did not observe the exact cached info bytes");const auto& layout=metadata.layout();require(layout.bytes>0&&static_cast<std::uint64_t>(layout.bytes)==data->payload.bytes&&layout.name==platform::pathToUtf8(data->payload.source.filename())&&layout.multifile==(*found->kind==core::SavedShareKind::Directory),Code::Conflict,"Cached share geometry does not match actual payload");std::map<std::string,std::int64_t> actualFiles;for(const auto& entry:data->payload.entries){if(!entry.directory){actualFiles.emplace(entry.relative,entry.identity.size);}}require(actualFiles.size()==layout.files.size(),Code::Conflict,"Cached share file set differs");for(const auto& file:layout.files){const auto f=actualFiles.find(file.path);require(!file.padding&&f!=actualFiles.end()&&f->second==file.bytes,Code::Conflict,"Cached share file path or size differs");}
 auto after=cache(lease,selected.cacheFile);require(sameDirectory(data->cache.sharesIdentity,after.sharesIdentity)&&sameDirectory(data->cache.directoryIdentity,after.directoryIdentity)&&sameFile(data->cache.file.identity,after.file.identity)&&data->cache.file.bytes==after.file.bytes,Code::Conflict,"Share cache changed during inspection");data->description={selected,data->payload.source,path/"shares"/selected.cacheFile,data->payload.source.parent_path(),*found->kind,metadata.hash(),data->policy.announce,generation};data->metadata.emplace(std::move(metadata));return SavedShareHandle(std::move(data));
}catch(const detail::Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Share source memory limit"});}}
std::expected<std::uint64_t,storage::Error> SavedShareHandle::current(const storage::ProfileLease& lease,std::uint64_t session)const{try{
 using namespace detail;require(impl_&&!impl_->revoked&&impl_->lease&&!impl_->lifetime.stop_requested()&&impl_->worker==std::this_thread::get_id()&&session==impl_->session&&lease.sharesOwnership(*impl_->lease),Code::Conflict,"Saved share owner/session is no longer current");auto access=take(lease.sourceAccess());require(access.observationsAllowed(),Code::Conflict,"Nested share source observation");actualProfile(lease,impl_->profile);auto actualLock=named(lease.directoryHandle(),".azlock",4096);require(actualLock.present&&sameFile(actualLock.identity,impl_->lock.identity),Code::Conflict,"Profile lock namespace changed");auto saved=loadCatalog(lease);require(!saved.needsRecovery,Code::Conflict,"Sharing catalog needs recovery");const SharingValueRow* selected=nullptr;for(const auto& row:saved.values.rows){if(row.selected.file==impl_->description.selected.file){require(!selected&&row.removable&&row.selected.cacheFile==impl_->description.selected.cacheFile,Code::Conflict,"Share identity changed or became ambiguous");selected=&row;}}require(selected&&selectedRaw(saved.values,selected->selected.sourceIndex)==impl_->row&&policy(lease)==impl_->policy,Code::Conflict,"Selected share or policy changed");auto actual=cache(lease,selected->selected.cacheFile);require(sameDirectory(impl_->cache.sharesIdentity,actual.sharesIdentity)&&sameDirectory(impl_->cache.directoryIdentity,actual.directoryIdentity)&&sameFile(impl_->cache.file.identity,actual.file.identity)&&impl_->cache.file.bytes==actual.file.bytes,Code::Conflict,"Selected share cache changed");require(samePayload(impl_->payload,payload(impl_->payload.source,impl_->description.kind,impl_->policy,impl_->lifetime)),Code::Conflict,"Actual shared payload changed");return access.revision();
}catch(const detail::Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Share source memory limit"});}}
std::expected<SavedShareHandle,storage::Error> SavedShareHandle::retainedCopy(const storage::ProfileLease& lease,std::uint64_t session)const{auto actual=current(lease,session);if(!actual){return std::unexpected(actual.error());}return SavedShareHandle(impl_);}
std::size_t SavedShareHandle::retainedBytes()const noexcept{return impl_&&!impl_->revoked?impl_->cache.file.bytes.size():0;}
void SavedShareHandle::revoke()noexcept{if(!impl_||impl_->revoked){return;}impl_->revoked=true;impl_->metadata.reset();impl_->lease.reset();impl_->cache=detail::Cache{};impl_->lock=detail::Named{};impl_->payload.entries.clear();}
} // namespace biglybtc::sharing
