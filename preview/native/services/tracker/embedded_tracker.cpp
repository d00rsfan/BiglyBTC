// SPDX-License-Identifier: GPL-2.0-or-later
#include "embedded_tracker.hpp"
#include "tracker_protocol.hpp"
#include "tracker_tls.hpp"
#include "tracker_transport.hpp"
#include "saved_share.hpp"
#include "persistent_session.hpp"
#include "download_archive.hpp"
#include "encoded_document.hpp"
#include "original_identity_digest.hpp"
#include "state_file_io.hpp"
#include "../../platform/utf8_path.hpp"
#include "saved_service_view.hpp"
#include <QCryptographicHash>
#include <QEventLoop>
#include <QHostAddress>
#include <QMessageAuthenticationCode>
#include <QNetworkDatagram>
#include <QPointer>
#include <QTcpServer>
#include <QStringDecoder>
#include <QSslSocket>
#include <QScopeGuard>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <set>
#include <thread>
namespace biglybtc::tracker {
namespace {
using Error=storage::Error;using Code=storage::ErrorCode;using Node=core::Node;namespace fs=std::filesystem;
namespace state=storage::detail;
bool concreteTrackerAddress(const QHostAddress& address) {
  const auto family = address.protocol();
  if (address.isNull() || address.isMulticast() || !address.scopeId().isEmpty()) { return false; }
  if (family == QAbstractSocket::IPv4Protocol) { return address != QHostAddress::AnyIPv4; }
  if (family != QAbstractSocket::IPv6Protocol || address == QHostAddress::AnyIPv6) { return false; }
  static const QHostAddress mappedPrefix(QStringLiteral("::ffff:0:0"));
  return !address.isInSubnet(mappedPrefix, 96);
}

struct Failure{Error error;};
void require(bool ok,Code code,const char* text){if(!ok){throw Failure{{code,text}};}}
template<class T>T take(std::expected<T,Error> value){if(!value){throw Failure{value.error()};}return std::move(*value);}
void take(std::expected<void,Error> value){if(!value){throw Failure{value.error()};}}
std::string b(std::string_view s){return std::to_string(s.size())+':'+std::string(s);}
std::string integer(std::int64_t n){return 'i'+std::to_string(n)+'e';}
std::string raw(const core::Document& d,const Node& n){return d.originalBytes().substr(n.begin,n.end-n.begin);}
void put(core::Document& d,std::string_view key,std::string value){require(bool(d.replaceValue(key,std::move(value))),Code::InvalidFormat,"Tracker edit exceeds document bound");}
core::Document doc(std::string bytes){auto value=core::Document::parse(std::move(bytes),{4*1024*1024,4*1024*1024,65536,64});require(value&&value->root().type==Node::Type::Dictionary,Code::InvalidFormat,"Malformed tracker/settings dictionary");return std::move(*value);}
std::string hashBytes(const core::TorrentHash& h){return std::string(reinterpret_cast<const char*>(h.bytes().data()),h.bytes().size());}
struct File{bool present=false;std::string bytes;};
File read(const storage::ProfileLease& lease,const char* name){auto bytes=take(state::readStateFile(lease.directoryHandle(),name,4*1024*1024));return {bytes.has_value(),bytes.value_or("")};}
void noSaving(const storage::ProfileLease& lease, const char* name) {
  const auto pending = state::stateStampAt(lease.directoryHandle(), std::string(name) + ".saving");
  require(pending && !*pending, Code::Conflict, "Resolve tracker/settings saving candidate first");
}
std::optional<storage::ConfigFile> config(const storage::ProfileLease& lease,const char* name){noSaving(lease,name);auto value=storage::ConfigFile::load(lease,name,{4*1024*1024,4*1024*1024,65536,64});if(value){require(value->recoverySource()==storage::RecoverySource::Primary,Code::Conflict,"Resolve tracker/settings fallback first");return std::move(*value);}require(value.error().code==Code::Missing, value.error().code,"Cannot load tracker/settings source");const auto backup=std::string(name)+".bak";require(!read(lease,backup.c_str()).present,Code::Conflict,"Resolve tracker/settings backup first");return {};}
void save(const storage::ProfileLease& lease,const char* name,std::optional<storage::ConfigFile>& value,core::Document after){if(value){value->document()=std::move(after);take(value->save(lease));}else{value.emplace(take(storage::ConfigFile::createMissing(lease,name,after.serialize(),{4*1024*1024,4*1024*1024,65536,64})));}}
std::int64_t num(const Node& n,std::string_view key,std::int64_t fallback){const auto* p=n.find(key);if(!p){return fallback;}require(p->type==Node::Type::Integer,Code::InvalidFormat,"Malformed tracker integer setting");return p->integer;}
bool flag(const Node& n,std::string_view key,bool fallback){const auto v=num(n,key,fallback);require(v==0||v==1,Code::InvalidFormat,"Malformed tracker boolean setting");return v==1;}
std::string text(const Node& n,std::string_view key,std::string fallback={}){const auto* p=n.find(key);if(!p){return fallback;}require(p->type==Node::Type::Bytes&&p->bytes.size()<=4096&&p->bytes.find('\0')==p->bytes.npos,Code::InvalidFormat,"Malformed tracker text setting");return std::string(p->bytes);}
bool profile(const storage::ProfileLease& lease, const fs::path& path) {
  if (!lease.retain()) { return false; }
  const auto named = state::openStatePathDirectory(path);
  if (!named) { return false; }
  const auto expected = state::stateStamp(lease.directoryHandle());
  const auto observed = state::stateStamp(named->get());
  return expected && observed && expected->owned && state::sameStateDirectory(*expected, *observed);
}
void stopped(std::stop_token token){require(!token.stop_requested(),Code::Cancelled,"Tracker request cancelled before acceptance");}
struct TorrentCredentials {
  QString username;
  QByteArray digest;
  bool operator==(const TorrentCredentials&) const = default;
};

TorrentCredentials torrentCredentials(const Node& root) {
  const auto username=text(root,"Tracker Username");
  QStringDecoder fromUtf8(QStringDecoder::Utf8,QStringDecoder::Flag::Stateless);
  TorrentCredentials credentials;
  credentials.username=fromUtf8(QByteArrayView(username.data(),qsizetype(username.size())));
  require(!fromUtf8.hasError(),Code::InvalidFormat,"Malformed tracker username");
  const auto* password=root.find("Tracker Password");
  if (password) {
    require(password->type==Node::Type::Bytes &&
        (password->bytes.empty() || password->bytes.size()==20),
        Code::InvalidFormat,"Malformed tracker password digest");
    credentials.digest=QByteArray(password->bytes.data(),qsizetype(password->bytes.size()));
  }
  return credentials;
}

std::optional<std::string> authenticate(const TorrentCredentials& credentials, std::string_view authorization) {
  const auto header=QByteArrayView(authorization.data(),qsizetype(authorization.size())).trimmed();
  const auto separator=header.indexOf(' ');
  if (separator<0 || header.first(separator).compare("Basic",Qt::CaseInsensitive)!=0) { return std::nullopt; }
  const auto decoded=QByteArray::fromBase64Encoding(header.sliced(separator+1).trimmed().toByteArray(),
      QByteArray::AbortOnBase64DecodingErrors);
  if (!decoded) { return std::nullopt; }
  const auto colon=decoded.decoded.indexOf(':');
  if (colon<0) { return std::nullopt; }
  const QByteArrayView supplied(decoded.decoded);
  QStringDecoder fromUtf8(QStringDecoder::Utf8,QStringDecoder::Flag::Stateless);
  const QString username=fromUtf8(supplied.first(colon));
  if (fromUtf8.hasError() || username==QStringLiteral("<internal>") ||
      username.compare(credentials.username,Qt::CaseInsensitive)!=0) { return std::nullopt; }
  const auto password=supplied.sliced(colon+1);
  const auto digest=password.isEmpty() ? QByteArray{} : QCryptographicHash::hash(password,QCryptographicHash::Sha1);
  if (credentials.digest.size()!=digest.size() ||
      (!digest.isEmpty() && CRYPTO_memcmp(credentials.digest.constData(),digest.constData(),digest.size())!=0)) {
    return std::nullopt;
  }
  return username.toStdString();
}

constexpr std::size_t UdpAuthenticationSize=16;
constexpr std::size_t UdpSignatureSize=8;

bool authenticateUdp(const TorrentCredentials& credentials,std::string_view datagram) {
  // Original UDP authentication includes the fixed-width username in the signed bytes.
  if (datagram.size()<16+UdpAuthenticationSize) { return false; }
  const auto unsignedSize=datagram.size()-UdpSignatureSize;
  QCryptographicHash sha(QCryptographicHash::Sha1);
  sha.addData(QByteArrayView(datagram.data(),static_cast<qsizetype>(unsignedSize)));
  sha.addData(credentials.digest);
  const auto signature=sha.result();
  return signature.size()>=qsizetype(UdpSignatureSize)&&
      CRYPTO_memcmp(signature.constData(),datagram.data()+unsignedSize,UdpSignatureSize)==0;
}

std::string webAccessDenied(int status, bool head = false) {
  TrackerWebResponse response{status, {{"Content-Type", "text/plain"}}, "Access Denied\r\n"};
  if (status == 401) { response.headers.emplace("WWW-Authenticate", "Basic realm=\"tracker\""); }
  return detail::trackerWebHttpResponse(response, head).value();
}

struct TlsPolicy {
  std::uint16_t port;
  QByteArray keyStoreDigest;
  bool operator==(const TlsPolicy&) const = default;
};
struct TlsSocket {
  std::uint16_t port;
  QSslConfiguration configuration;
};

std::string trackerKeyStore(const storage::ProfileLease& lease) {
  const auto data=take(state::readStateFile(lease.directoryHandle(),".keystore",2*1024*1024));
  require(data.has_value(),Code::Missing,"Original tracker TLS key store is missing");
  return *data;
}
QByteArray keyStoreDigest(std::string_view bytes) {
  return QCryptographicHash::hash(QByteArrayView(bytes.data(),static_cast<qsizetype>(bytes.size())),QCryptographicHash::Sha256);
}

struct Policy {
  TrackerEndpointReview endpoint;
  bool http=false,nat=false,udp=false;
  std::optional<Transport> primary;
  bool supportsPrimary() const {
    if(!primary){return false;}
    switch(*primary){
      case Transport::Http:return http;
      case Transport::Https:return tls.has_value();
      case Transport::Udp:return udp;
    }
    return false;
  }
  std::uint16_t primaryPort() const {return primary==Transport::Https&&tls?tls->port:endpoint.port;}
  detail::WirePolicy wire;
  std::optional<TorrentCredentials> credentials, webCredentials;
  bool webHttpsOnly = false;
  std::string webRedirect;
  std::optional<TlsPolicy> tls;
  bool operator==(const Policy& p)const{return endpoint.numericBind==p.endpoint.numericBind&&endpoint.port==p.endpoint.port&&http==p.http&&nat==p.nat&&udp==p.udp&&primary==p.primary&&credentials==p.credentials&&webCredentials==p.webCredentials&&webHttpsOnly==p.webHttpsOnly&&webRedirect==p.webRedirect&&tls==p.tls&&wire.interval==p.wire.interval&&wire.minInterval==p.wire.minInterval&&wire.scrapeInterval==p.wire.scrapeInterval&&wire.maxPeers==p.wire.maxPeers&&wire.compact==p.wire.compact&&wire.sendPeerIds==p.wire.sendPeerIds&&wire.keyEnabled==p.wire.keyEnabled&&wire.fullScrape==p.wire.fullScrape;}
};
Policy policy(const storage::ProfileLease& lease,bool active){auto source=config(lease,"biglybt.config");auto d=doc(source?source->document().originalBytes():"de");const auto& root=d.root();Policy out;out.endpoint.numericBind=text(root,"Bind IP for Tracker");const auto port=num(root,"Tracker Port",6969);require(port>=0&&port<=65535,Code::Unsupported,"Unsupported tracker port");out.endpoint.port=static_cast<std::uint16_t>(port);out.http=flag(root,"Tracker Port Enable",false);out.primary=sharingTrackerTransport(text(root,"Sharing Protocol"));out.nat=flag(root,"Tracker NAT Check Enable",true);
  for(const auto key:{"Tracker I2P Enable","Tracker Tor Enable","Tracker Public Enable","Tracker Server Support Experimental Extensions","Tracker Port Force External","Enable.Proxy","Proxy.Data.Enable"}){require(!flag(root,key,false),Code::Unsupported,"Advanced tracker/auth/proxy/overlay setting is unsupported");}
  for(const auto key:{"Tracker Port Backups","Tracker Port SSL Backups","Tracker Banned Clients"}){require(text(root,key).empty(),Code::Unsupported,"Advanced tracker endpoint policy unsupported");}
  out.webRedirect = QString::fromStdString(text(root, "Tracker Server Not Found Redirect")).trimmed().toStdString();
  require(out.webRedirect.size() <= 4096 && detail::validTrackerWebHeaderValue(out.webRedirect),
      Code::InvalidFormat, "Invalid tracker web redirect");
  if (flag(root,"Tracker Password Enable Torrent",false)) {
    out.credentials=torrentCredentials(root);
  }
  if (flag(root, "Tracker Password Enable Web", false)) {
    out.webCredentials = out.credentials ? *out.credentials : torrentCredentials(root);
    out.webHttpsOnly = flag(root, "Tracker Password Web HTTPS Only", false);
  }
  out.udp=flag(root,"Tracker Port UDP Enable",false);
  if(flag(root,"Tracker Port SSL Enable",false)){
    const auto sslPort=num(root,"Tracker Port SSL",7000);
    require(sslPort>=0&&sslPort<=65535,Code::Unsupported,"Unsupported tracker TLS port");
    out.tls=TlsPolicy{static_cast<std::uint16_t>(sslPort),keyStoreDigest(trackerKeyStore(lease))};
  }
  require(flag(root,"Tracker Network Selection Default.Public",true),Code::Unsupported,"Public tracker network disabled");
  out.wire.compact=flag(root,"Tracker Compact Enable",true);out.wire.sendPeerIds=flag(root,"Tracker Send Peer IDs",true);out.wire.keyEnabled=flag(root,"Tracker Key Enable Server",true);out.wire.fullScrape=flag(root,"Tracker Server Full Scrape Enable",true);
  const auto minimum=std::max<std::int64_t>(60,num(root,"Tracker Poll Interval Min",120)),maximum=num(root,"Tracker Poll Interval Max",3600),peers=num(root,"Tracker Max Peers Returned",100),pct=num(root,"Tracker Scrape Retry Percentage",200);
  require(minimum<=3600&&maximum>=minimum&&maximum<=3600&&peers>=0&&peers<=200&&pct>=100&&pct<=1000,Code::Unsupported,"Tracker response limits unsupported");out.wire.interval=static_cast<unsigned>(minimum);out.wire.minInterval=static_cast<unsigned>(minimum);out.wire.scrapeInterval=static_cast<unsigned>(minimum*pct/100);out.wire.maxPeers=static_cast<unsigned>(peers);
  if(active){
    const QHostAddress bind(QString::fromStdString(out.endpoint.numericBind));
    require(out.supportsPrimary() && !out.nat && concreteTrackerAddress(bind), Code::Unsupported,
        "Configure an enabled numeric tracker without NAT probing first");
    require(out.primaryPort()||bind.isLoopback(),Code::Unsupported,"Random tracker port requires explicit loopback review");
    require(text(root,"Tracker IP")==out.endpoint.numericBind,Code::Unsupported,"Saved tracker/share addresses differ");
  }
  return out;
}
struct Incoming {
  std::uint64_t id;
  std::string raw;
  QHostAddress address;
  quint16 udpPort=0;
  bool tls=false;
  quint16 clientPort=0;
};

class UdpTrackerTokens {
  std::array<unsigned char,32> secret_{};

