// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_automatic_host_fixture.hpp"
#include "subscription_versioned_metainfo_fixture.hpp"
#include "torrent_intake.hpp"
#include "subscription_values.hpp"
#include "biglybtc/saved_categories.hpp"
#include "biglybtc/saved_download_tags.hpp"
#if BIGLYBTC_HOST_I2P_OWNER
#include "persistent_session.hpp"
#include "../services/i2cp_leaseset/leaseset.hpp"
#endif
#include <map>
#include <ranges>
#include <QCryptographicHash>
#include <QtTest>
#include <sys/stat.h>
#include <QPointer>
#include <QScopeGuard>
using namespace biglybtc;namespace a=subscription_automatic_host_fixture;
namespace {
#if BIGLYBTC_HOST_I2P_OWNER
// Bring up an actual client I2CP session using a loopback router fixture.
void answerI2cpHandshake(QTcpSocket* socket){
  namespace cp=services::i2p::i2cp;
  socket->setReadBufferSize(cp::MaximumFrameBytes);
  const auto consume=[socket,decoder=cp::FrameDecoder{},greeted=false]() mutable {
    const auto data=socket->readAll();
    if(data.isEmpty()){return;}
    auto input=cp::View(reinterpret_cast<const cp::Byte*>(data.constData()),data.size());
    if(!greeted){
      if(input.front()!=cp::ClientGreeting.front()){socket->abort();return;}
      greeted=true;
      input=input.subspan(1);
    }
    const auto send=[socket](const auto& message){
      return message&&socket->write(reinterpret_cast<const char*>(message->data()),message->size())
          ==static_cast<qint64>(message->size());
    };
    while(!input.empty()){
      const auto decoded=decoder.consume(input);
      if(!decoded){socket->abort();return;}
      input=input.subspan(decoded->consumed);
      if(!decoded->frame){continue;}
      const auto& frame=*decoded->frame;
      const auto now=static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
      if(frame.type==cp::GetDateType){
        if(!send(cp::encodeMessage(cp::SetDate{now,std::string("2.13.0")}))){socket->abort();return;}
      }else if(frame.type==cp::CreateSessionType){
        const auto message=cp::decodeSessionMessage(frame);
        const auto* creation=message?std::get_if<cp::CreateSession>(&*message):nullptr;
        constexpr std::uint16_t session=7;
        cp::RequestedLease tunnel;
        tunnel.gateway.fill(0x51);
        tunnel.tunnelId=33;
        tunnel.expiresMilliseconds=now+600000;
        if(!creation||!cp::verifySessionConfigSignature(creation->config)
            ||!send(cp::encodeMessage(cp::SessionStatus{session,cp::SessionState::Created}))
            ||!send(cp::encodeLeaseRequest({session,{tunnel}}))){socket->abort();return;}
      }
    }
  };
  QObject::connect(socket,&QTcpSocket::readyRead,socket,consume);
}
#endif

// A real terminal refusal is an immediate assertion failure, not a reason to
// wait the whole positive budget again for every data row. Earlier attempts
// are excluded explicitly when a test checks genuine cancel/recovery.
bool automaticTerminal(const QSignalSpy& notices,qsizetype begin=0){
  for(qsizetype n=begin;n<notices.size();++n){const auto message=notices.at(n).at(0).toString();
    if(message.contains("added to the download queue")||message.contains("Automatic subscription torrent start requested")||message.contains("Automatic subscription torrent saved")||message.contains("Automatic result linked")||message.contains("Automatic subscription addition refused")||message.contains("Automatic subscription addition needs review")||message.contains("Automatic addition cancelled")||message.contains("Automatic addition ended")){return true;}}
  return false;
}
}

