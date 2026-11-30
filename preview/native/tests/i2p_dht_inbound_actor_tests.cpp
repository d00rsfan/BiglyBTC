// SPDX-License-Identifier: GPL-2.0-or-later
#include "actor.hpp"
#include <QCryptographicHash>
#include "transaction_history.hpp"
#include "owned_i2p_profile_fixture.hpp"
#include "source_permit.hpp"
#include "i2p_inbound_source_driver.hpp"
#if defined(BIGLYBTC_TEST_LIVE_I2P_BRIDGE)
#include "bridge.hpp"
#include "subscription_version_read.hpp"
#include "biglybtc/bencode.hpp"
#include <QtEndian>
#include <sys/inotify.h>
#include <cstring>
#include <future>
#include <condition_variable>
#endif
#include <QElapsedTimer>
#include <QFile>
#include <QPointer>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
namespace i2p=biglybtc::services::i2p;namespace cp=i2p::i2cp;using Channel=cp::InitialChannel;
namespace {
constexpr std::uint64_t Now=1761739200123ULL;
i2p::ClientIdentity signer(const char* family){
  auto read=[&](const char* suffix){const auto path=QString::fromUtf8(BIGLYBTC_I2P_TEST_KEYS_DIR)+QLatin1Char('/')+QString::fromLatin1(family)+QString::fromLatin1(suffix);QFile file(path);if(!file.open(QIODevice::ReadOnly)||file.size()<1||file.size()>1024){qFatal("Cannot open bounded signer %s: %s",qPrintable(path),qPrintable(file.errorString()));}const auto bytes=file.readAll();if(file.error()!=QFileDevice::NoError){qFatal("Cannot read signer %s: %s",qPrintable(path),qPrintable(file.errorString()));}return i2p::Bytes(reinterpret_cast<const i2p::Byte*>(bytes.constData()),reinterpret_cast<const i2p::Byte*>(bytes.constData())+bytes.size());};
  auto result=i2p::makeClientIdentity(read(".sender"),i2p::Bytes(256,0x51),read(".known-test-key"));if(!result){qFatal("Cannot import synthetic signer: %s",result.error().message.c_str());}return std::move(*result);
}
struct Router {
  QTcpServer server;QPointer<QTcpSocket> peer;QByteArray bytes;qsizetype offset=1;QString failure;
  Router(){QObject::connect(&server,&QTcpServer::newConnection,&server,[this]{if(peer){failure="Unexpected second client";return;}peer=server.nextPendingConnection();QObject::connect(peer,&QTcpSocket::readyRead,&server,[this]{collect();});collect();});}
  ~Router(){QObject::disconnect(&server,nullptr,&server,nullptr);if(peer){QObject::disconnect(peer,nullptr,&server,nullptr);peer->abort();}}
  void collect(){const auto n=peer->bytesAvailable();if(n<0||n>131077-bytes.size()){failure="Unbounded owned router input";peer->abort();return;}bytes+=peer->read(n);}
  bool listen(bool ipv6=false){return server.listen(ipv6?QHostAddress::LocalHostIPv6:QHostAddress::LocalHost,0);}
  Channel::Options options(int budget=3000)const{return {server.serverAddress(),server.serverPort(),"2.13.0",false,budget};}
  bool send(i2p::View data){return peer&&peer->write(reinterpret_cast<const char*>(data.data()),static_cast<qint64>(data.size()))==static_cast<qint64>(data.size());}
  std::optional<cp::Frame> next()const{if(bytes.size()-offset<5){return std::nullopt;}const auto* at=reinterpret_cast<const cp::Byte*>(bytes.constData()+offset);std::uint32_t n=0;for(unsigned i=0;i<4;++i){n=(n<<8)|at[i];}if(n>cp::MaximumPayloadBytes){qFatal("Unbounded actual client frame");}if(bytes.size()-offset<5+static_cast<qsizetype>(n)){return std::nullopt;}auto decoded=cp::decodeFrame(cp::View(at,n+5));if(!decoded){qFatal("Malformed client frame: %s",decoded.error().message.c_str());}return std::move(*decoded);}
  cp::Frame take(){auto frame=next();if(!frame){qFatal("Missing actual client frame");}offset+=5+static_cast<qsizetype>(frame->payload.size());return std::move(*frame);}
  bool status(std::uint32_t nonce,std::uint32_t message,cp::Byte code,std::uint16_t session=7){auto data=cp::encodeMessageStatus({session,message,code,0,nonce});return data&&send(*data);}
  bool lease(std::uint64_t expiry=Now+600000){cp::RequestedLease l;l.gateway.fill(0x51);l.tunnelId=33;l.expiresMilliseconds=expiry;auto data=cp::encodeLeaseRequest({7,{l}});return data&&send(*data);}
};
}