  std::uint64_t connection(const Incoming& request,std::uint64_t minute) const {
    auto input = request.address.toString().toUtf8();
    input.append('\0');
    input.append(static_cast<char>(request.udpPort >> 8));
    input.append(static_cast<char>(request.udpPort));
    for (int shift = 56; shift >= 0; shift -= 8) { input.append(static_cast<char>(minute >> shift)); }
    const auto digest=QMessageAuthenticationCode::hash(
        input,
        QByteArrayView(reinterpret_cast<const char*>(secret_.data()),secret_.size()),QCryptographicHash::Sha256);
    require(digest.size()>=8,Code::Io,"Could not authenticate the UDP tracker source");
    std::uint64_t value=0;
    for (int i=0;i<8;++i) { value=(value<<8)|static_cast<unsigned char>(digest.at(i)); }
    return value;
  }

  static std::uint64_t minute(std::chrono::steady_clock::time_point now) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::minutes>(now.time_since_epoch()).count());
  }
public:
  UdpTrackerTokens() {
    require(RAND_bytes(secret_.data(),secret_.size())==1,Code::Io,"Could not create UDP tracker connection tokens");
  }
  std::uint64_t issue(const Incoming& request,std::chrono::steady_clock::time_point now) const {
    return connection(request,minute(now));
  }
  bool valid(const Incoming& request,std::uint64_t token,std::chrono::steady_clock::time_point now) const {
    const auto window=minute(now);
    return token==connection(request,window)||(window&&token==connection(request,window-1));
  }
};
struct Sent{std::uint64_t id;std::size_t bytes;bool done=false;};
struct Box {
  std::mutex mutex;std::condition_variable ready;bool bound=false,failed=false;std::string error;std::uint16_t port=0,tlsPort=0;
  std::atomic<bool> stopping{false},exited{false};std::atomic<std::uint64_t> connections{0},requestSequence{0};
  std::deque<Incoming> incoming;std::deque<Sent> sent;QPointer<QObject> context;
  QPointer<QUdpSocket> udp;
  std::map<std::uint64_t,QPointer<QTcpSocket>> sockets;std::shared_ptr<const storage::ProfileLease> lease;
};
class TlsTrackerServer final : public QTcpServer {
  QSslConfiguration configuration_;
protected:
  void incomingConnection(qintptr descriptor) override {
    auto socket=std::make_unique<QSslSocket>(this);
    if(!socket->setSocketDescriptor(descriptor)){return;}
    socket->setSslConfiguration(configuration_);
    socket->startServerEncryption();
    addPendingConnection(socket.release());
  }
public:
  void setConfiguration(QSslConfiguration configuration){configuration_=std::move(configuration);}
};

