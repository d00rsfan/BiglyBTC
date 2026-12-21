#include "mainline_dht.hpp"
#include <QElapsedTimer>
#include "owned_mainline_krpc.hpp"
#include "queued_mainline_scrape.hpp"
#include "library_commands.hpp"
#include "persistent_session.hpp"
#include "magnet_intake.hpp"
#include "managed_storage.hpp"
#include "managed_file_details.hpp"
#include "managed_tracker_responses.hpp"
#include "download_archive.hpp"
#include "file_operations.hpp"
#include "torrent_intake.hpp"
#include "original_torrent_identity_lt.hpp"
#include "mainline_checkpoint.hpp"
#include "owned_engine_fixture.hpp"

#include <QNetworkDatagram>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtTest>
#include <zlib.h>
#include <sys/inotify.h>
#include <unistd.h>
#include <QScopeGuard>

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace biglybtc;
using namespace std::chrono_literals;
namespace lt = libtorrent;
using OwnedKrpc=test::mainline::OwnedKrpc;

QByteArray bytes(std::string_view value) { return QByteArray(value.data(), static_cast<qsizetype>(value.size())); }
QByteArray string(const QByteArray& value) { return QByteArray::number(value.size()) + ':' + value; }
QByteArray dictionary(const std::map<QByteArray,QByteArray>& values) {
  QByteArray result("d");
  for (const auto& [key,value] : values) { result += string(key); result += value; }
  return result + 'e';
}
QByteArray list(const std::vector<QByteArray>& values) {
  QByteArray result("l"); for (const auto& value : values) { result += value; } return result + 'e';
}
QByteArray gzipOwned(const QByteArray& input){
  z_stream stream{};test::require(::deflateInit2(&stream,Z_BEST_SPEED,Z_DEFLATED,31,8,Z_DEFAULT_STRATEGY)==Z_OK,"Owned cache gzip init");
  QByteArray output(static_cast<qsizetype>(::deflateBound(&stream,static_cast<uLong>(input.size()))),'\0');
  stream.next_in=reinterpret_cast<Bytef*>(const_cast<char*>(input.constData()));stream.avail_in=static_cast<uInt>(input.size());
  stream.next_out=reinterpret_cast<Bytef*>(output.data());stream.avail_out=static_cast<uInt>(output.size());
  const auto rc=::deflate(&stream,Z_FINISH);const auto size=stream.total_out;::deflateEnd(&stream);
  test::require(rc==Z_STREAM_END,"Owned cache gzip finish");output.resize(static_cast<qsizetype>(size));return output;
}
lt::sha1_hash hash(char value) { const QByteArray raw(20,value); return lt::sha1_hash(raw.constData()); }
const core::Node* field(const core::Node& value, std::string_view key, core::Node::Type type) {
  const auto* found=value.find(key); return found && found->type==type ? found : nullptr;
}
QByteArray compact(unsigned short port) {
  QByteArray result; result.append(char(127)); result.append(char(0)); result.append(char(0)); result.append(char(1));
  result.append(static_cast<char>(port >> 8)); result.append(static_cast<char>(port & 255)); return result;
}
QByteArray originalCache(unsigned short port) {
  // Original f929 cache schema. The stored verification bit is only historical
  // input: the real KRPC fixture must answer before it can supply metadata peers.
  const auto contact=dictionary({{"addr",string(compact(port))},{"id",string(QByteArray(20,'K'))},
      {"created","i800e"},{"lastSeen","i995e"},{"failedCount","i0e"},{"verified","i1e"}});
  return dictionary({{"mainEntries",list(port?std::vector<QByteArray>{contact}:std::vector<QByteArray>{})},
      {"replacements",list({})},{"oldKey",string(QByteArray(20,'R'))},{"timestamp","i1000e"},
      {"opaque",string(QByteArray::fromHex("00ff51"))}});
}
engine::NetworkPolicy localPolicy() {
  engine::NetworkPolicy result;
  result.mode=engine::NetworkMode::Normal; result.dht=true; result.ipv6=false;
  result.bindAddresses={"127.0.0.1"}; result.mainlineIpv4=true; result.mainlineIpv6=false;
  return result;
}
// Reserve a concrete owned port rather than depending on a production default.
// If the peer already owns its UDP port, that existing bind excludes it too.
unsigned short dhtPort(unsigned short peerPort=0) {
  QUdpSocket peerReservation, reservation;
  if (peerPort) { static_cast<void>(peerReservation.bind(QHostAddress::LocalHost,peerPort,QUdpSocket::DontShareAddress)); }
  test::require(reservation.bind(QHostAddress::LocalHost,0,QUdpSocket::DontShareAddress),"Cannot reserve owned DHT port");
  const auto result=reservation.localPort();
  test::require(result!=0 && result!=peerPort,"Owned DHT and advertised peer ports overlap");
  return result;
}

engine::MainlineDhtOptions options(const OwnedKrpc& fixture,unsigned short peerPort) {
  engine::MainlineDhtOptions result;
  result.port=dhtPort(peerPort); result.ipv4=true; result.ipv6=false;
  result.bootstrapNodes={{"127.0.0.1",fixture.port()}}; result.onlyPeerBootstrap=false;
  return result;
}
struct Observations {
  QString failure;
  std::vector<engine::MainlineDhtPeers> values;
  bool pump(engine::MainlineDhtService& service) {
    auto result=service.poll();
    if (!result) {
      if (failure.isEmpty()) { failure = QString::fromStdString(result.error().message); }
      return false;
    }
    for (auto& row:*result) {
      for (const auto& peer:row.peers) {
        if (!peer.address().is_loopback() || peer.address().is_unspecified() || peer.port()==0) {
          failure=QStringLiteral("Service exposed an invalid/non-owned endpoint");
        }
      }
      values.push_back(std::move(row));
    }
    return true;
  }
  bool contains(const lt::sha1_hash& wanted,unsigned short port) const {
    return std::ranges::any_of(values,[&](const auto& row){
      return row.hash==wanted && std::ranges::any_of(row.peers,[&](const auto& peer){return peer.address().is_loopback() && peer.port()==port;});
    });
  }
};
std::unique_ptr<engine::MainlineDhtService> service(const OwnedKrpc& fixture,unsigned short peerPort) {
  auto created=engine::MainlineDhtService::create(localPolicy(),options(fixture,peerPort));
  test::require(created.has_value(),"Cannot create actual owned Mainline service"); return std::move(*created);
}
struct Client {
  QTemporaryDir root{QStringLiteral("/tmp/biglybtc-mainline-magnet-XXXXXX")};
  QString profile,payload,sentinel;
  std::optional<storage::ProfileLease> lease;
  Client() {
    test::require(root.isValid(),"Cannot create owned Mainline client");
    profile=root.path()+"/profile"; payload=root.path()+"/payload"; sentinel=root.path()+"/sentinel";
    test::require(QDir().mkpath(profile),"Cannot create owned Mainline profile"); test::write(sentinel,"unchanged-owned-sentinel");
    auto held=storage::ProfileLease::acquire(profile.toStdString()); test::require(held.has_value(),"Cannot hold Mainline profile");
    lease.emplace(std::move(*held));
  }
};
std::unique_ptr<engine::PersistentSession> owner(std::uint64_t epoch=7103) {
  auto created=engine::PersistentSession::create({7101,7102,epoch});
  test::require(created.has_value(),"Mainline owner tests require actual source-bound runtime"); return std::move(*created);
}
std::optional<engine::PendingMagnetStatus> pending(engine::PersistentSession& owner,const core::TorrentHash& wanted) {
  const auto rows=owner.pendingMagnets(); const auto found=std::ranges::find_if(rows,[&](const auto& row){return row.hash==wanted;});
  return found==rows.end()?std::nullopt:std::optional{*found};
}
// Actual incoming TCP/BEP5 peer. A FAST reject_request after PORT frames is an
// ordered network-executor barrier, not a sleep or an owner/provider test hook.
class PortPeer final {
  QTcpSocket socket_;
  QByteArray input_,hash_;
  bool handshake_=false;
  void fail(const char* value){if(failure.isEmpty()){failure=QString::fromLatin1(value);}socket_.abort();}
  static void append32(QByteArray& value,quint32 n){for(int shift=24;shift>=0;shift-=8){value+=static_cast<char>(n>>shift);}}
  static quint32 read32(const QByteArray& value){quint32 n=0;for(int i=0;i<4;++i){n=(n<<8)|static_cast<unsigned char>(value[i]);}return n;}
  void receive(){
    input_+=socket_.readAll();if(input_.size()>256*1024){fail("Owned PORT peer receive bound");return;}
    if(!handshake_){
      if(input_.size()<68){return;}
      if(input_[0]!=19||input_.mid(1,19)!="BitTorrent protocol"||input_.mid(28,20)!=hash_){fail("Owned PORT handshake identity mismatch");return;}
      dhtSupported=(static_cast<unsigned char>(input_[27])&1)!=0;
      if((static_cast<unsigned char>(input_[27])&4)==0){fail("Owned PORT barrier requires actual negotiated FAST");return;}
      input_.remove(0,68);handshake_=true;
    }
    while(input_.size()>=4){
      const auto n=read32(input_);if(n>128*1024){fail("Owned PORT frame bound");return;}
      if(input_.size()<static_cast<qsizetype>(n)+4){return;}
      const auto body=input_.mid(4,n);input_.remove(0,static_cast<qsizetype>(n)+4);
      if(body.isEmpty()){continue;}
      const auto kind=static_cast<unsigned char>(body[0]);
      if(kind==9){
        if(body.size()!=3){fail("Malformed actual outgoing PORT");return;}
        const auto port=static_cast<unsigned short>((static_cast<unsigned char>(body[1])<<8)|static_cast<unsigned char>(body[2]));
        if(port==0){fail("Zero actual outgoing PORT");return;}advertised.push_back(port);
      }else if(kind==16){
        if(body.size()!=13||read32(body.mid(1))!=0||read32(body.mid(5))!=0||read32(body.mid(9))!=16384){fail("Wrong ordered FAST rejection");return;}
        ++barriers;
      }else if(kind==7){fail("Owned empty managed peer unexpectedly supplied payload");return;}
    }
  }
public:
  QString failure;
  bool dhtSupported=false;
  int barriers=0;
  std::vector<unsigned short> advertised;
  PortPeer(unsigned short ownerPort,const core::TorrentHash& selected,QHostAddress source=QHostAddress(QStringLiteral("127.0.0.2"))){
    const auto raw=selected.bytes();test::require(raw.size()>=20,"PORT peer needs actual selected full identity");
    hash_=QByteArray(reinterpret_cast<const char*>(raw.data()),20);
    test::require(socket_.bind(source,0),"Cannot bind owned PORT source");
    QObject::connect(&socket_,&QTcpSocket::connected,&socket_,[this]{
      QByteArray handshake(68,'\0');handshake[0]=19;handshake.replace(1,19,"BitTorrent protocol");
      handshake[27]=5;handshake.replace(28,20,hash_);static unsigned serial=0;const auto peerId=QByteArray("-BCPORT-")+QByteArray::number(++serial).rightJustified(12,'0');
      handshake.replace(48,20,peerId);
      if(socket_.write(handshake)!=handshake.size()){fail("Owned PORT handshake write failed");}
      // Eight real pieces in OwnedEngineFixture; this peer has none.
      frame(QByteArray::fromHex("0500"));
    });
    QObject::connect(&socket_,&QTcpSocket::readyRead,&socket_,[this]{receive();});
    socket_.connectToHost(QHostAddress::LocalHost,ownerPort);
  }
  bool ready()const{return handshake_&&failure.isEmpty();}
  unsigned short port()const{return socket_.localPort();}
  void frame(const QByteArray& body){QByteArray packet;append32(packet,static_cast<quint32>(body.size()));packet+=body;if(socket_.write(packet)!=packet.size()){fail("Owned PORT frame write failed");}}
  void sendPort(unsigned short port,int copies=1){
    QByteArray body(1,char(9));body+=static_cast<char>(port>>8);body+=static_cast<char>(port&255);
    for(int i=0;i<copies;++i){frame(body);}
  }
  void barrier(){QByteArray request(1,char(6));append32(request,0);append32(request,0);append32(request,16384);frame(request);}
};
std::optional<engine::ManagedDownloadStatus> managed(engine::PersistentSession& actual,const core::TorrentHash& key){
  const auto rows=actual.managedDownloads();const auto found=std::ranges::find_if(rows,[&](const auto& row){return row.hash==key;});
  return found==rows.end()?std::nullopt:std::optional{*found};
}

} // namespace

class MainlineDhtTests final : public QObject {
  Q_OBJECT
private slots:

  void latePeerReplyCannotEnterReplacementAdmission_data() {
    QTest::addColumn<bool>("observeSwarm");
    QTest::newRow("peers") << false;
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    QTest::newRow("peers-and-estimates") << true;
#endif
  }

  void latePeerReplyCannotEnterReplacementAdmission() {
#ifndef BIGLYBTC_MAINLINE_PEERS_SDK
    QSKIP("The selected SDK does not correlate Mainline peer replies");
#else
    QFETCH(bool, observeSwarm);
    QTcpServer previousPeer, currentPeer;
    QVERIFY(previousPeer.listen(QHostAddress::LocalHost, 0));
    QVERIFY(currentPeer.listen(QHostAddress::LocalHost, 0));
    OwnedKrpc fixture(previousPeer.serverPort());
    const auto wanted = hash('X');
    fixture.allow(wanted);
    fixture.scrapePeerItems(false);
    fixture.hold(wanted);
    auto options = ::options(fixture, previousPeer.serverPort());
    options.bootstrapNodes.clear();
    auto created = engine::MainlineDhtService::create(localPolicy(), options);
    QVERIFY(created);
    auto& service = **created;
    Observations observed;
    QVERIFY(service.addNode({"127.0.0.1", fixture.port()}));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(service), fixture.bootstrapQueries > 0), 15000);
    QVERIFY(service.lookup(wanted, 71, observeSwarm));
    if (observeSwarm) {
      const auto refreshed = service.lookupAfterPeerBootstrap(wanted, 71);
      QVERIFY(refreshed && !*refreshed);
    }
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(service), fixture.gets(wanted) > 0 &&
        (!observeSwarm || fixture.scrapes() > 0)), 15000);
    if (observeSwarm) {
      const auto refreshed = service.lookupAfterPeerBootstrap(wanted, 71);
      QVERIFY(refreshed && !*refreshed);
    }
    QVERIFY(service.forget(wanted));
    QVERIFY(service.lookup(wanted, 72, observeSwarm));
    fixture.release();
    fixture.scrapeReply("BFse", true);
    fixture.peerPort(currentPeer.serverPort());
    fixture.allowWithExtraPeers(wanted, {currentPeer.serverPort(), currentPeer.serverPort()});
    const auto estimateSeen = [&] {
      return std::ranges::any_of(observed.values, [](const auto& reply) { return reply.swarm.has_value(); });
    };
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(service), observed.contains(wanted, currentPeer.serverPort()) &&
        (!observeSwarm || estimateSeen())), 15000);
    QVERIFY2(observed.failure.isEmpty(), qPrintable(observed.failure));
    QVERIFY2(fixture.failure.isEmpty(), qPrintable(fixture.failure));
    QVERIFY(!observed.contains(wanted, previousPeer.serverPort()));
    for (const auto& reply : observed.values) {
      QCOMPARE(reply.admission, std::uint64_t{72});
      QVERIFY(reply.request > 0);
      if (!reply.peers.empty()) { QCOMPARE(reply.peers.size(), std::size_t{1}); }
      if (reply.swarm) {
        QCOMPARE(reply.swarm->seeds, 0);
        QCOMPARE(reply.swarm->peers, 0);
      }
    }
    QVERIFY(service.close());
