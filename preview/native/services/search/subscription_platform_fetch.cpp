// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_platform_fetch.hpp"
#include "subscription_platform.hpp"
#include "state_file_io.hpp"

#include <QCoreApplication>
#include <QEventLoop>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTimer>
#include <algorithm>
#include <future>
#include <thread>

namespace biglybtc::search {
namespace {
using Error=SubscriptionPlatformFetchError;
using Clock=std::chrono::steady_clock;
using Bytes=std::expected<std::string,Error>;

struct TorEndpoint {
  QHostAddress address;
  quint16 port;
  bool operator==(const TorEndpoint&) const=default;
};

struct PlatformRoute {
  std::optional<TorEndpoint> tor;
  std::optional<std::uint16_t> ownedLoopbackPort;
  bool operator==(const PlatformRoute&) const=default;
};

std::optional<TorEndpoint> configuredTor(const storage::ProfileLease& lease) {
  const auto access=lease.sourceAccess();
  if (!access||!lease.authorizesObservation(*access)) { return {}; }
  const auto saving=storage::detail::stateStampAt(lease.directoryHandle(),"biglybt.config.saving");
  if (!saving||*saving) { return {}; }
  const auto settings=storage::ConfigFile::load(lease,"biglybt.config",{1024*1024,1024*1024,65536,64});
  if (!settings||settings->recoverySource()!=storage::RecoverySource::Primary) { return {}; }
  const auto& config=settings->document();
  bool invalidFlag=false;
  const auto flag=[&](std::string_view key,bool fallback) {
    const auto* value=config.find(key);
    if (!value) { return fallback; }
    if (value->type!=core::Node::Type::Integer||(value->integer!=0&&value->integer!=1)) { invalidFlag=true; }
    return value->integer==1;
  };
  const auto stringValue=[&](std::string_view key,QString fallback={}) {
    const auto* value=config.find(key);
    if (!value) { return fallback; }
    if (value->type!=core::Node::Type::Bytes||value->bytes.size()>4096) { return QString{}; }
    return QString::fromUtf8(value->bytes.data(),static_cast<qsizetype>(value->bytes.size()));
  };
  if (!flag("PluginInfo.aznettor.enabled",true)||!flag("Plugin.aznettor.enable",true)||
      !flag("Plugin.aznettor.ext_tor",false)) { return {}; }
  if (flag("Enable.Proxy",false)&&flag("Enable.SOCKS",false)&&flag("Proxy.SOCKS.disable.plugin.proxies",true)) {
    bool validPort=false;
    const auto systemPort=stringValue("Proxy.Port").trimmed().toUShort(&validPort);
    if (validPort&&systemPort&&!stringValue("Proxy.Host").trimmed().isEmpty()) { return {}; }
  }
  if (flag("Plugin.aznettor.prompt_on_use",true)&&!flag("Plugin.aznettor.prompt_skip_vuze",true)) {
    auto decisions=stringValue("Plugin.aznettor.prompt.decisions").split(u',');
    for (auto& decision:decisions) { decision=decision.trimmed(); }
    if (decisions.contains(QStringLiteral("^*"))||
        (!decisions.contains(QStringLiteral("rpc.biglybt.com"))&&
            (decisions.contains(QStringLiteral("^rpc.biglybt.com"))||!decisions.contains(QStringLiteral("*.biglybt.com"))))) {
      return {};
    }
  }
  auto host=stringValue("Plugin.aznettor.ext_socks_host",QStringLiteral("127.0.0.1")).trimmed();
  if (host.compare(QStringLiteral("localhost"),Qt::CaseInsensitive)==0) { host=QStringLiteral("127.0.0.1"); }
  QHostAddress address;
  if (!address.setAddress(host)||address.isNull()||address==QHostAddress::AnyIPv4||address==QHostAddress::AnyIPv6||
      address==QHostAddress::Broadcast||address.isMulticast()) { return {}; }
  const auto* configuredPort=config.find("Plugin.aznettor.ext_socks_port");
  const auto port=configuredPort?(configuredPort->type==core::Node::Type::Integer?configuredPort->integer:0):9050;
  if (invalidFlag||port<=0||port>65535) { return {}; }
  return TorEndpoint{address,static_cast<quint16>(port)};
}

std::optional<PlatformRoute> configuredRoute(const storage::ProfileLease& lease,bool anonymous,
    std::optional<std::uint16_t> ownedLoopbackPort) {
  if (anonymous) {
    const auto tor=configuredTor(lease);
    if (!tor||ownedLoopbackPort) { return {}; }
    return PlatformRoute{tor,{}};
  }
  if (ownedLoopbackPort==0) { return {}; }
  const auto access=lease.sourceAccess();
  if (!access||!lease.authorizesObservation(*access)) { return {}; }
  const auto pending=storage::detail::stateStampAt(lease.directoryHandle(),"biglybt.config.saving");
  if (!pending||*pending) { return {}; }
  const auto settings=storage::ConfigFile::load(lease,"biglybt.config",{1024*1024,1024*1024,65536,64});
  if (!settings) {
    if (settings.error().code==storage::ErrorCode::Missing) { return PlatformRoute{{},ownedLoopbackPort}; }
    return {};
  }
  if (settings->recoverySource()!=storage::RecoverySource::Primary) { return {}; }
  const auto& config=settings->document();
  for (const auto* key:{"Enable.Proxy","Proxy.Data.Enable","Enforce Bind IP"}) {
    const auto* value=config.find(key);
    if (value&&(value->type!=core::Node::Type::Integer||value->integer!=0)) { return {}; }
  }
  const auto* bind=config.find("Bind IP");
  if (bind&&(bind->type!=core::Node::Type::Bytes||!bind->bytes.empty())) { return {}; }
  return PlatformRoute{{},ownedLoopbackPort};
}

Bytes post(const PlatformRoute& route,const SubscriptionPlatformRequest& query,
    const std::stop_token& ownStop,const std::stop_token& receiver,Clock::time_point deadline) {
  const auto stopped=[&] { return ownStop.stop_requested()||receiver.stop_requested(); };
  if (stopped()) { return std::unexpected(Error::Cancelled); }
  if (Clock::now()>=deadline) { return std::unexpected(Error::Transport); }

  QNetworkAccessManager manager;
  QNetworkProxy proxy(QNetworkProxy::NoProxy);
  if (route.tor) {
    proxy=QNetworkProxy(QNetworkProxy::Socks5Proxy,route.tor->address.toString(),route.tor->port);
    proxy.setCapabilities(QNetworkProxy::TunnelingCapability|QNetworkProxy::HostNameLookupCapability);
  }
  manager.setProxy(proxy);
  QNetworkRequest request(query.url);
  if (route.ownedLoopbackPort) {
    auto loopback=query.url;
    loopback.setHost(QStringLiteral("127.0.0.1"));
    loopback.setPort(*route.ownedLoopbackPort);
    request.setUrl(loopback);
    request.setPeerVerifyName(query.url.host());
    request.setRawHeader("Host",query.url.host().toLatin1());
  }
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,QNetworkRequest::ManualRedirectPolicy);
  request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,QNetworkRequest::AlwaysNetwork);
  request.setAttribute(QNetworkRequest::CookieLoadControlAttribute,QNetworkRequest::Manual);
  request.setAttribute(QNetworkRequest::CookieSaveControlAttribute,QNetworkRequest::Manual);
  request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute,QNetworkRequest::Manual);
  request.setAttribute(QNetworkRequest::Http2AllowedAttribute,false);
  request.setHeader(QNetworkRequest::ContentTypeHeader,QStringLiteral("application/x-www-form-urlencoded"));
  request.setRawHeader("Accept-Encoding","identity");
  auto tls=QSslConfiguration::defaultConfiguration();
  tls.setProtocol(QSsl::TlsV1_2OrLater);
  tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
  request.setSslConfiguration(tls);

  auto* reply=manager.post(request,query.form);
  reply->setReadBufferSize(64*1024);
  QEventLoop loop;
  QTimer timer;
  QByteArray body;
  bool oversized=false;
  const auto limit=static_cast<qint64>(MaximumSubscriptionPlatformReplyBytes);
  const auto read=[&] {
    body+=reply->read(limit-body.size()+1);
    if (body.size()>limit) {
      oversized=true;
      reply->abort();
    }
  };
  QObject::connect(reply,&QNetworkReply::readyRead,&loop,read);
  QObject::connect(reply,&QNetworkReply::finished,&loop,&QEventLoop::quit);
  QObject::connect(&timer,&QTimer::timeout,&loop,[&] {
    if (!stopped()&&Clock::now()<deadline) { return; }
    reply->abort();
    loop.quit();
  });
  if (!reply->isFinished()) {
    timer.start(25);
    loop.exec();
  }
  if (stopped()) { return std::unexpected(Error::Cancelled); }
  if (!oversized&&reply->bytesAvailable()) { read(); }
  if (oversized||Clock::now()>=deadline||reply->error()!=QNetworkReply::NoError||
      reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()!=200) {
    return std::unexpected(Error::Transport);
  }
  return body.toStdString();
}
} // namespace

