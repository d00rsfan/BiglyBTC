// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "plugin_release_test_tls.hpp"
#include "../services/search/saved_subscription_seed.hpp"
#include "../services/search/subscription_platform.hpp"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>

namespace biglybtc::search::test {

class LoopbackSocks final:public QTcpServer {
public:
  LoopbackSocks(QSslConfiguration tls,QByteArray form,QByteArray response,bool socks=true)
      :body(std::move(response)),tls_(std::move(tls)),form_(std::move(form)),socks_(socks) { setProxy(QNetworkProxy::NoProxy); }

  QByteArray body,status="200 OK",headers,unavailableForm;
  QList<QByteArray> destinations,requests;
  bool hold=false;

protected:
  void incomingConnection(qintptr descriptor) override {
    auto* socket=new QSslSocket(this);
    if (!socket->setSocketDescriptor(descriptor)) { socket->deleteLater();return; }
    socket->setSslConfiguration(tls_);
    connect(socket,&QSslSocket::disconnected,socket,&QObject::deleteLater);
    connect(socket,&QSslSocket::readyRead,this,[this,socket,input=QByteArray{},greeted=false]() mutable {
      input+=socket->readAll();
      const auto byte=[&](qsizetype offset) { return static_cast<unsigned char>(input.at(offset)); };
      if (socket->isEncrypted()) {
        const auto eoh=input.indexOf("\r\n\r\n");
        if (eoh<0||input.size()<eoh+4+form_.size()) { return; }
        const auto unavailable=!unavailableForm.isEmpty()&&input.endsWith(unavailableForm);
        requests.push_back(std::move(input));
        if (!hold) {
          const QByteArray replyStatus=unavailable?QByteArrayLiteral("503 Service Unavailable"):status;
          const QByteArray replyBody=unavailable?QByteArray{}:body;
          socket->write("HTTP/1.1 "+replyStatus+"\r\n"+headers+"Connection: close\r\nContent-Length: "+
              QByteArray::number(replyBody.size())+"\r\n\r\n");
          socket->write(replyBody);
          socket->disconnectFromHost();
        }
      } else if (!greeted) {
        if (input.size()<2||input.size()<2+byte(1)) { return; }
        if (byte(0)!=5||!input.mid(2,byte(1)).contains('\0')) { socket->abort();return; }
        input.remove(0,2+byte(1));
        greeted=true;
        socket->write(QByteArray("\x05\x00",2));
      } else {
        if (input.size()<5) { return; }
        if (input.first(4)!=QByteArray("\x05\x01\x00\x03",4)) { socket->abort();return; }
        const auto length=byte(4);
        if (input.size()<7+length) { return; }
        const auto destination=input.mid(5,length)+':'+QByteArray::number(byte(5+length)*256+byte(6+length));
        destinations.push_back(destination);
        if (destination!="rpc.biglybt.com:443") { socket->abort();return; }
        input.clear();
        socket->write(QByteArray("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00",10));
        socket->flush();
        socket->startServerEncryption();
      }
    });
    if (!socks_) { socket->startServerEncryption(); }
  }

private:
  QSslConfiguration tls_;
  QByteArray form_;
  bool socks_;
};

struct SignedPlatformReply {
  std::array<char,10> shortId;
  std::uint32_t version;
  QByteArray form;
  QByteArray response;
  std::string body;
  SubscriptionSeed seed;
};

inline SignedPlatformReply signedPlatformReply(const QString& fixturePath,bool anonymous=true) {
  using update::test::require;
  QFile fixture(fixturePath);
  require(fixture.open(QIODevice::ReadOnly),"Read the Java-signed subscription fixture");
  const auto document=core::Document::parse(fixture.readAll().toStdString());
  const auto* entry=document?document->find(anonymous?"i2p":"new"):nullptr;
  require(entry&&entry->find("config")&&entry->find("payload"),"Read the subscription fixture row");
  const auto config=core::Document::parse(std::string(entry->find("config")->bytes));
  const auto* rows=config?config->find("subs"):nullptr;
  require(rows&&rows->children.size()==1,"Read the Java subscription configuration");
  const auto payload=entry->find("payload")->bytes;
  auto signedSeed=makeSubscriptionSeed(rows->children.front(),std::string(payload),1000);
  require(signedSeed&&signedSeed->presence&&signedSeed->anonymous==anonymous,"Authenticate the subscription fixture");
  constexpr std::string_view prefix="subscription:publish:";
  const auto& presence=*signedSeed->presence;
  require(presence.applicationKey.starts_with(prefix),"Read the signed subscription publication key");
  const auto sid=QByteArray::fromHex(QByteArray::fromStdString(presence.applicationKey.substr(prefix.size(),20)));
  SignedPlatformReply result{{},presence.version,{}, {},std::string(payload),std::move(*signedSeed)};
  require(sid.size()==static_cast<qsizetype>(result.shortId.size()),"Decode the signed short identifier");
  std::ranges::copy(sid,result.shortId.begin());
  result.form=makeSubscriptionPlatformRequest(result.shortId).form;
  const QByteArray formPrefix="service=rpc&payload=";
  require(result.form.startsWith(formPrefix),"Use the original platform form field");
  const auto command=QJsonDocument::fromJson(QByteArray::fromPercentEncoding(result.form.mid(formPrefix.size())))
      .object().value("commands").toArray().at(0).toObject();
  const auto id=command.value("values").toObject().value("subscription_ids").toArray().at(0).toString();
  require(!id.isEmpty(),"Look up the exact Java fixture ID");
  const auto encoded=QByteArray::fromStdString(result.body).toBase64();
  const QJsonObject row{{"content",QString::fromLatin1(encoded)},{"popularity",83}};
  const QJsonObject reply{{"seq-id",0},{"payload",QJsonObject{{id,row}}}};
  result.response=QJsonDocument(QJsonObject{{"replies",QJsonArray{reply}}}).toJson(QJsonDocument::Compact);
  return result;
}

} // namespace biglybtc::search::test