struct Network {
  std::shared_ptr<Box> box=std::make_shared<Box>();std::thread worker;
  std::optional<UdpTrackerTokens> tokens;
  Network(std::shared_ptr<const storage::ProfileLease> lease,TrackerEndpointReview endpoint,bool httpEnabled,bool udpEnabled,
      std::optional<TlsSocket> tls,std::uint64_t epoch,std::stop_token token){
    if (udpEnabled) { tokens.emplace(); }
    box->lease=std::move(lease);const auto shared=box;
    worker=std::thread([shared,endpoint=std::move(endpoint),httpEnabled,udpEnabled,tls=std::move(tls),epoch,token]{struct Exit{std::shared_ptr<Box> box;~Exit(){box->exited=true;}} exit{shared};try{
      QObject context;QTcpServer server;TlsTrackerServer tlsServer;QUdpSocket datagrams;QEventLoop loop;
      {std::lock_guard guard(shared->mutex);shared->context=&context;}
      require(!token.stop_requested()&&!shared->stopping&&shared->lease->sourceRevision()==epoch,Code::Conflict,"Tracker source changed before bind");
      const QHostAddress address(QString::fromStdString(endpoint.numericBind));
      if(httpEnabled){require(server.listen(address,endpoint.port),Code::Io,"Owned HTTP tracker address/port could not bind");}
      if(tls){
        tlsServer.setConfiguration(std::move(tls->configuration));
        require(tlsServer.listen(address,tls->port),Code::Io,"Owned HTTPS tracker address/port could not bind");
      }
      if (udpEnabled) {
        require(datagrams.bind(address,httpEnabled?server.serverPort():endpoint.port,QUdpSocket::DontShareAddress),Code::Io,
            "Owned UDP tracker address/port could not bind");
        {std::lock_guard guard(shared->mutex);shared->udp=&datagrams;}
        QObject::connect(&datagrams,&QUdpSocket::readyRead,&context,[shared,&datagrams] {
          while (!shared->stopping&&datagrams.hasPendingDatagrams()) {
            if (datagrams.pendingDatagramSize()>2048) {
              char discarded;datagrams.readDatagram(&discarded,1);continue;
            }
            const auto packet=datagrams.receiveDatagram(2048);
            const auto sender = packet.senderAddress();
            if (sender.isNull() || packet.senderPort() <= 0 || packet.data().size() < 16) { continue; }
            std::lock_guard guard(shared->mutex);
            if (shared->incoming.size()>=64) { continue; }
            shared->incoming.push_back({++shared->requestSequence,packet.data().toStdString(),sender,
                static_cast<quint16>(packet.senderPort())});
          }
        });
      }
      const auto attach=[&](QTcpServer* listener, bool protectedByTls){
      QObject::connect(listener,&QTcpServer::newConnection,&context,[shared,listener,&context,protectedByTls]{while(listener->hasPendingConnections()){
        auto* socket=listener->nextPendingConnection();if(!socket){continue;}++shared->connections;const auto id=++shared->requestSequence;
        {std::lock_guard guard(shared->mutex);if(shared->sockets.size()>=32||shared->stopping){socket->abort();socket->deleteLater();continue;}shared->sockets.emplace(id,socket);}
        auto wire=std::make_shared<QByteArray>();auto queued=std::make_shared<bool>(false);auto sent=std::make_shared<std::size_t>(0);
        QObject::connect(socket,&QTcpSocket::readyRead,&context,[shared,socket,id,wire,queued,protectedByTls]{if(shared->stopping||*queued){socket->abort();return;}*wire+=socket->readAll();if(wire->size()>8192){socket->abort();return;}if(!wire->contains("\r\n\r\n")){return;}*queued=true;Incoming request{id, wire->toStdString(), socket->peerAddress(), 0, protectedByTls, socket->peerPort()};bool full=false;{std::lock_guard guard(shared->mutex);full=shared->incoming.size()>=32;if(!full){shared->incoming.push_back(std::move(request));}}if(full){socket->abort();}});
        QObject::connect(socket,&QTcpSocket::bytesWritten,&context,[shared,id,sent](qint64 count){if(count<=0){return;}*sent+=static_cast<std::size_t>(count);std::lock_guard guard(shared->mutex);shared->sent.push_back({id,static_cast<std::size_t>(count),false});});
        QObject::connect(socket,&QTcpSocket::disconnected,&context,[shared,id,socket]{std::lock_guard guard(shared->mutex);shared->sockets.erase(id);shared->sent.push_back({id,0,true});socket->deleteLater();});
        QTimer::singleShot(10000,socket,[socket]{socket->abort();});
      }});
      };
      if(httpEnabled){attach(&server,false);}
      if(tls){attach(&tlsServer,true);}
      QTimer stop;QObject::connect(&stop,&QTimer::timeout,&context,[shared,&loop]{if(shared->stopping){loop.quit();}});stop.start(10);
      {std::lock_guard guard(shared->mutex);shared->port=httpEnabled?server.serverPort():(udpEnabled?datagrams.localPort():0);
        if(tls){shared->tlsPort=tlsServer.serverPort();}shared->bound=true;shared->ready.notify_one();}
      loop.exec();shared->stopping=true;datagrams.close();
      for(auto* listener:{&server,static_cast<QTcpServer*>(&tlsServer)}){
        listener->close();QObject::disconnect(listener,nullptr,&context,nullptr);
        const auto children=listener->findChildren<QTcpSocket*>();
        for(auto* socket:children){QObject::disconnect(socket,nullptr,&context,nullptr);socket->abort();delete socket;}
      }
      {std::lock_guard guard(shared->mutex);shared->context.clear();shared->udp.clear();shared->sockets.clear();}
    }catch(const Failure& e){std::lock_guard guard(shared->mutex);shared->error=e.error.message;shared->failed=true;shared->ready.notify_one();}catch(...){std::lock_guard guard(shared->mutex);shared->error="Owned tracker socket worker failed";shared->failed=true;shared->ready.notify_one();}});
    std::unique_lock guard(box->mutex);if(!box->ready.wait_for(guard,std::chrono::seconds(5),[&]{return box->bound||box->failed;})){box->stopping=true;guard.unlock();worker.join();throw Failure{{Code::Io,"Owned tracker bind timed out"}};}if(box->failed){const auto error=box->error;guard.unlock();worker.join();throw Failure{{Code::Io,error}};}
  }
  ~Network(){close();}
  void close(){box->stopping=true;if(worker.joinable()){worker.join();}box->lease.reset();}
  void reply(std::uint64_t id,std::string bytes,std::uint64_t epoch){std::lock_guard guard(box->mutex);auto* context=box->context.data();if(!context){return;}const auto shared=box;QMetaObject::invokeMethod(context,[shared,id,bytes=std::move(bytes),epoch]{const auto found=shared->sockets.find(id);if(found==shared->sockets.end()||!found->second){return;}auto* socket=found->second.data();if(shared->stopping||!shared->lease||shared->lease->sourceRevision()!=epoch){socket->abort();return;}if(socket->write(bytes.data(),static_cast<qint64>(bytes.size()))<0){socket->abort();return;}socket->disconnectFromHost();},Qt::QueuedConnection);}
  void replyUdp(const Incoming& request,std::string bytes,std::uint64_t epoch) {
    std::lock_guard guard(box->mutex);
    auto* context=box->context.data();
    if (!context) { return; }
    const auto shared=box;
    QMetaObject::invokeMethod(context,[shared,id=request.id,address=request.address,port=request.udpPort,
        bytes=std::move(bytes),epoch] {
      qint64 count=0;
      if (shared->udp&&!shared->stopping&&shared->lease->sourceRevision()==epoch) {
        count=shared->udp->writeDatagram(bytes.data(),static_cast<qint64>(bytes.size()),address,port);
      }
      std::lock_guard guard(shared->mutex);
      shared->sent.push_back({id,count>0?static_cast<std::size_t>(count):0,true});
    },Qt::QueuedConnection);
  }
};
struct LibraryHostSource { state::StateStamp inventory, stateFile; bool decentralized; };
struct Witness {
  fs::path file;
  std::string bytes;
  std::optional<sharing::SavedShareHandle> share;
  std::optional<LibraryHostSource> library{};
};
std::string metadata(const storage::ProfileLease& lease,const fs::path& profilePath,const fs::path& file,const core::TorrentHash& expected){
  require(file.is_absolute()&&file.lexically_normal()==file&&!platform::pathToUtf8(file.lexically_relative(profilePath)).starts_with("..")&&!file.lexically_relative(profilePath).empty(),Code::UnsafePath,"Tracker metadata must be inside the actual owned profile");const auto directory=take(state::openStatePathDirectory(file.parent_path()));
  auto value=take(state::readStateFile(directory.get(),platform::pathToUtf8(file.filename()),4*1024*1024));require(value.has_value(),Code::Missing,"Tracker metadata cache missing");auto parsed=doc(*value);const auto* info=parsed.find("info");require(info&&info->type==Node::Type::Dictionary&&!info->find("meta version")&&!info->find("file tree")&&info->find("pieces")&&info->find("pieces")->type==Node::Type::Bytes,Code::Unsupported,"Tracker hosts purev1 metainfo only");const auto encoded=raw(parsed,*info);const auto digest=QCryptographicHash::hash(QByteArray::fromStdString(encoded),QCryptographicHash::Sha1);require(std::string_view(digest.constData(),20)==hashBytes(expected),Code::Conflict,"Tracker raw-info hash differs from actual saved identity");const auto checked=take(storage::inspectTorrentIntake(file));require(checked.hash()==expected,Code::Conflict,"Validated tracker layout differs from actual raw-info identity");(void)lease;return *value;
}