namespace d=i2p::dht;namespace provider=i2p::provider;
// The genuine worker SourcePermit acquires and validates the generated profile;
// the driver only consumes actual Ready and ACKs it. There is no grant setter.
class SourceDriver final:public QObject {
public:
  Channel& channel;provider::SourcePermit permit;d::Actor* actor=nullptr;bool hold=false;
  SourceDriver(std::shared_ptr<provider::ProfileSource> source,Channel& c):channel(c),permit(std::move(source),this){
    QObject::connect(&c,&Channel::sourceEffectRequested,this,[this]{if(permit.phase()==provider::SourcePermit::Phase::Idle){permit.request();}});
  }
  ~SourceDriver()override{actor=nullptr;if(permit.phase()==provider::SourcePermit::Phase::Executing){permit.acknowledge();}permit.stop();permit.join();}
  void release(){hold=false;drain();if(actor){actor->resumeAuthorizedInbound();}}
  void drain(){
    if(hold||permit.phase()!=provider::SourcePermit::Phase::Ready){return;}auto ready=permit.take();if(!ready){if(actor){actor->resumeAuthorizedInbound();}return;}
    channel.resumeAuthorizedEffects();if(actor){actor->resumeAuthorizedInbound();}permit.acknowledge();
  }
  bool event(QEvent* e)override{
    if(e->type()!=provider::SourcePermit::wakeEvent()){return QObject::event(e);}
    drain();if(permit.phase()==provider::SourcePermit::Phase::Idle&&channel.sourceEffectsPending()){permit.request();}return true;
  }
};
class InboundActorTests final:public QObject {
  Q_OBJECT
private slots:
  void readsMetainfoFromTheExpectedSignedDestination_data() {
    QTest::addColumn<bool>("peerReplies");
    QTest::addColumn<int>("peerFallback");
    QTest::newRow("azureus-only")<<false<<0;
    QTest::newRow("with-peer-replies")<<true<<0;
#if defined(BIGLYBTC_TEST_LIVE_I2P_BRIDGE)
    QTest::newRow("signed-peer-fallback-can-be-revoked")<<true<<1;
    QTest::newRow("signed-peer-fallback-uses-owned-stream")<<true<<2;
#endif
  }
  void readsMetainfoFromTheExpectedSignedDestination() {
    QFETCH(bool,peerReplies);
#if defined(BIGLYBTC_TEST_LIVE_I2P_BRIDGE)
    QFETCH(int,peerFallback);
#endif
    owned_i2p_test::Fixture fixture;
    auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);
    QVERIFY(source);
    auto storage=(*source)->prepareStorage();
    QVERIFY(storage);
    Router router;
    QVERIFY(router.listen());
    Channel channel;
    QVERIFY(channel.bindEffectAuthority((*source)->effectAuthority()));
    SourceDriver driver(*source,channel);
    QVERIFY(channel.begin(router.options()));
    QTRY_VERIFY(router.next());
    QCOMPARE(router.take().type,cp::GetDateType);
    const auto date=cp::encodeMessage(cp::SetDate{Now,std::string("2.13.0")});
    QVERIFY(date&&router.send(*date));
    QTRY_VERIFY(channel.routerDate());
    auto identity=(*source)->takeIdentity();
    QVERIFY(identity);
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);
    driver.hold=true;
    QVERIFY(driver.permit.request());
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    {
      QVERIFY(driver.permit.take());
      const auto ack=qScopeGuard([&]{driver.permit.acknowledge();});
      QVERIFY(channel.createLeaseSession(std::move(*identity),{{"i2cp.fastReceive","true"}},Now));
    }
    driver.release();
    QTRY_VERIFY(router.next());
    QCOMPARE(router.take().type,cp::CreateSessionType);
    const auto created=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});
    QVERIFY(created&&router.send(*created));
    QVERIFY(router.lease());
    QTRY_VERIFY(router.next());
    QVERIFY(cp::decodeCreateLeaseSet2(router.take()));
    QTRY_VERIFY(channel.leaseSetSubmission());

    const auto remote=signer("dsa");
    const auto foreign=signer("ed25519");
    const auto local=d::makeNodeId((*source)->destination().hash,10000,i2p::Bytes(14,0x31));
    const auto remoteId=d::makeNodeId(remote.destination()->hash,10002,i2p::Bytes(14,0x32));
    const auto foreignId=d::makeNodeId(foreign.destination()->hash,10002,i2p::Bytes(14,0x33));
    QVERIFY(local&&remoteId&&foreignId);
    const d::Contact peer{*remoteId,remote.destination()->hash,10002,*remote.destination()};
    d::Actor actor(channel);
    driver.actor=&actor;
    const auto detach=qScopeGuard([&]{driver.actor=nullptr;});
    d::Actor::Options options{*local,10000,{peer},3,peerReplies};
    options.azureusValues=true;
    options.azureusReplicas=true;
    const d::AzureusBridgeMapping mapping{{'k',0xff},{0x1,0x0,0x3}};
    std::size_t relayCalls=0;
    QVERIFY(actor.begin(options,{},{},[&](const d::AzureusBridgeMapping& delivered) {
      ++relayCalls;
      return delivered.key==mapping.key&&delivered.value==mapping.value;
    }));
    QTRY_VERIFY(actor.inboundEnabled());

    d::Id versionKey{};
    versionKey.fill(0x72);
    const auto lookup=actor.lookupAzureusValues(versionKey,{4,0},3000);
    QVERIFY(lookup);
    QTRY_VERIFY(router.next());
    const auto outgoing=cp::decodeDhtSendDatagram(router.take());
    QVERIFY(outgoing&&outgoing->recipient.wire==peer.destination->wire);
    const auto muxed=cp::decodeDhtMuxDatagram(outgoing->payload);
    QVERIFY(muxed&&muxed->protocol==17);
    const auto signedQuery=i2p::decode1(muxed->datagram);
    QVERIFY(signedQuery);
    const auto find=d::decode(signedQuery->payload);
    QVERIFY(find&&find->method==d::Method::AzureusFindValue);
    d::Message hit;
    hit.kind=d::Kind::Reply;
    hit.id=*remoteId;
    hit.transaction=find->transaction;
    hit.method=d::Method::AzureusFindValue;
    d::AzureusValue version;
    version.bytes={0x31,0x32};
    hit.azureus=d::AzureusMessage{100,0,d::AzureusValueHit{{version}}};
    const auto encodedHit=d::encode(hit);
    QVERIFY(encodedHit);
    const auto raw=cp::encodeDhtMuxDatagram({18,10002,10001,*encodedHit},cp::GzipMode::Deflate);
    QVERIFY(raw);
    const auto hitPacket=cp::encodeMessagePayload({7,950,*raw});
    QVERIFY(hitPacket&&router.send(*hitPacket));
    QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
    const auto discovery=actor.observation();
    QCOMPARE(discovery.operation,*lookup);
    QCOMPARE(discovery.azureusReporters.size(),std::size_t(1));
    QCOMPARE(discovery.azureusReporters.front().valueIndexes,(std::vector<std::size_t>{0}));
    const auto& reporter=discovery.azureusReporters.front().contact;
    QVERIFY(reporter.destination&&reporter.destination->wire==peer.destination->wire);

    d::Id handler{},key{};
    handler.fill(0xa3);
    key.fill(0x51);
    driver.hold=true;
    const auto operation=actor.readAzureusMetainfo(reporter,handler,key,15000);
    QVERIFY(operation);
    QTest::qWait(100);
    QVERIFY(!router.next());
    driver.release();
    const auto takeRead=[&]()->std::optional<d::AzureusReadPacket> {
      const auto packet=cp::decodeDhtSendDatagram(router.take());
      if (!packet||packet->recipient.wire!=peer.destination->wire||packet->skipLeaseSet) { return {}; }
      const auto mux=cp::decodeDhtMuxDatagram(packet->payload);
      if (!mux||mux->protocol!=17||mux->fromPort!=10000||mux->toPort!=10002) { return {}; }
      const auto localSigned=i2p::decode1(mux->datagram);
      if (!localSigned||localSigned->sender.wire!=(*source)->destination().wire) { return {}; }
      const auto decoded=d::decode(localSigned->payload);
      if (!decoded||!decoded->azureus||decoded->method!=d::Method::AzureusData) { return {}; }
      return std::get<d::AzureusReadPacket>(decoded->azureus->payload);
    };
    QTRY_VERIFY(router.next());
    const auto first=takeRead();
    QVERIFY(first&&first->handler==handler&&first->key==key&&first->start==0&&first->length==0);
    const auto sendSigned=[&](const i2p::ClientIdentity& signer,d::Message message,std::uint8_t serial) {
      message.transaction={serial,1,2,3};
      const auto query=d::encode(message);
      QVERIFY(query);
      const auto signedReply=i2p::encode1(signer.destination()->wire,signer.signingPrivateKey(),*query);
      QVERIFY(signedReply);
      const auto mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedReply},cp::GzipMode::Deflate);
      QVERIFY(mux);
      const auto packet=cp::encodeMessagePayload({7,1000U+serial,*mux});
      QVERIFY(packet&&router.send(*packet));
    };
    const auto send=[&](const i2p::ClientIdentity& signer,const d::Id& id,d::AzureusReadPacket data,std::uint8_t serial) {
      d::Message message;
      message.id=id;
      message.method=d::Method::AzureusData;
      message.wakeRequested=true;
      message.azureus=d::AzureusMessage{100,0,std::move(data)};
      sendSigned(signer,std::move(message),serial);
    };
    auto part=*first;
    part.type=d::AzureusReadPacketType::Reply;
    part.length=part.total=6;
    part.fragment={0x41,0xff,0x42,0x43,0x44,0x45};
    send(foreign,*foreignId,part,1);
    part.connection^=1;
    send(remote,*remoteId,part,2);
    part.connection^=1;
    part.start=3;part.length=3;part.fragment={0x43,0x44,0x45};
    send(remote,*remoteId,part,3);
    part.start=2;part.length=2;part.fragment={0x7f,0x7f};
    send(remote,*remoteId,part,4);
    QTest::qWait(100);
    QCOMPARE(actor.metainfoObservation().phase,d::Phase::Running);
    QVERIFY(actor.metainfoObservation().data.empty());
    QTRY_VERIFY_WITH_TIMEOUT(router.next(),6500);
    const auto retry=takeRead();
    QVERIFY(retry&&retry->connection==first->connection&&retry->start==0&&retry->length==3);
    part.start=0;part.length=3;part.fragment={0x41,0xff,0x42};
    send(remote,*remoteId,part,5);
    QTRY_COMPARE(actor.metainfoObservation().phase,d::Phase::Complete);
    const auto result=actor.metainfoObservation();
    QCOMPARE(result.operation,*operation);
    QCOMPARE(result.data,(i2p::Bytes{0x41,0xff,0x42,0x43,0x44,0x45}));

    const auto cancelled=actor.readAzureusMetainfo(peer,handler,key,3000);
    QVERIFY(cancelled&&*cancelled!=*operation&&actor.cancel(*cancelled));
    send(remote,*remoteId,part,6);
    QTest::qWait(100);
    QCOMPARE(actor.metainfoObservation().phase,d::Phase::Cancelled);
    QVERIFY(actor.metainfoObservation().data.empty());

    const auto mappingWire=d::encodeAzureusBridgeRequest(mapping);
    QVERIFY(mappingWire);
    const auto reading=actor.readAzureusBridge(peer,mapping,5000);
    QVERIFY(reading);
    QTRY_VERIFY(router.next());
    const auto relay=takeRead();
    QVERIFY(relay&&relay->handler==d::AzureusBridgeTransferHandler&&relay->bridgeRequest==*mappingWire);
    const i2p::Bytes accepted{'d','1',':','a','i','1','e','e'};
    auto relayReply=*relay;
    relayReply.type=d::AzureusReadPacketType::Reply;
    relayReply.fragment=accepted;
    relayReply.length=relayReply.total=static_cast<std::int32_t>(accepted.size());
    auto other=mapping;
    other.value.front()^=1;
    const auto otherWire=d::encodeAzureusBridgeRequest(other);
    QVERIFY(otherWire);
    relayReply.bridgeRequest=*otherWire;
    send(remote,*remoteId,relayReply,21);
    QTest::qWait(100);
    QCOMPARE(actor.metainfoObservation().phase,d::Phase::Running);
    relayReply.bridgeRequest=*mappingWire;
    send(remote,*remoteId,relayReply,22);
    QTRY_COMPARE(actor.metainfoObservation().phase,d::Phase::Complete);
    QCOMPARE(actor.metainfoObservation().operation,*reading);
    QCOMPARE(actor.metainfoObservation().data,accepted);
    QCOMPARE(relayCalls,std::size_t(0));

    send(remote,*remoteId,*relay,23);
    QTRY_VERIFY(router.next());
    const auto unknownMapping=takeRead();
    const i2p::Bytes denied{'d','1',':','a','i','0','e','e'};
    QVERIFY(unknownMapping&&unknownMapping->fragment==denied);
    QCOMPARE(relayCalls,std::size_t(0));

    const QByteArrayView applicationKey(reinterpret_cast<const char*>(mapping.key.data()),mapping.key.size());
    const auto hash=QCryptographicHash::hash(applicationKey,QCryptographicHash::Sha1);
    d::Id relayKey{};
    std::ranges::copy(hash,relayKey.begin());
    const auto wall=QDateTime::currentMSecsSinceEpoch();
    d::Message lookupForStore;
    lookupForStore.id=*remoteId;
    lookupForStore.method=d::Method::AzureusFindValue;
    lookupForStore.wakeRequested=true;
    lookupForStore.azureus=d::AzureusMessage{100,0,d::AzureusFindValue{relayKey,4,0,wall}};
    const auto takeControlReply=[&]()->std::optional<d::Message> {
      const auto packet=cp::decodeDhtSendDatagram(router.take());
      if (!packet||packet->recipient.wire!=remote.destination()->wire) { return {}; }
      const auto mux=cp::decodeDhtMuxDatagram(packet->payload);
      if (!mux||mux->protocol!=18) { return {}; }
      const auto decoded=d::decode(mux->datagram);
      return decoded?std::optional{*decoded}:std::nullopt;
    };
    sendSigned(remote,lookupForStore,25);
    QTRY_VERIFY(router.next());
    const auto target=takeControlReply();
    QVERIFY(target&&target->method==d::Method::AzureusFindValue&&target->token.size()==8);
    d::AzureusValue relayValue;
    relayValue.created=wall;
    relayValue.flags=0x10;
    relayValue.bytes=mapping.value;
    d::Message store=lookupForStore;
    store.method=d::Method::AzureusStore;
    store.token=target->token;
    store.azureus=d::AzureusMessage{100,0,d::AzureusStore{{{relayKey,{relayValue}}},wall}};
    sendSigned(remote,store,26);
    QTRY_VERIFY(router.next());
    const auto stored=takeControlReply();
    QVERIFY(stored&&stored->method==d::Method::AzureusStore);

    send(remote,*remoteId,*relay,27);
    QTRY_VERIFY(router.next());
    const auto acknowledged=takeRead();
    QVERIFY(acknowledged&&acknowledged->type==d::AzureusReadPacketType::Reply&&
        acknowledged->bridgeRequest==*mappingWire&&acknowledged->fragment==accepted);
    auto refused=*relay;
    refused.bridgeRequest=*otherWire;
    ++refused.connection;
    send(remote,*remoteId,refused,24);
    QTRY_VERIFY(router.next());
    const auto rejection=takeRead();
    QVERIFY(rejection&&rejection->connection==refused.connection&&rejection->fragment==denied);
    QCOMPARE(relayCalls,std::size_t(1));

