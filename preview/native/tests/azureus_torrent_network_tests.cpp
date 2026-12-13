// SPDX-License-Identifier: GPL-2.0-or-later
#include "library_commands.hpp"
#include "general_chat_service.hpp"
#include "persistent_session.hpp"
#include "managed_file_details.hpp"
#include "azureus_contacts.hpp"
#include "original_torrent_identity_lt.hpp"
#include "subscription_seed_owner.hpp"
#ifdef BIGLYBTC_TEST_ADAPTIVE_SPEED
#include "automatic_speed_control.hpp"
#include "live_speed_mapper_binding.hpp"
#endif
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <set>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QUdpSocket>
#include <QTest>
#include <QProcess>
#include <QElapsedTimer>
#include <QNetworkDatagram>
#include "discovery.hpp"
#include <libtorrent/entry.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/hasher.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/torrent_info.hpp>
using namespace biglybtc;using namespace std::chrono_literals;
namespace {
namespace udp=services::azureus_udp;namespace nodes=services::azureus_nodes;namespace lt=libtorrent;
void ensure(bool okay,const char* why){if(!okay){throw std::runtime_error(why);}}
std::string encoded(const lt::entry& entry){std::string out;lt::bencode(std::back_inserter(out),entry);return out;}
void write(const QString& path,std::string_view bytes){ensure(QDir().mkpath(QFileInfo(path).absolutePath()),"Generated parent");QFile file(path);ensure(file.open(QIODevice::WriteOnly)&&file.write(bytes.data(),bytes.size())==static_cast<qint64>(bytes.size()),"Generated write");}
std::string read(const QString& path){QFile file(path);ensure(file.open(QIODevice::ReadOnly),"Generated read");return file.readAll().toStdString();}
template<class Metadata>
bool prepareSubscriptionSeedIdentity(Metadata& metadata,const lt::sha1_hash& hash) {
 if constexpr (requires { metadata.use_biglybt_subscription_hash(hash); }) {
  return metadata.use_biglybt_subscription_hash(hash);
 }
 return false;
}
struct Wall final:services::azureus_db_value::WallClock{std::int64_t nowMilliseconds()noexcept override{return QDateTime::currentMSecsSinceEpoch();}};
nodes::Contact contact(udp::Peer peer){nodes::ResolvedEndpoint endpoint;endpoint.address.port=peer.port;endpoint.address.length=peer.address.protocol()==QAbstractSocket::IPv4Protocol?4:16;
 if(endpoint.address.length==4){const auto ip=peer.address.toIPv4Address();for(int i=0;i<4;++i){endpoint.address.bytes[i]=static_cast<std::uint8_t>(ip>>(24-8*i));}}else{const auto ip=peer.address.toIPv6Address();std::copy_n(ip.c,16,endpoint.address.bytes.begin());}
 nodes::NodeCache cache;const auto resolved=cache.lookup(endpoint,55);ensure(bool(resolved),"Owned identity");nodes::Contact out;out.address=endpoint.address;out.protocol=55;out.id=resolved->id;return out;
}
class ShardedDht final:public QObject {
 QUdpSocket socket_;services::azureus_nodes::NodeCache cache_;
public:
 services::msgsync::DiscoveryKey base{};std::optional<services::azureus_values::Value> member;
 int rootValues=0,lastFlags=-1,lastMaximum=0;
 unsigned baseReads=0,shardReads=0,stores=0,rootStores=0;std::int8_t type=2;std::set<std::string> storedKeys;
 ShardedDht(){if(!socket_.bind(QHostAddress("127.122.31.1"),0)){throw std::runtime_error("Owned sharded seed");}connect(&socket_,&QUdpSocket::readyRead,this,[this]{drain();});}
 udp::Peer endpoint()const{return {socket_.localAddress(),socket_.localPort()};}
 void drain(){while(socket_.hasPendingDatagrams()){
  auto datagram=socket_.receiveDatagram();const std::string bytes=datagram.data().toStdString();services::azureus_dht::Context context;context.network=0;context.localVersion=55;context.now=QDateTime::currentMSecsSinceEpoch();auto header=services::azureus_dht::decodeHeader(services::azureus_dht::Kind::Request,bytes,context);if(!header){continue;}const auto& request=header->fields();services::azureus_dht::EncodeFields reply;reply.kind=services::azureus_dht::Kind::Reply;reply.network=0;reply.localVersion=55;reply.remoteVersion=request.originatorVersion;reply.connection=request.connection;reply.transaction=request.transaction;reply.now=context.now;reply.receivedAt=context.now;reply.instance=42;
  std::optional<std::string> wire;
  if(request.action==1028){reply.action=1029;udp::find::ReplyFields fields;fields.header=reply;fields.randomId=123;const std::vector<std::optional<services::azureus_positions::WirePosition>> positions;fields.positions=positions;const std::vector<services::azureus_nodes::Snapshot> contacts;fields.contacts=contacts;auto encoded=udp::find::encodeReply(fields);if(encoded){wire=std::move(*encoded);}}
  else if(request.action==1030){udp::lookup::Context query;query.header=context;auto decoded=udp::lookup::decode(services::azureus_dht::Kind::Request,bytes,query,cache_);if(!decoded){continue;}const auto* body=std::get_if<udp::lookup::RequestBody>(&decoded->body());if(!body){continue;}reply.action=1031;udp::lookup::ReplyFields fields;fields.header=reply;const std::string target=body->target,root(reinterpret_cast<const char*>(base.data()),base.size());std::vector<std::optional<services::azureus_values::Snapshot>> values;
   if(target==root){
    ++baseReads;
    fields.diversification=type;
    lastFlags=body->flags;
    lastMaximum=body->maximumValues;
    for(int i=0;i<rootValues;++i){
     const auto origin=contact({QHostAddress(QStringLiteral("127.42.1.%1").arg(i+1)),static_cast<quint16>(33000+i)});
     values.push_back(services::azureus_values::Snapshot{1,context.now,"0",
         services::azureus_nodes::Snapshot{true,origin.protocol,origin.address},0,0,-1});
    }
   }else{for(unsigned i=0;i<10;++i){auto key=services::msgsync::diversifiedDiscoveryKey(base,i);if(key&&target==std::string(reinterpret_cast<const char*>(key->data()),key->size())){++shardReads;if(member){values.push_back(services::azureus_values::Snapshot{member->version,member->created,member->bytes,services::azureus_nodes::Snapshot{true,member->originator.protocol,member->originator.address},member->flags,0,-1});}break;}}}fields.values=std::span<const std::optional<services::azureus_values::Snapshot>>(values);auto encoded=udp::lookup::encodeReply(fields);if(encoded){wire=std::move(*encoded);}
  }else if(request.action==1026){++stores;udp::storage::Context input;input.header=context;auto decoded=udp::storage::decode(services::azureus_dht::Kind::Request,bytes,input,cache_);if(!decoded){continue;}const auto* body=std::get_if<udp::storage::RequestBody>(&decoded->body());if(!body){continue;}for(const auto& key:body->keys){if(key==std::string(reinterpret_cast<const char*>(base.data()),20)){++rootStores;}else{storedKeys.insert(key);}}reply.action=1027;udp::storage::ReplyFields fields;fields.header=reply;const std::string types(body->keys.size(),'\1');fields.diversification=types;const auto encoded=udp::storage::encodeReply(fields);if(encoded){wire=std::move(*encoded);}}
  if(wire){socket_.writeDatagram(QByteArray::fromStdString(*wire),datagram.senderAddress(),datagram.senderPort());}
 }}
};

struct Seed {
 std::int32_t network=0;std::unique_ptr<udp::OwnedPingTransport> actor;std::shared_ptr<services::azureus_db_runtime::Owner> database;
 std::unique_ptr<QProcess> java;QTemporaryDir javaRoot;udp::Peer javaPeer;std::optional<udp::Peer> fixtureEndpoint;
 udp::Peer endpoint()const{return fixtureEndpoint?*fixtureEndpoint:actor?actor->endpoint():javaPeer;}
 ~Seed(){if(java){java->write("EXIT\n");if(!java->waitForFinished(2500)){java->kill();java->waitForFinished();}}}
 Seed(std::int32_t number,bool ipv6,const QString& command,const QString& classpath):network(number){
  QUdpSocket reserve;ensure(reserve.bind(ipv6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,0),"Reserve Java port");javaPeer={ipv6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,reserve.localPort()};reserve.close();
  java=std::make_unique<QProcess>();java->setProcessChannelMode(QProcess::SeparateChannels);java->start(command,{"-Dazureus.config.path="+javaRoot.path(),"-Duser.home="+javaRoot.path(),"--add-opens=java.base/java.net=ALL-UNNAMED","-cp",classpath,"AzureusTorrentPeer",javaRoot.path(),QString::number(network),QString::number(javaPeer.port)});ensure(java->waitForStarted(),"Original Java started");bool ready=false;QElapsedTimer elapsed;elapsed.start();while(elapsed.elapsed()<10000&&java->state()!=QProcess::NotRunning){java->waitForReadyRead(100);while(java->canReadLine()){if(java->readLine().startsWith("READY ")){ready=true;break;}}if(ready){break;}}if(!ready){qWarning().noquote()<<java->readAllStandardError();}ensure(ready,"Original Java UDP ready");
 }
 explicit Seed(std::int32_t number,bool ipv6):network(number){udp::Config config;config.network=network;config.servePings=true;config.routingScope=udp::RoutingScope::OwnedLoopback;config.maximumPeers=256;
  actor=std::make_unique<udp::OwnedPingTransport>(std::move(config));ensure(actor->start(ipv6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost).has_value(),"Owned router socket");
  const auto local=contact(actor->endpoint());auto router=services::azureus_router::RouterOwner::create(local.id);auto db=services::azureus_db_runtime::Owner::create();ensure(bool(router)&&bool(db),"Owned router/database");database=std::move(*db);ensure(database->bindLocal(local).has_value(),"Owned DB origin");
  ensure(actor->serveDatabase(std::move(*router),database,[]{return true;},[](auto done){done(true);return true;}).has_value(),"Owned DB service");
 }
 bool has(const nodes::NodeId& key,quint16 tcp){if(java){const auto hex=QByteArray(reinterpret_cast<const char*>(key.data()),20).toHex();java->write("HAS "+hex+" "+QByteArray::number(tcp)+"\n");java->waitForBytesWritten(1000);if(!java->canReadLine()){java->waitForReadyRead(1000);}return java->readLine().trimmed()=="HAS 1";}Wall clock;const auto found=database->read(std::string(reinterpret_cast<const char*>(key.data()),20),contact(actor->endpoint()),64,0,clock);if(!found||!*found){return false;}
  for(const auto& value:(*found)->values){ensure(value.bytes.find("generated-secret")==std::string::npos&&value.bytes.find("http")==std::string::npos,"Tracker credentials never enter DHT values");if(tcp==0){if(value.bytes=="0"&&value.flags==0){return true;}continue;}if(value.bytes==std::to_string(tcp)||value.bytes.starts_with(std::to_string(tcp)+";")){return true;}}return false;
 }
};
struct Client {
 QTemporaryDir root{QStringLiteral("/tmp/biglybtc-azureus-engine-XXXXXX")};QString profile,payload,state;
 std::optional<core::TorrentHash> hash;storage::OriginalFullInfoHashes full;QByteArray body;
 std::unique_ptr<QTcpServer> reserveTcp;std::unique_ptr<QUdpSocket> reserveUdp;quint16 port=0;bool v6=false,crypto=false;
 std::optional<storage::ProfileLease> lease;std::unique_ptr<engine::PersistentSession> engine;std::unique_ptr<app::GeneralChats> chats;
 Client(bool complete,bool ipv6,bool encrypted,std::set<unsigned> avoid,bool privateTorrent=false):v6(ipv6),crypto(encrypted){ensure(root.isValid(),"Generated root");profile=root.path()+"/profile";payload=root.path()+"/payload";ensure(QDir().mkpath(profile+"/active"),"Generated profile");
  for(int tries=0;tries<100;++tries){reserveTcp=std::make_unique<QTcpServer>();const auto address=v6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost;ensure(reserveTcp->listen(address,0),"Reserve TCP");port=reserveTcp->serverPort();if(avoid.contains(port%(v6?8:5))){continue;}reserveUdp=std::make_unique<QUdpSocket>();if(reserveUdp->bind(address,port)){break;}reserveUdp.reset();}ensure(reserveUdp&&reserveUdp->state()==QAbstractSocket::BoundState,"Reserve actual UDP");
  body=QByteArray(131072,'\0');for(qsizetype n=0;n<body.size();++n){body[n]=static_cast<char>((n*17+31)%251);}std::string pieces;for(int at=0;at<body.size();at+=16384){pieces+=QCryptographicHash::hash(body.mid(at,16384),QCryptographicHash::Sha1).toStdString();}
  lt::entry torrent(lt::entry::dictionary_type{});torrent["info"]["name"]="generated.bin";torrent["info"]["length"]=body.size();torrent["info"]["piece length"]=16384;torrent["info"]["pieces"]=pieces;
  if(privateTorrent){torrent["info"]["private"]=1;}torrent["announce"]="https://tracker.invalid/announce?passkey=generated-secret";torrent["attributes"]["networks"]=lt::entry::list_type{lt::entry("Public")};torrent["attributes"]["peersources"]=lt::entry::list_type{lt::entry("DHT")};torrent["attributes"]["storetypes"]=lt::entry::list_type{lt::entry("L")};torrent["attributes"]["pluginoptions"]["mldht"]["enableannounce"]=0;torrent["azureus_properties"]["dht_backup_enable"]=1;
  torrent["resume"]["data"]["valid"]=1;torrent["resume"]["data"]["blocks"]=lt::entry::dictionary_type{};torrent["resume"]["data"]["resume data"]=std::string(complete?8:4,'\1')+std::string(complete?0:4,'\0');
  auto document=core::Document::parse(encoded(torrent));lt::error_code error;const auto raw=encoded(torrent);lt::torrent_info info(lt::span<const char>(raw.data(),raw.size()),error,lt::from_span);ensure(document&&!error,"Generated metadata");const auto identity=storage::originalTorrentIdentityFromLibtorrent(*document,info);ensure(bool(identity),"Generated identity");hash=identity->originalKey;full=identity->full;
  write(payload+"/generated.bin",(complete?body:body.first(65536)+QByteArray(65536,'\0')).toStdString());state=profile+"/active/"+QString::fromStdString(hash->hex())+".dat";write(state,raw);
  lt::entry row(lt::entry::dictionary_type{});row["torrent_hash"]=std::string(reinterpret_cast<const char*>(hash->bytes().data()),hash->bytes().size());row["torrent"]=state.toStdString();row["save_dir"]=payload.toStdString();row["save_file"]="generated.bin";row["state"]=0;row["persistent"]=1;row["forceStart"]=1;row["position"]=1;row["downloaded"]=complete?131072:65536;row["uploaded"]=0;
  lt::entry inventory(lt::entry::dictionary_type{});inventory["downloads"]=lt::entry::list_type{row};write(profile+"/downloads.config",encoded(inventory));write(profile+"/tables.config","de");
  lt::entry config(lt::entry::dictionary_type{});config["TCP.Listen.Port"]=port;config["UDP.Listen.Port"]=port;config["UDP.NonData.Listen.Port.Same"]=1;config["IPV6 Enable Support"]=v6?1:0;config["Plugin.DHT.dht.enabled"]=1;config["Ip Filter Enabled"]=0;config["network.transport.encrypted.require"]=crypto?1:0;config["Plugin.DHT Tracker.dhttracker.tracknormalwhenoffline"]=0;write(profile+"/biglybt.config",encoded(config));
  auto held=storage::ProfileLease::acquire(profile.toStdString());ensure(bool(held),"Generated lease");lease=std::move(*held);
 }
 ~Client(){try{close();}catch(...){}}
 void open(bool startRegular=true,engine::NetworkPolicy policy={}){reserveTcp.reset();reserveUdp.reset();auto created=engine::PersistentSession::create({101,202,303});ensure(bool(created),"Current SDK owner");engine=std::move(*created);policy.mode=engine::NetworkMode::Normal;policy.context=engine::NetworkPolicyContext::ExistingLibraryPublic;policy.ipv6=v6;policy.bindAddresses={v6?"::1":"127.0.0.1"};policy.listenPort=port;policy.requireEncryption=crypto;policy.incomingUtp=true;policy.outgoingUtp=true;ensure(engine->configureNetwork(policy).has_value()&&engine->startIdle(*lease).has_value(),"Owned normal engine");if(startRegular){auto started=engine->startManaged(*lease,{*hash,0,true,false});ensure(bool(started),started?"":started.error().message.c_str());}}
 bool ready(){if(!engine||!engine->poll()){return false;}auto status=engine->managedDownloads();return status.size()==1&&status[0].checked&&(status[0].phase==engine::ManagedPhase::Seeding||status[0].phase==engine::ManagedPhase::Downloading);}
 void network(std::span<Seed*> seeds){for(auto* seed:seeds){const auto peer=seed->endpoint();const auto c=contact(peer);auto contacts=storage::AzureusContacts::open(*lease,seed->network,c.address.length,storage::AzureusContactScope::OwnedLoopback);ensure(bool(contacts),"Original seed cache");const storage::AzureusSavedContact saved{1000,55,c.address.length,c.address.bytes,c.address.port};ensure((*contacts)->save(std::span(&saved,1)).has_value(),"Original contact record");}
  auto factory=engine->chatTransport(*lease,true);ensure(bool(factory),factory?"":factory.error().message.c_str());auto opened=app::GeneralChats::create(std::move(*factory),99);ensure(bool(opened),"Shared Public worker");chats=std::move(*opened);pump();}
 bool advancePresence=false;
 void pump(){if(!engine){return;}static_cast<void>(engine->poll());if(chats){const auto peers=chats->takeTorrentPeers();if(!peers.empty()){
  const auto accepted=engine->acceptAzureusPeers(peers);ensure(bool(accepted),"Fresh peer delivery");chats->recordDeliveredTorrentPeers(*accepted);}auto targets=engine->azureusTorrentTargets();
  if(advancePresence){
   for(auto& target:targets){if(target.presence!=engine::AzureusPresence::None){target.presenceDue={};}}
  }
  chats->updateTorrents(std::move(targets));}}
 bool complete(){pump();const auto status=engine->managedDownloads();return status.size()==1&&status[0].complete;}
 void close(){if(chats){chats->requestStop();chats->join();chats.reset();}if(engine){const auto result=engine->close(std::chrono::steady_clock::now()+5s);ensure(result.sessionJoined&&result.retirement.storageReleased,"Joined engine/storage");engine.reset();}}
 nodes::NodeId key()const{const auto raw=hash->bytes();const auto digest=QCryptographicHash::hash(QByteArray(reinterpret_cast<const char*>(raw.data()),20),QCryptographicHash::Sha1);nodes::NodeId out{};std::copy_n(reinterpret_cast<const std::uint8_t*>(digest.data()),20,out.begin());return out;}
};
}
class AzureusTorrentNetworkTests final:public QObject {
 Q_OBJECT
private slots:
#ifdef BIGLYBTC_TEST_ADAPTIVE_SPEED
 void adaptiveSpeedUsesOwnedSamplesAndYieldsToScheduler_data() {
  QTest::addColumn<bool>("ipv6");
  QTest::newRow("IPv4")<<false;
  QTest::newRow("IPv6-only")<<true;
 }
 void adaptiveSpeedUsesOwnedSamplesAndYieldsToScheduler() {
  QFETCH(bool,ipv6);
  Seed peer(ipv6?3:0,ipv6);
  Client client(true,ipv6,false,{unsigned(peer.endpoint().port%(ipv6?8:5))});
  auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");
  QVERIFY(config);
  QVERIFY(config->document().replaceValue("Auto Upload Speed Version","i2e"));
  QVERIFY(config->document().replaceValue("Auto Upload Speed Enabled","i1e"));
  QVERIFY(config->document().replaceValue("LAN Speed Enabled","i0e"));
  QVERIFY(config->document().replaceValue("Max Upload Speed KBs","i96e"));
  QVERIFY(config->document().replaceValue("Max Download Speed KBs","i512e"));
  QVERIFY(config->document().replaceValue("SpeedManagerAlgorithmProviderV2.intervals.between.adjust","i1e"));
  QVERIFY(config->save(*client.lease));
  auto policy=engine::readNetworkRatePolicy(&config->document(),true);
  QVERIFY(policy&&policy->adaptiveAutoSpeed);
  const auto manualSettingsUnchanged=[&]{
   const auto saved=core::Document::parse(read(client.profile+"/biglybt.config"));
   if(!saved) { return false; }
   const auto current=engine::readNetworkRatePolicy(&*saved,true);
   return current&&current->uploadBytesPerSecond==policy->uploadBytesPerSecond
       &&current->downloadBytesPerSecond==policy->downloadBytesPerSecond
       &&current->adaptiveAutoSpeed==policy->adaptiveAutoSpeed;
  };
  // Use the same saved rates and original loopback bind for SDK application.
  policy->mode=engine::NetworkMode::Normal;
  policy->context=engine::NetworkPolicyContext::ExistingLibraryPublic;
  policy->listenPort=client.port;
  policy->ipv6=ipv6;
  policy->bindAddresses={ipv6?"::1":"127.0.0.1"};
  policy->incomingUtp=true;
  policy->outgoingUtp=true;
  client.open(false,*policy);
  std::array<Seed*,1> seeds{&peer};
  client.network(seeds);
  QVERIFY(peer.actor->attachKnownPeer({ipv6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,client.port},55,std::chrono::steady_clock::now()+50s));
  static_cast<void>(peer.actor->integrateKnownRouting(5s));
  const auto before=client.engine->liveSettings();
  QVERIFY(before);
  QCOMPARE(before->rateLimits.upload,core::effectiveSessionRateLimit(96*1024));
  QCOMPARE(before->rateLimits.download,core::effectiveSessionRateLimit(512*1024));
  app::AutomaticSpeedControl control;
  app::LiveSpeedMapperBinding rates(202);
  const auto tick=[&](bool scheduler){
   client.pump();
   const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
       std::chrono::steady_clock::now().time_since_epoch()).count();
   if(const auto observed=client.engine->latest()) { rates.observeEngine(*observed,now); }
   control.step(*client.lease,*policy,*client.engine,client.chats.get(),&rates,scheduler,now);
   return client.engine->liveSettings();
  };
  const auto adaptive=[&]{
   const auto current=tick(false);
   return current&&control.adaptive()&&control.hasAdvice()
       &&current->rateLimits.upload.bytesPerSecond<before->rateLimits.upload.bytesPerSecond;
  };
  QTRY_VERIFY_WITH_TIMEOUT(adaptive(),30000);
  const auto probes=client.chats->snapshot()->autoSpeedProbe;
  QVERIFY(probes&&core::adaptivePing(probes->rtt));
  QVERIFY(manualSettingsUnchanged());