// Nonpassive rows belong to the saved download. The owned active state also
// supplies the metainfo if a tag moved the independent .torrent file.
std::optional<Witness> libraryHostWitness(const storage::ProfileLease& lease, const core::TorrentHash& hash,
    const LibraryHostSource* previous = nullptr) {
  auto access = take(lease.sourceAccess());
  noSaving(lease, "downloads.config");
  const auto inventoryStamp = take(state::stateStampAt(lease.directoryHandle(), "downloads.config"));
  const auto active = take(state::openDirectoryAt(lease.directoryHandle(), "active"));
  require(take(state::stateStamp(active.get())).owned, Code::UnsafePath, "Tracker library state directory is not owned");
  const auto filename = hash.hex() + ".dat";
  require(!take(state::stateStampAt(active.get(), filename + ".saving")), Code::Conflict, "Resolve tracker library state recovery first");
  const auto stateStamp = take(state::stateStampAt(active.get(), filename));
  require(inventoryStamp && stateStamp, Code::Missing, "Saved tracker library state is missing");
  if (previous && state::sameStateSnapshot(previous->inventory, *inventoryStamp)
      && state::sameStateSnapshot(previous->stateFile, *stateStamp)) { return std::nullopt; }
  const auto inventory = take(storage::ConfigFile::load(lease, "downloads.config", storage::compatibleConfigLimits()));
  require(inventory.recoverySource() == storage::RecoverySource::Primary, Code::Conflict, "Resolve tracker library recovery first");
  const auto library = core::readLibrary(inventory.document());
  require(library && std::ranges::count_if(library->downloads, [&](const auto& item) { return item.hash == hash; }) == 1,
      Code::Conflict, "The host does not identify one saved download");
  auto bytes = take(state::readStateFile(active.get(), filename, storage::compatibleConfigLimits().inputBytes));
  require(bytes.has_value(), Code::Missing, "Saved tracker library state is missing");
  const auto decoded = storage::EncodedDocument::parse(std::move(*bytes), storage::compatibleConfigLimits());
  require(decoded.has_value(), Code::InvalidFormat, "Cannot read the saved tracker library state");
  const auto& document = decoded->document();
  const auto identity = take(storage::digestOriginalTorrentIdentity(document));
  require(identity.full.v1 && !identity.full.v2, Code::Unsupported, "Tracker hosts pure v1 metainfo only");
  take(storage::validateOriginalTorrentKey(identity, hash));
  const auto* attributes = document.find("attributes");
  const auto* networks = attributes ? attributes->find("networks") : nullptr;
  require(networks && networks->type == Node::Type::List && networks->children.size() == 1
      && networks->children.front().type == Node::Type::Bytes && networks->children.front().bytes == "Public",
      Code::Unsupported, "Hosting requires an explicitly Public saved torrent");
  const auto* announce = document.find("announce");
  const bool decentralized = !announce || announce->type != Node::Type::Bytes
      || QString::fromUtf8(announce->bytes.data(), announce->bytes.size()).startsWith(
          QStringLiteral("dht:"), Qt::CaseInsensitive);
  return Witness{{}, std::string(take(storage::originalTorrentInfoSubject(document))), {},
      LibraryHostSource{*inventoryStamp, *stateStamp, decentralized}};
}
std::string rowChange(const core::Document& source,std::size_t selected,std::optional<std::string> replacement){const auto* rows=source.find("torrents");require(!rows||rows->type==Node::Type::List,Code::InvalidFormat,"Malformed saved tracker rows");std::string out="l";if(rows){for(std::size_t i=0;i<rows->children.size();++i){if(i==selected){if(replacement){out+=*replacement;}}else{out+=raw(source,rows->children[i]);}}}if(replacement&&(!rows||selected==rows->children.size())){out+=*replacement;}return out+'e';}
std::string statsEncoded(const Node* old,const core::Document& source,const TrackerRuntimeStats& s){auto value=doc(old?raw(source,*old):"de");for(const auto& [key,n]:std::initializer_list<std::pair<const char*,std::int64_t>>{{"completed",s.completed},{"announces",s.announces},{"scrapes",s.scrapes},{"uploaded",s.uploaded},{"downloaded",s.downloaded},{"bytesin",s.bytesIn},{"bytesout",s.bytesOut}}){put(value,key,integer(n));}return value.serialize();}
std::int64_t wall(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
bool startedLibraryHost(const core::SavedHostingRecord& row) {
  return row.status == 2 && row.passive == false && row.persistent == true && !row.duplicateIdentity
      && row.hash && row.hash->size() == 20;
}
} // namespace
struct OwnedTrackerEndpoint::Impl {
  std::shared_ptr<const storage::ProfileLease> lease;fs::path profile;std::uint64_t session=0;std::thread::id worker;std::weak_ptr<Box> network;
  Policy expected;TrackerEndpointDescription description;std::atomic<bool> active{false};
};
OwnedTrackerEndpoint::OwnedTrackerEndpoint(std::shared_ptr<Impl> value)noexcept:impl_(std::move(value)){}
OwnedTrackerEndpoint::OwnedTrackerEndpoint(OwnedTrackerEndpoint&&)noexcept=default;OwnedTrackerEndpoint& OwnedTrackerEndpoint::operator=(OwnedTrackerEndpoint&&)noexcept=default;OwnedTrackerEndpoint::~OwnedTrackerEndpoint()=default;
const TrackerEndpointDescription& OwnedTrackerEndpoint::description()const noexcept{return impl_->description;}
std::expected<std::uint64_t,Error> OwnedTrackerEndpoint::current(const storage::ProfileLease& lease,std::uint64_t session)const{
  const bool lineage=impl_&&impl_->worker==std::this_thread::get_id()&&impl_->lease&&session==impl_->session&&lease.sharesOwnership(*impl_->lease);
  try{const auto network=impl_?impl_->network.lock():nullptr;require(lineage&&impl_->active&&network&&!network->stopping&&!network->exited&&profile(lease,impl_->profile),Code::Conflict,"Owned tracker endpoint is no longer current");auto gate=take(lease.sourceAccess());require(gate.observationsAllowed()&&policy(lease,true)==impl_->expected,Code::Conflict,"Owned tracker endpoint settings changed");return gate.revision();}
  catch(const Failure& e){if(lineage){impl_->active=false;if(const auto network=impl_->network.lock()){network->stopping=true;}}return std::unexpected(e.error);}
  catch(...){if(lineage){impl_->active=false;if(const auto network=impl_->network.lock()){network->stopping=true;}}return std::unexpected(Error{Code::Io,"Cannot validate owned tracker endpoint"});}
}
std::expected<OwnedTrackerEndpoint,Error> OwnedTrackerEndpoint::retainedCopy(const storage::ProfileLease& lease,std::uint64_t session)const{auto valid=current(lease,session);if(!valid){return std::unexpected(valid.error());}return OwnedTrackerEndpoint(impl_);}
struct EmbeddedTrackerService::Impl {
  std::shared_ptr<const storage::ProfileLease> lease;fs::path path;std::uint64_t session=0,generation=1,endpointGeneration=0;std::thread::id worker=std::this_thread::get_id();TrackerServiceMode mode;
  bool closed=false,needsReview=false,saveEntered=false,saveCompleted=false;std::string failure,trackerBytes;std::optional<core::SavedHosting> saved;std::optional<storage::RecoverySource> sourceKind;
  std::unique_ptr<Network> network;std::shared_ptr<OwnedTrackerEndpoint::Impl> endpoint;
  std::map<std::string,Witness> witnesses;
  std::map<std::string,Witness> publishedAnnounces;
  std::map<std::string,detail::WireTorrent> torrents;std::map<std::uint64_t,std::string> accounting;std::uint64_t completedRequests=0,retiredConnections=0;
  std::map<TrackerWebPageGeneratorId, TrackerWebPageGenerator> webGenerators;
  TrackerWebPageGeneratorId lastWebGenerator = 0;
  bool generatingWebPage = false;

  std::string webPage(const TrackerWebRequest& request, const Policy& expected) {
    generatingWebPage = true;
    const auto leave = qScopeGuard([&] { generatingWebPage = false; });
    try {
      for (const auto& [id, generator] : webGenerators) {
        (void)id;
        auto page = generator(request);
        if (!page) { continue; }
        if (auto response = detail::trackerWebHttpResponse(*page, request.head)) { return std::move(*response); }
        return detail::trackerWebHttpResponse({500, {}, {}}, request.head).value();
      }
    } catch (...) {
      return detail::trackerWebHttpResponse({500, {}, {}}, request.head).value();
    }
    if (expected.webRedirect.empty()) { return detail::trackerWebHttpResponse({404, {}, {}}, request.head).value(); }
    return detail::trackerWebHttpResponse({301, {{"Location", expected.webRedirect}}, {}}, request.head).value();
  }

