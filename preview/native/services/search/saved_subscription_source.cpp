// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../platform/utf8_path.hpp"
#include "search_numbers.hpp"
#include "biglybtc/library.hpp"
#include "saved_subscription_source.hpp"
#include "saved_subscription_seed.hpp"
#include "subscription_values.hpp"
#include "subscription_literal_filter.hpp"
#include "subscription_platform.hpp"
#include "subscription_automatic_values.hpp"
#include "subscription_association_values.hpp"
#include "encoded_document.hpp"
#include "original_identity_digest.hpp"
#include "subscription_store_internal.hpp"
#include "subscription_upgrade_values.hpp"
#include "saved_search_profile.hpp"
#include "library_http_trust.hpp"
#include <QCryptographicHash>
#include <QDateTime>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QRandomGenerator>
#include <QUrl>
#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <set>
#include <variant>
#include <thread>

namespace biglybtc::search {
namespace {
#include "rss_source_internal.inc"
namespace state = storage::detail;
using state::StateDescriptor;
using state::StateHandle;
constexpr std::string_view PendingWrite=".subscriptions-native-write";
E valueError(SubscriptionValueError error){switch(error){case SubscriptionValueError::Ambiguous:return E::Ambiguous;case SubscriptionValueError::Unsupported:return E::Unsupported;case SubscriptionValueError::Limit:return E::Limit;case SubscriptionValueError::Memory:return E::Memory;default:return E::Malformed;}}
const File* findFile(const std::vector<File>& files,std::string_view name){const auto p=std::ranges::find(files,name,&File::name);return p==files.end()?nullptr:&*p;}
std::expected<StateDescriptor, E> subscriptionDirectory(const storage::ProfileLease& lease, StateStamp& identity) {
  auto dir = state::openStateDirectory(lease.directoryHandle(), "subs");
  if (!dir) { return std::unexpected(E::Malformed); }
  const auto held = state::stateStamp(dir->get());
  const auto label = state::stateStampAt(lease.directoryHandle(), "subs");
  if (!held || !label || !*label || !sameDirectory(*held, **label)) { return std::unexpected(E::Malformed); }
  identity = *held;
  return std::move(*dir);
}
bool matchingBody(const core::Document& body,const core::Node& row,const SubscriptionSavedRow& saved){
  const auto* vuze=body.find("vuze");const auto* list=vuze?vuze->find("components"):nullptr;if(!list||list->type!=core::Node::Type::List||list->children.size()!=1){return false;}
  const auto* content=list->children[0].find("content");const auto* details=content?content->find("details"):nullptr;if(!details||!content){return false;}
  const auto identical=[](const core::Node& a,std::string_view x,const core::Node& b,std::string_view y){const auto* left=a.find(x);const auto* right=b.find(y);return left&&right&&left->type==core::Node::Type::Bytes&&right->type==core::Node::Type::Bytes&&left->bytes==right->bytes;};
  const auto* size=content->find("size");const auto* expected=row.find("sig_data_size");if(!identical(*content,"hash",row,"hash")||!identical(*content,"sig",row,"sig")||!size||!expected||size->type!=core::Node::Type::Integer||expected->type!=core::Node::Type::Integer||size->integer!=expected->integer||size->integer<=0||size->integer>4*1024*1024){return false;}
  // Existing local Original bodies are bencoded. Bind the actual stored signed
  // details bytes/hash/size as well as the local metadata; never rewrite them.
  const auto detailBytes=body.originalBytes().substr(details->begin,details->end-details->begin);
  const auto actualHash=QCryptographicHash::hash(QByteArray::fromStdString(detailBytes),QCryptographicHash::Sha1).toStdString();
  const auto* storedHash=content->find("hash");if(!storedHash||storedHash->bytes!=actualHash||size->integer!=static_cast<std::int64_t>(detailBytes.size())){return false;}
  const int anonymous=saved.anonymous?1:0;
  if(!integer(*details,"az_version",1,1,1)||
      !integer(*details,"is_anonymous",anonymous,anonymous,0)){return false;}
  const auto& selected=saved.selected;
  const auto* singleton=details->find("sin_details");if(selected.singletonKey){const auto* key=singleton?singleton->find("key"):nullptr;return key&&key->type==core::Node::Type::Bytes&&key->bytes==*selected.singletonKey;}return !singleton;
}
#include "subscription_store_internal.inc"
#include "subscription_upgrade_journal.inc"
#include "subscription_discovery_journal.inc"

std::expected<void,E> prepareVersionedSeed(StateHandle directory,const std::string& leaf,std::string_view payload) {
  auto existing=named(directory,leaf,MetaBytes);
  if(!existing) { return std::unexpected(existing.error()); }
  if(existing->present) {
    if(existing->bytes!=payload||!stillNamed(directory,*existing)) { return std::unexpected(E::SourceChanged); }
    return {};
  }
  const auto staging=leaf+".saving";
  auto staged=named(directory,staging,MetaBytes);
  if(!staged) { return std::unexpected(staged.error()); }
  if(!staged->present) {
    auto written=writePrivate(directory,staging,payload);
    if(!written) { return written; }
    staged=named(directory,staging,MetaBytes);
  }
  if(!staged||!staged->present||staged->bytes!=payload||!stillNamed(directory,*staged)) {
    return std::unexpected(E::SourceChanged);
  }
#ifdef _WIN32
  staged->witness.releaseWitness();
#endif
  if(!state::publishStateFile(directory,staging,leaf,state::InvalidStateHandle,false,&*staged->witness.stamp)
      ||!state::syncStateDirectory(directory)) { return std::unexpected(E::SourceChanged); }
  return {};
}

bool subscriptionSeedWritePending(StateHandle root) {
  if (pendingSubscriptionUpgrade(root)) { return true; }
  for(const auto* marker:{"subscriptions.config.saving",PendingWrite.data(),
      ".subscriptions-native-write.bak",".subscriptions-native-write.saving"}) {
    const auto pending=state::stateStampAt(root,marker);
    if(!pending||*pending) { return true; }
  }
  return false;
}

bool eligibleSubscriptionSeed(const core::Node& row,SubscriptionSeedNetwork network) {
  const int anonymous=network==SubscriptionSeedNetwork::I2P?1:0;
  return integer(row,"subscribed",1,1,0)&&!row.find("sin_details")
      &&integer(row,"is_anonymous",anonymous,anonymous,0);
}

bool eligibleSingletonPublication(const core::Node& row,SubscriptionSeedNetwork network) {
  const int anonymous=network==SubscriptionSeedNetwork::I2P?1:0;
  return row.find("sin_details")&&integer(row,"version",1,1,0)&&integer(row,"subscribed",1,1,0)
      &&integer(row,"is_public",1,1,0)&&integer(row,"is_anonymous",anonymous,anonymous,0);
}

struct VersionedSeedAccess {
  std::filesystem::path& directory;
  std::shared_ptr<const StateDescriptor>& directoryHandle;
  bool& ddbTransferAllowed;
  std::optional<SavedSubscriptionUpgradeProbe>& upgrade;
  std::vector<SavedSubscriptionAssociationPublication>& associations;
  SubscriptionSeedFile operation;
};

bool publicAssociationTorrent(StateHandle active,StateHandle torrents,const core::TorrentHash& hash,
    std::size_t& remainingBytes) {
  constexpr std::size_t metainfoLimit=32*1024*1024;
  const auto maximum=std::min(remainingBytes,metainfoLimit);
  if(maximum==0){return false;}
  const core::Limits limits{maximum,maximum,2000000,128};
  const auto matches=[&hash](const core::Document& document){
    const auto* info=document.find("info");
    if(!info||!storage::isPublicOriginalTorrentInfo(*info)){return false;}
    const auto identity=storage::digestOriginalTorrentIdentity(document);
    return identity&&identity->originalKey==hash;
  };
  if(active!=state::InvalidStateHandle){
    auto file=named(active,hash.hex()+".dat",maximum);
    if(!file){return false;}
    if(file->present){
      const auto storedBytes=file->bytes.size();
      const bool gzip=file->bytes.starts_with("\x1f\x8b");
      const auto decoded=storage::EncodedDocument::parse(std::move(file->bytes),limits);
      // A corrupt gzip may have decompressed up to the per-file limit.
      if(!decoded){
        remainingBytes-=gzip?maximum:storedBytes;
        return false;
      }
      remainingBytes-=std::max(storedBytes,decoded->document().originalBytes().size());
      return matches(decoded->document());
    }
  }
  if(torrents==state::InvalidStateHandle){return false;}
  auto archive=named(torrents,hash.hex()+".torrent",maximum);
  if(!archive||!archive->present){return false;}
  remainingBytes-=archive->bytes.size();
  const auto document=core::Document::parse(std::move(archive->bytes),limits);
  return document&&matches(*document);
}

std::expected<std::vector<SavedSubscriptionAssociationPublication>,E> associationPublications(
    StateHandle root,const core::Node& row,std::uint32_t version,const QByteArray& shortId) {
  std::vector<SavedSubscriptionAssociationPublication> result;
  const auto* associations=row.find("assoc");
  if (!associations||!integer(row,"is_public",1,1,0)) { return result; }
  const auto* fixedRandom=row.find("rand");
  if (!fixedRandom||fixedRandom->type!=core::Node::Type::Integer||associations->type!=core::Node::Type::List) {
    return std::unexpected(E::Malformed);
  }
  if (associations->children.size()>4096) { return std::unexpected(E::Limit); }
  SubscriptionAssociationHint hint;
  if (shortId.size()!=static_cast<qsizetype>(hint.shortId.size())) { return std::unexpected(E::Malformed); }
  std::ranges::copy(shortId,hint.shortId.begin());
  hint.version=version;
  hint.fixedRandom=static_cast<std::uint8_t>(fixedRandom->integer);
  const auto wire=encodeSubscriptionAssociationHint(hint);
  if (!wire) { return std::unexpected(E::Unsupported); }

  const auto active=state::openStateDirectory(root,"active");
  const auto torrents=state::openStateDirectory(root,"torrents");
  std::size_t remainingBytes=64*1024*1024;
  std::set<std::string_view> localHashes;
  if(const auto* local=row.find(detail::LocalAssociationKey)){
    if(local->type!=core::Node::Type::List){return std::unexpected(E::Malformed);}
    if(local->children.size()>4096){return std::unexpected(E::Limit);}
    for(const auto& item:local->children){
      const auto* hash=item.find("h");
      if(!hash||hash->type!=core::Node::Type::Bytes||hash->bytes.size()!=20){
        return std::unexpected(E::Malformed);
      }
      localHashes.insert(hash->bytes);
    }
  }
  std::set<std::string_view> hashes;
  result.reserve(associations->children.size());
  for (auto item=associations->children.rbegin();item!=associations->children.rend();++item) {
    const auto* rawHash=item->find("h");
    const auto* when=item->find("w");
    if (!rawHash||rawHash->type!=core::Node::Type::Bytes||rawHash->bytes.size()!=20||
        !when||when->type!=core::Node::Type::Integer||!hashes.emplace(rawHash->bytes).second) {
      return std::unexpected(E::Malformed);
    }
    const auto hash=core::TorrentHash::parse(rawHash->bytes);
    if (!hash) { return std::unexpected(E::Malformed); }
    if(localHashes.contains(rawHash->bytes)
        ||!publicAssociationTorrent(active?active->get():state::InvalidStateHandle,
            torrents?torrents->get():state::InvalidStateHandle,*hash,remainingBytes)){continue;}
    auto key=subscriptionAssociationKey(*hash);
    if (!key) { return std::unexpected(E::Unsupported); }
    result.push_back({key->dht,*wire,std::move(key->application)});
  }
  return result;
}

std::expected<std::optional<SavedSubscriptionSeed>,E> subscriptionSeedFromProfile(
    const storage::ProfileLease& lease,const storage::ProfileSourceAccess& access,
    std::string_view key,SubscriptionSeedKey kind,SubscriptionSeedNetwork network,
    std::int64_t creationSeconds,std::optional<VersionedSeedAccess> versioned,
    std::vector<SavedSubscriptionAssociationPublication>* associations=nullptr) try {
  if(key.size()!=20||creationSeconds<0) { return std::unexpected(E::Malformed); }
  if(!lease.authorizesObservation(access)) { return std::unexpected(E::SourceChanged); }
  const auto root=lease.directoryHandle();
  if(subscriptionSeedWritePending(root)) { return std::unexpected(E::SourceChanged); }
  auto config=named(root,"subscriptions.config",MetaBytes);
  if(!config) { return std::unexpected(config.error()); }
  if(!config->present) { return std::optional<SavedSubscriptionSeed>{}; }
  auto settings=named(root,"biglybt.config",MetaBytes);
  if(!settings) { return std::unexpected(settings.error()); }
  const bool checkTransfer=kind==SubscriptionSeedKey::DdbLookup||(versioned&&network==SubscriptionSeedNetwork::I2P);
  bool transferEnabled=checkTransfer;
  if(checkTransfer&&settings->present){
    const auto configured=core::Document::parse(settings->bytes,ConfigLimits);
    const bool valid=configured&&configured->root().type==core::Node::Type::Dictionary&&unique(configured->root());
    if (!valid&&kind==SubscriptionSeedKey::DdbLookup) { return std::unexpected(E::Malformed); }
    transferEnabled=valid&&integer(configured->root(),"Plugin.DHT.dht.torrent_xfer.enable",1,1,1);
  }
  if (kind==SubscriptionSeedKey::DdbLookup&&!transferEnabled) {
    return std::optional<SavedSubscriptionSeed>{};
  }
  const auto catalog=core::Document::parse(config->bytes,ConfigLimits);
  if(!catalog||!unique(catalog->root())) { return std::unexpected(E::Malformed); }
  const auto* list=catalog->find("subs");
  if(!list||list->type!=core::Node::Type::List) { return std::unexpected(E::Malformed); }
  if(list->children.size()>4096) { return std::unexpected(E::Limit); }
  const core::Node* selected=nullptr;
  for(const auto& row:list->children) {
    const auto* hash=row.find("hash");
    if(!bytes(hash,20)||hash->bytes.size()!=20) { continue; }
    if(kind==SubscriptionSeedKey::Publication) {
      if(hash->bytes!=key) { continue; }
    }else{
      const auto hashBytes=QByteArrayView(hash->bytes.data(),static_cast<qsizetype>(hash->bytes.size()));
      const auto digest=QCryptographicHash::hash(hashBytes,QCryptographicHash::Sha1);
      if(std::string_view(digest.constData(),static_cast<std::size_t>(digest.size()))!=key) { continue; }
    }
    if(selected) { return std::unexpected(E::Ambiguous); }
    selected=&row;
  }
  if(!selected||!eligibleSubscriptionSeed(*selected,network)) {
    return std::optional<SavedSubscriptionSeed>{};
  }
  const auto* publicKey=selected->find("public_key");
  if(!bytes(publicKey,49)||publicKey->bytes.size()<25) { return std::unexpected(E::Malformed); }
  const auto publicBytes=QByteArrayView(publicKey->bytes.data(),static_cast<qsizetype>(publicKey->bytes.size()));
  const auto shortId=QCryptographicHash::hash(publicBytes,QCryptographicHash::Sha1).first(10);
  const auto stem=shortId.toHex().toUpper().toStdString();
  StateStamp directoryIdentity;
  auto subs=subscriptionDirectory(lease,directoryIdentity);
  if(!subs) { return std::unexpected(subs.error()); }
  auto body=named(subs->get(),stem+".biglybt",MetaBytes);
  if(!body) { return std::unexpected(body.error()); }
  if(!body->present) { return std::optional<SavedSubscriptionSeed>{}; }
  auto seed=makeSubscriptionSeed(*selected,body->bytes,creationSeconds);
  if(!seed) { return std::unexpected(E::Malformed); }
  const auto currentDirectory=state::stateStampAt(root,"subs");
  if(!currentDirectory||!*currentDirectory||!sameDirectory(**currentDirectory,directoryIdentity)
      ||!stillNamed(root,*config)||!stillNamed(root,*settings)||!stillNamed(subs->get(),*body)
      ||subscriptionSeedWritePending(root)) {
    return std::unexpected(E::SourceChanged);
  }
  if(versioned) {
    auto path=state::stateDirectoryPath(subs->get());
    if(!path) { return std::unexpected(E::SourceChanged); }
    if(versioned->operation==SubscriptionSeedFile::Prepare) {
      const auto prepared=prepareVersionedSeed(subs->get(),seed->fileName,body->bytes);
      if(!prepared) { return std::unexpected(prepared.error()); }
      versioned->directoryHandle=std::make_shared<const StateDescriptor>(std::move(*subs));
    }else{
      const auto existing=named(subs->get(),seed->fileName,MetaBytes);
      if(!existing) { return std::unexpected(existing.error()); }
      if(!existing->present||existing->bytes!=body->bytes||!stillNamed(subs->get(),*existing)) {
        return std::unexpected(E::SourceChanged);
      }
    }
    versioned->directory=std::move(*path);
    versioned->ddbTransferAllowed=transferEnabled;
    if (network==SubscriptionSeedNetwork::I2P&&seed->presence) {
      auto records=associationPublications(root,*selected,seed->presence->version,shortId);
      if (records) { versioned->associations=std::move(*records); }
      const auto& held=versioned->associations;
      if (!held.empty()&&!selected->find("private_key")&&integer(*selected,"hupv",0,0x00ffffff,0)) {
        const auto* prompted=selected->find("hupv");
        SavedSubscriptionUpgradeProbe probe;
        probe.publicKey=publicKey->bytes;
        probe.minimumVersion=std::max(seed->presence->version,prompted?static_cast<std::uint32_t>(prompted->integer):0U);
        const auto count=std::min<std::size_t>(held.size(),16);
        probe.associations.reserve(count);
        for (std::size_t index=0;index<count;++index) {
          probe.associations.push_back(held[index].dhtKey);
        }
        versioned->upgrade=std::move(probe);
      }
    }
  }
  if (associations&&seed->presence) {
    auto published=associationPublications(root,*selected,seed->presence->version,shortId);
    if (!published) { return std::unexpected(published.error()); }
    *associations=std::move(*published);
  }
  return std::optional{SavedSubscriptionSeed{std::move(*seed),std::move(body->bytes),std::string(publicKey->bytes)}};
} catch(const std::bad_alloc&) { return std::unexpected(E::Memory); }
} // namespace

namespace {
std::expected<void,E> writeI2pSubscriptionUpgrade(const storage::ProfileLease& lease,
    const I2pSubscriptionUpgrade& update,std::optional<std::string> newDefinition) try {
  const auto access=lease.sourceAccess(true);
  if (!access||!lease.authorizesMutation(*access)) { return std::unexpected(E::Lease); }
  const auto root=lease.directoryHandle();
  if (subscriptionSeedWritePending(root)||!storage::requireNoPendingSubscriptionAcquisition(lease)) {
    return std::unexpected(E::SourceChanged);
  }
  auto signedWire=encodeSubscriptionPresence(update.presence,0);
  if (!signedWire||!verifySubscriptionPresence(*signedWire,update.publicKey,update.presence.version)) {
    return std::unexpected(E::Malformed);
  }
  const auto publicKey=QByteArrayView(update.publicKey.data(),static_cast<qsizetype>(update.publicKey.size()));
  const auto leaf=QCryptographicHash::hash(publicKey,QCryptographicHash::Sha1).first(10).toHex().toUpper().toStdString()+".biglybt";
  StateStamp stamp;
  auto subs=subscriptionDirectory(lease,stamp);
  if (!subs) { return std::unexpected(subs.error()); }
  const auto config=named(root,"subscriptions.config",MetaBytes);
  auto configBackup=named(root,"subscriptions.config.bak",MetaBytes);
  const auto definition=named(subs->get(),leaf,MetaBytes);
  auto definitionBackup=named(subs->get(),leaf+".bak",MetaBytes);
  const auto saving=named(subs->get(),leaf+".saving",MetaBytes);
  if (!config||!config->present||!configBackup||!definition||!definition->present||!definitionBackup||!saving||saving->present) {
    return std::unexpected(E::SourceChanged);
  }
  const auto values=planI2pSubscriptionUpgrade(config->bytes,definition->bytes,newDefinition,update);
  if (!values||values->definitionName!=leaf) { return std::unexpected(E::Malformed); }
  if (!newDefinition&&values->configuration==config->bytes) { return {}; }
  const auto observed=state::stateStampAt(root,"subs");
  if (!observed||!*observed||!sameDirectory(**observed,stamp)||!stillNamed(root,*config)||
      !stillNamed(root,*configBackup)||!stillNamed(subs->get(),*definition)||!stillNamed(subs->get(),*definitionBackup)||
      !stillNamed(subs->get(),*saving)||subscriptionSeedWritePending(root)) {
    return std::unexpected(E::SourceChanged);
  }
  const UpgradeIntent intent{config->bytes,definition->bytes,std::move(newDefinition),
      fileDigest(*configBackup),fileDigest(*definitionBackup),update};
#ifdef _WIN32
  // The recovery pass verifies these bytes again and opens its own witnesses.
  // NTFS replacement can refuse to rename over an open backup.
  configBackup->witness.releaseWitness();
  definitionBackup->witness.releaseWitness();
#endif
  auto journal=publishSubscriptionDefinitionIntent(root,serializeUpgrade(intent,*signedWire));
  if (!journal) { return std::unexpected(journal.error()); }
  return recoverUpgrade(lease,intent,*journal);
} catch (const std::bad_alloc&) { return std::unexpected(E::Memory); }
} // namespace

std::expected<void,E> installI2pSubscriptionUpgrade(const storage::ProfileLease& lease,
    const I2pSubscriptionUpgrade& update,std::string newDefinition) {
  return writeI2pSubscriptionUpgrade(lease,update,std::move(newDefinition));
}

std::expected<void,E> rememberI2pSubscriptionUpgrade(const storage::ProfileLease& lease,
    const I2pSubscriptionUpgrade& update) {
  return writeI2pSubscriptionUpgrade(lease,update,std::nullopt);
}

namespace {
std::expected<void,E> writeDiscoveredSubscription(const storage::ProfileLease& lease,
    const storage::ProfileSourceAccess& access,DiscoveryPublication publication,std::string definition,
    std::optional<std::int32_t> platformPopularity,bool anonymous) try {
  if (!lease.authorizesMutation(access)) { return std::unexpected(E::Lease); }
  const auto root=lease.directoryHandle();
  if (subscriptionSeedWritePending(root)||!storage::requireNoPendingSubscriptionAcquisition(lease)) {
    return std::unexpected(E::SourceChanged);
  }

  const auto primary=named(root,"subscriptions.config",MetaBytes);
  auto backup=named(root,"subscriptions.config.bak",MetaBytes);
  if (!primary||!backup||(!primary->present&&backup->present)) { return std::unexpected(E::SourceChanged); }
  DiscoveryIntent intent{std::move(publication),std::move(definition),
      primary->present?std::optional{primary->bytes}:std::nullopt,fileDigest(*backup),{},
      std::max<std::int64_t>(0,QDateTime::currentMSecsSinceEpoch()),
      std::bit_cast<std::int32_t>(QRandomGenerator::system()->generate()),platformPopularity,anonymous};
  const auto planned=planDiscovery(intent);
  if (!planned) { return std::unexpected(planned.error()); }
  if (planned->alreadyPresent) { return {}; }

  const auto existing=state::stateStampAt(root,"subs");
  if (!existing) { return std::unexpected(E::SourceChanged); }
  if (!*existing&&!state::createStateDirectory(root,"subs")) { return std::unexpected(E::SourceChanged); }
  StateStamp stamp;
  auto subs=subscriptionDirectory(lease,stamp);
  if (!subs||!stamp.owned||(*existing&&!sameDirectory(**existing,stamp))) { return std::unexpected(E::SourceChanged); }
  intent.directoryIdentity=discoveryDirectoryIdentity(stamp);
  const auto bodyAbsentOrExact=[&](const File& body,const File& previous,const File& saving) {
    return !saving.present&&discoveryPreimage(intent.definition)(body,previous,saving);
  };
  if (!checkUpgradeFile(subs->get(),planned->definitionName,bodyAbsentOrExact)||
      !stillNamed(root,*primary)||!stillNamed(root,*backup)||subscriptionSeedWritePending(root)) {
    return std::unexpected(E::SourceChanged);
  }
  const auto encoded=serializeDiscovery(intent);
  if (!encoded) { return std::unexpected(encoded.error()); }
#ifdef _WIN32
  backup->witness.releaseWitness();
#endif
  auto journal=publishSubscriptionDefinitionIntent(root,*encoded);
  if (!journal) { return std::unexpected(journal.error()); }
  return recoverDiscovery(lease,intent,*journal);
} catch (const std::bad_alloc&) { return std::unexpected(E::Memory); }

std::expected<std::string,E> singletonEngineJson(const storage::ProfileLease& lease,
    const SingletonSubscriptionPublication& source) {
  const auto url=QUrl(QString::fromUtf8(source.url),QUrl::StrictMode);
  if (!url.isValid()||url.host().isEmpty()||!url.userInfo().isEmpty()||
      (url.scheme()!=QStringLiteral("https")&&url.scheme()!=QStringLiteral("http"))) {
    return std::unexpected(E::Unsupported);
  }
  const auto host=url.host().toLower();
  if ((!source.anonymous&&host.endsWith(QStringLiteral(".i2p")))||host.endsWith(QStringLiteral(".onion"))) {
    return std::unexpected(E::Unsupported);
  }
  const auto file=named(lease.directoryHandle(),"metasearch.config",MetaBytes);
  if (!file) { return std::unexpected(file.error()); }
  std::optional<core::Document> catalog;
  const core::Node* entries=nullptr;
  if (file->present) {
    auto decoded=core::Document::parse(file->bytes,ConfigLimits);
    if (!decoded) { return std::unexpected(E::Malformed); }
    catalog.emplace(std::move(*decoded));
    entries=catalog->find("engines");
    if (!entries||entries->type!=core::Node::Type::List) { return std::unexpected(E::Malformed); }
  }
  auto* random=QRandomGenerator::system();
  std::optional<qint64> engineId;
  for (int attempt=0;attempt<64;++attempt) {
    const auto id=qint64{INT32_MAX}+random->bounded(static_cast<quint32>(INT32_MAX));
    if (!entries||std::ranges::none_of(entries->children,[&](const auto& row) {
          return integer(row,"id",id,id,-1);
        })) {
      engineId=id;
      break;
    }
  }
  if (!engineId) { return std::unexpected(E::Ambiguous); }
  std::string uid(10,'\0');
  for (auto& byte:uid) { byte=static_cast<char>(random->bounded(256)); }
  const auto engine=bDictionary({{"az_version","i5e"},{"id",bInteger(*engineId)},{"l1_map","le"},{"l2_map","le"},
      {"last_updated",bInteger(QDateTime::currentMSecsSinceEpoch())},{"name",bString(source.name)},
      {"pref_count","3:0.0"},{"rank_bias","3:1.0"},{"select_rec","i1e"},{"selected","i0e"},{"source","i3e"},
      {"type","i4e"},{"uid",bString(uid)},{"update_url_check_secs","i0e"},{"version","i1e"},
      {"web.auth_method","11:transparent"},{"web.auto_date","i0e"},{"web.date_format",bString("EEE, d MMM yyyy HH:mm:ss Z")},
      {"web.maps","le"},{"web.needs_auth","i0e"},{"web.required_cookies","le"},
      {"web.search_url_format",bString(source.url)},{"web.time_zone","3:GMT"}});
  QJsonArray days;
  for (int day=1;day<=7;++day) { days.append(QString::number(day)); }
  const QJsonObject schedule{{QStringLiteral("interval"),source.checkIntervalMinutes},{QStringLiteral("days"),days}};
  const QJsonObject embedded{{QString::number(*engineId),QJsonObject{{QStringLiteral("content"),
      QString::fromLatin1(QByteArray::fromStdString(engine).toBase64())}}}};
  const QJsonObject json{{QStringLiteral("engine_id"),*engineId},{QStringLiteral("search_term"),QString{}},
      {QStringLiteral("filters"),QJsonObject{}},{QStringLiteral("options"),QJsonObject{}},
      {QStringLiteral("schedule"),schedule},{QStringLiteral("engines"),embedded}};
  return QJsonDocument(json).toJson(QJsonDocument::Compact).toStdString();
}
} // namespace

std::expected<void,E> installDiscoveredSubscription(const storage::ProfileLease& lease,
    const DiscoveredSubscriptionPublication& publication,std::string definition,bool anonymous) {
  const auto access=lease.sourceAccess(true);
  if (!access) { return std::unexpected(E::Lease); }
  return writeDiscoveredSubscription(lease,*access,publication,std::move(definition),std::nullopt,anonymous);
}

std::expected<void,E> installPlatformSubscription(const storage::ProfileLease& lease,
    const std::array<char,10>& shortId,std::string_view reply,bool anonymous) {
  auto entry=parseSubscriptionPlatformReply(shortId,reply,anonymous);
  if (!entry) { return std::unexpected(entry.error()); }
  const auto access=lease.sourceAccess(true);
  if (!access) { return std::unexpected(E::Lease); }
  return writeDiscoveredSubscription(lease,*access,entry->publication,std::move(entry->definition),entry->popularity,anonymous);
}

std::expected<void,E> installSingletonSubscription(const storage::ProfileLease& lease,
    const SingletonSubscriptionPublication& publication) try {
  const auto access=lease.sourceAccess(true);
  if (!access||!lease.authorizesMutation(*access)) { return std::unexpected(E::Lease); }
  const auto engine=singletonEngineJson(lease,publication);
  if (!engine) { return std::unexpected(engine.error()); }
  auto signedDefinition=signSingletonSubscription(publication,*engine);
  if (!signedDefinition) { return std::unexpected(E::Malformed); }
  return writeDiscoveredSubscription(lease,*access,LocalSingletonIdentity{signedDefinition->shortId,std::move(signedDefinition->privateKey)},
      std::move(signedDefinition->definition),std::nullopt,publication.anonymous);
} catch (const std::bad_alloc&) { return std::unexpected(E::Memory); }

std::expected<void,E> subscribeDiscoveredSubscription(const storage::ProfileLease& lease,
    const SavedSubscriptionSelector& selected,bool anonymous) try {
  const auto access=lease.sourceAccess(true);
  if (!access||!lease.authorizesMutation(*access)) { return std::unexpected(E::Lease); }
  const auto root=lease.directoryHandle();
  if (subscriptionSeedWritePending(root)||!storage::requireNoPendingSubscriptionAcquisition(lease)) {
    return std::unexpected(E::SourceChanged);
  }
  auto configuration=storage::ConfigFile::load(lease,"subscriptions.config",ConfigLimits);
  if (!configuration||configuration->recoverySource()!=storage::RecoverySource::Primary) {
    return std::unexpected(E::SourceChanged);
  }
  const auto index=parseSubscriptionIndex(configuration->document().originalBytes());
  if (!index||selected.sourceIndex>=index->rows.size()) { return std::unexpected(E::Ambiguous); }
  const auto& row=index->rows[selected.sourceIndex];
  if (row.selected!=selected||row.anonymous!=anonymous||
      (row.issue&&*row.issue!=SubscriptionValueError::Unsupported)) { return std::unexpected(E::Ambiguous); }
  if (row.subscribed) { return {}; }

  auto& source=configuration->document();
  const auto& list=*source.find("subs");
  const auto& entry=list.children[selected.sourceIndex];
  const std::string_view original=source.originalBytes();
  auto changed=core::Document::parse(std::string(original.substr(entry.begin,entry.end-entry.begin)),ConfigLimits);
  if (!changed||!changed->replaceValue("subscribed","i1e")) { return std::unexpected(E::Malformed); }
  const auto leaf=QByteArray::fromStdString(selected.shortId).toHex().toUpper().toStdString()+".biglybt";
  StateStamp stamp;
  auto subs=subscriptionDirectory(lease,stamp);
  if (!subs) { return std::unexpected(subs.error()); }
  const auto body=named(subs->get(),leaf,MetaBytes);
  if (!body||!body->present) { return std::unexpected(E::SourceChanged); }
  const auto validDefinition=[&] {
    if (!selected.singletonKey) {
      const auto seed=makeSubscriptionSeed(changed->root(),body->bytes,0);
      return seed&&seed->anonymous==anonymous&&seed->presence.has_value();
    }
    std::array<char,10> shortId;
    const auto* privateKey=changed->find("private_key");
    if (selected.shortId.size()!=shortId.size()||!bytes(privateKey,25,true)) { return false; }
    std::ranges::copy(selected.shortId,shortId.begin());
    const auto publicKey=verifySingletonSubscription(shortId,body->bytes,privateKey->bytes,anonymous);
    return publicKey&&*publicKey==selected.publicKey;
  };
  const auto observed=state::stateStampAt(root,"subs");
  if (!validDefinition()||!observed||!*observed||!sameDirectory(**observed,stamp)
      ||!stillNamed(subs->get(),*body)) { return std::unexpected(E::SourceChanged); }
  auto replacement=std::string(original.substr(list.begin,entry.begin-list.begin));
  replacement+=changed->serialize();
  replacement+=original.substr(entry.end,list.end-entry.end);
  if (!source.replaceValue("subs",replacement)||!configuration->save(lease)) { return std::unexpected(E::SourceChanged); }
  return {};
} catch (const std::bad_alloc&) { return std::unexpected(E::Memory); }

std::expected<void,E> recoverI2pSubscriptionUpgrade(const storage::ProfileLease& lease) try {
  if (!lease.valid()) { return std::unexpected(E::Lease); }
  const auto root=lease.directoryHandle();
  if (!pendingSubscriptionUpgrade(root)) { return {}; }
  const auto access=lease.sourceAccess(true);
  if (!access||!lease.authorizesMutation(*access)) { return std::unexpected(E::Lease); }
  if (!storage::requireNoPendingSubscriptionAcquisition(lease)) { return std::unexpected(E::SourceChanged); }
  for (const auto* suffix:{"",".bak",".saving"}) {
    const auto pending=state::stateStampAt(root,std::string(PendingWrite)+suffix);
    if (!pending||*pending) { return std::unexpected(E::SourceChanged); }
  }
  const std::string leaf(PendingSubscriptionUpgrade);
  auto journal=named(root,leaf,UpgradeJournalBytes);
  auto staging=named(root,leaf+".saving",UpgradeJournalBytes);
  if (!journal||!staging||(journal->present&&staging->present)) { return std::unexpected(E::SourceChanged); }
  if (!journal->present) {
    if (!unlinkOwned(root,*staging)||!state::syncStateDirectory(root)) { return std::unexpected(E::SourceChanged); }
    return {};
  }
  const auto document=core::Document::parse(journal->bytes,{UpgradeJournalBytes,MetaBytes,64,4});
  if (!document) { return std::unexpected(E::Malformed); }
  const auto* schema=document->find("schema");
  if (bytes(schema,128,true)&&(schema->bytes==DiscoverySchema||schema->bytes==PlatformDiscoverySchema||
      schema->bytes==PublicDiscoverySchema||schema->bytes==SingletonDiscoverySchema)) {
    const auto intent=parseDiscovery(*document,schema->bytes);
    if (!intent) { return std::unexpected(intent.error()); }
    return recoverDiscovery(lease,*intent,*journal);
  }
  const auto intent=parseUpgrade(*document);
  if (!intent) { return std::unexpected(intent.error()); }
  return recoverUpgrade(lease,*intent,*journal);
} catch (const std::bad_alloc&) { return std::unexpected(E::Memory); }

bool hasPendingI2pSubscriptionUpgrade(const storage::ProfileLease& lease) {
  return pendingSubscriptionUpgrade(lease.directoryHandle());
}

std::expected<std::vector<SavedSubscriptionSeedCandidate>,E> savedSubscriptionSeedCandidates(
    const storage::ProfileLease& lease,SubscriptionSeedNetwork network,bool includeSingletonPublications) try {
  const auto access=lease.sourceAccess();
  const auto root=lease.directoryHandle();
  if(!access||!access->observationsAllowed()||subscriptionSeedWritePending(root)) {
    return std::unexpected(E::SourceChanged);
  }
  std::vector<SavedSubscriptionSeedCandidate> result;
  const auto config=named(root,"subscriptions.config",MetaBytes);
  if(!config) { return std::unexpected(config.error()); }
  if(!config->present) { return result; }
  const auto catalog=core::Document::parse(config->bytes,ConfigLimits);
  if(!catalog||!unique(catalog->root())) { return std::unexpected(E::Malformed); }
  const auto* list=catalog->find("subs");
  if(!list||list->type!=core::Node::Type::List) { return std::unexpected(E::Malformed); }
  if(list->children.size()>4096) { return std::unexpected(E::Limit); }

  std::set<std::string_view> seen,duplicates;
  for(const auto& row:list->children) {
    const auto* hash=row.find("hash");
    if(!bytes(hash,20)||hash->bytes.size()!=20) { continue; }
    if(!seen.emplace(hash->bytes).second) { duplicates.emplace(hash->bytes); }
    const bool singleton=includeSingletonPublications&&eligibleSingletonPublication(row,network);
    if(!singleton&&!eligibleSubscriptionSeed(row,network)) { continue; }
    const auto* publicKey=row.find("public_key");
    if(!bytes(publicKey,49)||publicKey->bytes.size()<25) { continue; }
    SavedSubscriptionSeedCandidate seed{};
    std::ranges::copy(hash->bytes,seed.hash.begin());
    seed.publicKey=publicKey->bytes;
    seed.singleton=singleton;
    const auto* popularity=row.find("pop");
    seed.popularity=popularity&&popularity->type==core::Node::Type::Integer?popularity->integer:-1;
    result.push_back(std::move(seed));
  }
  std::erase_if(result,[&](const auto& seed){return duplicates.contains({seed.hash.data(),seed.hash.size()});});
  if(!stillNamed(root,*config)||subscriptionSeedWritePending(root)) { return std::unexpected(E::SourceChanged); }
  return result;
} catch(const std::bad_alloc&) { return std::unexpected(E::Memory); }

std::expected<std::optional<SavedSingletonSubscriptionPresence>,E> readSavedSingletonSubscriptionPresence(
    const storage::ProfileLease& lease,const storage::ProfileSourceAccess& access,std::string_view publicationHash,
    SubscriptionSeedNetwork network,std::int64_t publicationNonce) try {
  using Missing=std::optional<SavedSingletonSubscriptionPresence>;
  if (publicationHash.size()!=20) { return std::unexpected(E::Malformed); }
  const auto root=lease.directoryHandle();
  if (!lease.authorizesObservation(access)||subscriptionSeedWritePending(root)) { return std::unexpected(E::SourceChanged); }
  const auto config=named(root,"subscriptions.config",MetaBytes);
  if (!config) { return std::unexpected(config.error()); }
  if (!config->present) { return Missing{}; }
  const auto catalog=core::Document::parse(config->bytes,ConfigLimits);
  const auto* rows=catalog?catalog->find("subs"):nullptr;
  if (!rows||rows->type!=core::Node::Type::List||!unique(catalog->root())) { return std::unexpected(E::Malformed); }
  if (rows->children.size()>4096) { return std::unexpected(E::Limit); }
  const core::Node* selected=nullptr;
  for (const auto& row:rows->children) {
    const auto* hash=row.find("hash");
    if (!bytes(hash,20)||hash->bytes!=publicationHash) { continue; }
    if (selected) { return std::unexpected(E::Ambiguous); }
    selected=&row;
  }
  if (!selected||!eligibleSingletonPublication(*selected,network)) { return Missing{}; }
  const auto* singleton=selected->find("sin_details");
  const auto* key=singleton->find("key");
  const auto* publicKey=selected->find("public_key");
  const auto* privateKey=selected->find("private_key");
  if (!unique(*selected)||singleton->type!=core::Node::Type::Dictionary||!unique(*singleton)||
      !bytes(key,4096,true)||!bytes(publicKey,49,true)||!bytes(privateKey,25,true)) { return std::unexpected(E::Malformed); }
  if (std::ranges::any_of(rows->children,[&](const auto& candidate) {
        if (&candidate==selected) { return false; }
        const auto* other=candidate.find("sin_details");
        const auto* otherKey=other?other->find("key"):nullptr;
        return otherKey&&otherKey->type==core::Node::Type::Bytes&&otherKey->bytes==key->bytes;
      })) { return std::unexpected(E::Ambiguous); }
  const auto sid=QCryptographicHash::hash(QByteArrayView(key->bytes.data(),key->bytes.size()),QCryptographicHash::Sha1).first(10);
  SubscriptionAssociationHint hint;
  hint.version=1;
  std::ranges::copy(sid,hint.shortId.begin());
  const bool anonymous=network==SubscriptionSeedNetwork::I2P;
  StateStamp directoryIdentity;
  auto subs=subscriptionDirectory(lease,directoryIdentity);
  if (!subs) { return std::unexpected(subs.error()); }
  const auto body=named(subs->get(),sid.toHex().toUpper().toStdString()+".biglybt",MetaBytes);
  if (!body) { return std::unexpected(body.error()); }
  if (!body->present) { return Missing{}; }
  const auto verified=verifySingletonSubscription(hint.shortId,body->bytes,privateKey->bytes,anonymous);
  if (!verified||*verified!=publicKey->bytes) { return std::unexpected(E::Malformed); }

  const auto stored=core::Document::parse(body->bytes,ConfigLimits);
  const auto* vuze=stored?stored->find("vuze"):nullptr;
  const auto* components=vuze?vuze->find("components"):nullptr;
  const auto* content=components&&components->children.size()==1?components->children.front().find("content"):nullptr;
  const auto* signedDetails=content?content->find("details"):nullptr;
  const auto* details=signedDetails?signedDetails->find("sin_details"):nullptr;
  const auto* hash=content?content->find("hash"):nullptr;
  const auto* sig=content?content->find("sig"):nullptr;
  const auto* size=content?content->find("size"):nullptr;
  const auto* selectedSig=selected->find("sig");
  const auto* selectedSize=selected->find("sig_data_size");
  const auto* name=details?details->find("name"):nullptr;
  const auto* interval=details?details->find("ci"):nullptr;
  const auto* signedKey=details?details->find("key"):nullptr;
  if (!bytes(hash,20)||hash->bytes!=publicationHash||!details||!unique(*details)||
      !bytes(signedKey,4096,true)||signedKey->bytes!=key->bytes||!bytes(sig,64,true)||!bytes(selectedSig,64,true)||
      sig->bytes!=selectedSig->bytes||!size||!selectedSize||selectedSize->type!=core::Node::Type::Integer||
      size->integer!=selectedSize->integer||(name&&!bytes(name,256))||(interval&&interval->type!=core::Node::Type::Integer)) {
    return std::unexpected(E::Malformed);
  }
  const auto rawInterval=interval?static_cast<std::int32_t>(static_cast<std::uint32_t>(interval->integer)):-1;
  auto publication=encodeSingletonSubscriptionPublication({std::string(key->bytes),
      name?std::string(name->bytes):"(Anonymous)",rawInterval,anonymous,hint.shortId},publicationNonce);
  const auto dhtKey=subscriptionPublicationDhtKey(hint);
  const auto currentDirectory=state::stateStampAt(root,"subs");
  if (!currentDirectory||!*currentDirectory||!sameDirectory(**currentDirectory,directoryIdentity)||
      !stillNamed(root,*config)||!stillNamed(subs->get(),*body)||subscriptionSeedWritePending(root)) {
    return std::unexpected(E::SourceChanged);
  }
  if (!publication||!dhtKey) { return std::unexpected(E::Unsupported); }
  auto directory=state::stateDirectoryPath(subs->get());
  if (!directory) { return std::unexpected(E::SourceChanged); }
  auto associations=associationPublications(root,*selected,hint.version,sid);
  if (!associations) { return std::unexpected(associations.error()); }
  auto applicationKey="subscription:publish:"+sid.toHex().toUpper().toStdString()+":1";
  return std::optional{SavedSingletonSubscriptionPresence{*dhtKey,std::move(applicationKey),std::move(*publication),
      std::move(*directory),std::make_shared<const StateDescriptor>(std::move(*subs)),std::move(*associations)}};
} catch (const std::bad_alloc&) { return std::unexpected(E::Memory); }

std::expected<std::vector<SavedSubscriptionAssociationPublication>,E> savedSubscriptionAssociationPublications(
    const storage::ProfileLease& lease,const storage::ProfileSourceAccess& access,
    std::string_view key,SubscriptionSeedNetwork network,std::int64_t creationSeconds) {
  std::vector<SavedSubscriptionAssociationPublication> result;
  auto current=subscriptionSeedFromProfile(lease,access,key,SubscriptionSeedKey::Publication,network,
      creationSeconds,std::nullopt,&result);
  if (!current) { return std::unexpected(current.error()); }
  if (!*current) {
    auto singleton=readSavedSingletonSubscriptionPresence(lease,access,key,network,0);
    if (!singleton) { return std::unexpected(singleton.error()); }
    if (*singleton) { return std::move((**singleton).associations); }
  }
  return result;
}

std::expected<std::optional<SavedSubscriptionSeed>,SavedRssSourceError> readSavedSubscriptionSeed(
    const storage::ProfileLease& lease,std::string_view key,SubscriptionSeedKey kind,SubscriptionSeedNetwork network,
    std::int64_t creationSeconds) {
  const auto access=lease.sourceAccess();
  if(!access) { return std::unexpected(E::SourceChanged); }
  return readSavedSubscriptionSeed(lease,*access,key,kind,network,creationSeconds);
}

std::expected<std::optional<SavedSubscriptionSeed>,SavedRssSourceError> readSavedSubscriptionSeed(
    const storage::ProfileLease& lease,const storage::ProfileSourceAccess& access,std::string_view key,
    SubscriptionSeedKey kind,SubscriptionSeedNetwork network,std::int64_t creationSeconds) {
  return subscriptionSeedFromProfile(lease,access,key,kind,network,creationSeconds,std::nullopt);
}

std::expected<std::optional<PreparedSubscriptionSeed>,SavedRssSourceError> resolveVersionedSubscriptionSeed(
    const storage::ProfileLease& lease,std::string_view publicationHash,SubscriptionSeedNetwork network,
    std::int64_t creationSeconds,SubscriptionSeedFile operation) {
  const auto access=lease.sourceAccess(operation==SubscriptionSeedFile::Prepare);
  if(!access) { return std::unexpected(E::SourceChanged); }
  return resolveVersionedSubscriptionSeed(lease,*access,publicationHash,network,creationSeconds,operation);
}

std::expected<std::optional<PreparedSubscriptionSeed>,SavedRssSourceError> resolveVersionedSubscriptionSeed(
    const storage::ProfileLease& lease,const storage::ProfileSourceAccess& access,std::string_view publicationHash,
    SubscriptionSeedNetwork network,std::int64_t creationSeconds,SubscriptionSeedFile operation) {
  if (operation==SubscriptionSeedFile::Prepare && !lease.authorizesMutation(access)) {
    return std::unexpected(E::SourceChanged);
  }
  std::filesystem::path directory;
  std::shared_ptr<const StateDescriptor> directoryHandle;
  bool ddbTransferAllowed=false;
  std::optional<SavedSubscriptionUpgradeProbe> upgrade;
  std::vector<SavedSubscriptionAssociationPublication> associations;
  auto checked=subscriptionSeedFromProfile(lease,access,publicationHash,SubscriptionSeedKey::Publication,network,
      creationSeconds,VersionedSeedAccess{directory,directoryHandle,ddbTransferAllowed,upgrade,associations,operation});
  if(!checked) { return std::unexpected(checked.error()); }
  if(!*checked) { return std::optional<PreparedSubscriptionSeed>{}; }
  return std::optional{PreparedSubscriptionSeed{
      std::move((**checked).metainfo),std::move(directory),std::move(directoryHandle),ddbTransferAllowed,
      std::move(upgrade),std::move(associations),std::move((**checked).publicKey)}};
}

struct SavedSubscriptionSourceSnapshot::Impl {
  std::shared_ptr<const storage::ProfileLease> lease;
  std::filesystem::path profile;
  std::uint64_t session=0;
  std::thread::id worker;
  StateStamp directoryIdentity{},subsIdentity{};
  StateDescriptor subs;
  std::vector<File> rootFiles,subFiles;
  std::optional<detail::SubscriptionAutomaticPolicyValues> automaticPolicy;
  SubscriptionIndex index;
  SubscriptionResults stored;
  std::shared_ptr<const SubscriptionNumericFilter> numericFilter;
  std::shared_ptr<const SubscriptionLiteralFilter> literalFilter;
  SubscriptionRssDescription description;
  std::string resultsName;
  std::expected<void,E> stable(const storage::ProfileLease& caller)const{
    if(pendingSubscriptionUpgrade(caller.directoryHandle())){return std::unexpected(E::SourceChanged);}
    const auto root = directory(caller, profile);
    const auto held = state::stateStamp(subs.get());
    const auto label = state::stateStampAt(caller.directoryHandle(), "subs");
    if (!root || !sameDirectory(*root, directoryIdentity) || !held || !label || !*label
        || !sameDirectory(*held, subsIdentity) || !sameDirectory(**label, subsIdentity)) {
      return std::unexpected(E::SourceChanged);
    }
    auto roots=unchanged(caller.directoryHandle(),rootFiles);if(!roots){return std::unexpected(roots.error());}return unchanged(subs.get(),subFiles);
  }
};
SavedSubscriptionSourceSnapshot::SavedSubscriptionSourceSnapshot(std::unique_ptr<Impl> p)noexcept:impl_(std::move(p)){}
SavedSubscriptionSourceSnapshot::SavedSubscriptionSourceSnapshot(SavedSubscriptionSourceSnapshot&&)noexcept=default;
SavedSubscriptionSourceSnapshot& SavedSubscriptionSourceSnapshot::operator=(SavedSubscriptionSourceSnapshot&&)noexcept=default;
SavedSubscriptionSourceSnapshot::~SavedSubscriptionSourceSnapshot()=default;
const SubscriptionRssDescription& SavedSubscriptionSourceSnapshot::description()const noexcept{return impl_->description;}
const detail::SubscriptionAutomaticPolicyValues* SavedSubscriptionSourceSnapshot::automaticPolicy()const noexcept{return impl_->automaticPolicy?&*impl_->automaticPolicy:nullptr;}
const SubscriptionSavedRow& SavedSubscriptionSourceSnapshot::metadata()const noexcept{return impl_->index.rows[impl_->description.selected.sourceIndex];}
const SubscriptionResults& SavedSubscriptionSourceSnapshot::results()const noexcept{return impl_->stored;}
const core::Node& SavedSubscriptionSourceSnapshot::selectedSourceRow()const noexcept{return impl_->index.source->find("subs")->children[impl_->description.selected.sourceIndex];}
std::string_view SavedSubscriptionSourceSnapshot::selectedSourceBytes()const noexcept{const auto& row=selectedSourceRow();return std::string_view(impl_->index.source->originalBytes()).substr(row.begin,row.end-row.begin);}
const SubscriptionNumericFilter* SavedSubscriptionSourceSnapshot::numericFilter()const noexcept{return impl_->numericFilter.get();}
const SubscriptionLiteralFilter* SavedSubscriptionSourceSnapshot::literalFilter()const noexcept{return impl_->literalFilter.get();}
std::expected<std::string,E> SavedSubscriptionSourceSnapshot::freezeAcquisitionSource(
    const storage::ProfileLease& caller,std::uint64_t session,std::optional<bool> tagManagerEnabled)const{try{
  if(!impl_||impl_->worker!=std::this_thread::get_id()){return std::unexpected(E::WrongWorker);}if(session!=impl_->session||!caller.sharesOwnership(*impl_->lease)){return std::unexpected(E::Lease);}auto access=caller.sourceAccess();if(!access||!access->observationsAllowed()){return std::unexpected(E::SourceChanged);}auto stable=impl_->stable(caller);if(!stable){return std::unexpected(stable.error());}
  const auto entry=[&](const File& file){return file.present?bDictionary({{"bytes",bString(file.bytes)},{"stamp",bString(profile_files::stamp(*file.witness.stamp))}}):std::string("i0e");};std::map<std::string,std::string> roots,children;
  for(const auto& file:impl_->rootFiles){if(!file.name.starts_with("subscriptions.config")){roots[file.name]=entry(file);}}
  for(const auto& file:impl_->subFiles){if(!file.name.starts_with(impl_->resultsName)){children[file.name]=entry(file);}}
  std::map<std::string,std::string> fields{{"schema",bString("BiglyBTC.Subscription.Acquisition.Source.V1")},{"profile",bString(platform::pathToUtf8(impl_->profile))},{"root_scope",bString(profile_files::scope(impl_->directoryIdentity))},{"subs_scope",bString(profile_files::scope(impl_->subsIdentity))},{"roots",bDictionary(roots)},{"children",bDictionary(children)}};
  if(const auto* tag=selectedSourceRow().find("tag");tag&&tag->type==core::Node::Type::Integer&&tag->integer>=0){
    if(!tagManagerEnabled){return std::unexpected(E::SourceChanged);}
    if(!*tagManagerEnabled){
      fields["tag_manager_disabled"]="i1e";
    }else{
      if((static_cast<std::uint64_t>(tag->integer)>>32)!=3U){return std::unexpected(E::Unsupported);}
      std::map<std::string,std::string> tags;
      for(const auto* name:{"tag.config","tag.config.bak","tag.config.saving"}){
        auto file=profile_files::named(caller.directoryHandle(),name,4*1024*1024);
        if(!file){return std::unexpected(file.error());}
        tags[name]=entry(*file);
      }
      if(tags.at("tag.config.saving")!="i0e"||
          (tags.at("tag.config")=="i0e"&&tags.at("tag.config.bak")!="i0e")){
        return std::unexpected(E::SourceChanged);
      }
      fields["tag_files"]=bDictionary(tags);
    }
  }
  if(metadata().category){
    std::map<std::string,std::string> definitions;
    for(const auto* name:{"categories.config","categories.config.bak","categories.config.new","categories.config.saving"}){
      auto file=profile_files::named(caller.directoryHandle(),name,4*1024*1024);
      if(!file){return std::unexpected(file.error());}
      definitions[name]=entry(*file);
    }
    if(definitions.at("categories.config.new")!="i0e"||definitions.at("categories.config.saving")!="i0e"
        ||(definitions.at("categories.config")=="i0e"&&definitions.at("categories.config.bak")!="i0e")){
      return std::unexpected(E::SourceChanged);
    }
    fields["category_files"]=bDictionary(definitions);
  }
  const auto append=[&](std::string key,const File* file){fields[std::move(key)]=file&&file->present?bString(file->bytes):"i0e";};append("configuration",findFile(impl_->rootFiles,"subscriptions.config"));append("configuration_backup",findFile(impl_->rootFiles,"subscriptions.config.bak"));append("results",findFile(impl_->subFiles,impl_->resultsName));append("results_backup",findFile(impl_->subFiles,impl_->resultsName+".bak"));return bDictionary(fields);
}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}}