struct SubscriptionPlatformFetch::Impl {
  const std::shared_ptr<const storage::ProfileLease> lease;
  const PlatformRoute route;
  const bool anonymous;
  const std::stop_token receiver;
  const std::thread::id owner=std::this_thread::get_id();
  std::future<Bytes> result;
  std::jthread network;
};

SubscriptionPlatformFetch::SubscriptionPlatformFetch(std::unique_ptr<Impl> impl):impl_(std::move(impl)) {}
SubscriptionPlatformFetch::~SubscriptionPlatformFetch()=default;

std::expected<std::unique_ptr<SubscriptionPlatformFetch>,Error> SubscriptionPlatformFetch::open(
    const storage::ProfileLease& lease,const std::array<char,10>& shortId,std::stop_token receiver,
    Clock::time_point discoveryDeadline,bool anonymous,std::optional<std::uint16_t> ownedLoopbackPort) try {
  if (receiver.stop_requested()) { return std::unexpected(Error::Cancelled); }
  if (!QCoreApplication::instance()||QCoreApplication::closingDown()) { return std::unexpected(Error::Unavailable); }
  const auto route=configuredRoute(lease,anonymous,ownedLoopbackPort);
  if (!route) { return std::unexpected(Error::Unavailable); }
  const auto retained=lease.retain();
  if (!retained) { return std::unexpected(Error::SourceChanged); }
  const auto deadline=std::min(discoveryDeadline,Clock::now()+std::chrono::seconds(8));
  std::promise<Bytes> result;
  auto impl=std::unique_ptr<Impl>(new Impl{*retained,*route,anonymous,receiver,std::this_thread::get_id(),result.get_future(),{}});
  impl->network=std::jthread([route=*route,receiver,deadline,query=makeSubscriptionPlatformRequest(shortId),
      result=std::move(result)](std::stop_token stop) mutable {
    try { result.set_value(post(route,query,stop,receiver,deadline)); }
    catch (...) { result.set_value(std::unexpected(Error::Transport)); }
  });
  return std::unique_ptr<SubscriptionPlatformFetch>(new SubscriptionPlatformFetch(std::move(impl)));
} catch (...) { return std::unexpected(Error::Transport); }

std::expected<std::optional<std::string>,Error> SubscriptionPlatformFetch::poll(const storage::ProfileLease& lease) {
  if (impl_->owner!=std::this_thread::get_id()||!lease.sharesOwnership(*impl_->lease)) {
    return std::unexpected(Error::SourceChanged);
  }
  if (impl_->receiver.stop_requested()) { return std::unexpected(Error::Cancelled); }
  if (!impl_->result.valid()) { return std::unexpected(Error::Unavailable); }
  if (impl_->result.wait_for(std::chrono::seconds(0))!=std::future_status::ready) { return std::nullopt; }
  auto reply=impl_->result.get();
  if (!reply) { return std::unexpected(reply.error()); }
  if (configuredRoute(lease,impl_->anonymous,impl_->route.ownedLoopbackPort)!=impl_->route) {
    return std::unexpected(Error::SourceChanged);
  }
  return std::optional{std::move(*reply)};
}
} // namespace biglybtc::search