#endif
  }

  void mainlineAnnounceHistorySurvivesOrdinaryRetirement_data() {
    QTest::addColumn<bool>("mayAnnounce");
    QTest::addColumn<bool>("fullV2");
    QTest::newRow("lookup-only") << false << false;
    QTest::newRow("full-v2-library-key") << false << true;
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    QTest::newRow("announce-with-swarm-estimates") << true << false;
#endif
  }

  void mainlineAnnounceHistorySurvivesOrdinaryRetirement() {
#ifndef BIGLYBTC_MAINLINE_PEERS_SDK
    QSKIP("The selected SDK does not correlate Mainline peer replies");
#else
    QFETCH(bool, mayAnnounce);
    QFETCH(bool, fullV2);
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    constexpr bool aggregateSwarm = true;
#else
    constexpr bool aggregateSwarm = false;
#endif
    test::OwnedEngineFixture source(false);
    const auto configPath = source.profile + "/biglybt.config";
    const auto inventoryPath = source.profile + "/downloads.config";
    const auto pluginEnabled = dictionary({{"Peer Source Selection Default.Plugin", "i1e"}});
    if (fullV2) {
      const auto name = source.files.front().relative.toUtf8();
      const auto piecesRoot = QCryptographicHash::hash(QByteArray("a"), QCryptographicHash::Sha256);
      const auto leaf = dictionary({{"length", "i1e"}, {"pieces root", string(piecesRoot)}});
      const auto info = dictionary({{"file tree", dictionary({{name, dictionary({{"", leaf}})}})},
          {"meta version", "i2e"}, {"name", string(name)}, {"piece length", "i16384e"}});
      const auto hash = QCryptographicHash::hash(info, QCryptographicHash::Sha256);
      const auto full = core::TorrentHash::parse(hash.toStdString());
      QVERIFY(full && full->bytes().size() == 32);
      auto metadata = core::Document::parse(test::read(source.stateFile).toStdString());
      QVERIFY(metadata && metadata->replaceValue("info", info.toStdString()));
      source.hash = *full;
      source.stateFile = source.profile + "/active/" + QString::fromStdString(full->hex()) + ".dat";
      test::write(source.stateFile, bytes(metadata->serialize()));
      test::write(source.payload + '/' + source.files.front().relative, "b");
      test::write(inventoryPath, dictionary({{"downloads", list({dictionary({
          {"torrent_hash", string(hash)}, {"torrent", string(source.stateFile.toUtf8())},
          {"save_dir", string(source.payload.toUtf8())}, {"save_file", string(name)}, {"persistent", "i1e"},
          {"state", "i75e"}, {"position", "i1e"}, {"downloaded", "i0e"}, {"uploaded", "i0e"},
          {"completedbytes", "i0e"}, {"file_priorities", "li1ee"}})})}}));
      test::write(configPath, pluginEnabled);
    }
    auto lease = storage::ProfileLease::acquire(source.native());
    QVERIFY(lease && source.hash);
    QTcpServer peer;
    QVERIFY(peer.listen(QHostAddress::LocalHost, 0));
    OwnedKrpc fixture(peer.serverPort());
    const auto wanted = lt::sha1_hash(reinterpret_cast<const char*>(source.hash->bytes().data()));
    fixture.allowWithExtraPeers(wanted, {peer.serverPort(), peer.serverPort()});
    fixture.scrapeReply("BFsd");
    fixture.scrapePeerItems(false);
    auto policy = localPolicy();
    policy.mainlinePort = dhtPort(peer.serverPort());
    policy.incomingTcp = mayAnnounce;
    policy.pluginPeers = !fullV2;
    auto actual = owner(7350);
    QVERIFY(actual->configureNetwork(policy));
    QVERIFY(actual->configureMainlineBootstrap({{"127.0.0.1", fixture.port()}}));
    QVERIFY(actual->startIdle(*lease));
    if (mayAnnounce) {
      QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value() && actual->tcpListenPort().has_value()), 12000);
      fixture.announcePort(*actual->tcpListenPort());
    }
    QVERIFY(actual->startManaged(*lease, {.hash = *source.hash, .forceStart = true}));
    const auto read = [&]() -> std::optional<engine::RpcMainlineScrape> {
      const auto result = engine::queryCurrentTorrent(*actual, *lease, *source.hash,
          {.storedTrackers = true, .trackerStats = true});
      return result ? result->details.rpcMainlineScrape : std::nullopt;
    };
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value() && read() && read()->peers == 1 &&
        (!aggregateSwarm || (read()->seeders == 1 && read()->leechers == 1)) &&
        (!mayAnnounce || fixture.announced(wanted) > 0)), 20000);
    const auto live = read();
    QVERIFY(live && live->running && live->completedSeconds > 0 && live->nextSeconds >= live->completedSeconds);
    QCOMPARE(live->seeders, aggregateSwarm ? 1 : -1);
    QCOMPARE(live->leechers, aggregateSwarm ? 1 : -1);
    QCOMPARE(fixture.scrapes() > 0, aggregateSwarm);
    QCOMPARE(fixture.announced(wanted) > 0, mayAnnounce);
    const auto checkHistory = [&] {
      const auto result = read();
      QVERIFY(result);
      QVERIFY(!result->running);
      QCOMPARE(result->peers, live->peers);
      QCOMPARE(result->seeders, live->seeders);
      QCOMPARE(result->leechers, live->leechers);
      QCOMPARE(result->completedSeconds, live->completedSeconds);
      QCOMPARE(result->nextSeconds, live->nextSeconds);
    };
    QVERIFY(actual->pauseManaged(*source.hash, true));
    checkHistory();
    const auto paused = actual->mainlineDiscovery();
    const auto previousGets = fixture.gets(wanted);
    QTest::qWait(1200);
    QVERIFY(actual->poll());
    QCOMPARE(actual->mainlineDiscovery().lookups, paused.lookups);
    QCOMPARE(actual->mainlineDiscovery().announces, paused.announces);
    QCOMPARE(actual->mainlineDiscovery().deliveredPeers, paused.deliveredPeers);
    QCOMPARE(fixture.gets(wanted), previousGets);
    fixture.hold(wanted);
    QVERIFY(actual->pauseManaged(*source.hash, false));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value() && read() && read()->running &&
        read()->nextSeconds > live->nextSeconds && fixture.gets(wanted) > previousGets), 12000);
    QCOMPARE(read()->completedSeconds, live->completedSeconds);
    QCOMPARE(actual->mainlineDiscovery().deliveredPeers, paused.deliveredPeers);
    QVERIFY(actual->stopManaged(*source.hash));
    fixture.release();
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value() && managed(*actual, *source.hash) &&
        !managed(*actual, *source.hash)->retained), 15000);
    QCOMPARE(actual->mainlineDiscovery().deliveredPeers, paused.deliveredPeers);
    checkHistory();
    QVERIFY(actual->forgetManaged(*source.hash));
    checkHistory();

    const auto savedState = test::read(source.stateFile);
    auto changed = core::Document::parse(savedState.toStdString());
    QVERIFY(changed && changed->find("attributes"));
    const auto attributes = core::encodeValue(*changed->find("attributes"));
    QVERIFY(attributes);
    auto denied = core::Document::parse(*attributes);
    QVERIFY(denied);
    const auto setAttributes = [&](const core::Document& values) {
      QVERIFY(changed->replaceValue("attributes", values.serialize()));
      test::write(source.stateFile, bytes(changed->serialize()));
    };
    for (const auto& [key, encoding] : std::array<std::pair<std::string_view, std::string_view>, 5>{{
        {"peersourcesdenied", "l6:Plugine"}, {"peersourcesdenied", "l3:DHTe"},
        {"peersourcesdenied", std::string_view("l4:D\0HTe", 8)}, {"networks", "l3:I2pe"},
        {"parameters", "d25:stats.download.added.timei123e" "e"}}}) {
      auto edited = *denied;
      QVERIFY(edited.replaceValue(key, std::string(encoding)));
      setAttributes(edited);
      QVERIFY(!read());
    }
    QVERIFY(denied->eraseValue("peersources"));
    setAttributes(*denied);
    if (fullV2) {
      QVERIFY(QFile::remove(configPath));
      QVERIFY(!read());
      test::write(configPath, "de");
      QVERIFY(!read());
    }
    test::write(configPath, dictionary({{"Peer Source Selection Default.Plugin", "i0e"}}));
    QVERIFY(!read());
    test::write(configPath, dictionary({{"Peer Source Selection Default.Plugin", "i2e"}}));
    QVERIFY(!read());
    QVERIFY(denied->eraseValue("networks"));
    setAttributes(*denied);
    test::write(configPath, dictionary({{"Network Selection Default.Public", "i0e"},
        {"Peer Source Selection Default.Plugin", "i1e"}}));
    QVERIFY(!read());
    if (fullV2) { test::write(configPath, pluginEnabled); }
    else { QVERIFY(QFile::remove(configPath)); }
    test::write(source.stateFile, savedState);
    auto noBackup = core::Document::parse(savedState.toStdString());
    QVERIFY(noBackup && noBackup->replaceValue("azureus_properties", "d17:dht_backup_enablei0ee"));
    test::write(source.stateFile, bytes(noBackup->serialize()));
    QVERIFY(!read());
    test::write(source.stateFile, savedState);
    checkHistory();

    const auto savedInventory = test::read(inventoryPath);
    auto inventory = core::Document::parse(savedInventory.toStdString());
    QVERIFY(inventory);
    const auto* downloads = inventory->find("downloads");
    QVERIFY(downloads && downloads->children.size() == 1);
    const auto encodedDownload = core::encodeValue(downloads->children.front());
    QVERIFY(encodedDownload);
    auto replaced = core::Document::parse(*encodedDownload);
    QVERIFY(replaced);
    const auto* creation = replaced->find("creationTime");
    QVERIFY(!creation); // Native and older Java records can omit creationTime.
    QVERIFY(replaced->replaceValue("creationTime", creation && creation->integer == 1 ? "i2e" : "i1e"));
    QVERIFY(inventory->replaceValue("downloads", "l" + replaced->serialize() + "e"));
    test::write(inventoryPath, bytes(inventory->serialize()));
    QVERIFY(!read());
    test::write(inventoryPath, savedInventory);
    checkHistory();

    if (mayAnnounce) {
      QVERIFY(storage::applyLibraryCommand(*lease, *source.hash, core::DownloadAction::Stop));
      test::write(source.payload + '/' + source.files.front().relative, source.files.front().expected);
      auto complete = core::Document::parse(savedState.toStdString());
      QVERIFY(complete && complete->replaceValue("resume", "d4:datad11:resume data8:" +
          std::string(8, '\1') + "5:validi1eee"));
      test::write(source.stateFile, bytes(complete->serialize()));
      checkHistory();
      const auto archived = storage::archiveStoppedDownload(*lease, *source.hash, 1700000000000);
      QVERIFY2(archived, archived ? "" : archived.error().message.c_str());
      actual->discardTrackerHistory(*source.hash);
      const auto restored = storage::restoreArchivedDownload(*lease, *source.hash);
      QVERIFY2(restored, restored ? "" : restored.error().message.c_str());
    } else {
      const auto metadataPath = source.root.path() + "/reimport.torrent";
      test::write(metadataPath, savedState);
      auto removal = storage::prepareFileOperation(*lease, {*source.hash, storage::FileOperationKind::RemoveKeepData});
      QVERIFY2(removal, removal ? "" : removal.error().message.c_str());
      const auto confirmed = storage::confirmFileOperation(*removal, removal->preview().approvalScopeDigest, false);
      QVERIFY(confirmed);
      const auto removed = storage::applyFileOperation(*lease, std::move(*removal), *confirmed);
      QVERIFY2(removed, removed ? "" : removed.error().message.c_str());
      actual->discardTrackerHistory(*source.hash);
      if (fullV2) {
        // Restore the same explicit key and generation to exercise the
        // removal fence independently of differences in a new intake row.
        test::write(source.stateFile, savedState);
        test::write(inventoryPath, savedInventory);
      } else {
        const auto reimported = storage::importTorrent(*lease, metadataPath.toStdString(), source.payload.toStdString(), true);
        QVERIFY2(reimported, reimported ? "" : reimported.error().message.c_str());
        QCOMPARE(*reimported, *source.hash);
      }
    }
    QVERIFY(engine::queryCurrentTorrent(*actual, *lease, *source.hash, {.storedTrackers = true}));
    QVERIFY(!read());
    QVERIFY2(fixture.failure.isEmpty(), qPrintable(fixture.failure));
    const auto closed = actual->close(std::chrono::steady_clock::now() + 5s);
    QVERIFY(closed.sessionJoined && closed.retirement.storageReleased && !closed.checkpointFailure);
