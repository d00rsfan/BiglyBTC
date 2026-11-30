// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_platform_test_fixture.hpp"
#include "subscription_platform_fetch.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>
#include <iostream>

namespace {
using namespace biglybtc;
using biglybtc::update::test::require;
using Error=search::SubscriptionPlatformFetchError;
using Clock=std::chrono::steady_clock;

void waitFor(auto ready) {
  const auto deadline=Clock::now()+std::chrono::seconds(7);
  while (!ready()&&Clock::now()<deadline) {
    QCoreApplication::processEvents();
    QThread::msleep(2);
  }
  require(ready(),"The controlled request did not finish before the test deadline");
}

std::expected<std::string,Error> take(search::SubscriptionPlatformFetch& fetch,const storage::ProfileLease& lease) {
  auto result=fetch.poll(lease);
  waitFor([&] {
    if (result&&!*result) { result=fetch.poll(lease); }
    return !result||result->has_value();
  });
  if (!result) { return std::unexpected(result.error()); }
  return std::move(**result);
}

int run(const QString& fixturePath) {
  const auto signedReply=search::test::signedPlatformReply(fixturePath);
  const auto& shortId=signedReply.shortId;
  const auto request=search::makeI2pSubscriptionPlatformRequest(shortId);
  const auto certificate=update::test::generatedCertificate("rpc.biglybt.com","DNS:rpc.biglybt.com");
  const auto originalTls=QSslConfiguration::defaultConfiguration();
  auto trust=originalTls;
  trust.setCaCertificates({certificate.certificate});
  QSslConfiguration::setDefaultConfiguration(trust);
  auto restore=qScopeGuard([&] { QSslConfiguration::setDefaultConfiguration(originalTls); });
  auto serverTls=originalTls;
  serverTls.setPeerVerifyMode(QSslSocket::VerifyNone);
  serverTls.setLocalCertificate(certificate.certificate);
  serverTls.setPrivateKey(certificate.key);
  search::test::LoopbackSocks proxy(serverTls,request.form,signedReply.response);
  if (!proxy.listen(QHostAddress::LocalHost,0)) { return 77; }

  QTemporaryDir root,foreignRoot;
  require(root.isValid()&&foreignRoot.isValid(),"Create isolated profile directories");
  auto lease=storage::ProfileLease::acquire(std::filesystem::path(root.path().toStdU16String()));
  auto foreign=storage::ProfileLease::acquire(std::filesystem::path(foreignRoot.path().toStdU16String()));
  require(lease&&foreign,"Own both profile locks");
  const auto open=[&](std::stop_token token={}) {
    return search::SubscriptionPlatformFetch::open(*lease,shortId,token,Clock::now()+std::chrono::seconds(8));
  };
  const auto unavailable=[&] {
    const auto result=open();
    require(!result&&result.error()==Error::Unavailable,"Only the saved external Tor endpoint is admitted");
  };
  unavailable();
  const auto port="i"+std::to_string(proxy.serverPort())+"e";
  auto settings=storage::ConfigFile::createMissing(*lease,"biglybt.config","de");
  require(settings.has_value(),"Save initial settings in the isolated profile");
  const auto set=[&](const char* key,std::string encodedValue) {
    require(settings->document().replaceValue(key,std::move(encodedValue)).has_value()&&settings->save(*lease).has_value(),
        "Change the saved network policy in the isolated profile");
  };
  set("Plugin.aznettor.ext_socks_port",port);
  unavailable();
  set("Plugin.aznettor.ext_tor","i1e");
  set("PluginInfo.aznettor.enabled","i0e");
  unavailable();
  set("PluginInfo.aznettor.enabled","i1e");
  set("Plugin.aznettor.prompt_skip_vuze","i0e");
  unavailable();
  set("Plugin.aznettor.prompt.decisions","15:rpc.biglybt.com");

  auto fetch=open();
  require(fetch.has_value(),"Start a lookup via the explicitly configured external Tor proxy");
  const auto foreignResult=(*fetch)->poll(*foreign);
  require(!foreignResult&&foreignResult.error()==Error::SourceChanged,"A foreign profile cannot take the reply");
  const auto received=take(**fetch,*lease);
  require(received&&*received==signedReply.response.toStdString()&&proxy.destinations==QList<QByteArray>{"rpc.biglybt.com:443"},
      "Send the unresolved RPC host as a SOCKS domain and receive only the TLS response");
  const auto wire=proxy.requests.value(0);
  require(proxy.requests.size()==1&&wire.startsWith("POST /rpc.php?msg=subscription:get-subscriptions HTTP/1.1\r\n")&&
      wire.toLower().contains("host: rpc.biglybt.com")&&wire.endsWith(request.form),
      "Send the exact original POST through the authenticated TLS tunnel");
  require(search::installPlatformI2pSubscription(*lease,shortId,*received).has_value(),"Import the signed subscription after transport");

  proxy.status="302 Found";
  proxy.headers="Location: https://other.invalid/\r\n";
  fetch=open();
  require(fetch.has_value(),"Start the redirected fixture request");
  const auto redirected=take(**fetch,*lease);
  require(!redirected&&redirected.error()==Error::Transport&&proxy.destinations.size()==2,"Never follow a redirect or retry directly");
  proxy.status="200 OK";
  proxy.headers.clear();
  proxy.body=QByteArray(static_cast<qsizetype>(search::MaximumSubscriptionPlatformReplyBytes)+1,'x');
  fetch=open();
  require(fetch.has_value(),"Start the oversized fixture response");
  const auto capped=take(**fetch,*lease);
  require(!capped&&capped.error()==Error::Transport,"A reply exceeding the platform limit is discarded");
  proxy.body=signedReply.response;
  QSslConfiguration::setDefaultConfiguration(originalTls);
  fetch=open();
  require(fetch.has_value(),"Start the untrusted TLS fixture request");
  const auto untrusted=take(**fetch,*lease);
  require(!untrusted&&untrusted.error()==Error::Transport&&proxy.requests.size()==3,
      "TLS peer verification rejects a proxy that cannot authenticate as the RPC host");
  QSslConfiguration::setDefaultConfiguration(trust);
  proxy.hold=true;
  std::stop_source cancelled;
  fetch=open(cancelled.get_token());
  require(fetch.has_value(),"Start a cancellable lookup");
  waitFor([&] { return proxy.requests.size()==4; });
  cancelled.request_stop();
  const auto stopped=take(**fetch,*lease);
  require(!stopped&&stopped.error()==Error::Cancelled,"Closing the receiver revokes the active request");
  fetch->reset();
  proxy.hold=false;

  fetch=open();
  require(fetch.has_value(),"Start a lookup before revoking the route");
  waitFor([&] { return proxy.requests.size()==5; });
  set("Plugin.aznettor.ext_tor","i0e");
  const auto changed=take(**fetch,*lease);
  require(!changed&&changed.error()==Error::SourceChanged,"A revoked route cannot deliver a completed reply");
  unavailable();
  std::cout<<"Anonymous platform SOCKS transport and verified profile import passed\n";
  return 0;
}
} // namespace

int main(int argc,char** argv) try {
  QCoreApplication app(argc,argv);
  require(argc==2,"Expected the signed subscription fixture path");
  return run(QString::fromLocal8Bit(argv[1]));
} catch (const std::exception& error) {
  std::cerr<<error.what()<<'\n';
  return 1;
}