  void guard(const storage::ProfileLease& caller,std::uint64_t current,bool effects=false){require(worker==std::this_thread::get_id(),Code::Conflict,"Tracker operation requires its owning worker");require(!generatingWebPage,Code::Conflict,"Tracker operation cannot run inside a web generator");saveEntered=false;saveCompleted=false;require(!closed&&lease&&current==session&&caller.sharesOwnership(*lease)&&profile(caller,path),Code::Conflict,"Tracker worker/profile/session changed");require(!effects||mode==TrackerServiceMode::Normal,Code::Unsupported,"Preview cannot activate or mutate tracker");require(!effects||!needsReview,Code::Conflict,"Tracker requires explicit saved-profile recovery/review");}
  void saveFile(const storage::ProfileLease& caller,const char* name,std::optional<storage::ConfigFile>& value,core::Document after){require(profile(caller,path),Code::Conflict,"Actual tracker lock/profile changed before save");saveEntered=true;save(caller,name,value,std::move(after));saveEntered=false;saveCompleted=true;}
  Error effectFailure(Error error){if(worker!=std::this_thread::get_id()){return error;}if(saveEntered||saveCompleted){needsReview=true;failure=saveEntered?"Tracker save may have committed; inspect saved-profile recovery before retry":"Tracker settings/record saved; later action failed and needs review";failure+=". "+error.message;retire();error={Code::Io,failure};}return error;}
  void consume(const std::shared_ptr<Box>& box){std::deque<Sent> sent;{std::lock_guard guard(box->mutex);sent.swap(box->sent);}for(const auto& done:sent){const auto h=accounting.find(done.id);if(h!=accounting.end()&&torrents.contains(h->second)){auto& total=torrents.at(h->second).stats.bytesOut;require(done.bytes<=static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()-total),Code::Unsupported,"Tracker byte counter exhausted");total+=static_cast<std::int64_t>(done.bytes);}if(done.done){accounting.erase(done.id);}}}
  void retire(){if(endpoint){endpoint->active=false;}if(network){network->close();try{consume(network->box);}catch(const Failure& e){needsReview=true;failure=e.error.message;}retiredConnections+=network->box->connections;network.reset();}if(endpoint){endpoint->lease.reset();}for(auto& [h,t]:torrents){(void)h;t.serving=false;t.peers.clear();t.stats.seeds=t.stats.leechers=0;}accounting.clear();publishedAnnounces.clear();}
  void reload(){auto view=take(storage::readSavedHostingView(*lease));const std::string next=view.snapshot?view.snapshot->source->originalBytes():std::string{};if(next!=trackerBytes){if(network){retire();needsReview=true;failure="Saved tracker records changed; listener withdrawn";}require(generation<std::numeric_limits<std::uint64_t>::max(),Code::Conflict,"Tracker generations exhausted");++generation;trackerBytes=next;}saved=std::move(view.snapshot);sourceKind=view.recoverySource;}
  const core::SavedHostingRecord& selected(TrackerRowKey key){require(key.generation==generation&&saved&&key.sourceIndex<saved->records.size(),Code::Conflict,"Saved tracker selection is stale");const auto& row=saved->records[key.sourceIndex];require(row.sourceIndex==key.sourceIndex&&row.hash&&row.hash->size()==20&&!row.duplicateIdentity&&row.persistent.value_or(false)&&row.status&&*row.status>=0&&*row.status<=3,Code::Unsupported,"Malformed or unsupported tracker record");return row;}
  Witness authenticate(const core::SavedHostingRecord& row) {
    const auto& key = *row.hash;
    const auto hash = core::TorrentHash::parse(key);
    require(hash.has_value(), Code::InvalidFormat, "Invalid tracker hash");
    if (row.passive == false) { return *libraryHostWitness(*lease, *hash); }
    const auto existing = witnesses.find(key);
    if (existing != witnesses.end()) {
      const auto& witness = existing->second;
      if (witness.share) { take(witness.share->current(*lease, session)); }
      require(metadata(*lease, path, witness.file, *hash) == witness.bytes, Code::Conflict, "Owned tracker metadata changed");
      return {witness.file, witness.bytes, std::nullopt};
    }
    require(row.passive == true && row.torrentFile.has_value(), Code::Missing, "Actual owned tracker metainfo is unavailable");
    const auto& name = row.torrentFile->bytes;
    const auto file = platform::pathFromUtf8(QString::fromLatin1(name.data(), static_cast<qsizetype>(name.size())).toUtf8().toStdString());
    return {file, metadata(*lease, path, file, *hash), std::nullopt};
  }

  void activateLibraryHost(const core::SavedHostingRecord& row) {
    auto witness = authenticate(row);
    const auto& hash = *row.hash;
    auto [torrent, inserted] = torrents.try_emplace(hash);
    if (inserted && row.stats) {
      const auto& stats = *row.stats;
      torrent->second.stats = {stats.completed.value_or(0), stats.announces.value_or(0), stats.scrapes.value_or(0),
          stats.uploaded.value_or(0), stats.downloaded.value_or(0), stats.bytesIn.value_or(0), stats.bytesOut.value_or(0), 0, 0};
    }
    witnesses.insert_or_assign(hash, std::move(witness));
    torrent->second.serving = true;
  }
  void writeRow(std::size_t index,std::optional<std::string> row,std::stop_token stop={},std::uint64_t epoch=0){auto gate=take(lease->sourceAccess());require(!epoch||gate.revision()==epoch,Code::Conflict,"Tracker source changed before row save");auto before=config(*lease,"tracker.config");auto document=doc(before?before->document().originalBytes():"de");require((before?before->document().originalBytes():std::string{})==trackerBytes,Code::Conflict,"Tracker records changed before save");put(document,"torrents",rowChange(document,index,std::move(row)));stopped(stop);saveFile(*lease,"tracker.config",before,std::move(document));trackerBytes=before->document().originalBytes();saved=take(core::readSavedHosting(before->document()).transform_error([](auto){return Error{Code::InvalidFormat,"Cannot project saved tracker afterimage"};}));sourceKind=storage::RecoverySource::Primary;++generation;}
  void stopRow(const core::SavedHostingRecord& row, std::stop_token stop) {
    const auto runtime = torrents.find(*row.hash);
    if (runtime != torrents.end()) {
      runtime->second.serving = false;
      runtime->second.peers.clear();
      runtime->second.stats.seeds = runtime->second.stats.leechers = 0;
    }
    stopped(stop);
    auto value = doc(raw(*saved->source,saved->source->find("torrents")->children[row.sourceIndex]));
    put(value,"status","i1e");
    if (runtime != torrents.end()) { put(value,"stats",statsEncoded(value.find("stats"),value,runtime->second.stats)); }
    writeRow(row.sourceIndex, value.serialize(), stop);
  }
  void checkpoint(){if(needsReview||!saved){return;}auto gate=take(lease->sourceAccess());auto before=config(*lease,"tracker.config");require(before&&before->document().originalBytes()==trackerBytes,Code::Conflict,"Tracker checkpoint source changed");auto document=doc(trackerBytes);const auto* list=document.find("torrents");if(!list){return;}std::string rows="l";bool changed=false;for(const auto& record:list->children){auto value=doc(raw(document,record));const auto* hash=value.find("hash");const auto found=hash&&hash->type==Node::Type::Bytes?torrents.find(std::string(hash->bytes)):torrents.end();if(found!=torrents.end()){const auto after=statsEncoded(value.find("stats"),value,found->second.stats);const auto previous=value.find("stats");if(!previous||raw(value,*previous)!=after){put(value,"stats",after);changed=true;}}rows+=value.serialize();}rows+='e';if(!changed){return;}put(document,"torrents",rows);saveFile(*lease,"tracker.config",before,std::move(document));trackerBytes=before->document().originalBytes();saved=take(core::readSavedHosting(before->document()).transform_error([](auto){return Error{Code::InvalidFormat,"Cannot project tracker checkpoint"};}));sourceKind=storage::RecoverySource::Primary;++generation;}
  TrackerCatalog view() {
    TrackerCatalog out;
    out.generation = generation;
    out.saved = saved;
    out.sourceKind = sourceKind;
    out.needsReview = needsReview;
    out.failure = failure;
    try {
      const auto savedPolicy = policy(*lease, false);
      const TrackerEndpointReview configured{savedPolicy.endpoint.numericBind, savedPolicy.primaryPort()};
      const QHostAddress address(QString::fromStdString(configured.numericBind));
      if (concreteTrackerAddress(address) && (configured.port || address.isLoopback())) {
        out.configuredEndpoint = configured;
      }
    } catch (...) { out.configuredEndpoint.reset(); }

    out.listener.running = network && endpoint && endpoint->active;
    out.listener.joined = !network;
    out.listener.completedRequests = completedRequests;
    out.listener.acceptedConnections = retiredConnections;
    if (network) { out.listener.acceptedConnections += network->box->connections; }
    if (out.listener.running) { out.listener.endpoint = endpoint->description; }
    if (!saved) { return out; }

    for (const auto& row : saved->records) {
      TrackerRuntimeRow runtime;
      runtime.key = {generation, row.sourceIndex};
      runtime.reason = "Saved record requires current owned metainfo";
      if (mode == TrackerServiceMode::Preview) {
        runtime.reason = "Read-only preview: saved record only; no metadata path inspection";
      } else if (sourceKind != storage::RecoverySource::Primary) {
        runtime.reason = "Resolve tracker source recovery first";
      } else if (row.status == 3) {
        runtime.published = row.hash && row.hash->size() == 20 && !row.duplicateIdentity
            && row.persistent == true && row.passive == false;
        runtime.reason = runtime.published ? "Waiting for a remote tracker scrape" : "Invalid saved Publish record";
      } else if (row.hash && row.hash->size() == 20 && !row.duplicateIdentity && row.persistent.value_or(false)) {
        try {
          static_cast<void>(authenticate(row));
          runtime.eligible = true;
          runtime.reason.clear();
        } catch (const Failure& error) {
          runtime.reason = error.error.message;
        }
        const auto torrent = torrents.find(*row.hash);
        runtime.registered = torrent != torrents.end();
        runtime.serving = runtime.registered && torrent->second.serving && out.listener.running;
        if (runtime.registered) { runtime.runtime = torrent->second.stats; }
      }
      out.rows.push_back(std::move(runtime));
    }
    return out;
  }
};
EmbeddedTrackerService::EmbeddedTrackerService(std::unique_ptr<Impl> value)noexcept:impl_(std::move(value)){}
EmbeddedTrackerService::~EmbeddedTrackerService(){(void)close();}
std::expected<std::unique_ptr<EmbeddedTrackerService>,Error> EmbeddedTrackerService::open(const storage::ProfileLease& lease,fs::path path,std::uint64_t session,TrackerServiceMode mode){try{require(session&&profile(lease,path),Code::UnsafePath,"Tracker requires actual canonical held profile/session");auto impl=std::make_unique<Impl>();impl->lease=take(lease.retain());impl->path=std::move(path);impl->session=session;impl->mode=mode;impl->reload();return std::unique_ptr<EmbeddedTrackerService>(new EmbeddedTrackerService(std::move(impl)));}catch(const Failure& e){return std::unexpected(e.error);}catch(...){return std::unexpected(Error{Code::Io,"Cannot open owned tracker source"});}}
std::expected<TrackerCatalog,Error> EmbeddedTrackerService::catalog(const storage::ProfileLease& lease,std::uint64_t session){try{impl_->guard(lease,session);impl_->reload();return impl_->view();}catch(const Failure& e){return std::unexpected(e.error);}catch(...){return std::unexpected(Error{Code::Io,"Cannot read tracker catalog"});}}
std::expected<TrackerCatalog,Error> EmbeddedTrackerService::configure(const storage::ProfileLease& lease,std::uint64_t session,TrackerEndpointReview review,std::stop_token stop){try{impl_->guard(lease,session,true);stopped(stop);require(!impl_->network,Code::Busy,"Stop owned tracker before reconfiguration");QHostAddress address(QString::fromStdString(review.numericBind));require(concreteTrackerAddress(address)&&address.toString().toStdString()==review.numericBind&&(review.port||address.isLoopback()),Code::Unsupported,"Review one concrete numeric tracker endpoint");{auto gate=take(lease.sourceAccess());auto before=config(lease,"biglybt.config");auto document=doc(before?before->document().originalBytes():"de");for(const auto& [key,value]:std::initializer_list<std::pair<const char*,std::string>>{{"Bind IP for Tracker",b(review.numericBind)},{"Tracker IP",b(review.numericBind)},{"Tracker Port",integer(review.port)},{"Tracker Port Enable","i0e"},{"Tracker NAT Check Enable","i0e"},{"Sharing Protocol",b("HTTP")}}){put(document,key,value);}stopped(stop);impl_->saveFile(lease,"biglybt.config",before,std::move(document));impl_->needsReview=false;impl_->failure.clear();}impl_->reload();return impl_->view();}catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->needsReview=true;impl_->failure="Tracker configure save may require review";impl_->retire();return std::unexpected(Error{Code::Io,impl_->failure});}}
std::expected<OwnedTrackerEndpoint,Error> EmbeddedTrackerService::startListener(const storage::ProfileLease& lease,std::uint64_t session,std::stop_token stop){try{impl_->guard(lease,session,true);stopped(stop);require(!impl_->network&&!impl_->needsReview,Code::Busy,"Owned tracker is running or needs review");
    // The socket worker binds from this snapshot and does not acquire the gate.
    auto gate = take(lease.sourceAccess(false, stop));
    stopped(stop);
    impl_->reload();auto before=config(lease,"biglybt.config");auto document=doc(before?before->document().originalBytes():"de");require(!flag(document.root(),"Tracker NAT Check Enable",true),Code::Unsupported,"Explicitly configure sharing without NAT probing");
    const auto oldBytes=before?before->document().originalBytes():std::string{};
    auto requested=policy(lease,false);
    if(requested.primary==Transport::Http){requested.http=true;put(document,"Tracker Port Enable","i1e");}
    require(requested.supportsPrimary(),Code::Unsupported,"Enable the saved sharing tracker protocol first");
    const QHostAddress address(QString::fromStdString(requested.endpoint.numericBind));
    require(concreteTrackerAddress(address) && text(document.root(),"Tracker IP")==requested.endpoint.numericBind,Code::Unsupported,"Configure one numeric owned tracker endpoint first");
    require((!requested.http&&!requested.udp)||requested.endpoint.port||address.isLoopback(),
        Code::Unsupported,"Random HTTP or UDP port requires explicit loopback review");
    const auto epoch=lease.sourceRevision();
    std::optional<TlsSocket> tls;
    if(requested.tls){
      require(requested.tls->port||address.isLoopback(),Code::Unsupported,"Random HTTPS port requires explicit loopback review");
      const auto bytes=trackerKeyStore(lease);
      require(keyStoreDigest(bytes)==requested.tls->keyStoreDigest,Code::Conflict,"Tracker TLS identity changed before bind");
      tls.emplace(TlsSocket{requested.tls->port,take(detail::loadTrackerTlsIdentity(bytes))});
    }
    impl_->network=std::make_unique<Network>(take(lease.retain()),requested.endpoint,requested.http,requested.udp,std::move(tls),epoch,stop);
    stopped(stop);auto fresh=config(lease,"biglybt.config");require((fresh?fresh->document().originalBytes():std::string{})==oldBytes,Code::Conflict,"Tracker source changed while binding");if(requested.http||requested.udp){put(document,"Tracker Port",integer(impl_->network->box->port));}
    if(requested.tls){
      require(keyStoreDigest(trackerKeyStore(lease))==requested.tls->keyStoreDigest,Code::Conflict,"Tracker TLS identity changed while binding");
      put(document,"Tracker Port SSL",integer(impl_->network->box->tlsPort));
    }
    impl_->saveFile(lease,"biglybt.config",fresh,std::move(document));auto endpoint=std::make_shared<OwnedTrackerEndpoint::Impl>();endpoint->lease=take(lease.retain());endpoint->profile=impl_->path;endpoint->session=session;endpoint->worker=std::this_thread::get_id();endpoint->network=impl_->network->box;endpoint->expected=policy(lease,true);
    if(requested.tls){require(endpoint->expected.tls&&endpoint->expected.tls->keyStoreDigest==requested.tls->keyStoreDigest,
        Code::Conflict,"Tracker TLS identity changed before acceptance");}
    auto& description=endpoint->description;
    description.bindAddress=requested.endpoint.numericBind;
    description.generation=++impl_->endpointGeneration;
    const auto plainPort=impl_->network->box->port;
    const auto tlsPort=impl_->network->box->tlsPort;
    if(requested.http){description.httpAnnounceUrl=trackerAnnounce(Transport::Http,description.bindAddress,plainPort);}
    if(requested.udp){description.udpAnnounceUrl=trackerAnnounce(Transport::Udp,description.bindAddress,plainPort,requested.credentials.has_value());}
    if(requested.tls){description.httpsAnnounceUrl=trackerAnnounce(Transport::Https,description.bindAddress,tlsPort);}
    switch(*requested.primary){
      case Transport::Http:description.announceUrl=description.httpAnnounceUrl;break;
      case Transport::Https:description.announceUrl=description.httpsAnnounceUrl;break;
      case Transport::Udp:description.announceUrl=description.udpAnnounceUrl;break;
    }
    description.port=*requested.primary==Transport::Https?tlsPort:plainPort;
    endpoint->active=true;impl_->endpoint=endpoint;
    if (impl_->saved && impl_->sourceKind == storage::RecoverySource::Primary) {
      for (const auto& row : impl_->saved->records) {
        if (!startedLibraryHost(row)) { continue; }
        if (impl_->witnesses.size() >= 128 && !impl_->witnesses.contains(*row.hash)) { continue; }
        try { impl_->activateLibraryHost(row); } catch (const Failure&) { /* Catalog shows the row's refusal. */ }
      }
    }
    return OwnedTrackerEndpoint(std::move(endpoint));
  }catch(const Failure& e){if(impl_->worker==std::this_thread::get_id()){impl_->retire();}return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->retire();impl_->needsReview=true;impl_->failure="Tracker start/settings publication needs review";return std::unexpected(Error{Code::Io,impl_->failure});}}

