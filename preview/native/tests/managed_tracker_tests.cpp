#include <libtorrent/alert_types.hpp>
#include "managed_tracker_health.hpp"
#include "tracker_peer_cache.hpp"
#include "persistent_session.hpp"
#include "network_policy.hpp"
#include "owned_engine_fixture.hpp"
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QUrlQuery>
#include <QtTest>
#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
namespace {
using namespace biglybtc;
namespace lt=libtorrent;
using namespace std::chrono_literals;
std::uint32_t number(const QByteArray& bytes, qsizetype at) {
  std::uint32_t value=0;
  for(int i=0;i<4;++i) { value=(value<<8)|static_cast<unsigned char>(bytes[at+i]); }
  return value;
}
void append(QByteArray& bytes,std::uint32_t value) {
  for(int shift=24;shift>=0;shift-=8) { bytes.append(static_cast<char>(value>>shift)); }
}
QByteArray peer(unsigned short port) {
  QByteArray bytes("\x7f\0\0\x01",4);
  bytes.append(static_cast<char>(port>>8));bytes.append(static_cast<char>(port));return bytes;
}
void tracker(test::OwnedEngineFixture& fixture,const QString& url,int savedSource = -1) {
  auto doc=core::Document::parse(test::read(fixture.stateFile).toStdString());
  test::require(doc.has_value(),"Invalid tracker fixture state");
  const auto value=url.toUtf8();
  test::require(doc->replaceValue("announce",std::to_string(value.size())+":"+value.toStdString()).has_value(),"Cannot set owned tracker");
  lt::entry resume(lt::entry::dictionary_type{});
  resume["data"]["valid"] = 1;
  resume["data"]["blocks"] = lt::entry::dictionary_type{};
  resume["data"]["resume data"] = std::string(test::OwnedEngineFixture::PayloadBytes / 16384, '\0');
  test::require(doc->replaceValue("resume", test::encoded(resume)).has_value(), "Cannot save the generated missing pieces");
  if (savedSource >= 0) {
    const auto* saved = doc->find("attributes");
    auto attributes = core::Document::parse(saved ? core::encodeValue(*saved).value_or("") : "de");
    test::require(attributes && attributes->replaceValue("peersources", savedSource ? "l7:Trackere" : "le"),
        "Cannot set the original Tracker source selection");
    test::require(doc->replaceValue("attributes", attributes->serialize()).has_value(), "Cannot save Tracker source selection");
  }
  test::write(fixture.stateFile,QByteArray::fromStdString(doc->serialize()));
}
engine::NetworkPolicy policy(bool udp) {
  engine::NetworkPolicy value;
  value.mode=engine::NetworkMode::Normal;value.httpTrackers=!udp;value.udpTrackers=udp;
  return value; // Numeric loopback bind/port0, no DHT/PEX/LSD/router/web seeds.
}
void trackerSourceCases() {
  QTest::addColumn<int>("savedSource");
  QTest::addColumn<bool>("profileDefault");
  QTest::addColumn<bool>("expectedPeers");
  QTest::newRow("default-enabled") << -1 << true << true;
#ifdef BIGLYBTC_TRACKER_PEER_SOURCE_SDK
  QTest::newRow("torrent-disabled") << 0 << true << false;
  QTest::newRow("default-disabled") << -1 << false << false;
  QTest::newRow("torrent-overrides-default") << 1 << false << true;
#endif
}
std::optional<engine::ManagedDownloadStatus> pollDownload(engine::PersistentSession& owner) {
  static_cast<void>(owner.poll());
  auto rows = owner.managedDownloads();
  if (rows.size() != 1) { return {}; }
  return std::move(rows.front());
}
bool trackerReportedCounts(const engine::PersistentSession& owner) {
  const auto facts = owner.trackerStatistics();
  return facts && facts->state == core::TrackerReadState::Ready && std::ranges::any_of(facts->rows, [](const auto& row) {
    return row.verified && row.seeders == 4 && row.leechers == 3;
  });
}
}
class ManagedTrackerTests final:public QObject {
  Q_OBJECT
private slots:
#ifndef TORRENT_DISABLE_EXTENSIONS
  void trackerCacheWaitsForEveryConfiguredTracker() {
    using engine::detail::TrackerCacheFailures;
    const std::array<std::string,2> trackers{"https://first.invalid/announce", "https://second.invalid/announce"};
    const lt::tcp::endpoint local(lt::address_v4::loopback(), 34567);
    const lt::tcp::endpoint alternate(lt::address_v4::loopback(), 34568);
    const auto start=TrackerCacheFailures::Clock::time_point{}+1h;
    TrackerCacheFailures cache;
    cache.configure(trackers);
    cache.sent(trackers[0],local,start);
    QVERIFY(!cache.finished(trackers[0],local,true,start+16s));
    cache.sent(trackers[1],local,start+16s);
    QVERIFY(!cache.finished(trackers[1],local,false,start+17s));
    cache.sent(trackers[1],local,start+18s);
    QVERIFY(!cache.finished(trackers[1],alternate,true,start+19s));
    QVERIFY(cache.finished(trackers[1],local,true,start+19s));
    QVERIFY(!cache.finished(trackers[1],local,true,start+20s));
    cache.reset();
    cache.sent(trackers[0],local,start);
    cache.sent(trackers[1],local,start);
    QVERIFY(!cache.finished(trackers[0],local,true,start+2s));
    QVERIFY(!cache.finished(trackers[1],local,true,start+3s));
    cache.sent(trackers[1],alternate,start+20s);
    QVERIFY(!cache.finished(trackers[1],alternate,true,start+21s));
  }
#endif
  void originalSuperSeedingRequiresACompleteTorrentAtAdmission_data(){
    QTest::addColumn<bool>("enabled");
    QTest::addColumn<bool>("complete");
    QTest::newRow("enabled-complete")<<true<<true;
    QTest::newRow("disabled-complete")<<false<<true;
    QTest::newRow("enabled-incomplete")<<true<<false;
  }
  void originalSuperSeedingRequiresACompleteTorrentAtAdmission(){
    QFETCH(bool,enabled);
    QFETCH(bool,complete);
    test::OwnedEngineFixture fixture(false);
    if(complete){test::write(fixture.payload+'/'+fixture.files.front().relative,fixture.files.front().expected);}
    fixture.requestSavedRecheck();
    test::write(fixture.profile+"/biglybt.config",enabled?"d17:Use Super Seedingi1ee":"d17:Use Super Seedingi0ee");
    auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);
    auto owner=engine::PersistentSession::create({81,82,83});QVERIFY(owner);
    auto route=policy(false);
    route.httpTrackers=false;
    route.context=engine::NetworkPolicyContext::ExistingLibraryPublic;
    QVERIFY((*owner)->configureNetwork(route));
    const auto started=(*owner)->startManaged(*lease,{*fixture.hash,0,true,false});
    QVERIFY2(started,started?"":started.error().message.c_str());
    std::optional<engine::ManagedDownloadStatus> observed;
    const auto checked=[&]{
      observed=pollDownload(**owner);
      return observed&&observed->superSeeding.has_value();
    };
    QTRY_VERIFY_WITH_TIMEOUT(checked(),15000);
    QCOMPARE(observed->complete,complete);
    QCOMPARE(*observed->superSeeding,enabled&&complete);
    if(enabled&&complete){
      QVERIFY((*owner)->pauseManaged(*fixture.hash,true));
      const auto paused=[&]{return checked()&&observed->phase==engine::ManagedPhase::Paused;};
      QTRY_VERIFY_WITH_TIMEOUT(paused(),5000);
      QCOMPARE(*observed->superSeeding,false);
      QVERIFY((*owner)->pauseManaged(*fixture.hash,false));
      const auto resumed=[&]{return checked()&&observed->phase==engine::ManagedPhase::Seeding&&*observed->superSeeding;};
      QTRY_VERIFY_WITH_TIMEOUT(resumed(),5000);
    }
    const auto closed=(*owner)->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased);
    if(enabled&&complete){
      test::write(fixture.profile+"/biglybt.config","d17:Use Super Seedingi0ee");
      owner=engine::PersistentSession::create({81,82,83});
      QVERIFY(owner&&(*owner)->configureNetwork(route));
      const auto restarted=(*owner)->startManaged(*lease,{*fixture.hash,0,true,false});
      QVERIFY2(restarted,restarted?"":restarted.error().message.c_str());
      const auto seeding=[&]{return checked()&&observed->phase==engine::ManagedPhase::Seeding;};
      QTRY_VERIFY_WITH_TIMEOUT(seeding(),15000);
      QCOMPARE(*observed->superSeeding,false);
      const auto released=(*owner)->close(std::chrono::steady_clock::now()+5s);
      QVERIFY(released.sessionJoined&&released.retirement.storageReleased);
    }
  }
  void originalExternalSeedCanSupplyPayload_data() {
    QTest::addColumn<bool>("pieceProtocol");
    QTest::addColumn<bool>("enabled");
    QTest::newRow("getright-range") << false << true;
    QTest::newRow("webseed-piece") << true << true;
    QTest::newRow("startup-disabled-range") << false << false;
    QTest::newRow("startup-disabled-piece") << true << false;
  }
  void originalExternalSeedCanSupplyPayload() {
    QFETCH(bool,pieceProtocol);
    QFETCH(bool,enabled);
    test::OwnedEngineFixture fixture(false);
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost,0));
    const auto endpoint="http://127.0.0.1:"+std::to_string(server.serverPort())+
        (pieceProtocol?"/pieces":"/sample.bin");
    const auto key=pieceProtocol?"httpseeds":"url-list";
    auto metainfo=core::Document::parse(test::read(fixture.stateFile).toStdString());
    QVERIFY(metainfo&&metainfo->replaceValue(key,"l"+std::to_string(endpoint.size())+':'+endpoint+'e'));
    test::write(fixture.stateFile,QByteArray::fromStdString(metainfo->serialize()));
    const auto settings=std::string("d28:PluginInfo.azextseed.enabledi")+(enabled?"1ee":"0ee");
    const auto saved=core::Document::parse(settings);
    QVERIFY(saved);
    test::write(fixture.profile+"/biglybt.config",QByteArray::fromStdString(settings));
    const auto external=engine::readNetworkPolicy(&*saved,{.mode=engine::NetworkMode::Normal});
    QVERIFY(external);
    QCOMPARE(external->webSeeds,enabled);
    auto route=policy(false);
    route.httpTrackers=false;
    route.webSeeds=external->webSeeds;

    const auto& expected=fixture.files.front().expected;
    const auto rawHash=QByteArray::fromHex(QByteArray::fromStdString(fixture.hash->hex()));
    int requests=0;
    int ranges=0;
    QByteArray failedRequest;
    connect(&server,&QTcpServer::newConnection,&server,[&] {
      while (auto* socket=server.nextPendingConnection()) {
        auto pending=std::make_shared<QByteArray>();
        connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
        connect(socket,&QTcpSocket::readyRead,socket,[&,socket,pending] {
          *pending+=socket->readAll();
          for (auto end=pending->indexOf("\r\n\r\n");end>=0;end=pending->indexOf("\r\n\r\n")) {
            const auto header=pending->first(end);
            pending->remove(0,end+4);
            const auto line=header.left(header.indexOf("\r\n"));
            qsizetype first=0,last=expected.size()-1;
            bool valid=line.startsWith("GET ");
            bool partial=false;
            if (pieceProtocol) {
              const auto uri=QUrl::fromEncoded("http://127.0.0.1"+line.split(' ').value(1));
              const QUrlQuery query(uri);
              bool number=false;
              const auto piece=query.queryItemValue("piece").toInt(&number);
              valid=valid&&uri.path()=="/pieces"&&number&&piece>=0&&piece<expected.size()/16384&&
                  QByteArray::fromPercentEncoding(query.queryItemValue("info_hash",QUrl::FullyEncoded).toLatin1())==rawHash;
              first=static_cast<qsizetype>(piece)*16384;
              last=first+16383;
            } else {
              valid=valid&&line.startsWith("GET /sample.bin ");
              for (auto field:header.split('\n')) {
                field=field.trimmed().toLower();
                if (field.startsWith("range: bytes=")) {
                  auto parts=field.sliced(13).split('-');
                  bool lower=false,upper=false;
                  first=parts.value(0).toLongLong(&lower);
                  last=parts.value(1).toLongLong(&upper);
                  valid=valid&&parts.size()==2&&lower&&upper;
                  partial=true;
                }
              }
            }
            if (!valid||first<0||last<first||last>=expected.size()) {
              failedRequest=header;
              socket->abort();
              return;
            }
            ++requests;
            const auto body=expected.sliced(first,last-first+1);
            auto response=QByteArray(partial?"HTTP/1.1 206 Partial Content\r\n":"HTTP/1.1 200 OK\r\n");
            response+="Content-Type: application/octet-stream\r\nContent-Length: "+QByteArray::number(body.size())+"\r\n";
            if (partial) {
              ++ranges;
              response+="Content-Range: bytes "+QByteArray::number(first)+'-'+QByteArray::number(last)+'/'+
                  QByteArray::number(expected.size())+"\r\n";
            }
            socket->write(response+"\r\n"+body);
          }
        });
      }
    });
    auto lease=storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    auto owner=engine::PersistentSession::create({911,912,913});
    QVERIFY(owner&&(*owner)->configureNetwork(route)&&(*owner)->startIdle(*lease));
    QVERIFY((*owner)->startManaged(*lease,{.hash=*fixture.hash,.forceStart=true}));
    if (enabled) {
      QTRY_VERIFY_WITH_TIMEOUT(([&] {
        const auto status=pollDownload(**owner);
        return !failedRequest.isEmpty()||(status&&status->complete&&status->received>0);
      }()),18000);
      QVERIFY2(failedRequest.isEmpty(),failedRequest.constData());
      QVERIFY(requests>0);
      QVERIFY(pieceProtocol||ranges>0);
    } else {
      QTRY_VERIFY_WITH_TIMEOUT(([&] {
        const auto status=pollDownload(**owner);
        return status&&status->checked&&status->phase==engine::ManagedPhase::Downloading;
      }()),5000);
      for (int index=0;index<10;++index) {
        QVERIFY((*owner)->poll());
        QTest::qWait(100);
      }
      QCOMPARE(requests,0);
      QVERIFY(failedRequest.isEmpty());
    }
    const auto closed=(*owner)->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased&&!closed.checkpointFailure);
    QCOMPARE(test::read(fixture.payload+"/sample.bin"),enabled?expected:QByteArray(expected.size(),'\0'));
  }
  void trackerHealthScopesFailuresToTheirActualRouteAndUrl() {
    engine::detail::ManagedTrackerHealth health;
    using O=engine::detail::ManagedTrackerHealth::Outcome;
    const lt::tcp::endpoint v4{lt::make_address("127.0.0.1"),23001},v6{lt::make_address("::1"),23001};
    health.observe("http://owned.invalid/announce",v4,1,O::Announcing);QCOMPARE(health.snapshot().state,1);
    health.observe("http://owned.invalid/announce",v4,1,O::Reply,{},17);QCOMPARE(health.snapshot().peers,17);
    health.observe("http://owned.invalid/announce",v6,1,O::Skipped);QCOMPARE(health.routeSnapshot("http://owned.invalid/announce",v6,1).state,4);QCOMPARE(health.routeSnapshot("http://owned.invalid/announce",v4,1).state,2);QCOMPARE(health.snapshot().state,2);QVERIFY(health.snapshot().detail.empty());
    health.observe("http://backup.invalid/announce",v4,1,O::Error,"HTTP 400");QCOMPARE(health.snapshot().state,2);QCOMPARE(health.snapshot().peers,17);
    health.observe("http://owned.invalid/announce",v4,1,O::Announcing);QCOMPARE(health.snapshot().state,2);
    health.observe("http://owned.invalid/announce",v4,1,O::Error,"HTTP 400 Bad request");QCOMPARE(health.snapshot().state,3);QCOMPARE(health.snapshot().detail,std::string("HTTP 400 Bad request"));
    health.observe("http://owned.invalid/announce",v4,1,O::Reply);QCOMPARE(health.snapshot().state,2);
    engine::detail::ManagedTrackerHealth skipped;skipped.observe("http://owned.invalid/announce",v6,1,O::Skipped);
    QCOMPARE(skipped.snapshot().state,3);QCOMPARE(skipped.routeSnapshot("http://owned.invalid/announce",v6,1).state,4);QVERIFY(skipped.snapshot().detail.find("request was not sent")!=std::string::npos);
  }
  void rpcOnlyReportsCurrentUnambiguousTrackerFailures() {
    engine::detail::ManagedTrackerHealth health;
    using Outcome = engine::detail::ManagedTrackerHealth::Outcome;
    using Error = engine::RpcTrackerError;
    const lt::tcp::endpoint peer{lt::make_address("127.0.0.1"), 23001};
    const std::string first = "http://first.invalid/announce";
    const std::string second = "http://second.invalid/announce";
    const Error refused{2, "Failed (Owned first failure)"};
    health.setRpcTrackerUrls({first}, 1);
    QCOMPARE(health.rpcError(), std::optional{Error{}});
    health.observe(first, peer, 1, Outcome::Announcing, {}, -1, {}, 2);
    health.observe(first, peer, 1, Outcome::Error, {}, -1, refused, 3);
    QCOMPARE(health.rpcError(), std::optional{refused});
    health.observe(first, peer, 1, Outcome::Announcing, {}, -1, {}, 4);
    health.observe(first, peer, 1, Outcome::Skipped, {}, -1, {}, 5);
    QCOMPARE(health.rpcError(), std::optional{refused});
    health.observe(first, peer, 1, Outcome::Reply, {}, 0, {}, 7);
    QVERIFY(!health.rpcError());
    health.observe(first, peer, 1, Outcome::Announcing, {}, -1, {}, 8);
    health.observe(first, peer, 1, Outcome::Reply, {}, 0, Error{}, 9);
    QCOMPARE(health.rpcError(), std::optional{Error{}});
    health.observe(first, peer, 1, Outcome::Announcing, {}, -1, {}, 10);
    health.setRpcTrackerUrls({first}, 11);
    health.observe(first, peer, 1, Outcome::Error, {}, -1, refused, 12);
    QVERIFY(!health.rpcError());
    health.setRpcTrackerUrls({second}, 13);
    health.observe(first, peer, 1, Outcome::Error, {}, -1, refused, 14);
    QCOMPARE(health.rpcError(), std::optional{Error{}});
    health.loseRpcOutcome();
    QVERIFY(!health.rpcError());
    health.setRpcTrackerUrls({}, 15);
    QCOMPARE(health.rpcError(), std::optional{Error{}});

    engine::detail::ManagedTrackerHealth multiple;
    multiple.setRpcTrackerUrls({first, second}, 1);
    multiple.observe(first, peer, 1, Outcome::Announcing, {}, -1, {}, 2);
    multiple.observe(first, peer, 1, Outcome::Error, "Timeout", -1, {}, 3);
    multiple.observe(second, peer, 1, Outcome::Announcing, {}, -1, {}, 4);
    multiple.observe(second, peer, 1, Outcome::Error, {}, -1, refused, 5);
    QVERIFY(!multiple.rpcError());
  }
  void rpcTrackerTerminalsRetainPeerCountUntilTheNextReply() {
    engine::detail::ManagedTrackerHealth health;
    using Outcome = engine::detail::ManagedTrackerHealth::Outcome;
    const lt::tcp::endpoint v4{lt::make_address("127.0.0.1"), 23001};
    const lt::tcp::endpoint v6{lt::make_address("::1"), 23001};
    const std::string url = "http://owned.invalid/announce";
    health.setRpcTrackerUrls({url}, 1);
    health.observe(url, v4, 1, Outcome::Announcing, {}, -1, {}, 2);
    health.observe(url, v4, 1, Outcome::Reply, {}, 17, engine::RpcTrackerError{}, 3);
    health.observe(url, v4, 1, Outcome::Announcing, {}, -1, {}, 4);
    const auto current = health.rpcTrackerTerminals();
    QVERIFY(current);
    QCOMPARE(current->at(url).completedNanos, 3);
    QCOMPARE(current->at(url).peers, 17);
    QCOMPARE(current->at(url).succeeded, std::optional{true});
    health.observe(url, v6, 1, Outcome::Announcing, {}, -1, {}, 2);
    health.observe(url, v6, 1, Outcome::Reply, {}, 9, engine::RpcTrackerError{}, 3);
    const auto tied = health.rpcTrackerTerminals();
    QVERIFY(tied);
    QCOMPARE(tied->at(url).completedNanos, 3);
    QVERIFY(!tied->at(url).succeeded);
    const engine::RpcTrackerError refused{2, "Failed (Tracker refusal)"};
    health.observe(url, v4, 1, Outcome::Error, {}, -1, refused, 5);
    const auto failed = health.rpcTrackerTerminals();
    QVERIFY(failed);
    QCOMPARE(failed->at(url).completedNanos, 5);
    QCOMPARE(failed->at(url).peers, 17);
    QCOMPARE(failed->at(url).succeeded, std::optional{false});
    QCOMPARE(failed->at(url).result, refused.message);
    health.setRpcTrackerUrls({"http://replacement.invalid/announce"}, 6);
    const auto replaced = health.rpcTrackerTerminals();
    QVERIFY(replaced && !replaced->contains(url));
  }
  void http400PreservesActualBodyAndLimitsIt_data(){
    QTest::addColumn<bool>("large");QTest::newRow("body-with-controls")<<false;QTest::newRow("bounded-large-body")<<true;
  }
  void http400PreservesActualBodyAndLimitsIt(){
    QFETCH(bool,large);test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);
    QTcpServer server;QVERIFY(server.listen(QHostAddress::LocalHost,0));
    QByteArray body=large?QByteArray("OWNED-BEGIN:")+QByteArray(6000,'x')+"MUST-NOT-APPEAR":QByteArray("OWNED-400-REASON\r\n")+QByteArray(1,'\0')+"END";
    connect(&server,&QTcpServer::newConnection,&server,[&]{while(server.hasPendingConnections()){
      auto* socket=server.nextPendingConnection();auto pending=std::make_shared<QByteArray>();connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
      connect(socket,&QTcpSocket::readyRead,socket,[&,socket,pending]{*pending+=socket->readAll();if(!pending->contains("\r\n\r\n")){return;}
        socket->write("HTTP/1.1 400 Bad Request\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body);socket->disconnectFromHost();pending->clear();});
    }});
    auto settings=test::localSettings();settings.set_int(lt::settings_pack::alert_mask,static_cast<int>(lt::alert_category::error|lt::alert_category::tracker|lt::alert_category::status));
    lt::session sdk(settings);const auto raw=test::read(fixture.stateFile).toStdString();lt::error_code error;
    auto metadata=std::make_shared<lt::torrent_info>(lt::span<const char>(raw.data(),raw.size()),error,lt::from_span);QVERIFY(!error);
    lt::add_torrent_params parameters;parameters.ti=std::move(metadata);parameters.save_path=fixture.payload.toStdString();parameters.trackers={"http://127.0.0.1:"+std::to_string(server.serverPort())+"/announce?passkey=generated-test-token"};
    parameters.flags&=~(lt::torrent_flags::paused|lt::torrent_flags::auto_managed);parameters.flags|=lt::torrent_flags::disable_dht|lt::torrent_flags::disable_lsd|lt::torrent_flags::disable_pex;
    const auto handle=sdk.add_torrent(parameters,error);QVERIFY(!error&&handle.is_valid());std::string reason;
    const auto rejected=[&]{std::vector<lt::alert*> alerts;sdk.pop_alerts(&alerts);for(const auto* alert:alerts){if(const auto* failed=lt::alert_cast<lt::tracker_error_alert>(alert);failed&&failed->error.value()==400){reason=failed->failure_reason();}}return !reason.empty();};
    QTRY_VERIFY_WITH_TIMEOUT(rejected(),15000);QVERIFY(reason.find("HTTP 400 response body:")!=std::string::npos);
    if(large){QVERIFY(reason.find("OWNED-BEGIN:")!=std::string::npos);QVERIFY(reason.find("MUST-NOT-APPEAR")==std::string::npos);QVERIFY(reason.find("truncated after 4096 bytes")!=std::string::npos);}
    else{QVERIFY(reason.find("OWNED-400-REASON")!=std::string::npos);QVERIFY(reason.find("\\x0D\\x0A\\x00END")!=std::string::npos);}
  }
  void httpTrackerActuallyDiscoversOwnedPeer_data() { trackerSourceCases(); }
  void ownedTrackerFailureReceiptKeepsResponseAndAdmission_data() {
    QTest::addColumn<bool>("observe");
    QTest::addColumn<bool>("httpError");
    QTest::addColumn<bool>("superseded");
    QTest::addColumn<bool>("earlierGap");
    QTest::addColumn<bool>("discardBuffered");
    QTest::newRow("bencoded-tracker-failure")<<true<<false<<false<<false<<false;
    QTest::newRow("http-status")<<true<<true<<false<<false<<false;
    QTest::newRow("observer-disabled")<<false<<false<<false<<false<<false;
    QTest::newRow("new-success-clears-the-startup-failure")<<true<<false<<true<<false<<false;
    QTest::newRow("new-refusal-after-unobserved-outcome")<<true<<false<<false<<true<<false;
    QTest::newRow("new-refusal-after-aborted-observation")<<true<<false<<false<<true<<true;
  }
  void ownedTrackerFailureReceiptKeepsResponseAndAdmission() {
    QFETCH(bool,observe);
    QFETCH(bool,httpError);
    QFETCH(bool,superseded);
    QFETCH(bool,earlierGap);
    QFETCH(bool,discardBuffered);
    test::OwnedEngineFixture fixture(false);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost,0));
    const QByteArray message="Torrent not authorised";
    const QByteArray laterMessage="Torrent is still not authorised";
    bool useLaterMessage=false;
    bool replySuccess=false;
    connect(&server,&QTcpServer::newConnection,&server,[&]{
      while(auto* socket=server.nextPendingConnection()){
        auto pending=std::make_shared<QByteArray>();
        connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
        connect(socket,&QTcpSocket::readyRead,socket,[&,socket,pending]{
          *pending+=socket->readAll();
          if(!pending->contains("\r\n\r\n")){return;}
          // Keep the independent scrape pending while testing the announce receipt.
          if (!pending->startsWith("GET /announce?")) { return; }
          const auto status=httpError?QByteArray("401 Unauthorized"):QByteArray("200 OK");
          const auto& activeMessage=useLaterMessage?laterMessage:message;
          const auto body="d14:failure reason"+QByteArray::number(activeMessage.size())+':'+activeMessage+'e';
          const auto response=replySuccess?QByteArray("d8:intervali3600e5:peers0:e"):body;
          socket->write("HTTP/1.1 "+status+"\r\nContent-Length: "+QByteArray::number(response.size())
              +"\r\nConnection: close\r\n\r\n"+response);
          socket->disconnectFromHost();
        });
      }
    });
    tracker(fixture,QStringLiteral("http://127.0.0.1:%1/announce").arg(server.serverPort()));
    auto lease=storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    auto owner=engine::PersistentSession::create({81,82,83});
    QVERIFY(owner);
    auto route=policy(false);
    route.context=engine::NetworkPolicyContext::ExistingLibraryPublic;
    QVERIFY((*owner)->configureNetwork(route));
    QVERIFY((*owner)->startIdle(*lease));
    (*owner)->observeTrackerAnnounces(observe&&(!earlierGap||discardBuffered));
    const auto started=(*owner)->startManaged(*lease,{*fixture.hash,0,true,false});
    QVERIFY2(started,started?"":started.error().message.c_str());
    const auto failed=[&]{
      const auto row=pollDownload(**owner);
      return row&&row->trackerState==3;
    };
    QTRY_VERIFY_WITH_TIMEOUT(failed(),15000);
    if(superseded){
      const auto active=(*owner)->managedDownloads();
      QVERIFY(active.size()==1);
      replySuccess=true;
      QVERIFY((*owner)->requestTorrentTracker(*fixture.hash,active.front().admission,false));
      const auto succeeded=[&]{const auto row=pollDownload(**owner);return row&&row->trackerState==2;};
      QTRY_VERIFY_WITH_TIMEOUT(succeeded(),15000);
    }
    if(earlierGap){
      const auto active=(*owner)->managedDownloads();
      QVERIFY(active.size()==1);
      (*owner)->observeTrackerAnnounces(false);
      (*owner)->observeTrackerAnnounces(true);
      // A second enable/disable turn must retain an outstanding gap until a drain.
      (*owner)->observeTrackerAnnounces(false);
      (*owner)->observeTrackerAnnounces(true);
      useLaterMessage=true;
      QVERIFY((*owner)->requestTorrentTracker(*fixture.hash,active.front().admission,false));
      const auto newFailure=[&]{
        const auto row=pollDownload(**owner);
        return row&&row->trackerErrorDetail.find(laterMessage.toStdString())!=std::string::npos;
      };
      QTRY_VERIFY_WITH_TIMEOUT(newFailure(),15000);
    }
    const auto events=(*owner)->takeTrackerAnnounces();
    if(observe&&!superseded&&!httpError){
      QVERIFY(!events.incomplete&&!events.results.empty());
      const auto active=(*owner)->managedDownloads();
      QVERIFY(active.size()==1);
      const auto& event=events.results.front();
      QCOMPARE(event.hash,*fixture.hash);
      QCOMPARE(event.admission,active.front().admission);
      QCOMPARE(events.earlierOutcomesUnobserved,earlierGap);
      QCOMPARE(event.trackerMessage,earlierGap?laterMessage.toStdString():message.toStdString());
    }else if(observe){
      QVERIFY(!events.incomplete&&events.results.size()==1);
      QVERIFY(events.results.front().trackerMessage.empty());
    }else{
      QVERIFY(events.results.empty());
      QVERIFY(events.incomplete);
    }
    QVERIFY((*owner)->takeTrackerAnnounces().results.empty());
    if (observe && !httpError && !superseded && !earlierGap && !discardBuffered) {
      const auto before = (*owner)->managedDownloads();
      QCOMPARE(before.size(), std::size_t{1});
#ifdef BIGLYBTC_TRACKER_FAILURE_REASON_SDK
      QVERIFY(before.front().rpcTrackerError);
      QCOMPARE(before.front().rpcTrackerError->code, 2);
#endif
      QVERIFY((*owner)->pauseManaged(*fixture.hash, true));
      const auto paused = (*owner)->managedDownloads();
      QCOMPARE(paused.size(), std::size_t{1});
      QVERIFY(paused.front().manuallyPaused);
      // A pending scrape can leave the paused tracker observation unavailable.
      QVERIFY(!paused.front().rpcTrackerError || *paused.front().rpcTrackerError == engine::RpcTrackerError{});
      QVERIFY((*owner)->pauseManaged(*fixture.hash, false));
      const auto resumed = (*owner)->managedDownloads();
      QCOMPARE(resumed.size(), std::size_t{1});
      QVERIFY(!resumed.front().manuallyPaused);
      QVERIFY(!resumed.front().rpcTrackerError || resumed.front().rpcTrackerError->code == 0);
    }
    const auto closed=(*owner)->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased);
  }
  void pausedTrackerErrorsRequireAConfiguredScrapeObserver() {
    test::OwnedEngineFixture fixture(false);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 30000);
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    const auto base = QStringLiteral("http://127.0.0.1:%1/announce").arg(server.serverPort());
    tracker(fixture, base + QStringLiteral("0"));
    auto metadata = core::Document::parse(test::read(fixture.stateFile).toStdString());
    QVERIFY(metadata);
    libtorrent::entry::list_type groups;
    for (int index = 0; index < 9; ++index) {
      groups.emplace_back(libtorrent::entry::list_type{
          libtorrent::entry((base + QString::number(index)).toStdString())});
    }
    QVERIFY(metadata->replaceValue("announce-list", test::encoded(libtorrent::entry(std::move(groups)))));
    test::write(fixture.stateFile, QByteArray::fromStdString(metadata->serialize()));
    auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    auto owner = engine::PersistentSession::create({81,82,83});
    QVERIFY(owner && (*owner)->configureNetwork(policy(false)) && (*owner)->startIdle(*lease));
    QVERIFY((*owner)->startManaged(*lease, {*fixture.hash, 0, true, false}));
    QVERIFY((*owner)->pauseManaged(*fixture.hash, true));
    const auto paused = (*owner)->managedDownloads();
    QCOMPARE(paused.size(), std::size_t{1});
    QVERIFY(paused.front().trackerConfigured && paused.front().manuallyPaused);
    QVERIFY(!paused.front().rpcTrackerError);
    const auto closed = (*owner)->close(std::chrono::steady_clock::now() + 5s);
    QVERIFY(closed.sessionJoined && closed.retirement.storageReleased);
  }
  void udpTrackerRefusalDoesNotAuthoriseRemoval(){
    test::OwnedEngineFixture fixture(false);
    const QHostAddress address(QStringLiteral("127.0.0.21"));
    QUdpSocket server;
    QVERIFY(server.bind(address,0));
    int refusals=0;
    connect(&server,&QUdpSocket::readyRead,&server,[&]{
      while(server.hasPendingDatagrams()){
        QByteArray request;
        request.resize(server.pendingDatagramSize());
        QHostAddress sender;
        quint16 port=0;
        if(server.readDatagram(request.data(),request.size(),&sender,&port)!=request.size()||request.size()<16){continue;}
        const auto action=number(request,8),transaction=number(request,12);
        QByteArray reply;
        if(action==0&&request.size()==16){
          append(reply,0);append(reply,transaction);append(reply,0x12345678);append(reply,0xabcdef01);
        }else if(action==1&&request.size()>=98){
          ++refusals;append(reply,3);append(reply,transaction);reply+="Torrent is not authorised";
        }else{continue;}
        server.writeDatagram(reply,sender,port);
      }
    });
    tracker(fixture,QStringLiteral("udp://%1:%2/announce").arg(address.toString()).arg(server.localPort()));
    auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);
    auto owner=engine::PersistentSession::create({81,82,83});QVERIFY(owner);
    auto route=policy(true);route.context=engine::NetworkPolicyContext::ExistingLibraryPublic;
    QVERIFY((*owner)->configureNetwork(route));QVERIFY((*owner)->startIdle(*lease));
    (*owner)->observeTrackerAnnounces(true);
    const auto started=(*owner)->startManaged(*lease,{*fixture.hash,0,true,false});
    QVERIFY2(started,started?"":started.error().message.c_str());
    const auto failed=[&]{const auto row=pollDownload(**owner);return row&&row->trackerState==3;};
    QTRY_VERIFY_WITH_TIMEOUT(failed(),15000);
    const auto download = pollDownload(**owner);
    QVERIFY(download);
    QCOMPARE(download->rpcTrackerError, std::optional{engine::RpcTrackerError{}});
    const auto events=(*owner)->takeTrackerAnnounces();
    QVERIFY(refusals>0&&!events.results.empty());
    QVERIFY(std::ranges::all_of(events.results,[](const auto& outcome){return outcome.trackerMessage.empty();}));
    const auto closed=(*owner)->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased);
  }
  void httpTrackerActuallyDiscoversOwnedPeer() {
    QFETCH(int, savedSource);
    QFETCH(bool, profileDefault);
    QFETCH(bool, expectedPeers);
    test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);
    QTcpServer server;QVERIFY(server.listen(QHostAddress::LocalHost,0));int requests=0;bool invalid=false;
    QList<QByteArray> requestedPeers;
    const auto rawHash=QByteArray::fromHex(QByteArray::fromStdString(fixture.hash->hex()));
    connect(&server,&QTcpServer::newConnection,&server,[&]{while(server.hasPendingConnections()) {
      auto* socket=server.nextPendingConnection();auto pending=std::make_shared<QByteArray>();
      connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
      connect(socket,&QTcpSocket::readyRead,socket,[&,socket,pending]{
        *pending+=socket->readAll();if(pending->size()>16384) { invalid=true;socket->abort();return; }
        if(!pending->contains("\r\n\r\n")) { return; }
        if(pending->startsWith("GET /scrape?info_hash=")) {
          // Regular scrape can run before the first announce reply is polled.
          const auto path=pending->mid(4,pending->indexOf(' ',4)-4);
          const QUrlQuery query(QUrl::fromEncoded(path));
          if(QByteArray::fromPercentEncoding(query.queryItemValue("info_hash",QUrl::FullyEncoded).toLatin1())!=rawHash) {
            invalid=true;socket->abort();return;
          }
          const auto body="d5:filesd20:"+rawHash+"d8:completei4e10:downloadedi0e10:incompletei3eeee";
          socket->write("HTTP/1.1 200 OK\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body);
          socket->disconnectFromHost();pending->clear();return;
        }
        if(!pending->startsWith("GET /announce?")||!pending->contains("info_hash=")) { invalid=true;socket->abort();return; }
        ++requests;
        const auto request = pending->left(pending->indexOf("\r\n")).split(' ');
        if (request.size() == 3) {
          for (const auto& field : request.at(1).split('&')) {
            if (field.startsWith("numwant=") && !request.at(1).contains("event=stopped")) {
              requestedPeers.push_back(field.mid(8));
            }
          }
        }
        const QByteArray body="d8:completei4e10:incompletei3e8:intervali3600e5:peers6:"+peer(fixture.port())+'e';
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body);
        socket->disconnectFromHost();pending->clear();
      });
    }});
    tracker(fixture,QStringLiteral("http://127.0.0.1:%1/announce").arg(server.serverPort()),savedSource);
    auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);
    auto owner=engine::PersistentSession::create({71,72,73});QVERIFY(owner);
    auto dual=policy(false);dual.ipv6=true;dual.bindAddresses={"127.0.0.1","::1"};
    dual.trackerPeers=profileDefault;dual.context=engine::NetworkPolicyContext::ExistingLibraryPublic;
    QVERIFY((*owner)->configureNetwork(dual));QVERIFY((*owner)->startIdle(*lease));
    const auto started=(*owner)->startManaged(*lease,{*fixture.hash,0,true,false});
    QVERIFY2(started,started ? "" : started.error().message.c_str());
    const auto online=[&]{const auto row=pollDownload(**owner);return row && row->trackerState==2;};
    const auto completed=[&]{const auto row=pollDownload(**owner);return row && row->complete;};
    QTRY_VERIFY_WITH_TIMEOUT(online(),12000);QVERIFY(requests>0);QVERIFY(!invalid);
    QVERIFY(!requestedPeers.empty());
    for (const auto& value : requestedPeers) {
      bool valid = false;
      const auto count = value.toInt(&valid);
      QVERIFY(valid);
      QVERIFY(expectedPeers ? count > 0 : count == 0);
    }
    if (expectedPeers) { QTRY_VERIFY_WITH_TIMEOUT(completed(),30000); }
    else { QTest::qWait(400);QVERIFY(!completed()); }
    const auto row=pollDownload(**owner);QVERIFY(row);QCOMPARE(row->trackerPeers,expectedPeers ? 1 : 0);
    QVERIFY(trackerReportedCounts(**owner));
    const auto closed=(*owner)->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined);QVERIFY(closed.retirement.storageReleased);QVERIFY(fixture.accountingIntact(expectedPeers));
  }
  void udpTrackerActuallyDiscoversOwnedPeer_data() { trackerSourceCases(); }
  void udpTrackerActuallyDiscoversOwnedPeer() {
    QFETCH(int, savedSource);
    QFETCH(bool, profileDefault);
    QFETCH(bool, expectedPeers);
    test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);
    // The provider's UDP connection IDs are cached by address across sessions.
    const QHostAddress trackerAddress(QStringLiteral("127.0.0.%1").arg((profileDefault ? 4 : 8) + savedSource));
    QUdpSocket server;QVERIFY(server.bind(trackerAddress,0));int connects=0,announces=0;bool invalid=false;
    std::vector<std::uint32_t> requestedPeers;
    const auto rawHash=QByteArray::fromHex(QByteArray::fromStdString(fixture.hash->hex()));
    connect(&server,&QUdpSocket::readyRead,&server,[&]{while(server.hasPendingDatagrams()) {
      QByteArray request;request.resize(server.pendingDatagramSize());QHostAddress sender;quint16 port=0;
      if(server.readDatagram(request.data(),request.size(),&sender,&port)!=request.size()||request.size()<16) { invalid=true;continue; }
      const auto action=number(request,8), transaction=number(request,12);QByteArray reply;
      if(action==0&&request.size()==16) {
        ++connects;append(reply,0);append(reply,transaction);append(reply,0x12345678);append(reply,0xabcdef01);
      } else if(action==1&&request.size()>=98) {
        if (number(request,80) != 3) { requestedPeers.push_back(number(request,92)); }
        ++announces;append(reply,1);append(reply,transaction);append(reply,3600);append(reply,3);append(reply,4);reply+=peer(fixture.port());
      } else if(action==2&&request.size()==36&&request.sliced(16)==rawHash) {
        append(reply,2);append(reply,transaction);append(reply,4);append(reply,0);append(reply,3);
      } else { invalid=true;continue; }
      server.writeDatagram(reply,sender,port);
    }});
    tracker(fixture,QStringLiteral("udp://%1:%2/announce").arg(trackerAddress.toString()).arg(server.localPort()),savedSource);
    auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);
    auto owner=engine::PersistentSession::create({81,82,83});QVERIFY(owner);
    auto selected=policy(true);selected.trackerPeers=profileDefault;selected.context=engine::NetworkPolicyContext::ExistingLibraryPublic;
    QVERIFY((*owner)->configureNetwork(selected));QVERIFY((*owner)->startIdle(*lease));
    const auto started=(*owner)->startManaged(*lease,{*fixture.hash,0,true,false});
    QVERIFY2(started,started ? "" : started.error().message.c_str());
    const auto online=[&]{const auto row=pollDownload(**owner);return row && row->trackerState==2;};
    const auto completed=[&]{const auto row=pollDownload(**owner);return row && row->complete;};
    QTRY_VERIFY_WITH_TIMEOUT(online(),12000);QVERIFY(connects>0&&announces>0);QVERIFY(!invalid);
    QVERIFY(!requestedPeers.empty());
    for (const auto value : requestedPeers) { QVERIFY(expectedPeers ? value > 0 : value == 0); }
    if (expectedPeers) { QTRY_VERIFY_WITH_TIMEOUT(completed(),30000); }
    else { QTest::qWait(400);QVERIFY(!completed()); }
    const auto row=pollDownload(**owner);QVERIFY(row);QCOMPARE(row->trackerPeers,expectedPeers ? 1 : 0);
    QVERIFY(trackerReportedCounts(**owner));
    const auto closed=(*owner)->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined);QVERIFY(closed.retirement.storageReleased);QVERIFY(fixture.accountingIntact(expectedPeers));
  }
};
QTEST_GUILESS_MAIN(ManagedTrackerTests)
#include "managed_tracker_tests.moc"
