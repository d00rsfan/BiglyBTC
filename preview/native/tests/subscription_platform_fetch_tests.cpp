// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_platform_test_fixture.hpp"
#include "subscription_platform_fetch.hpp"
#include "state_file_io.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>
#include <iostream>
#include <map>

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
  const auto request=search::makeSubscriptionPlatformRequest(shortId);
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
    return search::SubscriptionPlatformFetch::open(*lease,shortId,token,Clock::now()+std::chrono::seconds(8),true);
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
  require(search::installPlatformSubscription(*lease,shortId,*received,true).has_value(),"Import the signed subscription after transport");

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

  const auto publicReply=search::test::signedPlatformReply(fixturePath,false);
  search::test::LoopbackSocks direct(serverTls,publicReply.form,publicReply.response,false);
  require(direct.listen(QHostAddress::LocalHost,0),"Listen on the isolated Public TLS route");
  const auto publicOpen=[&] {
    return search::SubscriptionPlatformFetch::open(*lease,publicReply.shortId,{},Clock::now()+std::chrono::seconds(8),
        false,direct.serverPort());
  };
  set("Enforce Bind IP","i1e");
  auto bound=publicOpen();
  require(!bound&&bound.error()==Error::Unavailable,"Direct platform transport honors the saved bind restriction");
  set("Enforce Bind IP","i0e");
  fetch=publicOpen();
  require(fetch.has_value(),"Open the isolated Public platform request");
  const auto publicResponse=take(**fetch,*lease);
  require(publicResponse&&*publicResponse==publicReply.response.toStdString()&&direct.destinations.empty()&&direct.requests.size()==1,
      "Use direct TLS for Public subscriptions");
  require(direct.requests.front().toLower().contains("host: rpc.biglybt.com")&&direct.requests.front().endsWith(publicReply.form),
      "Send the same RPC parameters on the Public route");
  require(!search::installPlatformSubscription(*lease,publicReply.shortId,*publicResponse,true),
      "Refuse a Public signed definition on the anonymous route");
  require(search::installPlatformSubscription(*lease,publicReply.shortId,*publicResponse,false).has_value(),
      "Install the verified Public subscription");
  const auto registry=storage::ConfigFile::load(*lease,"subscriptions.config");
  const auto* rows=registry?registry->document().find("subs"):nullptr;
  require(rows&&rows->children.size()==2&&rows->children.back().find("is_anonymous")->integer==0&&
      rows->children.back().find("subscribed")->integer==0&&rows->children.back().find("pop")->integer==83,
      "Store the original Public flags and popularity without subscribing");
  const auto& publicRow=rows->children.back();
  const auto publication=search::encodeSubscriptionPresence(*publicReply.seed.presence,0);
  const auto hint=search::encodeSubscriptionAssociationHint({publicReply.shortId,publicReply.version,0});
  require(publication&&hint,"Capture the signed Public association fields");
  const auto reopeningRoot=std::filesystem::path(foreignRoot.path().toStdU16String());
  require(std::filesystem::create_directory(reopeningRoot/"subs"),"Create a separate interrupted Public profile");
  const auto directory=storage::detail::stateStampAt(foreign->directoryHandle(),"subs");
  require(directory&&*directory,"Hold the Public definition directory");
  const auto bytes=[](std::string_view value) { return std::to_string(value.size())+':'+std::string(value); };
  const auto fields=std::map<std::string,std::string>{
      {"added",*core::encodeValue(*publicRow.find("add_time"))},
      {"association",bytes({hint->data(),hint->size()})},
      {"configuration","i0e"},{"configuration_backup","i0e"},{"definition",bytes(publicReply.body)},
      {"directory",bytes(std::to_string((**directory).device)+':'+std::to_string((**directory).inode))},
      {"popularity","i83e"},{"publication",bytes(*publication)},
      {"random",*core::encodeValue(*publicRow.find("rand"))},{"schema",bytes("BiglyBTC.Subscription.Discovery.V3")}};
  std::string journal="d";
  for (const auto& [key,value]:fields) { journal+=bytes(key)+value; }
  journal+='e';
  QFile marker(foreignRoot.filePath(QStringLiteral(".subscriptions-native-upgrade")));
  require(marker.open(QIODevice::WriteOnly|QIODevice::NewOnly)&&
      marker.setPermissions(QFileDevice::ReadOwner|QFileDevice::WriteOwner)&&
      marker.write(journal.data(),static_cast<qint64>(journal.size()))==static_cast<qint64>(journal.size()),
      "Save the interrupted Public definition transaction");
  marker.close();
  require(search::recoverI2pSubscriptionUpgrade(*foreign).has_value()&&
      !search::hasPendingI2pSubscriptionUpgrade(*foreign),"Recover the Public subscription transaction");
  const auto reopened=storage::ConfigFile::load(*foreign,"subscriptions.config");
  const auto* recovered=reopened?reopened->document().find("subs"):nullptr;
  require(recovered&&recovered->children.size()==1,"Recovery restores the Public subscription row");
  const auto restoredRow=core::encodeValue(recovered->children.front());
  const auto expectedRow=core::encodeValue(publicRow);
  require(restoredRow&&expectedRow&&*restoredRow==*expectedRow,"Recovery reconstructs the same Public row and popularity");
  set("Enable.Proxy","i1e");
  const auto proxied=publicOpen();
  require(!proxied&&proxied.error()==Error::Unavailable&&direct.requests.size()==1,
      "Direct transport honors the configured application proxy");
  std::cout<<"Anonymous SOCKS and direct Public platform transport and verified imports passed\n";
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