std::expected<void, Error> EmbeddedTrackerService::resumeSavedLibraryHosts(const storage::ProfileLease& lease,
    std::uint64_t session, std::stop_token stop) try {
  impl_->guard(lease, session, true);
  stopped(stop);
  impl_->reload();
  if (impl_->network || !impl_->saved || impl_->sourceKind != storage::RecoverySource::Primary
      || std::ranges::none_of(impl_->saved->records, startedLibraryHost)) { return {}; }
  const auto settings = policy(lease, false);
  if (!settings.supportsPrimary() || settings.nat) { return {}; }
  for (const auto& row : impl_->saved->records) {
    if (!startedLibraryHost(row)) { continue; }
    try { static_cast<void>(impl_->authenticate(row)); } catch (const Failure&) { continue; }
    take(startListener(lease, session, stop));
    break;
  }
  return {};
} catch (const Failure& failure) {
  return std::unexpected(failure.error);
} catch (...) {
  return std::unexpected(Error{Code::Io, "Cannot resume saved tracker hosts"});
}

std::expected<OwnedTrackerEndpoint,Error> EmbeddedTrackerService::endpoint(const storage::ProfileLease& lease,std::uint64_t session){try{impl_->guard(lease,session);require(impl_->network&&impl_->endpoint,Code::Conflict,"No accepted owned tracker endpoint");OwnedTrackerEndpoint value(impl_->endpoint);take(value.current(lease,session));return value;}catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}}
std::expected<TrackerCatalog,Error> EmbeddedTrackerService::stopListener(const storage::ProfileLease& lease,std::uint64_t session,std::stop_token stop){try{impl_->guard(lease,session,true);stopped(stop);impl_->retire();impl_->checkpoint();{auto gate=take(lease.sourceAccess());auto before=config(lease,"biglybt.config");auto document=doc(before?before->document().originalBytes():"de");if(sharingTrackerTransport(text(document.root(),"Sharing Protocol"))==Transport::Http){
      put(document,"Tracker Port Enable","i0e");impl_->saveFile(lease,"biglybt.config",before,std::move(document));
    }}return impl_->view();}catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->needsReview=true;impl_->failure="Tracker stopped; settings checkpoint needs review";impl_->retire();return std::unexpected(Error{Code::Io,impl_->failure});}}

