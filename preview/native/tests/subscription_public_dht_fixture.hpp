// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "subscription_platform_test_fixture.hpp"
#include "../adapters/azureus_contacts.hpp"
#include "../engine/subscription_seed_owner.hpp"
#include "../services/azureus_udp/owned_transport.hpp"

#include <QCryptographicHash>
#include <QDateTime>

namespace biglybtc::search::test {

class SubscriptionPublicDht final : public QObject {
public:
  void serve(const storage::ProfileLease& lease,const SubscriptionSeed& seed,
      std::optional<std::pair<core::TorrentHash,SubscriptionAssociationHint>> association={},
      std::optional<std::string> singleton={}) {
    using update::test::require;
    require(seed.presence.has_value(),"Provide a signed subscription publication");
    namespace udp=services::azureus_udp;
    namespace nodes=services::azureus_nodes;
    namespace db=services::azureus_db_runtime;
    udp::Config config;
    config.network=0;
    config.servePings=true;
    config.routingScope=udp::RoutingScope::OwnedLoopback;
    config.maximumPeers=32;
    actor_=std::make_unique<udp::OwnedPingTransport>(std::move(config));
    require(actor_->start(QHostAddress("127.122.31.1")).has_value(),"Start the loopback Public DHT contact");
    const auto endpoint=actor_->endpoint();
    nodes::Contact local;
    local.address.length=4;
    local.address.bytes={127,122,31,1};
    local.address.port=endpoint.port;
    local.protocol=55;
    nodes::NodeCache cache;
    const auto identity=cache.lookup(nodes::ResolvedEndpoint{local.address,{}},local.protocol);
    require(identity.has_value(),"Derive the controlled Public contact identity");
    local.id=identity->id;
    auto router=services::azureus_router::RouterOwner::create(local.id);
    auto created=db::Owner::create();
    require(router&&created&&(*created)->bindLocal(local),"Initialize the Public publication store");
    database_=std::move(*created);
    require(actor_->serveDatabase(std::move(*router),database_,[]{ return true; },
        [](auto ready){ ready(true);return true; }).has_value(),"Serve real Azureus UDP queries");
    require(actor_->setLocalReadPreflight([this](std::string key,auto ready) {
      lookups.push_back(std::move(key));
      ready(true);
      return true;
    }).has_value(),"Record Public DHT query keys");

    const auto publication=encodeSubscriptionPresence(*seed.presence,123);
    publicationKey.assign(seed.presence->dhtKey.data(),seed.presence->dhtKey.size());
    metainfoKey.assign(seed.lookupKey.data(),seed.lookupKey.size());
    Wall wall;
    require(publication&&database_->putLocal(publicationKey,*publication,1,wall)&&
        database_->putLocal(metainfoKey,"subscription seed contact",0,wall),"Publish only the fixture definition");
    if (association) {
      const auto key=subscriptionAssociationDhtKey(association->first);
      const auto hint=encodeSubscriptionAssociationHint(association->second);
      require(key&&hint&&database_->putLocal({key->data(),key->size()},{hint->data(),hint->size()},1,wall),
          "Publish the selected torrent's association");
      if (singleton) {
        const auto publicationKey=subscriptionPublicationDhtKey(association->second);
        require(publicationKey&&database_->putLocal({publicationKey->data(),publicationKey->size()},*singleton,1,wall),
            "Publish the singleton under the selected subscription key");
      }
    }
    const auto response=subscriptionSeedDdbResponse(seed);
    require(response.has_value(),"Encode the DDB metainfo response");
    const auto handler=QCryptographicHash::hash(QByteArray::fromStdString(std::string(engine::SubscriptionSeedTransferType)),
        QCryptographicHash::Sha1).toStdString();
    require(actor_->registerTransferHandler(handler,false,this,[this,response=*response](auto request) {
      if (request->request!=metainfoKey||!actor_->answerTransfer(request->receipt,response)) {
        failure=QStringLiteral("Unexpected Public metainfo transfer request");
        return;
      }
      ++reads;
    },[]() -> std::optional<std::uint64_t> { return 1; },udp::TransferMode::Read).has_value(),
        "Register the Azureus DDB metainfo transfer");
    const auto contacts=storage::AzureusContacts::open(lease,0,4,storage::AzureusContactScope::OwnedLoopback);
    const storage::AzureusSavedContact saved{1000,local.protocol,local.address.length,local.address.bytes,endpoint.port};
    require(contacts&&(*contacts)->save(std::span(&saved,1)),"Save the Public DHT bootstrap contact");
  }

  quint16 port() const { return actor_->endpoint().port; }

  bool advertiseBody(quint16 tcpPort) {
    namespace db=services::azureus_db_runtime;
    Wall wall;
    return bool(database_->putLocal(metainfoKey,engine::encodeAzureusPeer(tcpPort,port(),port(),false),
        1,wall,db::LocalPublicationFlags::Seeding));
  }

  std::string publicationKey,metainfoKey;
  std::vector<std::string> lookups;
  QString failure;
  unsigned reads=0;

private:
  struct Wall final:services::azureus_db_runtime::lifecycle::WallClock {
    std::int64_t nowMilliseconds() noexcept override { return QDateTime::currentMSecsSinceEpoch(); }
  };
  std::shared_ptr<services::azureus_db_runtime::Owner> database_;
  std::unique_ptr<services::azureus_udp::OwnedPingTransport> actor_;
};

} // namespace biglybtc::search::test