#if defined(BIGLYBTC_TEST_LIVE_I2P_BRIDGE)
    namespace search=biglybtc::search;
    QFile seedFile(QString::fromUtf8(BIGLYBTC_I2P_TEST_KEYS_DIR)+QStringLiteral("/../subscription-seed-reference.dat"));
    QVERIFY(seedFile.open(QIODevice::ReadOnly));
    const auto seedFixture=biglybtc::core::Document::parse(seedFile.readAll().toStdString());
    QVERIFY(seedFixture&&seedFixture->find("i2p"));
    const auto& saved=*seedFixture->find("i2p");
    const auto config=biglybtc::core::Document::parse(std::string(saved.find("config")->bytes));
    QVERIFY(config&&config->find("subs")&&config->find("subs")->children.size()==1);
    const auto& row=config->find("subs")->children.front();
    const auto fixtureSeed=search::makeSubscriptionSeed(row,std::string(saved.find("payload")->bytes),1000);
    QVERIFY(fixtureSeed&&fixtureSeed->presence&&fixtureSeed->anonymous);
    const auto& signedVersion=*fixtureSeed->presence;
    const auto signedWire=search::encodeSubscriptionPresence(signedVersion,501);
    const auto encodedMetainfo=search::subscriptionSeedDdbResponse(*fixtureSeed);
    QVERIFY(signedWire&&encodedMetainfo);
    if (peerFallback==2) {
      bool enabled=false;
      QTRY_VERIFY(enabled||(enabled=channel.enableStreamManager({})));
    }
    unsigned retiredStreams=0;
    std::optional<provider::SubscriptionVersionRead> readerHolder;
    if (peerFallback) {
      readerHolder.emplace(actor,provider::SubscriptionVersionRead::PeerRoute{channel,6881,6881,
          [&](std::uint64_t operation){
            ++retiredStreams;
            channel.cancelStream(operation);
            channel.releaseStream(operation);
          }});
    } else {
      readerHolder.emplace(actor);
    }
    auto& reader=*readerHolder;
    const auto publicKey=std::string(row.find("public_key")->bytes);
    const auto associationDhtKey=search::subscriptionAssociationDhtKey(fixture.hash);
    QVERIFY(associationDhtKey);
    d::Id associationKey{};
    std::ranges::copy(*associationDhtKey,associationKey.begin());
    search::SubscriptionAssociationHint firstHint;
    constexpr std::string_view versionPrefix="subscription:publish:";
    const auto sid=QByteArray::fromHex(QByteArray::fromStdString(signedVersion.applicationKey).mid(versionPrefix.size(),20));
    QCOMPARE(sid.size(),static_cast<qsizetype>(firstHint.shortId.size()));
    std::copy_n(sid.cbegin(),firstHint.shortId.size(),firstHint.shortId.begin());
    firstHint.version=signedVersion.version;
    const auto associationValue=[](const search::SubscriptionAssociationHint& hint) {
      d::AzureusValue value;
      if (const auto wire=search::encodeSubscriptionAssociationHint(hint)) { value.bytes.assign(wire->begin(),wire->end()); }
      return value;
    };
    if (!peerReplies) {
      provider::SubscriptionAssociationRead initial(actor);
      QVERIFY(initial.start(associationKey,5000));
      QVERIFY(!initial.start(associationKey,5000));
      QTRY_VERIFY(router.next());
      const auto packet=cp::decodeDhtSendDatagram(router.take());
      QVERIFY(packet&&packet->recipient.wire==peer.destination->wire);
      const auto mux=cp::decodeDhtMuxDatagram(packet->payload);
      QVERIFY(mux&&mux->protocol==17);
      const auto signedPacket=i2p::decode1(mux->datagram);
      QVERIFY(signedPacket);
      const auto request=d::decode(signedPacket->payload);
      QVERIFY(request&&request->azureus&&request->method==d::Method::AzureusFindValue);
      const auto* lookup=std::get_if<d::AzureusFindValue>(&request->azureus->payload);
      QVERIFY(lookup&&lookup->key==associationKey&&lookup->maximum==30&&lookup->flags==0);
      auto newer=firstHint;
      ++newer.version;
      auto another=firstHint;
      another.shortId.front()^=1;
      d::AzureusValue malformed;
      malformed.bytes={0x41,0x42};
      hit.transaction=request->transaction;
      hit.azureus=d::AzureusMessage{100,0,d::AzureusValueHit{{malformed,associationValue(firstHint),
          associationValue(newer),associationValue(another)}}};
      const auto encoded=d::encode(hit);
      QVERIFY(encoded);
      const auto response=cp::encodeDhtMuxDatagram({18,10002,10001,*encoded},cp::GzipMode::Deflate);
      QVERIFY(response);
      const auto frame=cp::encodeMessagePayload({7,973,*response});
      QVERIFY(frame&&router.send(*frame));
      QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
      initial.advance();
      const auto found=initial.take();
      QVERIFY(found&&found->size()==2&&found->front()==firstHint&&found->back()==another);
      QVERIFY(!initial.take());
      QVERIFY(initial.start(associationKey,5000));
      initial.cancel();
      QCOMPARE(actor.observation().phase,d::Phase::Cancelled);
      QVERIFY(!initial.take());
    }
    QVERIFY(reader.startFromAssociation(publicKey,signedVersion.version-1,associationKey,
        provider::SubscriptionVersionRead::Clock::now()+std::chrono::seconds(10)));
    QTRY_VERIFY(router.next());
    const auto associationRequest=cp::decodeDhtSendDatagram(router.take());
    QVERIFY(associationRequest&&associationRequest->recipient.wire==peer.destination->wire);
    const auto associationMux=cp::decodeDhtMuxDatagram(associationRequest->payload);
    QVERIFY(associationMux&&associationMux->protocol==17);
    const auto signedAssociation=i2p::decode1(associationMux->datagram);
    QVERIFY(signedAssociation);
    const auto findAssociation=d::decode(signedAssociation->payload);
    QVERIFY(findAssociation&&findAssociation->azureus&&findAssociation->method==d::Method::AzureusFindValue);
    const auto* association=std::get_if<d::AzureusFindValue>(&findAssociation->azureus->payload);
    QVERIFY(association&&association->key==associationKey);
    auto hint=firstHint;
    hint.version+=10;
    hint.shortId[0]^=1;
    hit.transaction=findAssociation->transaction;
    hit.azureus=d::AzureusMessage{100,0,d::AzureusValueHit{{associationValue(hint),associationValue(firstHint)}}};
    const auto associations=d::encode(hit);
    QVERIFY(associations);
    const auto associationResponse=cp::encodeDhtMuxDatagram({18,10002,10001,*associations},cp::GzipMode::Deflate);
    QVERIFY(associationResponse);
    const auto associationPacket=cp::encodeMessagePayload({7,974,*associationResponse});
    QVERIFY(associationPacket&&router.send(*associationPacket));
    QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
    reader.advance();
    QTRY_VERIFY(router.next());
    const auto signedRequest=cp::decodeDhtSendDatagram(router.take());
    QVERIFY(signedRequest&&signedRequest->recipient.wire==peer.destination->wire);
    const auto requestMux=cp::decodeDhtMuxDatagram(signedRequest->payload);
    QVERIFY(requestMux&&requestMux->protocol==17);
    const auto signedFind=i2p::decode1(requestMux->datagram);
    QVERIFY(signedFind);
    const auto findVersion=d::decode(signedFind->payload);
    QVERIFY(findVersion&&findVersion->azureus&&findVersion->method==d::Method::AzureusFindValue);
    const auto* request=std::get_if<d::AzureusFindValue>(&findVersion->azureus->payload);
    QVERIFY(request&&std::equal(request->key.begin(),request->key.end(),signedVersion.dhtKey.begin(),[](auto a,char b) {
      return a==static_cast<unsigned char>(b);
    }));
    hit.transaction=findVersion->transaction;
    version.bytes.assign(signedWire->begin(),signedWire->end());
    d::AzureusValue unsignedVersion;
    unsignedVersion.bytes={0x41,0x42};
    hit.azureus=d::AzureusMessage{100,0,d::AzureusValueHit{{unsignedVersion,version}}};
    const auto response=d::encode(hit);
    QVERIFY(response);
    const auto responseMux=cp::encodeDhtMuxDatagram({18,10002,10001,*response},cp::GzipMode::Deflate);
    QVERIFY(responseMux);
    const auto responsePacket=cp::encodeMessagePayload({7,975,*responseMux});
    QVERIFY(responsePacket&&router.send(*responsePacket));
    QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
    reader.advance();
    QTRY_VERIFY(router.next());
    const auto dataRequest=takeRead();
    QVERIFY(dataRequest&&std::equal(dataRequest->key.begin(),dataRequest->key.end(),fixtureSeed->lookupKey.begin(),[](auto a,char b) {
      return a==static_cast<unsigned char>(b);
    }));
    auto data=*dataRequest;
    data.type=d::AzureusReadPacketType::Reply;
    if (peerFallback) {
      data.length=data.total=1;
      data.fragment={0};
    } else {
      data.length=data.total=static_cast<std::int32_t>(encodedMetainfo->size());
      data.fragment.assign(encodedMetainfo->begin(),encodedMetainfo->end());
    }
    send(remote,*remoteId,std::move(data),11);
    QTRY_COMPARE(actor.metainfoObservation().phase,d::Phase::Complete);
    reader.advance();
    if (peerFallback) {
      const auto takeQuery=[&]()->std::optional<d::Message> {
        const auto packet=cp::decodeDhtSendDatagram(router.take());
        if (!packet||packet->recipient.wire!=remote.destination()->wire) { return {}; }
        const auto mux=cp::decodeDhtMuxDatagram(packet->payload);
        if (!mux||mux->protocol!=17) { return {}; }
        const auto wrapped=i2p::decode1(mux->datagram);
        if (!wrapped) { return {}; }
        const auto message=d::decode(wrapped->payload);
        return message?std::optional{*message}:std::nullopt;
      };
      const auto reply=[&](d::Message answer,unsigned id) {
        const auto wire=d::encode(answer);
        QVERIFY(wire);
        const auto mux=cp::encodeDhtMuxDatagram({18,10002,10001,*wire},cp::GzipMode::Deflate);
        QVERIFY(mux);
        const auto packet=cp::encodeMessagePayload({7,id,*mux});
        QVERIFY(packet&&router.send(*packet));
      };

      QTRY_VERIFY(router.next());
      const auto searchTorrent=takeQuery();
      QVERIFY(searchTorrent&&searchTorrent->azureus&&searchTorrent->method==d::Method::AzureusFindValue);
      const auto publication=QByteArrayView(signedVersion.publicationHash.data(),signedVersion.publicationHash.size());
      const auto digest=QCryptographicHash::hash(publication,QCryptographicHash::Sha1);
      const auto* torrentRequest=std::get_if<d::AzureusFindValue>(&searchTorrent->azureus->payload);
      QVERIFY(torrentRequest&&std::ranges::equal(digest,torrentRequest->key,[](char a,auto b){
        return static_cast<unsigned char>(a)==b;
      }));
      hit.transaction=searchTorrent->transaction;
      hit.azureus=d::AzureusMessage{100,0,std::vector<d::AzureusContact>{}};
      reply(hit,1100);
      QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
      reader.advance();

      QTRY_VERIFY(router.next());
      const auto searchPeer=takeQuery();
      QVERIFY(searchPeer&&searchPeer->method==d::Method::GetPeers);
      QVERIFY(std::ranges::equal(signedVersion.publicationHash,searchPeer->target,[](char a,auto b){
        return static_cast<unsigned char>(a)==b;
      }));
      d::Message peerReply;
      peerReply.kind=d::Kind::Reply;peerReply.id=*remoteId;peerReply.transaction=searchPeer->transaction;
      peerReply.hasPeers=true;peerReply.peers={{(*source)->destination().hash,true},{remote.destination()->hash,true}};
      reply(peerReply,1101);
      QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
      reader.advance();
      QVERIFY(reader.active());
      reader.advance();

      QTRY_VERIFY(router.next());
      const auto peerLookup=cp::decodeHostLookup(router.take());
      QVERIFY(peerLookup&&peerLookup->hash==remote.destination()->hash);
      const auto resolved=cp::encodeHostReply({7,peerLookup->request,0,*remote.destination()});
      QVERIFY(resolved);
      if (peerFallback==1) {
        reader.cancel();
        QVERIFY(router.send(*resolved));
        QTest::qWait(100);
        reader.advance();
        QVERIFY(!reader.active()&&!reader.take()&&!router.next());
        QCOMPARE(retiredStreams,0U);
      } else {
        namespace stream=i2p::streaming;
        QVERIFY(router.send(*resolved));
        QTRY_VERIFY(channel.destinationLookupObservation(peerLookup->request)
            &&channel.destinationLookupObservation(peerLookup->request)->phase==Channel::LookupPhase::Resolved);
        reader.advance();

        const auto takeStreaming=[&]()->std::optional<stream::Packet> {
          if (!router.next()) { return {}; }
          const auto packet=cp::decodeSendDatagram(router.take());
          if (!packet||packet->recipient.wire!=remote.destination()->wire) { return {}; }
          const auto mux=stream::decodeMux(packet->payload);
          if (!mux||mux->fromPort!=6881||mux->toPort!=6881) { return {}; }
          const auto decoded=stream::decode(mux->packet,(*source)->destination());
          return decoded?std::optional{*decoded}:std::nullopt;
        };
        const auto sendStreaming=[&](stream::Packet packet,unsigned id) {
          const auto authenticated=stream::encode(packet,remote);
          QVERIFY(authenticated);
          const auto multiplexed=stream::encodeMux({6881,6881,*authenticated});
          QVERIFY(multiplexed);
          const auto inbound=cp::encodeMessagePayload({7,id,*multiplexed});
          QVERIFY(inbound&&router.send(*inbound));
        };
        std::optional<stream::Packet> syn;
        QTRY_VERIFY(syn||(syn=takeStreaming()));
        QVERIFY((syn->flags&stream::Syn)&&syn->receive!=0);
        stream::Packet response;
        response.send=syn->receive;response.receive=301;
        response.flags=stream::Syn|stream::From|stream::Signature|stream::MaxSize;
        response.from=*remote.destination();
        response.maxSize=stream::DefaultSegment;
        sendStreaming(response,1102);

        const auto payload=[&]()->std::optional<stream::Packet> {
          reader.advance();
          const auto outgoing=takeStreaming();
          return outgoing&&!outgoing->payload.empty()?outgoing:std::nullopt;
        };
        std::optional<stream::Packet> handshake;
        QTRY_VERIFY(handshake||(handshake=payload()));
        const std::string hello(handshake->payload.begin(),handshake->payload.end());
        QVERIFY(hello.size()==68&&hello.substr(1,19)=="BitTorrent protocol");
        QCOMPARE(hello.substr(28,20),std::string(signedVersion.publicationHash.data(),20));

        const auto appendExtended=[](std::string& wire,char extension,std::string_view body) {
          std::array<char,4> prefix{};
          qToBigEndian(static_cast<quint32>(body.size()+2),prefix.data());
          wire.append(prefix.data(),prefix.size());
          wire+=char(20);
          wire+=extension;
          wire+=body;
        };
        const auto torrent=biglybtc::core::Document::parse(fixtureSeed->metainfo);
        QVERIFY(torrent&&torrent->find("info"));
        const auto* info=torrent->find("info");
        const auto rawInfo=torrent->originalBytes().substr(info->begin,info->end-info->begin);

        std::string replyWire=hello.substr(0,48)+std::string(20,'P');
        appendExtended(replyWire,0,"d1:md11:ut_metadatai3ee13:metadata_sizei"+std::to_string(rawInfo.size())+"ee");
        response.sequence=1;response.ackThrough=handshake->sequence;
        response.flags=stream::Signature;response.from.reset();response.maxSize=0;
        response.payload.assign(replyWire.begin(),replyWire.end());
        sendStreaming(response,1103);

        std::optional<stream::Packet> request;
        const auto acquireRequest=[&] {
          const auto sent=payload();
          if (!sent) { return false; }
          const std::string data(sent->payload.begin(),sent->payload.end());
          if (data.find("d8:msg_typei0e5:piecei0ee")==std::string::npos) { return false; }
          request=sent;
          return true;
        };
        QTRY_VERIFY(request||acquireRequest());
        std::string piece;
        appendExtended(piece,1,"d8:msg_typei1e5:piecei0e10:total_sizei"+std::to_string(rawInfo.size())+"ee"+rawInfo);
        response.sequence=2;response.ackThrough=request->sequence;
        response.payload.assign(piece.begin(),piece.end());
        sendStreaming(response,1104);

        const auto done=[&] { reader.advance();return !reader.active(); };
        QTRY_VERIFY(done());
        const auto metadata=reader.take();
        QVERIFY(metadata&&metadata->presence.publicationHash==signedVersion.publicationHash);
        const auto received=biglybtc::core::Document::parse(metadata->metainfo);
        QVERIFY(received&&received->find("info"));
        QCOMPARE(received->originalBytes().substr(received->find("info")->begin,
            received->find("info")->end-received->find("info")->begin),rawInfo);
        QCOMPARE(retiredStreams,1U);
        QTRY_COMPARE(channel.streamManagerObservation().streams,std::size_t(0));
      }
      actor.close();
      return;
    }
    const auto acquired=reader.take();
    QVERIFY(acquired&&!reader.active());
    QCOMPARE(acquired->presence.publicationHash,signedVersion.publicationHash);
    QCOMPARE(acquired->metainfo,fixtureSeed->metainfo);