std::expected<RssContext,E> SavedSubscriptionSourceSnapshot::resultUrlContext(std::string_view value,bool allowI2p){return context(value,allowI2p);}
std::expected<std::optional<I2pHttpProxy>,E> SavedSubscriptionSourceSnapshot::resultProxy(
    std::string_view link,bool privateResult)const{
  if(!privateResult&&(metadata().anonymous||impl_->description.i2pProxy)){return std::unexpected(E::Unsupported);}
  const auto* file=findFile(impl_->rootFiles,"biglybt.config");auto settings=core::Document::parse(file&&file->present?file->bytes:"de",{SettingsBytes,SettingsBytes,65536,64});if(!settings){return std::unexpected(E::Malformed);}
  if(const auto* headers=settings->find("metasearch.web.last.headers")){if(headers->type!=core::Node::Type::Bytes){return std::unexpected(E::Malformed);}if(!headers->bytes.empty()){return std::unexpected(E::Unsupported);}}
  if(!privateResult){return std::nullopt;}
  auto proxy=savedI2pHttpProxy(settings->root(),link);
  if(!proxy||!*proxy){return std::unexpected(E::Unsupported);}
  return *proxy;
}

std::expected<std::optional<QList<QSslCertificate>>,E> SavedSubscriptionSourceSnapshot::resultTrust(const storage::ProfileLease& caller,std::uint64_t session)const{
  if(!impl_||impl_->worker!=std::this_thread::get_id()){return std::unexpected(E::WrongWorker);}if(session!=impl_->session||!caller.sharesOwnership(*impl_->lease)){return std::unexpected(E::Lease);}
  auto access=caller.sourceAccess();if(!access||!access->observationsAllowed()){return std::unexpected(E::SourceChanged);}auto stable=impl_->stable(caller);if(!stable){return std::unexpected(stable.error());}
  auto trust=engine::detail::libraryHttpTrust(caller);if(!trust){return std::unexpected(E::Unsupported);}stable=impl_->stable(caller);if(!stable){return std::unexpected(stable.error());}return std::move(trust->anchors);
}

