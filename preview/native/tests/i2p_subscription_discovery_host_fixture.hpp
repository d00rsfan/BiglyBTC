// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "subscription_platform_test_fixture.hpp"
#include "../services/i2cp_datagram/messages.hpp"
#include "../services/i2p_dht/dht.hpp"
#include "../services/i2p_datagram/datagram.hpp"
#include "../app/owned_i2p_service.hpp"

#include <QDateTime>
#include <QPointer>
#include <QtEndian>

namespace biglybtc::search::test {

namespace i2p = services::i2p;
namespace cp = i2p::i2cp;
namespace dht = i2p::dht;

class AssociationRouter : public QTcpServer {
public:
  AssociationRouter(i2p::Destination contact, const core::TorrentHash& hash, const SignedPlatformReply& fixture)
      : contact_(std::move(contact)) {
    using update::test::require;
    setProxy(QNetworkProxy::NoProxy);
    const auto key=subscriptionAssociationDhtKey(hash);
    const auto id=dht::makeNodeId(contact_.hash, ContactPort, i2p::Bytes(14,0x42));
    const auto hint=encodeSubscriptionAssociationHint({fixture.shortId, fixture.version, 11});
    require(key&&id&&hint,"Build the controlled association reply");
    std::ranges::copy(*key, association_.begin());
    node_=*id;
    hint_.bytes.assign(hint->begin(),hint->end());
  }

  app::I2pServiceOptions options() const {
    app::I2pServiceOptions result;
    result.routerPort=serverPort();
    result.sessionOptions={{"i2cp.fastReceive","true"}};
    app::I2pDiscoveryOptions discovery;
    discovery.queryPort=LocalPort;
    discovery.inbound=true;
    discovery.seeds.push_back({node_, contact_.hash, ContactPort, contact_.wire});
    result.discovery=std::move(discovery);
    return result;
  }

  unsigned lookups=0;
  QString failure;

protected:
  void incomingConnection(qintptr descriptor) override {
    auto* socket=new QTcpSocket(this);
    if (peer_||!socket->setSocketDescriptor(descriptor)) {
      failure=QStringLiteral("Unexpected I2CP socket");
      socket->deleteLater();
      return;
    }
    peer_=socket;
    connect(peer_, &QTcpSocket::readyRead, this, [this] { readClient(); });
    readClient();
  }

private:
  static constexpr std::uint16_t Session=7, ContactPort=10002, LocalPort=10000;
  i2p::Destination contact_;
  dht::Id node_{}, association_{};
  dht::AzureusValue hint_;
  std::optional<i2p::Destination> registered_;
  QPointer<QTcpSocket> peer_;
  QByteArray pending_;
  bool greeting_=false;
  std::uint32_t message_=100;

  void send(const auto& encoded) {
    using update::test::require;
    require(encoded.has_value(),"Encode controlled I2CP reply");
    const auto size=static_cast<qint64>(encoded->size());
    require(peer_->write(reinterpret_cast<const char*>(encoded->data()),size)==size,"Send controlled I2CP reply");
  }

  void readClient() {
    using update::test::require;
    try {
      pending_+=peer_->readAll();
      require(pending_.size()<=2*static_cast<qsizetype>(cp::MaximumPayloadBytes+5),"Bound controlled I2CP input");
      if (!greeting_&&!pending_.isEmpty()) {
        require(pending_[0]=='*',"Read the I2CP greeting");
        pending_.remove(0,1);
        greeting_=true;
      }
      while (pending_.size()>=5) {
        const auto size=qFromBigEndian<quint32>(pending_.constData());
        require(size<=cp::MaximumPayloadBytes,"Bound the I2CP frame");
        const auto frameSize=5+static_cast<qsizetype>(size);
        if (pending_.size()<frameSize) { return; }
        const auto* bytes=reinterpret_cast<const cp::Byte*>(pending_.constData());
        const auto frame=cp::decodeFrame(cp::View(bytes,frameSize));
        require(frame.has_value(),"Decode actual I2CP request");
        pending_.remove(0,frameSize);
        answer(*frame);
      }
    } catch (const std::exception& error) {
      failure=QString::fromUtf8(error.what());
      peer_->abort();
    }
  }

