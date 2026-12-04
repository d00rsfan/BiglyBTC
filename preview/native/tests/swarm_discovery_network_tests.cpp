// SPDX-License-Identifier: GPL-2.0-or-later
#include "general_chat_service.hpp"
#include "category_store.hpp"
#include "chat_profile.hpp"
#include "search_wire.hpp"
#include "discovery.hpp"
#include "azureus_contacts.hpp"
#include "original_torrent_identity_lt.hpp"
#include "torrent_state.hpp"
#ifdef BIGLYBTC_PUBLIC_SUBSCRIPTION_DDB
#include "saved_subscription_seed.hpp"
#include "subscription_values.hpp"
#endif
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QProcess>
#include <QElapsedTimer>
#include <algorithm>
#include <bit>
#include <set>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUdpSocket>
#include <QTest>
#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/entry.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/torrent_info.hpp>
using namespace biglybtc;using namespace std::chrono_literals;
namespace {
namespace udp=services::azureus_udp;namespace nodes=services::azureus_nodes;namespace lt=libtorrent;namespace rc=services::related_content;
void need(bool value,const char* why){if(!value){throw std::runtime_error(why);}}
std::string bytes(const lt::entry& entry){std::string result;lt::bencode(std::back_inserter(result),entry);return result;}
void write(const QString& path,std::string_view value){need(QDir().mkpath(QFileInfo(path).absolutePath()),"Generated parent");QFile file(path);need(file.open(QIODevice::WriteOnly)&&file.write(value.data(),value.size())==qint64(value.size()),"Generated write");}
std::string read(const QString& path){QFile file(path);need(file.open(QIODevice::ReadOnly),"Generated read");return file.readAll().toStdString();}
nodes::Contact contact(udp::Peer peer){nodes::ResolvedEndpoint endpoint;if(peer.address.protocol()==QAbstractSocket::IPv6Protocol){endpoint.address.length=16;const auto ip=peer.address.toIPv6Address();std::copy(std::begin(ip.c),std::end(ip.c),endpoint.address.bytes.begin());}else{endpoint.address.length=4;const auto ip=peer.address.toIPv4Address();for(unsigned i=0;i<4;++i){endpoint.address.bytes[i]=std::uint8_t(ip>>(24-8*i));}}endpoint.address.port=peer.port;nodes::NodeCache cache;const auto found=cache.lookup(endpoint,55);need(bool(found),"Generated contact");nodes::Contact out;out.address=endpoint.address;out.protocol=55;out.id=found->id;return out;}
// Original NodeCache deliberately groups same-IP ports (IPv4 modulo5,
// IPv6 modulo8). Every concurrently live fixture must occupy a distinct ID.
std::set<nodes::NodeId>& fixtureIds(){static std::set<nodes::NodeId> ids;return ids;}
quint16 fixturePort(const QHostAddress& ip){
 QUdpSocket socket;for(unsigned attempt=0;attempt<128;++attempt){need(socket.bind(ip,0),"Generated port reservation");const auto port=socket.localPort();const auto id=contact({ip,port}).id;socket.close();if(fixtureIds().insert(id).second){return port;}}throw std::runtime_error("No distinct original loopback DHT identity bucket");
}
struct Wall final:services::azureus_db_value::WallClock{std::int64_t nowMilliseconds()noexcept override{return QDateTime::currentMSecsSinceEpoch();}};
struct Seed {
 std::unique_ptr<udp::OwnedPingTransport> actor;std::shared_ptr<services::azureus_db_runtime::Owner> database;std::int32_t network;
 std::unique_ptr<QProcess> java;QTemporaryDir javaRoot;udp::Peer javaPeer;
 udp::Peer endpoint()const{return actor?actor->endpoint():javaPeer;}
 Seed(const QString& command,const QString& classpath,int net,QString mode=QStringLiteral("rcm")):network(net){
  const auto ip=network==3?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost;javaPeer={ip,fixturePort(ip)};java=std::make_unique<QProcess>();java->start(command,{"-Dazureus.config.path="+javaRoot.path(),"-Duser.home="+javaRoot.path(),"--add-opens=java.base/java.net=ALL-UNNAMED","-cp",classpath,"AzureusTorrentPeer",javaRoot.path(),QString::number(network),QString::number(javaPeer.port),mode});need(java->waitForStarted(),"Original RCM transport starts");bool ready=false;QElapsedTimer timer;timer.start();while(timer.elapsed()<10000&&java->state()!=QProcess::NotRunning){java->waitForReadyRead(100);while(java->canReadLine()){if(java->readLine().startsWith("READY ")){ready=true;break;}}if(ready){break;}}if(!ready){qWarning().noquote()<<java->readAllStandardError();}need(ready,"Original RCM transport ready");
 }
 ~Seed(){fixtureIds().erase(contact(endpoint()).id);if(java){java->write("EXIT\n");if(!java->waitForFinished(2000)){java->kill();java->waitForFinished();}}}
 bool originalCommand(const QByteArray& command,const QByteArray& reply){java->write(command+"\n");java->waitForBytesWritten(1000);if(!java->canReadLine()){java->waitForReadyRead(1500);}return java->readLine().trimmed()==reply;}
 void originalFinding(std::string_view parent,std::string_view target){const auto key=rc::associationKey(parent);need(originalCommand("ADD "+QByteArray(reinterpret_cast<const char*>(key.data()),20).toHex()+" "+QByteArray(target.data(),qsizetype(target.size())).toHex(),"ADDED"),"Original Java generated finding");}
 explicit Seed(std::int32_t net=0):network(net){udp::Config config;config.network=net;config.servePings=true;config.routingScope=udp::RoutingScope::OwnedLoopback;actor=std::make_unique<udp::OwnedPingTransport>(std::move(config));const QHostAddress ip=net==3?QHostAddress::LocalHostIPv6:QHostAddress("127.126.33.1");need(actor->start(ip,fixturePort(ip)).has_value(),"Seed starts");auto local=contact(actor->endpoint());auto router=services::azureus_router::RouterOwner::create(local.id);auto db=services::azureus_db_runtime::Owner::create();need(bool(router)&&bool(db),"Seed database");database=std::move(*db);need(database->bindLocal(local).has_value(),"Seed local identity");need(actor->serveDatabase(std::move(*router),database,[]{return true;},[](auto done){done(true);return true;}).has_value(),"Seed serves original database");}
 std::optional<std::string> association(std::string_view parent,std::string_view target) {
  const auto key=rc::associationKey(parent);
  Wall clock;
  auto values=database->read(std::string(reinterpret_cast<const char*>(key.data()),20),contact(actor->endpoint()),30,0,clock);
  if (!values || !*values) { return {}; }
  for (const auto& record : (**values).values) {
   need(record.flags==0,"Original RCM single-value flags");
   need(record.bytes.find("generated-secret")==std::string::npos&&record.bytes.find("passkey")==std::string::npos,
       "No tracker key in any RCM publication");
   auto parsed=rc::decodeAssociation(record.bytes,parent,1,false,1000);
   if (parsed && parsed->hash==target) { return record.bytes; }
  }
  return {};
 }
 bool contains(std::string_view parent,std::string_view target) {
  if (!java) { return association(parent,target).has_value(); }
  const auto key=rc::associationKey(parent);
  return originalCommand("HAS "+QByteArray(reinterpret_cast<const char*>(key.data()),20).toHex()
      +" "+QByteArray(target.data(),qsizetype(target.size())).toHex(),"HAS 1");
 }
};
struct Client {
 QTemporaryDir root{QStringLiteral("/tmp/biglybtc-swarm-network-XXXXXX")};std::optional<storage::ProfileLease> lease;std::unique_ptr<lt::session> sdk;std::unique_ptr<app::GeneralChats> service;std::string common,unique,privateHash;quint16 port=0;QHostAddress ip;
 Client(int index,Seed& seed,bool privateOnly=false,bool formatTags=false,bool categorized=false,std::int64_t commonBytes=17,std::chrono::milliseconds mergeNoticePeriod={}):ip(seed.network==3?"::1":seed.java?"127.0.0.1":index==1?"127.126.33.2":"127.126.33.3"){
  need(root.isValid(),"Generated root");QDir().mkpath(root.path()+"/active");port=fixturePort(ip);lt::settings_pack settings;settings.set_str(lt::settings_pack::listen_interfaces,(seed.network==3?"["+ip.toString().toStdString()+"]":ip.toString().toStdString())+":"+std::to_string(port));settings.set_bool(lt::settings_pack::enable_dht,false);settings.set_bool(lt::settings_pack::enable_lsd,false);settings.set_bool(lt::settings_pack::enable_upnp,false);settings.set_bool(lt::settings_pack::enable_natpmp,false);sdk=std::make_unique<lt::session>(settings);
  lt::entry config(lt::entry::dictionary_type{});config["UDP.Listen.Port"]=port;config["TCP.Listen.Port"]=port;config["UDP.Listen.Port.Enable"]=1;config["UDP.NonData.Listen.Port.Same"]=1;config["IPV6 Enable Support"]=seed.network==3?1:0;config["Ip Filter Enabled"]=0;config["Plugin.DHT.dht.enabled"]=1;config["rcm.max_results"]=17;config["azbuddy.dchat.ui.enable.auto.dl.chat"]=0;config["rcm.use.bigly.dht"]=seed.network==4?1:0;config["Plugin.aercm.sources.setlist"]=lt::entry::list_type{lt::entry("*")};
  if (categorized) {
   config["locale"]="en";
   lt::entry definitions(lt::entry::dictionary_type{});
   for (const auto* name : {"Parent Category","Child Category"}) {
    lt::entry row(lt::entry::dictionary_type{});
    row["name"]=name;
    definitions["categories"].list().push_back(std::move(row));
   }
   write(root.path()+"/categories.config",bytes(definitions));
  }
  write(root.path()+"/biglybt.config",bytes(config));
  lt::entry downloads(lt::entry::list_type{});for(int slot=0;slot<3;++slot){lt::entry torrent(lt::entry::dictionary_type{});torrent["info"]["name"]=slot==0?"Generated shared.bin":slot==1?(index==1?"Generated alpha.bin":"Generated beta.bin"):"Generated private.bin";const auto length=slot==0?commonBytes:17;torrent["info"]["length"]=length;torrent["info"]["piece length"]=16384;torrent["info"]["pieces"]=std::string(static_cast<std::size_t>((length+16383)/16384)*20,'x');if(formatTags&&slot<2){
   const QByteArray data(17,'x');
   lt::file_storage files;
   files.add_file(slot==0 ? "Generated v2.bin" : "Generated hybrid.bin",data.size());
   lt::create_torrent created(files,16384,slot==0 ? lt::create_torrent::v2_only : lt::create_flags_t{});
   if (slot==1) {
    const auto piece=QCryptographicHash::hash(data,QCryptographicHash::Sha1);
    created.set_hash(lt::piece_index_t{0},lt::sha1_hash(piece.constData()));
   }
   const auto piece=QCryptographicHash::hash(data,QCryptographicHash::Sha256);
   created.set_hash2(lt::file_index_t{0},lt::piece_index_t::diff_type{0},lt::sha256_hash(piece.constData()));
   torrent=created.generate();
  }
  if (categorized && slot<2) { torrent["attributes"]["category"]=slot==0?"Parent Category":"Child Category"; }
  if(slot==2||privateOnly){torrent["info"]["private"]=1;}torrent["announce"]="udp://tracker.invalid/announce?passkey=generated-secret";torrent["attributes"]["networks"]=lt::entry::list_type{lt::entry("Public")};torrent["attributes"]["parameters"]["rand"]=slot+7;const auto raw=bytes(torrent);auto document=core::Document::parse(raw);lt::error_code error;lt::torrent_info info(lt::span<const char>(raw.data(),raw.size()),error,lt::from_span);need(bool(document)&&!error,"Generated torrent");const auto identity=storage::originalTorrentIdentityFromLibtorrent(*document,info);need(bool(identity),"Original selected identity");const auto h=identity->originalKey.bytes();std::string hash(reinterpret_cast<const char*>(h.data()),h.size());if(slot==0){common=hash;}else if(slot==1){unique=hash;}else{privateHash=hash;}const auto path=root.path()+"/active/"+QString::fromStdString(identity->originalKey.hex())+".dat";write(path,raw);lt::entry row(lt::entry::dictionary_type{});row["torrent_hash"]=hash;row["torrent"]=path.toStdString();row["save_dir"]=(root.path()+"/payload").toStdString();row["save_file"]="generated.bin";row["persistent"]=1;row["state"]=70;row["position"]=slot+1;downloads.list().push_back(std::move(row));}
  lt::entry inventory(lt::entry::dictionary_type{});inventory["downloads"]=downloads;write(root.path()+"/downloads.config",bytes(inventory));auto held=storage::ProfileLease::acquire(root.path().toStdString());need(bool(held),"Generated profile lease");lease=std::move(*held);auto cache=storage::AzureusContacts::open(*lease,seed.network,seed.network==3?16:4);need(bool(cache),"Original contact owner");const auto c=contact(seed.endpoint());storage::AzureusSavedContact saved{1000,55,c.address.length,c.address.bytes,c.address.port};need((*cache)->save(std::span(&saved,1)).has_value(),"Original seed cache");auto factory=engine::ChatTransportFactory::owned(*sdk,*lease,port,true,{},{},{},{},mergeNoticePeriod);need(bool(factory),"Shared SDK factory");auto opened=app::GeneralChats::create(std::move(*factory),std::uint64_t(index));need(bool(opened),"Shared Public owner");service=std::move(*opened);if(seed.actor){need(seed.actor->attachKnownPeer({ip,port},55,std::chrono::steady_clock::now()+15s).has_value(),"Seed knows owned caller");static_cast<void>(seed.actor->integrateKnownRouting(5s));}
 }
 ~Client(){close();fixtureIds().erase(contact({ip,port}).id);}
 bool ready(){const auto value=service->snapshot();return value&&value->discoveries&&value->torrentDht.readyNetworks>0;}
 bool found(std::string_view hash){const auto snapshot=service->snapshot();return snapshot&&snapshot->discoveries&&std::ranges::any_of(snapshot->discoveries->items,[&](const rc::Item& item){return item.hash==hash;});}
 void close(){if(service){service->requestStop();service->join();service.reset();}sdk.reset();}
};
}
namespace {
core::TorrentHash ratingHash(const std::string& bytes){auto value=core::TorrentHash::parse(bytes);need(bool(value),"Generated rating hash");return *value;}
std::string ratingKey(const std::string& hash){auto application=plugins::rating::lookupKey(std::span(reinterpret_cast<const std::uint8_t*>(hash.data()),hash.size()));need(bool(application),"Generated rating application key");const auto digest=QCryptographicHash::hash(QByteArray(reinterpret_cast<const char*>(application->data()),application->size()),QCryptographicHash::Sha1);return digest.toStdString();}
void localRating(Client& client,const std::string& hash,int score){auto store=storage::TorrentStateStore::open(*client.lease);need(bool(store),"Generated rating store");auto state=store->loadAttributes(*client.lease,ratingHash(hash));need(bool(state),"Generated rating state");const auto* a=state->document().find("attributes");need(a!=nullptr,"Generated attributes");auto encoded=core::encodeValue(*a);need(bool(encoded),"Generated attribute encoding");auto attributes=core::Document::parse(*encoded);need(bool(attributes),"Generated attribute document");need(attributes->replaceValue("Plugin.azrating.rating","1:"+std::to_string(score)).has_value(),"Generated local score");need(attributes->replaceValue("Plugin.azrating.comment","7:Fixture").has_value(),"Generated local comment");need(store->saveAttributes(*client.lease,*state,attributes->serialize()).has_value(),"Generated local rating saved");}
std::shared_ptr<const app::SharedRatingSnapshot> ratingView(Client& client,const std::string& hash,bool byHash=false){auto snapshot=client.service->snapshot();if(snapshot){for(const auto& row:snapshot->ratings){if(row->hash==ratingHash(hash).hex()&&row->byHash==byHash){return row;}}}return {};}
std::optional<app::RatingChatNoticeSnapshot> noticeView(Client& client,const std::string& hash){auto snapshot=client.service->snapshot();if(snapshot){for(const auto& row:snapshot->ratingNotices){if(row.hash==ratingHash(hash).hex()){return row;}}}return {};}
void autoRatingChat(Client& client,bool enabled){auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");need(bool(config)&&config->document().replaceValue("azbuddy.dchat.ui.enable.auto.dl.chat",enabled?"i1e":"i0e").has_value()&&config->save(*client.lease).has_value(),"Generated auto-chat setting");}
void noRcm(Client& client){auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");need(bool(config)&&config->document().replaceValue("rcm.overall.enabled","i0e").has_value()&&config->save(*client.lease).has_value(),"Generated RCM disable");}
}
class SwarmDiscoveryNetworkTests final:public QObject {
 Q_OBJECT
private slots:
#ifdef BIGLYBTC_PUBLIC_SUBSCRIPTION_DDB
 void subscriptionsExposeSignedPresence_data() {
  QTest::addColumn<int>("network");
  QTest::addColumn<int>("initialHits");
  QTest::newRow("IPv4")<<0<<0;
  QTest::newRow("IPv6")<<3<<0;
  QTest::newRow("IPv4-three-existing-publishers")<<0<<3;
  QTest::newRow("IPv4-ten-existing-publishers")<<0<<10;
  QTest::newRow("IPv4-invalid-presence-records")<<0<<-10;
 }
 void subscriptionsExposeSignedPresence() {
  QFETCH(int,network);
  QFETCH(int,initialHits);
  const auto fixturePath=qEnvironmentVariable("BIGLYBTC_SUBSCRIPTION_SEED_FIXTURE");
  if (fixturePath.isEmpty()) { QSKIP("Java subscription fixture was not supplied"); }
  const auto fixture=core::Document::parse(read(fixturePath));
  QVERIFY(fixture&&fixture->find("new"));
  Seed peer(network);
  Client client(1,peer);
  const auto* publicSeed=fixture->find("new");
  std::string controlHash;
  if (initialHits==10) {
   lt::entry controlInfo(lt::entry::dictionary_type{});
   controlInfo["length"]=1;
   controlInfo["name"]="Subscription control";
   controlInfo["piece length"]=16384;
   controlInfo["pieces"]=std::string(20,'c');
   const auto info=bytes(controlInfo);
   const auto raw=QCryptographicHash::hash(QByteArray::fromStdString(info),QCryptographicHash::Sha1);
   controlHash=raw.toStdString();
   const auto leaf=QString::fromLatin1(raw.toHex().toUpper());
   write(client.root.path()+"/active/"+leaf+".dat","d4:info"+info+'e');
  }
  const auto save=[&](const core::Node& fixtureRow,const std::string& association,bool withControl=false) {
   const auto file=fixtureRow.find("file")->bytes;
   const auto leaf=file.substr(0,file.rfind('.'));
   const auto config=core::Document::parse(std::string(fixtureRow.find("config")->bytes));
   QVERIFY(config&&config->find("subs"));
   auto row=core::Document::parse(*core::encodeValue(config->find("subs")->children.front()));
   std::string associations="l";
   if (withControl) { associations+="d1:h20:"+controlHash+"1:wi1ee"; }
   associations+="d1:h20:"+client.privateHash+"1:wi1ee";
   associations+="d1:h20:"+association+"1:wi2eee";
   QVERIFY(row&&row->replaceValue("is_public","i1e")&&row->replaceValue("rand","i-25e")&&
       row->replaceValue("assoc",associations));
   write(client.root.path()+"/subscriptions.config","d4:subsl"+row->serialize()+"ee");
   write(client.root.path()+"/subs/"+QString::fromUtf8(leaf.data(),static_cast<qsizetype>(leaf.size())),fixtureRow.find("payload")->bytes);
  };
  save(*publicSeed,client.common,initialHits==10);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  const auto publication=search::readSavedSubscriptionSeed(*client.lease,publicSeed->find("hash")->bytes,
      search::SubscriptionSeedKey::Publication,search::SubscriptionSeedNetwork::Public,1000);
  QVERIFY(publication&&*publication&&(**publication).metainfo.presence);
  const auto& presence=*(**publication).metainfo.presence;
  nodes::NodeId key{};
  const auto sha1=QCryptographicHash::hash(QByteArray::fromStdString(presence.applicationKey),QCryptographicHash::Sha1).toStdString();
  QCOMPARE(sha1.size(),key.size());
  std::ranges::copy(sha1,key.begin());
  const auto hash=(**publication).metainfo.publicationHash;
  unsigned presenceReads=0;
  QVERIFY(peer.actor->setLocalReadPreflight([&](std::string requested,auto reply) {
   if (requested==sha1) { ++presenceReads; }
   reply(true);
   return true;
  }));
  const auto associationKey=search::subscriptionAssociationDhtKey(*core::TorrentHash::parse(client.common));
  QVERIFY(associationKey);
  const auto privateAssociationKey=search::subscriptionAssociationDhtKey(*core::TorrentHash::parse(client.privateHash));
  QVERIFY(privateAssociationKey);
  const std::string rawAssociationKey(associationKey->data(),associationKey->size());
  const auto sid=presence.applicationKey.substr(std::string_view("subscription:publish:").size(),20);
  search::SubscriptionAssociationHint existingHint;
  const auto sidBytes=QByteArray::fromHex(QByteArray::fromStdString(sid));
  QCOMPARE(sidBytes.size(),static_cast<qsizetype>(existingHint.shortId.size()));
  std::copy_n(sidBytes.cbegin(),existingHint.shortId.size(),existingHint.shortId.begin());
  existingHint.version=presence.version;
  for (int hit=0;hit<std::abs(initialHits);++hit) {
   existingHint.fixedRandom=static_cast<std::uint8_t>(hit);
   const auto wire=search::encodeSubscriptionAssociationHint(existingHint);
   QVERIFY(wire);
   const auto origin=contact({QHostAddress(QStringLiteral("127.125.33.%1").arg(hit+1)),13500});
   Wall clock;
   const std::array existing{services::azureus_values::Value{
       hit+1,clock.nowMilliseconds(),{wire->data(),wire->size()},origin,0x10,0,-1}};
   if (initialHits>0) { QVERIFY(peer.database->store(rawAssociationKey,origin,existing,clock)); }
   auto publishedVersion=presence;
   if (initialHits<0) { publishedVersion.signature.back()^=0x01; }
   const auto encodedPresence=search::encodeSubscriptionPresence(publishedVersion,hit);
   QVERIFY(encodedPresence);
   const std::array existingVersion{services::azureus_values::Value{
       hit+1,clock.nowMilliseconds(),*encodedPresence,origin,0,0,-1}};
   QVERIFY(peer.database->store(sha1,origin,existingVersion,clock));
  }
  if (initialHits>0) {
   Wall clock;
   const auto stored=peer.database->read(rawAssociationKey,contact(peer.endpoint()),30,0,clock);
   QVERIFY(stored&&*stored);
   QCOMPARE((**stored).values.size(),static_cast<std::size_t>(initialHits));
  }
  const auto readPresence=[&] {
   const auto reply=std::make_shared<std::optional<udp::FindValueOutcome>>();
   const auto sent=peer.actor->findValue({client.ip,client.port},55,key,0,24,this,
       [reply](auto value){reply->emplace(std::move(value));},2s);
   if (!sent) { return std::optional<std::string>{}; }
   QElapsedTimer timer;
   timer.start();
   while (!*reply&&timer.elapsed()<2500) { QTest::qWait(20); }
   if (!*reply||!**reply) { return std::optional<std::string>{}; }
   const auto* result=std::get_if<udp::lookup::ReplyBody>(&((***reply).body()));
   if (!result) { return std::optional<std::string>{}; }
   const auto* values=std::get_if<udp::lookup::FoundValues>(&result->result);
   return std::optional(values&&!values->values.empty()?values->values.front().bytes:std::string{});
  };
  std::optional<std::string> actual;
  const auto refresh=[&] {
   client.service->updateSubscriptionCatalog(std::span{&hash,1},{},1000);
   actual=readPresence();
   return actual&&!actual->empty();
  };
  if (initialHits<10) {
   QTRY_VERIFY_WITH_TIMEOUT(refresh(),10000);
   QVERIFY(actual->front()=='\0');
   const auto body=core::Document::parse(actual->substr(1));
   QVERIFY(body&&body->find("v")&&body->find("z")&&body->find("h")&&body->find("s"));
   QCOMPARE(body->find("v")->integer,static_cast<std::int64_t>(presence.version));
   QCOMPARE(body->find("z")->integer,static_cast<std::int64_t>(presence.signedSize));
   QCOMPARE(body->find("h")->bytes,std::string_view(presence.publicationHash.data(),presence.publicationHash.size()));
   QCOMPARE(body->find("s")->bytes,std::string_view(presence.signature));
   const auto replicated=[&] {
    Wall clock;
    const auto stored=peer.database->read(sha1,contact(peer.endpoint()),24,0,clock);
    return stored&&*stored&&std::ranges::any_of((**stored).values,[&](const auto& value) {
     return value.bytes==*actual&&value.flags==(initialHits<3?0x20:0);
    });
   };
   QTRY_VERIFY_WITH_TIMEOUT(replicated(),9000);
  }

  const auto associationReplicated=[&](std::string_view association,std::uint8_t expectedFlags) {
   client.service->updateSubscriptionCatalog(std::span{&hash,1},{},1000);
   Wall clock;
   const auto stored=peer.database->read(association,contact(peer.endpoint()),24,0,clock);
   return stored&&*stored&&std::ranges::any_of((**stored).values,[&](const auto& value) {
    const auto hint=search::decodeSubscriptionAssociationHint(value.bytes);
    return hint&&hint->version==presence.version&&hint->fixedRandom==0xe7&&value.flags==expectedFlags&&
        QByteArray(hint->shortId.data(),hint->shortId.size()).toHex().toUpper().toStdString()==sid;
   });
  };
  if (initialHits==10) {
   const auto control=search::subscriptionAssociationDhtKey(*core::TorrentHash::parse(controlHash));
   QVERIFY(control);
   QTRY_VERIFY_WITH_TIMEOUT(associationReplicated({control->data(),control->size()},0x30),12000);
   QVERIFY(!associationReplicated(rawAssociationKey,0x30)&&!associationReplicated(rawAssociationKey,0x10));
   QTRY_VERIFY_WITH_TIMEOUT(presenceReads>0,6000);
   const auto local=readPresence();
   QVERIFY(local&&local->empty());
   Wall clock;
   const auto stored=peer.database->read(sha1,contact(peer.endpoint()),24,0,clock);
   QVERIFY(stored&&*stored);
   QCOMPARE((**stored).values.size(),std::size_t{10});
  } else {
   QTRY_VERIFY_WITH_TIMEOUT(associationReplicated(rawAssociationKey,initialHits==3?0x10:0x30),12000);
  }
  {
   Wall clock;
   const auto privateAssociation=peer.database->read(
       {privateAssociationKey->data(),privateAssociationKey->size()},contact(peer.endpoint()),24,0,clock);
   QVERIFY(privateAssociation&&(!*privateAssociation||(**privateAssociation).values.empty()));
  }
  const auto original=core::Document::parse(std::string(publicSeed->find("config")->bytes));
  QVERIFY(original&&original->find("subs"));
  auto privateSource=core::Document::parse(*core::encodeValue(original->find("subs")->children.front()));
  QVERIFY(privateSource&&privateSource->replaceValue("is_public","i0e"));
  write(client.root.path()+"/subscriptions.config","d4:subsl"+privateSource->serialize()+"ee");
  const auto privateValue=readPresence();
  QVERIFY(privateValue&&privateValue->empty());

  const auto* anonymous=fixture->find("i2p");
  QVERIFY(anonymous);
  save(*anonymous,client.unique);
  const auto privatePublication=search::readSavedSubscriptionSeed(*client.lease,anonymous->find("hash")->bytes,
      search::SubscriptionSeedKey::Publication,search::SubscriptionSeedNetwork::I2P,1000);
  QVERIFY(privatePublication&&*privatePublication&&(**privatePublication).metainfo.presence);
  const auto& anonymousSeed=(**privatePublication).metainfo;
  const auto anonymousKey=QCryptographicHash::hash(QByteArray::fromStdString(anonymousSeed.presence->applicationKey),
      QCryptographicHash::Sha1).toStdString();
  QCOMPARE(anonymousKey.size(),key.size());
  std::ranges::copy(anonymousKey,key.begin());
  client.service->updateSubscriptionCatalog(std::span{&anonymousSeed.publicationHash,1},{},1000);
  QTest::qWait(2200);
  const auto notPublic=readPresence();
  QVERIFY(notPublic&&notPublic->empty());
  const auto anonymousAssociationKey=search::subscriptionAssociationDhtKey(*core::TorrentHash::parse(client.unique));
  QVERIFY(anonymousAssociationKey);
  Wall clock;
  const auto anonymousAssociation=peer.database->read({anonymousAssociationKey->data(),anonymousAssociationKey->size()},
      contact(peer.endpoint()),24,0,clock);
  QVERIFY(anonymousAssociation&&(!*anonymousAssociation||(**anonymousAssociation).values.empty()));
  client.close();
 }
 void subscriptionsPublishSavedSingletons_data() {
  QTest::addColumn<int>("network");
  QTest::newRow("IPv4")<<0;
  QTest::newRow("IPv6")<<3;
 }
 void subscriptionsPublishSavedSingletons() {
  QFETCH(int,network);
  Seed peer(network);
  Client client(1,peer);
  const std::string feed="https://singleton.example.invalid/releases.rss";
  const auto digest=QCryptographicHash::hash(QByteArray::fromStdString(feed),QCryptographicHash::Sha1).first(10);
  search::SingletonSubscriptionPublication singleton{feed,"Release feed",17,false,{}};
  QCOMPARE(digest.size(),static_cast<qsizetype>(singleton.shortId.size()));
  std::ranges::copy(digest,singleton.shortId.begin());
  QVERIFY(search::installSingletonSubscription(*client.lease,singleton));
  const auto saved=search::parseSubscriptionIndex(read(client.root.path()+"/subscriptions.config"));
  QVERIFY(saved&&saved->rows.size()==1&&!saved->rows.front().subscribed);
  QVERIFY(search::subscribeDiscoveredSubscription(*client.lease,saved->rows.front().selected,false));
  {
   auto config=storage::ConfigFile::load(*client.lease,"subscriptions.config");
   const auto* rows=config?config->document().find("subs"):nullptr;
   QVERIFY(rows&&rows->children.size()==1&&client.common.size()==20);
   auto row=core::Document::parse(core::encodeValue(rows->children.front()).value());
   QVERIFY(row&&row->replaceValue("assoc","ld1:h20:"+client.common+"1:wi1eee")&&row->replaceValue("rand","i21e"));
   QVERIFY(config->document().replaceValue("subs","l"+row->serialize()+"e")&&config->save(*client.lease));
  }
  const auto candidates=search::savedSubscriptionSeedCandidates(*client.lease,search::SubscriptionSeedNetwork::Public,true);
  QVERIFY(candidates&&candidates->size()==1&&candidates->front().singleton);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  const search::SubscriptionAssociationHint hint{singleton.shortId,1,0};
  const auto key=search::subscriptionPublicationDhtKey(hint);
  QVERIFY(key);
  const auto stored=[&] {
   client.service->updateSubscriptionCatalog(std::span{&candidates->front().hash,1},{},1000);
   Wall clock;
   const auto reply=peer.database->read({key->data(),key->size()},contact(peer.endpoint()),24,0,clock);
   return reply&&*reply&&std::ranges::any_of((**reply).values,[&](const auto& value) {
    const auto publication=search::readSingletonSubscriptionPublication(hint,value.bytes);
    return publication&&*publication==singleton;
   });
  };
  QTRY_VERIFY_WITH_TIMEOUT(stored(),10000);
  const auto target=core::TorrentHash::parse(client.common);
  QVERIFY(target);
  const auto association=search::subscriptionAssociationDhtKey(*target);
  QVERIFY(association);
  const auto storedAssociation=[&] {
   client.service->updateSubscriptionCatalog(std::span{&candidates->front().hash,1},{},1000);
   Wall clock;
   const auto reply=peer.database->read({association->data(),association->size()},contact(peer.endpoint()),24,0,clock);
   return reply&&*reply&&std::ranges::any_of((**reply).values,[&](const auto& value) {
    return search::decodeSubscriptionAssociationHint(value.bytes)==search::SubscriptionAssociationHint{singleton.shortId,1,21};
   });
  };
  QTRY_VERIFY_WITH_TIMEOUT(storedAssociation(),10000);
  client.close();
 }
 void subscriptionsRelayMixedI2pMappings_data() {
  QTest::addColumn<int>("network");
  QTest::newRow("IPv4")<<0;
  QTest::newRow("IPv6")<<3;
 }
 void subscriptionsRelayMixedI2pMappings() {
  QFETCH(int,network);
  const auto fixturePath=qEnvironmentVariable("BIGLYBTC_SUBSCRIPTION_SEED_FIXTURE");
  if (fixturePath.isEmpty()) { QSKIP("Java subscription fixture was not supplied"); }
  const auto fixture=core::Document::parse(read(fixturePath));
  QVERIFY(fixture&&fixture->find("i2p"));
  const auto* anonymous=fixture->find("i2p");
  const auto config=core::Document::parse(std::string(anonymous->find("config")->bytes));
  QVERIFY(config&&config->find("subs")&&!config->find("subs")->children.empty());
  const auto seed=search::makeSubscriptionSeed(config->find("subs")->children.front(),
      std::string(anonymous->find("payload")->bytes),1000);
  QVERIFY(seed&&seed->anonymous&&seed->presence);
  const auto version=search::encodeSubscriptionPresence(*seed->presence,10);
  QVERIFY(version);

  Seed peer(network);
  Client client(1,peer);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  const auto relay=client.service->subscriptionRelay(*client.lease);
  QVERIFY(relay);
  QTemporaryDir foreign;
  const auto unrelated=storage::ProfileLease::acquire(std::filesystem::path(foreign.path().toStdU16String()));
  QVERIFY(unrelated&&!client.service->subscriptionRelay(*unrelated));
  QVERIFY(!relay("unrelated key",*version));
  QVERIFY(!relay(seed->presence->applicationKey,*version+"x"));
  const auto contains=[&](std::string_view key,std::string_view value) {
   Wall clock;
   const auto results=peer.database->read(key,contact(peer.endpoint()),8,0,clock);
   return results&&*results&&std::ranges::any_of((**results).values,[&](const auto& item) {
    return item.bytes==value&&item.flags==0x50;
   });
  };
  QTRY_VERIFY_WITH_TIMEOUT(relay(seed->presence->applicationKey,*version),2500);
  const std::string_view versionKey(seed->presence->dhtKey.data(),seed->presence->dhtKey.size());
  QTRY_VERIFY_WITH_TIMEOUT(contains(versionKey,*version),8000);

  const std::string feed="http://singletontest.i2p/releases.rss";
  const auto singletonId=QCryptographicHash::hash(QByteArray::fromStdString(feed),QCryptographicHash::Sha1).first(10);
  const auto singletonKey="subscription:publish:"+singletonId.toHex().toUpper().toStdString()+":1";
  lt::entry content;
  content["v"]=1;
  content["x"]["a"]=1;
  content["x"]["key"]=feed;
  content["x"]["name"]="Release feed";
  const auto singletonWire=std::string(1,'\0')+bytes(content);
  const auto singletonDigest=QCryptographicHash::hash(QByteArray::fromStdString(singletonKey),QCryptographicHash::Sha1);
  content["x"]["a"]=0;
  QVERIFY(!relay(singletonKey,std::string(1,'\0')+bytes(content)));
  QVERIFY(relay(singletonKey,singletonWire));
  QTRY_VERIFY_WITH_TIMEOUT(contains({singletonDigest.constData(),static_cast<std::size_t>(singletonDigest.size())},
      singletonWire),8000);

  search::SubscriptionAssociationHint hint;
  hint.shortId.fill(0x43);
  hint.version=seed->presence->version;
  hint.fixedRandom=53;
  const auto association=search::encodeSubscriptionAssociationHint(hint);
  QVERIFY(association);
  const auto target=core::TorrentHash::parse(client.common);
  QVERIFY(target);
  const auto key=search::subscriptionAssociationDhtKey(*target);
  QVERIFY(key);
  const auto applicationKey="subscription:assoc:"+target->hex();
  const std::string_view associationWire(association->data(),association->size());
  QVERIFY(relay(applicationKey,associationWire));
  QTRY_VERIFY_WITH_TIMEOUT(contains({key->data(),key->size()},associationWire),8000);
  client.close();
  QVERIFY(!relay(seed->presence->applicationKey,*version));
 }
 void subscriptionsServeAuthorizedDdbReads_data() {
  QTest::addColumn<int>("network");
  QTest::newRow("IPv4")<<0;
  QTest::newRow("IPv6")<<3;
 }
 void subscriptionsServeAuthorizedDdbReads() {
  QFETCH(int,network);
  const auto fixturePath=qEnvironmentVariable("BIGLYBTC_SUBSCRIPTION_SEED_FIXTURE");
  if(fixturePath.isEmpty()) { QSKIP("Java subscription fixture was not supplied"); }
  const auto fixture=core::Document::parse(read(fixturePath));
  QVERIFY(fixture&&fixture->find("new"));
  const auto& row=*fixture->find("new");
  const auto field=[&](std::string_view key)->std::string_view {
   const auto* value=row.find(key);
   need(value&&value->type==core::Node::Type::Bytes,"Java subscription fixture bytes");
   return value->bytes;
  };
  Seed peer(network);
  Client client(1,peer);
  const auto file=field("file");
  const auto base=file.substr(0,file.rfind('.'));
  write(client.root.path()+"/subscriptions.config",field("config"));
  write(client.root.path()+"/subs/"+QString::fromStdString(std::string(base)),field("payload"));
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);

  constexpr std::int64_t creationSeconds=1000;
  const auto lookup=field("lookup");
  auto saved=search::readSavedSubscriptionSeed(*client.lease,lookup,search::SubscriptionSeedKey::DdbLookup,
      search::SubscriptionSeedNetwork::Public,creationSeconds);
  QVERIFY(saved&&*saved);
  const auto expected=search::subscriptionSeedDdbResponse((**saved).metainfo);
  QVERIFY(expected);
  const auto hashes=std::span{&(**saved).metainfo.publicationHash,1};
  client.service->updateSubscriptionCatalog(hashes,{},creationSeconds);

  const auto handler=QCryptographicHash::hash(
      "org.gudy.azureus2.pluginsimpl.local.ddb.DDBaseTTTorrent",QCryptographicHash::Sha1).toStdString();
  QVERIFY(peer.actor->registerTransferHandler(handler,false,this,[](auto){},
      []()->std::optional<std::uint64_t>{return 1;},udp::TransferMode::Read));
  std::optional<udp::TransferOutcome> reply;
  const auto request=[&](std::string_view key,std::chrono::seconds time) {
   reply.reset();
   return peer.actor->readTransfer({client.ip,client.port},55,handler,std::string(key),this,
       [&](auto result){reply.emplace(std::move(result));},std::chrono::steady_clock::now()+time);
  };
  QVERIFY(request(lookup,1s));
  QTRY_VERIFY_WITH_TIMEOUT(reply.has_value(),2000);
  QVERIFY(!*reply);

  client.service->updateSubscriptionCatalog(hashes,hashes,creationSeconds);
  QVERIFY(request(lookup,5s));
  QTRY_VERIFY_WITH_TIMEOUT(reply.has_value(),6000);
  QVERIFY2(bool(*reply),qPrintable(QString("DDB outcome %1").arg(reply->has_value()?-1:static_cast<int>(reply->error()))));
  QCOMPARE(**reply,*expected);

  auto wrong=std::string(lookup);
  wrong.front()^=1;
  QVERIFY(request(wrong,1s));
  QTRY_VERIFY_WITH_TIMEOUT(reply.has_value(),2000);
  QVERIFY(!*reply);

  auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");
  QVERIFY(config&&config->document().replaceValue("Plugin.DHT.dht.torrent_xfer.enable","i0e"));
  QVERIFY(config->save(*client.lease));
  client.service->updateSubscriptionCatalog(hashes,hashes,creationSeconds);
  QVERIFY(request(lookup,1s));
  QTRY_VERIFY_WITH_TIMEOUT(reply.has_value(),2000);
  QVERIFY(!*reply);
  client.close();
 }
#endif
 void delayedRatingChatProfileJobsCannotOutliveCancellation_data(){QTest::addColumn<int>("action");QTest::newRow("cancel")<<0;QTest::newRow("disable")<<1;QTest::newRow("close")<<2;}
 void delayedRatingChatProfileJobsCannotOutliveCancellation(){
  QFETCH(int,action);Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);noRcm(client);autoRatingChat(client,true);localRating(client,client.common,5);auto source=storage::readRatingChat(*client.lease,ratingHash(client.common));QVERIFY(source);const auto roomKey=source->roomKey;
  {auto held=client.lease->sourceAccess();QVERIFY(held);QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(noticeView(client,client.common).has_value(),3000);QVERIFY(!noticeView(client,client.common)->created);if(action==0){QVERIFY(client.service->cancelRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(!noticeView(client,client.common)->running,3000);}else if(action==1){autoRatingChat(client,false);}else{client.service->requestStop();QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->closing,3000);}}
  if(action==2){client.service->join();}else{QTRY_VERIFY_WITH_TIMEOUT(noticeView(client,client.common)&&!noticeView(client,client.common)->running,7000);QTest::qWait(200);}QVERIFY(!noticeView(client,client.common)->created);auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(config);QVERIFY(!config->document().find(app::ChatProfile::configKey(roomKey)));auto store=storage::TorrentStateStore::open(*client.lease);QVERIFY(store);auto state=store->loadAttributes(*client.lease,ratingHash(client.common));QVERIFY(state);QVERIFY(!state->document().find("attributes")->find("Plugin.azrating.chatState"));client.close();
 }
 void ratingReadFindsExistingChatAndOnlySignedMessagesBecomeUnread_data(){QTest::addColumn<int>("network");QTest::newRow("IPv4")<<0;QTest::newRow("IPv6")<<3;}
 void ratingReadFindsExistingChatAndOnlySignedMessagesBecomeUnread(){
  QFETCH(int,network);Seed seed(network);Client first(1,seed),second(2,seed);QTRY_VERIFY_WITH_TIMEOUT(first.ready()&&second.ready(),12000);noRcm(first);noRcm(second);const auto hash=ratingHash(first.common);auto source=storage::readDownloadChat(*first.lease,hash);QVERIFY(source);const auto room=source->roomKey;QVERIFY(second.service->joinRoom(room));QTRY_VERIFY_WITH_TIMEOUT(!second.service->snapshot()->rooms.empty()&&second.service->snapshot()->rooms[0].canSend,6000);QVERIFY(second.service->send(room,"Generated automatic history one"));QTRY_COMPARE_WITH_TIMEOUT(second.service->snapshot()->messages.size(),std::size_t{1},3000);QVERIFY(second.service->send(room,"Generated automatic history two"));QTRY_COMPARE_WITH_TIMEOUT(second.service->snapshot()->messages.size(),std::size_t{2},3000);auto channel=services::msgsync::PeekChannel::open(room);QVERIFY(channel);const auto& listen=channel->discoveryKey();const auto key=QCryptographicHash::hash(QByteArray(reinterpret_cast<const char*>(listen.data()),listen.size()),QCryptographicHash::Sha1).toStdString();const auto member=[&]{Wall clock;auto found=seed.database->read(key,contact(seed.endpoint()),32,0,clock);return found&&*found&&!(**found).values.empty();};QTRY_VERIFY_WITH_TIMEOUT(member(),12000);QVERIFY(first.service->snapshot()->downloadRooms.empty());autoRatingChat(first,true);QVERIFY(first.service->readRatings(hash));const auto download=[&]()->std::optional<app::DownloadChatRoomSnapshot>{for(const auto& row:first.service->snapshot()->downloadRooms){if(row.hash==hash.hex()){return row;}}return {};};QTRY_VERIFY_WITH_TIMEOUT(download()&&download()->room.joined,25000);QTRY_VERIFY_WITH_TIMEOUT(download()->messages&&download()->messages->size()==2,12000);QCOMPARE(download()->room.unread,2U);QVERIFY(first.service->snapshot()->rooms.empty());QVERIFY(first.service->snapshot()->selected.empty());std::optional<app::DownloadChatPeekSnapshot> preview;for(const auto& row:first.service->snapshot()->downloadPeeks){if(row.hash==hash.hex()){preview=row;}}QVERIFY(preview);QCOMPARE(preview->summary.messages,2);QCOMPARE(preview->summary.nodes,0);QVERIFY(preview->summary.results>0);auto cfg=storage::ConfigFile::load(*first.lease,"biglybt.config");QVERIFY(cfg);auto identity=storage::chatIdentityStamp(cfg->document(),app::ChatProfile::configKey(room));QVERIFY(identity);autoRatingChat(first,false);QTest::qWait(200);QVERIFY(download()->room.joined);QVERIFY(first.service->openDownloadChat(hash));QTRY_VERIFY_WITH_TIMEOUT(download()->room.canSend,6000);cfg=storage::ConfigFile::load(*first.lease,"biglybt.config");QVERIFY(cfg);auto again=storage::chatIdentityStamp(cfg->document(),app::ChatProfile::configKey(room));QVERIFY(again);QCOMPARE(*again,*identity);first.close();second.close();
 }
 void automaticDownloadPeekDoesNotOpenPrivateOrDisabledRooms(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);const auto hash=ratingHash(client.common);QVERIFY(client.service->readRatings(hash));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,12000);QVERIFY(client.service->snapshot()->downloadPeeks.empty());QVERIFY(client.service->snapshot()->downloadRooms.empty());autoRatingChat(client,true);const auto privateHash=ratingHash(client.privateHash);QVERIFY(client.service->readRatings(privateHash));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.privateHash)&&!ratingView(client,client.privateHash)->running,12000);const auto finished=[&]{for(const auto& row:client.service->snapshot()->downloadPeeks){if(row.hash==privateHash.hex()&&!row.running){return true;}}return false;};QTRY_VERIFY_WITH_TIMEOUT(finished(),6000);QVERIFY(client.service->snapshot()->downloadRooms.empty());auto cfg=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(cfg);QVERIFY(!cfg->document().find(app::ChatProfile::configKey("Download: Generated private.bin {"+privateHash.hex()+"}")));client.close();
 }
 void ownedDownloadPeekFindsActualRooms_data(){QTest::addColumn<int>("network");QTest::newRow("IPv4")<<0;QTest::newRow("IPv6")<<3;}
 void ownedDownloadPeekFindsActualRooms(){
  QFETCH(int,network);Seed seed(network);Client first(1,seed),second(2,seed);QTRY_VERIFY_WITH_TIMEOUT(first.ready()&&second.ready(),12000);noRcm(first);noRcm(second);const auto hash=ratingHash(first.common);auto source=storage::readDownloadChat(*first.lease,hash);QVERIFY(source);const auto room=source->roomKey;QVERIFY(second.service->joinRoom(room));const auto joined=[&]{for(const auto& entry:second.service->snapshot()->rooms){if(entry.settings.key==room&&entry.canSend){return true;}}return false;};QTRY_VERIFY_WITH_TIMEOUT(joined(),6000);QVERIFY(second.service->send(room,"Generated existing room content"));QTRY_COMPARE_WITH_TIMEOUT(second.service->snapshot()->messages.size(),std::size_t{1},3000);
  auto channel=services::msgsync::PeekChannel::open(room);QVERIFY(channel);const auto& listen=channel->discoveryKey();const auto key=QCryptographicHash::hash(QByteArray(reinterpret_cast<const char*>(listen.data()),listen.size()),QCryptographicHash::Sha1).toStdString();const auto member=[&]{Wall clock;auto values=seed.database->read(key,contact(seed.endpoint()),32,0,clock);return values&&*values&&!(**values).values.empty();};QTRY_VERIFY_WITH_TIMEOUT(member(),12000);const auto before=read(first.root.path()+"/downloads.config");QVERIFY(first.service->peekDownloadChat(hash));const auto view=[&]()->std::optional<app::DownloadChatPeekSnapshot>{for(const auto& value:first.service->snapshot()->downloadPeeks){if(value.hash==hash.hex()){return value;}}return {};};QTRY_VERIFY_WITH_TIMEOUT(view()&&!view()->running,12000);QVERIFY2(view()->summary.results>0,view()->status.c_str());QCOMPARE(view()->summary.messages,1);QVERIFY(first.service->snapshot()->rooms.empty());QVERIFY(first.service->snapshot()->selected.empty());QCOMPARE(read(first.root.path()+"/downloads.config"),before);auto cfg=storage::ConfigFile::load(*first.lease,"biglybt.config");QVERIFY(cfg);QVERIFY(!cfg->document().find(app::ChatProfile::configKey(room)));QVERIFY(first.service->joinRoom("Generated independent general room"));QTRY_COMPARE_WITH_TIMEOUT(first.service->snapshot()->selected,std::string("Generated independent general room"),4000);QVERIFY(first.service->openDownloadChat(hash));const auto download=[&]()->std::optional<app::DownloadChatRoomSnapshot>{for(const auto& row:first.service->snapshot()->downloadRooms){if(row.hash==hash.hex()){return row;}}return {};};QTRY_VERIFY_WITH_TIMEOUT(download()&&download()->room.canSend,6000);QTRY_VERIFY_WITH_TIMEOUT(download()->messages&&download()->messages->size()==1,10000);QCOMPARE(download()->messages->back().text,std::string("Generated existing room content"));QCOMPARE(first.service->snapshot()->selected,std::string("Generated independent general room"));QVERIFY(std::ranges::none_of(first.service->snapshot()->rooms,[&](const auto& entry){return entry.settings.key==room;}));const auto packet=download()->messages;QVERIFY(first.service->setReadingRoom(room));QTest::qWait(100);QCOMPARE(download()->messages,packet);QVERIFY(first.service->send(room,"Generated Native download reply"));QTRY_COMPARE_WITH_TIMEOUT(second.service->snapshot()->messages.size(),std::size_t{2},10000);QCOMPARE(second.service->snapshot()->messages.back().text,std::string("Generated Native download reply"));cfg=storage::ConfigFile::load(*first.lease,"biglybt.config");QVERIFY(cfg&&cfg->document().find(app::ChatProfile::configKey(room)));const auto retained=download()->messages;const auto nodes=download()->room.nodes;const auto lastRequest=first.service->snapshot()->downloadPeeks[0].request;QVERIFY(first.service->openDownloadChat(hash));QTRY_VERIFY_WITH_TIMEOUT(view()&&view()->request>lastRequest&&!view()->running,4000);QCOMPARE(download()->messages,retained);QCOMPARE(download()->room.nodes,nodes);auto store=storage::TorrentStateStore::open(*first.lease);QVERIFY(store);{auto access=first.lease->sourceAccess();QVERIFY(access);auto state=store->loadAttributes(*first.lease,hash);QVERIFY(state);const auto* attr=state->document().find("attributes");QVERIFY(attr);auto encoded=core::encodeValue(*attr);QVERIFY(encoded);auto attrs=core::Document::parse(*encoded);QVERIFY(attrs);QVERIFY(attrs->replaceValue("networks","l3:I2Pe"));QVERIFY(store->saveAttributes(*first.lease,*state,attrs->serialize()));}auto denied=first.service->send(room,"Generated denied after network withdrawal");QVERIFY(denied);bool refused=false;const auto limit=std::chrono::steady_clock::now()+3s;while(!refused&&std::chrono::steady_clock::now()<limit){for(const auto& result:first.service->takeResults()){if(result.request==*denied){refused=result.failure.has_value();}}QTest::qWait(10);}QVERIFY(refused);QCOMPARE(download()->messages->size(),std::size_t{2});QCOMPARE(second.service->snapshot()->messages.size(),std::size_t{2});first.close();second.close();
 }
 void classicAutoSpeedPingsAreOptInAndUseTheOwnedSocket(){
  Seed seed;
  Client client(1,seed);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);
  QTest::qWait(100);
  QVERIFY(!client.service->snapshot()->autoSpeedProbe);
  client.service->setAutoSpeedProbeEpoch(11);
  const auto valid=[&](std::uint64_t epoch){
   const auto sample=client.service->snapshot()->autoSpeedProbe;
   return sample&&sample->epoch==epoch&&std::ranges::any_of(sample->rtt,[](auto rtt){return rtt>=0;});
  };
  QTRY_VERIFY_WITH_TIMEOUT(valid(11),12000);
  client.service->setAutoSpeedProbeEpoch(0);
  QTRY_VERIFY_WITH_TIMEOUT(!client.service->snapshot()->autoSpeedProbe,1000);
  client.service->setAutoSpeedProbeEpoch(12);
  QTRY_VERIFY_WITH_TIMEOUT(valid(12),12000);
 }
 void sizeLookupPublishesOneSignedSwarmMergeSuggestion(){
  constexpr std::int64_t size=80*1024*1024;
  Seed seed;
  Client client(1,seed,false,false,false,size,std::chrono::milliseconds(25));
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);
  autoRatingChat(client,true);
  Wall clock;
  const auto key=rc::sizeAssociationKey(size);
  const std::string binary(reinterpret_cast<const char*>(key.data()),key.size());
  rc::Item alternative;alternative.hash=std::string(20,'M');alternative.title="Generated alternative";alternative.networks=1;
  const auto encoded=rc::encodeAssociation(alternative);QVERIFY(encoded);
  auto self=alternative;self.hash=client.common;self.title="Generated original";
  const auto echoed=rc::encodeAssociation(self);QVERIFY(echoed);
  QVERIFY(seed.database->putLocal(binary,*echoed,1,clock));
  const auto hash=ratingHash(client.common);
  const auto live=std::make_shared<std::atomic<bool>>(true);
  const auto messages=[&] {
   const auto snapshot=client.service->snapshot();
   for(const auto& room:snapshot->downloadRooms){
    if(room.hash==hash.hex()&&room.messages){return *room.messages;}
   }
   return std::vector<services::msgsync::RoomMessage>{};
  };
  const auto lookup=[&] {
   const auto completed=client.service->snapshot()->discoveryNetwork.completed;
   client.service->searchSwarmMerge({{hash,size,{},live}});
   return completed;
  };
  auto completed=lookup();
  QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->discoveryNetwork.completed>completed,12000);
  QCOMPARE(messages().size(),std::size_t{0}); // The source hash is never advertised to itself.
  QVERIFY(seed.database->putLocal(binary,*encoded,2,clock));
  autoRatingChat(client,false);
  completed=lookup();
  QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->discoveryNetwork.completed>completed,12000);
  QTest::qWait(350);
  QCOMPARE(messages().size(),std::size_t{0});
  autoRatingChat(client,true);
  lookup();
  QTRY_COMPARE_WITH_TIMEOUT(messages().size(),std::size_t{2},12000);
  const auto history=messages();
  const auto magnet="magnet:?xt=urn:btih:"+rc::base32(alternative.hash);
  QVERIFY(std::ranges::any_of(history,[&](const auto& row){
   return row.text.find(magnet)!=std::string::npos&&row.text.find("same file size")!=std::string::npos
       &&row.local&&row.origin==1&&row.flashOverride;
  }));
  QVERIFY(std::ranges::any_of(history,[](const auto& row){
   return row.text.find("Swarm_Merging")!=std::string::npos&&row.origin==1;
  }));
  QVERIFY(std::ranges::none_of(history,[&](const auto& row){return row.text.find(rc::base32(client.common))!=std::string::npos;}));
  completed=lookup();
  QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->discoveryNetwork.completed>completed,12000);
  QTest::qWait(500);
  QCOMPARE(messages().size(),std::size_t{2});
  QVERIFY(!QFileInfo::exists(client.root.path()+"/payload"));
 }
 void ownedRatingNoticesReachTheOtherDownloadChat_data(){QTest::addColumn<int>("network");QTest::newRow("IPv4")<<0;QTest::newRow("IPv6")<<3;}
 void ownedRatingNoticesReachTheOtherDownloadChat(){
  QFETCH(int,network);Seed seed(network);Client first(1,seed),second(2,seed);QTRY_VERIFY_WITH_TIMEOUT(first.ready()&&second.ready(),12000);noRcm(first);noRcm(second);autoRatingChat(first,true);autoRatingChat(second,true);localRating(first,first.common,5);localRating(second,second.common,4);QVERIFY(first.service->publishRating(ratingHash(first.common)));QVERIFY(second.service->publishRating(ratingHash(second.common)));
  QTRY_VERIFY_WITH_TIMEOUT(noticeView(first,first.common)&&!noticeView(first,first.common)->running,15000);QTRY_VERIFY_WITH_TIMEOUT(noticeView(second,second.common)&&!noticeView(second,second.common)->running,15000);auto one=noticeView(first,first.common),two=noticeView(second,second.common);QVERIFY2(one->created,one->status.c_str());QVERIFY2(two->created,two->status.c_str());QCOMPARE(one->room,two->room);auto source=storage::readRatingChat(*first.lease,ratingHash(first.common));QVERIFY(source&&source->written);source=storage::readRatingChat(*second.lease,ratingHash(second.common));QVERIFY(source&&source->written);QVERIFY(first.service->snapshot()->selected.empty());QVERIFY(second.service->snapshot()->selected.empty());QVERIFY(std::ranges::none_of(first.service->snapshot()->rooms,[&](const auto& room){return room.settings.key==one->room;}));QVERIFY(first.service->joinRoom(one->room));QVERIFY(second.service->joinRoom(two->room));
  auto received=[](Client& client,std::string_view text){auto snapshot=client.service->snapshot();return snapshot&&std::ranges::any_of(snapshot->messages,[&](const auto& message){return !message.local&&message.text==text&&message.origin==1;});};QTRY_VERIFY_WITH_TIMEOUT(received(first,"Rating: 4, Fixture")&&received(second,"Rating: 5, Fixture"),30000);for(auto* client:{&first,&second}){const auto snapshot=client->service->snapshot();const auto room=std::ranges::find_if(snapshot->rooms,[&](const auto& row){return row.settings.key==one->room;});QVERIFY(room!=snapshot->rooms.end());QVERIFY(!room->settings.sharedNickname);QCOMPARE(room->settings.nickname,std::string{});}const auto previous=one->request;QVERIFY(first.service->publishRating(ratingHash(first.common)));QTRY_VERIFY_WITH_TIMEOUT(noticeView(first,first.common)&&noticeView(first,first.common)->request!=previous&&noticeView(first,first.common)->status=="Waiting for chat synchronisation",12000);QVERIFY(noticeView(first,first.common)->running);QVERIFY(!noticeView(first,first.common)->created);QVERIFY(first.service->cancelRatings(ratingHash(first.common)));QTRY_VERIFY_WITH_TIMEOUT(!noticeView(first,first.common)->running,3000);first.close();second.close();
 }
 void automaticRatingChatRespectsConfigurationAndPrivatePolicy(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);noRcm(client);localRating(client,client.common,5);QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(noticeView(client,client.common)&&!noticeView(client,client.common)->running,10000);QVERIFY(!noticeView(client,client.common)->created);auto store=storage::TorrentStateStore::open(*client.lease);QVERIFY(store);auto state=store->loadAttributes(*client.lease,ratingHash(client.common));QVERIFY(state);QVERIFY(!state->document().find("attributes")->find("Plugin.azrating.chatState"));autoRatingChat(client,true);localRating(client,client.privateHash,5);QVERIFY(client.service->publishRating(ratingHash(client.privateHash)));QTRY_VERIFY_WITH_TIMEOUT(noticeView(client,client.privateHash)&&!noticeView(client,client.privateHash)->running,10000);QVERIFY(!noticeView(client,client.privateHash)->created);state=store->loadAttributes(*client.lease,ratingHash(client.privateHash));QVERIFY(state);QVERIFY(!state->document().find("attributes")->find("Plugin.azrating.chatState"));QVERIFY(client.service->readRatingsByHash(ratingHash(std::string(20,'Q')),1));QTest::qWait(150);QVERIFY(!noticeView(client,std::string(20,'Q')));client.close();
 }
 void lateDdbContinuationCannotOutliveItsPermission_data(){QTest::addColumn<int>("network");QTest::addColumn<int>("action");for(int net:{0,3}){for(int action:{0,1,2}){QTest::newRow(qPrintable(QString("network%1-action%2").arg(net).arg(action)))<<net<<action;}}}
 void lateDdbContinuationCannotOutliveItsPermission(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);QFETCH(int,action);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);const std::string raw(20,'L');const auto hash=ratingHash(raw);const auto root=QByteArray::fromStdString(ratingKey(raw));const auto child=QCryptographicHash::hash(root,QCryptographicHash::Sha1);const auto value=plugins::rating::RatingData::create(4,u"Generated",u"Held child").encode();QVERIFY(value);QByteArray packed(1,'\1');packed.append(char(value->size()>>8));packed.append(char(value->size()));packed.append(value->data(),qsizetype(value->size()));QVERIFY(seed.originalCommand("PACK "+root.toHex()+" "+packed.toHex(),"PUT"));packed[0]='\0';QVERIFY(seed.originalCommand("PACK "+child.toHex()+" "+packed.toHex(),"PUT"));QVERIFY(seed.originalCommand("HOLD "+child.toHex()+" 1","HOLD"));const auto before=read(client.root.path()+"/downloads.config");QVERIFY(client.service->readRatingsByHash(hash,1));QTRY_VERIFY_WITH_TIMEOUT(seed.originalCommand("SEEN "+child.toHex()+" 1","SEEN 1"),10000);QVERIFY(ratingView(client,raw,true)->running);QCOMPARE(ratingView(client,raw,true)->received,std::size_t{1});
  if(action==0){QVERIFY(client.service->cancelRatingsByHash(hash,1));QTRY_VERIFY_WITH_TIMEOUT(!ratingView(client,raw,true)->running,3000);}else if(action==1){auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(config);QVERIFY(config->document().replaceValue("PluginInfo.azrating.enabled","i0e"));QVERIFY(config->save(*client.lease));}else{client.close();}
  QVERIFY(seed.originalCommand("RELEASE "+child.toHex()+" 1","RELEASE"));if(action!=2){QTRY_VERIFY_WITH_TIMEOUT(!ratingView(client,raw,true)->running,7000);QTest::qWait(150);auto result=ratingView(client,raw,true);QVERIFY(!result->current);QCOMPARE(result->ratings.count(),std::size_t{0});QVERIFY(!result->cacheSaved);}QCOMPARE(read(client.root.path()+"/downloads.config"),before);QVERIFY(!QFileInfo::exists(client.root.path()+"/active/"+QString::fromStdString(hash.hex())+".dat"));client.close();
 }
 void repeatedDdbDiversificationStopsAtTheDepthBudget_data(){QTest::addColumn<int>("network");QTest::newRow("IPv4")<<0;QTest::newRow("IPv6")<<3;}
 void repeatedDdbDiversificationStopsAtTheDepthBudget(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);const std::string raw(20,'B');const auto value=plugins::rating::RatingData::create(3,u"Generated",u"Depth budget").encode();QVERIFY(value);QVERIFY(seed.originalCommand("PUT * "+QByteArray::fromStdString(*value).toHex(),"PUT"));QVERIFY(seed.originalCommand("DIV * 2","DIV"));const auto before=read(client.root.path()+"/downloads.config");QVERIFY(client.service->readRatingsByHash(ratingHash(raw),1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,raw,true)&&!ratingView(client,raw,true)->running,15000);auto result=ratingView(client,raw,true);QVERIFY(!result->current);QCOMPARE(result->status,std::string("DDB diversification depth limit reached"));QCOMPARE(result->ratings.count(),std::size_t{0});QVERIFY(!result->cacheSaved);QCOMPARE(read(client.root.path()+"/downloads.config"),before);client.close();
 }
 void diversifiedPackedRatingsUseLogicalContinuationKey_data(){QTest::addColumn<int>("network");QTest::addColumn<int>("type");QTest::newRow("IPv4 frequency")<<0<<2;QTest::newRow("IPv4 size")<<0<<3;QTest::newRow("IPv6 frequency")<<3<<2;QTest::newRow("IPv6 size")<<3<<3;}
 void diversifiedPackedRatingsUseLogicalContinuationKey(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);QFETCH(int,type);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);const std::string raw(20,'D');const auto root=ratingKey(raw);nodes::NodeId base{};std::copy_n(reinterpret_cast<const std::uint8_t*>(root.data()),20,base.begin());
  auto pack=[](int score,bool next){auto value=plugins::rating::RatingData::create(score,u"Generated",u"Branch").encode();need(bool(value),"Generated rating");QByteArray result(1,next?'\1':'\0');result.append(char(value->size()>>8));result.append(char(value->size()));result.append(value->data(),qsizetype(value->size()));return result.toHex();};
  QVERIFY(seed.originalCommand("DIV "+QByteArray::fromStdString(root).toHex()+" "+QByteArray::number(type),"DIV"));QVERIFY(seed.originalCommand("PACK "+QByteArray::fromStdString(root).toHex()+" "+pack(4,true),"PUT"));for(unsigned n=0;n<10;++n){auto key=services::msgsync::diversifiedDiscoveryKey(base,n);QVERIFY(key);QVERIFY(seed.originalCommand("PACK "+QByteArray(reinterpret_cast<const char*>(key->data()),20).toHex()+" "+pack(2,false),"PUT"));}const auto chain=QCryptographicHash::hash(QByteArray::fromStdString(root),QCryptographicHash::Sha1);QVERIFY(seed.originalCommand("PACK "+chain.toHex()+" "+pack(5,false),"PUT"));const auto before=read(client.root.path()+"/downloads.config");QVERIFY(client.service->readRatingsByHash(ratingHash(raw),1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,raw,true)&&!ratingView(client,raw,true)->running,18000);auto result=ratingView(client,raw,true);QVERIFY2(result->current,result->status.c_str());const std::size_t branches=type==2?1:2;QCOMPARE(result->received,2+branches);QCOMPARE(result->ratings.count(),2+branches);QCOMPARE(result->ratings.average(),float(9+2*branches)/float(2+branches));QCOMPARE(result->decodeErrors,std::size_t{0});QVERIFY(!result->cacheSaved&&!result->localFallback);QCOMPARE(read(client.root.path()+"/downloads.config"),before);client.close();
 }
 void ratingPublicationFollowsOriginalJavaDiversification_data(){diversifiedPackedRatingsUseLogicalContinuationKey_data();}
 void ratingPublicationFollowsOriginalJavaDiversification(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);QFETCH(int,type);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);localRating(client,client.common,5);const auto root=ratingKey(client.common);nodes::NodeId base{};std::copy_n(reinterpret_cast<const std::uint8_t*>(root.data()),20,base.begin());QVERIFY(seed.originalCommand("DIV "+QByteArray::fromStdString(root).toHex()+" "+QByteArray::number(type),"DIV"));QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,25000);auto result=ratingView(client,client.common);QVERIFY2(result->current,result->status.c_str());const std::size_t branches=type==2?10:2;QCOMPARE(result->storesConfirmed,1+branches);auto local=storage::readSharedDistributedRating(*client.lease,ratingHash(client.common));QVERIFY(local);auto value=local->local.local.value.encode();QVERIFY(value);std::set<unsigned> first;for(unsigned n=0;n<10;++n){auto key=services::msgsync::diversifiedDiscoveryKey(base,n);QVERIFY(key);if(seed.originalCommand("HAS "+QByteArray(reinterpret_cast<const char*>(key->data()),20).toHex()+" "+QByteArray::fromStdString(*value).toHex(),"HAS 1")){first.insert(n);}}QCOMPARE(first.size(),branches);
  // Existing mapping skips the root and keeps the size-publication pair fixed.
  QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)->request!=result->request&&!ratingView(client,client.common)->running,25000);auto again=ratingView(client,client.common);QVERIFY2(again->current,again->status.c_str());QCOMPARE(again->storesConfirmed,branches);std::set<unsigned> after;for(unsigned n=0;n<10;++n){auto key=services::msgsync::diversifiedDiscoveryKey(base,n);QVERIFY(key);if(seed.originalCommand("HAS "+QByteArray(reinterpret_cast<const char*>(key->data()),20).toHex()+" "+QByteArray::fromStdString(*value).toHex(),"HAS 1")){after.insert(n);}}QCOMPARE(after,first);client.close();
 }
 void packedRatingsFollowOriginalJavaContinuationKeys_data(){QTest::addColumn<int>("network");QTest::newRow("Java IPv4")<<0;QTest::newRow("Java IPv6")<<3;}
 void packedRatingsFollowOriginalJavaContinuationKeys(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);
  const std::string raw(20,'P');const auto root=ratingKey(raw);const auto child=QCryptographicHash::hash(QByteArray::fromStdString(root),QCryptographicHash::Sha1).toStdString();const auto four=plugins::rating::RatingData::create(4,u"Generated",u"Duplicate").encode(),five=plugins::rating::RatingData::create(5,u"Generated",u"Continuation").encode();QVERIFY(four&&five);
  auto packed=[](bool next,const std::vector<std::string>& entries){QByteArray result(1,next?'\1':'\0');for(const auto& entry:entries){result.append(char(entry.size()>>8));result.append(char(entry.size()));result.append(entry.data(),qsizetype(entry.size()));}return result;};
  QVERIFY(seed.originalCommand("PACK "+QByteArray::fromStdString(root).toHex()+" "+packed(true,{*four,*four}).toHex(),"PUT"));QVERIFY(seed.originalCommand("PACK "+QByteArray::fromStdString(child).toHex()+" "+packed(false,{*five}).toHex(),"PUT"));const auto before=read(client.root.path()+"/downloads.config");QVERIFY(client.service->readRatingsByHash(ratingHash(raw),1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,raw,true)&&!ratingView(client,raw,true)->running,15000);auto result=ratingView(client,raw,true);QVERIFY2(result->current,result->status.c_str());QCOMPARE(result->received,std::size_t{3});QCOMPARE(result->ratings.count(),std::size_t{3});QCOMPARE(result->ratings.average(),13.0f/3.0f);QCOMPARE(result->decodeErrors,std::size_t{0});QVERIFY(!result->localFallback&&!result->cacheSaved);QCOMPARE(read(client.root.path()+"/downloads.config"),before);QVERIFY(!QFileInfo::exists(client.root.path()+"/active/"+QString::fromStdString(ratingHash(raw).hex())+".dat"));client.close();
 }
 void emptyPackedRatingUsesOnlyOwnedFallback(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),0,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);localRating(client,client.common,5);QVERIFY(seed.originalCommand("PACK "+QByteArray::fromStdString(ratingKey(client.common)).toHex()+" 00","PUT"));QVERIFY(client.service->readRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,12000);auto owned=ratingView(client,client.common);QVERIFY2(owned->current,owned->status.c_str());QCOMPARE(owned->received,std::size_t{0});QVERIFY(owned->localFallback);QCOMPARE(owned->ratings.average(),5.0f);const auto path=client.root.path()+"/active/"+QString::fromStdString(ratingHash(client.common).hex())+".dat";const auto before=read(path);QVERIFY(client.service->readRatingsByHash(ratingHash(client.common),1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common,true)&&!ratingView(client,client.common,true)->running,12000);auto generic=ratingView(client,client.common,true);QVERIFY2(generic->current,generic->status.c_str());QCOMPARE(generic->received,std::size_t{0});QCOMPARE(generic->ratings.count(),std::size_t{0});QVERIFY(!generic->localFallback&&!generic->cacheSaved);QCOMPARE(read(path),before);client.close();
 }
 void arbitraryHashReadExchangesWithOriginalJavaTransport_data(){QTest::addColumn<int>("network");QTest::newRow("Java hash IPv4")<<0;QTest::newRow("Java hash IPv6")<<3;}
 void arbitraryHashReadExchangesWithOriginalJavaTransport(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);const std::string raw(20,'J');const auto payload=plugins::rating::RatingData::create(3,u"Java",u"Generated arbitrary hash").encode();QVERIFY(payload);QVERIFY(seed.originalCommand("PUT "+QByteArray::fromStdString(ratingKey(raw)).toHex()+" "+QByteArray::fromStdString(*payload).toHex(),"PUT"));QVERIFY(client.service->readRatingsByHash(ratingHash(raw),1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,raw,true)&&!ratingView(client,raw,true)->running,15000);const auto result=ratingView(client,raw,true);QVERIFY2(result->current,result->status.c_str());QCOMPARE(result->ratings.average(),3.0f);QCOMPARE(result->ratings.count(),std::size_t{1});QVERIFY(!result->localFallback&&!result->cacheSaved&&!result->publishing);QCOMPARE(result->storesAttempted,std::size_t{0});QVERIFY(!QFileInfo::exists(client.root.path()+"/active/"+QString::fromStdString(ratingHash(raw).hex())+".dat"));client.close();
 }

 void concurrentHashReadsShareWorkAndLateCancelledReplyHasNoEffect(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);const std::string raw(20,'C');const auto hash=ratingHash(raw);const auto key=ratingKey(raw);Wall clock;const auto value=plugins::rating::RatingData::create(4,u"Remote",u"Generated delayed").encode();QVERIFY(value);QVERIFY(seed.database->putLocal(key,*value,1,clock));std::vector<std::move_only_function<void(bool)>> held;QVERIFY(seed.actor->setLocalReadPreflight([&](std::string requested,auto done){if(requested==key){held.push_back(std::move(done));}else{done(true);}return true;}));QVERIFY(client.service->readRatingsByHash(hash,1));QTRY_VERIFY_WITH_TIMEOUT(!held.empty(),7000);const auto request=ratingView(client,raw,true)->request;QVERIFY(client.service->readRatingsByHash(hash,1));QTest::qWait(200);QCOMPARE(ratingView(client,raw,true)->request,request);QCOMPARE(held.size(),std::size_t{1});QVERIFY(!client.service->cancelRatingsByHash(hash,999));QVERIFY(client.service->cancelRatingsByHash(hash,1));QTRY_VERIFY_WITH_TIMEOUT(!ratingView(client,raw,true)->running,3000);for(auto& reply:held){reply(true);}held.clear();QTest::qWait(200);QVERIFY(!ratingView(client,raw,true)->current);QCOMPARE(ratingView(client,raw,true)->ratings.count(),std::size_t{0});QVERIFY(!QFileInfo::exists(client.root.path()+"/active/"+QString::fromStdString(hash.hex())+".dat"));client.close();
 }

 void readByHashDoesNotNeedLibraryMembershipAcrossIpFamilies_data(){QTest::addColumn<int>("network");QTest::newRow("Public IPv4")<<0;QTest::newRow("Public IPv6")<<3;}
 void readByHashDoesNotNeedLibraryMembershipAcrossIpFamilies(){
  QFETCH(int,network);Seed seed(network);Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);noRcm(client);const std::string raw(20,'H');const auto hash=ratingHash(raw);const auto before=read(client.root.path()+"/downloads.config");const auto payload=plugins::rating::RatingData::create(4,u"Generated",u"By-hash comment").encode();QVERIFY(payload);Wall clock;QVERIFY(seed.database->putLocal(ratingKey(raw),*payload,1,clock));QVERIFY(!client.service->readRatingsByHash(hash,999));QVERIFY(client.service->readRatingsByHash(hash,1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,raw,true)&&!ratingView(client,raw,true)->running,12000);const auto result=ratingView(client,raw,true);QVERIFY2(result->current,result->status.c_str());QVERIFY(result->byHash);QCOMPARE(result->ratings.average(),4.0f);QCOMPARE(result->ratings.count(),std::size_t{1});QVERIFY(result->ratings.retained());QVERIFY(!result->cacheSaved&&!result->localFallback&&!result->publishing);QCOMPARE(result->storesAttempted,std::size_t{0});QCOMPARE(read(client.root.path()+"/downloads.config"),before);QVERIFY(!QFileInfo::exists(client.root.path()+"/active/"+QString::fromStdString(hash.hex())+".dat"));client.close();
 }
 void readByHashIsIsolatedFromOwnedFallbackAndCannotPersistAnAverage(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);localRating(client,client.common,5);const auto hash=ratingHash(client.common);QVERIFY(client.service->readRatings(hash));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,10000);QVERIFY(ratingView(client,client.common)->localFallback);const auto state=client.root.path()+"/active/"+QString::fromStdString(hash.hex())+".dat";const auto before=read(state);QVERIFY(client.service->readRatingsByHash(hash,1));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common,true)&&!ratingView(client,client.common,true)->running,10000);const auto generic=ratingView(client,client.common,true);QVERIFY2(generic->current,generic->status.c_str());QCOMPARE(generic->ratings.count(),std::size_t{0});QVERIFY(!generic->localFallback&&!generic->cacheSaved);QCOMPARE(read(state),before);QCOMPARE(ratingView(client,client.common)->ratings.average(),5.0f);client.close();
 }

 void ratingLateReplyAfterPluginRevocationCannotPopulateTheCache(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);localRating(client,client.common,5);Wall clock;auto payload=plugins::rating::RatingData::create(4,u"Remote",u"Generated delayed").encode();QVERIFY(payload);QVERIFY(seed.database->putLocal(ratingKey(client.common),*payload,1,clock));std::vector<std::move_only_function<void(bool)>> held;const auto key=ratingKey(client.common);QVERIFY(seed.actor->setLocalReadPreflight([&](std::string requested,auto done){if(requested==key){held.push_back(std::move(done));}else{done(true);}return true;}));QVERIFY(client.service->readRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(!held.empty(),7000);auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(config);QVERIFY(config->document().replaceValue("PluginInfo.azrating.enabled","i0e"));QVERIFY(config->save(*client.lease));for(auto& done:held){done(true);}held.clear();QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,7000);const auto result=ratingView(client,client.common);QVERIFY(!result->current);QCOMPARE(result->received,std::size_t{0});auto store=storage::TorrentStateStore::open(*client.lease);QVERIFY(store);auto state=store->loadAttributes(*client.lease,ratingHash(client.common));QVERIFY(state);QVERIFY(!state->document().find("attributes")->find("Plugin.azrating.globalRating"));client.close();
 }
 void oversizedOriginalRatingIsKeptLocallyAndNeverPublished(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);const auto hash=ratingHash(client.common);auto before=storage::readLocalRating(*client.lease,hash);QVERIFY(before);auto saved=storage::saveLocalRating(*client.lease,hash,before->attributesRevision,5,std::u16string(600,u'x'));QVERIFY(saved);QVERIFY(client.service->publishRating(hash));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,5000);QVERIFY(!ratingView(client,client.common)->current);QCOMPARE(ratingView(client,client.common)->storesAttempted,std::size_t{0});auto after=storage::readLocalRating(*client.lease,hash);QVERIFY(after);QCOMPARE(after->local.value.comment->size(),std::size_t{600});client.close();
 }

 void ratingCatalogUsesTheOriginalPublicationQueueAndSchedulesReadback(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);noRcm(client);localRating(client,client.common,5);localRating(client,client.unique,4);using Hint=plugins::rating::publication::ReadHint;const auto first=ratingHash(client.common),second=ratingHash(client.unique);std::vector<Hint> hints{{first.hex(),true,true,true,{},0},{second.hex(),false,true,true,{},0}};QVERIFY(client.service->updateRatingDownloads(hints));
  Wall clock;auto published=[&](const std::string& hash){auto values=seed.database->read(ratingKey(hash),contact(seed.endpoint()),30,0,clock);if(!values||!*values){return false;}return std::ranges::any_of((**values).values,[&](const auto& value){return value.originator.address.port==client.port&&value.flags==0x10;});};QTRY_VERIFY_WITH_TIMEOUT(published(client.common),15000);QTRY_VERIFY_WITH_TIMEOUT(published(client.unique),15000);QTRY_VERIFY_WITH_TIMEOUT((ratingView(client,client.common)&&!ratingView(client,client.common)->publishing&&ratingView(client,client.common)->current)||(ratingView(client,client.unique)&&!ratingView(client,client.unique)->publishing&&ratingView(client,client.unique)->current),25000);QVERIFY(client.service->updateRatingDownloads({}));client.close();
 }

 void ratingsExchangeWithOriginalJavaUdpTransport_data(){QTest::addColumn<int>("network");QTest::newRow("Java IPv4")<<0;QTest::newRow("Java IPv6")<<3;}
 void ratingsExchangeWithOriginalJavaUdpTransport(){
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java transport not configured");}QFETCH(int,network);Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network,QStringLiteral("ddb"));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),12000);noRcm(client);localRating(client,client.common,5);const auto remote=plugins::rating::RatingData::create(4,u"Java",u"Generated remote").encode();QVERIFY(remote);QVERIFY(seed.originalCommand("PUT "+QByteArray::fromStdString(ratingKey(client.common)).toHex()+" "+QByteArray::fromStdString(*remote).toHex(),"PUT"));QVERIFY(client.service->readRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,25000);QVERIFY2(ratingView(client,client.common)->current,ratingView(client,client.common)->status.c_str());QCOMPARE(ratingView(client,client.common)->ratings.average(),4.0f);QCOMPARE(ratingView(client,client.common)->received,std::size_t{1});QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&ratingView(client,client.common)->publishing&&!ratingView(client,client.common)->running,12000);QVERIFY2(ratingView(client,client.common)->storesConfirmed>0,ratingView(client,client.common)->status.c_str());auto local=storage::readSharedDistributedRating(*client.lease,ratingHash(client.common));QVERIFY(local);auto encoded=local->local.local.value.encode();QVERIFY(encoded);QVERIFY(seed.originalCommand("HAS "+QByteArray::fromStdString(ratingKey(client.common)).toHex()+" "+QByteArray::fromStdString(*encoded).toHex(),"HAS 1"));client.close();
 }
 void emptyRatingLookupUsesOnlyTheOriginalLocalFallbackAndServingIsRevoked(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);localRating(client,client.common,3);QVERIFY(client.service->readRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,10000);QVERIFY2(ratingView(client,client.common)->current,ratingView(client,client.common)->status.c_str());QVERIFY(ratingView(client,client.common)->localFallback);QCOMPARE(ratingView(client,client.common)->received,std::size_t{0});QCOMPARE(ratingView(client,client.common)->ratings.average(),3.0f);
  QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&ratingView(client,client.common)->publishing&&!ratingView(client,client.common)->running,10000);QVERIFY(ratingView(client,client.common)->storesConfirmed>0);auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(config);QVERIFY(config->document().replaceValue("PluginInfo.azrating.enabled","i0e"));QVERIFY(config->save(*client.lease));const auto key=ratingKey(client.common);nodes::NodeId target{};std::copy_n(reinterpret_cast<const std::uint8_t*>(key.data()),20,target.begin());std::optional<udp::FindValueOutcome> response;QVERIFY(seed.actor->findValue({client.ip,client.port},55,target,0,30,this,[&](auto reply){response.emplace(std::move(reply));},2s));QTRY_VERIFY_WITH_TIMEOUT(response.has_value(),3000);if(*response){if(const auto* body=std::get_if<udp::lookup::ReplyBody>(&(**response).body())){if(const auto* values=std::get_if<udp::lookup::FoundValues>(&body->result)){for(const auto& v:values->values){QVERIFY(v.originator.address.port!=client.port);}}}}QTRY_VERIFY_WITH_TIMEOUT(!ratingView(client,client.common)->current,3000);client.close();
 }

 void ratingsUseTheSharedDhtAcrossBothIpFamilies_data(){QTest::addColumn<int>("network");QTest::newRow("IPv4")<<0;QTest::newRow("IPv6")<<3;}
 void ratingsUseTheSharedDhtAcrossBothIpFamilies(){
  QFETCH(int,network);Seed seed(network);Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);noRcm(client);localRating(client,client.common,5);
  const auto remote=plugins::rating::RatingData::create(4,u"Generated",u"Remote comment").encode();QVERIFY(remote);Wall clock;QVERIFY(seed.database->putLocal(ratingKey(client.common),*remote,7,clock,services::azureus_db_runtime::LocalPublicationFlags::Anonymous));
  QVERIFY(client.service->readRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,10000);const auto result=ratingView(client,client.common);QVERIFY2(result->current,result->status.c_str());QCOMPARE(result->received,std::size_t{1});QCOMPARE(result->ratings.count(),std::size_t{1});QCOMPARE(result->ratings.average(),4.0f);QVERIFY(!result->localFallback);QCOMPARE(result->ratings.commentCount(),std::size_t{1});QVERIFY(result->cacheSaved);QCOMPARE(client.service->snapshot()->discoveryNetwork.publications,std::uint64_t{0});
  QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&ratingView(client,client.common)->publishing&&!ratingView(client,client.common)->running,12000);const auto published=ratingView(client,client.common);QVERIFY2(published->current,published->status.c_str());QVERIFY(published->storesConfirmed>0);auto values=seed.database->read(ratingKey(client.common),contact(seed.endpoint()),30,0,clock);QVERIFY(values&&*values);bool found=false;for(const auto& value:(**values).values){QVERIFY(value.bytes.find("generated-secret")==std::string::npos);if(value.originator.address.port==client.port){auto decoded=plugins::rating::decode(value.bytes);QVERIFY(decoded&&decoded->complete());QCOMPARE(decoded->value.score,5);QCOMPARE(value.flags,std::uint8_t{0x10});QVERIFY(value.bytes.size()<=storage::MaximumDdbRatingBytes);found=true;}}QVERIFY(found);client.close();
 }
 void malformedRemoteValuesSuppressLocalFallbackAndPrivatePublicRatingsRemainAllowed(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);noRcm(client);localRating(client,client.privateHash,5);Wall clock;QVERIFY(seed.database->putLocal(ratingKey(client.privateHash),"malformed",1,clock));QVERIFY(client.service->readRatings(ratingHash(client.privateHash)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.privateHash)&&!ratingView(client,client.privateHash)->running,10000);const auto row=ratingView(client,client.privateHash);QVERIFY2(row->current,row->status.c_str());QCOMPARE(row->received,std::size_t{1});QCOMPARE(row->decodeErrors,std::size_t{1});QVERIFY(!row->localFallback);QCOMPARE(row->ratings.count(),std::size_t{0});client.close();
 }
 void ratingCancellationAndPluginDisableDoNotPublish(){
  Seed seed;Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);localRating(client,client.common,5);QVERIFY(client.service->readRatings(ratingHash(client.common)));QVERIFY(client.service->cancelRatings(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&!ratingView(client,client.common)->running,5000);QVERIFY(!ratingView(client,client.common)->current);
  auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(config);QVERIFY(config->document().replaceValue("PluginInfo.azrating.enabled","i0e"));QVERIFY(config->save(*client.lease));QVERIFY(client.service->publishRating(ratingHash(client.common)));QTRY_VERIFY_WITH_TIMEOUT(ratingView(client,client.common)&&ratingView(client,client.common)->publishing&&!ratingView(client,client.common)->running,5000);QVERIFY(!ratingView(client,client.common)->current);QCOMPARE(ratingView(client,client.common)->storesAttempted,std::size_t{0});Wall clock;auto values=seed.database->read(ratingKey(client.common),contact(seed.endpoint()),30,0,clock);QVERIFY(values&&!*values);client.close();
 }

 void sharedOriginalAssociationExchangePersistsAndRespectsPrivacy_data(){QTest::addColumn<int>("network");QTest::newRow("IPv4")<<0;QTest::newRow("IPv6")<<3;}
 void directSwarmTagLookupUsesParentAttributesForTheExactPublicTorrent() {
  Seed seed;
  Client client(1,seed);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  auto settings=storage::ConfigFile::load(*client.lease,"biglybt.config");
  QVERIFY(settings);
  const auto* random=settings->document().find("rcm.random.id");
  QVERIFY(random && random->type==core::Node::Type::Integer);
  const auto randomId=std::bit_cast<std::int32_t>(std::uint32_t(random->integer)^7);
  lt::entry parent(lt::entry::dictionary_type{});
  parent["m"]=rc::encodeTags(std::array<std::string,3>{"same bucket","same bucket","_hidden_"});
  parent["g"]=rc::encodeTags(std::array<std::string,1>{"unrelated child"});
  parent["b"]=randomId%100;
  const auto key=rc::associationKey(client.common);
  Wall clock;
  QVERIFY(seed.database->putLocal(std::string(reinterpret_cast<const char*>(key.data()),20),bytes(parent),1,clock));
  QVERIFY(client.service->lookupSwarmTags(client.common));
  const auto finished=[&] {
   const auto snapshot=client.service->snapshot();
   return snapshot && snapshot->swarmTagLookup && !snapshot->swarmTagLookup->running;
  };
  QTRY_VERIFY_WITH_TIMEOUT(finished(),15000);
  const auto snapshot=client.service->snapshot();
  const auto lookup=snapshot->swarmTagLookup;
  QCOMPARE(lookup->hash,client.common);
  QCOMPARE(lookup->tags,(std::vector<std::string>{"same bucket","_hidden_"}));
  QVERIFY(snapshot->discoveries->items.empty());
  const auto updates=client.service->takeSwarmTagUpdates();
  QCOMPARE(updates.size(),std::size_t{1});
  const auto hash=ratingHash(client.common);
  QCOMPARE(updates.front().subject(),hash);
  QVERIFY(std::ranges::equal(updates.front().tags(),std::array<std::string,1>{"same bucket"}));
  auto store=storage::TorrentStateStore::open(*client.lease);
  QVERIFY(store);
  auto current=store->loadAttributes(*client.lease,hash);
  QVERIFY(current && updates.front().current(*client.lease,*current));
  QVERIFY(!current->document().find("attributes")->find("stag"));
  const auto encoded=updates.front().encodeCurrentAttributes(*client.lease,*current);
  QVERIFY(encoded && *encoded);
  QVERIFY(store->saveAttributes(*client.lease,*current,**encoded));
  const auto saved=store->loadAttributes(*client.lease,hash);
  QVERIFY(saved);
  const auto* tags=saved->document().find("attributes")->find("stag");
  QVERIFY(tags && tags->type==core::Node::Type::List && tags->children.size()==1);
  QCOMPARE(tags->children.front().bytes,std::string_view("same bucket"));

  const auto started=snapshot->discoveryNetwork.lookups;
  QVERIFY(client.service->lookupSwarmTags(client.privateHash));
  const auto refused=[&] {
   const auto current=client.service->snapshot();
   return current && current->swarmTagLookup && !current->swarmTagLookup->running &&
          current->swarmTagLookup->request!=lookup->request;
  };
  QTRY_VERIFY_WITH_TIMEOUT(refused(),15000);
  auto after=client.service->snapshot();
  QCOMPARE(after->swarmTagLookup->hash,client.privateHash);
  QVERIFY(after->swarmTagLookup->tags.empty());
  QCOMPARE(after->discoveryNetwork.lookups,started);
  QVERIFY(client.service->takeSwarmTagUpdates().empty());
  client.close();
 }
 void publicTagScanUsesAllCurrentSubjectsAndExcludesAssignedNames() {
  Seed seed;
  Client client(1,seed,false,true,true);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  lt::entry settings(lt::entry::dictionary_type{});
  settings["3"]["1"]["n"]="Known name";
  settings["3"]["1"]["c"]["pub"]=0;
  settings["3"]["1"]["o"]=lt::entry::list_type{lt::entry(rc::base32(client.common))};
  {
   const auto access=client.lease->sourceAccess(true);
   QVERIFY(access);
   write(client.root.path()+"/tag.config",bytes(settings));
  }
  const auto savedTags=read(client.root.path()+"/tag.config");
  const auto inventory=read(client.root.path()+"/downloads.config");
  const auto before=client.service->snapshot()->discoveryNetwork.lookups;
  Wall clock;
  for(const auto& id:std::array{client.common,client.unique,client.privateHash}){
   lt::entry value(lt::entry::dictionary_type{});
   value["m"]=rc::encodeTags(std::array<std::string,3>{"known NAME","_format_","New label"});
   value["g"]=rc::encodeTags(std::array<std::string,1>{"Child only"});
   value["h"]=std::string(20,'z');
   value["r"]=21;
   value["d"]="Generated scan value";
   const auto key=rc::associationKey(id);
   QVERIFY(seed.database->putLocal(std::string(reinterpret_cast<const char*>(key.data()),20),bytes(value),1,clock));
  }
  QVERIFY(client.service->scanSwarmTags());
  const auto finished=[&] {
   const auto snapshot=client.service->snapshot();
   return snapshot && snapshot->swarmTagScan&&!snapshot->swarmTagScan->running;
  };
  QTRY_VERIFY_WITH_TIMEOUT(finished(),30000);
  const auto snapshot=client.service->snapshot();
  const auto scan=snapshot->swarmTagScan;
  QCOMPARE(scan->total,std::size_t{3});
  QCOMPARE(scan->finished,std::size_t{3});
  QCOMPARE(scan->unavailable,std::size_t{1});
  QCOMPARE(snapshot->discoveryNetwork.lookups,before+2);
  QVERIFY(!snapshot->swarmTagLookup&&!scan->resultLimit&&scan->findings);
  std::map<std::string,std::set<std::string>> tags;
  for(const auto& finding:*scan->findings){
   QVERIFY(!finding.torrentTitle.empty()&&finding.foundOn>0);
   tags[finding.hash].insert(finding.tag);
  }
  QCOMPARE(tags.size(),std::size_t{2});
  QCOMPARE(tags[client.common],std::set<std::string>{"New label"});
  QCOMPARE(tags[client.unique],std::set<std::string>({"known NAME","New label"}));
  QCOMPARE(read(client.root.path()+"/downloads.config"),inventory);
  QCOMPARE(read(client.root.path()+"/tag.config"),savedTags);
  QVERIFY(!QFileInfo::exists(client.root.path()+"/payload"));

  {
   const auto hold=client.lease->sourceAccess(true);
   QVERIFY(hold);
   QVERIFY(client.service->scanSwarmTags());
   const auto loading=[&]{
    const auto current=client.service->snapshot();
    return current&&current->swarmTagScan&&current->swarmTagScan->running&&
       current->swarmTagScan->request>scan->request;
   };
   QTRY_VERIFY_WITH_TIMEOUT(loading(),5000);
   QVERIFY(client.service->cancelSwarmTagScan());
   QTRY_VERIFY_WITH_TIMEOUT(finished(),5000);
   const auto cancelled=client.service->snapshot();
   QCOMPARE(cancelled->swarmTagScan->status,std::string("Tag Discovery scan cancelled"));
   QCOMPARE(cancelled->discoveryNetwork.lookups,before+2);
   QCOMPARE(cancelled->swarmTagScan->findings,scan->findings);
  }

  const auto cancelledRequest=client.service->snapshot()->swarmTagScan->request;
  QVERIFY(client.service->scanSwarmTags());
  QTRY_VERIFY_WITH_TIMEOUT(finished()&&client.service->snapshot()->swarmTagScan->request>cancelledRequest,30000);
  const auto rescanned=client.service->snapshot();
  QCOMPARE(rescanned->discoveryNetwork.lookups,before+4);
  QCOMPARE(rescanned->swarmTagScan->findings,scan->findings);
  QCOMPARE(rescanned->swarmTagScan->finished,std::size_t{3});
  QCOMPARE(rescanned->swarmTagScan->unavailable,std::size_t{1});

  const auto present=rescanned->swarmTagScan;
  const auto pick=[&](std::string_view hash){
   return std::ranges::find_if(*present->findings,[&](const auto& row){
    return row.hash==hash&&row.tag=="New label";
   });
  };
  const auto first=pick(client.common),second=pick(client.unique);
  QVERIFY(first!=present->findings->end()&&second!=present->findings->end());
  const rc::TagScanSelection saved{present->request,first->hash,first->tag,first->foundOn};
  const rc::TagScanSelection sibling{present->request,second->hash,second->tag,second->foundOn};
  QVERIFY(present->contains(saved)&&present->contains(sibling));
  const auto left=std::ranges::find_if(*present->findings,[&](const auto& row){
   return !saved.matches(row)&&!sibling.matches(row);
  });
  QVERIFY(left!=present->findings->end());
  const rc::TagScanSelection remainingKey{present->request,left->hash,left->tag,left->foundOn};
  auto wrongTime=remainingKey;
  ++wrongTime.foundOn;
  auto wrongRequest=remainingKey;
  ++wrongRequest.request;
  QVERIFY(!present->contains(wrongTime)&&!present->contains(wrongRequest));
  QVERIFY(client.service->dismissSwarmTagFindings({wrongTime,saved,wrongRequest,sibling}));
  const auto removed=[&]{
   const auto current=client.service->snapshot();
   return current&&current->swarmTagScan&&!current->swarmTagScan->contains(saved)&&
       !current->swarmTagScan->contains(sibling);
  };
  QTRY_VERIFY_WITH_TIMEOUT(removed(),5000);
  const auto remaining=client.service->snapshot()->swarmTagScan;
  QVERIFY(remaining->contains(remainingKey)&&remaining->findings->size()==1);
  QCOMPARE(read(client.root.path()+"/tag.config"),savedTags);
  client.close();
 }
 void liveCategoryChangeReachesTheOwnedSeed() {
  Seed seed;
  Client client(1,seed,false,true,true);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  auto store=storage::CategoryStore::open(*client.lease);
  QVERIFY(store);
  auto before=(*store)->snapshot();
  QVERIFY(before);
  auto added=(*store)->create(*before,"Created live");
  QVERIFY(added && added->changed);
  const auto target=(*store)->readTarget(added->snapshot,ratingHash(client.common));
  QVERIFY(target);
  auto changed=(*store)->assign(added->snapshot,*target,std::string("Created live"));
  QVERIFY(changed && changed->changed);
  client.service->observeCategoryDefinitionChange(*client.lease,*before,added->snapshot,"Created live",true);
  const auto inventory=read(client.root.path()+"/downloads.config");
  QVERIFY(client.service->discoverNow());
  std::optional<std::string> observed;
  const auto hasCurrentLabel=[&] {
   observed=seed.association(client.common,client.unique);
   if (!observed) { return false; }
   const auto wire=core::Document::parse(*observed);
   const auto* tags=wire?wire->find("m"):nullptr;
   return tags && rc::decodeTags(tags->bytes)==std::vector<std::string>{"_v2_","created live"};
  };
  QTRY_VERIFY_WITH_TIMEOUT(hasCurrentLabel(),20000);
  const auto wire=core::Document::parse(*observed);
  QVERIFY(wire && wire->find("g"));
  QCOMPARE(rc::decodeTags(wire->find("g")->bytes),std::vector<std::string>({"_hybrid_","child category"}));
  QCOMPARE(read(client.root.path()+"/downloads.config"),inventory);
  QVERIFY(!QFileInfo::exists(client.root.path()+"/payload"));
  client.close();
 }
 void parentAndChildTorrentTagsReachTheOwnedSeed() {
  Seed seed;
  Client client(1,seed,false,true,true);
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
  lt::entry tags(lt::entry::dictionary_type{});
  auto& parentLabel=tags["3"]["1"];
  parentLabel["n"]="Parent label";
  parentLabel["c"]["pub"]=1;
  parentLabel["o"]=lt::entry::list_type{lt::entry(rc::base32(client.common))};
  auto& childLabel=tags["3"]["2"];
  childLabel["n"]="Child label";
  childLabel["c"]["pub"]=1;
  childLabel["o"]=lt::entry::list_type{lt::entry(rc::base32(client.unique))};
  auto& privateLabel=tags["3"]["3"];
  privateLabel["n"]="Private label";
  privateLabel["c"]["pub"]=0;
  privateLabel["o"]=lt::entry::list_type{lt::entry(rc::base32(client.unique))};
  {
   const auto gate=client.lease->sourceAccess(true);
   QVERIFY(gate);
   write(client.root.path()+"/tag.config",bytes(tags));
  }
  lt::entry remote(lt::entry::dictionary_type{});
  remote["m"]=rc::encodeTags(std::array<std::string,4>{"discovered","parent label","parent category","_internal_"});
  remote["g"]=rc::encodeTags(std::array<std::string,1>{"child only"});
  remote["h"]=std::string(20,'p');
  remote["r"]=198;
  remote["d"]="Generated remote association";
  const auto key=rc::associationKey(client.common);
  Wall clock;
  QVERIFY(seed.database->putLocal(std::string(reinterpret_cast<const char*>(key.data()),20),bytes(remote),1,clock));
  QVERIFY(client.service->discoverNow());
  std::optional<std::string> observed;
  const auto published=[&] {
   observed=seed.association(client.common,client.unique);
   return observed.has_value();
  };
  QTRY_VERIFY_WITH_TIMEOUT(published(),20000);
  const auto wire=core::Document::parse(*observed);
  QVERIFY(wire);
  const auto* parent=wire->find("m");
  const auto* child=wire->find("g");
  const auto* bucket=wire->find("b");
  QVERIFY(parent && parent->type==core::Node::Type::Bytes && child && child->type==core::Node::Type::Bytes);
  QVERIFY(bucket && bucket->type==core::Node::Type::Integer && bucket->integer>=-99 && bucket->integer<=99);
  const std::vector<std::string> expectedParent{"_v2_","parent category","parent label"};
  const std::vector<std::string> expectedChild{"_hybrid_","child category","child label"};
  QCOMPARE(rc::decodeTags(parent->bytes),expectedParent);
  QCOMPARE(rc::decodeTags(child->bytes),expectedChild);
  const auto hash=ratingHash(client.common);
  std::optional<app::SwarmTagUpdate> accepted;
  const auto handedOff=[&] {
   for (auto& proposal : client.service->takeSwarmTagUpdates()) {
    if (proposal.subject()==hash) { accepted=std::move(proposal); }
   }
   return accepted.has_value();
  };
  QTRY_VERIFY_WITH_TIMEOUT(handedOff(),10000);
  QVERIFY(std::ranges::equal(accepted->tags(),std::array<std::string,1>{"discovered"}));
  auto store=storage::TorrentStateStore::open(*client.lease);
  QVERIFY(store);
  auto before=store->loadAttributes(*client.lease,hash);
  QVERIFY(before && !before->document().find("attributes")->find("stag"));
  QVERIFY(accepted->current(*client.lease,*before));
  QVERIFY(!QFileInfo::exists(client.root.path()+"/payload"));
  client.close();
 }
 void sharedOriginalAssociationExchangePersistsAndRespectsPrivacy(){
  QFETCH(int,network);Seed seed(network);Client a(1,seed);QTRY_VERIFY_WITH_TIMEOUT(a.ready(),10000);QVERIFY(a.service->discoverNow());QTRY_VERIFY_WITH_TIMEOUT(seed.contains(a.common,a.unique),20000);QVERIFY(!seed.contains(a.common,a.privateHash));
  Client b(2,seed);QTRY_VERIFY_WITH_TIMEOUT(b.ready(),10000);QCOMPARE(a.common,b.common);const auto inventory=read(b.root.path()+"/downloads.config");QVERIFY(b.service->lookupDiscoveries(b.common));QTRY_VERIFY_WITH_TIMEOUT(b.found(a.unique),15000);QVERIFY(!b.found(a.privateHash));QVERIFY(!b.found(b.common));QVERIFY(!b.found(b.unique));
  QVERIFY(b.service->discoverNow());QTRY_VERIFY_WITH_TIMEOUT(seed.contains(b.common,b.unique),20000);QVERIFY(a.service->lookupDiscoveries(a.common));QTRY_VERIFY_WITH_TIMEOUT(a.found(b.unique),15000);
  const auto snapshot=b.service->snapshot()->discoveries;QVERIFY(snapshot->unread>0);app::SwarmDiscoveryChanges changes;for(const auto& item:snapshot->items){changes.read.push_back(item.key);}QVERIFY(b.service->changeDiscoveries(changes));QTRY_VERIFY_WITH_TIMEOUT(b.service->snapshot()->discoveries->unread==0,5000);
  b.close();QVERIFY(read(b.root.path()+"/downloads.config")==inventory);QVERIFY(!QFileInfo::exists(b.root.path()+"/payload"));auto saved=app::SwarmDiscoveryProfile::create(*b.lease);QVERIFY(saved);auto cold=(*saved)->refresh();QVERIFY(cold);QVERIFY(std::ranges::any_of((*cold)->items,[&](const rc::Item& item){return item.hash==a.unique;}));QCOMPARE((*cold)->unread,std::size_t(0));saved->reset();
  const auto root=b.root.path();b.lease.reset();auto held=storage::ProfileLease::acquire(root.toStdString());QVERIFY(held);a.close();
 }
 void actualOriginalJavaRcmTransportPublishesAndReturnsOriginalValues_data(){QTest::addColumn<int>("network");QTest::newRow("Java-IPv4")<<0;QTest::newRow("Java-IPv6")<<3;}
 void actualOriginalJavaRcmTransportPublishesAndReturnsOriginalValues(){
  QFETCH(int,network);
  if(!qEnvironmentVariableIsSet("BIGLYBTC_RCM_NETWORK_JAVA")){QSKIP("Original Java reference not configured");}
  Seed seed(qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_JAVA"),qEnvironmentVariable("BIGLYBTC_RCM_NETWORK_CLASSPATH"),network);Client a(1,seed);QTRY_VERIFY_WITH_TIMEOUT(a.ready(),12000);QVERIFY(a.service->discoverNow());QTRY_VERIFY_WITH_TIMEOUT(seed.contains(a.common,a.unique),20000);QVERIFY(!seed.contains(a.common,a.privateHash));const std::string generated(20,'J');seed.originalFinding(a.common,generated);QVERIFY(a.service->lookupDiscoveries(a.common));QTRY_VERIFY_WITH_TIMEOUT(a.found(generated),15000);const auto snapshot=a.service->snapshot()->discoveries;const auto found=std::ranges::find(snapshot->items,generated,&rc::Item::hash);QVERIFY(found!=snapshot->items.end());QCOMPARE(found->title,std::string("Generated Java finding"));QCOMPARE(found->seeds(),4);a.close();
 }
  void keywordSearchUsesSharedOwnerBloomAndRemoteResults_data(){QTest::addColumn<int>("network");QTest::newRow("search-IPv4")<<0;QTest::newRow("search-IPv6")<<3;QTest::newRow("search-BiglyBT")<<4;}
  void keywordSearchUsesSharedOwnerBloomAndRemoteResults(){
   QFETCH(int,network);Seed seed(network);std::size_t fetches=0,queries=0;rc::Item result;result.hash=std::string(20,'S');result.key=rc::base32(result.hash);result.title="Generated search result";result.size=1234;result.packedPeers=(5<<16)|2;result.randoms={1,2,3,4};result.tracker="https://generated.invalid/DO-NOT-SEND-KEY";
   const auto handler=rc::searchHandler(network==4);QVERIFY(seed.actor->registerTransferHandler(handler,false,this,[&](auto request){auto message=rc::decodeSearchRequest(request->request);if(!message){return;}rc::SearchResponse reply;if(message->operation==rc::SearchOperation::Query){++queries;reply.items.push_back(result);}else{++fetches;const std::array rows{result};auto blooms=rc::buildSearchBlooms(rows,{},1);if(!blooms){return;}reply.bloom=std::move(blooms->all);}auto encoded=rc::encodeSearchResponse(reply);if(encoded&&encoded->find("DO-NOT-SEND-KEY")==std::string::npos){static_cast<void>(seed.actor->answerTransfer(request->receipt,std::move(*encoded)));}},[]()->std::optional<std::uint64_t>{return 1;},udp::TransferMode::Read));
   Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);QVERIFY(client.service->searchDiscoveries({"Generated search"}));QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->discoverySearch&&std::ranges::any_of(client.service->snapshot()->discoverySearch->results,[&](const auto& item){return item.hash==result.hash;}),15000);QVERIFY(queries>0);QTRY_VERIFY_WITH_TIMEOUT(fetches>0,10000);const auto search=client.service->snapshot()->discoverySearch;QVERIFY(search->contacts<=50);QCOMPARE(search->results.size(),std::size_t{1});QVERIFY(search->results[0].tracker.empty());QTRY_VERIFY_WITH_TIMEOUT(!client.service->snapshot()->discoverySearch->running,5000);QVERIFY(!QFileInfo::exists(client.root.path()+"/payload"));client.close();
  }
  void keywordContactHintsReachAnotherOwnedPeerWithinTheSameSearch(){
   Seed first,second;std::size_t forwarded=0;const auto handler=rc::searchHandler(false);auto registerPeer=[&](Seed& seed,char hash,bool hints){return seed.actor->registerTransferHandler(handler,false,this,[&,hash,hints,actor=seed.actor.get()](auto request){auto message=rc::decodeSearchRequest(request->request);if(!message){return;}rc::SearchResponse reply;if(message->operation==rc::SearchOperation::Query){if(!hints){++forwarded;}rc::Item item;item.hash=std::string(20,hash);item.title="Generated hinted result";reply.items.push_back(item);if(hints){const auto peer=second.endpoint();reply.contacts.push_back({peer.address.toString().toStdString(),peer.port});reply.contacts.push_back({"10.1.2.3",43210});}}else{auto bloom=rc::SearchBloom::createForRelatedSearch(1000);if(!bloom){return;}reply.bloom=std::move(*bloom);}auto encoded=rc::encodeSearchResponse(reply);if(encoded){static_cast<void>(actor->answerTransfer(request->receipt,*encoded));}},[]()->std::optional<std::uint64_t>{return 1;},udp::TransferMode::Read);};QVERIFY(registerPeer(first,'F',true));QVERIFY(registerPeer(second,'S',false));Client client(1,first);QVERIFY(second.actor->attachKnownPeer({client.ip,client.port},55,std::chrono::steady_clock::now()+15s));QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);QVERIFY(client.service->searchDiscoveries({"Generated hinted"}));QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->discoverySearch&&client.service->snapshot()->discoverySearch->results.size()==2,15000);QVERIFY(forwarded>0);QVERIFY(client.service->snapshot()->discoverySearch->contacts<=50);QVERIFY(client.service->cancelDiscoverySearch());client.close();
  }
  void keywordSearchCancellationRevocationAndInboundBloomAreBounded(){
   Seed seed;std::vector<std::shared_ptr<const udp::TransferRequest>> held;const auto handler=rc::searchHandler(false);QVERIFY(seed.actor->registerTransferHandler(handler,false,this,[&](auto request){held.push_back(std::move(request));},[]()->std::optional<std::uint64_t>{return 1;},udp::TransferMode::Read));Client client(1,seed);QTRY_VERIFY_WITH_TIMEOUT(client.ready(),10000);
   std::optional<udp::TransferOutcome> bloom;auto fetch=rc::encodeSearchRequest({rc::SearchOperation::FetchBloom,{}});QVERIFY(fetch);QVERIFY(seed.actor->readTransfer({client.ip,client.port},55,handler,*fetch,this,[&](auto value){bloom.emplace(std::move(value));},std::chrono::steady_clock::now()+5s));QTRY_VERIFY_WITH_TIMEOUT(bloom.has_value(),6000);QVERIFY(*bloom);auto reply=rc::decodeSearchResponse(**bloom);QVERIFY(reply&&reply->bloom&&reply->bloom->bits()==1001);
   QVERIFY(client.service->searchDiscoveries({"Generated held"}));QTRY_VERIFY_WITH_TIMEOUT(client.service->snapshot()->discoverySearch&&client.service->snapshot()->discoverySearch->active>0,5000);const auto id=client.service->snapshot()->discoverySearch->id;QVERIFY(client.service->cancelDiscoverySearch());QTRY_VERIFY_WITH_TIMEOUT(!client.service->snapshot()->discoverySearch->running,5000);for(const auto& request:held){rc::SearchResponse late;rc::Item item;item.hash=std::string(20,'L');item.title="Generated held late";late.items.push_back(item);auto bytes=rc::encodeSearchResponse(late);if(bytes){static_cast<void>(seed.actor->answerTransfer(request->receipt,*bytes));}}QTest::qWait(250);QCOMPARE(client.service->snapshot()->discoverySearch->id,id);QVERIFY(client.service->snapshot()->discoverySearch->results.empty());
   auto cfg=storage::ConfigFile::load(*client.lease,"biglybt.config");QVERIFY(cfg);QVERIFY(cfg->document().replaceValue("rcm.overall.enabled","i0e"));QVERIFY(cfg->save(*client.lease));QVERIFY(client.service->refreshDiscoveries());QTRY_VERIFY_WITH_TIMEOUT(!client.service->snapshot()->discoveries->settings.enabled,5000);held.clear();QVERIFY(client.service->searchDiscoveries({"Generated revoked"}));QTest::qWait(1400);QVERIFY(held.empty());QVERIFY(client.service->cancelDiscoverySearch());client.close();
  }
 void aKnownPrivateHashCannotBeQueriedOrPublished(){
  Seed seed;Client a(1,seed,true);QTRY_VERIFY_WITH_TIMEOUT(a.ready(),10000);QVERIFY(a.service->lookupDiscoveries(a.common));QVERIFY(a.service->discoverNow());QTest::qWait(2200);QCOMPARE(a.service->snapshot()->discoveryNetwork.lookups,std::uint64_t(0));QCOMPARE(a.service->snapshot()->discoveryNetwork.publications,std::uint64_t(0));QVERIFY(!seed.contains(a.common,a.unique));a.close();
 }
 void disablingRcmRevokesLocalServingAndFutureRequests(){
  Seed seed;Client a(1,seed);QTRY_VERIFY_WITH_TIMEOUT(a.ready(),10000);QVERIFY(a.service->discoverNow());QTRY_VERIFY_WITH_TIMEOUT(seed.contains(a.common,a.unique),20000);auto cfg=storage::ConfigFile::load(*a.lease,"biglybt.config");QVERIFY(cfg);QVERIFY(cfg->document().replaceValue("rcm.overall.enabled","i0e"));QVERIFY(cfg->save(*a.lease));
  const auto key=rc::associationKey(a.common);std::optional<udp::FindValueOutcome> response;QVERIFY(seed.actor->attachKnownPeer({a.ip,a.port},55,std::chrono::steady_clock::now()+5s));QVERIFY(seed.actor->findValue({a.ip,a.port},55,key,0,30,this,[&](auto result){response.emplace(std::move(result));},5s));QTRY_VERIFY_WITH_TIMEOUT(response.has_value(),6000);QVERIFY(*response);const auto* body=std::get_if<udp::lookup::ReplyBody>(&(**response).body());QVERIFY(body);if(const auto* values=std::get_if<udp::lookup::FoundValues>(&body->result)){for(const auto& v:values->values){QVERIFY(v.originator.address.port!=a.port);}}
  const auto before=a.service->snapshot()->discoveryNetwork.lookups;QVERIFY(a.service->lookupDiscoveries(a.common));QTest::qWait(1500);QCOMPARE(a.service->snapshot()->discoveryNetwork.lookups,before);a.close();
 }
};
QTEST_GUILESS_MAIN(SwarmDiscoveryNetworkTests)
#include "swarm_discovery_network_tests.moc"