#endif
    actor.close();
  }
  void recentTransactionWindowBoundsCollisionsAndRecoversWithoutIdWrap(){
    using History=d::detail::TransactionHistory;History history;
    const auto id=[](std::uint64_t value){History::Id result{};for(auto& byte:result){byte=static_cast<std::uint8_t>(value);value>>=8;}return result;};
    QVERIFY(history.advance(1000));QVERIFY(history.remember(id(1),1000));
    QVERIFY(!history.remember(id(1),1000+History::RetentionMilliseconds-1));
    QCOMPARE(history.size(),std::size_t(1));
    QVERIFY(history.advance(1000+History::RetentionMilliseconds));QVERIFY(history.remember(id(1),1000+History::RetentionMilliseconds));
    History full;for(std::size_t n=0;n<History::Capacity;++n){QVERIFY(full.remember(id(n),5000));}
    QVERIFY(!full.available());QCOMPARE(full.size(),History::Capacity);QVERIFY(full.earliestExpiry());
    const auto wake=*full.earliestExpiry();QCOMPARE(wake,std::int64_t(5000+History::RetentionMilliseconds));
    QCOMPARE(full.wakeup(wake-1),wake-1);QCOMPARE(full.wakeup(wake+1000),wake);
    QVERIFY(full.advance(wake-1));QVERIFY(!full.available());QVERIFY(!full.remember(id(History::Capacity),wake-1));
    QVERIFY(full.earliestExpiry()&&*full.earliestExpiry()==wake);
    QVERIFY(full.advance(wake));QVERIFY(full.available());QCOMPARE(full.size(),std::size_t(0));
    QCOMPARE(full.wakeup(wake+1000),wake+1000);
    QVERIFY(full.remember(id(History::Capacity),wake));QVERIFY(!full.advance(wake-1));
    QVERIFY(!full.advance(std::numeric_limits<std::int64_t>::max()));QCOMPARE(full.size(),std::size_t(1));
    QCOMPARE(d::detail::nextOperationId(1),std::uint64_t(2));
    QCOMPARE(d::detail::nextOperationId(std::numeric_limits<std::uint64_t>::max()-1),std::numeric_limits<std::uint64_t>::max());
    QCOMPARE(d::detail::nextOperationId(std::numeric_limits<std::uint64_t>::max()),std::uint64_t(0));QCOMPARE(d::detail::nextOperationId(0),std::uint64_t(0));
  }
  void actorPassesFormerLifetimeCapsAndRejectsLateCancelledReply(){
    owned_i2p_test::Fixture fixture;auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);auto storage=(*source)->prepareStorage();QVERIFY(storage);
    Router router;QVERIFY(router.listen());Channel channel;QVERIFY(channel.bindEffectAuthority((*source)->effectAuthority()));SourceDriver driver(*source,channel);
    QVERIFY(channel.begin(router.options()));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);
    auto date=cp::encodeMessage(cp::SetDate{Now,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());auto identity=(*source)->takeIdentity();QVERIFY(identity);
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    {QVERIFY(driver.permit.take());const auto ack=qScopeGuard([&]{driver.permit.acknowledge();});auto created=channel.createLeaseSession(std::move(*identity),{{"i2cp.fastReceive","true"}},Now);QVERIFY2(created,created?"":created.error().message.c_str());}
    driver.release();QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);auto ack=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(ack&&router.send(*ack));QTRY_VERIFY(channel.sessionId());
    QVERIFY(router.lease());QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
    auto remote=signer("dsa");d::Contact seed;seed.hash=remote.destination()->hash;seed.port=10002;seed.destination=*remote.destination();auto rid=d::makeNodeId(seed.hash,seed.port,i2p::Bytes(14,0x32));QVERIFY(rid);seed.id=*rid;
    auto lid=d::makeNodeId((*source)->destination().hash,10000,i2p::Bytes(14,0x31));QVERIFY(lid);d::Actor actor(channel);driver.actor=&actor;QVERIFY(actor.begin({*lid,10000,{seed},3}));const auto scope=channel.dhtScopeGeneration();
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    std::uint64_t first=0,previous=0,active=0;d::Id target{};target.fill(0x51);
    {QVERIFY(driver.permit.take());const auto release=qScopeGuard([&]{driver.permit.acknowledge();});
      // No Qt/network wait: only the first physical frame and last live RPC
      // survive. Intervening queued RPCs are locally cancelled in bounded slots.
      for(unsigned n=0;n<1100;++n){auto op=actor.lookupPeers(target,false,30000);QVERIFY(op);QVERIFY(*op>previous);if(!n){first=*op;}previous=*op;QVERIFY(actor.cancel(*op));QCOMPARE(actor.observation().phase,d::Phase::Cancelled);}
      auto op=actor.lookupPeers(target,false,30000);QVERIFY(op);active=*op;QVERIFY(active>previous);QVERIFY(!actor.cancel(first));QCOMPARE(actor.observation().phase,d::Phase::Running);QCOMPARE(channel.dhtScopeGeneration(),scope);
    }
    driver.release();std::array<d::Message,2> sent;
    for(auto& query:sent){QTRY_VERIFY(router.next());auto frame=cp::decodeDhtSendDatagram(router.take());QVERIFY(frame);auto mux=cp::decodeDhtMuxDatagram(frame->payload);QVERIFY(mux&&mux->protocol==17);auto signedQuery=i2p::decode1(mux->datagram);QVERIFY(signedQuery);auto decoded=d::decode(signedQuery->payload);QVERIFY(decoded&&decoded->method==d::Method::GetPeers&&decoded->target==target);query=std::move(*decoded);}
    QVERIFY(sent[0].transaction!=sent[1].transaction);
    d::Message answer;answer.kind=d::Kind::Reply;answer.id=seed.id;answer.transaction=sent[0].transaction;answer.hasNodes=true;auto payload=d::encode(answer);QVERIFY(payload);auto mux=cp::encodeDhtMuxDatagram({18,10002,10001,*payload},cp::GzipMode::Deflate);QVERIFY(mux);auto frame=cp::encodeMessagePayload({7,701,*mux});QVERIFY(frame&&router.send(*frame));
    QTRY_COMPARE(actor.observation().rejected,std::uint64_t(1));QCOMPARE(actor.observation().operation,active);QCOMPARE(actor.observation().phase,d::Phase::Running);
    answer.transaction=sent[1].transaction;payload=d::encode(answer);QVERIFY(payload);mux=cp::encodeDhtMuxDatagram({18,10002,10001,*payload},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,702,*mux});QVERIFY(frame&&router.send(*frame));
    QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);QCOMPARE(actor.observation().operation,active);QCOMPARE(actor.observation().replied,std::size_t(1));driver.actor=nullptr;actor.close();
  }
  void ownPendingPublicationKeepsLiveBridgeAndReplacementWatched_data(){
    QTest::addColumn<bool>("group");QTest::addColumn<int>("mutation");
    QTest::newRow("group-then-in-place")<<true<<0;
    QTest::newRow("group-then-atomic")<<true<<1;
    QTest::newRow("group-then-key")<<true<<2;
    QTest::newRow("group-then-lock")<<true<<3;
    QTest::newRow("strict-single-config")<<false<<0;
  }
  void ownPendingPublicationKeepsLiveBridgeAndReplacementWatched(){
#if !defined(BIGLYBTC_TEST_LIVE_I2P_BRIDGE)
    QSKIP("The optional private owner/real Bridge target is disabled; source-only tests remain active");
#else
    QFETCH(bool,group);QFETCH(int,mutation);namespace engine=biglybtc::engine;namespace storage=biglybtc::storage;
    owned_i2p_test::Fixture fixture;auto policy=engine::readNetworkPolicy(nullptr,{engine::NetworkMode::Normal});QVERIFY(policy);
    const auto pendingHash=biglybtc::core::TorrentHash::parse(std::string(20,'q'));QVERIFY(pendingHash);
    auto intent=engine::parseMagnetIntent("magnet:?xt=urn:btih:"+pendingHash->hex()+"&net=I2P",std::filesystem::path(fixture.payloadDirectory.path().toStdString())/"metadata-target",true,*policy,engine::MagnetNetwork::I2p);QVERIFY(intent);
    auto pending=engine::queuePendingMagnet(*fixture.lease,*intent,*policy,engine::MagnetNetwork::I2p);QVERIFY(pending);
    auto source=group?provider::ProfileSource::createSession(*fixture.lease):provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);
    std::shared_ptr<provider::ProfileSource> sibling;std::shared_ptr<provider::PendingMagnetSource> pendingSource;
    std::optional<engine::detail::ManagedStorage> preparedStorage;
    if(group){auto accepted=(*source)->prepareChild(fixture.hash);QVERIFY(accepted);sibling=*accepted;auto storage=sibling->prepareStorage();QVERIFY(storage);preparedStorage.emplace(std::move(*storage));auto acceptedPending=(*source)->preparePendingMagnet(*pending);QVERIFY(acceptedPending);pendingSource=*acceptedPending;}
    else{auto storage=(*source)->prepareStorage();QVERIFY(storage);preparedStorage.emplace(std::move(*storage));}
    const auto state=owned_i2p_test::read(fixture.state()),inventory=owned_i2p_test::read(fixture.path/"downloads.config"),key=owned_i2p_test::read(fixture.key);
    Router router;QVERIFY(router.listen());Channel channel;QVERIFY(channel.bindEffectAuthority((*source)->effectAuthority()));
    {SourceDriver driver(*source,channel);QVERIFY(channel.begin(router.options()));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);
      auto date=cp::encodeMessage(cp::SetDate{Now,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());auto identity=(*source)->takeIdentity();QVERIFY(identity);
      QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
      {QVERIFY(driver.permit.take());const auto ack=qScopeGuard([&]{driver.permit.acknowledge();});auto created=channel.createLeaseSession(std::move(*identity),{{"i2cp.fastReceive","true"}},Now);QVERIFY2(created,created?"":created.error().message.c_str());}
      driver.release();QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);auto ack=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(ack&&router.send(*ack));QTRY_VERIFY(channel.sessionId());
      QVERIFY(router.lease());QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
    } // The setup worker is joined before Bridge installs its own real permit.
    provider::Bridge bridge(*source,channel);std::future<std::expected<void,storage::Error>> work;
    const auto configPath=fixture.path/"biglybt.config";
    std::mutex savedMutex;std::condition_variable savedChanged;std::atomic_bool saved=false;bool allowPostcheck=false;
    // On any assertion return, release the worker's test barrier and stop the
    // Bridge Ready permit BEFORE a launch::async future can block destruction.
    const auto stopIo=[&]{{std::lock_guard lock(savedMutex);allowPostcheck=true;}savedChanged.notify_all();bridge.close();bridge.joinSource();if(work.valid()){work.wait();}};
    const auto close=qScopeGuard(stopIo);
    QVERIFY(bridge.begin({6881,6881},91));QTRY_COMPARE(bridge.observation().phase,provider::Bridge::Phase::Ready);
    const auto generation=bridge.observation().generation;QVERIFY(generation!=0);
    if(group){
      struct stat before{},after{};QVERIFY(::stat(configPath.c_str(),&before)==0);
      const int witness=::inotify_init1(IN_CLOEXEC|IN_NONBLOCK);QVERIFY(witness>=0);const auto closeWitness=qScopeGuard([&]{::close(witness);});
      QVERIFY(::inotify_add_watch(witness,configPath.c_str(),IN_MOVE_SELF|IN_DELETE_SELF|IN_ATTRIB)>=0);
      bool realRename=false;auto inside=provider::Bridge::Phase::Idle;
      // Await any capturing worker BEFORE this block's marker/descriptor die.
      // A consumed future is invalid, so normal completion keeps Bridge live.
      const auto groupWork=qScopeGuard([&]{if(work.valid()){stopIo();}});
      work=std::async(std::launch::async,[&]()->std::expected<void,storage::Error>{return (*source)->publishPendingMagnet(pending->hash,[&]()->std::expected<void,storage::Error>{
        auto cancelled=engine::cancelPendingMagnet(*fixture.lease,*pending);if(!cancelled){return cancelled;}
        std::array<char,4096> bytes{};const auto n=::read(witness,bytes.data(),bytes.size());
        if(n<static_cast<ssize_t>(sizeof(inotify_event))){return std::unexpected(storage::Error{storage::ErrorCode::Io,"No actual config rename watch event"});}
        for(std::size_t at=0;at<static_cast<std::size_t>(n);){
          if(static_cast<std::size_t>(n)-at<sizeof(inotify_event)){return std::unexpected(storage::Error{storage::ErrorCode::InvalidFormat,"Incomplete fixture watch event"});}
          inotify_event event{};std::memcpy(&event,bytes.data()+at,sizeof(event));
          if(event.len>static_cast<std::size_t>(n)-at-sizeof(event)){return std::unexpected(storage::Error{storage::ErrorCode::InvalidFormat,"Unbounded fixture watch event"});}
          realRename=realRename||bool(event.mask&IN_MOVE_SELF);at+=sizeof(event)+event.len;
        }
        saved.store(true,std::memory_order_release);savedChanged.notify_all();
        // Test-only bounded handoff models concurrent Host I/O and Qt watcher;
        // no Qt/SDK callback is invoked by this source-gate-owning worker.
        std::unique_lock lock(savedMutex);if(!savedChanged.wait_for(lock,std::chrono::seconds(5),[&]{return allowPostcheck;})){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Fixture watch handoff expired"});}return {};
      });});
      QTRY_VERIFY(saved.load(std::memory_order_acquire)||work.wait_for(std::chrono::seconds(0))==std::future_status::ready);
      QCoreApplication::processEvents(QEventLoop::AllEvents);
      QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall);
      QCoreApplication::processEvents(QEventLoop::AllEvents);inside=bridge.observation().phase;
      {std::lock_guard lock(savedMutex);allowPostcheck=true;}savedChanged.notify_all();
      QTRY_VERIFY(work.wait_for(std::chrono::seconds(0))==std::future_status::ready);const auto published=work.get();
      QVERIFY2(published,published?"":published.error().message.c_str());QVERIFY(saved.load(std::memory_order_acquire));QVERIFY(realRename);QCOMPARE(inside,provider::Bridge::Phase::Ready);
      QVERIFY(::stat(configPath.c_str(),&after)==0);QVERIFY(before.st_ino!=after.st_ino);QCOMPARE(before.st_dev,after.st_dev);
      QTRY_VERIFY((*source)->effectAuthority()->current());QCOMPARE(bridge.observation().phase,provider::Bridge::Phase::Ready);QCOMPARE(bridge.observation().generation,generation);
      work=std::async(std::launch::async,[&]()->std::expected<void,storage::Error>{auto current=(*source)->validate();if(!current){return current;}current=sibling->validate();if(!current){return current;}return pendingSource->release();});
      QTRY_VERIFY(work.wait_for(std::chrono::seconds(0))==std::future_status::ready);const auto validated=work.get();QVERIFY2(validated,validated?"":validated.error().message.c_str());QVERIFY(sibling->prepared());
      QCOMPARE(owned_i2p_test::read(fixture.state()),state);QCOMPARE(owned_i2p_test::read(fixture.path/"downloads.config"),inventory);QCOMPARE(owned_i2p_test::read(fixture.key),key);
      auto config=biglybtc::core::Document::parse(owned_i2p_test::read(configPath));QVERIFY(config);const auto* future=config->find("future");QVERIFY(future&&future->type==biglybtc::core::Node::Type::Bytes);QCOMPARE(std::string(future->bytes),std::string("x\0y",3));
    }
    work=std::async(std::launch::async,[&]()->std::expected<void,storage::Error>{
      if(mutation<=1){
        auto changed=storage::ConfigFile::load(*fixture.lease,"biglybt.config");if(!changed){return std::unexpected(changed.error());}if(!changed->document().replaceValue("future",owned_i2p_test::b("external-change"))){return std::unexpected(storage::Error{storage::ErrorCode::InvalidFormat,"Fixture external config edit"});}
        if(mutation==0){struct stat before{},after{};if(::stat(configPath.c_str(),&before)!=0){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Fixture config stat"});}owned_i2p_test::write(configPath,changed->document().serialize());if(::stat(configPath.c_str(),&after)!=0||before.st_ino!=after.st_ino){return std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Fixture inplace inode changed"});}}
        else{return changed->save(*fixture.lease);}
      }else if(mutation==2){auto changed=key;changed.back()^=1;owned_i2p_test::write(fixture.key,changed);}
      else{const auto lock=fixture.path/".azlock";owned_i2p_test::write(lock,owned_i2p_test::read(lock)+"changed");}return {};
    });
    QTRY_VERIFY(work.wait_for(std::chrono::seconds(0))==std::future_status::ready);const auto mutated=work.get();QVERIFY2(mutated,mutated?"":mutated.error().message.c_str());
    QTRY_COMPARE(bridge.observation().phase,provider::Bridge::Phase::Withdrawn);QVERIFY(!(*source)->prepared());QVERIFY(!(*source)->effectAuthority()->current());
    // Critical watch and fresh worker validation may race; both must revoke,
    // and the fixed public reason is observational rather than a timing proof.
    QVERIFY(bridge.failureReason()&&bridge.failureReason()[0]!='\0');