class SubscriptionAutomaticBridgeTests final:public QObject {
 Q_OBJECT
private slots:
 void changedUnreadEventUsesActualPolicyAndRealAdmission_data(){
  QTest::addColumn<int>("mode");
  QTest::newRow("explicit-public-network-restarts-real-handle")<<0;QTest::newRow("global-default-stopped")<<1;
  QTest::newRow("manager-autostart-disabled")<<2;QTest::newRow("payload-below-minimum")<<3;
  QTest::newRow("stopped-with-global-general-pause")<<4;QTest::newRow("queued-ignores-global-auto-pause")<<5;
  QTest::newRow("hash-single-file")<<6;QTest::newRow("hash-multifile-inner-root")<<7;QTest::newRow("hash-single-existing-container")<<8;QTest::newRow("exact-preexisting-named-file-preserved")<<9;
  QTest::newRow("missing-subscription-tag-still-restarts")<<10;
  QTest::newRow("restart-with-subscription-tag-rate")<<11;
  QTest::newRow("tag-start-with-auto-start-disabled")<<12;
  QTest::newRow("tag-resume-with-auto-pause")<<13;
  QTest::newRow("force-tag-with-pause-and-auto-start-disabled")<<14;
  QTest::newRow("stop-tag-before-explicit-auto-restart")<<15;
  QTest::newRow("resume-tag-without-pause")<<16;
  for(std::size_t i=0;i<subscription_versioned_fixture::Torrents.size();++i){
    QTest::newRow(subscription_versioned_fixture::Torrents[i].name)<<(17+int(i));
  }
 }
 void changedUnreadEventUsesActualPolicyAndRealAdmission(){
  QFETCH(int,mode);
  const auto* versioned=mode>=17
      ?&subscription_versioned_fixture::Torrents.at(static_cast<std::size_t>(mode-17)):nullptr;
  if(versioned){mode=6;}
  a::w::Server server;server.body=versioned?versioned->metadata:a::metainfo(mode==7);a::f::Profile area(server.url(),nullptr,true);
  a::Policy policy;policy.defaultStopped=mode==0||mode==1||mode==4||mode==10;policy.start=mode!=2;policy.minMiB=mode==3?1:0;policy.autoPause=mode==0||mode==4||mode==5||mode==10;policy.hashNames=mode>=6&&mode<=8;
  if(mode>=12){policy.start=mode==15;policy.defaultStopped=mode==13||mode==15;policy.autoPause=policy.defaultStopped;}
  if(mode==0){policy.network="Public";}
  const auto paths=a::prepare(area,server.url("/owned.torrent"),policy);const auto signedBody=a::bytes(area.bodyPath);
  if(mode>=10){a::f::configureTag(area,(std::int64_t{3}<<32)|7);}
  QByteArray tagBefore;
  if(mode>=11){
    const std::map<int,QByteArray> settings{{11,"d7:rl.downi8192ee"},{12,"d4:pp.2i1ee"},
        {13,"d6:pp.128i1ee"},{14,"d5:pp.64i1e4:pp.8i1ee"},{15,"d4:pp.4i1ee"},{16,"d6:pp.128i1ee"}};
    tagBefore=a::f::subscriptionTagDefinition(settings.at(mode));
    a::w::write(area.path+"/tag.config",tagBefore);
  }
  const auto info=core::Document::parse(server.body.toStdString());QVERIFY(info);const auto rawInfo=core::encodeValue(*info->find("info"));QVERIFY(rawInfo);const auto fullHash=QCryptographicHash::hash(QByteArray::fromStdString(*rawInfo),QCryptographicHash::Sha1);const auto key=versioned?QByteArray(versioned->key):fullHash.toHex().toUpper();
  const auto suffix="_"+QString::fromLatin1(key.left(8));
  if(mode==8){QVERIFY(QDir().mkpath(paths.payload+"/Owned"+suffix));}
  struct stat preexisting{};if(mode==9){a::w::write(paths.torrents+"/Owned.torrent",server.body);QVERIFY(::lstat((paths.torrents+"/Owned.torrent").toLocal8Bit().constData(),&preexisting)==0);}
  std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},a::factory(area,made));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),notices(&bridge,&app::SessionBridge::messageReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);QCOMPARE(made.load(),0);
  QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty(),10000);QCOMPARE(made.load(),0);
  QVERIFY(bridge.subscriptionCommand(a::command(catalogs)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!packets.empty(),10000);
  const bool waiting=mode==0||mode==10||mode==11||mode==14||mode==15;
  const bool queued=mode==12||mode==13||(!waiting&&policy.start&&!policy.defaultStopped&&!policy.minMiB);
  QTRY_VERIFY2_WITH_TIMEOUT(automaticTerminal(notices),qPrintable(a::diagnostic(notices,made.load())),20000);QVERIFY2(a::notice(notices,queued?QString("added to the download queue"):waiting?QString("start requested"):QString("saved stopped")),qPrintable(a::diagnostic(notices,made.load())));
  QCOMPARE(made.load(),1);QCOMPARE(server.requests.size(),qsizetype{1});QVERIFY(server.requests.front().startsWith("GET /owned.torrent HTTP/1.1\r\n"));
  const auto inventory=a::library(area);QCOMPARE(inventory.downloads.size(),std::size_t{1});const auto& row=inventory.downloads.front();QVERIFY(row.hash&&row.persistent&&row.saveFile);
  QCOMPARE(row.hash->hex(),key.toStdString());
  QCOMPARE(row.forceStart,mode==14);QCOMPARE(row.originalState,std::int64_t{queued?75:waiting?0:70});QCOMPARE(inventory.paused.size(),std::size_t{mode==4?1U:0U});
  if(mode==4){QVERIFY(!inventory.paused.front().forceStart);QCOMPARE(inventory.paused.front().owner,std::int64_t{1});}
  const auto expectedDirectory=(mode==7||mode==8)?paths.payload+"/Owned"+suffix:paths.payload;QCOMPARE(QString::fromStdString(row.saveDirectory),expectedDirectory);QCOMPARE(QString::fromStdString(*row.saveFile),(mode==6)?"Owned"+suffix:QString("Owned"));
  QCOMPARE(a::bytes(paths.torrents+"/Owned"+(policy.hashNames?suffix:QString{})+".torrent"),server.body);QCOMPARE(a::bytes(area.bodyPath),signedBody);a::noPending(area);if(mode==9){struct stat after{};QVERIFY(::lstat((paths.torrents+"/Owned.torrent").toLocal8Bit().constData(),&after)==0);QCOMPARE(after.st_dev,preexisting.st_dev);QCOMPARE(after.st_ino,preexisting.st_ino);QCOMPARE(after.st_mtim.tv_sec,preexisting.st_mtim.tv_sec);QCOMPARE(after.st_mtim.tv_nsec,preexisting.st_mtim.tv_nsec);}
  auto result=search::parseSubscriptionResults(a::bytes(area.resultsPath).toStdString());QVERIFY(result&&result->rows.size()==1&&result->rows.front().read);
  if(mode==10){QVERIFY(!QFile::exists(area.path+"/tag.config"));}
  if(mode>=11){
    const auto tags=core::readSavedDownloadTags(a::bytes(area.path+"/tag.config").toStdString());
    QVERIFY(tags&&tags->tags.size()==2&&tags->tags.front().id==7&&tags->tags.front().uniqueHashes==std::vector{*row.hash});
    QCOMPARE(a::bytes(area.path+"/tag.config.bak"),tagBefore);
  }
  const auto state=core::Document::parse(a::bytes(area.path+"/active/"+QString::fromStdString(row.hash->hex())+".dat").toStdString());
  QVERIFY(state&&state->find("attributes"));
  const auto* flags=state->find("attributes")->find("flags");
  QCOMPARE(flags&&flags->type==core::Node::Type::Integer&&(flags->integer&0x1000)!=0,!policy.network.isEmpty());
  QTRY_VERIFY_WITH_TIMEOUT(a::oneSnapshot(snapshots),10000);const auto snapshot=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(snapshot&&snapshot->items.size()==1);
  if(queued||waiting){const auto mask=snapshot->items.front().actionMask;QVERIFY((mask&(1U<<static_cast<unsigned>(core::DownloadAction::Stop)))!=0);QVERIFY((mask&(1U<<static_cast<unsigned>(core::DownloadAction::Start)))==0);QVERIFY(snapshot->items.front().state!="Error");}
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));QVERIFY(server.failure.isEmpty());
 }
 void subscriptionIntakeKeepsItsRouteAndStartPolicy_data(){
  QTest::addColumn<bool>("start");
  QTest::addColumn<bool>("privateOwner");
  QTest::addColumn<bool>("mixedNeighbor");
  QTest::addColumn<bool>("tagged");
  QTest::addColumn<bool>("publicResult");
  QTest::addColumn<bool>("manual");
  QTest::addColumn<bool>("coexistence");
  QTest::addColumn<QByteArray>("injectedFailure");
  QTest::newRow("restart-pending-private-owner")<<true<<false<<false<<false<<false<<false<<false<<QByteArray{};
  QTest::newRow("saved-stopped")<<false<<false<<false<<false<<false<<false<<false<<QByteArray{};
#if BIGLYBTC_HOST_I2P_OWNER
  QTest::newRow("restart-with-private-owner")<<true<<true<<false<<false<<false<<false<<false<<QByteArray{};
  QTest::newRow("stopped-with-private-owner")<<false<<true<<false<<false<<false<<false<<false<<QByteArray{};
  QTest::newRow("restart-with-mixed-owner")<<true<<true<<true<<false<<false<<false<<true<<QByteArray{};
  QTest::newRow("stopped-with-mixed-owner")<<false<<true<<true<<false<<false<<false<<true<<QByteArray{};
  QTest::newRow("tagged-with-private-owner")<<true<<true<<false<<true<<false<<false<<false<<QByteArray{};
  QTest::newRow("tagged-with-mixed-owner")<<true<<true<<true<<true<<false<<false<<true<<QByteArray{};
  QTest::newRow("automatic-public-with-mixed-owner")<<true<<true<<true<<false<<true<<false<<true<<QByteArray{};
  QTest::newRow("manual-public-with-mixed-owner")<<false<<true<<true<<false<<true<<true<<true<<QByteArray{};
  QTest::newRow("automatic-tagged-public-with-pure-i2p-neighbor")<<true<<true<<false<<true<<true<<false<<true<<QByteArray{};
  QTest::newRow("automatic-public-refused-by-private-only-owner")<<true<<true<<false<<false<<true<<false<<false<<QByteArray{};
  QTest::newRow("manual-public-refused-by-private-only-owner")<<false<<true<<false<<false<<true<<true<<false<<QByteArray{};
  QTest::newRow("settle-error-retires-private-owner")<<false<<true<<false<<false<<false<<false<<false<<QByteArray("Done");
  QTest::newRow("tag-error-retires-mixed-owner")<<true<<true<<true<<true<<true<<false<<true<<QByteArray("TagMembershipStaged");
#endif
 }
 void subscriptionIntakeKeepsItsRouteAndStartPolicy(){
  QFETCH(bool,start);QFETCH(bool,privateOwner);QFETCH(bool,mixedNeighbor);QFETCH(bool,tagged);
  QFETCH(bool,publicResult);QFETCH(bool,manual);QFETCH(bool,coexistence);
  QFETCH(QByteArray,injectedFailure);
#if BIGLYBTC_HOST_I2P_OWNER
  if(coexistence&&!engine::PersistentSession::mixedNetworksAvailable()){
    QSKIP("Qualified mixed I2P runtime unavailable");
  }
#endif
  a::w::Server server,proxy;server.body=a::metainfo();proxy.body=server.body;
  a::f::Profile area(publicResult?server.url():"http://feeds.i2p/subscription.xml",nullptr,true,{},!publicResult);
  a::w::configureI2pProxy(area.path,proxy.serverPort());
  const auto url=publicResult?server.url("/owned.torrent")
      :"http://files.i2p:"+std::to_string(proxy.serverPort())+"/owned.torrent";
  a::Policy policy;policy.start=start;policy.network=publicResult?"Public":"I2P";
  policy.automatic=!manual;
  policy.defaultStopped=start;policy.autoPause=start;
  const auto paths=a::prepare(area,url,policy);
  const bool createCategory=mixedNeighbor&&start;
  if(createCategory){a::f::configureCategory(area);}
  if(tagged){
    a::f::configureTag(area,(std::int64_t{3}<<32)|7);
    a::w::write(area.path+"/tag.config",a::f::subscriptionTagDefinition("d4:pp.2i1ee"));
  }
  QTcpServer router;
  QList<QPointer<QTcpSocket>> routerConnections;
  std::optional<app::I2pServiceOptions> options;
  std::optional<core::TorrentHash> neighbor;
  if(privateOwner){
    QVERIFY(QFile::setPermissions(area.path,QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner));
    QVERIFY(router.listen(QHostAddress::LocalHost,0));
    QObject::connect(&router,&QTcpServer::newConnection,&router,[&]{
      while(router.hasPendingConnections()){
        auto* socket=router.nextPendingConnection();
        routerConnections.push_back(socket);
#if BIGLYBTC_HOST_I2P_OWNER
        if(mixedNeighbor){answerI2cpHandshake(socket);continue;}
#endif
        socket->setReadBufferSize(4096);
      }
    });
    options.emplace();
    options->routerPort=router.serverPort();
    options->publicCoexistence=coexistence;
    auto held=storage::ProfileLease::acquire(area.path.toStdString());
    QVERIFY(held);
    auto settings=storage::ConfigFile::load(*held,"biglybt.config");
    QVERIFY(settings);
    for(const auto* key:{"PluginInfo.azneti2phelper.enabled","Plugin.azneti2phelper.enable","Plugin.azneti2phelper.azi2phelper.pure.enabled"}){
      QVERIFY(settings->document().replaceValue(key,"i1e"));
    }
    QVERIFY(settings->document().replaceValue("tagmanager.enable",tagged?"i1e":"i0e"));
    if(coexistence){
      QVERIFY(settings->document().replaceValue("Network Selection Default.Public","i1e"));
      QVERIFY(settings->document().replaceValue("Network Selection Default.I2P","i1e"));
    }else if(!publicResult){
      QVERIFY(settings->document().replaceValue("Network Selection Default.Public","i0e"));
      QVERIFY(settings->document().replaceValue("Network Selection Default.I2P","i1e"));
      QVERIFY(settings->document().replaceValue("Enable.Proxy","i1e"));
      QVERIFY(settings->document().replaceValue("Proxy.Host",a::w::b("127.0.0.1").toStdString()));
      QVERIFY(settings->document().replaceValue("Proxy.Port",a::w::b(QByteArray::number(server.serverPort())).toStdString()));
    }
    if(mixedNeighbor){QVERIFY(settings->document().replaceValue("rcm.random.id","i317e"));}
    QVERIFY(settings->save(*held));
    const auto announce=a::w::b("http://"+QByteArray(52,'a')+".b32.i2p:80/announce");
    if(!publicResult){
      auto incoming=core::Document::parse(proxy.body.toStdString());
      QVERIFY(incoming&&incoming->replaceValue("announce",announce.toStdString()));
      proxy.body=QByteArray::fromStdString(incoming->serialize());
    }
    const auto input=area.root.filePath("neighbor.torrent");
    const auto info=a::f::dictionary({{"length",a::f::integer(1)},{"name",a::w::b("Neighbor")},
        {"piece length",a::f::integer(16384)},{"pieces",a::w::b(QByteArray(20,'y'))}});
    a::w::write(input,a::f::dictionary({{"announce",announce},{"info",info}}));
    const auto network=mixedNeighbor?storage::TorrentIntakeNetwork::Mixed:storage::TorrentIntakeNetwork::I2p;
    const auto imported=storage::importTorrent(*held,input.toStdString(),paths.payload.toStdString(),true,
        nullptr,false,network);
    QVERIFY2(imported,imported?"":imported.error().message.c_str());
    QVERIFY(storage::applyLibraryCommand(*held,*imported,core::DownloadAction::Queue,{}));
    neighbor=*imported;
  }
  std::atomic<int> made{0};
  app::SessionBridge::SubscriptionAcquisitionFactory publicFactory;
  if(publicResult){
    publicFactory=[&](const storage::ProfileLease& lease,const std::filesystem::path& path,quint64 session,
        const ui::SubscriptionKey& key,const QByteArray& result,std::stop_token stop){
      ++made;
      const search::SavedSubscriptionSelector selected{static_cast<std::size_t>(key.sourceIndex),key.sid.toStdString(),
          key.publicKey.toStdString(),key.singleton?std::optional{key.singletonKey.toStdString()}:std::nullopt,key.version};
      const auto open=manual?search::SubscriptionMetainfoFetch::openFixture
          :search::SubscriptionMetainfoFetch::openAutomaticFixture;
      auto owner=open(lease,path,session,selected,result.toStdString(),area.endpoint(),stop,coexistence);
      return owner?std::move(*owner):std::unique_ptr<search::SubscriptionMetainfoFetch>{};
    };
  }
  app::SessionBridge bridge(nullptr,{},{},{},options,{}, {},
      manual?publicFactory:app::SessionBridge::SubscriptionAcquisitionFactory{}, {},
      !manual?publicFactory:app::SessionBridge::SubscriptionAcquisitionFactory{});
  ui::I2pPresentation i2p;
  QObject::connect(&bridge,&app::SessionBridge::i2pReady,&bridge,[&](ui::I2pPresentation value){i2p=std::move(value);});
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),
      catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),
      notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed),
      snapshots(&bridge,&app::SessionBridge::snapshotReady),recoveryClose(&bridge,&app::SessionBridge::recoveryCloseOffered);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  std::optional<ui::I2pTorrentPacket> priorAdmission;
  const auto mixedAdmission=[&]()->quint64 {
    if(!neighbor||snapshots.empty()){return 0;}
    const auto snapshot=qvariant_cast<ui::Presentation>(snapshots.last()[0]);
    if(!snapshot){return 0;}
    const auto found=std::ranges::find(snapshot->items,QString::fromStdString(neighbor->hex()),&ui::LibraryItem::hash);
    return found!=snapshot->items.end()&&found->networkStatus.contains("I2P active")?found->providerAdmission:0;
  };
  quint64 priorMixedAdmission=0;
  if(mixedNeighbor){
    QTRY_VERIFY2_WITH_TIMEOUT((priorMixedAdmission=mixedAdmission())>0,qPrintable(a::diagnostic(notices,0)),10000);
  }else if(neighbor){
    QTRY_VERIFY_WITH_TIMEOUT(i2p&&i2p->torrents.size()==1&&i2p->torrents.front().admission,10000);
    priorAdmission=i2p->torrents.front();
    QCOMPARE(priorAdmission->hash,QString::fromStdString(neighbor->hex()));
  }
  QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty(),10000);
  const char* failureKey="BIGLYBTC_SUBSCRIPTION_ACQUISITION_FAIL_AT";
  const auto previousFailure=qgetenv(failureKey);
  const auto restoreFailure=qScopeGuard([&]{
    if(injectedFailure.isEmpty()){return;}
    if(previousFailure.isNull()){qunsetenv(failureKey);}else{qputenv(failureKey,previousFailure);}
  });
  if(!injectedFailure.isEmpty()){
    QTRY_VERIFY_WITH_TIMEOUT(!routerConnections.isEmpty(),5000);
    QVERIFY(qputenv(failureKey,injectedFailure));
  }
  QVERIFY(bridge.subscriptionCommand(a::command(catalogs)));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!packets.empty(),10000);
  const bool refused=publicResult&&!coexistence;
  if(manual){
    auto command=a::command(catalogs,ui::SubscriptionAction::AcquireStopped,2);
    command.destination=paths.payload;
    const auto previous=packets.size();
    const auto terminal=[&]{
      return packets.size()>previous&&qvariant_cast<ui::SubscriptionPresentation>(packets.last()[0])->state!=ui::SubscriptionState::Started;
    };
    QVERIFY(bridge.subscriptionCommand(std::move(command)));
    QTRY_VERIFY2_WITH_TIMEOUT(terminal(),qPrintable(a::diagnostic(notices,made.load())),20000);
    const auto result=qvariant_cast<ui::SubscriptionPresentation>(packets.last()[0]);
    QVERIFY2(result->state==(refused?ui::SubscriptionState::Rejected:ui::SubscriptionState::Ready),qPrintable(result->message));
    QCOMPARE(result->committed,!refused);
    if(refused){QVERIFY2(result->message.contains("requires an I2P result route"),qPrintable(result->message));}
  }else{
    QTRY_VERIFY2_WITH_TIMEOUT(automaticTerminal(notices),qPrintable(a::diagnostic(notices,made.load())),20000);
    const auto expectedNotice=!injectedFailure.isEmpty()?"Automatic subscription addition needs review"
        :refused?"requires an I2P result route":start
        ?(tagged?"added to the download queue":privateOwner?"start requested":"saved for start; engine admission was deferred")
        :"saved stopped";
    QVERIFY2(a::notice(notices,QLatin1String(expectedNotice)),qPrintable(a::diagnostic(notices,made.load())));
  }
  if(publicResult){
    QCOMPARE(made.load(),refused?0:1);
    QVERIFY(proxy.requests.empty());
    QCOMPARE(server.requests.size(),refused?qsizetype{0}:qsizetype{1});
    if(!refused){QVERIFY(server.requests.front().startsWith("GET /owned.torrent HTTP/1.1\r\n"));}
  }else{
    QCOMPARE(proxy.requests.size(),qsizetype{1});
    QVERIFY(proxy.requests.front().startsWith(QByteArray::fromStdString("GET "+url+" HTTP/1.1\r\n")));
    QCOMPARE(server.connections,0);
  }
  const auto inventory=a::library(area);
  if(!injectedFailure.isEmpty()){
    QVERIFY2(a::notice(notices,"Injected subscription publication failure"),qPrintable(a::diagnostic(notices,made.load())));
    const auto journalPath=area.path+"/BiglyBTC.subscription-acquire";
    const auto journal=a::bytes(journalPath);
    QVERIFY(!journal.isEmpty());
    QCOMPARE(inventory.downloads.size(),std::size_t{2});
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(routerConnections,[](const auto& socket){
      return !socket||socket->state()==QAbstractSocket::UnconnectedState;
    }),8000);
    QVERIFY(bridge.closeSession());
    QTRY_VERIFY_WITH_TIMEOUT(!closed.empty()||!recoveryClose.empty(),15000);
    if(closed.empty()){
      QVERIFY(bridge.closeSessionWithoutCheckpoint(sessions.front().front().toULongLong()));
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    }
    QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
    QCOMPARE(a::bytes(journalPath),journal);
    return;
  }
  const auto results=search::parseSubscriptionResults(a::bytes(area.resultsPath).toStdString());
  QVERIFY(results&&results->rows.size()==1);
  QCOMPARE(results->rows.front().read,!refused);
  a::noPending(area);
  if(priorAdmission){
    const auto sequence=i2p->sequence;
    QTRY_VERIFY_WITH_TIMEOUT(i2p&&i2p->sequence>sequence
        &&i2p->torrents.size()==(start&&!publicResult?2U:1U),5000);
    const auto retained=std::ranges::find(i2p->torrents,priorAdmission->hash,&ui::I2pTorrentPacket::hash);
    QVERIFY(retained!=i2p->torrents.end());
    QCOMPARE(retained->admission,priorAdmission->admission);
    QCOMPARE(retained->generation,priorAdmission->generation);
  }
  if(refused){
    QCOMPARE(inventory.downloads.size(),std::size_t{1});
    QCOMPARE(inventory.downloads.front().hash,neighbor);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
    return;
  }
  QCOMPARE(inventory.downloads.size(),privateOwner?2U:1U);
  const auto added=std::ranges::find_if(inventory.downloads,[&](const auto& row){return row.hash!=neighbor;});
  QVERIFY(added!=inventory.downloads.end());
  const auto& row=*added;
  QVERIFY(row.hash&&row.persistent&&!row.forceStart);
  QCOMPARE(row.originalState,std::int64_t{start?(tagged?75:0):70});
  QVERIFY(inventory.paused.empty());
  const auto state=core::Document::parse(a::bytes(area.path+"/active/"+QString::fromStdString(row.hash->hex())+".dat").toStdString());
  QVERIFY(state&&state->find("attributes"));
  const auto* attributes=state->find("attributes");
  const auto* flags=attributes->find("flags"),*networks=attributes->find("networks");
  QVERIFY(flags&&flags->type==core::Node::Type::Integer&&(flags->integer&0x1000)!=0);
  QVERIFY(networks&&networks->type==core::Node::Type::List&&networks->children.size()==1);
  QCOMPARE(networks->children.front().bytes,std::string(publicResult?"Public":"I2P"));
  if(createCategory){
    const auto assigned=core::readSavedCategoryAssignment(a::bytes(area.path+"/categories.config").toStdString(),state->originalBytes());
    QVERIFY(assigned&&assigned->resolved&&assigned->declaredName==a::f::SubscriptionCategory.toStdString());
  }
  if(tagged){
    const auto tags=core::readSavedDownloadTags(a::bytes(area.path+"/tag.config").toStdString());
    QVERIFY(tags&&tags->tags.size()==2&&tags->tags.front().id==7&&tags->tags.front().uniqueHashes==std::vector{*row.hash});
    QCOMPARE(a::bytes(area.path+"/tag.config.bak"),a::f::subscriptionTagDefinition("d4:pp.2i1ee"));
  }
  if(!manual){QCOMPARE(a::bytes(paths.torrents+"/Owned.torrent"),publicResult?server.body:proxy.body);}
  if(mixedNeighbor){
    if(manual){
      const auto savedDonationValue=[&](std::string_view key){
        QFile file(area.path+"/biglybt.config");
        if(!file.open(QIODevice::ReadOnly)){return std::int64_t{0};}
        const auto config=core::Document::parse(file.readAll().toStdString());
        const auto* value=config?config->find(key):nullptr;
        return value&&value->type==core::Node::Type::Integer?value->integer:0;
      };
      QTRY_VERIFY_WITH_TIMEOUT(savedDonationValue("donations.nextAskHours")>0,5000);
      QVERIFY(bridge.updateDonationPreference(sessions.front().front().toULongLong(),true));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&savedDonationValue("donations.donated")==1,5000);
    }
    const auto previous=snapshots.size();
    QVERIFY(bridge.refresh());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&snapshots.size()>previous&&mixedAdmission()==priorMixedAdmission,5000);
    if(start&&!publicResult){
      QTRY_VERIFY_WITH_TIMEOUT(i2p&&i2p->torrents.size()==1&&i2p->torrents.front().admission,5000);
      QCOMPARE(i2p->torrents.front().hash,QString::fromStdString(row.hash->hex()));
    }
  }
  if(start&&publicResult){
    const auto addedPublicActive=[&]{
      if(snapshots.empty()){return false;}
      const auto snapshot=qvariant_cast<ui::Presentation>(snapshots.last()[0]);
      const auto living=std::ranges::find(snapshot->items,QString::fromStdString(row.hash->hex()),&ui::LibraryItem::hash);
      return living!=snapshot->items.end()&&living->networkStatus=="Network: Public"
          &&living->state!="Error"&&(living->actionMask&(1U<<static_cast<unsigned>(core::DownloadAction::Stop)));
    };
    QTRY_VERIFY_WITH_TIMEOUT(addedPublicActive(),5000);
  }
  if(priorAdmission&&start&&!publicResult){
    const auto admitted=std::ranges::find(i2p->torrents,QString::fromStdString(row.hash->hex()),&ui::I2pTorrentPacket::hash);
    QVERIFY(admitted!=i2p->torrents.end()&&admitted->admission);
  }
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
  QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void committedRealFeedScanFlowsThroughAutomaticMetadataAndActualQueue_data(){
  QTest::addColumn<bool>("mixed");
  QTest::addColumn<bool>("checkDue");
  QTest::addColumn<bool>("refused");
  QTest::newRow("public-manual-check")<<false<<false<<false;
#if BIGLYBTC_HOST_I2P_OWNER
  QTest::newRow("mixed-defaults-manual-check")<<true<<false<<false;
  QTest::newRow("mixed-defaults-due-check")<<true<<true<<false;
  QTest::newRow("private-only-refuses-public-check")<<false<<false<<true;
#endif
 }
 void committedRealFeedScanFlowsThroughAutomaticMetadataAndActualQueue(){
  QFETCH(bool,mixed);QFETCH(bool,checkDue);QFETCH(bool,refused);
#if BIGLYBTC_HOST_I2P_OWNER
  if(mixed&&!engine::PersistentSession::mixedNetworksAvailable()){
    QSKIP("Qualified mixed I2P runtime unavailable");
  }
#endif
  a::w::Server feed,meta;meta.body=a::metainfo();feed.body=QByteArray("<rss><channel><title>Owned feed</title><item><title>Scan Owned</title><link>")+QByteArray::fromStdString(meta.url("/owned.torrent"))+"</link></item></channel></rss>";
  a::f::Profile area(feed.url(),nullptr,true);
  a::Policy policy;policy.checkDue=checkDue;
  const auto paths=a::prepare(area,meta.url("/owned.torrent"),policy);
  const auto before=area.sourceBytes();
  const auto signedBody=a::bytes(area.bodyPath);
  std::optional<app::I2pServiceOptions> options;
  if(mixed||refused){
    QVERIFY(QFile::setPermissions(area.path,QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner));
    options.emplace();
    options->publicCoexistence=mixed;
    if(mixed){
      auto held=storage::ProfileLease::acquire(area.path.toStdString());
      QVERIFY(held);
      auto config=storage::ConfigFile::load(*held,"biglybt.config");
      QVERIFY(config);
      QVERIFY(config->document().replaceValue("Network Selection Default.I2P","i1e"));
      QVERIFY(config->save(*held));
    }
  }
  std::atomic<int> feeds{0},metadata{0};
  app::SessionBridge bridge(nullptr,{},{},{},options,{},{},{},a::feedFactory(area,feeds,mixed),
      a::factory(area,metadata,0,mixed));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),
      notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed),
      snapshots(&bridge,&app::SessionBridge::snapshotReady),packets(&bridge,&app::SessionBridge::subscriptionReady);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  if(!checkDue){
    QCOMPARE(feeds.load(),0);
    QCOMPARE(metadata.load(),0);
    QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty(),10000);
    QVERIFY(a::catalog(catalogs)->normalNetwork);
    QVERIFY(bridge.subscriptionCommand(a::command(catalogs,ui::SubscriptionAction::Check)));
  }
  if(refused){
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!packets.empty(),10000);
    const auto reply=qvariant_cast<ui::SubscriptionPresentation>(packets.last()[0]);
    QVERIFY(reply&&reply->state==ui::SubscriptionState::Rejected&&!reply->committed);
    QCOMPARE(feeds.load(),0);
    QCOMPARE(metadata.load(),0);
    QCOMPARE(feed.connections,0);
    QCOMPARE(meta.connections,0);
    QVERIFY(area.sourceBytes()==before);
    a::noPending(area);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
    return;
  }
  QTRY_VERIFY2_WITH_TIMEOUT(automaticTerminal(notices),qPrintable(a::diagnostic(notices,metadata.load())),25000);QVERIFY2(a::notice(notices,"added to the download queue"),qPrintable(a::diagnostic(notices,metadata.load())));QCOMPARE(feeds.load(),1);QCOMPARE(metadata.load(),1);QCOMPARE(feed.requests.size(),qsizetype{1});QCOMPARE(meta.requests.size(),qsizetype{1});QCOMPARE(a::bytes(paths.torrents+"/Owned.torrent"),meta.body);QCOMPARE(a::bytes(area.bodyPath),signedBody);
  const auto values=search::parseSubscriptionResults(a::bytes(area.resultsPath).toStdString());QVERIFY(values&&values->rows.size()==2);const auto key=QCryptographicHash::hash("-7:Scan Owned",QCryptographicHash::Sha1).left(10).toStdString();const auto selected=std::ranges::find(values->rows,key,&search::SubscriptionResultValue::key);QVERIFY(selected!=values->rows.end()&&selected->read&&!selected->deleted);const auto inventory=a::library(area);QCOMPARE(inventory.downloads.size(),std::size_t{1});a::noPending(area);
  QTRY_VERIFY_WITH_TIMEOUT(a::oneSnapshot(snapshots),10000);const auto live=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY((live->items.front().actionMask&(1U<<static_cast<unsigned>(core::DownloadAction::Start)))==0);QVERIFY(live->items.front().state!="Error");QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }

 void globalCancelJoinsWithoutIdleRetryThenChangedUnreadRecovers(){
  a::w::Server server;server.body=a::metainfo();server.holdBody=true;a::f::Profile area(server.url(),nullptr,true);const auto paths=a::prepare(area,server.url("/owned.torrent"));const auto inventory=a::bytes(area.path+"/downloads.config");std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},a::factory(area,made));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty(),10000);QVERIFY(bridge.subscriptionCommand(a::command(catalogs)));QTRY_COMPARE_WITH_TIMEOUT(server.bodyPrefixBytes,1,10000);
  // A no-op unread event cannot produce another hint while this owner is live.
  QVERIFY(bridge.subscriptionCommand(a::command(catalogs,ui::SubscriptionAction::MarkUnread,2)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);bridge.cancel();QTRY_VERIFY_WITH_TIMEOUT(a::notice(notices,"result remains unread"),10000);QCOMPARE(made.load(),1);QCOMPARE(a::bytes(area.path+"/downloads.config"),inventory);QVERIFY(QDir(paths.torrents).entryList(QDir::Files).empty());a::noPending(area);
  QTest::qWait(2300);QCOMPARE(made.load(),1);QCOMPARE(server.requests.size(),qsizetype{1});
  server.release();server.holdBody=false;const auto recoveryNotices=notices.size();QVERIFY(bridge.subscriptionCommand(a::command(catalogs,ui::SubscriptionAction::MarkRead,3)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);QVERIFY(bridge.subscriptionCommand(a::command(catalogs,ui::SubscriptionAction::MarkUnread,4)));QTRY_VERIFY2_WITH_TIMEOUT(automaticTerminal(notices,recoveryNotices),qPrintable(a::diagnostic(notices,made.load())),20000);QVERIFY2(a::notice(notices,"added to the download queue"),qPrintable(a::diagnostic(notices,made.load())));QCOMPARE(made.load(),2);a::noPending(area);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void existingAutomaticTargetKeepsActualLocationAndUsesRestartPolicy_data(){
  QTest::addColumn<int>("mode");
  QTest::newRow("preserves-stopped-without-preparation")<<0;
  QTest::newRow("restarts-for-explicit-network")<<1;
  QTest::newRow("restarts-for-rate-tag")<<2;
  QTest::newRow("restarts-for-stop-tag")<<3;
  QTest::newRow("private-preserves-stopped-without-preparation")<<4;
  QTest::newRow("private-restarts-for-explicit-network")<<5;
  for(std::size_t i=0;i<subscription_versioned_fixture::Torrents.size();++i){
    QTest::newRow(subscription_versioned_fixture::Torrents[i].name)<<(6+int(i));
  }
 }
 void existingAutomaticTargetKeepsActualLocationAndUsesRestartPolicy(){
  QFETCH(int,mode);
  const auto* versioned=mode>=6
      ?&subscription_versioned_fixture::Torrents.at(static_cast<std::size_t>(mode-6)):nullptr;
  const bool privateTorrent=mode==4||mode==5;
  if(privateTorrent){mode-=4;}
  if(versioned){mode=1;}
  a::w::Server server;server.body=versioned?versioned->metadata:a::metainfo(false,privateTorrent);
  a::f::Profile area(server.url(),nullptr,true,{},false,privateTorrent);
  a::Policy policy;
  if(mode==1){policy.network="Public";}
  const auto paths=a::prepare(area,server.url("/owned.torrent"),policy);
  if(mode>=2){
    a::f::configureTag(area,(std::int64_t{3}<<32)|7);
    a::w::write(area.path+"/tag.config",a::f::subscriptionTagDefinition(mode==2?"d7:rl.downi8192ee":"d4:pp.4i1ee"));
  }
  const auto retained=area.root.filePath("retained-location");QVERIFY(QDir().mkpath(retained));const auto input=area.root.filePath("genuine-prior.torrent");a::w::write(input,server.body);
  {auto lease=storage::ProfileLease::acquire(area.path.toStdString());QVERIFY(lease);QVERIFY(storage::importTorrent(*lease,input.toStdString(),retained.toStdString(),true));}
  const auto before=a::library(area);QCOMPARE(before.downloads.size(),std::size_t{1});const auto hash=before.downloads.front().hash;QVERIFY(hash);
  if(versioned){QCOMPARE(hash->hex(),std::string(versioned->key));}
  const auto inventory=a::bytes(area.path+"/downloads.config"),archive=a::bytes(QString::fromStdString(before.downloads.front().torrentFile));
  std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},a::factory(area,made));QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),notices(&bridge,&app::SessionBridge::messageReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty(),10000);QVERIFY(bridge.subscriptionCommand(a::command(catalogs)));QTRY_VERIFY2_WITH_TIMEOUT(automaticTerminal(notices),qPrintable(a::diagnostic(notices,made.load())),20000);
  const bool restart=mode!=0;
  QVERIFY2(a::notice(notices,restart?"start requested":"not restarted"),qPrintable(a::diagnostic(notices,made.load())));
  QCOMPARE(made.load(),1);
  if(!restart){QCOMPARE(a::bytes(area.path+"/downloads.config"),inventory);}
  QCOMPARE(a::bytes(QString::fromStdString(before.downloads.front().torrentFile)),archive);QCOMPARE(a::bytes(paths.torrents+"/Owned.torrent"),archive);const auto after=a::library(area);QCOMPARE(after.downloads.size(),std::size_t{1});QCOMPARE(QString::fromStdString(after.downloads.front().saveDirectory),retained);QCOMPARE(after.downloads.front().originalState,std::int64_t{restart?0:70});QVERIFY(after.paused.empty());QVERIFY(!QFile::exists(area.path+"/dlhistorya.config"));
  const auto actionsMatch=[&]{
    if(!a::oneSnapshot(snapshots)){return false;}
    const auto snapshot=qvariant_cast<ui::Presentation>(snapshots.last()[0]);
    const auto actions=snapshot->items.front().actionMask;
    const bool canStart=(actions&(1U<<static_cast<unsigned>(core::DownloadAction::Start)))!=0;
    const bool canStop=(actions&(1U<<static_cast<unsigned>(core::DownloadAction::Stop)))!=0;
    return canStart==!restart&&canStop==restart;
  };
  QTRY_VERIFY_WITH_TIMEOUT(actionsMatch(),10000);
  const auto config=core::Document::parse(a::bytes(area.path+"/subscriptions.config").toStdString());
  QVERIFY(config&&config->find("subs"));
  const auto& subscription=config->find("subs")->children.front();
  const auto* associations=subscription.find(privateTorrent?"BiglyBTC.local.assoc":"assoc");
  QVERIFY(associations&&associations->children.size()==1);
  if(privateTorrent){QVERIFY(!subscription.find("assoc"));}
  a::noPending(area);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }

 void automaticActivitySignalMayDeleteBridgeWithoutStaleHistory(){
  a::w::Server server;server.body=a::metainfo();server.holdBody=true;a::f::Profile area(server.url(),nullptr,true);a::prepare(area,server.url("/owned.torrent"));std::atomic<int> made{0};QPointer<app::SessionBridge> bridge(new app::SessionBridge(nullptr,{},{},{},{},{},{},{},{},a::factory(area,made)));
  QSignalSpy sessions(bridge.data(),&app::SessionBridge::columnLayoutSessionReady),catalogs(bridge.data(),&app::SessionBridge::subscriptionCatalogReady),histories(bridge.data(),&app::SessionBridge::subscriptionHistoryChanged);
  QVERIFY(bridge->openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(bridge&&!bridge->busy()&&sessions.size()==1,15000);QVERIFY(bridge->subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));QTRY_VERIFY_WITH_TIMEOUT(bridge&&!bridge->busy()&&!catalogs.empty(),10000);
  qsizetype before=-1;QObject::connect(bridge.data(),&app::SessionBridge::messageReady,[&](const QString& message){if(message.contains("Fetching an unread automatic")){before=histories.size();delete bridge.data();}});
  QVERIFY(bridge->subscriptionCommand(a::command(catalogs)));QTRY_VERIFY_WITH_TIMEOUT(!bridge,15000);QVERIFY(before>=0);QCOMPARE(histories.size(),before);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));a::noPending(area);
 }

 void namedArtifactConflictAndWrongConcreteModeHaveNoIntake_data(){QTest::addColumn<int>("mode");QTest::newRow("foreign-named-bytes")<<0;QTest::newRow("manual-owner-is-not-auto")<<1;QTest::newRow("detached-auto-receiver")<<2;}
 void namedArtifactConflictAndWrongConcreteModeHaveNoIntake(){
  QFETCH(int,mode);a::w::Server server;server.body=a::metainfo();a::f::Profile area(server.url(),nullptr,true);const auto paths=a::prepare(area,server.url("/owned.torrent"));const auto inventory=a::bytes(area.path+"/downloads.config");if(mode==0){a::w::write(paths.torrents+"/Owned.torrent","foreign-owned-by-user");}std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},a::factory(area,made,mode));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty(),10000);QVERIFY(bridge.subscriptionCommand(a::command(catalogs)));QTRY_VERIFY2_WITH_TIMEOUT(automaticTerminal(notices),qPrintable(a::diagnostic(notices,made.load())),15000);QVERIFY2(a::notice(notices,"result remains unread")||a::notice(notices,"result stays unread"),qPrintable(a::diagnostic(notices,made.load())));
  QCOMPARE(made.load(),1);QCOMPARE(server.connections,mode==0?1:0);QCOMPARE(a::bytes(area.path+"/downloads.config"),inventory);if(mode==0){QCOMPARE(a::bytes(paths.torrents+"/Owned.torrent"),QByteArray("foreign-owned-by-user"));}a::noPending(area);QTest::qWait(1300);QCOMPARE(made.load(),1);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
};
QTEST_MAIN(SubscriptionAutomaticBridgeTests)
#include "subscription_automatic_bridge_tests.moc"