std::expected<SavedSubscriptionSourceSnapshot,E> SavedSubscriptionSourceSnapshot::read(
    const storage::ProfileLease& lease,const std::filesystem::path& profile,std::uint64_t session,SavedSubscriptionSelector selected){return readImpl(lease,profile,session,std::move(selected),Purpose::Manual);}
std::expected<SavedSubscriptionSourceSnapshot,E> SavedSubscriptionSourceSnapshot::readAutomatic(
    const storage::ProfileLease& lease,const std::filesystem::path& profile,std::uint64_t session,SavedSubscriptionSelector selected){return readImpl(lease,profile,session,std::move(selected),Purpose::Automatic);}
std::expected<SavedSubscriptionSourceSnapshot,E> SavedSubscriptionSourceSnapshot::readImpl(
    const storage::ProfileLease& lease,const std::filesystem::path& profile,std::uint64_t session,SavedSubscriptionSelector selected,Purpose purpose){
  try{
    if(!session||selected.shortId.size()!=10||selected.publicKey.empty()||selected.publicKey.size()>4096){return std::unexpected(E::Ambiguous);}
    auto access=lease.sourceAccess();if(!access||!access->observationsAllowed()){return std::unexpected(E::Lease);}auto root=directory(lease,profile);if(!root){return std::unexpected(root.error());}
    if(pendingSubscriptionUpgrade(lease.directoryHandle())){return std::unexpected(E::SourceChanged);}
    auto alias=lease.retain();if(!alias){return std::unexpected(E::Lease);}auto data=std::make_unique<Impl>();data->lease=std::move(*alias);data->profile=profile;data->session=session;data->worker=std::this_thread::get_id();data->directoryIdentity=*root;
    for(const auto stem:{"subscriptions.config","metasearch.config","biglybt.config",".certs"}){
      for(const auto suffix:{"",".bak",".saving"}){const auto name=std::string(stem)+suffix;auto file=named(lease.directoryHandle(),name,cap(name));if(!file){return std::unexpected(file.error());}if(std::string_view(suffix)==".saving"&&file->present){return std::unexpected(E::SourceChanged);}data->rootFiles.push_back(std::move(*file));}
      const auto* primary=findFile(data->rootFiles,stem);const auto* backup=findFile(data->rootFiles,std::string(stem)+".bak");if(primary&&!primary->present&&backup&&backup->present){return std::unexpected(E::SourceChanged);}
    }
    auto lock=named(lease.directoryHandle(),".azlock",4096);if(!lock||!lock->present){return std::unexpected(E::Lease);}data->rootFiles.push_back(std::move(*lock));
    for(const auto suffix:{"",".bak",".saving"}){auto pending=named(lease.directoryHandle(),std::string(PendingWrite)+suffix,4*1024*1024);if(!pending){return std::unexpected(pending.error());}if(pending->present){return std::unexpected(E::SourceChanged);}data->rootFiles.push_back(std::move(*pending));}
    const auto* config=findFile(data->rootFiles,"subscriptions.config");if(!config||!config->present){return std::unexpected(E::Malformed);}auto index=parseSubscriptionIndex(config->bytes,purpose==Purpose::Automatic?SubscriptionIndexPurpose::AutomaticAcquisition:SubscriptionIndexPurpose::Manual);if(!index){return std::unexpected(valueError(index.error()));}data->index=std::move(*index);
    if(selected.sourceIndex>=data->index.rows.size()){return std::unexpected(E::Ambiguous);}const auto& selectedRow=data->index.rows[selected.sourceIndex];if(selectedRow.issue){return std::unexpected(valueError(*selectedRow.issue));}if(selectedRow.selected!=selected){return std::unexpected(E::Ambiguous);}if(purpose==Purpose::Automatic&&(!selectedRow.autoDownload||!selectedRow.enabled||!selectedRow.subscribed)){return std::unexpected(E::Unsupported);}
    auto subs=subscriptionDirectory(lease,data->subsIdentity);if(!subs){return std::unexpected(subs.error());}data->subs=std::move(*subs);
    const auto stem=QByteArray::fromStdString(selected.shortId).toHex().toUpper().toStdString();const auto bodyName=stem+".biglybt";data->resultsName=stem+".results";
    for(const auto& name:{bodyName,data->resultsName}){for(const auto suffix:{"",".bak",".saving"}){auto file=named(data->subs.get(),name+suffix,4*1024*1024);if(!file){return std::unexpected(file.error());}if(std::string_view(suffix)==".saving"&&file->present){return std::unexpected(E::SourceChanged);}data->subFiles.push_back(std::move(*file));}const auto* primary=findFile(data->subFiles,name);const auto* backup=findFile(data->subFiles,name+".bak");if(primary&&!primary->present&&backup&&backup->present){return std::unexpected(E::SourceChanged);}}
    const auto* bodyFile=findFile(data->subFiles,bodyName);if(!bodyFile||!bodyFile->present){return std::unexpected(E::Malformed);}auto body=core::Document::parse(bodyFile->bytes,ConfigLimits);const auto* rows=data->index.source->find("subs");if(!body||!rows||!matchingBody(*body,rows->children[selected.sourceIndex],selectedRow)){return std::unexpected(E::Malformed);}
    const auto* meta=findFile(data->rootFiles,"metasearch.config");std::optional<core::Document> catalog;if(meta&&meta->present){auto parsed=core::Document::parse(meta->bytes,ConfigLimits);if(!parsed){return std::unexpected(E::Malformed);}catalog.emplace(std::move(*parsed));}
    auto definition=parseSubscriptionDefinition(bodyFile->bytes,selectedRow,catalog?&*catalog:nullptr);if(!definition){return std::unexpected(valueError(definition.error()));}const auto& engineRow=definition->engine->root();const auto* uid=engineRow.find("uid");if(!bytes(uid,256,true)){return std::unexpected(E::Malformed);}
    std::expected<RssGetDescription,E> transport=describeRow(engineRow);
    if(!definition->embedded){const auto* list=catalog->find("engines");std::optional<std::size_t> at;for(std::size_t i=0;i<list->children.size();++i){const auto* id=list->children[i].find("id");if(id&&id->type==core::Node::Type::Integer&&id->integer==definition->engineId){at=i;break;}}if(!at){return std::unexpected(E::Ambiguous);}auto actual=describe(*catalog,{*at,definition->engineId,std::string(uid->bytes)});if(!actual){return std::unexpected(actual.error());}transport=static_cast<RssGetDescription&&>(*actual);}
    if(!transport){return std::unexpected(transport.error());}const auto* settingsFile=findFile(data->rootFiles,"biglybt.config");auto settingsDoc=core::Document::parse(settingsFile&&settingsFile->present?settingsFile->bytes:"de",{SettingsBytes,SettingsBytes,65536,64});if(!settingsDoc){return std::unexpected(E::Malformed);}auto policy=settings(settingsDoc->root(),definition->engineId,*transport);if(!policy){return std::unexpected(policy.error());}
    if(purpose==Purpose::Automatic){
      if((transport->i2pProxy&&selectedRow.downloadNetwork!=detail::SubscriptionDownloadNetwork::I2p)||
          (selectedRow.anonymous&&!transport->i2pProxy)){
        return std::unexpected(E::Unsupported);
      }
      auto automatic=detail::readSubscriptionAutomaticPolicy(*settingsDoc,platform::pathToUtf8(profile));
      if(!automatic){switch(automatic.error()){case detail::SubscriptionAutomaticValueError::Memory:return std::unexpected(E::Memory);case detail::SubscriptionAutomaticValueError::Limit:return std::unexpected(E::Limit);case detail::SubscriptionAutomaticValueError::Malformed:return std::unexpected(E::Malformed);default:return std::unexpected(E::Unsupported);}}
      data->automaticPolicy=std::move(*automatic);
    }
    if(!zero(settingsDoc->root(),"subscriptions.config.activate.sub.on.change")||!emptyBytes(settingsDoc->root(),"subscriptions.gmar.id")){return std::unexpected(E::Unsupported);}const auto* libraryRead=settingsDoc->find("subscriptions.config.mark.lib.results.read");if(libraryRead&&(libraryRead->type!=core::Node::Type::Integer||(libraryRead->integer!=0&&libraryRead->integer!=1))){return std::unexpected(E::Malformed);}data->index.markLibraryRead=!libraryRead||libraryRead->integer==1;
    data->index.rows[selected.sourceIndex].intervalMinutes=definition->intervalMinutes;data->numericFilter=definition->numericFilter;data->literalFilter=definition->literalFilter;
    const auto* defaultPeriod=settingsDoc->find("subscriptions.check.period.mins.default");if(defaultPeriod&&defaultPeriod->type!=core::Node::Type::Integer){return std::unexpected(E::Malformed);}data->index.rows[selected.sourceIndex].defaultCheckMinutes=defaultPeriod&&defaultPeriod->integer>0?defaultPeriod->integer:120;
    if(data->index.rows[selected.sourceIndex].maxResults<0){const auto* maximum=settingsDoc->find("subscriptions.max.non.deleted.results");if(maximum&&(maximum->type!=core::Node::Type::Integer||maximum->integer<0||maximum->integer>std::numeric_limits<std::int32_t>::max())){return std::unexpected(E::Unsupported);}data->index.rows[selected.sourceIndex].maxResults=maximum?maximum->integer:512;}
    if(webRequestUrl(transport->literalGetUrl).starts_with("https://")){auto trust=engine::detail::libraryHttpTrust(lease);if(!trust){return std::unexpected(E::Unsupported);}transport->trustAnchors=std::move(trust->anchors);}
    static_cast<RssGetDescription&>(data->description)=std::move(*transport);data->description.selected=std::move(selected);data->description.engineId=definition->engineId;data->description.engineUid=std::string(uid->bytes);data->description.embeddedEngine=definition->embedded;
    const auto* resultFile=findFile(data->subFiles,data->resultsName);auto results=parseSubscriptionResults(resultFile&&resultFile->present?resultFile->bytes:"d7:resultslee");if(!results){return std::unexpected(valueError(results.error()));}data->stored=std::move(*results);
    auto stable=data->stable(lease);if(!stable){return std::unexpected(stable.error());}return SavedSubscriptionSourceSnapshot(std::move(data));
  }catch(const std::bad_alloc&){return std::unexpected(E::Memory);}
}
std::expected<std::uint64_t,E> SavedSubscriptionSourceSnapshot::current(const storage::ProfileLease& caller,std::uint64_t session)const{
  try{if(!impl_||impl_->worker!=std::this_thread::get_id()){return std::unexpected(E::WrongWorker);}if(session!=impl_->session||!caller.sharesOwnership(*impl_->lease)){return std::unexpected(E::Lease);}auto access=caller.sourceAccess();if(!access||!access->observationsAllowed()){return std::unexpected(E::SourceChanged);}auto stable=impl_->stable(caller);if(!stable){return std::unexpected(stable.error());}return access->revision();}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}
}
std::expected<SubscriptionHistoryCommit,E> SavedSubscriptionSourceSnapshot::prepareCheck(const RssDocument& document,std::int64_t now)const{if(impl_->automaticPolicy&&document.channels.empty()){return std::unexpected(E::Unsupported);}auto value=reconcileSubscriptionResults(impl_->index,description().selected.sourceIndex,impl_->stored,document,description().engineId,now,impl_->numericFilter.get(),impl_->literalFilter.get(),impl_->automaticPolicy?std::optional{document.channels.back().declaredAutoDownload}:std::nullopt);if(!value){return std::unexpected(valueError(value.error()));}return std::move(*value);}
std::expected<SubscriptionHistoryCommit,E> SavedSubscriptionSourceSnapshot::prepareState(
    std::span<const SubscriptionResultEdit> edits,std::int64_t now) const {
  auto value = changeSubscriptionResultStates(impl_->index, description().selected.sourceIndex, impl_->stored, edits, now);
  if (!value) { return std::unexpected(valueError(value.error())); }
  return std::move(*value);
}