#endif
  }

  void mainlinePassiveScrapeCombinesCountsAndKeepsAnnouncePeerHistory() {
    engine::RpcMainlineScrape announced{-1, -1, 200, false, 3, 1100, 200100};
    engine::RpcMainlineScrape passive{4, 7, 199, true, -1, 0, 199900};
    auto combined = engine::combineMainlineObservations(announced, 0, true, passive);
    QCOMPARE(combined.seeders, 4);
    QCOMPARE(combined.peers, 3);
    QCOMPARE(combined.completedSeconds, 200);
    QCOMPARE(combined.nextSeconds, 1100);
    QVERIFY(combined.running);

    passive.completedMillis = 201000;
    passive.completedSeconds = 201;
    combined = engine::combineMainlineObservations(announced, 0, true, passive);
    QCOMPARE(combined.leechers, 7);
    QCOMPARE(combined.peers, 3);
    QCOMPARE(combined.completedSeconds, 201);
    QCOMPARE(combined.nextSeconds, 0);
    QVERIFY(combined.running);

    passive.running = false;
    announced.running = true;
    combined = engine::combineMainlineObservations(announced, 0, true, passive);
    QCOMPARE(combined.nextSeconds, 1100);
    QVERIFY(combined.running);

    announced.running = false;
    announced.seeders = 5;
    combined = engine::combineMainlineObservations(announced, 202000, false, passive);
    QCOMPARE(combined.seeders, 5);
    QCOMPARE(combined.completedSeconds, 200);
    QCOMPARE(combined.nextSeconds, 0);
    QVERIFY(!combined.running);
  }

  void queuedScrapeUsesActualLiveNodesExplicitDialectAndNeverAnnounces(){
    test::OwnedEngineFixture saved(false);auto lease=storage::ProfileLease::acquire(saved.native());QVERIFY(lease);
    const auto inventoryBefore=test::read(saved.profile+"/downloads.config"),stateBefore=test::read(saved.stateFile);
    auto authority=engine::readSavedMainlineScrapeTargets(*lease);QVERIFY(authority);QCOMPARE(authority->size(),std::size_t{1});
    engine::QueuedMainlineScrapes consumer;QVERIFY(consumer.reconcile(*authority,0,0));QVERIFY(consumer.checkDue(100000));
    QTcpServer peer;QVERIFY(peer.listen(QHostAddress::LocalHost,0));
    const auto wanted=lt::sha1_hash(reinterpret_cast<const char*>(saved.hash->bytes().data())),other=hash('L');
    OwnedKrpc fixture(peer.serverPort());fixture.allow(wanted);fixture.allow(other);
    auto opts=options(fixture,peer.serverPort());opts.bootstrapNodes.clear();auto created=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY2(created,created?"":created.error().message.c_str());auto actual=std::move(*created);Observations observed;
    QVERIFY(actual->addNode({"127.0.0.1",fixture.port()}));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0),15000);QVERIFY(actual->lookup(wanted));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(wanted,peer.serverPort())||!observed.failure.isEmpty()||!fixture.failure.isEmpty()),15000);
    QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
    std::vector<engine::MainlineDhtScrape> replies;
    const auto pump=[&]{
      if(!observed.pump(*actual)){return true;}auto rows=actual->takeScrapes();
      if(!rows){observed.failure=QString::fromStdString(rows.error().message);return true;}
      for(auto& row:*rows){replies.push_back(std::move(row));}return !replies.empty();
    };
    auto first=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(first);QVERIFY(!actual->scrape(other,services::mainline_scrape::Dialect::OriginalBFse));
    QVERIFY(consumer.started(authority->front().hash,authority->front().scope,*first,123456));
    QVERIFY(actual->lookup(other));
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
    QCOMPARE(replies.size(),std::size_t{1});QCOMPARE(replies[0].round,*first);QCOMPARE(replies[0].hash,wanted);
    QCOMPARE(replies[0].summary.responses,std::size_t{1});QCOMPARE(replies[0].summary.seeds,1);QCOMPARE(replies[0].summary.peers,1);
    auto freshAuthority=engine::readSavedMainlineScrapeTargets(*lease);QVERIFY(freshAuthority);QCOMPARE(freshAuthority->size(),std::size_t{1});
    consumer.completed(*first,replies[0],freshAuthority->front(),100001,0);
    const auto estimates=consumer.estimates();QCOMPARE(estimates.size(),std::size_t{1});QCOMPARE(estimates[0].counts.seeds,1);QCOMPARE(estimates[0].startedWallMillis,123456);
    core::QueueTorrentFacts seed;
    seed.token=1;seed.complete=true;seed.sizeBytes=16384;
    seed.externallyNotFirstPriority=true;
    seed.swarm=core::QueueSwarm{1,0,true,true};
    const auto oldDecision=core::evaluateQueue(core::QueuePolicy{},std::span(&seed,1),{});
    QVERIFY(oldDecision);QCOMPARE(oldDecision->decisions.front().reason,core::QueueReason::IgnoreZeroPeers);
    const auto observedSwarm=consumer.queuedTrackerlessEstimate(*saved.hash,123457);
    QVERIFY(observedSwarm);
    seed.swarm=core::QueueSwarm{observedSwarm->counts.seeds,observedSwarm->counts.peers,true,true};
    const auto newDecision=core::evaluateQueue(core::QueuePolicy{},std::span(&seed,1),{});
    QVERIFY(newDecision);QCOMPARE(newDecision->decisions.front().action,core::QueueAction::Run);
    QCOMPARE(test::read(saved.profile+"/downloads.config"),inventoryBefore);QCOMPARE(test::read(saved.stateFile),stateBefore);QVERIFY(saved.intact(false));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(other,peer.serverPort())),15000);
    QCOMPARE(actual->status().announces,std::uint64_t{0});QCOMPARE(fixture.announced(wanted),0);QCOMPARE(fixture.announced(other),0);
    // Valid Bloom filters without any decoded peer items are ignored by the
    // original PeerLookupTask caller, independently of pure handler math.
    replies.clear();fixture.scrapePeerItems(false);auto filtersOnly=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(filtersOnly);
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QCOMPARE(replies[0].summary.responses,std::size_t{0});QCOMPARE(replies[0].summary.seeds,0);QCOMPARE(replies[0].summary.peers,0);
    fixture.scrapePeerItems(true);
    replies.clear();fixture.scrapeReply("BFsd");auto refused=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(refused);
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QCOMPARE(replies[0].summary.responses,std::size_t{0});QCOMPARE(replies[0].summary.seeds,0);
    replies.clear();auto explicitLt=actual->scrape(wanted,services::mainline_scrape::Dialect::LibtorrentBFsd);QVERIFY(explicitLt);
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QCOMPARE(replies[0].summary.responses,std::size_t{1});QCOMPARE(replies[0].summary.seeds,1);
    replies.clear();fixture.scrapeReply("BFse",true);auto zero=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(zero);
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QCOMPARE(replies[0].summary.responses,std::size_t{1});QCOMPARE(replies[0].summary.seeds,0);QCOMPARE(replies[0].summary.peers,0);
    // Saved completion controls only this source query preference. Payload
    // remains zero/unverified; no owner admission or verified bit is invented.
    auto completeState=core::Document::parse(stateBefore.toStdString(),storage::compatibleConfigLimits());QVERIFY(completeState);
    auto attributes=core::Document::parse("d10:parametersd8:dndflagsi0eee");QVERIFY(attributes);
    QVERIFY(completeState->replaceValue("attributes",attributes->serialize()));test::write(saved.stateFile,bytes(completeState->serialize()));
    auto inventory=core::Document::parse(inventoryBefore.toStdString(),storage::compatibleConfigLimits());QVERIFY(inventory);
    const auto& oldRow=inventory->find("downloads")->children[0];auto row=core::Document::parse(inventory->originalBytes().substr(oldRow.begin,oldRow.end-oldRow.begin),storage::compatibleConfigLimits());QVERIFY(row);
    QVERIFY(row->replaceValue("completedbytes","i131072e"));QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(saved.profile+"/downloads.config",bytes(inventory->serialize()));
    auto completedAuthority=engine::readSavedMainlineScrapeTargets(*lease);QVERIFY(completedAuthority);QCOMPARE(completedAuthority->size(),std::size_t{1});QVERIFY(completedAuthority->front().noSeeds);
    fixture.scrapeReply();fixture.scrapeNoSeeds(1);replies.clear();auto noSeeds=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse,completedAuthority->front().noSeeds);QVERIFY(noSeeds);
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QCOMPARE(replies[0].summary.responses,std::size_t{1});
    // LT evicts a known endpoint after a correlated changed-ID reply. Keep
    // this destructive control last, after all valid live-node queries.
    const auto beforeWrong=fixture.scrapes();fixture.scrapeNoSeeds(0);
    replies.clear();fixture.scrapeReply("BFse",false,true);auto wrong=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(wrong);
    QTRY_VERIFY_WITH_TIMEOUT(pump(),15000);QCOMPARE(replies[0].summary.responses,std::size_t{0});
    QCOMPARE(fixture.scrapes(),beforeWrong+1);
    test::write(saved.stateFile,stateBefore);test::write(saved.profile+"/downloads.config",inventoryBefore);QVERIFY(saved.intact(false));
    QVERIFY(fixture.scrapes()>=6);QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QVERIFY(actual->close());
  }
  void heldScrapeCancellationCannotPublishIntoSameHashFreshRound(){
    QTcpServer peer;QVERIFY(peer.listen(QHostAddress::LocalHost,0));OwnedKrpc fixture(peer.serverPort());
    const auto wanted=hash('C');fixture.allow(wanted);auto opts=options(fixture,peer.serverPort());opts.bootstrapNodes.clear();
    auto created=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY(created);auto actual=std::move(*created);Observations observed;
    QVERIFY(actual->addNode({"127.0.0.1",fixture.port()}));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0),15000);
    QVERIFY(actual->lookup(wanted));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(wanted,peer.serverPort())),15000);
    fixture.hold(wanted);auto old=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(old);
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.scrapes()==1||!fixture.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QVERIFY(actual->cancelScrape(*old));
    auto fresh=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(fresh);QVERIFY(*fresh!=*old);
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.scrapes()==2||!fixture.failure.isEmpty()),15000);
    fixture.release();std::vector<engine::MainlineDhtScrape> replies;
    QTRY_VERIFY_WITH_TIMEOUT(([&]{if(!observed.pump(*actual)){return true;}auto rows=actual->takeScrapes();if(!rows){return true;}for(auto& row:*rows){replies.push_back(std::move(row));}return !replies.empty();}()),15000);
    QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
    QCOMPARE(replies.size(),std::size_t{1});QCOMPARE(replies[0].round,*fresh);QCOMPARE(replies[0].summary.seeds,1);
    QCOMPARE(actual->status().announces,std::uint64_t{0});QVERIFY(actual->close());QVERIFY(!actual->takeScrapes());
  }
  void trackerResponseOwnershipIsNotLimitedToTheRingCapacity(){
#if BIGLYBTC_TRACKER_RESPONSE_BRIDGE
    if(!engine::detail::managedTrackerResponseRuntimePin()){QSKIP("Requires an approved tracker observer runtime");}
    test::OwnedEngineFixture source(false);auto lease=storage::ProfileLease::acquire(source.native());QVERIFY(lease);
    auto document=core::Document::parse(test::read(source.stateFile).toStdString());QVERIFY(document);libtorrent::error_code ec;const auto encoded=document->serialize();auto metadata=std::make_shared<libtorrent::torrent_info>(libtorrent::span<const char>(encoded.data(),encoded.size()),ec,libtorrent::from_span);QVERIFY(!ec);
    auto identity=storage::originalTorrentIdentityFromLibtorrent(*document,*metadata);QVERIFY(identity);
    engine::detail::LibraryTrackerResponses library;for(unsigned i=0;i<300;++i){library.emplace("generated-existing-"+std::to_string(i),std::make_shared<core::QueueOriginalTrackerResponse>());}
    libtorrent::add_torrent_params params;params.ti=metadata;params.trackers={"http://127.0.0.1:54321/announce"};params.flags|=libtorrent::torrent_flags::override_trackers;
    auto attached=engine::detail::attachManagedTrackerResponse(params,*lease,*identity,987,library);QVERIFY2(attached,"Per-torrent observer ring capacity must not cap the whole library");QVERIFY(!params.extensions.empty());QCOMPARE(library.size(),std::size_t{301});QCOMPARE(engine::detail::ManagedTrackerResponse::Capacity,std::uint64_t{256});
#else
    QSKIP("No tracker observer SDK");
#endif
  }
  void stoppedTrackerInventoryInvalidatesOnQueueAndDuplicate() {
    test::OwnedEngineFixture fixture(false);
    auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    const auto path = fixture.profile + "/downloads.config";
    const auto original = test::read(path);
    auto inventory = core::Document::parse(original.toStdString());
    QVERIFY(inventory);
    auto row = core::Document::parse(core::encodeValue(inventory->find("downloads")->children.front()).value());
    QVERIFY(row && row->replaceValue("state", "i70e"));
    const auto stopped = row->serialize();
    QVERIFY(inventory->replaceValue("downloads", "l" + stopped + "e"));
    test::write(path, bytes(inventory->serialize()));

    engine::SavedTrackerMetadataCache memo;
    std::vector<std::string> hashes;
    const auto read = [&] {
      return engine::readCurrentMainlineScrapeTargets(*lease, {}, false, &hashes,
          engine::SavedTrackerPurpose::MainlineBackup, nullptr, &memo);
    };
    for (int pass = 0; pass < 2; ++pass) {
      hashes.clear();
      auto result = read();
      QVERIFY(result && result->empty());
      QCOMPARE(hashes, std::vector<std::string>{fixture.hash->hex()});
    }
    QVERIFY(inventory->replaceValue("downloads", "l" + stopped + stopped + "e"));
    test::write(path, bytes(inventory->serialize()));
    QVERIFY(!read());
    QVERIFY(!read());
    test::write(path, original);
    auto queued = read();
    QVERIFY(queued && queued->size() == 1);
    QCOMPARE(queued->front().hash, *fixture.hash);
  }
  void savedTrackerMemoTracksModeAndPrunesRemovedHashes(){
    test::OwnedEngineFixture a(false), b(true);
    auto lease = storage::ProfileLease::acquire(a.native());
    QVERIFY(lease && a.hash != b.hash);
    auto inventory = core::Document::parse(test::read(a.profile + "/downloads.config").toStdString());
    auto other = core::Document::parse(test::read(b.profile + "/downloads.config").toStdString());
    QVERIFY(inventory && other);
    auto first = core::encodeValue(inventory->find("downloads")->children[0]);
    auto second = core::encodeValue(other->find("downloads")->children[0]);
    QVERIFY(first && second);
    test::write(a.profile + "/active/" + QString::fromStdString(b.hash->hex()) + ".dat", test::read(b.stateFile));
    const auto both = a.hash->hex() > b.hash->hex() ? *first + *second : *second + *first;
    const auto save = [&](const std::string& rows) {
      QVERIFY(inventory->replaceValue("downloads", "l" + rows + "e"));
      test::write(a.profile + "/downloads.config", bytes(inventory->serialize()));
    };
    engine::SavedTrackerMetadataCache memo(16, std::chrono::seconds(5));
    std::vector<std::string> hashes;
    const auto scan = [&](bool configured) {
      return engine::readCurrentMainlineScrapeTargets(*lease, {}, configured, &hashes,
          engine::SavedTrackerPurpose::MainlineBackup, nullptr, &memo);
    };
    save(both);
    QVERIFY(scan(false));
    QCOMPARE(memo.indexHits(), std::size_t{0});
    QVERIFY(scan(false));
    QCOMPARE(memo.indexHits(), std::size_t{1});
    QCOMPARE(hashes.size(), std::size_t{2});
    QVERIFY(hashes[0] < hashes[1]);
    QCOMPARE(memo.hits(), std::size_t{2});
    QVERIFY(scan(true));
    QCOMPARE(memo.indexHits(), std::size_t{2});
    QCOMPARE(memo.misses(), std::size_t{4});
    save(*first);
    QVERIFY(scan(true));
    QCOMPARE(memo.indexHits(), std::size_t{2});
    QCOMPARE(memo.size(), std::size_t{1});
    QCOMPARE(hashes, std::vector<std::string>{a.hash->hex()});
    save(both);
    QVERIFY(scan(true));
    QCOMPARE(memo.misses(), std::size_t{5});
    save(*first + *first);
    QVERIFY(!scan(true));
  }
  void periodicMetadataMemoSkipsUnchangedFilesAndNeverAuthorisesRequests(){
    test::OwnedEngineFixture a(false),b(true);auto lease=storage::ProfileLease::acquire(a.native());QVERIFY(lease);
    auto inventory=core::Document::parse(test::read(a.profile+"/downloads.config").toStdString()),other=core::Document::parse(test::read(b.profile+"/downloads.config").toStdString());QVERIFY(inventory&&other);
    const auto first=core::encodeValue(inventory->find("downloads")->children[0]),second=core::encodeValue(other->find("downloads")->children[0]);QVERIFY(first&&second);QVERIFY(inventory->replaceValue("downloads","l"+*first+*second+"e"));test::write(a.profile+"/downloads.config",bytes(inventory->serialize()));
    const auto copied=a.profile+"/active/"+QString::fromStdString(b.hash->hex())+".dat";test::write(copied,test::read(b.stateFile));const auto originalA=test::read(a.stateFile);
    const int fd=::inotify_init1(IN_CLOEXEC|IN_NONBLOCK);QVERIFY(fd>=0);const auto cleanup=qScopeGuard([&]{::close(fd);});QVERIFY(::inotify_add_watch(fd,(a.profile+"/active").toUtf8().constData(),IN_OPEN)>=0);
    const auto opens=[&]{int count=0;alignas(inotify_event) std::array<char,65536> buffer{};for(;;){const auto length=::read(fd,buffer.data(),buffer.size());if(length<=0){break;}for(std::size_t at=0;at<static_cast<std::size_t>(length);){const auto* event=reinterpret_cast<const inotify_event*>(buffer.data()+at);const QByteArray name(event->len?event->name:"");if((event->mask&IN_OPEN)&&(name==QFileInfo(a.stateFile).fileName().toUtf8()||name==QFileInfo(copied).fileName().toUtf8())){++count;}at+=sizeof(inotify_event)+event->len;}}return count;};
    engine::SavedTrackerMetadataCache memo;
    const auto read=[&](const core::TorrentHash* only=nullptr){auto value=engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,only,&memo);for(unsigned i=0;i<8&&!value&&value.error().code==storage::ErrorCode::Busy;++i){value=engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,only,&memo);}return value;};
    auto cold=read();QVERIFY(cold);QCOMPARE(cold->size(),std::size_t{2});QVERIFY(opens()>=2);const auto misses=memo.misses();
    auto warm=read();QVERIFY(warm);QCOMPARE(warm->size(),cold->size());for(std::size_t i=0;i<warm->size();++i){QCOMPARE((*warm)[i].scope,(*cold)[i].scope);}QCOMPARE(opens(),0);QCOMPARE(memo.misses(),misses);QVERIFY(memo.hits()>=2);
    // Even if explicitly supplied, the memo is bypassed for request-time validation.
    auto statisticsRow=core::Document::parse(*first);QVERIFY(statisticsRow);QVERIFY(statisticsRow->replaceValue("uploaded","i999e"));QVERIFY(statisticsRow->replaceValue("position","i99e"));QVERIFY(inventory->replaceValue("downloads","l"+statisticsRow->serialize()+*second+"e"));test::write(a.profile+"/downloads.config",bytes(inventory->serialize()));QVERIFY(read());QCOMPARE(opens(),0);
    engine::SavedTrackerMetadataCache bounded(1,std::chrono::seconds(1));
    auto partial=engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,nullptr,&bounded);QVERIFY(!partial&&partial.error().code==storage::ErrorCode::Busy);QCOMPARE(opens(),1);
    auto finished=engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,nullptr,&bounded);QVERIFY(finished);QCOMPARE(finished->size(),std::size_t{2});QCOMPARE(opens(),1);
    auto request=read(&*a.hash);QVERIFY(request);QCOMPARE(request->size(),std::size_t{1});QVERIFY(opens()>0);
    auto denied=core::Document::parse(originalA.toStdString());QVERIFY(denied);auto attrs=core::Document::parse(core::encodeValue(*denied->find("attributes")).value());QVERIFY(attrs&&attrs->replaceValue("peersourcesdenied","l3:DHTe"));QVERIFY(denied->replaceValue("attributes",attrs->serialize()));test::write(a.stateFile,bytes(denied->serialize()));
    auto changed=read();QVERIFY(changed);QCOMPARE(changed->size(),std::size_t{1});QCOMPARE(changed->front().hash,*b.hash);QVERIFY(opens()>0);QVERIFY(read());QCOMPARE(opens(),0);
    test::write(a.stateFile,originalA);QVERIFY(read());opens();
    libtorrent::entry entry(libtorrent::entry::dictionary_type{});entry["hash"]=std::string(reinterpret_cast<const char*>(a.hash->bytes().data()),a.hash->bytes().size());entry["attributes"]["networks"]=libtorrent::entry::list_type{libtorrent::entry("Public")};entry["attributes"]["peersourcesdenied"]=libtorrent::entry::list_type{libtorrent::entry("DHT")};libtorrent::entry cache(libtorrent::entry::dictionary_type{});cache["state"]=libtorrent::entry::list_type{entry};test::write(a.profile+"/active/cache.dat",gzipOwned(bytes(test::encoded(cache))));
    auto cachedDenial=read();QVERIFY(cachedDenial);QCOMPARE(cachedDenial->size(),std::size_t{1});QCOMPARE(cachedDenial->front().hash,*b.hash);QVERIFY(opens()>0);
    QVERIFY(QFile::remove(a.profile+"/active/cache.dat"));QVERIFY(read());opens();
    // A removed/malformed primary cannot be hidden by a previously cached result.
    QVERIFY(QFile::remove(copied));QVERIFY(!read());test::write(copied,"invalid");QVERIFY(!read());test::write(copied,test::read(b.stateFile));QVERIFY(read());opens();
    auto config=storage::ConfigFile::load(*lease,"biglybt.config");if(!config&&config.error().code==storage::ErrorCode::Missing){config=storage::ConfigFile::createMissing(*lease,"biglybt.config","de");}QVERIFY(config);QVERIFY(config->document().replaceValue("generated-option","i1e"));QVERIFY(config->save(*lease));QVERIFY(read());QVERIFY(opens()>0);
    auto otherLease=storage::ProfileLease::acquire(b.native());QVERIFY(otherLease);auto different=engine::readCurrentMainlineScrapeTargets(*otherLease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,nullptr,&memo);QVERIFY(different);QCOMPARE(different->size(),std::size_t{1});QVERIFY(different->front().scope!=(*cold)[1].scope);QCOMPARE(memo.size(),std::size_t{1});
  }
  void requestIndexRequiresFreshInventoryAndCacheBytes() {
    test::OwnedEngineFixture a(false), b(true);
    auto lease = storage::ProfileLease::acquire(a.native());
    auto other = storage::ProfileLease::acquire(b.native());
    QVERIFY(lease && other);
    engine::SavedTrackerMetadataCache memo(1, std::chrono::seconds(1));
    const auto read = [&](const storage::ProfileLease& profile, const core::TorrentHash& hash) {
      return engine::readCurrentMainlineScrapeTargets(profile, {}, false, nullptr,
          engine::SavedTrackerPurpose::MainlineBackup, &hash, &memo);
    };
    const auto path = a.profile + "/downloads.config";
    const auto original = test::read(path);
    const auto cachePath = a.profile + "/active/cache.dat";
    auto first = read(*lease, *a.hash);
    QVERIFY(first && first->size() == 1);
    auto second = read(*lease, *a.hash);
    QVERIFY(second && second->size() == 1);
    QCOMPARE(second->front().scope, first->front().scope);
    QCOMPARE(memo.indexHits(), std::size_t{1});
    QCOMPARE(memo.hits(), std::size_t{0});
    QCOMPARE(memo.misses(), std::size_t{0});
    const auto key = a.hash->bytes();
    const std::string raw(reinterpret_cast<const char*>(key.data()), key.size());
    libtorrent::entry row(libtorrent::entry::dictionary_type{});
    row["hash"] = raw;
    row["attributes"]["networks"] = libtorrent::entry::list_type{libtorrent::entry("Public")};
    row["attributes"]["peersourcesdenied"] = libtorrent::entry::list_type{libtorrent::entry("DHT")};
    libtorrent::entry cache(libtorrent::entry::dictionary_type{});
    cache["state"] = libtorrent::entry::list_type{row};
    test::write(cachePath, gzipOwned(bytes(test::encoded(cache))));
    auto denied = read(*lease, *a.hash);
    QVERIFY(denied && denied->empty());
    QCOMPARE(memo.indexHits(), std::size_t{1});
    test::write(cachePath, "broken");
    QVERIFY(!read(*lease, *a.hash));
    QVERIFY(QFile::remove(cachePath));
    auto restored = read(*lease, *a.hash);
    QVERIFY(restored && restored->size() == 1);
    auto doc = core::Document::parse(original.toStdString());
    QVERIFY(doc && doc->replaceValue("pause_data", "l20:" + raw + "e"));
    test::write(path, bytes(doc->serialize()));
    auto paused = read(*lease, *a.hash);
    QVERIFY(paused && paused->empty());
    test::write(path + ".bak", original);
    test::write(path, "broken");
    QVERIFY(!read(*lease, *a.hash));
    test::write(path, original);
    auto unpaused = read(*lease, *a.hash);
    QVERIFY(unpaused && unpaused->size() == 1);
    auto different = read(*other, *a.hash);
    QVERIFY(different && different->empty());
    QCOMPARE(memo.indexHits(), std::size_t{1});
    QCOMPARE(memo.size(), std::size_t{0});
  }
  void perRequestAuthorityReadsOnlyItsStateAndStillChecksFreshPermissions(){
    engine::SavedTrackerMetadataCache memo;
    test::OwnedEngineFixture a(false),b(true);auto lease=storage::ProfileLease::acquire(a.native());QVERIFY(lease);QVERIFY(a.hash!=b.hash);
    auto inventory=core::Document::parse(test::read(a.profile+"/downloads.config").toStdString());
    auto second=core::Document::parse(test::read(b.profile+"/downloads.config").toStdString());QVERIFY(inventory&&second);
    auto firstRow=core::encodeValue(inventory->find("downloads")->children[0]);auto secondRow=core::encodeValue(second->find("downloads")->children[0]);QVERIFY(firstRow&&secondRow);
    QVERIFY(inventory->replaceValue("downloads","l"+*firstRow+*secondRow+"e"));test::write(a.profile+"/downloads.config",bytes(inventory->serialize()));
    const auto otherState=a.profile+"/active/"+QString::fromStdString(b.hash->hex())+".dat";test::write(otherState,test::read(b.stateFile));
    auto all=engine::readSavedMainlineScrapeTargets(*lease);QVERIFY(all);QCOMPARE(all->size(),std::size_t{2});
    std::vector<std::string> authenticated;auto only=engine::readCurrentMainlineScrapeTargets(*lease,{},false,&authenticated,engine::SavedTrackerPurpose::MainlineBackup,&*a.hash,&memo);QVERIFY(only);QCOMPARE(only->size(),std::size_t{1});QCOMPARE(authenticated.size(),std::size_t{2});
    const auto expected=std::ranges::find(*all,*a.hash,&engine::SavedMainlineScrapeTarget::hash);QVERIFY(expected!=all->end());QCOMPARE(only->front().scope,expected->scope);
    // A request for A never opens/parses B's state. Full enumeration still
    // refuses a missing B; a subset must not become full-library authority.
    QVERIFY(QFile::remove(otherState));only=engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,&*a.hash,&memo);QVERIFY(only);QCOMPARE(only->size(),std::size_t{1});QVERIFY(!engine::readSavedMainlineScrapeTargets(*lease));
    auto state=core::Document::parse(test::read(a.stateFile).toStdString());QVERIFY(state);auto encodedAttrs=core::encodeValue(*state->find("attributes"));QVERIFY(encodedAttrs);auto attrs=core::Document::parse(*encodedAttrs);QVERIFY(attrs);QVERIFY(attrs->replaceValue("peersourcesdenied","l3:DHTe"));QVERIFY(state->replaceValue("attributes",attrs->serialize()));test::write(a.stateFile,bytes(state->serialize()));
    only=engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,&*a.hash,&memo);QVERIFY(only);QVERIFY(only->empty());
    // Duplicate identities remain fatal even outside the requested subset.
    QVERIFY(inventory->replaceValue("downloads","l"+*firstRow+*secondRow+*secondRow+"e"));test::write(a.profile+"/downloads.config",bytes(inventory->serialize()));
    QVERIFY(!engine::readCurrentMainlineScrapeTargets(*lease,{},false,nullptr,engine::SavedTrackerPurpose::MainlineBackup,&*a.hash,&memo));
  }
  void savedQueuedAuthorityReadsNoPayloadAndRefusesOtherConsumers(){
    test::OwnedEngineFixture fixture(false);auto held=storage::ProfileLease::acquire(fixture.native());QVERIFY(held);
    const auto inventory=test::read(fixture.profile+"/downloads.config"),state=test::read(fixture.stateFile),payload=test::read(fixture.payload+"/sample.bin");
    auto good=engine::readSavedMainlineScrapeTargets(*held);QVERIFY2(good.has_value(),good?"":good.error().message.c_str());QCOMPARE(good->size(),std::size_t{1});QCOMPARE(good->front().hash,*fixture.hash);QCOMPARE(good->front().scope.size(),std::size_t{64});
    engine::QueuedMainlineScrapes current;QVERIFY(current.reconcile(*good,0,0));auto due=current.due(60000);QVERIFY(due);
    QVERIFY(current.started(due->hash,due->scope,19,123456));
    auto changed=core::Document::parse(state.toStdString(),storage::compatibleConfigLimits());QVERIFY(changed);
    // Encode through a real document below; no malformed-fixture permission.
    libtorrent::entry denied(libtorrent::entry::dictionary_type{});denied["networks"]=libtorrent::entry::list_type{libtorrent::entry("Public")};denied["peersourcesdenied"]=libtorrent::entry::list_type{libtorrent::entry("DHT")};
    changed=core::Document::parse(state.toStdString(),storage::compatibleConfigLimits());QVERIFY(changed);QVERIFY(changed->replaceValue("attributes",test::encoded(denied)));test::write(fixture.stateFile,bytes(changed->serialize()));
    auto revoked=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(revoked);QVERIFY(revoked->empty());
    engine::MainlineDhtScrape result{19,lt::sha1_hash(reinterpret_cast<const char*>(fixture.hash->bytes().data())),services::mainline_scrape::Dialect::OriginalBFse,{3,2,0,1},false};
    current.completed(19,result,{},60001,0);QVERIFY(current.estimates().empty());
    test::write(fixture.stateFile,state);
    libtorrent::entry cached(libtorrent::entry::dictionary_type{});cached["hash"]=std::string(reinterpret_cast<const char*>(fixture.hash->bytes().data()),fixture.hash->bytes().size());
    cached["attributes"]=denied;libtorrent::entry cache(libtorrent::entry::dictionary_type{});cache["state"]=libtorrent::entry::list_type{cached};
    const auto cacheBytes=gzipOwned(bytes(test::encoded(cache)));const auto cachePath=fixture.profile+"/active/cache.dat";test::write(cachePath,cacheBytes);
    auto cachedDenied=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(cachedDenied);QVERIFY(cachedDenied->empty());
    QCOMPARE(test::read(cachePath),cacheBytes);QCOMPARE(test::read(fixture.stateFile),state);QVERIFY(QFile::remove(cachePath));
    std::vector<libtorrent::entry> refusedAttributes;
    for(const auto& name:{"networks","flags"}){
      libtorrent::entry value(libtorrent::entry::dictionary_type{});
      if(std::string_view(name)=="networks"){value[name]=libtorrent::entry::list_type{};}
      else{value[name]=std::string_view(name)=="flags"?512:1;}
      refusedAttributes.push_back(std::move(value));
    }
    for(const auto& [name,value]:std::vector<std::pair<std::string,std::string>>{{"networks","public"},{"peersources","dht"}}){
      libtorrent::entry attributes(libtorrent::entry::dictionary_type{});attributes[name]=libtorrent::entry::list_type{libtorrent::entry(value)};refusedAttributes.push_back(std::move(attributes));
    }
    for(const auto& attributes:refusedAttributes){
      auto doc=core::Document::parse(state.toStdString(),storage::compatibleConfigLimits());QVERIFY(doc);
      QVERIFY(doc->replaceValue("attributes",test::encoded(attributes)));test::write(fixture.stateFile,bytes(doc->serialize()));
      auto refused=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(refused);QVERIFY(refused->empty());
    }
    auto doc=core::Document::parse(state.toStdString(),storage::compatibleConfigLimits());QVERIFY(doc);
    for(const auto& url:{std::string("dht:"),std::string("dht://"),"dht://"+fixture.hash->hex()+".dht/announce"}){
      libtorrent::entry marker(url);
      QVERIFY(doc->replaceValue("announce",test::encoded(marker)));
      test::write(fixture.stateFile,bytes(doc->serialize()));
      auto decentralized=engine::readSavedMainlineScrapeTargets(*held);
      QVERIFY(decentralized);QCOMPARE(decentralized->size(),std::size_t{1});
      QCOMPARE(decentralized->front().hash,*fixture.hash);
      QVERIFY(decentralized->front().trackerResponseKey.empty());
    }
    // A configured tracker cannot be inferred to have failed from saved counts.
    libtorrent::entry tracker("http://127.0.0.1:1/announce");doc=core::Document::parse(state.toStdString(),storage::compatibleConfigLimits());QVERIFY(doc);QVERIFY(doc->replaceValue("announce",test::encoded(tracker)));test::write(fixture.stateFile,bytes(doc->serialize()));
    auto unavailable=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(unavailable);QVERIFY(unavailable->empty());
    test::write(fixture.stateFile,state);
    for(const auto& intent:{"BiglyBTC.verifiedSeeding","BiglyBTC.allocationMode"}){
      auto saved=core::Document::parse(inventory.toStdString(),storage::compatibleConfigLimits());QVERIFY(saved);
      const auto& raw=saved->find("downloads")->children[0];auto entry=core::Document::parse(saved->originalBytes().substr(raw.begin,raw.end-raw.begin),storage::compatibleConfigLimits());QVERIFY(entry);
      QVERIFY(entry->replaceValue(intent,"i1e"));QVERIFY(saved->replaceValue("downloads","l"+entry->serialize()+"e"));test::write(fixture.profile+"/downloads.config",bytes(saved->serialize()));
      auto blocked=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(blocked);QVERIFY(blocked->empty());
    }
    test::write(fixture.profile+"/downloads.config",inventory);
    {
      auto saved=core::Document::parse(inventory.toStdString(),storage::compatibleConfigLimits());QVERIFY(saved);const auto& raw=saved->find("downloads")->children[0];
      auto entry=core::Document::parse(saved->originalBytes().substr(raw.begin,raw.end-raw.begin),storage::compatibleConfigLimits());QVERIFY(entry);QVERIFY(entry->replaceValue("forceStart","i1e"));
      QVERIFY(saved->replaceValue("downloads","l"+entry->serialize()+"e"));test::write(fixture.profile+"/downloads.config",bytes(saved->serialize()));
      auto forced=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(forced);QVERIFY(forced->empty());
    }
    auto saved=core::Document::parse(inventory.toStdString(),storage::compatibleConfigLimits());QVERIFY(saved);
    auto rows=core::Document::parse(saved->originalBytes().substr(saved->find("downloads")->children[0].begin,saved->find("downloads")->children[0].end-saved->find("downloads")->children[0].begin),storage::compatibleConfigLimits());QVERIFY(rows);QVERIFY(rows->replaceValue("state","i70e"));QVERIFY(saved->replaceValue("downloads","l"+rows->serialize()+"e"));test::write(fixture.profile+"/downloads.config",bytes(saved->serialize()));
    auto stopped=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(stopped);QVERIFY(stopped->empty());
    test::write(fixture.profile+"/downloads.config",inventory);
    // Real explicit saved Stop→Queue publications are fresh generations. A
    // failed/no-ack command or a temporary empty eligible list is not one.
    current.revoke(*fixture.hash);auto beforeStop=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(beforeStop);QVERIFY(current.reconcile(*beforeStop,70000,0));QVERIFY(!current.due(INT64_MAX));
    current.unavailable();QVERIFY(current.reconcile({},70001,0));QVERIFY(current.reconcile(*beforeStop,70002,0));QVERIFY(!current.due(INT64_MAX));
    auto stoppedCommand=storage::applyLibraryCommand(*held,*fixture.hash,core::DownloadAction::Stop);QVERIFY(stoppedCommand);
    auto stopFacts=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(stopFacts);QVERIFY(stopFacts->empty());current.settled(*fixture.hash);QVERIFY(current.reconcile(*stopFacts,70003,0));
    auto queuedCommand=storage::applyLibraryCommand(*held,*fixture.hash,core::DownloadAction::Queue);QVERIFY(queuedCommand);
    auto queueFacts=engine::readSavedMainlineScrapeTargets(*held);QVERIFY(queueFacts);QCOMPARE(queueFacts->size(),std::size_t{1});current.settled(*fixture.hash);QVERIFY(current.reconcile(*queueFacts,70004,0));QVERIFY(current.due(130004));
    QCOMPARE(test::read(fixture.profile+"/downloads.config"),inventory);QCOMPARE(test::read(fixture.stateFile),state);QCOMPARE(test::read(fixture.payload+"/sample.bin"),payload);QVERIFY(fixture.intact(false));
  }
  void unissuedScrapeCancellationReclaimsWithoutLosingCloseFence(){
    auto policy=localPolicy();engine::MainlineDhtOptions opts;opts.bootstrapNodes.clear();opts.port=dhtPort();opts.ipv6=false;
    auto created=engine::MainlineDhtService::create(policy,opts);QVERIFY(created);auto& actual=**created;
    for(unsigned i=0;i<128;++i){
      auto round=actual.scrape(hash('B'),services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(round);QVERIFY(actual.cancelScrape(*round));
      QCOMPARE(actual.status().scrapeRetainedRounds,std::size_t{0});QCOMPARE(actual.status().scrapePendingProbes,std::size_t{0});
    }
    auto completed=actual.takeScrapes();QVERIFY(completed);QVERIFY(completed->empty());QCOMPARE(actual.status().lookups,std::uint64_t{0});QCOMPARE(actual.status().announces,std::uint64_t{0});
    QVERIFY(actual.close());QVERIFY(!actual.scrape(hash('B'),services::mainline_scrape::Dialect::OriginalBFse));QVERIFY(!actual.cancelScrape(1));
  }
  void completedWireRoundsReclaimBeyondSixtyFourAndUnreadResultsStayBounded(){
    QTcpServer peer;QVERIFY(peer.listen(QHostAddress::LocalHost,0));OwnedKrpc fixture(peer.serverPort());
    const auto wanted=hash('F');fixture.allow(wanted);auto opts=options(fixture,peer.serverPort());opts.bootstrapNodes.clear();
    auto created=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY(created);auto actual=std::move(*created);Observations observed;
    QVERIFY(actual->addNode({"127.0.0.1",fixture.port()}));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0),15000);
    QVERIFY(actual->lookup(wanted));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(wanted,peer.serverPort())),15000);
    fixture.duplicateScrapes(true); // Duplicate wire packets cannot create a second actual RPC callback.
    // SDK defaults reject the50th incoming packet/IP within10s (including
    // our duplicate replies). Keep this lifetime test below that wire budget;
    // production queued rounds already run many orders of magnitude slower.
    QElapsedTimer wirePace;wirePace.start();qint64 nextWire=0;
    std::uint64_t previous=0;
    for(unsigned i=0;i<96;++i){
      QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),wirePace.elapsed()>=nextWire||!observed.failure.isEmpty()||!fixture.failure.isEmpty()),15000);
      QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
      nextWire=wirePace.elapsed()+600;
      auto round=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY2(round,round?"":round.error().message.c_str());QVERIFY(*round>previous);previous=*round;
      QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),actual->status().scrapeQueuedResults==1||!observed.failure.isEmpty()||!fixture.failure.isEmpty()),15000);
      QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
      auto replies=actual->takeScrapes();QVERIFY(replies);QCOMPARE(replies->size(),std::size_t{1});QCOMPARE(replies->front().round,*round);QCOMPARE(replies->front().hash,wanted);
      QCOMPARE(replies->front().summary.responses,std::size_t{1});QCOMPARE(replies->front().summary.seeds,1);QCOMPARE(replies->front().summary.peers,1);
      QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{0});QCOMPARE(actual->status().scrapePendingProbes,std::size_t{0});QCOMPARE(actual->status().scrapeQueuedResults,std::size_t{0});
    }
    QCOMPARE(fixture.scrapes(),96);fixture.duplicateScrapes(false);
    // Reclaiming terminal cookies must not make the copied-result queue unbounded.
    for(unsigned i=0;i<64;++i){
      QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),wirePace.elapsed()>=nextWire||!observed.failure.isEmpty()||!fixture.failure.isEmpty()),15000);
      QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
      nextWire=wirePace.elapsed()+600;
      auto round=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(round);
      QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),actual->status().scrapeQueuedResults==i+1||!observed.failure.isEmpty()||!fixture.failure.isEmpty()),15000);
      QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{0});
    }
    auto blocked=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(!blocked);QCOMPARE(blocked.error().code,storage::ErrorCode::Busy);
    auto unread=actual->takeScrapes();QVERIFY(unread);QCOMPARE(unread->size(),std::size_t{64});std::set<std::uint64_t> rounds;
    for(const auto& reply:*unread){QVERIFY(rounds.insert(reply.round).second);QCOMPARE(reply.hash,wanted);QCOMPARE(reply.summary.responses,std::size_t{1});}
    auto again=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(again);QVERIFY(actual->cancelScrape(*again));
    QCOMPARE(fixture.scrapes(),160);QCOMPARE(fixture.announced(wanted),0);QCOMPARE(actual->status().announces,std::uint64_t{0});QVERIFY(actual->close());
  }
  void cancelledHeldAndErrorTimeoutProbesRequireActualTerminalConsumption(){
    QTcpServer peer;QVERIFY(peer.listen(QHostAddress::LocalHost,0));OwnedKrpc fixture(peer.serverPort());
    const auto wanted=hash('H');fixture.allow(wanted);auto opts=options(fixture,peer.serverPort());opts.bootstrapNodes.clear();
    auto created=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY(created);auto actual=std::move(*created);Observations observed;
    QVERIFY(actual->addNode({"127.0.0.1",fixture.port()}));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0),15000);
    QVERIFY(actual->lookup(wanted));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(wanted,peer.serverPort())),15000);
    fixture.hold(wanted);auto old=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(old);
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.scrapes()==1||!fixture.failure.isEmpty()),15000);QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
    QVERIFY(actual->cancelScrape(*old));QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{1});QCOMPARE(actual->status().scrapePendingProbes,std::size_t{1});
    // No poll/terminal consumption: elapsed time and later local cancellations
    // cannot reclaim the held probe, even while zero-issued rounds are reused.
    for(unsigned i=0;i<96;++i){auto local=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(local);QVERIFY(actual->cancelScrape(*local));}
    QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{1});QCOMPARE(actual->status().scrapePendingProbes,std::size_t{1});
    fixture.release();
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),actual->status().scrapeRetainedRounds==0||!observed.failure.isEmpty()||!fixture.failure.isEmpty()),15000);
    QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));
    auto cancelled=actual->takeScrapes();QVERIFY(cancelled);QVERIFY(cancelled->empty());
    auto fresh=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(fresh);QVERIFY(*fresh>*old);
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),actual->status().scrapeQueuedResults==1),15000);
    auto success=actual->takeScrapes();QVERIFY(success);QCOMPARE(success->size(),std::size_t{1});QCOMPARE(success->front().round,*fresh);QCOMPARE(success->front().summary.seeds,1);
    fixture.errorScrapes(true);auto failed=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(failed);
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),actual->status().scrapeQueuedResults==1),15000);
    auto error=actual->takeScrapes();QVERIFY(error);QCOMPARE(error->size(),std::size_t{1});QCOMPARE(error->front().round,*failed);QCOMPARE(error->front().summary.responses,std::size_t{0});QCOMPARE(actual->status().scrapePendingProbes,std::size_t{0});QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{0});
    fixture.errorScrapes(false);fixture.dropScrapes(true);auto timeout=actual->scrape(wanted,services::mainline_scrape::Dialect::OriginalBFse);QVERIFY(timeout);
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.scrapes()==4),15000);QVERIFY(actual->cancelScrape(*timeout));QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{1});
    // Wait for the provider's real15s RPC timeout alert, never its duration as
    // a reclamation heuristic. Only consumed typed terminals change this count.
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),actual->status().scrapePendingProbes==0||!observed.failure.isEmpty()),30000);
    QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{0});
    auto expired=actual->takeScrapes();QVERIFY(expired);QVERIFY(expired->empty());QCOMPARE(fixture.announced(wanted),0);
    QVERIFY(actual->close());QCOMPARE(actual->status().scrapeRetainedRounds,std::size_t{0});
  }
  void activeScrapeAuthorityBindsRealStorageFreshPolicyAndAdmissionWithoutPayloadEffects(){
    test::OwnedEngineFixture saved(false);auto lease=storage::ProfileLease::acquire(saved.native());QVERIFY(lease);
    const auto editState=[&](const char* key,std::string_view encoded){
      auto source=core::Document::parse(test::read(saved.stateFile).toStdString());if(!source){return false;}
      const auto* attrs=source->find("attributes");if(!attrs){return false;}const auto raw=core::encodeValue(*attrs);if(!raw){return false;}
      auto changed=core::Document::parse(*raw);if(!changed||!changed->replaceValue(key,std::string(encoded))||!source->replaceValue("attributes",changed->serialize())){return false;}
      test::write(saved.stateFile,bytes(source->serialize()));return true;
    };
    const auto editRow=[&](const char* key,std::string_view encoded){
      auto inventory=core::Document::parse(test::read(saved.profile+"/downloads.config").toStdString());if(!inventory){return false;}
      const auto* rows=inventory->find("downloads");if(!rows||rows->children.size()!=1){return false;}
      const auto raw=core::encodeValue(rows->children[0]);if(!raw){return false;}
      auto row=core::Document::parse(*raw);if(!row||!row->replaceValue(key,std::string(encoded))||!inventory->replaceValue("downloads","l"+row->serialize()+"e")){return false;}
      test::write(saved.profile+"/downloads.config",bytes(inventory->serialize()));return true;
    };
    QVERIFY(editState("pluginoptions","d5:mldhtd14:enableannouncei0eee"));QVERIFY(editRow("state","i50e"));
    auto prepared=engine::detail::ManagedStorage::prepare(*lease,*saved.hash,localPolicy());QVERIFY(prepared);
    QVERIFY(!prepared->mainlinePolicy().discover);QVERIFY(!prepared->mainlinePolicy().announce);
    const auto state=test::read(saved.stateFile),inventory=test::read(saved.profile+"/downloads.config"),payload=test::read(saved.payload+"/sample.bin");
    engine::ManagedMainlineScrapeObservation accepted{&*prepared,41,false};
    const auto read=[&]{return engine::readCurrentMainlineScrapeTargets(*lease,std::span(&accepted,1));};
    auto absent=engine::readSavedMainlineScrapeTargets(*lease);QVERIFY(absent);QVERIFY(absent->empty()); // Saved50 cannot invent an active handle.
    auto target=read();QVERIFY(target);QCOMPARE(target->size(),std::size_t{1});QCOMPARE(target->front().admission,std::uint64_t{41});QVERIFY(!target->front().noSeeds);
    const auto first=target->front();accepted.wholeComplete=true;auto complete=read();QVERIFY(complete);QCOMPARE(complete->size(),std::size_t{1});QVERIFY(complete->front().noSeeds);QVERIFY(complete->front().scope!=first.scope);
    accepted.wholeComplete=false;accepted.admission=42;auto readmitted=read();QVERIFY(readmitted);QCOMPARE(readmitted->size(),std::size_t{1});QVERIFY(readmitted->front().scope!=first.scope);
    // A held result for the old admission cannot publish into the same hash.
    engine::QueuedMainlineScrapes consumer;QVERIFY(consumer.reconcile(std::span(&first,1),0,0));QVERIFY(consumer.started(first.hash,first.scope,9,1000));
    engine::MainlineDhtScrape reply{9,lt::sha1_hash(reinterpret_cast<const char*>(saved.hash->bytes().data())),services::mainline_scrape::Dialect::OriginalBFse,{1,1,0,1},false};
    consumer.completed(9,reply,readmitted->front(),100000,0);QVERIFY(consumer.estimates().empty());
    accepted.admission=0;QVERIFY(!read());accepted.admission=41;
    for(const auto* value:{"d5:mldhtd14:enableannouncei1eee","d5:mldhtd14:enableannouncei-1eee","de"}){
      QVERIFY(editState("pluginoptions",value));auto refused=read();QVERIFY(refused);QVERIFY(refused->empty());
    }
    QVERIFY(editState("pluginoptions","d5:mldhtd14:enableannouncei4294967296eee"));auto low32=read();QVERIFY(low32);QCOMPARE(low32->size(),std::size_t{1});
    QVERIFY(editState("pluginoptions","d5:mldhtd14:enableannounce1:0ee"));QVERIFY(!read());
    test::write(saved.stateFile,state);QVERIFY(editState("storetypes","l1:Re"));auto changedMap=read();QVERIFY(changedMap);QVERIFY(changedMap->empty());test::write(saved.stateFile,state);
    QVERIFY(editRow("file_priorities","li0ee"));auto changedSelection=read();QVERIFY(changedSelection);QVERIFY(changedSelection->empty());test::write(saved.profile+"/downloads.config",inventory);
    QVERIFY(editRow("state","i70e"));auto stopped=read();QVERIFY(stopped);QVERIFY(stopped->empty());test::write(saved.profile+"/downloads.config",inventory);
    QVERIFY(editRow("BiglyBTC.verifiedSeeding","i1e"));auto held=read();QVERIFY(held);QVERIFY(held->empty());test::write(saved.profile+"/downloads.config",inventory);
    QVERIFY(editState("peersources","l7:Trackere"));auto denied=read();QVERIFY(denied);QVERIFY(denied->empty());test::write(saved.stateFile,state);
    auto changed=core::Document::parse(state.toStdString());QVERIFY(changed);const auto rawInfo=core::encodeValue(*changed->find("info"));QVERIFY(rawInfo);auto info=core::Document::parse(*rawInfo);QVERIFY(info);QVERIFY(info->replaceValue("name","9:other.bin"));QVERIFY(changed->replaceValue("info",info->serialize()));test::write(saved.stateFile,bytes(changed->serialize()));QVERIFY(!read());test::write(saved.stateFile,state);
    auto tracked=core::Document::parse(state.toStdString());QVERIFY(tracked);QVERIFY(tracked->replaceValue("announce",string("http://127.0.0.1:1/announce").toStdString()));test::write(saved.stateFile,bytes(tracked->serialize()));auto regular=read();QVERIFY(regular);QVERIFY(regular->empty());test::write(saved.stateFile,state);
    // Reader calls add no state or payload effects after ordinary preparation.
    QCOMPARE(test::read(saved.profile+"/downloads.config"),inventory);QCOMPARE(test::read(saved.stateFile),state);QCOMPARE(test::read(saved.payload+"/sample.bin"),payload);QVERIFY(saved.intact(false));
  }
  void queuedSchedulingAndPositivePublicationAreScopeBoundWithoutInventedExpiry(){
    const auto raw=std::string(20,'Q');auto key=core::TorrentHash::parse(raw);QVERIFY(key);
    engine::SavedMainlineScrapeTarget target{*key,{},std::string(64,'a')};
    engine::QueuedMainlineScrapes queue;QVERIFY(queue.reconcile(std::span(&target,1),0,0));
    QVERIFY(!queue.checkDue(99999));QVERIFY(queue.checkDue(100000));QVERIFY(!queue.checkDue(109999));QVERIFY(queue.checkDue(110000));
    QCOMPARE(engine::QueuedMainlineScrapes::delayMillis(true,59),119000);QCOMPARE(engine::QueuedMainlineScrapes::delayMillis(false,599),1799000);
    QVERIFY(!queue.due(59999));QVERIFY(queue.due(60000));QVERIFY(queue.started(*key,target.scope,1,9000));
    engine::MainlineDhtScrape result{1,lt::sha1_hash(raw.data()),services::mainline_scrape::Dialect::OriginalBFse,{4,7,0,1},false};
    queue.completed(1,result,target,120000,0,13000);QCOMPARE(queue.estimates().size(),std::size_t{1});QCOMPARE(queue.estimates()[0].counts.peers,7);
    QVERIFY(!queue.queuedTrackerlessEstimate(*key,8999));
    auto eligible=queue.queuedTrackerlessEstimate(*key,9001);QVERIFY(eligible);
    QCOMPARE(eligible->counts.peers,7);
    QCOMPARE(queue.queuedTrackerlessEstimates(9001).size(),std::size_t{1});
    QVERIFY(queue.queuedTrackerlessEstimates(1809001).empty());
    // The source agsc write throttle is not a result TTL. A zero round retains
    // the previous positive observation rather than fabricating fresh zero.
    QVERIFY(queue.due(1320000));QVERIFY(queue.started(*key,target.scope,2,12000));result.round=2;result.summary={0,0,0,1};queue.completed(2,result,target,1320000,0);
    QCOMPARE(queue.estimates().size(),std::size_t{1});QCOMPARE(queue.estimates()[0].round,std::uint64_t{1});
    QVERIFY(!queue.queuedTrackerlessEstimate(*key,12001));
    const auto retained=queue.retainedEstimate(*key,0);
    QVERIFY(retained);
    QCOMPARE(retained->completedWallMillis,std::int64_t{13000});
    QVERIFY(!queue.retainedEstimate(*key,41));
    QVERIFY(queue.reconcile(std::span(&target,1),99999999,0));QCOMPARE(queue.estimates().size(),std::size_t{1});
    QVERIFY(queue.started(*key,target.scope,3,13000));queue.revoke(*key);result.round=3;result.summary={2,1,0,1};queue.completed(3,result,target,99999999,0);QVERIFY(queue.estimates().empty());
    QVERIFY(!queue.retainedEstimate(*key,0));
    QVERIFY(queue.reconcile(std::span(&target,1),99999999,0));QVERIFY(!queue.due(INT64_MAX));
    target.scope=std::string(64,'b');QVERIFY(queue.reconcile(std::span(&target,1),99999999,0));QVERIFY(queue.due(INT64_MAX));
    engine::QueuedMainlineScrapes beforeLoad;beforeLoad.revoke(*key);QVERIFY(beforeLoad.reconcile(std::span(&target,1),0,0));QVERIFY(!beforeLoad.due(INT64_MAX));
    beforeLoad.settled(*key);QVERIFY(beforeLoad.reconcile(std::span(&target,1),0,0));QVERIFY(beforeLoad.due(60000));
  }
  void onlyCurrentUnadmittedTrackerlessScrapesReachTheQueue(){
    const auto raw=std::string(20,'Q');const auto key=core::TorrentHash::parse(raw);QVERIFY(key);
    for(int mode=0;mode<3;++mode){
      engine::SavedMainlineScrapeTarget target{*key,{},std::string(64,'a')};
      if(mode==1){target.admission=13;}
      if(mode==2){target.trackerResponseKey="configured";}
      engine::QueuedMainlineScrapes queue;
      QVERIFY(queue.reconcile(std::span(&target,1),0,0));
      QVERIFY(queue.started(*key,target.scope,1,1000));
      engine::MainlineDhtScrape result{1,lt::sha1_hash(raw.data()),
          services::mainline_scrape::Dialect::OriginalBFse,{0,2,0,1},false};
      queue.completed(1,result,target,60000,0);
      QCOMPARE(queue.estimates().size(),std::size_t{1});
      QCOMPARE(queue.queuedTrackerlessEstimate(*key,1001).has_value(),mode==0);
      queue.revoke(*key);
      QVERIFY(!queue.queuedTrackerlessEstimate(*key,1001));
    }
  }
  void pacedRegistrationBeyond256HashesReachesTheWholeOwnedSet(){
    QTcpServer peer;QVERIFY(peer.listen(QHostAddress::LocalHost,0));
    constexpr int Count=300,Nodes=64;std::vector<lt::sha1_hash> wanted;
    for(int i=0;i<Count;++i){const auto raw=QCryptographicHash::hash("owned-capacity-"+QByteArray::number(i),QCryptographicHash::Sha1);wanted.emplace_back(raw.constData());}
    // Preserve the production per-IP DoS guard. Public DHT responses are
    // distributed across routers; one fake IP for the whole library is a flood.
    std::vector<std::unique_ptr<OwnedKrpc>> routers;engine::MainlineDhtOptions opts;
    opts.port=dhtPort(peer.serverPort());opts.ipv4=true;opts.ipv6=false;opts.bootstrapNodes.clear();
    for(int i=0;i<Nodes;++i){
      const auto address=QStringLiteral("127.0.%1.1").arg(i);const auto id=QCryptographicHash::hash("owned-router-"+QByteArray::number(i),QCryptographicHash::Sha1);
      auto router=std::make_unique<OwnedKrpc>(peer.serverPort(),QHostAddress(address),id);
      for(const auto& value:wanted){router->allowWithoutPeers(value);}
      opts.bootstrapNodes.emplace_back(address.toStdString(),router->port());routers.push_back(std::move(router));
    }
    auto created=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY(created);auto actual=std::move(*created);Observations observed;
    const auto canary=hash('Z');for(const auto& router:routers){router->allow(canary);}
    QVERIFY(actual->lookup(canary));QElapsedTimer bootstrap;bootstrap.start();
    while(!observed.contains(canary,peer.serverPort())&&observed.failure.isEmpty()&&bootstrap.elapsed()<5000){observed.pump(*actual);QTest::qWait(10);}
    QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY(observed.contains(canary,peer.serverPort()));QVERIFY(actual->forget(canary));
    // Announce performs the actual token-bearing get_peers/announce_peer pair.
    for(const auto& value:wanted){QVERIFY(actual->announce(value,peer.serverPort()));}
    QCOMPARE(actual->status().activeHashes,std::size_t{Count});
    QElapsedTimer elapsed,firstDispatch;elapsed.start();bool boundedBurst=true;int finished=0;int nextReport=10000;
    const auto complete=[&]{observed.pump(*actual);const auto count=actual->status().announces;
      if(count&&!firstDispatch.isValid()){firstDispatch.start();boundedBurst=count<=8;}
      if(firstDispatch.isValid()&&((firstDispatch.elapsed()<100&&count>1)||(firstDispatch.elapsed()<900&&count>8))){boundedBurst=false;}
      if(!observed.failure.isEmpty()||std::ranges::any_of(routers,[](const auto& router){return !router->failure.isEmpty();})){return true;}
      finished=static_cast<int>(std::ranges::count_if(wanted,[&](const auto& value){return std::ranges::any_of(routers,[&](const auto& router){return router->gets(value)>0&&router->announced(value)>0;});}));
      if(elapsed.elapsed()>=nextReport){qInfo("DHT capacity: issued=%llu completed=%d/%d",static_cast<unsigned long long>(count),finished,Count);nextReport+=10000;}
      return finished==Count;};
    bool done=complete();while(!done&&elapsed.elapsed()<90000){QTest::qWait(20);done=complete();}
    QVERIFY2(done,qPrintable(QStringLiteral("DHT capacity timed out: issued=%1 completed=%2/%3").arg(actual->status().announces).arg(finished).arg(Count)));
    for(const auto& router:routers){QVERIFY2(router->failure.isEmpty(),qPrintable(router->failure));}QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QCOMPARE(finished,Count);QVERIFY(firstDispatch.isValid()&&boundedBurst);QCOMPARE(actual->status().announces,std::uint64_t{Count});QVERIFY(actual->close());
  }
  void lookupAndTokenAnnounceUseActualDistinctPeerPort() {
    QTcpServer peer; QVERIFY(peer.listen(QHostAddress::LocalHost,0));
    OwnedKrpc fixture(peer.serverPort()); const auto wanted=hash('A'); fixture.allow(wanted);
    auto actual=service(fixture,peer.serverPort()); Observations observed;
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0 || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(actual->lookup(wanted)); // Exactly one request; poll cannot invent a replacement lookup.
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(wanted,peer.serverPort()) || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(observed.contains(wanted,peer.serverPort())); QVERIFY(fixture.gets(wanted)>0);
    const auto udpPort=actual->status().listenPort; QVERIFY(udpPort!=0); QVERIFY(udpPort!=peer.serverPort());
    QVERIFY(actual->announce(wanted,peer.serverPort()));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.announced(wanted)>0 || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(fixture.announced(wanted)>0);
    // A real second explicit round must issue work again: registration alone
    // must not silently coalesce the owner's later 15-minute refresh forever.
    const auto beforeGets=fixture.gets(wanted),beforeAnnounces=fixture.announced(wanted);
    QVERIFY(actual->lookup(wanted));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.gets(wanted)>beforeGets || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(fixture.gets(wanted)>beforeGets); QVERIFY(actual->announce(wanted,peer.serverPort()));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.announced(wanted)>beforeAnnounces || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(fixture.announced(wanted)>beforeAnnounces);
    const auto status=actual->status(); QVERIFY(status.lookups>=2); QVERIFY(status.announces>=2);
    QVERIFY(status.replies>0); QVERIFY(status.deliveredPeers>0); QCOMPARE(status.activeHashes,std::size_t{1}); QVERIFY(!status.observationsLost);
    QVERIFY(actual->close()); QCOMPARE(actual->status().phase,engine::MainlineDhtPhase::Closed);
    QVERIFY(!actual->lookup(wanted)); QVERIFY(!actual->announce(wanted,peer.serverPort()));
    QUdpSocket rebound; QVERIFY(rebound.bind(QHostAddress::LocalHost,udpPort,QUdpSocket::DontShareAddress));
  }
  void largePeerReplyCapsDeliveryAndKeepsOtherLookupsRunning() {
    QTcpServer peer;
    QVERIFY(peer.listen(QHostAddress::LocalHost, 0));
    OwnedKrpc fixture(peer.serverPort());
    const auto large = hash('L');
    const auto next = hash('N');
    constexpr auto limit = engine::MainlineDhtService::MaximumPeers;
    std::vector<unsigned short> extraPorts;
    for (unsigned short port = 20000; extraPorts.size() < limit; ++port) {
      if (port != peer.serverPort()) { extraPorts.push_back(port); }
    }
    fixture.allowWithExtraPeers(large, std::move(extraPorts));
    fixture.allow(next);
    auto actual = service(fixture, peer.serverPort());
    Observations observed;
    QVERIFY(actual->lookup(large));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual), !observed.values.empty() || !observed.failure.isEmpty()), 15000);
    QVERIFY2(observed.failure.isEmpty(), qPrintable(observed.failure));
    QCOMPARE(observed.values.front().hash, large);
    QCOMPARE(observed.values.front().peers.size(), limit);
    QVERIFY(observed.contains(large, peer.serverPort()));
    QCOMPARE(actual->status().phase, engine::MainlineDhtPhase::Listening);
    QVERIFY(!actual->status().observationsLost);
    QVERIFY(actual->lookup(next));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual), observed.contains(next, peer.serverPort()) || !observed.failure.isEmpty()), 15000);
    QVERIFY2(observed.failure.isEmpty(), qPrintable(observed.failure));
    QVERIFY2(fixture.failure.isEmpty(), qPrintable(fixture.failure));
    QVERIFY(actual->close());
  }
  void malformedUnsolicitedAndInvalidEndpointsCannotBecomePeerHints() {
    QTcpServer peer; QVERIFY(peer.listen(QHostAddress::LocalHost,0));
    OwnedKrpc fixture(peer.serverPort()); const auto wanted=hash('B'); fixture.allow(wanted); fixture.noise(true);
    auto actual=service(fixture,peer.serverPort()); Observations observed;
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0 || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY(actual->lookup(wanted));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(wanted,peer.serverPort()) || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(observed.contains(wanted,peer.serverPort())); QVERIFY(fixture.noiseReplies>0);
    for (const auto& row:observed.values) {
      QCOMPARE(row.hash,wanted);
      QVERIFY(!row.peers.empty());
      for (const auto& endpoint:row.peers) { QCOMPARE(endpoint.port(),peer.serverPort()); QVERIFY(endpoint.address().is_loopback()); }
    }
    QVERIFY(actual->close());
  }
  void forgetRevokesLateReplyBeforeAnotherHashMakesProgress() {
    QTcpServer peer; QVERIFY(peer.listen(QHostAddress::LocalHost,0)); OwnedKrpc fixture(peer.serverPort());
    const auto forgotten=hash('C'),next=hash('D'); fixture.allow(forgotten); fixture.allow(next); fixture.hold(forgotten);
    auto actual=service(fixture,peer.serverPort()); Observations observed;
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.bootstrapQueries>0 || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY(actual->lookup(forgotten));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),fixture.gets(forgotten)>0 || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(actual->forget(forgotten)); fixture.release(); QVERIFY(actual->lookup(next));
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(*actual),observed.contains(next,peer.serverPort()) || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(observed.contains(next,peer.serverPort())); QVERIFY(!observed.contains(forgotten,peer.serverPort()));
    QCOMPARE(actual->status().activeHashes,std::size_t{1}); QVERIFY(actual->close());
  }
  void invalidInputsAndUnavailablePoliciesFailBeforeDiscovery() {
    auto policy=localPolicy(); engine::MainlineDhtOptions opts; opts.bootstrapNodes.clear(); opts.port=dhtPort(); opts.ipv6=false;
    auto disabled=policy; disabled.dht=false; QVERIFY(!engine::MainlineDhtService::create(disabled,opts));
    auto isolated=policy; isolated.mode=engine::NetworkMode::IsolatedLoopback; QVERIFY(!engine::MainlineDhtService::create(isolated,opts));
    auto proxied=policy; proxied.proxy.kind=engine::NetworkProxyKind::Socks5; proxied.proxy.host="127.0.0.1"; proxied.proxy.port=1;
    QVERIFY(!engine::MainlineDhtService::create(proxied,opts));
    auto actual=engine::MainlineDhtService::create(policy,opts); QVERIFY(actual);
    QVERIFY(!(*actual)->lookup(lt::sha1_hash{})); QVERIFY(!(*actual)->announce(hash('E'),0));
    QVERIFY(!(*actual)->addNode({"",1})); QVERIFY(!(*actual)->addNode({"0.0.0.0",1})); QVERIFY(!(*actual)->addNode({"127.0.0.1",0}));
    QCOMPARE((*actual)->status().activeHashes,std::size_t{0}); QCOMPARE((*actual)->status().lookups,std::uint64_t{0});
    QVERIFY((*actual)->close());
  }
  void checkpointRecreatesActualLookupWithoutRoutersAndOptionallyRestoresWireIdentity() {
    QTcpServer peer; QVERIFY(peer.listen(QHostAddress::LocalHost,0)); OwnedKrpc fixture(peer.serverPort());
    const auto firstHash=hash('R'),secondHash=hash('S'),freshHash=hash('T');
    fixture.allow(firstHash); fixture.allow(secondHash); fixture.allow(freshHash);
    auto opts=options(fixture,peer.serverPort()); opts.bootstrapNodes.clear();
    auto first=engine::MainlineDhtService::create(localPolicy(),opts); QVERIFY(first);
    const auto premature=(*first)->checkpoint(); QVERIFY(!premature); QCOMPARE(premature.error().code,storage::ErrorCode::Busy);
    // Configured routers are excluded from LT routing buckets. Add this actual
    // node, then prove a response before asking LT to save its real routing state.
    QVERIFY((*first)->addNode({"127.0.0.1",fixture.port()})); Observations firstObserved;
    QTRY_VERIFY_WITH_TIMEOUT((firstObserved.pump(**first),fixture.bootstrapQueries>0 || !fixture.failure.isEmpty() || !firstObserved.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(firstObserved.failure.isEmpty(),qPrintable(firstObserved.failure));
    QVERIFY((*first)->lookup(firstHash));
    QTRY_VERIFY_WITH_TIMEOUT((firstObserved.pump(**first),firstObserved.contains(firstHash,peer.serverPort()) || !fixture.failure.isEmpty() || !firstObserved.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(firstObserved.failure.isEmpty(),qPrintable(firstObserved.failure));
    QVERIFY(firstObserved.contains(firstHash,peer.serverPort())); QCOMPARE(fixture.clientIds(firstHash).size(),std::size_t{1});
    const auto originalId=*fixture.clientIds(firstHash).begin(); const auto saved=(*first)->checkpoint();
    QVERIFY2(saved,saved?"":saved.error().message.c_str()); QVERIFY(!saved->empty());
    const auto document=core::Document::parse(*saved); QVERIFY(document); QCOMPARE(document->root().children.size(),std::size_t{2});
    const auto* dht=field(document->root(),"dht state",core::Node::Type::Dictionary); QVERIFY(dht);
    const auto* ids=field(*dht,"node-id",core::Node::Type::List); QVERIFY(ids); QCOMPARE(ids->children.size(),std::size_t{1});
    QCOMPARE(bytes(ids->children.front().bytes).first(20),originalId);
    bool actualContact=false;
    for (const auto name:{"nodes","nodes6"}) {
      const auto* contacts=field(*dht,name,core::Node::Type::List); if (!contacts) { continue; }
      for (const auto& contact:contacts->children) { actualContact |= bytes(contact.bytes)==compact(fixture.port()); }
    }
    QVERIFY(actualContact); QVERIFY((*first)->close()); QVERIFY(!(*first)->checkpoint());
    opts.restoredState=*saved; // No bootstrap routers or explicit addNode on either restart.
    auto second=engine::MainlineDhtService::create(localPolicy(),opts); QVERIFY(second); QVERIFY((*second)->lookup(secondHash)); Observations secondObserved;
    QTRY_VERIFY_WITH_TIMEOUT((secondObserved.pump(**second),secondObserved.contains(secondHash,peer.serverPort()) || !fixture.failure.isEmpty() || !secondObserved.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(secondObserved.failure.isEmpty(),qPrintable(secondObserved.failure));
    QVERIFY(secondObserved.contains(secondHash,peer.serverPort())); QCOMPARE(fixture.clientIds(secondHash).size(),std::size_t{1});
    QCOMPARE(*fixture.clientIds(secondHash).begin(),originalId); QVERIFY((*second)->close());
    opts.restoreIdentity=false;
    auto fresh=engine::MainlineDhtService::create(localPolicy(),opts); QVERIFY(fresh); QVERIFY((*fresh)->lookup(freshHash)); Observations freshObserved;
    QTRY_VERIFY_WITH_TIMEOUT((freshObserved.pump(**fresh),freshObserved.contains(freshHash,peer.serverPort()) || !fixture.failure.isEmpty() || !freshObserved.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(freshObserved.failure.isEmpty(),qPrintable(freshObserved.failure));
    QVERIFY(freshObserved.contains(freshHash,peer.serverPort())); QCOMPARE(fixture.clientIds(freshHash).size(),std::size_t{1});
    QVERIFY(*fixture.clientIds(freshHash).begin()!=originalId); QVERIFY((*fresh)->close());
  }
  void injectedSettingsAndMalformedCheckpointCannotConstructAListener_data() {
    QTest::addColumn<QByteArray>("checkpoint");
    QTest::newRow("injected-root-settings")<<dictionary({{"dht state",dictionary({})},{"settings",dictionary({{"enable_dht","i1e"}})}});
    QTest::newRow("injected-nested-settings")<<dictionary({{"dht state",dictionary({{"settings",dictionary({})}})}});
    QTest::newRow("old-bare-node-id")<<dictionary({{"dht state",dictionary({{"node-id",string(QByteArray(20,'A'))}})}});
    QTest::newRow("zero-node-identity")<<dictionary({{"dht state",dictionary({{"node-id",list({string(QByteArray(20,'\0')+QByteArray::fromHex("7f000001"))})}})}});
    QTest::newRow("zero-contact-port")<<dictionary({{"dht state",dictionary({{"nodes",list({string(compact(0))})}})}});
    QTest::newRow("malformed-bencode")<<QByteArray("not-bencode");
  }
  void injectedSettingsAndMalformedCheckpointCannotConstructAListener() {
    QFETCH(QByteArray,checkpoint); auto opts=engine::MainlineDhtOptions{};
    opts.port=dhtPort(); opts.ipv6=false; opts.bootstrapNodes.clear(); opts.restoredState=checkpoint.toStdString();
    const auto refused=engine::MainlineDhtService::create(localPolicy(),opts); QVERIFY(!refused);
    QCOMPARE(refused.error().code,storage::ErrorCode::InvalidFormat);
    QUdpSocket unbound; QVERIFY(unbound.bind(QHostAddress::LocalHost,static_cast<quint16>(opts.port),QUdpSocket::DontShareAddress));
  }
  void untrustedLegacyHintFailuresCannotSuppressThePermittedOwnedNode() {
    QTcpServer peer; QVERIFY(peer.listen(QHostAddress::LocalHost,0)); OwnedKrpc fixture(peer.serverPort());
    const auto wanted=hash('U'); fixture.allow(wanted); auto opts=options(fixture,peer.serverPort()); opts.bootstrapNodes.clear();
    opts.restoredNodes={{"non-numeric.invalid",6881},{"127.0.0.1",0},{"0.0.0.0",6881},
        {"224.0.0.1",6881},{"10.0.0.1",6881},{"::1",6881},{"127.0.0.1",fixture.port()}};
    auto actual=engine::MainlineDhtService::create(localPolicy(),opts); QVERIFY(actual); QVERIFY((*actual)->lookup(wanted)); Observations observed;
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(**actual),observed.contains(wanted,peer.serverPort()) || !fixture.failure.isEmpty() || !observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));
    QVERIFY(observed.contains(wanted,peer.serverPort())); QVERIFY(fixture.gets(wanted)>0);
    const auto saved=(*actual)->checkpoint(); QVERIFY(saved); const auto document=core::Document::parse(*saved); QVERIFY(document);
    const auto* dht=field(document->root(),"dht state",core::Node::Type::Dictionary); QVERIFY(dht); std::size_t contacts=0;
    for (const auto name:{"nodes","nodes6"}) {
      const auto* list=field(*dht,name,core::Node::Type::List); if (!list) { continue; }
      for (const auto& contact:list->children) { QCOMPARE(bytes(contact.bytes),compact(fixture.port())); ++contacts; }
    }
    QVERIFY(contacts>0); QVERIFY((*actual)->close());
  }
  void corruptDisposableStateDoesNotRerouteOrDisableTheOwnedTorrentSession() {
    Client client; auto cached=storage::MainlineCheckpoint::load(*client.lease,"mldht"); QVERIFY(cached);
    QVERIFY(cached->save(*client.lease,"not-dht"));
    const auto path=client.profile+"/BiglyBTC-mainline.config"; const auto before=test::read(path);
    auto policy=localPolicy(); policy.mainlinePort=dhtPort(); auto actual=owner();
    QVERIFY(actual->configureNetwork(policy)); QVERIFY(actual->configureMainlineBootstrap({})); QVERIFY(actual->startIdle(*client.lease));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value() && actual->tcpListenPort().has_value()),15000);
    const auto discovery=actual->mainlineDiscovery(); QCOMPARE(discovery.state,engine::MainlineDiscoveryStatus::State::Running);
    QVERIFY(!discovery.checkpointLoaded && discovery.checkpointFailure); QCOMPARE(discovery.legacyHints,std::size_t{0});
    const auto route=actual->liveSettings(); QVERIFY(route);
    QCOMPARE(route->listenInterfaces,std::string("127.0.0.1:0")); QCOMPARE(route->outgoingInterfaces,std::string("127.0.0.1"));
    QCOMPARE(route->proxyType,static_cast<int>(lt::settings_pack::none)); QVERIFY(!route->dht);
    QVERIFY(!QFileInfo::exists(client.payload)); QCOMPARE(test::read(path),before);
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined && closed.retirement.storageReleased && !closed.checkpointFailure);
    QVERIFY(actual->mainlineDiscovery().checkpointFailure); QVERIFY(!actual->mainlineDiscovery().checkpointSaved);
    QCOMPARE(test::read(path),before); QCOMPARE(test::read(client.sentinel),QByteArray("unchanged-owned-sentinel"));
  }
  void hashOnlyMagnetImportsMetadataFromOwnedMainlineResult() {
    test::OwnedEngineFixture seed(false); QTRY_VERIFY_WITH_TIMEOUT(seed.ready(),15000);
    const auto seedState=test::read(seed.stateFile); const auto seedInventory=test::read(seed.profile+"/downloads.config");
    std::vector<QByteArray> originalPayload; for (const auto& file:seed.files) { originalPayload.push_back(test::read(seed.payload+'/'+file.relative)); }
    OwnedKrpc fixture(seed.port()); Client client; auto policy=localPolicy(); policy.mainlinePort=dhtPort(seed.port());
    const auto originalRoot=client.profile+"/plugins/mldht/";
    const QByteArray originalId("# preserved original ID\n0123456789ABCDEF0123456789ABCDEF01234567\n");
    const auto original4=originalCache(fixture.port()),original6=originalCache(0);
    test::write(originalRoot+"baseID.config",originalId); test::write(originalRoot+"IPv4-table.cache",original4); test::write(originalRoot+"IPv6-table.cache",original6);
    auto parsed=engine::parseMagnetIntent("magnet:?xt=urn:btih:"+seed.hash->hex(),client.payload.toStdString(),true,policy);
    QVERIFY(parsed); QVERIFY(parsed->peers.empty()); QVERIFY(parsed->trackers.empty()); QVERIFY(parsed->webSeeds.empty()); QVERIFY(parsed->dhtNodes.empty());
    fixture.allow(parsed->requested.v1);
    auto queued=engine::queuePendingMagnet(*client.lease,*parsed,policy); QVERIFY(queued);
    auto actual=owner(); QVERIFY(actual->configureNetwork(policy));
    // No public/configured routers: the original-format owned contact is a
    // read-only hint. The restart below loads native state too; the dedicated
    // service case independently proves state-only routing without these hints.
    QVERIFY(actual->configureMainlineBootstrap({})); QVERIFY(actual->startIdle(*client.lease));
    QVERIFY(actual->startMagnet(*client.lease,*queued,client.profile.toStdString()));
    QString pollFailure;
    const auto terminal=[&] {
      if (!actual->poll()) { pollFailure=QStringLiteral("Persistent owner poll failed"); return true; }
      const auto row=pending(*actual,*seed.hash);
      return !fixture.failure.isEmpty() || (row && (row->phase==engine::MagnetPhase::Failed
          || (row->phase==engine::MagnetPhase::Imported && !row->retained)));
    };
    QTRY_VERIFY_WITH_TIMEOUT(terminal(),45000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(pollFailure.isEmpty(),qPrintable(pollFailure));
    const auto row=pending(*actual,*seed.hash); QVERIFY(row);
    QVERIFY2(!row->failure,row->failure?row->failure->message.c_str():"none"); QCOMPARE(row->phase,engine::MagnetPhase::Imported); QVERIFY(!row->retained);
    const auto discovery=actual->mainlineDiscovery(); QCOMPARE(discovery.state,engine::MainlineDiscoveryStatus::State::Running);
    QVERIFY(discovery.legacyHints>0);
    QVERIFY(discovery.lookups>0); QVERIFY(discovery.deliveredPeers>0); QCOMPARE(discovery.announces,std::uint64_t{0});
    QVERIFY(fixture.gets(parsed->requested.v1)>0); QCOMPARE(fixture.announced(parsed->requested.v1),0); QVERIFY(actual->managedDownloads().empty());
    QVERIFY(!QFileInfo::exists(client.payload));
    auto inventory=core::Document::parse(test::read(client.profile+"/downloads.config").toStdString()); QVERIFY(inventory);
    auto library=core::readLibrary(*inventory); QVERIFY(library); QVERIFY(library->issues.empty()); QCOMPARE(library->downloads.size(),std::size_t{1});
    QVERIFY(library->downloads.front().hash==seed.hash);
    QCOMPARE(library->downloads.front().originalState,std::int64_t{70}); QVERIFY(!library->downloads.front().forceStart);
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(closed.sessionJoined); QVERIFY(closed.retirement.storageReleased); QVERIFY(!closed.checkpointFailure);
    QCOMPARE(actual->mainlineDiscovery().state,engine::MainlineDiscoveryStatus::State::Closed);
    QVERIFY(actual->mainlineDiscovery().checkpointSaved);
    auto checkpoint=storage::MainlineCheckpoint::load(*client.lease,"mldht"); QVERIFY(checkpoint && checkpoint->state() && !checkpoint->state()->empty());
    test::OwnedEngineFixture secondSeed(true); QTRY_VERIFY_WITH_TIMEOUT(secondSeed.ready(),15000); QVERIFY(secondSeed.hash!=seed.hash);
    const auto secondState=test::read(secondSeed.stateFile),secondInventory=test::read(secondSeed.profile+"/downloads.config");
    fixture.peerPort(secondSeed.port());
    auto secondIntent=engine::parseMagnetIntent("magnet:?xt=urn:btih:"+secondSeed.hash->hex(),client.payload.toStdString(),true,policy);
    QVERIFY(secondIntent); QVERIFY(secondIntent->peers.empty() && secondIntent->trackers.empty() && secondIntent->webSeeds.empty() && secondIntent->dhtNodes.empty());
    fixture.allow(secondIntent->requested.v1);
    auto secondQueued=engine::queuePendingMagnet(*client.lease,*secondIntent,policy); QVERIFY(secondQueued);
    auto restarted=owner(7104); QVERIFY(restarted->configureNetwork(policy)); QVERIFY(restarted->configureMainlineBootstrap({}));
    QVERIFY(restarted->startIdle(*client.lease)); QVERIFY(restarted->mainlineDiscovery().checkpointLoaded);
    QVERIFY(restarted->startMagnet(*client.lease,*secondQueued,client.profile.toStdString()));
    const auto secondTerminal=[&] {
      if (!restarted->poll()) { pollFailure=QStringLiteral("Restarted persistent owner poll failed"); return true; }
      const auto current=pending(*restarted,*secondSeed.hash);
      return !fixture.failure.isEmpty() || (current && (current->phase==engine::MagnetPhase::Failed
          || (current->phase==engine::MagnetPhase::Imported && !current->retained)));
    };
    QTRY_VERIFY_WITH_TIMEOUT(secondTerminal(),45000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure)); QVERIFY2(pollFailure.isEmpty(),qPrintable(pollFailure));
    const auto secondRow=pending(*restarted,*secondSeed.hash); QVERIFY(secondRow);
    QVERIFY2(!secondRow->failure,secondRow->failure?secondRow->failure->message.c_str():"none"); QCOMPARE(secondRow->phase,engine::MagnetPhase::Imported);
    QVERIFY(!secondRow->retained && restarted->managedDownloads().empty()); QVERIFY(fixture.gets(secondIntent->requested.v1)>0);
    QCOMPARE(fixture.announced(secondIntent->requested.v1),0); QVERIFY(!QFileInfo::exists(client.payload));
    const auto secondClosed=restarted->close(std::chrono::steady_clock::now()+5s);
    QVERIFY(secondClosed.sessionJoined && secondClosed.retirement.storageReleased && !secondClosed.checkpointFailure);
    QVERIFY(restarted->mainlineDiscovery().checkpointSaved);
    const auto both=core::Document::parse(test::read(client.profile+"/downloads.config").toStdString()); QVERIFY(both);
    const auto bothLibrary=core::readLibrary(*both); QVERIFY(bothLibrary && bothLibrary->issues.empty()); QCOMPARE(bothLibrary->downloads.size(),std::size_t{2});
    for (const auto& download:bothLibrary->downloads) { QCOMPARE(download.originalState,std::int64_t{70}); QVERIFY(!download.forceStart); }
    QCOMPARE(test::read(originalRoot+"baseID.config"),originalId); QCOMPARE(test::read(originalRoot+"IPv4-table.cache"),original4); QCOMPARE(test::read(originalRoot+"IPv6-table.cache"),original6);
    QCOMPARE(test::read(secondSeed.stateFile),secondState); QCOMPARE(test::read(secondSeed.profile+"/downloads.config"),secondInventory); QVERIFY(secondSeed.intact(false));
    QCOMPARE(test::read(client.sentinel),QByteArray("unchanged-owned-sentinel"));
    QCOMPARE(test::read(seed.stateFile),seedState); QCOMPARE(test::read(seed.profile+"/downloads.config"),seedInventory); QVERIFY(seed.intact(false));
    for (std::size_t i=0;i<seed.files.size();++i) { QCOMPARE(test::read(seed.payload+'/'+seed.files[i].relative),originalPayload[i]); }
  }
  void inactiveOrProxiedOwnerNeverFallsBackToMainline_data() {
    QTest::addColumn<int>("route"); QTest::newRow("isolated")<<0; QTest::newRow("normal-disabled")<<1; QTest::newRow("proxy-unavailable")<<2;
  }
  void inactiveOrProxiedOwnerNeverFallsBackToMainline() {
    QFETCH(int,route); Client client; auto policy=localPolicy(); QTcpServer proxy;
    if (route==0) { policy=engine::NetworkPolicy{}; }
    if (route==1) { policy.dht=false; }
    if (route==2) {
      QVERIFY(proxy.listen(QHostAddress::LocalHost,0)); policy.bindAddresses={"0.0.0.0"};
      policy.proxy.kind=engine::NetworkProxyKind::Socks5; policy.proxy.host="127.0.0.1"; policy.proxy.port=proxy.serverPort(); policy.proxy.peers=true;
    }
    policy.mainlinePort=dhtPort(); auto actual=owner(); QVERIFY(actual->configureNetwork(policy));
    QVERIFY(actual->configureMainlineBootstrap({})); QVERIFY(actual->startIdle(*client.lease)); QVERIFY(actual->poll());
    const auto state=actual->mainlineDiscovery();
    QCOMPARE(state.state,route==2?engine::MainlineDiscoveryStatus::State::Unavailable:engine::MainlineDiscoveryStatus::State::Disabled);
    QCOMPARE(state.lookups,std::uint64_t{0}); QCOMPARE(state.announces,std::uint64_t{0}); QCOMPARE(state.deliveredPeers,std::uint64_t{0});
    if (route==2) { QVERIFY(state.failure); }
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s); QVERIFY(closed.sessionJoined); QVERIFY(closed.retirement.storageReleased);
    QCOMPARE(test::read(client.sentinel),QByteArray("unchanged-owned-sentinel"));
  }
  void originalPerTorrentDhtSourcePermissions_data() {
    QTest::addColumn<QByteArray>("key"); QTest::addColumn<QByteArray>("value"); QTest::addColumn<bool>("allowed");
    QTest::newRow("default-public")<<QByteArray{}<<QByteArray{}<<true;
    QTest::newRow("DHT-source-disabled")<<QByteArray("peersources")<<QByteArray("l7:Trackere")<<false;
    QTest::newRow("DHT-source-denied")<<QByteArray("peersourcesdenied")<<QByteArray("l3:DHTe")<<false;
    QTest::newRow("announce-disabled-scrape-pending")<<QByteArray("pluginoptions")<<QByteArray("d5:mldhtd14:enableannouncei0eee")<<false;
  }
  void originalPerTorrentDhtSourcePermissions() {
    QFETCH(QByteArray,key); QFETCH(QByteArray,value); QFETCH(bool,allowed); test::OwnedEngineFixture fixture(false);
    if (!key.isEmpty()) {
      auto source=core::Document::parse(test::read(fixture.stateFile).toStdString()); QVERIFY(source);
      const auto* attributes=source->find("attributes"); QVERIFY(attributes); auto raw=core::encodeValue(*attributes); QVERIFY(raw);
      auto changed=core::Document::parse(*raw); QVERIFY(changed); QVERIFY(changed->replaceValue(key.toStdString(),value.toStdString()));
      QVERIFY(source->replaceValue("attributes",changed->serialize())); test::write(fixture.stateFile,QByteArray::fromStdString(source->serialize()));
    }
    auto held=storage::ProfileLease::acquire(fixture.native()); QVERIFY(held);
    auto prepared=engine::detail::ManagedStorage::prepare(*held,*fixture.hash,localPolicy());
    QVERIFY2(prepared,prepared?"":prepared.error().message.c_str());
    QCOMPARE(prepared->mainlinePolicy().discover,allowed); QCOMPARE(prepared->mainlinePolicy().announce,allowed);
  }
  void actualPeerPortBootstrapsHashOnlyMetadataAndAdvertisesSeparateListener(){
    test::OwnedEngineFixture source(false),metadata(true);QTRY_VERIFY_WITH_TIMEOUT(metadata.ready(),15000);
    const auto metadataBefore=test::read(metadata.stateFile),metadataInventoryBefore=test::read(metadata.profile+"/downloads.config");
    auto held=storage::ProfileLease::acquire(source.native());QVERIFY(held);
    auto policy=localPolicy();policy.mainlinePeerBootstrapOnly=true;policy.mainlinePort=dhtPort(metadata.port());
    OwnedKrpc fixture(metadata.port(),QHostAddress(QStringLiteral("127.0.0.2")));
    fixture.allowWithoutPeers(lt::sha1_hash(reinterpret_cast<const char*>(source.hash->bytes().data())));
    const auto destination=source.root.path()+"/metadata-only-payload";
    auto intent=engine::parseMagnetIntent("magnet:?xt=urn:btih:"+metadata.hash->hex(),destination.toStdString(),true,policy);QVERIFY(intent);
    QVERIFY(intent->peers.empty()&&intent->trackers.empty()&&intent->dhtNodes.empty()&&intent->webSeeds.empty());fixture.allow(intent->requested.v1);
    auto queued=engine::queuePendingMagnet(*held,*intent,policy);QVERIFY(queued);
    auto actual=owner(7201);QVERIFY(actual->configureNetwork(policy));QVERIFY(actual->configureMainlineBootstrap({}));QVERIFY(actual->startIdle(*held));
    QVERIFY(actual->startManaged(*held,{.hash=*source.hash,.forceStart=true}));
    QVERIFY(actual->startMagnet(*held,*queued,source.profile.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&actual->tcpListenPort()&&managed(*actual,*source.hash)
        &&managed(*actual,*source.hash)->phase==engine::ManagedPhase::Downloading&&actual->mainlineDiscovery().portBridgeAvailable),15000);
    const auto transfer=*actual->tcpListenPort();QVERIFY(transfer!=policy.mainlinePort);fixture.announcePort(transfer);
    QVERIFY(!actual->mainlineDiscovery().checkpointLoaded);QCOMPARE(actual->mainlineDiscovery().legacyHints,std::size_t{0});
    QCOMPARE(actual->mainlineDiscovery().portHintsAccepted,std::uint64_t{0});QCOMPARE(fixture.bootstrapQueries,0);
    PortPeer peer(transfer,*source.hash);
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&(!peer.advertised.empty()||!peer.failure.isEmpty())),15000);
    QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));QVERIFY(peer.ready()&&peer.dhtSupported);
    for(const auto port:peer.advertised){QCOMPARE(port,static_cast<unsigned short>(policy.mainlinePort));QVERIFY(port!=transfer);QVERIFY(port!=peer.port());}
    // The real connected source is127.0.0.2; the KRPC endpoint binds there.
    // A guessed127.0.0.1 source or a TCP-port substitution cannot make progress.
    peer.sendPort(0);peer.barrier();QTRY_VERIFY_WITH_TIMEOUT(peer.barriers==1||!peer.failure.isEmpty(),15000);
    QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));QVERIFY(actual->poll());
    QCOMPARE(actual->mainlineDiscovery().portHintsAccepted,std::uint64_t{0});QCOMPARE(fixture.bootstrapQueries,0);
    peer.sendPort(fixture.port());peer.barrier();QTRY_VERIFY_WITH_TIMEOUT(peer.barriers==2||!peer.failure.isEmpty(),15000);
    QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&(pending(*actual,*metadata.hash)
        &&pending(*actual,*metadata.hash)->phase==engine::MagnetPhase::Imported&&!pending(*actual,*metadata.hash)->retained)),45000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));const auto result=pending(*actual,*metadata.hash);QVERIFY(result&&!result->failure);
    const auto discovery=actual->mainlineDiscovery();QCOMPARE(discovery.portHintsAccepted,std::uint64_t{1});QVERIFY(discovery.portHintsObserved>=1);
    QVERIFY(!discovery.portHintsLost);QVERIFY(discovery.deliveredPeers>0);QVERIFY(fixture.gets(intent->requested.v1)>0);
    QCOMPARE(fixture.announced(intent->requested.v1),0);QCOMPARE(fixture.sourcePorts,std::set<unsigned short>{static_cast<unsigned short>(policy.mainlinePort)});
    QVERIFY(!QFileInfo::exists(destination));const auto saved=core::Document::parse(test::read(source.profile+"/downloads.config").toStdString());QVERIFY(saved);
    const auto library=core::readLibrary(*saved);QVERIFY(library&&library->issues.empty());
    const auto imported=std::ranges::find_if(library->downloads,[&](const auto& row){return row.hash==metadata.hash;});QVERIFY(imported!=library->downloads.end());
    QCOMPARE(imported->originalState,std::int64_t{70});QVERIFY(!imported->forceStart);
    const auto expected=core::Document::parse(metadataBefore.toStdString());QVERIFY(expected);
    const auto received=core::Document::parse(test::read(source.profile+"/active/"+QString::fromStdString(metadata.hash->hex())+".dat").toStdString());QVERIFY(received);
    const auto* expectedInfo=expected->find("info");const auto* receivedInfo=received->find("info");QVERIFY(expectedInfo&&receivedInfo);
    QCOMPARE(received->originalBytes().substr(receivedInfo->begin,receivedInfo->end-receivedInfo->begin),
        expected->originalBytes().substr(expectedInfo->begin,expectedInfo->end-expectedInfo->begin));
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s);QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased&&!closed.checkpointFailure);
    QVERIFY(source.accountingIntact(false));QVERIFY(metadata.intact(false));
    QCOMPARE(test::read(metadata.stateFile),metadataBefore);QCOMPARE(test::read(metadata.profile+"/downloads.config"),metadataInventoryBefore);
  }
  void queuedPeerPortCannotSurviveStopAndReadmission(){
    test::OwnedEngineFixture source(false);auto held=storage::ProfileLease::acquire(source.native());QVERIFY(held);
    QTcpServer unused;QVERIFY(unused.listen(QHostAddress::LocalHost,0));OwnedKrpc fixture(unused.serverPort(),QHostAddress(QStringLiteral("127.0.0.2")));
    fixture.allowWithoutPeers(lt::sha1_hash(reinterpret_cast<const char*>(source.hash->bytes().data())));
    auto policy=localPolicy();policy.mainlinePeerBootstrapOnly=true;policy.mainlinePort=dhtPort();auto actual=owner(7202);
    QVERIFY(actual->configureNetwork(policy));QVERIFY(actual->configureMainlineBootstrap({}));QVERIFY(actual->startIdle(*held));QVERIFY(actual->startManaged(*held,{.hash=*source.hash,.forceStart=true}));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&actual->tcpListenPort()&&managed(*actual,*source.hash)
        &&managed(*actual,*source.hash)->phase==engine::ManagedPhase::Downloading&&actual->mainlineDiscovery().portBridgeAvailable),15000);
    fixture.announcePort(*actual->tcpListenPort());const auto old=managed(*actual,*source.hash)->admission;PortPeer peer(*actual->tcpListenPort(),*source.hash);
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&(!peer.advertised.empty()||!peer.failure.isEmpty())),15000);QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));
    peer.sendPort(fixture.port());peer.barrier();QTRY_VERIFY_WITH_TIMEOUT(peer.barriers==1||!peer.failure.isEmpty(),15000);QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));
    // No owner poll between the ordered wire barrier and manual retirement.
    QVERIFY(actual->stopManaged(*source.hash));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&managed(*actual,*source.hash)&&!managed(*actual,*source.hash)->retained),15000);
    QCOMPARE(actual->mainlineDiscovery().portHintsAccepted,std::uint64_t{0});QCOMPARE(fixture.bootstrapQueries,0);
    QVERIFY(actual->startManaged(*held,{.hash=*source.hash,.forceStart=true}));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&managed(*actual,*source.hash)&&managed(*actual,*source.hash)->phase==engine::ManagedPhase::Downloading),15000);
    QVERIFY(managed(*actual,*source.hash)->admission!=old);QCOMPARE(actual->mainlineDiscovery().portHintsAccepted,std::uint64_t{0});
    PortPeer current(*actual->tcpListenPort(),*source.hash);QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&(!current.advertised.empty()||!current.failure.isEmpty())),15000);
    QVERIFY2(current.failure.isEmpty(),qPrintable(current.failure));current.sendPort(fixture.port());current.barrier();
    QTRY_VERIFY_WITH_TIMEOUT(current.barriers==1||!current.failure.isEmpty(),15000);QVERIFY2(current.failure.isEmpty(),qPrintable(current.failure));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&(fixture.gets(lt::sha1_hash(reinterpret_cast<const char*>(source.hash->bytes().data())))>0||!fixture.failure.isEmpty())),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QCOMPARE(actual->mainlineDiscovery().portHintsAccepted,std::uint64_t{1});
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s);QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased&&!closed.checkpointFailure);QVERIFY(source.accountingIntact(false));
  }
  void actualPortFloodWithdrawsAdmissionBeforeUnrelatedOwnerProgress(){
    test::OwnedEngineFixture source(false);auto held=storage::ProfileLease::acquire(source.native());QVERIFY(held);
    QTcpServer unused;QVERIFY(unused.listen(QHostAddress::LocalHost,0));OwnedKrpc fixture(unused.serverPort(),QHostAddress(QStringLiteral("127.0.0.2")));
    auto policy=localPolicy();policy.mainlinePeerBootstrapOnly=true;policy.mainlinePort=dhtPort();auto actual=owner(7203);
    QVERIFY(actual->configureNetwork(policy));QVERIFY(actual->configureMainlineBootstrap({}));QVERIFY(actual->startIdle(*held));QVERIFY(actual->startManaged(*held,{.hash=*source.hash,.forceStart=true}));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&actual->tcpListenPort()&&managed(*actual,*source.hash)
        &&managed(*actual,*source.hash)->phase==engine::ManagedPhase::Downloading&&actual->mainlineDiscovery().portBridgeAvailable),15000);
    PortPeer peer(*actual->tcpListenPort(),*source.hash);QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&(!peer.advertised.empty()||!peer.failure.isEmpty())),15000);QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));
    peer.sendPort(fixture.port(),65);peer.barrier();QTRY_VERIFY_WITH_TIMEOUT(peer.barriers==1||!peer.failure.isEmpty(),15000);QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));
    QVERIFY(actual->poll());const auto failed=actual->mainlineDiscovery();QVERIFY(failed.portHintsLost);QCOMPARE(failed.portHintsAccepted,std::uint64_t{0});
    QCOMPARE(failed.state,engine::MainlineDiscoveryStatus::State::Running);QCOMPARE(fixture.bootstrapQueries,0);QVERIFY(actual->tcpListenPort());
    // The original transfer listener and same owner remain live; a new real
    // handshake/FAST barrier proves withdrawal did not kill ordinary TCP.
    PortPeer after(*actual->tcpListenPort(),*source.hash,QHostAddress(QStringLiteral("127.0.0.3")));QTRY_VERIFY_WITH_TIMEOUT(after.ready()||!after.failure.isEmpty(),15000);
    QVERIFY2(after.failure.isEmpty(),qPrintable(after.failure));after.barrier();QTRY_VERIFY_WITH_TIMEOUT(after.barriers==1||!after.failure.isEmpty(),15000);
    QVERIFY2(after.failure.isEmpty(),qPrintable(after.failure));QVERIFY(after.advertised.empty());QVERIFY(actual->poll());QVERIFY(actual->mainlineDiscovery().portHintsLost);
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s);QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased&&!closed.checkpointFailure);QVERIFY(source.accountingIntact(false));
  }
  void deniedSourceCannotAdvertiseOrBootstrapPort_data(){
    QTest::addColumn<QByteArray>("key");QTest::addColumn<QByteArray>("value");
    QTest::newRow("source-disabled")<<QByteArray("peersources")<<QByteArray("l7:Trackere");
    QTest::newRow("source-denied")<<QByteArray("peersourcesdenied")<<QByteArray("l3:DHTe");
    QTest::newRow("private")<<QByteArray{}<<QByteArray{};
  }
  void deniedSourceCannotAdvertiseOrBootstrapPort(){
    QFETCH(QByteArray,key);QFETCH(QByteArray,value);test::OwnedEngineFixture source(false);
    auto doc=core::Document::parse(test::read(source.stateFile).toStdString());QVERIFY(doc);
    if(key.isEmpty()){
      const auto* info=doc->find("info");QVERIFY(info);auto encoded=core::encodeValue(*info);QVERIFY(encoded);auto changed=core::Document::parse(*encoded);QVERIFY(changed);
      QVERIFY(changed->replaceValue("private","i1e"));QVERIFY(doc->replaceValue("info",changed->serialize()));
      const auto raw=QCryptographicHash::hash(QByteArray::fromStdString(changed->serialize()),QCryptographicHash::Sha1);
      const auto parsed=core::TorrentHash::parse(std::string_view(raw.constData(),static_cast<std::size_t>(raw.size())));QVERIFY(parsed);
      const auto oldFile=source.stateFile;source.hash=*parsed;source.stateFile=source.profile+"/active/"+QString::fromStdString(parsed->hex())+".dat";
      test::write(source.stateFile,QByteArray::fromStdString(doc->serialize()));QVERIFY(QFile::remove(oldFile));
      auto inventory=core::Document::parse(test::read(source.profile+"/downloads.config").toStdString());QVERIFY(inventory);
      const auto* rows=inventory->find("downloads");QVERIFY(rows&&rows->children.size()==1);auto rowBytes=core::encodeValue(rows->children[0]);QVERIFY(rowBytes);auto row=core::Document::parse(*rowBytes);QVERIFY(row);
      QVERIFY(row->replaceValue("torrent_hash",string(raw).toStdString()));QVERIFY(row->replaceValue("torrent",string(source.stateFile.toUtf8()).toStdString()));
      QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(source.profile+"/downloads.config",QByteArray::fromStdString(inventory->serialize()));
    }else{
      const auto* attrs=doc->find("attributes");QVERIFY(attrs);auto encoded=core::encodeValue(*attrs);QVERIFY(encoded);auto changed=core::Document::parse(*encoded);QVERIFY(changed);
      QVERIFY(changed->replaceValue(key.toStdString(),value.toStdString()));QVERIFY(doc->replaceValue("attributes",changed->serialize()));test::write(source.stateFile,QByteArray::fromStdString(doc->serialize()));
    }
    auto held=storage::ProfileLease::acquire(source.native());QVERIFY(held);auto policy=localPolicy();policy.mainlinePeerBootstrapOnly=true;policy.mainlinePort=dhtPort();auto actual=owner(7204);
    QVERIFY(actual->configureNetwork(policy));QVERIFY(actual->configureMainlineBootstrap({}));QVERIFY(actual->startIdle(*held));QVERIFY(actual->startManaged(*held,{.hash=*source.hash,.forceStart=true}));
    QTRY_VERIFY_WITH_TIMEOUT((actual->poll().has_value()&&actual->tcpListenPort()&&managed(*actual,*source.hash)
        &&managed(*actual,*source.hash)->phase==engine::ManagedPhase::Downloading),15000);
    QVERIFY(!actual->mainlineDiscovery().portBridgeAvailable);
    PortPeer peer(*actual->tcpListenPort(),*source.hash);QTRY_VERIFY_WITH_TIMEOUT(peer.ready()||!peer.failure.isEmpty(),15000);QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));QUdpSocket trap;QVERIFY(trap.bind(QHostAddress(QStringLiteral("127.0.0.2")),0,QUdpSocket::DontShareAddress));
    peer.sendPort(trap.localPort());peer.barrier();QTRY_VERIFY_WITH_TIMEOUT(peer.barriers==1||!peer.failure.isEmpty(),15000);QVERIFY2(peer.failure.isEmpty(),qPrintable(peer.failure));QVERIFY(actual->poll());
    QCOMPARE(actual->mainlineDiscovery().portHintsAccepted,std::uint64_t{0});QVERIFY(peer.advertised.empty());QCOMPARE(actual->mainlineDiscovery().lookups,std::uint64_t{0});
    const auto closed=actual->close(std::chrono::steady_clock::now()+5s);QVERIFY(closed.sessionJoined&&closed.retirement.storageReleased&&!closed.checkpointFailure);QVERIFY(source.accountingIntact(false));
  }
  void peerProbeRequiresRealReplyAndActiveRoutingBeforeProgress(){
    QTcpServer peer;QVERIFY(peer.listen(QHostAddress::LocalHost,0));OwnedKrpc fixture(peer.serverPort());const auto wanted=hash('P');fixture.allow(wanted);fixture.holdPings(true);
    auto opts=options(fixture,peer.serverPort());opts.bootstrapNodes.clear();opts.onlyPeerBootstrap=true;auto actual=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY(actual);
    QVERIFY((*actual)->lookup(wanted));QVERIFY((*actual)->addPeerNode({"127.0.0.1",fixture.port()}));QCOMPARE((*actual)->status().peerBootstrapProgress,std::uint64_t{0});Observations observed;
    QTRY_VERIFY_WITH_TIMEOUT((observed.pump(**actual),fixture.bootstrapQueries>0||!fixture.failure.isEmpty()||!observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QCOMPARE((*actual)->status().peerBootstrapProgress,std::uint64_t{0});
    fixture.releasePings();QTRY_VERIFY_WITH_TIMEOUT((observed.pump(**actual),(*actual)->status().peerBootstrapProgress==1||!fixture.failure.isEmpty()||!observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QCOMPARE((*actual)->status().peerBootstrapProgress,std::uint64_t{1});
    QVERIFY(!(*actual)->addPeerNode({"127.0.0.1",fixture.port()}));QVERIFY(!(*actual)->addPeerNode({"not-numeric.invalid",1}));QVERIFY(!(*actual)->addPeerNode({"10.0.0.1",1}));
    QVERIFY((*actual)->lookup(wanted));QTRY_VERIFY_WITH_TIMEOUT((observed.pump(**actual),observed.contains(wanted,peer.serverPort())||!fixture.failure.isEmpty()||!observed.failure.isEmpty()),15000);
    QVERIFY2(fixture.failure.isEmpty(),qPrintable(fixture.failure));QVERIFY2(observed.failure.isEmpty(),qPrintable(observed.failure));QVERIFY(observed.contains(wanted,peer.serverPort()));QCOMPARE((*actual)->status().peerBootstrapProgress,std::uint64_t{1});QVERIFY((*actual)->close());
  }
  void peerProbeLifetimeBoundDoesNotIssueUnownedRequests(){
    auto opts=engine::MainlineDhtOptions{};opts.port=dhtPort();opts.ipv6=false;opts.bootstrapNodes.clear();opts.onlyPeerBootstrap=true;
    auto actual=engine::MainlineDhtService::create(localPolicy(),opts);QVERIFY(actual);
    std::vector<std::unique_ptr<QUdpSocket>> owned;
    for(std::size_t i=0;i<engine::MainlineDhtService::MaximumNodes;++i){
      auto socket=std::make_unique<QUdpSocket>();QVERIFY(socket->bind(QHostAddress::LocalHost,0,QUdpSocket::DontShareAddress));
      QVERIFY((*actual)->addPeerNode({"127.0.0.1",socket->localPort()}));owned.push_back(std::move(socket));
    }
    QUdpSocket extra;QVERIFY(extra.bind(QHostAddress::LocalHost,0,QUdpSocket::DontShareAddress));
    const auto refused=(*actual)->addPeerNode({"127.0.0.1",extra.localPort()});QVERIFY(!refused);QCOMPARE(refused.error().code,storage::ErrorCode::Busy);
    QCOMPARE((*actual)->status().peerBootstrapProgress,std::uint64_t{0});QVERIFY((*actual)->close());
    // No poll/dispatch occurred: all64 bounded registrations retire without
    // issuing a UDP request, and all numeric endpoints stayed owned throughout.
    for(const auto& socket:owned){QVERIFY(!socket->hasPendingDatagrams());}
  }
};
QTEST_GUILESS_MAIN(MainlineDhtTests)
#include "mainline_dht_tests.moc"