std::expected<void, Error> EmbeddedTrackerService::acceptArchiveTrackerChange(const storage::ProfileLease& lease,
    std::uint64_t session, const core::TorrentHash& hash, const storage::ArchiveTrackerChange& change,
    std::stop_token stop) try {
  impl_->guard(lease, session, true);
  stopped(stop);
  const auto key = hashBytes(hash);
  std::size_t rowIndex;
  {
    auto gate = take(lease.sourceAccess());
    noSaving(lease, "tracker.config");
    auto current = take(storage::readSavedHostingView(lease));
    require(current.snapshot && current.recoverySource == storage::RecoverySource::Primary
        && current.snapshot->source->originalBytes() == change.after && !current.snapshot->records.empty()
        && (impl_->trackerBytes == change.before || impl_->trackerBytes == change.after),
        Code::Conflict, "Archive tracker records changed before acceptance");
    const auto& records = current.snapshot->records;
    const auto unchanged = change.before == change.after;
    const auto selected = unchanged ? std::ranges::find_if(records, [&](const auto& row) { return row.hash == key; })
                                    : std::prev(records.end());
    require(selected != records.end() && selected->hash == key && selected->persistent == true
        && selected->passive == false && !selected->duplicateIdentity && (selected->status == 3
            || (!unchanged && selected->status == 2)), Code::Conflict, "The archive tracker receipt does not match the saved row");
    rowIndex = selected->sourceIndex;
    if (unchanged) {
      require(change.addAnnounceAfterPublish, Code::Conflict, "The existing Publish row needs a restored Host action");
    } else {
      auto before = doc(change.before.empty() ? "de" : change.before);
      const auto* output = current.snapshot->source->find("torrents");
      require(output && rowIndex + 1 == output->children.size(), Code::Conflict, "The archive tracker row is out of order");
      put(before, "torrents", rowChange(before, rowIndex, raw(*current.snapshot->source, output->children.back())));
      require(before.serialize() == change.after, Code::Conflict, "Archive tracker receipt does not preserve the previous records");
    }
    if (impl_->trackerBytes != change.after) {
      require(impl_->generation < std::numeric_limits<std::uint64_t>::max(), Code::Conflict, "Tracker generations exhausted");
      ++impl_->generation;
      impl_->trackerBytes = change.after;
      impl_->saved = std::move(current.snapshot);
      impl_->sourceKind = current.recoverySource;
    }
  }
  const auto& row = impl_->saved->records.at(rowIndex);
  if (row.status == 3) {
    if (!change.addAnnounceAfterPublish) { return {}; }
    const auto settings = config(lease, "biglybt.config");
    if (!settings || !flag(settings->document().root(), "Tracker Host Add Our Announce URLs", true)) { return {}; }
    auto witness = impl_->authenticate(row);
    if (witness.library->decentralized) { return {}; }
    require(impl_->publishedAnnounces.size() < 128 || impl_->publishedAnnounces.contains(key),
        Code::Unsupported, "Owned tracker announce selection bound reached");
    if (impl_->network) { take(endpoint(lease, session)); }
    else { take(startListener(lease, session, stop)); }
    impl_->publishedAnnounces.insert_or_assign(key, std::move(witness));
    return {};
  }
  require(impl_->witnesses.size() < 128 || impl_->witnesses.contains(*row.hash),
      Code::Unsupported, "Owned tracker registration bound reached");
  if (impl_->network) {
    take(endpoint(lease, session));
    impl_->activateLibraryHost(row);
  } else {
    static_cast<void>(impl_->authenticate(row));
    take(startListener(lease, session, stop));
    const auto hosted = impl_->torrents.find(hashBytes(hash));
    require(hosted != impl_->torrents.end() && hosted->second.serving, Code::Conflict, "The restored torrent could not join the tracker");
  }
  return {};
} catch (const Failure& error) {
  return std::unexpected(error.error);
} catch (...) {
  return std::unexpected(Error{Code::Io, "Cannot activate the restored tracker record"});
}

std::expected<std::optional<std::string>, Error> EmbeddedTrackerService::libraryHostAnnounce(
    const storage::ProfileLease& lease, std::uint64_t session, const core::TorrentHash& hash) try {
  impl_->guard(lease, session, true);
  if (!impl_->network) { return std::nullopt; }
  const auto key = hashBytes(hash);
  const auto host = impl_->torrents.find(key);
  const auto witness = impl_->witnesses.find(key);
  const auto publish = impl_->publishedAnnounces.find(key);
  const bool hosted = host != impl_->torrents.end() && host->second.serving
      && witness != impl_->witnesses.end() && witness->second.library.has_value();
  if (!hosted && publish == impl_->publishedAnnounces.end()) { return std::nullopt; }

  const OwnedTrackerEndpoint accepted(impl_->endpoint);
  const auto revision = take(accepted.current(lease, session));
  auto gate = take(lease.sourceAccess());
  require(gate.revision() == revision, Code::Conflict, "Owned tracker source changed before announce selection");
  impl_->reload();
  if (!impl_->network || impl_->sourceKind != storage::RecoverySource::Primary) { return std::nullopt; }
  auto& source = hosted ? witness->second : publish->second;
  const auto settings = config(lease, "biglybt.config");
  if (!settings || !flag(settings->document().root(), "Tracker Host Add Our Announce URLs", true)) {
    return std::nullopt;
  }
  if (auto fresh = libraryHostWitness(lease, hash, &*source.library)) {
    require(fresh->bytes == source.bytes, Code::Conflict, "Owned tracker library metainfo changed");
    source = std::move(*fresh);
  }
  if (source.library->decentralized) { return std::nullopt; }
  const auto& urls = accepted.description();
  // Java uses the first enabled transport group, in this order.
  for (const auto* url : {&urls.httpAnnounceUrl, &urls.httpsAnnounceUrl, &urls.udpAnnounceUrl}) {
    if (!url->empty()) { return *url; }
  }
  return std::nullopt;
} catch (const Failure& error) {
  return std::unexpected(error.error);
} catch (...) {
  return std::unexpected(Error{Code::Io, "Cannot select the owned library host announce URL"});
}

std::expected<TrackerCatalog,Error> EmbeddedTrackerService::registerShare(const storage::ProfileLease& lease,std::uint64_t session,const sharing::SavedShareHandle& handle,engine::PersistentSession& engine,std::stop_token stop){try{
  impl_->guard(lease,session,true);stopped(stop);auto endpoint=take(this->endpoint(lease,session));take(handle.current(lease,session));const auto& description=handle.description();
  require(description.announceUrl==endpoint.description().announceUrl&&handle.metadata().source()==description.cacheFile&&handle.metadata().hash()==description.hash,Code::Conflict,"Actual share metadata/announce differs from its owned tracker source");
  take(engine.validateSharedSeed(lease,handle.metadata(),description.intakeDestination));auto retained=take(handle.retainedCopy(lease,session));const auto bytes=metadata(lease,impl_->path,description.cacheFile,description.hash);impl_->reload();const auto hash=hashBytes(description.hash);
  if(impl_->saved){const core::SavedHostingRecord* found=nullptr;for(const auto& row:impl_->saved->records){if(row.hash&&*row.hash==hash){require(!found&&!row.duplicateIdentity,Code::Conflict,"Tracker identity is ambiguous");found=&row;}}
    if(found){require(found->persistent.value_or(false)&&found->passive.value_or(false)&&found->status&&(*found->status==1||*found->status==2)&&found->torrentFile,Code::Conflict,"Existing tracker identity is not an ordinary owned host record");const auto named=QString::fromLatin1(found->torrentFile->bytes.data(),static_cast<qsizetype>(found->torrentFile->bytes.size())).toUtf8().toStdString();require(platform::pathFromUtf8(named)==description.cacheFile,Code::Conflict,"Another metadata cache owns this tracker identity");const auto existing=impl_->witnesses.find(hash);require(existing==impl_->witnesses.end()||existing->second.bytes==bytes,Code::Conflict,"Retained tracker raw metadata differs");take(handle.current(lease,session));take(engine.validateSharedSeed(lease,handle.metadata(),description.intakeDestination));stopped(stop);impl_->witnesses.insert_or_assign(hash,Witness{description.cacheFile,bytes,std::move(retained)});auto [torrent,inserted]=impl_->torrents.try_emplace(hash);if(inserted&&found->stats){const auto& v=*found->stats;torrent->second.stats={v.completed.value_or(0),v.announces.value_or(0),v.scrapes.value_or(0),v.uploaded.value_or(0),v.downloaded.value_or(0),v.bytesIn.value_or(0),v.bytesOut.value_or(0),0,0};}return impl_->view();}
  }
  require(!impl_->saved||impl_->saved->records.size()<128,Code::Unsupported,"Owned tracker registration bound reached");const auto latin=QString::fromStdString(platform::pathToUtf8(description.cacheFile)).toLatin1();require(QString::fromLatin1(latin).toUtf8().toStdString()==platform::pathToUtf8(description.cacheFile),Code::Unsupported,"Original tracker path encoding cannot represent this cache path");
  auto row=doc("de");put(row,"hash",b(hash));put(row,"persistent","i1e");put(row,"passive","i1e");put(row,"status","i1e");put(row,"dateadded",integer(wall()));put(row,"torrent_file",b(latin.toStdString()));put(row,"stats",statsEncoded(nullptr,row,{}));const auto index=impl_->saved?impl_->saved->records.size():0;
  const auto epoch=take(handle.current(lease,session));take(engine.validateSharedSeed(lease,handle.metadata(),description.intakeDestination));impl_->writeRow(index,row.serialize(),stop,epoch);impl_->witnesses.emplace(hash,Witness{description.cacheFile,bytes,std::move(retained)});impl_->torrents.emplace(hash,detail::WireTorrent{});return impl_->view();
 }catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->needsReview=true;impl_->retire();return std::unexpected(Error{Code::Io,"Tracker registration may have saved; review before retry"});}}
std::expected<TrackerCatalog,Error> EmbeddedTrackerService::start(const storage::ProfileLease& lease,std::uint64_t session,TrackerRowKey key,std::stop_token stop){try{impl_->guard(lease,session,true);stopped(stop);take(this->endpoint(lease,session));impl_->reload();const auto row=impl_->selected(key);require(*row.status!=3,Code::Unsupported,"Published monitor rows cannot be locally hosted");auto witness=impl_->authenticate(row);stopped(stop);const auto hash=*row.hash;auto value=doc(raw(*impl_->saved->source,impl_->saved->source->find("torrents")->children[key.sourceIndex]));put(value,"status","i2e");impl_->writeRow(key.sourceIndex,value.serialize(),stop);auto [torrent,inserted]=impl_->torrents.try_emplace(hash);if(inserted&&row.stats){const auto& s=*row.stats;torrent->second.stats={s.completed.value_or(0),s.announces.value_or(0),s.scrapes.value_or(0),s.uploaded.value_or(0),s.downloaded.value_or(0),s.bytesIn.value_or(0),s.bytesOut.value_or(0),0,0};}torrent->second.serving=true;if(!impl_->witnesses.contains(hash)){impl_->witnesses.emplace(hash,std::move(witness));}return impl_->view();}catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->needsReview=true;impl_->retire();return std::unexpected(Error{Code::Io,"Tracker start may have saved; review before retry"});}}
std::expected<TrackerCatalog,Error> EmbeddedTrackerService::stop(const storage::ProfileLease& lease,std::uint64_t session,TrackerRowKey key,std::stop_token stop){try{impl_->guard(lease,session,true);stopped(stop);impl_->reload();const auto& row=impl_->selected(key);
  require(row.status!=3,Code::Unsupported,"Published monitor rows have no local host to stop");
  impl_->stopRow(row,stop);return impl_->view();}catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->needsReview=true;impl_->retire();return std::unexpected(Error{Code::Io,"Tracker stopped; row save needs review"});}}