  void answer(const cp::Frame& frame) {
    using update::test::require;
    const auto now=static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
    if (frame.type==cp::GetDateType) {
      send(cp::encodeMessage(cp::SetDate{now,std::string("2.13.0")}));
    } else if (frame.type==cp::CreateSessionType) {
      const auto message=cp::decodeSessionMessage(frame);
      const auto* creation=message?std::get_if<cp::CreateSession>(&*message):nullptr;
      require(creation&&cp::verifySessionConfigSignature(creation->config),"Authenticate the actual I2P session");
      registered_=creation->config.destination;
      send(cp::encodeMessage(cp::SessionStatus{Session,cp::SessionState::Created}));
      cp::RequestedLease lease;
      lease.gateway.fill(0x51);
      lease.tunnelId=33;
      lease.expiresMilliseconds=now+600000;
      send(cp::encodeLeaseRequest({Session,{lease}}));
    } else if (frame.type==cp::HostLookupType) {
      const auto request=cp::decodeHostLookup(frame);
      require(request&&request->hash==contact_.hash,"Only resolve the configured fixture contact over I2CP");
      send(cp::encodeHostReply({Session,request->request,0,contact_}));
    } else if (frame.type==cp::SendMessageExpiresType) {
      replyDatagram(frame);
    }
  }

  void replyDatagram(const cp::Frame& frame) {
    using update::test::require;
    const auto datagram=cp::decodeDhtSendDatagram(frame);
    require(datagram&&datagram->recipient.wire==contact_.wire,"Only send to the configured I2P contact");
    const auto mux=cp::decodeDhtMuxDatagram(datagram->payload);
    require(mux.has_value(),"Decode the actual DHT datagram");
    const auto signedQuery=mux->protocol==17;
    require(mux->toPort==ContactPort+(signedQuery?0:1),"Use the fixture DHT endpoint");
    auto plain=mux->datagram;
    if (signedQuery) {
      const auto signedBody=i2p::decode1(mux->datagram);
      require(signedBody&&registered_&&signedBody->sender.hash==registered_->hash,"Verify the real I2P query signature");
      plain=signedBody->payload;
    }
    const auto query=dht::decode(plain);
    require(query&&query->kind==dht::Kind::Query,"Decode the actual I2P DHT query");
    require(signedQuery||query->method==dht::Method::AnnouncePeer,"Only peer announcements can use the raw query port");
    dht::Message reply;
    reply.kind=dht::Kind::Reply;
    reply.method=query->method;
    reply.id=node_;
    reply.transaction=query->transaction;
    if (query->method==dht::Method::AzureusFindValue) {
      const auto* lookup=query->azureus?std::get_if<dht::AzureusFindValue>(&query->azureus->payload):nullptr;
      require(lookup&&lookup->key==association_&&lookup->maximum==30&&lookup->flags==0,
          "Look up the fixture torrent's subscription key over I2P");
      ++lookups;
      reply.azureus=dht::AzureusMessage{191,0,dht::AzureusValueHit{{hint_}}};
    } else if (query->method==dht::Method::GetPeers) {
      reply.hasPeers=true;
    }
    const auto body=dht::encode(reply);
    require(body.has_value(),"Encode the controlled I2P DHT response");
    const auto packet=cp::encodeDhtMuxDatagram({18,ContactPort,static_cast<std::uint16_t>(mux->fromPort+1),*body},
        cp::GzipMode::Deflate);
    require(packet.has_value(),"Encode the return I2P datagram");
    send(cp::encodeMessagePayload({Session,++message_,*packet}));
  }
};

} // namespace biglybtc::search::test