std::expected<void,E> SavedSubscriptionSourceSnapshot::publish(const storage::ProfileLease& caller,std::uint64_t session,const SubscriptionHistoryCommit& value){
  try{
    if(!impl_||impl_->worker!=std::this_thread::get_id()){return std::unexpected(E::WrongWorker);}if(session!=impl_->session||!caller.sharesOwnership(*impl_->lease)){return std::unexpected(E::Lease);}
    auto access=caller.sourceAccess();if(!access||!access->observationsAllowed()){return std::unexpected(E::SourceChanged);}auto stable=impl_->stable(caller);if(!stable){return stable;}if(value.configuration==impl_->index.source->originalBytes()&&value.results==impl_->stored.source->originalBytes()){return {};}
    Intent intent;intent.automatic=impl_->automaticPolicy.has_value();intent.selected=description().selected.sourceIndex;intent.sid=description().selected.shortId;intent.stem=QByteArray::fromStdString(intent.sid).toHex().toUpper().toStdString();intent.beforeConfig=impl_->index.source->originalBytes();intent.afterConfig=value.configuration;intent.afterResults=value.results;
    const auto optionalBytes=[](const File* file)->std::optional<std::string>{return file&&file->present?std::optional{file->bytes}:std::nullopt;};intent.beforeConfigBackup=optionalBytes(findFile(impl_->rootFiles,"subscriptions.config.bak"));intent.beforeResults=optionalBytes(findFile(impl_->subFiles,impl_->resultsName));intent.beforeResultsBackup=optionalBytes(findFile(impl_->subFiles,impl_->resultsName+".bak"));
    for(const auto& file:impl_->rootFiles){if(file.name.starts_with("metasearch.config")||file.name.starts_with("biglybt.config")||file.name.starts_with(".certs")){intent.roots[file.name]=file.present?std::optional{sha256(file.bytes)}:std::nullopt;}}
    for(const auto& file:impl_->subFiles){if(file.name.starts_with(intent.stem+".biglybt")){intent.children[file.name]=file.present?std::optional{sha256(file.bytes)}:std::nullopt;}}
    auto raw=intentBytes(intent);auto verified=parseIntent(raw);if(!verified){return std::unexpected(verified.error());}
    // This is the bounded synchronous commit point. Like ConfigFile.save, it
    // completes or leaves an owned recoverable intent; no parser/network waits.
    auto mutation = caller.sourceAccess(true);
    if (!mutation) { return std::unexpected(E::Lease); }
    const auto saved = writePrivate(caller.directoryHandle(), std::string(PendingWrite), raw);
    if (!saved || !state::syncStateDirectory(caller.directoryHandle())) { return std::unexpected(E::SourceChanged); }
    auto owned = named(caller.directoryHandle(), std::string(PendingWrite), 28*1024*1024);
    if (!owned || !owned->present || owned->bytes != raw) { return std::unexpected(E::SourceChanged); }
    auto applied = recoverIntent(caller, impl_->subs.get(), *verified);
    if (!applied) { return applied; }
    auto removed = unlinkOwned(caller.directoryHandle(), *owned);
    if (!removed || !state::syncStateDirectory(caller.directoryHandle())) { return std::unexpected(E::SourceChanged); }
    return {};
  }catch(const std::bad_alloc&){return std::unexpected(E::Memory);}
}
namespace detail {
std::expected<SubscriptionResults,E> readSubscriptionHistory(const storage::ProfileLease& lease,const std::filesystem::path& path,const SavedSubscriptionSelector& selected){
  try{auto access=lease.sourceAccess();if(!access||!access->observationsAllowed()||!directory(lease,path)){return std::unexpected(E::Lease);}if(pendingSubscriptionUpgrade(lease.directoryHandle())){return std::unexpected(E::SourceChanged);}for(const auto* suffix:{"",".bak",".saving"}){auto pending=named(lease.directoryHandle(),std::string(PendingWrite)+suffix,28*1024*1024);if(!pending||pending->present){return std::unexpected(E::SourceChanged);}}
    auto config=storage::ConfigFile::load(lease,"subscriptions.config",ConfigLimits);if(!config||config->recoverySource()!=storage::RecoverySource::Primary){return std::unexpected(E::SourceChanged);}auto index=parseSubscriptionIndex(config->document().originalBytes());if(!index||selected.sourceIndex>=index->rows.size()){return std::unexpected(E::Malformed);}const auto& row=index->rows[selected.sourceIndex];if(row.selected!=selected||(row.issue&&*row.issue!=SubscriptionValueError::Unsupported)){return std::unexpected(E::Ambiguous);}
    StateStamp identity{};auto dir=subscriptionDirectory(lease,identity);if(!dir){return std::unexpected(dir.error());}const auto name=QByteArray::fromStdString(selected.shortId).toHex().toUpper().toStdString()+".results";auto primary=named(dir->get(),name,4*1024*1024),backup=named(dir->get(),name+".bak",4*1024*1024),saving=named(dir->get(),name+".saving",4*1024*1024);if(!primary||!backup||!saving||saving->present){return std::unexpected(E::SourceChanged);}auto values=parseSubscriptionResults(primary->present?primary->bytes:backup->present?backup->bytes:"d7:resultslee");if(!values){return std::unexpected(valueError(values.error()));}return std::move(*values);
  }catch(const std::bad_alloc&){return std::unexpected(E::Memory);}
}
std::expected<void,E> recoverSubscriptionWrite(const storage::ProfileLease& lease,const std::filesystem::path& path){
  try{if(!directory(lease,path)){return std::unexpected(E::Lease);}auto upgraded=recoverI2pSubscriptionUpgrade(lease);if(!upgraded){return upgraded;}
    auto access=lease.sourceAccess();if(!access||!access->observationsAllowed()||!directory(lease,path)){return std::unexpected(E::Lease);}auto pending=named(lease.directoryHandle(),std::string(PendingWrite),28*1024*1024);if(!pending){return std::unexpected(pending.error());}for(const auto* suffix:{".bak",".saving"}){auto other=named(lease.directoryHandle(),std::string(PendingWrite)+suffix,28*1024*1024);if(!other||other->present){return std::unexpected(E::SourceChanged);}}if(!pending->present){return {};}
    auto intent=parseIntent(pending->bytes);if(!intent){return std::unexpected(intent.error());}StateStamp identity{};auto subs=subscriptionDirectory(lease,identity);if(!subs){return std::unexpected(subs.error());}auto mutation=lease.sourceAccess(true);if(!mutation){return std::unexpected(E::Lease);}auto applied=recoverIntent(lease,subs->get(),*intent);if(!applied){return applied;}auto removed=unlinkOwned(lease.directoryHandle(),*pending);if(!removed||!state::syncStateDirectory(lease.directoryHandle())){return std::unexpected(E::SourceChanged);}return {};
  }catch(const std::bad_alloc&){return std::unexpected(E::Memory);}
}
}
} // namespace biglybtc::search