#endif
  }
  void actualSourcePermitPreservesQueuedQueryAcrossClientStartAndWithdraws_data(){
    QTest::addColumn<bool>("cancelQueued");QTest::addColumn<quint16>("announceSourcePort");QTest::addColumn<bool>("pressure");QTest::addColumn<bool>("sourceGap");
    QTest::newRow("actual-reply")<<false<<quint16(10020)<<false<<false;
    QTest::newRow("cancel-queued-server-reply")<<true<<quint16(10020)<<false<<false;
    QTest::newRow("raw-zero-source-port")<<false<<quint16(0)<<false<<false;
    QTest::newRow("raw-max-source-port")<<false<<quint16(65535)<<false<<false;
    QTest::newRow("eight-replies-defer-client")<<false<<quint16(10020)<<true<<false;
    QTest::newRow("source-revision-gap")<<false<<quint16(10020)<<false<<true;
  }
  void actualSourcePermitPreservesQueuedQueryAcrossClientStartAndWithdraws(){
    QFETCH(bool,cancelQueued);QFETCH(quint16,announceSourcePort);QFETCH(bool,pressure);QFETCH(bool,sourceGap);owned_i2p_test::Fixture fixture;auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);auto storage=(*source)->prepareStorage();QVERIFY(storage);
    const auto config=owned_i2p_test::read(fixture.path/"biglybt.config"),key=owned_i2p_test::read(fixture.key),state=owned_i2p_test::read(fixture.state());
    Router router;QVERIFY(router.listen());Channel channel;QVERIFY(channel.bindEffectAuthority((*source)->effectAuthority()));SourceDriver driver(*source,channel);
    QVERIFY(channel.begin(router.options()));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);
    auto date=cp::encodeMessage(cp::SetDate{Now,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());
    auto identity=(*source)->takeIdentity();QVERIFY(identity);
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    {QVERIFY(driver.permit.take());auto ackPermit=qScopeGuard([&]{driver.permit.acknowledge();});
      auto created=channel.createLeaseSession(std::move(*identity),{{"i2cp.fastReceive","true"}},Now);QVERIFY2(created,created?"":created.error().message.c_str());}
    driver.release();
    QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);auto ack=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(ack&&router.send(*ack));QTRY_VERIFY(channel.sessionId());
    QVERIFY(router.lease());QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
    auto remote=signer("dsa");d::Contact seed;seed.hash=remote.destination()->hash;seed.port=10002;seed.destination=*remote.destination();auto rid=d::makeNodeId(seed.hash,seed.port,i2p::Bytes(14,0x32));QVERIFY(rid);seed.id=*rid;
    auto lid=d::makeNodeId((*source)->destination().hash,10000,i2p::Bytes(14,0x31));QVERIFY(lid);d::Actor actor(channel);driver.actor=&actor;QVERIFY(actor.begin({*lid,10000,{seed},3,true}));QTRY_VERIFY(actor.inboundEnabled());const auto scope=channel.dhtScopeGeneration();
    if(sourceGap){
      QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;
      const auto before=fixture.lease->sourceRevision();
      {auto edit=fixture.lease->sourceAccess(true);QVERIFY(edit);} // Real cooperative epoch, no file mutation.
      QVERIFY(fixture.lease->sourceRevision()>before);(*source)->invalidate(); // Actual watch primitive.
      QVERIFY(!(*source)->effectAuthority()->current());QVERIFY(!(*source)->effectAuthority()->granted());
      // Pump the actual Actor during the gap. Its ownership must survive, but
      // no receive/write slot or held server grant is available before validation.
      QVERIFY(!actor.resumeAuthorizedInbound());QCOMPARE(channel.dhtScopeGeneration(),scope);QVERIFY(actor.inboundEnabled());
      QVERIFY(!channel.dhtScopeObservation(scope).granted);QCOMPARE(channel.dhtScopeObservation(scope).writeSlots,std::size_t(0));QVERIFY(!router.next());
      QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
      QVERIFY(!(*source)->effectAuthority()->current());QVERIFY(!(*source)->effectAuthority()->granted());
      driver.release();QTRY_VERIFY((*source)->effectAuthority()->current());QVERIFY(actor.inboundEnabled());QCOMPARE(channel.dhtScopeGeneration(),scope);
      // The unchanged family below performs real ping/token/announce/readback,
      // client lookup and permanent revoke/Closed assertions after recovery.
    }
    if(pressure){
      QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());
      QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);QVERIFY(driver.permit.take());QVERIFY(channel.dhtScopeObservation(scope).granted);
      d::Message response;response.kind=d::Kind::Reply;response.id=*lid;response.transaction={0x41};auto payload=d::encode(response);QVERIFY(payload);const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(30);
      // One actual socket-enqueued frame keeps bytesToWrite nonzero within
      // this same thread turn. Consume only this test-owned frame's outcome.
      auto first=channel.submitDhtReply(scope,seed.destination->wire,*payload,10003,end);QVERIFY(first);auto written=channel.takeDhtDispatch();QVERIFY(written&&written->ticket==*first&&written->written);
      for(unsigned i=0;i<8;++i){auto reply=channel.submitDhtReply(scope,seed.destination->wire,*payload,10003,end);QVERIFY(reply);}
      auto full=channel.dhtScopeObservation(scope);QCOMPARE(full.writeSlots,std::size_t(0));QVERIFY(!full.lifetimeExhausted);
      d::Id target{};target.fill(0x51);auto operation=actor.lookupPeers(target,false,3000);QVERIFY(operation);QCOMPARE(actor.observation().phase,d::Phase::Running);QCOMPARE(channel.dhtScopeObservation(scope).writeSlots,std::size_t(0));
      driver.permit.acknowledge();driver.release();unsigned replies=0;std::optional<d::Message> query;
      for(unsigned i=0;i<10;++i){QTRY_VERIFY(router.next());auto sent=cp::decodeDhtSendDatagram(router.take());QVERIFY(sent);auto mux=cp::decodeDhtMuxDatagram(sent->payload);QVERIFY(mux);
        if(mux->protocol==18){++replies;}else{QVERIFY(mux->protocol==17&&!query);auto signedQuery=i2p::decode1(mux->datagram);QVERIFY(signedQuery);auto decoded=d::decode(signedQuery->payload);QVERIFY(decoded&&decoded->method==d::Method::GetPeers&&decoded->target==target);query=std::move(*decoded);}
      }
      QCOMPARE(replies,9U);QVERIFY(query);d::Message answer;answer.kind=d::Kind::Reply;answer.id=seed.id;answer.transaction=query->transaction;answer.hasNodes=true;payload=d::encode(answer);QVERIFY(payload);auto mux=cp::encodeDhtMuxDatagram({18,10002,10001,*payload},cp::GzipMode::Deflate);QVERIFY(mux);auto frame=cp::encodeMessagePayload({7,590,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);QCOMPARE(actor.observation().replied,std::size_t(1));
      driver.actor=nullptr;actor.close();QCOMPARE(owned_i2p_test::read(fixture.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(fixture.key),key);QCOMPARE(owned_i2p_test::read(fixture.state()),state);return;
    }
    driver.hold=true;d::Message ping;ping.id=seed.id;ping.transaction={0x61,0x62};auto body=d::encode(ping);QVERIFY(body);auto signedBody=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedBody);
    auto mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);auto frame=cp::encodeMessagePayload({7,501,*mux});QVERIFY(frame&&router.send(*frame));
    QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(1));QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);QVERIFY(!channel.dhtScopeObservation(scope).granted);QVERIFY(!router.next());
    d::Id target{};target.fill(0x51);auto operation=actor.lookupPeers(target,false,3000);QVERIFY(operation);QCOMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(1));QVERIFY(!router.next());
    driver.release();if(cancelQueued){QCOMPARE(channel.dhtScopeObservation(scope).writeSlots,std::size_t(7));actor.stopInbound();}QTRY_VERIFY(router.next());auto client=cp::decodeDhtSendDatagram(router.take());QVERIFY(client);auto clientMux=cp::decodeDhtMuxDatagram(client->payload);QVERIFY(clientMux&&clientMux->protocol==17);auto clientSigned=i2p::decode1(clientMux->datagram);QVERIFY(clientSigned);auto query=d::decode(clientSigned->payload);QVERIFY(query&&query->kind==d::Kind::Query&&query->method==d::Method::GetPeers);
    if(!cancelQueued){
    QTRY_VERIFY(router.next());auto response=cp::decodeDhtSendDatagram(router.take());QVERIFY(response&&response->recipient.wire==seed.destination->wire&&response->skipLeaseSet);auto responseMux=cp::decodeDhtMuxDatagram(response->payload);QVERIFY(responseMux&&responseMux->protocol==18&&responseMux->fromPort==10000&&responseMux->toPort==10003);auto pong=d::decode(responseMux->datagram);QVERIFY(pong&&pong->kind==d::Kind::Reply&&pong->transaction==ping.transaction&&pong->id==*lid);
      d::Id serverKey{};serverKey.fill(0x37);d::Message get;get.method=d::Method::GetPeers;get.id=seed.id;get.target=serverKey;get.transaction={0x71};
      body=d::encode(get);QVERIFY(body);auto signedGet=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedGet);mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedGet},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,504,*mux});QVERIFY(frame&&router.send(*frame));
      QTRY_VERIFY(router.next());response=cp::decodeDhtSendDatagram(router.take());QVERIFY(response);responseMux=cp::decodeDhtMuxDatagram(response->payload);QVERIFY(responseMux);auto tokenReply=d::decode(responseMux->datagram);QVERIFY(tokenReply&&tokenReply->transaction==get.transaction&&tokenReply->token.size()==8&&tokenReply->hasNodes&&tokenReply->nodes.size()<=10);
      d::Message announce;announce.method=d::Method::AnnouncePeer;announce.target=serverKey;announce.transaction={0x72};announce.token=tokenReply->token;announce.seed=true; // Raw id/fromPort are not authority.
      body=d::encode(announce);QVERIFY(body);mux=cp::encodeDhtMuxDatagram({18,announceSourcePort,10001,*body},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,505,*mux});QVERIFY(frame&&router.send(*frame));
      QTRY_VERIFY(router.next());response=cp::decodeDhtSendDatagram(router.take());QVERIFY(response&&response->recipient.wire==seed.destination->wire);responseMux=cp::decodeDhtMuxDatagram(response->payload);QVERIFY(responseMux&&responseMux->toPort==10003);auto stored=d::decode(responseMux->datagram);QVERIFY(stored&&stored->transaction==announce.transaction&&stored->kind==d::Kind::Reply);
      get.transaction={0x73};body=d::encode(get);QVERIFY(body);signedGet=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedGet);mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedGet},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,506,*mux});QVERIFY(frame&&router.send(*frame));
      QTRY_VERIFY(router.next());response=cp::decodeDhtSendDatagram(router.take());QVERIFY(response);responseMux=cp::decodeDhtMuxDatagram(response->payload);QVERIFY(responseMux);auto readback=d::decode(responseMux->datagram);QVERIFY(readback&&readback->transaction==get.transaction&&readback->hasPeers&&readback->peers.size()==1&&readback->peers[0].hash==seed.hash&&readback->peers[0].seed);
    }
    actor.stopInbound();QVERIFY(!actor.inboundEnabled());QCOMPARE(actor.observation().phase,d::Phase::Running);QCOMPARE(channel.dhtScopeGeneration(),scope);
    d::Message answer;answer.kind=d::Kind::Reply;answer.id=seed.id;answer.transaction=query->transaction;answer.hasNodes=true;body=d::encode(answer);QVERIFY(body);mux=cp::encodeDhtMuxDatagram({18,10002,10001,*body},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,502,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);
    // Actual following I2CP frame is a FIFO no-late-server-write barrier.
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    {QVERIFY(driver.permit.take());auto ackPermit=qScopeGuard([&]{driver.permit.acknowledge();});
      auto changed=channel.reconfigureLeaseSession({{"i2cp.fastReceive","true"}},Now);QVERIFY2(changed,changed?"":changed.error().message.c_str());}
    driver.release();QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::ReconfigureSessionType);
    auto updated=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Updated});QVERIFY(updated&&router.send(*updated));QTRY_COMPARE(channel.state(),Channel::State::SessionCreated);
    QVERIFY(actor.enableInbound());QTRY_VERIFY(actor.inboundEnabled());driver.hold=true;mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,503,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(1));
    (*source)->revoke();driver.release();QTRY_VERIFY(!actor.inboundEnabled());QTRY_COMPARE(actor.observation().phase,d::Phase::Closed);QCOMPARE(channel.dhtScopeGeneration(),std::uint64_t(0));QVERIFY(!router.next());driver.actor=nullptr;
    QCOMPARE(owned_i2p_test::read(fixture.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(fixture.key),key);QCOMPARE(owned_i2p_test::read(fixture.state()),state);
  }
  void inboundOnlyPausePreservesSourceRenewalAndBothQueueConsumers(){
    owned_i2p_test::Fixture fixture;auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);auto storage=(*source)->prepareStorage();QVERIFY(storage);
    Router router;QVERIFY(router.listen());Channel channel;biglybtc::p07_test::InboundSourceDriver driver(*source,channel);
    QVERIFY(channel.begin(router.options()));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);
    const auto testNow=static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
    auto date=cp::encodeMessage(cp::SetDate{testNow,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());auto identity=(*source)->takeIdentity();QVERIFY(identity);
    QVERIFY(driver.queueCreate(std::move(*identity),{{"i2cp.fastReceive","true"}}));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);
    auto created=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(created&&router.send(*created));QTRY_VERIFY(channel.sessionId());
    QVERIFY(router.lease(testNow+600000));QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
    auto remote=signer("dsa");d::Contact seed;seed.hash=remote.destination()->hash;seed.port=10002;seed.destination=*remote.destination();auto rid=d::makeNodeId(seed.hash,seed.port,i2p::Bytes(14,0x32));QVERIFY(rid);seed.id=*rid;
    auto lid=d::makeNodeId((*source)->destination().hash,10000,i2p::Bytes(14,0x31));QVERIFY(lid);d::Actor actor(channel);driver.setActor(&actor);QVERIFY(actor.begin({*lid,10000,{seed},3,true}));QTRY_VERIFY(actor.inboundEnabled());
    const auto clearActor=qScopeGuard([&]{driver.setActor(nullptr);actor.close();});
    const auto scope=channel.dhtScopeGeneration(),turns=driver.observation().heldTurns;const auto before=actor.inboundObservation();const auto initialLease=channel.leaseSetSubmission();QVERIFY(initialLease);
    driver.pauseInbound(true);QVERIFY(driver.observation().inboundPaused&&!driver.observation().paused);
    d::Message ping;ping.id=seed.id;ping.transaction={0x62,0x63};auto body=d::encode(ping);QVERIFY(body);auto signedBody=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedBody);
    auto mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);auto frame=cp::encodeMessagePayload({7,901,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(1));
    // A finite lookup uses the same Actor consumer. Its outgoing query may
    // dispatch under fresh real permits, but its queued reply must also wait.
    d::Id target{};target.fill(0x52);auto operation=actor.lookupPeers(target,false,3000);QVERIFY(operation);QTRY_VERIFY(router.next());auto sent=cp::decodeDhtSendDatagram(router.take());QVERIFY(sent);auto queryMux=cp::decodeDhtMuxDatagram(sent->payload);QVERIFY(queryMux&&queryMux->protocol==17);auto signedQuery=i2p::decode1(queryMux->datagram);QVERIFY(signedQuery);auto query=d::decode(signedQuery->payload);QVERIFY(query&&query->method==d::Method::GetPeers);
    d::Message answer;answer.kind=d::Kind::Reply;answer.id=seed.id;answer.transaction=query->transaction;answer.hasNodes=true;body=d::encode(answer);QVERIFY(body);mux=cp::encodeDhtMuxDatagram({18,10002,10001,*body},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,902,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(2));
    QTRY_VERIFY(driver.observation().heldTurns>turns&&!channel.sourceEffectsPending());QCOMPARE(actor.observation().phase,d::Phase::Running);QCOMPARE(actor.inboundObservation().requests,before.requests);QCOMPARE(actor.inboundObservation().replyPrepared,before.replyPrepared);QVERIFY(!router.next());
    // Real pending LS2 renewal still acquires and consumes a worker grant.
    QVERIFY(router.lease(testNow+700000));QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission()&&channel.leaseSetSubmission()->revision>initialLease->revision);
    QCOMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(2));QCOMPARE(channel.dhtScopeGeneration(),scope);QVERIFY((*source)->effectAuthority()->current());QVERIFY(channel.socketActive());QCOMPARE(actor.observation().phase,d::Phase::Running);QCOMPARE(actor.inboundObservation().requests,before.requests);QCOMPARE(actor.inboundObservation().replyPrepared,before.replyPrepared);QVERIFY(!router.next());
    driver.pauseInbound(false);QTRY_VERIFY(router.next());auto reply=cp::decodeDhtSendDatagram(router.take());QVERIFY(reply);auto replyMux=cp::decodeDhtMuxDatagram(reply->payload);QVERIFY(replyMux&&replyMux->protocol==18);auto pong=d::decode(replyMux->datagram);QVERIFY(pong&&pong->kind==d::Kind::Reply&&pong->transaction==ping.transaction);
    QTRY_COMPARE(actor.observation().phase,d::Phase::Complete);QCOMPARE(actor.observation().replied,std::size_t(1));QCOMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(0));QCOMPARE(actor.inboundObservation().requests,before.requests+1);QCOMPARE(actor.inboundObservation().replyPrepared,before.replyPrepared+1);QVERIFY(!driver.observation().failed);QVERIFY(router.failure.isEmpty());
  }
  void receiveTtlCounterExpiresFirstInputWhileLaterQueryRemainsQueued(){
    owned_i2p_test::Fixture fixture;auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);auto storage=(*source)->prepareStorage();QVERIFY(storage);
    Router router;QVERIFY(router.listen());Channel channel;biglybtc::p07_test::InboundSourceDriver driver(*source,channel);
    QVERIFY(channel.begin(router.options()));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);
    const auto testNow=static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
    auto date=cp::encodeMessage(cp::SetDate{testNow,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());auto identity=(*source)->takeIdentity();QVERIFY(identity);
    QVERIFY(driver.queueCreate(std::move(*identity),{{"i2cp.fastReceive","true"}}));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);
    auto created=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(created&&router.send(*created));QTRY_VERIFY(channel.sessionId());
    QVERIFY(router.lease(testNow+600000));QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
    auto remote=signer("dsa");d::Contact seed;seed.hash=remote.destination()->hash;seed.port=10002;seed.destination=*remote.destination();auto rid=d::makeNodeId(seed.hash,seed.port,i2p::Bytes(14,0x32));QVERIFY(rid);seed.id=*rid;
    auto lid=d::makeNodeId((*source)->destination().hash,10000,i2p::Bytes(14,0x31));QVERIFY(lid);d::Actor actor(channel);driver.setActor(&actor);QVERIFY(actor.begin({*lid,10000,{seed},3,true}));QTRY_VERIFY(actor.inboundEnabled());
    const auto clearActor=qScopeGuard([&]{driver.setActor(nullptr);actor.close();});
    const auto scope=channel.dhtScopeGeneration(),revision=(*source)->lease()->sourceRevision(),turns=driver.observation().heldTurns;const auto session=channel.sessionId();const auto before=actor.inboundObservation();const auto baseline=channel.dhtScopeObservation(scope).receiveExpired;const auto drops=channel.receiverObservation().dropped;
    QCOMPARE(baseline,std::uint64_t(0));driver.pauseInbound(true);QVERIFY(driver.observation().inboundPaused&&!driver.observation().paused);
    QElapsedTimer age;age.start();d::Message first;first.id=seed.id;first.transaction={0x71,0x72};auto body=d::encode(first);QVERIFY(body);auto signedBody=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedBody);
    auto mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);auto frame=cp::encodeMessagePayload({7,921,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(1));
    // Exercise the unchanged real30s receive lifetime, with a later datagram
    // still live when the first expires. No fake clock or shortened TTL.
    QTest::qWait(15000);QVERIFY(age.elapsed()>=15000);const auto middle=channel.dhtScopeObservation(scope);QCOMPARE(middle.receiveExpired,baseline);QCOMPARE(middle.queued,std::size_t(1));QCOMPARE(channel.dhtScopeObservation(scope).receiveExpired,middle.receiveExpired);QCOMPARE(channel.dhtScopeObservation(scope).queued,middle.queued);
    d::Message later=first;later.transaction={0x73,0x74};body=d::encode(later);QVERIFY(body);signedBody=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedBody);mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,922,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(2));
    QTRY_VERIFY_WITH_TIMEOUT(channel.dhtScopeObservation(scope).receiveExpired>baseline,20000);QVERIFY(age.elapsed()>=30000);
    const auto expired=channel.dhtScopeObservation(scope);QCOMPARE(expired.receiveExpired,baseline+1);QCOMPARE(expired.queued,std::size_t(1));QCOMPARE(channel.dhtScopeObservation(scope).receiveExpired,expired.receiveExpired);QCOMPARE(channel.dhtScopeObservation(scope).queued,expired.queued);
    QCOMPARE(actor.inboundObservation().requests,before.requests);QCOMPARE(actor.inboundObservation().replyPrepared,before.replyPrepared);QVERIFY(!router.next());QCOMPARE(channel.receiverObservation().dropped,drops);QCOMPARE(channel.sessionId(),session);QCOMPARE(channel.dhtScopeGeneration(),scope);QCOMPARE((*source)->lease()->sourceRevision(),revision);QVERIFY((*source)->effectAuthority()->current());QVERIFY(channel.socketActive());QVERIFY(driver.observation().heldTurns>turns&&!driver.observation().failed&&!driver.observation().paused);
    driver.pauseInbound(false);QTRY_VERIFY(router.next());auto reply=cp::decodeDhtSendDatagram(router.take());QVERIFY(reply);auto replyMux=cp::decodeDhtMuxDatagram(reply->payload);QVERIFY(replyMux&&replyMux->protocol==18);auto pong=d::decode(replyMux->datagram);QVERIFY(pong&&pong->kind==d::Kind::Reply&&pong->transaction==later.transaction&&pong->transaction!=first.transaction);
    QCOMPARE(actor.inboundObservation().requests,before.requests+1);QCOMPARE(actor.inboundObservation().replyPrepared,before.replyPrepared+1);QCOMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(0));QCOMPARE(channel.dhtScopeObservation(scope).receiveExpired,baseline+1);QVERIFY(!router.next());QVERIFY(router.failure.isEmpty());
    actor.close();QCOMPARE(channel.dhtScopeGeneration(),std::uint64_t(0));QVERIFY(actor.begin({*lid,10000,{seed},3,true}));QTRY_VERIFY(actor.inboundEnabled());QVERIFY(channel.dhtScopeGeneration()!=scope);QCOMPARE(channel.dhtScopeObservation(channel.dhtScopeGeneration()).receiveExpired,std::uint64_t(0));
  }
  void actualRouterEofClearsBothConsumersAndRefusesLateRealPermit(){
    owned_i2p_test::Fixture fixture;
    {
      auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);auto storage=(*source)->prepareStorage();QVERIFY(storage);
      std::optional<Channel::Failure> firstFailure;
      Router router;QVERIFY(router.listen());Channel channel;biglybtc::p07_test::InboundSourceDriver driver(*source,channel);
      QObject::connect(&channel,&Channel::failed,&channel,[&](Channel::Failure failure){if(!firstFailure){firstFailure=failure;}});
      QVERIFY(channel.begin(router.options()));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);
      const auto testNow=static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
      auto date=cp::encodeMessage(cp::SetDate{testNow,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());auto identity=(*source)->takeIdentity();QVERIFY(identity);
      QVERIFY(driver.queueCreate(std::move(*identity),{{"i2cp.fastReceive","true"}}));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);
      auto created=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(created&&router.send(*created));QTRY_VERIFY(channel.sessionId());
      QVERIFY(router.lease(testNow+600000));QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
      auto remote=signer("dsa");d::Contact seed;seed.hash=remote.destination()->hash;seed.port=10002;seed.destination=*remote.destination();auto rid=d::makeNodeId(seed.hash,seed.port,i2p::Bytes(14,0x32));QVERIFY(rid);seed.id=*rid;
      auto lid=d::makeNodeId((*source)->destination().hash,10000,i2p::Bytes(14,0x31));QVERIFY(lid);d::Actor actor(channel);driver.setActor(&actor);QVERIFY(actor.begin({*lid,10000,{seed},3,true}));QTRY_VERIFY(actor.inboundEnabled());
      const auto clearActor=qScopeGuard([&]{driver.setActor(nullptr);actor.close();});
      d::Message ping;ping.id=seed.id;ping.transaction={0x64,0x65};auto body=d::encode(ping);QVERIFY(body);auto signedBody=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedBody);
      auto mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);auto frame=cp::encodeMessagePayload({7,911,*mux});QVERIFY(frame&&router.send(*frame));
      QTRY_VERIFY(router.next());auto sent=cp::decodeDhtSendDatagram(router.take());QVERIFY(sent);auto replyMux=cp::decodeDhtMuxDatagram(sent->payload);QVERIFY(replyMux&&replyMux->protocol==18);auto pong=d::decode(replyMux->datagram);QVERIFY(pong&&pong->transaction==ping.transaction);
      const auto scope=channel.dhtScopeGeneration(),revision=(*source)->lease()->sourceRevision();driver.pauseInbound(true);
      ping.transaction={0x66,0x67};body=d::encode(ping);QVERIFY(body);signedBody=i2p::encode1(remote.destination()->wire,remote.signingPrivateKey(),*body);QVERIFY(signedBody);mux=cp::encodeDhtMuxDatagram({17,10002,10000,*signedBody},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,912,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(1));
      d::Id target{};target.fill(0x53);auto operation=actor.lookupPeers(target,false,3000);QVERIFY(operation);QTRY_VERIFY(router.next());sent=cp::decodeDhtSendDatagram(router.take());QVERIFY(sent);auto queryMux=cp::decodeDhtMuxDatagram(sent->payload);QVERIFY(queryMux);auto signedQuery=i2p::decode1(queryMux->datagram);QVERIFY(signedQuery);auto query=d::decode(signedQuery->payload);QVERIFY(query);
      d::Message answer;answer.kind=d::Kind::Reply;answer.id=seed.id;answer.transaction=query->transaction;answer.hasNodes=true;body=d::encode(answer);QVERIFY(body);mux=cp::encodeDhtMuxDatagram({18,10002,10001,*body},cp::GzipMode::Deflate);QVERIFY(mux);frame=cp::encodeMessagePayload({7,913,*mux});QVERIFY(frame&&router.send(*frame));QTRY_COMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(2));
      QTRY_VERIFY(!channel.sourceEffectsPending());QVERIFY(channel.ownedTransportIdle());QVERIFY(!router.next());
      // A pending Ready event must not erase TransportClosed before capture.
      // The explicit fault pause is short; no queue/source deadline is awaited.
      driver.pause(true);const auto bytesBeforeFault=router.bytes.size();QVERIFY(router.peer);router.peer->abort();
      QTRY_VERIFY(firstFailure);QVERIFY(*firstFailure==Channel::Failure::TransportClosed);QCOMPARE(channel.failure(),Channel::Failure::TransportClosed);QTRY_COMPARE(actor.observation().phase,d::Phase::Closed);
      QVERIFY(!channel.socketActive());QVERIFY(!channel.sessionId());QVERIFY(!channel.leaseSetSubmission());QCOMPARE(channel.dhtScopeGeneration(),std::uint64_t(0));QCOMPARE(channel.dhtScopeObservation(scope).queued,std::size_t(0));QVERIFY(!channel.sourceEffectsPending());QVERIFY(!actor.inboundEnabled());
      QVERIFY(!actor.lookupPeers(target,false,1000));QVERIFY(!actor.resumeAuthorizedInbound());QVERIFY(!channel.requestDhtEffects(scope));
      // A genuine post-fault worker turn refuses inactive channel effects.
      driver.pause(false);QTRY_VERIFY(driver.observation().failed);QVERIFY(!channel.resumeAuthorizedEffects());QVERIFY(!(*source)->effectAuthority()->granted());QVERIFY((*source)->effectAuthority()->current());QCOMPARE((*source)->lease()->sourceRevision(),revision);
      QCOMPARE(router.bytes.size(),bytesBeforeFault);QVERIFY(!router.next());QVERIFY(*firstFailure==Channel::Failure::TransportClosed);QCOMPARE(channel.failure(),Channel::Failure::None);
      driver.withdraw();driver.join();QCOMPARE(driver.observation().phase,biglybtc::p07_test::InboundSourceDriver::Phase::Stopped);QVERIFY(!(*source)->effectAuthority()->granted());
    }
    fixture.lease.reset();auto released=biglybtc::storage::ProfileLease::acquire(fixture.path);QVERIFY(released);
  }
  void channelTicketsProgressPast8192WithRealSourcePermitAndBoundedEightSlots(){
    owned_i2p_test::Fixture fixture;auto source=provider::ProfileSource::open(*fixture.lease,fixture.hash);QVERIFY(source);auto storage=(*source)->prepareStorage();QVERIFY(storage);
    const auto config=owned_i2p_test::read(fixture.path/"biglybt.config"),key=owned_i2p_test::read(fixture.key),state=owned_i2p_test::read(fixture.state());
    Router router;QVERIFY(router.listen());Channel channel;QVERIFY(channel.bindEffectAuthority((*source)->effectAuthority()));SourceDriver driver(*source,channel);
    QVERIFY(channel.begin(router.options(30000)));QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::GetDateType);auto date=cp::encodeMessage(cp::SetDate{Now,std::string("2.13.0")});QVERIFY(date&&router.send(*date));QTRY_VERIFY(channel.routerDate());
    auto identity=(*source)->takeIdentity();QVERIFY(identity);QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    {QVERIFY(driver.permit.take());const auto ack=qScopeGuard([&]{driver.permit.acknowledge();});auto created=channel.createLeaseSession(std::move(*identity),{{"i2cp.fastReceive","true"}},Now);QVERIFY2(created,created?"":created.error().message.c_str());}
    driver.release();QTRY_VERIFY(router.next());QCOMPARE(router.take().type,cp::CreateSessionType);auto ack=cp::encodeMessage(cp::SessionStatus{7,cp::SessionState::Created});QVERIFY(ack&&router.send(*ack));QTRY_VERIFY(channel.sessionId());QVERIFY(router.lease());QTRY_VERIFY(router.next());QVERIFY(cp::decodeCreateLeaseSet2(router.take()));QTRY_VERIFY(channel.leaseSetSubmission());
    QVERIFY(channel.enableDhtDatagrams(10000));const auto scope=channel.dhtScopeGeneration();QVERIFY(scope);auto remote=signer("dsa");const i2p::Bytes body{0x51};
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    QVERIFY((*source)->effectAuthority()->current());QVERIFY(!(*source)->effectAuthority()->granted());
    std::uint64_t first=0,last=0;
    // 8200 genuine accepted IDs, no slow wire/Qt roundtrip per ID. The actual
    // worker Ready is unconsumed: current source, but no physical-write grant.
    for(unsigned batch=0;batch<1025;++batch){
      std::array<std::uint64_t,8> tickets{};
      for(auto& ticket:tickets){auto accepted=channel.submitDhtDatagram(remote.destination()->wire,body,false,10003);QVERIFY2(accepted,accepted?"":accepted.error().message.c_str());ticket=*accepted;QVERIFY(ticket>last);last=ticket;if(!first){first=ticket;}}
      if(batch){QVERIFY(!channel.cancelDhtDatagram(first));}
      const auto full=channel.dhtScopeObservation(scope);QVERIFY(full.sourceBound&&!full.granted);QVERIFY2(!full.lifetimeExhausted,"Native DHT ticket IDs stopped at the obsolete8192 boundary");QCOMPARE(full.writeSlots,std::size_t(0));
      auto ninth=channel.submitDhtDatagram(remote.destination()->wire,body,false,10003);QVERIFY(!ninth);QCOMPARE(ninth.error().code,i2p::ErrorCode::TooLarge);
      for(const auto ticket:tickets){QVERIFY(channel.cancelDhtDatagram(ticket));}QCOMPARE(channel.dhtScopeObservation(scope).writeSlots,std::size_t(0));
      for(const auto ticket:tickets){auto terminal=channel.takeDhtDispatch();QVERIFY(terminal&&terminal->ticket==ticket&&!terminal->written);}
      QVERIFY(!channel.takeDhtDispatch());const auto available=channel.dhtScopeObservation(scope);QCOMPARE(available.writeSlots,std::size_t(8));QVERIFY(!available.lifetimeExhausted);
    }
    QVERIFY(last>8192);QVERIFY(!router.next());QVERIFY(!(*source)->effectAuthority()->granted());
    auto final=channel.submitDhtDatagram(remote.destination()->wire,body,false,10003);QVERIFY(final&&*final>last);QVERIFY(!channel.cancelDhtDatagram(first));driver.release();
    QTRY_VERIFY(router.next());auto sent=cp::decodeDhtSendDatagram(router.take());QVERIFY(sent&&sent->nonce==0&&sent->skipLeaseSet&&sent->recipient.wire==remote.destination()->wire);auto mux=cp::decodeDhtMuxDatagram(sent->payload);QVERIFY(mux&&mux->protocol==18&&mux->fromPort==10000&&mux->toPort==10003&&mux->datagram==body);
    auto dispatched=channel.takeDhtDispatch();QVERIFY(dispatched&&dispatched->ticket==*final&&dispatched->written);QVERIFY(!channel.takeDhtDispatch());QVERIFY(!channel.cancelDhtDatagram(*final));QVERIFY(!channel.datagramPending());
    // Replacing the scope does not recycle ticket IDs or let a stale epoch
    // submit a reply, even while a genuine fresh source grant IS executing.
    QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Idle);driver.hold=true;QVERIFY(driver.permit.request());QTRY_COMPARE(driver.permit.phase(),provider::SourcePermit::Phase::Ready);
    std::uint64_t replacement=0,next=0;const i2p::Bytes laterBody{0x52};
    {QVERIFY(driver.permit.take());const auto release=qScopeGuard([&]{driver.permit.acknowledge();});QVERIFY(channel.disableDhtDatagrams(scope));QVERIFY(channel.enableDhtDatagrams(10000));replacement=channel.dhtScopeGeneration();QVERIFY(replacement&&replacement!=scope);QVERIFY(!channel.disableDhtDatagrams(scope));
      const auto stale=channel.submitDhtReply(scope,remote.destination()->wire,laterBody,10003,std::chrono::steady_clock::now()+std::chrono::seconds(30));QVERIFY(!stale);
      auto accepted=channel.submitDhtDatagram(remote.destination()->wire,laterBody,false,10003);QVERIFY(accepted&&*accepted>*final);next=*accepted;QVERIFY(!channel.cancelDhtDatagram(first));QVERIFY(!channel.cancelDhtDatagram(*final));}
    driver.release();QTRY_VERIFY(router.next());sent=cp::decodeDhtSendDatagram(router.take());QVERIFY(sent&&sent->nonce==0);mux=cp::decodeDhtMuxDatagram(sent->payload);QVERIFY(mux&&mux->datagram==laterBody);dispatched=channel.takeDhtDispatch();QVERIFY(dispatched&&dispatched->ticket==next&&dispatched->written);QVERIFY(!channel.takeDhtDispatch());
    (*source)->revoke();QCOMPARE(channel.dhtScopeGeneration(),std::uint64_t(0));QVERIFY(!channel.submitDhtDatagram(remote.destination()->wire,body,false,10003));QVERIFY(!router.next());QVERIFY(channel.disableDhtDatagrams(replacement));
    QCOMPARE(owned_i2p_test::read(fixture.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(fixture.key),key);QCOMPARE(owned_i2p_test::read(fixture.state()),state);
  }
};
QTEST_GUILESS_MAIN(InboundActorTests)
#include "i2p_dht_inbound_actor_tests.moc"