std::expected<TrackerCatalog,Error> EmbeddedTrackerService::remove(const storage::ProfileLease& lease,std::uint64_t session,TrackerRowKey key,std::stop_token stop){try{impl_->guard(lease,session,true);stopped(stop);impl_->reload();const auto row=impl_->selected(key);stopped(stop);impl_->writeRow(key.sourceIndex,std::nullopt,stop);impl_->torrents.erase(*row.hash);impl_->witnesses.erase(*row.hash);impl_->publishedAnnounces.erase(*row.hash);return impl_->view();}catch(const Failure& e){return std::unexpected(impl_->effectFailure(e.error));}catch(...){impl_->needsReview=true;impl_->retire();return std::unexpected(Error{Code::Io,"Tracker removal may have saved; review before retry"});}}
std::expected<TrackerWebPageGeneratorId, Error> EmbeddedTrackerService::addWebPageGenerator(
    const storage::ProfileLease& lease, std::uint64_t session, TrackerWebPageGenerator generator) try {
  impl_->guard(lease, session, true);
  require(bool(generator), Code::InvalidFormat, "Tracker web generator is missing");
  require(impl_->webGenerators.size() < 32 && impl_->lastWebGenerator < std::numeric_limits<TrackerWebPageGeneratorId>::max(),
      Code::Busy, "Tracker web generator capacity exhausted");
  const auto id = impl_->lastWebGenerator + 1;
  impl_->webGenerators.emplace(id, std::move(generator));
  impl_->lastWebGenerator = id;
  return id;
} catch (const Failure& e) {
  return std::unexpected(e.error);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error{Code::Io, "Cannot register tracker web generator"});
}

std::expected<void, Error> EmbeddedTrackerService::removeWebPageGenerator(
    const storage::ProfileLease& lease, std::uint64_t session, TrackerWebPageGeneratorId id) try {
  impl_->guard(lease, session);
  require(impl_->webGenerators.erase(id) != 0, Code::Missing, "Tracker web generator is no longer registered");
  return {};
} catch (const Failure& e) {
  return std::unexpected(e.error);
}

std::expected<void,Error> EmbeddedTrackerService::poll(const storage::ProfileLease& lease,std::uint64_t session){try{impl_->guard(lease,session);if(!impl_->network){return {};}OwnedTrackerEndpoint endpoint(impl_->endpoint);take(endpoint.current(lease,session));impl_->reload();if(!impl_->network){return {};}
  std::deque<Incoming> requests;
  { std::lock_guard guard(impl_->network->box->mutex); requests.swap(impl_->network->box->incoming); }
  const auto libraryRevision = lease.sourceRevision();
  bool checkedLibraryHosts = false;
  for (auto it=impl_->witnesses.begin(); it!=impl_->witnesses.end();) {
    auto& [hash,w]=*it;
    if (w.library) {
      if (!requests.empty()) {
        checkedLibraryHosts = true;
        try {
          const auto parsed = core::TorrentHash::parse(hash);
          require(parsed.has_value(), Code::InvalidFormat, "Invalid owned tracker identity");
          if (auto fresh = libraryHostWitness(lease, *parsed, &*w.library)) {
            require(fresh->bytes == w.bytes, Code::Conflict, "Owned tracker library metainfo changed");
            w = std::move(*fresh);
          }
        } catch (const Failure&) {
          auto& torrent = impl_->torrents.at(hash);
          torrent.serving = false;
          torrent.peers.clear();
          torrent.stats.seeds = torrent.stats.leechers = 0;
          it = impl_->witnesses.erase(it);
          continue;
        }
      }
      ++it;
      continue;
    }
    if (w.share && !w.share->current(lease,session)) {
      require(impl_->saved.has_value(),Code::Conflict,"The owned tracker share is missing from its catalog");
      const auto row=std::ranges::find_if(impl_->saved->records,[&](const auto& record) {
        return record.hash && *record.hash == hash;
      });
      require(row!=impl_->saved->records.end(),Code::Conflict,"The owned tracker share is missing from its catalog");
      impl_->stopRow(impl_->selected({impl_->generation,row->sourceIndex}),{});
      it=impl_->witnesses.erase(it);
      continue;
    }
    const auto parsed=core::TorrentHash::parse(hash);
    require(bool(parsed),Code::InvalidFormat,"Invalid owned tracker identity");
    require(metadata(lease,impl_->path,w.file,*parsed)==w.bytes,Code::Conflict,"Owned tracker metadata changed");
    ++it;
  }
  impl_->consume(impl_->network->box);
  const auto& expected=impl_->endpoint->expected;
  const auto account=[&](const Incoming& request,const detail::WireResponse& response) {
    if (!response.accountingHash) { return; }
    auto& total=impl_->torrents.at(*response.accountingHash).stats.bytesIn;
    require(request.raw.size()<=static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()-total),
        Code::Unsupported,"Tracker byte counter exhausted");
    total+=static_cast<std::int64_t>(request.raw.size());
    impl_->accounting[request.id]=*response.accountingHash;
  };
  for (const auto& request:requests) {
    const auto current=take(endpoint.current(lease,session));
    if (checkedLibraryHosts && current != libraryRevision) { continue; }
    const auto now=std::chrono::steady_clock::now();
    if (request.udpPort) {
      auto packet=std::string_view(request.raw);
      if (expected.credentials) {
        if (packet.size()<16+UdpAuthenticationSize) { continue; }
        packet.remove_suffix(UdpAuthenticationSize);
      }
      const auto decoded=detail::parseUdpTrackerRequest(packet);
      const auto& tokens=impl_->network->tokens;
      if (!decoded||!tokens) { continue; }
      if (expected.credentials&&!authenticateUdp(*expected.credentials,request.raw)) {
        detail::WireResponse denied;denied.udpFailure="Access Denied";
        ++impl_->completedRequests;
        impl_->network->replyUdp(request,detail::udpTrackerResponse(*decoded,denied),current);
        continue;
      }
      if (decoded->action==detail::UdpAction::Connect) {
        ++impl_->network->box->connections;++impl_->completedRequests;
        impl_->network->replyUdp(request,detail::udpConnectResponse(decoded->transaction,tokens->issue(request,now)),current);
      }else{
        detail::WireResponse response;
        if(tokens->valid(request,decoded->connection,now)){
          response=detail::trackerResponse(decoded->wire,request.address,impl_->torrents,expected.wire,now);
          account(request,response);
        }else{response.udpFailure="Connection ID mismatch";}
        ++impl_->completedRequests;
        impl_->network->replyUdp(request,detail::udpTrackerResponse(*decoded,response),current);
      }
      continue;
    }
    auto decoded=detail::parseTrackerRequest(request.raw);
    ++impl_->completedRequests;
    if (decoded && decoded->web) {
      auto& web = *decoded->web;
      web.https = request.tls;
      web.clientAddress = request.address.toString().toStdString();
      web.clientPort = request.clientPort;
      web.localAddress = expected.endpoint.numericBind;
      web.localPort = web.https ? impl_->network->box->tlsPort : impl_->network->box->port;
      if (expected.webCredentials) {
        if (expected.webHttpsOnly && !web.https) {
          impl_->network->reply(request.id, webAccessDenied(403, web.head), current);
          continue;
        }
        auto user = authenticate(*expected.webCredentials, decoded->authorization);
        if (!user) {
          impl_->network->reply(request.id, webAccessDenied(401, web.head), current);
          continue;
        }
        web.authenticatedUser = std::move(*user);
      }
      auto response = impl_->webPage(web, expected);
      take(endpoint.current(lease, session));
      impl_->network->reply(request.id, std::move(response), current);
      continue;
    }
    const bool head = request.raw.starts_with("HEAD ");
    if (expected.credentials && (!decoded || !authenticate(*expected.credentials,decoded->authorization))) {
      impl_->network->reply(request.id,webAccessDenied(401, head),current);
      continue;
    }
    const auto response=decoded?detail::trackerResponse(*decoded,request.address,impl_->torrents,expected.wire,now)
        :detail::WireResponse{detail::trackerFailure(decoded.error()),std::nullopt};
    account(request,response);
    impl_->network->reply(request.id,detail::trackerHttpResponse(response.body, head),current);
  }
  return {};
 }catch(const Failure& e){if(impl_->worker==std::this_thread::get_id()&&!impl_->generatingWebPage){impl_->needsReview=true;impl_->failure=e.error.message;impl_->retire();}return std::unexpected(e.error);}catch(...){impl_->needsReview=true;impl_->retire();return std::unexpected(Error{Code::Io,"Owned tracker request processing failed"});}}
TrackerCloseReceipt EmbeddedTrackerService::close()noexcept{TrackerCloseReceipt result;if(!impl_||impl_->closed){return {true,true,true,{}};}try{require(impl_->worker==std::this_thread::get_id(),Code::Conflict,"Tracker close requires its owning worker");require(!impl_->generatingWebPage,Code::Conflict,"Tracker cannot close inside a web generator");impl_->retire();result.listenerJoined=result.connectionsJoined=true;try{impl_->checkpoint();}catch(const Failure& e){result.checkpointFailure=e.error;}catch(...){result.checkpointFailure=Error{Code::Io,"Tracker stats checkpoint may need recovery"};}impl_->webGenerators.clear();impl_->witnesses.clear();impl_->torrents.clear();impl_->saved.reset();impl_->lease.reset();impl_->closed=true;result.leaseReleased=true;}catch(...){result.checkpointFailure=Error{Code::Io,"Tracker close/checkpoint failed"};}return result;}
} // namespace biglybtc::tracker