  client.chats->setAutoSpeedProbeEpoch(0);
  QTRY_VERIFY_WITH_TIMEOUT(!client.chats->snapshot()->autoSpeedProbe,5000);
  const auto lostRoute=[&]{
   const auto current=tick(false);
   return current&&!control.active()&&current->rateLimits==before->rateLimits;
  };
  QTRY_VERIFY_WITH_TIMEOUT(lostRoute(),5000);
  QTRY_VERIFY_WITH_TIMEOUT(adaptive(),30000);

  const auto scheduled=[&]{
   const auto current=tick(true);
   return current&&!control.active()&&current->rateLimits==before->rateLimits;
  };
  QTRY_VERIFY_WITH_TIMEOUT(scheduled(),5000);
  QTRY_VERIFY_WITH_TIMEOUT(!client.chats->snapshot()->autoSpeedProbe,5000);
  QVERIFY(manualSettingsUnchanged());
  client.close();
 }
#endif
 void readsAssociationWithoutStartingTorrent_data() {
  QTest::addColumn<bool>("v6");
  QTest::newRow("IPv4")<<false;
  QTest::newRow("IPv6")<<true;
 }
 void readsAssociationWithoutStartingTorrent() {
  QFETCH(bool,v6);
  Seed seed(v6?3:0,v6);
  Client client(false,v6,false,{unsigned(seed.endpoint().port%(v6?8:5))});
  const auto inventory=read(client.profile+"/downloads.config");
  client.open(false);
  std::array<Seed*,1> bootstrap{&seed};
  client.network(bootstrap);
  QTRY_VERIFY_WITH_TIMEOUT(client.chats->snapshot()&&client.chats->snapshot()->routers[v6?1:0],10000);

  const auto key=QCryptographicHash::hash(QByteArray::fromStdString("subscription:assoc:"+client.hash->hex()),
      QCryptographicHash::Sha1).toStdString();
  const std::string wire("\0\0\x24\xA1" "0123456789",14);
  Wall wall;
  QVERIFY(seed.database->putLocal(key,"invalid association length",1,wall));
  const auto cancelled=client.chats->findSubscriptionAssociations(*client.lease,*client.hash);
  QVERIFY(cancelled);
  const auto concurrent=client.chats->findSubscriptionAssociations(*client.lease,*client.hash);
  QVERIFY(!concurrent&&concurrent.error().code==storage::ErrorCode::Busy);
  client.chats->cancelSubscriptionLookup(*client.lease,*cancelled);
  QVERIFY(!client.chats->takeSubscriptionAssociations(*client.lease,*cancelled));

  for (bool valid:{false,true}) {
   if (valid) { QVERIFY(seed.database->putLocal(key,wire,2,wall)); }
   const auto request=client.chats->findSubscriptionAssociations(*client.lease,*client.hash);
   QVERIFY(request);
   QVERIFY(!client.chats->takeSubscriptionPublications(*client.lease,*request));
   using Hints=std::vector<search::SubscriptionAssociationHint>;
   std::expected<std::optional<Hints>,storage::Error> result;
   const auto complete=[&] {
    if (!result||result->has_value()) { return true; }
    client.pump();
    result=client.chats->takeSubscriptionAssociations(*client.lease,*request);
    return !result||result->has_value();
   };
   QTRY_VERIFY_WITH_TIMEOUT(complete(),12000);
   QVERIFY2(result,result?"":result.error().message.c_str());
   QVERIFY(*result);
   QCOMPARE((**result).size(),valid?std::size_t{1}:std::size_t{0});
   if (valid) {
    const auto& hint=(**result).front();
    QCOMPARE(std::string(hint.shortId.data(),hint.shortId.size()),std::string("0123456789"));
    QCOMPARE(hint.version,36U);
    QCOMPARE(hint.fixedRandom,std::uint8_t{0xA1});
   }
  }
  QVERIFY(client.engine->managedDownloads().empty());
  QCOMPARE(read(client.profile+"/downloads.config"),inventory);
  QVERIFY(!QFileInfo::exists(client.profile+"/subscriptions.config"));
  client.close();
 }
 void readsPublicationForAnUnseenSubscription_data() {
  QTest::addColumn<bool>("v6");
  QTest::newRow("IPv4-second-hop")<<false;
  QTest::newRow("IPv6-second-hop")<<true;
 }
 void readsPublicationForAnUnseenSubscription() {
  QFETCH(bool,v6);
  const auto fixturePath=qEnvironmentVariable("BIGLYBTC_SUBSCRIPTION_SEED_FIXTURE");
  if (fixturePath.isEmpty()) { QSKIP("Subscription fixture was not supplied"); }
  const auto fixture=core::Document::parse(read(fixturePath));
  QVERIFY(fixture&&fixture->find("i2p"));
  const auto& original=*fixture->find("i2p");
  const auto config=core::Document::parse(std::string(original.find("config")->bytes));
  QVERIFY(config&&config->find("subs")&&config->find("subs")->children.size()==1);
  const std::string payload(original.find("payload")->bytes);
  const auto seed=search::makeSubscriptionSeed(config->find("subs")->children.front(),payload,1000);
  QVERIFY(seed&&seed->anonymous&&seed->presence);
  const auto publication=search::encodeSubscriptionPresence(*seed->presence,123);
  QVERIFY(publication);
  search::SubscriptionAssociationHint hint;
  constexpr std::size_t prefix=std::string_view("subscription:publish:").size();
  const auto sid=QByteArray::fromHex(QByteArray::fromStdString(seed->presence->applicationKey).mid(prefix,20));
  QCOMPARE(sid.size(),static_cast<qsizetype>(hint.shortId.size()));
  std::ranges::copy(sid,hint.shortId.begin());
  hint.version=seed->presence->version;

  const auto network=v6?3:0;
  Seed contactOnly(network,v6);
  const auto relayId=contact(contactOnly.endpoint()).id;
  std::unique_ptr<Seed> publisher;
  for (int attempt=0;attempt<32;++attempt) {
   auto candidate=std::make_unique<Seed>(network,v6);
   if (contact(candidate->endpoint()).id!=relayId) { publisher=std::move(candidate);break; }
  }
  QVERIFY(publisher);
  const auto& expected=seed->presence->dhtKey;
  Wall wall;
  QVERIFY(publisher->database->putLocal(std::string_view(expected.data(),expected.size()),*publication,1,wall));
  QVERIFY(contactOnly.actor->attachKnownPeer(publisher->endpoint(),55,std::chrono::steady_clock::now()+30s));
  QVERIFY(contactOnly.actor->integrateKnownRouting(5s));
  const auto relayReady=[&] {
   const auto routing=contactOnly.actor->routingSnapshot();
   return routing&&routing->contactCount>0;
  };
  QTRY_VERIFY_WITH_TIMEOUT(relayReady(),5000);

  Client client(true,v6,false,{unsigned(contactOnly.endpoint().port%(v6?8:5)),unsigned(publisher->endpoint().port%(v6?8:5))});
  client.open(false);
  std::array<Seed*,1> bootstrap{&contactOnly};
  client.network(bootstrap);
  QTRY_VERIFY_WITH_TIMEOUT(client.chats->snapshot()&&client.chats->snapshot()->routers[v6?1:0],10000);
  auto invalid=hint;
  invalid.version=0;
  QVERIFY(!client.chats->findSubscriptionPublication(*client.lease,invalid));
  const auto cancelled=client.chats->findSubscriptionPublication(*client.lease,hint);
  QVERIFY(cancelled);
  QVERIFY(!client.chats->findSubscriptionPublication(*client.lease,hint));
  client.chats->cancelSubscriptionLookup(*client.lease,*cancelled);
  const auto requested=client.chats->findSubscriptionPublication(*client.lease,hint);
  QVERIFY(requested&&*requested!=*cancelled);
  QVERIFY(!client.chats->takeSubscriptionPublications(*client.lease,*cancelled));
  std::expected<std::optional<std::vector<app::SubscriptionPublication>>,storage::Error> result;
  const auto complete=[&] {
   if (!result||result->has_value()) { return true; }
   client.pump();
   result=client.chats->takeSubscriptionPublications(*client.lease,*requested);
   return !result||result->has_value();
  };
  QTRY_VERIFY_WITH_TIMEOUT(complete(),15000);
  QVERIFY2(result,result?"":result.error().message.c_str());
  QVERIFY(*result&&(**result).size()==1);
  const auto* definition=std::get_if<search::DiscoveredSubscriptionPublication>(&(**result).front());
  QVERIFY(definition);
  const auto& match=*definition;
  QCOMPARE(match.hash(),seed->publicationHash);
  QCOMPARE(match.signedSize(),seed->presence->signedSize);
  QVERIFY(match.verifyPayload(payload,true));
  QVERIFY(!match.verifyPayload(payload,false));
  const auto response=search::subscriptionSeedDdbResponse(*seed);
  QVERIFY(response);
  const auto torrentKey=match.torrentLookupKey();
  QVERIFY(torrentKey&&*torrentKey==seed->lookupKey);
  QVERIFY(!client.chats->takeSubscriptionPublications(*client.lease,*requested));

  const std::string lookupKey(seed->lookupKey.data(),seed->lookupKey.size());
  const std::string transferType(engine::SubscriptionSeedTransferType);
  const auto handler=QCryptographicHash::hash(QByteArray::fromStdString(transferType),QCryptographicHash::Sha1).toStdString();
  QVERIFY(contactOnly.database->putLocal(lookupKey,"subscription seed contact",0,wall));
  QObject transferReceiver;
  std::shared_ptr<const udp::TransferRequest> received;
  unsigned reads=0;
  QVERIFY(contactOnly.actor->registerTransferHandler(handler,false,&transferReceiver,[&](auto request) {
   QCOMPARE(request->request,lookupKey);
   received=std::move(request);
   ++reads;
  },[]()->std::optional<std::uint64_t> { return 1; },udp::TransferMode::Read));

  const auto cancelledRead=client.chats->findSubscriptionMetainfo(*client.lease,match);
  QVERIFY(cancelledRead);
  QTRY_COMPARE_WITH_TIMEOUT(reads,1U,5000);
  const auto oldReceipt=received->receipt;
  client.chats->cancelSubscriptionLookup(*client.lease,*cancelledRead);
  QVERIFY(!client.chats->takeSubscriptionMetainfo(*client.lease,*cancelledRead));

  const auto corruptRead=client.chats->findSubscriptionMetainfo(*client.lease,match);
  QVERIFY(corruptRead&&*corruptRead!=*cancelledRead);
  QVERIFY(!client.chats->takeSubscriptionPublications(*client.lease,*corruptRead));
  QVERIFY(contactOnly.actor->answerTransfer(oldReceipt,*response));
  QTRY_COMPARE_WITH_TIMEOUT(reads,2U,5000);
  QVERIFY(contactOnly.actor->answerTransfer(received->receipt,"bad metainfo"));
  std::expected<std::optional<app::SubscriptionMetainfo>,storage::Error> metadata;
  const auto metadataComplete=[&](std::uint64_t request) {
   if (!metadata||metadata->has_value()) { return true; }
   client.pump();
   metadata=client.chats->takeSubscriptionMetainfo(*client.lease,request);
   return !metadata||metadata->has_value();
  };
  QTRY_VERIFY_WITH_TIMEOUT(metadataComplete(*corruptRead),5000);
  QVERIFY(!metadata&&metadata.error().code==storage::ErrorCode::Missing);

  metadata=std::nullopt;
  const auto validRead=client.chats->findSubscriptionMetainfo(*client.lease,match);
  QVERIFY(validRead);
  QTRY_COMPARE_WITH_TIMEOUT(reads,3U,5000);
  QVERIFY(contactOnly.actor->answerTransfer(received->receipt,*response));
  QTRY_VERIFY_WITH_TIMEOUT(metadataComplete(*validRead),5000);
  QVERIFY2(metadata,metadata?"":metadata.error().message.c_str());
  QVERIFY(*metadata);
  QCOMPARE((**metadata).bytes,seed->metainfo);
  QCOMPARE((**metadata).contributor.port,contactOnly.endpoint().port);
  QCOMPARE((**metadata).contributor.length,v6?16:4);
  QVERIFY(!client.chats->takeSubscriptionMetainfo(*client.lease,*validRead));
  QVERIFY(!QFileInfo::exists(client.profile+"/subscriptions.config"));
  client.close();
 }
 void downloadsPublicSubscriptionBody_data() {
  QTest::addColumn<bool>("v6");
  QTest::newRow("IPv4")<<false;
  QTest::newRow("IPv6")<<true;
 }
 void downloadsPublicSubscriptionBody() {
  QFETCH(bool,v6);
  const auto fixturePath=qEnvironmentVariable("BIGLYBTC_SUBSCRIPTION_SEED_FIXTURE");
  if (fixturePath.isEmpty()) { QSKIP("Subscription fixture was not supplied"); }
  const auto fixture=core::Document::parse(read(fixturePath));
  QVERIFY(fixture&&fixture->find("new"));
  const auto& original=*fixture->find("new");
  const auto source=core::Document::parse(std::string(original.find("config")->bytes));
  QVERIFY(source&&source->find("subs")&&source->find("subs")->children.size()==1);
  const auto body=std::string(original.find("payload")->bytes);
  const auto seed=search::makeSubscriptionSeed(source->find("subs")->children.front(),body,1000);
  QVERIFY(seed&&seed->presence&&!seed->anonymous);

  QTemporaryDir seeding;
  QVERIFY(seeding.isValid());
  write(seeding.filePath(QString::fromStdString(seed->fileName)),body);
  lt::settings_pack settings;
  settings.set_str(lt::settings_pack::listen_interfaces,v6?"[::1]:0":"127.0.0.1:0");
  settings.set_str(lt::settings_pack::outgoing_interfaces,v6?"::1":"127.0.0.1");
  for (auto flag:{lt::settings_pack::enable_dht,lt::settings_pack::enable_lsd,lt::settings_pack::enable_upnp,
      lt::settings_pack::enable_natpmp,lt::settings_pack::enable_incoming_utp,lt::settings_pack::enable_outgoing_utp}) {
   settings.set_bool(flag,false);
  }
  lt::session server(std::move(settings));
  lt::error_code error;
  auto metadata=std::make_shared<lt::torrent_info>(lt::span<const char>{seed->metainfo},error,lt::from_span);
  QVERIFY(!error);
  if (!prepareSubscriptionSeedIdentity(*metadata,lt::sha1_hash(lt::span<const char>{seed->publicationHash}))) {
   QSKIP("The release subscription hash SDK is unavailable");
  }
  lt::add_torrent_params parameters;
  parameters.ti=std::move(metadata);
  parameters.save_path=seeding.path().toStdString();
  parameters.flags&=~(lt::torrent_flags::auto_managed|lt::torrent_flags::paused);
  parameters.flags|=lt::torrent_flags::override_trackers|lt::torrent_flags::disable_dht|lt::torrent_flags::disable_pex;
  auto serverTorrent=server.add_torrent(std::move(parameters),error);
  QVERIFY(!error&&serverTorrent.is_valid());
  QTRY_VERIFY_WITH_TIMEOUT(server.listen_port()!=0&&serverTorrent.status({}).is_seeding,7000);

  search::SubscriptionAssociationHint hint;
  const auto sid=QByteArray::fromHex(QByteArray::fromStdString(seed->fileName).left(20));
  QCOMPARE(sid.size(),static_cast<qsizetype>(hint.shortId.size()));
  std::ranges::copy(sid,hint.shortId.begin());
  hint.version=seed->presence->version;
  const auto presence=search::encodeSubscriptionPresence(*seed->presence,321);
  QVERIFY(presence);
  const auto publication=search::DiscoveredSubscriptionPublication::parse(hint,*presence);
  QVERIFY(publication);
  core::SharedUdpEndpoint contributor;
  contributor.length=v6?16:4;
  if (v6) { contributor.address[15]=1; }
  else { contributor.address[0]=127;contributor.address[3]=1; }
  contributor.port=server.listen_port();
  Seed bootstrap(v6?3:0,v6);
  Client client(false,v6,false,{unsigned(bootstrap.endpoint().port%(v6?8:5))});
  client.open(false);
  std::array<Seed*,1> seeds{&bootstrap};
  client.network(seeds);
  const auto inventory=read(client.profile+"/downloads.config");
  std::stop_source receiver;
  const auto deadline=std::chrono::steady_clock::now()+20s;
  QVERIFY(!client.engine->downloadPublicSubscription(*client.lease,*publication,"invalid metainfo",contributor,
      receiver.get_token(),deadline));
  const auto interrupted=client.engine->downloadPublicSubscription(*client.lease,*publication,seed->metainfo,contributor,
      receiver.get_token(),deadline);
  QVERIFY2(interrupted,interrupted?"":interrupted.error().message.c_str());
  receiver.request_stop();
  client.pump();
  const auto stopped=client.engine->takePublicSubscriptionPayload();
  QVERIFY(stopped&&!*stopped&&stopped->error().code==storage::ErrorCode::Cancelled);

  std::stop_source accepted;
  const auto started=client.engine->downloadPublicSubscription(*client.lease,*publication,seed->metainfo,contributor,
      accepted.get_token(),std::chrono::steady_clock::now()+15s);
  QVERIFY2(started,started?"":started.error().message.c_str());
  std::optional<std::expected<std::string,storage::Error>> received;
  const auto finished=[&] {
   if (received) { return true; }
   client.pump();
   received=client.engine->takePublicSubscriptionPayload();
   return received.has_value();
  };
  QTRY_VERIFY_WITH_TIMEOUT(finished(),16000);
  QVERIFY2(*received,*received?"":received->error().message.c_str());
  QCOMPARE(**received,body);
  QVERIFY(client.engine->managedDownloads().empty());
  QCOMPARE(read(client.profile+"/downloads.config"),inventory);
  QVERIFY(!QFileInfo::exists(client.profile+"/subscriptions.config"));
  QVERIFY(QDir(client.profile).entryList({".BiglyBTC-subscription-download-*"},QDir::AllEntries|QDir::Hidden).empty());
  client.close();
 }
 void dormantSubscriptionAnnouncesAndWithdraws_data() {
  QTest::addColumn<bool>("v6");
  QTest::newRow("IPv4")<<false;
  QTest::newRow("IPv6")<<true;
 }
 void dormantSubscriptionAnnouncesAndWithdraws() {
  QFETCH(bool,v6);
  const auto fixturePath=qEnvironmentVariable("BIGLYBTC_SUBSCRIPTION_SEED_FIXTURE");
  if(fixturePath.isEmpty()) { QSKIP("Subscription fixture was not supplied"); }
  if(!engine::detail::SubscriptionSeedOwner::supported()) { QSKIP("Prepared subscription SDK is required"); }
  const auto fixture=core::Document::parse(read(fixturePath));
  QVERIFY(fixture&&fixture->find("new"));
  const auto& row=*fixture->find("new");
  const auto field=[&](std::string_view name) {
   const auto* value=row.find(name);
   ensure(value&&value->type==core::Node::Type::Bytes,"Java subscription fixture bytes");
   return value->bytes;
  };
  const auto identity=field("hash"),lookup=field("lookup"),file=field("file");
  QVERIFY(identity.size()==20&&lookup.size()==20);
  engine::SubscriptionSeedHash hash{};
  std::ranges::copy(identity,hash.begin());
  nodes::NodeId key{};
  std::copy_n(reinterpret_cast<const std::uint8_t*>(lookup.data()),key.size(),key.begin());

  Seed peer(v6?3:0,v6);
  Client client(true,v6,false,{unsigned(peer.endpoint().port%(v6?8:5))});
  const auto directory=client.profile+"/subs/";
  write(client.profile+"/subscriptions.config",field("config"));
  const auto original=directory+QString::fromUtf8(file.data(),static_cast<qsizetype>(file.rfind('.')));
  write(original,field("payload"));
  auto config=storage::ConfigFile::load(*client.lease,"biglybt.config");
  QVERIFY(config&&config->document().replaceValue("Plugin.DHT.dht.torrent_xfer.enable","i0e"));
  QVERIFY(config->save(*client.lease));
  client.open(false);
  std::array<Seed*,1> seeds{&peer};
  client.network(seeds);
  QVERIFY(peer.actor->attachKnownPeer({v6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,client.port},55,
      std::chrono::steady_clock::now()+30s));
  static_cast<void>(peer.actor->integrateKnownRouting(5s));

  unsigned payloadRequests=0;
  QVERIFY(client.engine->refreshPublicSubscriptionSeeds(std::span{&hash,1},[&](auto,auto){
   ++payloadRequests;
   return std::optional<engine::SubscriptionSeedSource>{};
  }));
  const auto targets=client.engine->azureusTorrentTargets();
  QCOMPARE(targets.size(),std::size_t(1));
  QVERIFY(targets[0].subscriptionSeed&&targets[0].seeding&&targets[0].tcpPort==client.port);
  QCOMPARE(targets[0].hash,*core::TorrentHash::parse(identity));
  const auto announce=[&]{
   const auto hashes=std::span{&hash,1};
   client.chats->updateSubscriptionCatalog(hashes,hashes,1000);
   client.pump();
   return peer.has(key,client.port);
  };
  QTRY_VERIFY_WITH_TIMEOUT(announce(),20000);
  QCOMPARE(payloadRequests,0u);
  QVERIFY(client.engine->managedDownloads().empty());
  QVERIFY(!QFileInfo::exists(directory+QString::fromUtf8(file.data(),static_cast<qsizetype>(file.size()))));

  // Withdraw the profile's source while the engine's candidate list is still
  // current. The next inbound FIND_VALUE must revalidate the held profile.
  write(client.profile+"/subscriptions.config","d4:subslee");
  std::optional<udp::FindValueOutcome> response;
  QVERIFY(peer.actor->findValue({v6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,client.port},55,key,1,30,this,
      [&](auto value){response.emplace(std::move(value));},5s));
  QTRY_VERIFY_WITH_TIMEOUT(response.has_value(),6000);
  QVERIFY(*response);
  const auto* reply=std::get_if<udp::lookup::ReplyBody>(&(**response).body());
  QVERIFY(reply);
  if(const auto* values=std::get_if<udp::lookup::FoundValues>(&reply->result)) {
   QVERIFY(std::ranges::none_of(values->values,[&](const auto& value){return value.originator.address.port==client.port;}));
  }
  client.engine->refreshPublicSubscriptionSeeds({},{});
  client.chats->updateSubscriptionCatalog({},{});
  QTRY_VERIFY_WITH_TIMEOUT((client.pump(),!peer.has(key,client.port)),15000);
  QVERIFY(!targets[0].live->load());
  client.close();
 }
 void actualDhtAloneDiscoversAndTransfers_data(){QTest::addColumn<bool>("v6");QTest::addColumn<bool>("crypto");QTest::addColumn<bool>("original");QTest::newRow("IPv4")<<false<<false<<false;QTest::newRow("IPv6")<<true<<false<<false;QTest::newRow("IPv4-crypto")<<false<<true<<false;
  if(qEnvironmentVariableIsSet("BIGLYBTC_TORRENT_DHT_JAVA")&&qEnvironmentVariableIsSet("BIGLYBTC_TORRENT_DHT_CLASSPATH")){QTest::newRow("Original-IPv4")<<false<<false<<true;QTest::newRow("Original-IPv6")<<true<<false<<true;QTest::newRow("Original-BiglyBT4")<<false<<false<<true;}}
 void actualDhtAloneDiscoversAndTransfers(){
  QFETCH(bool,v6);QFETCH(bool,crypto);QFETCH(bool,original);const auto number=QByteArray(QTest::currentDataTag())=="Original-BiglyBT4"?4:(v6?3:0);
  std::unique_ptr<Seed> owner;if(original){owner=std::make_unique<Seed>(number,v6,qEnvironmentVariable("BIGLYBTC_TORRENT_DHT_JAVA"),qEnvironmentVariable("BIGLYBTC_TORRENT_DHT_CLASSPATH"));}else{owner=std::make_unique<Seed>(number,v6);}auto& seed=*owner;std::unique_ptr<Seed> bigly;if(!v6&&!original){bigly=std::make_unique<Seed>(4,false);}std::vector<Seed*> seeds{&seed};if(bigly){seeds.push_back(bigly.get());}
  std::set<unsigned> avoided;for(const auto* node:seeds){avoided.insert(node->endpoint().port%(v6?8:5));}Client a(true,v6,crypto,avoided);a.open();QTRY_VERIFY_WITH_TIMEOUT(a.ready(),15000);a.network(seeds);
  for(auto* node:seeds){if(!node->actor){continue;}QVERIFY(node->actor->attachKnownPeer({v6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,a.port},55,std::chrono::steady_clock::now()+15s));static_cast<void>(node->actor->integrateKnownRouting(5s));}
  QTRY_VERIFY_WITH_TIMEOUT((a.pump(),seed.has(a.key(),a.port)),20000);if(bigly){QTRY_VERIFY_WITH_TIMEOUT((a.pump(),bigly->has(a.key(),a.port)),20000);}
  const auto ownLookup=engine::queryCurrentTorrent(*a.engine,*a.lease,*a.hash,{.storedTrackers=true});
  QVERIFY2(ownLookup,ownLookup?"":ownLookup.error().message.c_str());
  QVERIFY(ownLookup->details.rpcAzureusDht);
  QCOMPARE(ownLookup->details.rpcAzureusDht->peers,0);
  avoided.insert(a.port%(v6?8:5));Client b(false,v6,crypto,avoided);QVERIFY(a.hash==b.hash);b.open();QTRY_VERIFY_WITH_TIMEOUT(b.ready(),15000);b.network(seeds);
  for(auto* node:seeds){if(!node->actor){continue;}QVERIFY(node->actor->attachKnownPeer({v6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,b.port},55,std::chrono::steady_clock::now()+15s));static_cast<void>(node->actor->integrateKnownRouting(5s));}
  QTRY_VERIFY_WITH_TIMEOUT((a.pump(),b.complete()),30000);QCOMPARE(read(b.payload+"/generated.bin"),b.body.toStdString());QVERIFY(b.chats->snapshot()->torrentDht.discoveredPeers>0);QTRY_VERIFY_WITH_TIMEOUT((b.pump(),b.chats->snapshot()->torrentDht.deliveredPeers>0),3000);
  if(!v6&&!crypto&&!original){
   QTest::qWait(2700);a.pump();a.chats->requestStop();a.chats->join();QVERIFY(a.chats->snapshot()->torrentDht.contactSaves>0);a.chats.reset();
   a.network({});QTRY_VERIFY_WITH_TIMEOUT((a.pump(),a.chats->snapshot()->torrentDht.publications>0),10000);
  }
  const auto old=a.engine->azureusTorrentTargets();QVERIFY(!old.empty());QVERIFY(a.engine->pauseManaged(*a.hash,true));QVERIFY(!old[0].live->load());a.pump();
  QTRY_VERIFY_WITH_TIMEOUT((a.pump(),!seed.has(a.key(),a.port)),15000);
  const auto profile=a.profile;a.close();b.close();a.lease.reset();b.lease.reset();auto held=storage::ProfileLease::acquire(profile.toStdString());QVERIFY(held); // All worker aliases released before the next client.
 }
 void azureusAnnounceHistorySurvivesStop(){
  Client client(true,false,false,{});
  client.open();
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),15000);
  auto& owner=*client.engine;
  auto transport=owner.chatTransport(*client.lease,true);
  QVERIFY(transport);
  const auto hash=*client.hash;
  const auto readHistory=[&]() -> std::optional<engine::RpcAzureusDht>{
   const auto source=engine::queryCurrentTorrent(owner,*client.lease,hash,{.storedTrackers=true});
   return source?source->details.rpcAzureusDht:std::nullopt;
  };
  const auto send=[&](const engine::AzureusTorrentTarget& target,engine::RpcAzureusDht lookup){
   const engine::AzureusPeerBatch batch{hash,target.admission,target.live,{},lookup};
   return owner.acceptAzureusPeers(std::span(&batch,1))==0;
  };
  const auto targets=owner.azureusTorrentTargets();
  QCOMPARE(targets.size(),std::size_t{1});
  const auto now=QDateTime::currentSecsSinceEpoch();
  QVERIFY(send(targets.front(),{2,3,3,now-30,now+120,true}));
  auto live=readHistory();
  QVERIFY(live&&live->running&&live->peers==3&&live->nextSeconds==now+120);
  const auto cached=[&]{
   const auto item=readHistory();
   return item&&!item->running&&item->peers==3&&item->seeders==2&&item->leechers==3&&
       item->completedSeconds==now-30&&item->nextSeconds==0;
  };
  QVERIFY(owner.pauseManaged(hash,true));
  QVERIFY(cached());
  QVERIFY(owner.pauseManaged(hash,false));
  QTRY_VERIFY_WITH_TIMEOUT(client.ready(),15000);
  QVERIFY(cached()); // The new admission has not obtained an Azureus ticket yet.
  QVERIFY(!owner.azureusTorrentTargets().empty());
  QVERIFY(readHistory()&&readHistory()->running&&readHistory()->nextSeconds==0);
  QVERIFY(owner.stopManaged(hash));
  QTRY_VERIFY_WITH_TIMEOUT(([&]{
   if(!owner.poll()){return false;}
   const auto status=owner.managedDownloads();
   return status.size()==1&&!status.front().retained;
  }()),15000);
  QVERIFY(cached());
  QVERIFY(owner.forgetManaged(hash));
  QVERIFY(storage::applyLibraryCommand(*client.lease,hash,core::DownloadAction::Stop));
  QVERIFY(cached());
  const auto saved=read(client.state);
  auto torrent=core::Document::parse(saved);
  QVERIFY(torrent&&torrent->find("attributes"));
  auto attributes=core::Document::parse(core::encodeValue(*torrent->find("attributes")).value_or(""));
  QVERIFY(attributes);
  for(const auto& [name,value]:std::array<std::pair<std::string_view,std::string_view>,2>{{
      {"peersourcesdenied","l3:DHTe"},{"parameters","d25:stats.download.added.timei123ee"}}}){
   auto changed=*attributes;
   QVERIFY(changed.replaceValue(name,std::string(value)));
   QVERIFY(torrent->replaceValue("attributes",changed.serialize()));
   write(client.state,torrent->serialize());
   QVERIFY(!readHistory());
   write(client.state,saved);
   QVERIFY(cached());
  }
  std::vector<engine::AzureusTorrentTarget> stopped;
  QTRY_VERIFY_WITH_TIMEOUT((stopped=owner.azureusTorrentTargets(),stopped.size()==1&&
      stopped[0].presence==engine::AzureusPresence::Tracker),6000);
  QVERIFY(send(stopped.front(),{5,3,-1,0,now+14400}));
  auto full=readHistory();
  QVERIFY(full&&!full->running&&full->seeders==5&&full->leechers==3&&full->peers==3&&
      full->completedSeconds>=now&&full->nextSeconds==0);
  QVERIFY(send(stopped.front(),{1,2,-1,0,now+14400}));
  auto low=readHistory();
  QVERIFY(low&&!low->running&&low->seeders==1&&low->leechers==2&&low->peers==3&&low->nextSeconds==0);
  std::map<std::string,core::TorrentHash> candidates;
  QVERIFY(owner.savedTrackerSwarms(&candidates).empty());
  candidates.emplace(hash.hex(),hash);
  const auto swarms=owner.savedTrackerSwarms(&candidates);
  QVERIFY(swarms.contains(hash.hex()));
  QVERIFY(swarms.at(hash.hex()).azureus);
  QCOMPARE(swarms.at(hash.hex()).swarm.seeds,1);
  QCOMPARE(swarms.at(hash.hex()).swarm.peers,2);
  auto blocked=*attributes;
  QVERIFY(blocked.replaceValue("peersourcesdenied","l3:DHTe"));
  QVERIFY(torrent->replaceValue("attributes",blocked.serialize()));
  write(client.state,torrent->serialize());
  QVERIFY(!readHistory());
  QVERIFY(!owner.savedTrackerSwarms().contains(hash.hex()));
  write(client.state,saved);
  QVERIFY(readHistory());
  owner.discardDhtAnnounceHistory(hash);
  QVERIFY(!readHistory());
  QVERIFY(!owner.savedTrackerSwarms().contains(hash.hex()));
 }

 void queuedDecentralisedTorrentScrapesWithoutPublishing(){
  Seed seed(0,false);
  std::array<Seed*,1> seeds{&seed};
  Client publisher(true,false,false,{unsigned(seed.endpoint().port%5)});
  publisher.open();
  QTRY_VERIFY_WITH_TIMEOUT(publisher.ready(),15000);
  publisher.network(seeds);
  QVERIFY(seed.actor->attachKnownPeer({QHostAddress::LocalHost,publisher.port},55,std::chrono::steady_clock::now()+15s));
  static_cast<void>(seed.actor->integrateKnownRouting(5s));
  QTRY_VERIFY_WITH_TIMEOUT((publisher.pump(),seed.has(publisher.key(),publisher.port)),20000);

  Client queued(false,false,false,{unsigned(seed.endpoint().port%5),unsigned(publisher.port%5)});
  auto torrent=core::Document::parse(read(queued.state));
  QVERIFY(torrent&&torrent->replaceValue("announce","12:dht://public"));
  write(queued.state,torrent->serialize());
  const auto inventoryPath=queued.profile+"/downloads.config";
  auto inventory=core::Document::parse(read(inventoryPath));
  const auto* rows=inventory?inventory->find("downloads"):nullptr;
  QVERIFY(rows&&rows->children.size()==1);
  auto row=core::Document::parse(core::encodeValue(rows->children.front()).value_or(""));
  QVERIFY(row&&row->replaceValue("state","i75e")&&row->replaceValue("forceStart","i0e"));
  QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));
  write(inventoryPath,inventory->serialize());
  const auto saved=read(inventoryPath);
  const auto payload=read(queued.payload+"/generated.bin");
  queued.open(false);
  queued.network(seeds);
  QVERIFY(seed.actor->attachKnownPeer({QHostAddress::LocalHost,queued.port},55,std::chrono::steady_clock::now()+15s));
  static_cast<void>(seed.actor->integrateKnownRouting(5s));
  const auto lookup=[&]() -> std::optional<engine::RpcAzureusDht>{
   queued.pump();
   auto source=engine::queryCurrentTorrent(*queued.engine,*queued.lease,*queued.hash,{.storedTrackers=true});
   return source?source->details.rpcAzureusDht:std::nullopt;
  };
  std::optional<engine::RpcAzureusDht> observation;
  QTRY_VERIFY_WITH_TIMEOUT((observation=lookup(),observation&&observation->seeders==1),20000);
  QCOMPARE(observation->leechers,0);
  QCOMPARE(observation->peers,-1);
  QCOMPARE(observation->completedSeconds,std::int64_t{0});
  QVERIFY(observation->nextSeconds>QDateTime::currentSecsSinceEpoch());
  QVERIFY(queued.engine->managedDownloads().empty());
  const auto queuedSwarms=queued.engine->savedTrackerSwarms();
  QVERIFY(queuedSwarms.contains(queued.hash->hex()));
  const auto& swarm=queuedSwarms.at(queued.hash->hex());
  QVERIFY(swarm.azureus&&swarm.observedWallMillis>0&&swarm.swarm.seeds==1&&swarm.swarm.peers==0);
  QVERIFY(!seed.has(queued.key(),queued.port));
  QCOMPARE(queued.chats->snapshot()->torrentDht.publications,std::uint64_t{0});
  QCOMPARE(queued.chats->snapshot()->torrentDht.deliveredPeers,std::uint64_t{0});
  QCOMPARE(read(inventoryPath),saved);
  QCOMPARE(read(queued.payload+"/generated.bin"),payload);
  QVERIFY(row->replaceValue("state","i70e"));
  QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));
  write(inventoryPath,inventory->serialize());
  QVERIFY(!seed.has(queued.key(),0));
  queued.advancePresence=true;
  QTRY_VERIFY_WITH_TIMEOUT(!lookup(),5000);
  const auto presence=[&]() -> std::optional<engine::RpcAzureusDht>{
   queued.pump();
   auto source=engine::queryCurrentTorrent(*queued.engine,*queued.lease,*queued.hash,{.storedTrackers=true});
   return source?source->details.azureusPresenceScrape:std::nullopt;
  };
  QTRY_VERIFY_WITH_TIMEOUT((observation=presence(),observation&&observation->seeders==1),20000);
  const auto remaining=observation->nextSeconds-QDateTime::currentSecsSinceEpoch();
  QVERIFY(remaining>3500&&remaining<=3601);
  QTRY_VERIFY_WITH_TIMEOUT((queued.pump(),seed.has(queued.key(),0)),15000);
  QTRY_VERIFY_WITH_TIMEOUT((queued.pump(),queued.chats->snapshot()->torrentDht.publications>0),5000);
  QVERIFY(!lookup());
  QVERIFY(queued.engine->managedDownloads().empty());
  QCOMPARE(queued.chats->snapshot()->torrentDht.deliveredPeers,std::uint64_t{0});
  QVERIFY(!seed.has(queued.key(),queued.port));
 }

 void stoppedPresenceAvailability_data(){
  QTest::addColumn<int>("values");
  QTest::newRow("below-limit")<<7;
  QTest::newRow("at-limit")<<8;
 }
 void stoppedPresenceAvailability(){
  QFETCH(int,values);
  ShardedDht responder;
  responder.type=1;
  responder.rootValues=values;
  Seed seed(0,false);
  seed.fixtureEndpoint=responder.endpoint();
  Client stopped(false,false,false,{unsigned(seed.endpoint().port%5)});
  responder.base=stopped.key();
  const auto path=stopped.profile+"/downloads.config";
  auto inventory=core::Document::parse(read(path));
  const auto* rows=inventory?inventory->find("downloads"):nullptr;
  QVERIFY(rows&&rows->children.size()==1);
  auto row=core::Document::parse(core::encodeValue(rows->children.front()).value_or(""));
  QVERIFY(row&&row->replaceValue("state","i70e")&&row->replaceValue("forceStart","i0e"));
  QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));
  write(path,inventory->serialize());
  stopped.open(false);
  stopped.advancePresence=true;
  std::array<Seed*,1> seeds{&seed};
  stopped.network(seeds);
  const auto complete=[&]{
   stopped.pump();
   const auto result=engine::queryCurrentTorrent(*stopped.engine,*stopped.lease,*stopped.hash,{.storedTrackers=true});
   if(!result||!result->details.azureusPresenceScrape||result->details.rpcAzureusDht){return false;}
   const auto& scrape=*result->details.azureusPresenceScrape;
   return scrape.seeders==values&&scrape.leechers==0&&scrape.nextSeconds>QDateTime::currentSecsSinceEpoch()+14300;
  };
  QTRY_VERIFY_WITH_TIMEOUT(complete(),20000);
  const auto swarms=stopped.engine->savedTrackerSwarms();
  QVERIFY(swarms.contains(stopped.hash->hex()));
  QCOMPARE(swarms.at(stopped.hash->hex()).swarm.seeds,values);
  QVERIFY(!swarms.at(stopped.hash->hex()).dormantDemandConfirmed);
  QCOMPARE(responder.lastFlags,0);
  QCOMPARE(responder.lastMaximum,8);
  if(values<8){QTRY_COMPARE_WITH_TIMEOUT((stopped.pump(),responder.rootStores),1u,15000);}
  QTRY_COMPARE_WITH_TIMEOUT((stopped.pump(),stopped.chats->snapshot()->torrentDht.pending),std::size_t{0},10000);
  QCOMPARE(responder.stores,values<8?1u:0u);
  QVERIFY(stopped.engine->managedDownloads().empty());
 }

 void frequencyAndSizeDiversificationDiscoverAndPublish_data(){QTest::addColumn<int>("type");QTest::newRow("Frequency")<<2;QTest::newRow("Size")<<3;}
 void frequencyAndSizeDiversificationDiscoverAndPublish(){
  QFETCH(int,type);ShardedDht sharded;sharded.type=type;Seed seed(0,false);seed.fixtureEndpoint=sharded.endpoint();Client receiver(false,false,false,{});receiver.open();QTRY_VERIFY_WITH_TIMEOUT(receiver.ready(),15000);Client publisher(true,false,false,{unsigned(receiver.port%5)});publisher.open();QTRY_VERIFY_WITH_TIMEOUT(publisher.ready(),15000);QCOMPARE(*receiver.hash,*publisher.hash);
  sharded.base=publisher.key();sharded.member=services::azureus_values::Value{1,QDateTime::currentMSecsSinceEpoch(),std::to_string(receiver.port),contact({QHostAddress::LocalHost,receiver.port}),1,0,-1};std::array<Seed*,1> seeds{&seed};publisher.network(seeds);
  QTimer monitor;connect(&monitor,&QTimer::timeout,this,[&]{const auto f=publisher.chats->snapshot()->torrentDht;qInfo("fork root=%u shard=%u stores=%u keys=%zu lookups=%llu pubs=%llu peers=%llu delivered=%llu pending=%zu",sharded.baseReads,sharded.shardReads,sharded.stores,sharded.storedKeys.size(),(unsigned long long)f.lookups,(unsigned long long)f.publications,(unsigned long long)f.discoveredPeers,(unsigned long long)f.deliveredPeers,f.pending);});if(qEnvironmentVariableIsSet("BIGLYBTC_TORRENT_TRACE")){monitor.start(1000);}
  QTRY_VERIFY_WITH_TIMEOUT((publisher.pump(),receiver.complete()),15000);QCOMPARE(read(receiver.payload+"/generated.bin"),receiver.body.toStdString());
  QTRY_COMPARE_WITH_TIMEOUT((publisher.pump(),sharded.storedKeys.size()),std::size_t(type==2?10:2),15000);QVERIFY(sharded.baseReads>0&&sharded.shardReads>0);QCOMPARE(sharded.rootStores,0u);QVERIFY(publisher.chats->snapshot()->torrentDht.discoveredPeers>0);
  const auto prior=sharded.storedKeys;publisher.close();const auto rootReads=sharded.baseReads;sharded.storedKeys.clear();publisher.open();QTRY_VERIFY_WITH_TIMEOUT(publisher.ready(),15000);publisher.network(seeds);QTRY_VERIFY_WITH_TIMEOUT((publisher.pump(),sharded.storedKeys==prior),15000);QCOMPARE(sharded.baseReads,rootReads);QCOMPARE(sharded.rootStores,0u);publisher.close();receiver.close();
 }

 void pluginOptionFiltersDeliveryOnly_data() {
  QTest::addColumn<bool>("enabled");
  QTest::newRow("Disabled") << false;
  QTest::newRow("Enabled") << true;
 }
 void pluginOptionFiltersDeliveryOnly() {
  QFETCH(bool, enabled);
  Seed seed(0, false);
  Client receiver(false, false, false, {unsigned(seed.endpoint().port % 5)});
  Client publisher(true, false, false, {unsigned(seed.endpoint().port % 5), unsigned(receiver.port % 5)});
  auto torrent = core::Document::parse(read(receiver.state));
  QVERIFY(torrent);
  const auto* node = torrent->find("attributes");
  QVERIFY(node);
  auto attributes = core::Document::parse(core::encodeValue(*node).value_or(""));
  auto options = lt::entry(lt::entry::dictionary_type{});
  options["azbpdhdtracker"]["enableannounce"] = enabled ? 1 : 0;
  options["mldht"]["enableannounce"] = 0;
  QVERIFY(attributes && attributes->replaceValue("pluginoptions", encoded(options)));
  QVERIFY(torrent->replaceValue("attributes", attributes->serialize()));
  write(receiver.state, torrent->serialize());
  publisher.open();
  receiver.open();
  QTRY_VERIFY_WITH_TIMEOUT(publisher.ready() && receiver.ready(), 15000);
  std::array<Seed*, 1> seeds{&seed};
  publisher.network(seeds);
  const auto attach = [&](quint16 port) {
   return seed.actor->attachKnownPeer({QHostAddress::LocalHost, port}, 55, std::chrono::steady_clock::now() + 15s);
  };
  QVERIFY(attach(publisher.port));
  static_cast<void>(seed.actor->integrateKnownRouting(5s));
  QTRY_VERIFY_WITH_TIMEOUT((publisher.pump(), seed.has(publisher.key(), publisher.port)), 15000);
  // Stop pumping the publisher here so it cannot discover and initiate the reverse connection.
  receiver.network(seeds);
  QVERIFY(attach(receiver.port));
  static_cast<void>(seed.actor->integrateKnownRouting(5s));
  std::vector<engine::AzureusPeerBatch> found;
  bool collectedPeers = false;
  const auto collect = [&] {
   if (!collectedPeers) {
    found = receiver.chats->takeTorrentPeers();
    collectedPeers = std::ranges::any_of(found, [](const auto& batch) { return !batch.peers.empty(); });
   }
   return collectedPeers;
  };
  QTRY_VERIFY_WITH_TIMEOUT(collect(), 15000);
  const auto delivered = receiver.engine->acceptAzureusPeers(found);
  QVERIFY(delivered);
  QCOMPARE(*delivered > 0, enabled);
  QTRY_VERIFY_WITH_TIMEOUT(seed.has(receiver.key(), receiver.port), 15000);
  if (enabled) {
   QTRY_VERIFY_WITH_TIMEOUT(receiver.complete(), 20000);
   QCOMPARE(read(receiver.payload + "/generated.bin"), receiver.body.toStdString());
  } else {
   QVERIFY(!receiver.complete());
   const auto observed = [&] {
    receiver.pump();
    const auto details=engine::queryCurrentTorrent(*receiver.engine,*receiver.lease,*receiver.hash,
        {.storedTrackers=true,.trackerStats=true});
    return details?details->details.rpcAzureusDht:std::nullopt;
   };
   QTRY_VERIFY_WITH_TIMEOUT(([&]{
    const auto lookup=observed();
    return lookup&&lookup->seeders==1&&lookup->leechers==0&&lookup->peers==1&&
        lookup->completedSeconds>0&&lookup->nextSeconds>=lookup->completedSeconds;
   }()),5000);
   QVERIFY(attributes->replaceValue("peersourcesdenied","l3:DHTe"));
   QVERIFY(torrent->replaceValue("attributes",attributes->serialize()));
   write(receiver.state,torrent->serialize());
   const auto denied=engine::queryCurrentTorrent(*receiver.engine,*receiver.lease,*receiver.hash,{.storedTrackers=true});
   QVERIFY2(denied,denied?"":denied.error().message.c_str());
   QVERIFY(!denied->details.rpcAzureusDht);
  }
 }

 void privateTorrentCannotSendEvenWithAForgedActiveTicket(){
  Seed seed(0,false);Client a(true,false,false,{unsigned(seed.endpoint().port%5)},true);a.open();QTRY_VERIFY_WITH_TIMEOUT(a.ready(),15000);std::array<Seed*,1> seeds{&seed};a.network(seeds);
  QTRY_VERIFY_WITH_TIMEOUT(a.chats->snapshot()->torrentDht.readyNetworks>0,5000);QVERIFY(a.engine->azureusTorrentTargets().empty());const auto before=seed.database->snapshot();QVERIFY(before);
  engine::AzureusTorrentTarget forged{*a.hash,a.full,1,a.port,a.port,true,false,false,{},0,std::make_shared<std::atomic<bool>>(true)};
  QVERIFY(a.chats->updateTorrents({forged}));QTest::qWait(2200);const auto after=seed.database->snapshot();QVERIFY(after);QCOMPARE(after->reads,before->reads);QCOMPARE(after->stores,before->stores);QCOMPARE(a.chats->snapshot()->torrentDht.lookups,std::uint64_t(0));QVERIFY(!seed.has(a.key(),a.port));a.close();
 }
 void publishedValueIsNotServedAfterTheSourceWithdrawsDhtPermission(){
  Seed seed(0,false);Client a(true,false,false,{unsigned(seed.endpoint().port%5)});a.open();QTRY_VERIFY_WITH_TIMEOUT(a.ready(),15000);std::array<Seed*,1> seeds{&seed};a.network(seeds);
  QTRY_VERIFY_WITH_TIMEOUT((a.pump(),seed.has(a.key(),a.port)),10000);
  const auto previous=a.engine->azureusTorrentTargets();QVERIFY(previous.size()==1);auto bytes=read(a.state);const auto at=bytes.find("17:dht_backup_enablei1e");QVERIFY(at!=std::string::npos);bytes.replace(at,23,"17:dht_backup_enablei0e");write(a.state,bytes);
  std::optional<udp::FindValueOutcome> response;QVERIFY(seed.actor->attachKnownPeer({QHostAddress::LocalHost,a.port},55,std::chrono::steady_clock::now()+5s));
  QVERIFY(seed.actor->findValue({QHostAddress::LocalHost,a.port},55,a.key(),1,30,this,[&](auto reply){response.emplace(std::move(reply));},5s));QTRY_VERIFY_WITH_TIMEOUT(response.has_value(),6000);QVERIFY(*response);
  const auto* body=std::get_if<udp::lookup::ReplyBody>(&(**response).body());QVERIFY(body);if(const auto* found=std::get_if<udp::lookup::FoundValues>(&body->result)){for(const auto& value:found->values){QVERIFY(value.originator.address.port!=a.port);}}
  engine::AzureusPeerBatch stale{*a.hash,previous[0].admission,previous[0].live,{{}}};auto accepted=a.engine->acceptAzureusPeers(std::span(&stale,1));QVERIFY(accepted);QCOMPARE(*accepted,std::size_t(0));a.close();
 }

};
QTEST_GUILESS_MAIN(AzureusTorrentNetworkTests)
#include "azureus_torrent_network_tests.moc"
