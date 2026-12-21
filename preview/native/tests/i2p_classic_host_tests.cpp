// SPDX-License-Identifier: GPL-2.0-or-later
#include "owned_i2p_profile_fixture.hpp"
#include "profile_source.hpp"
#include "session_bridge.hpp"
#include "persistent_session.hpp"
#include "i2p_saved_settings.hpp"
#include "i2p_discovery_options.hpp"
#include "coexist_coordinator.hpp"
#include "mixed_i2p_source.hpp"
#include "mixed_i2p_transport.hpp"
#include "manual_tag_store.hpp"
#include <QTcpSocket>
#include <QPointer>
#include <libtorrent/alert_types.hpp>
#if __has_include(<libtorrent/biglybtc_mixed_i2p_transport.hpp>)
#include <libtorrent/biglybtc_mixed_i2p_transport.hpp>
#define BIGLYBTC_TEST_MIXED_ACCEPT_SDK 1
#else
#define BIGLYBTC_TEST_MIXED_ACCEPT_SDK 0
#endif
#include <QScopeGuard>
#include "library_window.hpp"
#include "statistics_page.hpp"
#include "i2p_statistics_view.hpp"
#include "original_torrent_identity.hpp"
#include <algorithm>
#include <QTcpServer>
#include <QHostAddress>
#include <QApplication>
#include <QLabel>
#include <QSignalSpy>
#include <QtTest>
#if BIGLYBTC_HOST_I2P_OWNER
#include "i2p_subscription_discovery_host_fixture.hpp"
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
#include "subscription_public_dht_fixture.hpp"
#include <libtorrent/session.hpp>
#include <libtorrent/torrent_info.hpp>
#include <QUdpSocket>
#endif
#include <QTimer>
#include "../services/i2p_provider/owner_runtime_guard.hpp"
#include <QAction>
#include <QDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListWidget>
#include <QPushButton>
#include <QTableView>
#endif
using namespace biglybtc;
class I2pClassicHostTests final:public QObject {
  Q_OBJECT
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
  template<class Metadata>
  static bool useSubscriptionHash(Metadata& metadata,const libtorrent::sha1_hash& hash) {
    if constexpr (requires { metadata.use_biglybt_subscription_hash(hash); }) {
      return metadata.use_biglybt_subscription_hash(hash);
    }
    return false;
  }
#endif
private slots:
#if BIGLYBTC_HOST_I2P_OWNER
  void searchMagnetUsesExplicitI2pRoute_data() {
    QTest::addColumn<bool>("existingOwner");
    QTest::newRow("new-i2p-owner")<<false;
    QTest::newRow("existing-i2p-owner")<<true;
  }
  void searchMagnetUsesExplicitI2pRoute() {
    namespace fixture=owned_i2p_test;
    QFETCH(bool,existingOwner);
    fixture::Fixture area;
    QTcpServer proxy,router;
    QVERIFY(proxy.listen(QHostAddress::LocalHost,0));
    QVERIFY(router.listen(QHostAddress::LocalHost,0));
    QSignalSpy routerConnections(&router,&QTcpServer::newConnection);
    QList<QByteArray> requests;
    const auto link=QStringLiteral("magnet:?xt=urn:btih:")+QString(40,u'd')+QStringLiteral("&net=I2P");
    const auto body=QJsonDocument(QJsonObject{{"rows",QJsonArray{
        QJsonObject{{"name","Owned I2P magnet"},{"download",link}}}}}).toJson(QJsonDocument::Compact);
    connect(&proxy,&QTcpServer::newConnection,this,[&]{
      auto* socket=proxy.nextPendingConnection();
      auto request=std::make_shared<QByteArray>();
      connect(socket,&QTcpSocket::readyRead,socket,[&,socket,request]{
        *request+=socket->readAll();
        if(!request->contains("\r\n\r\n")){return;}
        requests.push_back(*request);
        const auto response="HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "+QByteArray::number(body.size())+"\r\n\r\n"+body;
        socket->write(response);socket->disconnectFromHost();
      });
      connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
    });
    auto config=storage::ConfigFile::load(*area.lease,"biglybt.config");QVERIFY(config);
    const auto setting=[&](auto key,auto value){return config->document().replaceValue(key,std::move(value)).has_value();};
    QVERIFY(setting("Plugin.azneti2phelper.azi2phelper.httpproxy.enable",std::string("i1e")));
    QVERIFY(setting("Plugin.azneti2phelper.azi2phelper.httpproxy.port","i"+std::to_string(proxy.serverPort())+"e"));
    QVERIFY(config->save(*area.lease));
    const auto maps="l"+fixture::dict({{"name",fixture::b("name")},{"field","i1e"}})
        +fixture::dict({{"name",fixture::b("download")},{"field","i102e"}})+"e";
    const auto search=fixture::dict({{"type","i2e"},{"id","i7e"},{"uid",fixture::b("owned-search")},
        {"name",fixture::b("Owned I2P search")},{"selected","i2e"},{"source","i2e"},{"version","i1e"},
        {"az_version","i5e"},{"web.maps",maps},{"json.path",fixture::b("rows")},
        {"web.search_url_format",fixture::b("http://owned.i2p/query?q=%s")}});
    fixture::write(area.path/"metasearch.config",fixture::dict({{"engines","l"+search+"e"}}));
    fixture::write(area.path/"downloads.config","d9:downloadslee");
    const auto previous="magnet:?xt=urn:btih:"+std::string(40,'b')+"&net=I2P";
    if(existingOwner){
      const auto destination=std::filesystem::path(area.payloadDirectory.path().toStdString());
      auto intent=engine::parseMagnetIntent(previous,destination,true,{},engine::MagnetNetwork::I2p);
      QVERIFY(intent&&engine::queuePendingMagnet(*area.lease,*intent,{},engine::MagnetNetwork::I2p));
    }
    area.lease.reset();
    app::I2pServiceOptions options;options.routerPort=router.serverPort();
    app::SessionBridge bridge(nullptr,{},{},{},options);
    QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady),
        searches(&bridge,&app::SessionBridge::metasearchReady),downloads(&bridge,&app::SessionBridge::metasearchDownloadReady),
        closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(area.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
    if(existingOwner){QTRY_VERIFY_WITH_TIMEOUT(!routerConnections.empty(),5000);}
    else{QCOMPARE(routerConnections.size(),qsizetype{0});}
    const auto session=sessions.front().front().toULongLong();
    QVERIFY(bridge.metasearchCatalog({session,1,1}));QTRY_COMPARE_WITH_TIMEOUT(catalogs.size(),1,5000);
    const auto catalog=qvariant_cast<ui::MetasearchCatalogPresentation>(catalogs.back().front());
    QVERIFY(catalog&&catalog->normalNetwork&&catalog->engines.size()==1&&catalog->engines[0].queryable);
    const ui::MetasearchQueryKey query{session,1,2,catalog->generation};
    QVERIFY(bridge.metasearchQuery({query,QStringLiteral("magnet"),{catalog->engines[0].key},std::make_shared<std::stop_source>()}));
    ui::MetasearchPresentation results;
    const auto ready=[&]{
      if(searches.empty()){return false;}
      results=qvariant_cast<ui::MetasearchPresentation>(searches.back().front());
      return results&&results->state==ui::MetasearchState::Ready;
    };
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&ready(),10000);
    QCOMPARE(requests.size(),qsizetype{1});QVERIFY(requests.front().startsWith("GET http://owned.i2p/query?q=magnet HTTP/1.1\r\n"));
    QVERIFY(results->rows.size()==1&&results->rows[0].downloadable);
    const ui::MetasearchDownloadKey key{query,results->rows[0].key,3};
    QVERIFY(bridge.metasearchDownload({key,std::make_shared<std::stop_source>()}));QTRY_COMPARE_WITH_TIMEOUT(downloads.size(),1,5000);
    const auto review=qvariant_cast<ui::MetasearchDownloadPresentation>(downloads.back().front());
    QVERIFY2(review->state==ui::MetasearchDownloadState::MagnetReviewReady,qPrintable(review->message));
    QVERIFY(review->magnetReview);QCOMPARE(review->magnetReview->network,ui::TorrentIntakeNetwork::I2p);
    if(!existingOwner){QCOMPARE(routerConnections.size(),qsizetype{0});}
    const auto before=core::Document::parse(fixture::read(area.path/"biglybt.config"));
    QVERIFY(before);const auto* beforePending=before->find("MagnetPlugin.active.magnets");
    QCOMPARE(beforePending?beforePending->children.size()/2:std::size_t{0},existingOwner?std::size_t{1}:std::size_t{0});
    ui::MetasearchMagnetSubmission confirmation{key,review->magnetReview->revision,area.payloadDirectory.path(),ui::TorrentIntakeNetwork::Public};
    QVERIFY(!bridge.confirmMetasearchMagnet(confirmation));
    confirmation.network=ui::TorrentIntakeNetwork::I2p;QVERIFY(bridge.confirmMetasearchMagnet(confirmation));
    QTRY_COMPARE_WITH_TIMEOUT(downloads.size(),2,10000);
    const auto completed=qvariant_cast<ui::MetasearchDownloadPresentation>(downloads.back().front());
    QVERIFY2(completed->magnetCommitted&&completed->magnetAdmitted,qPrintable(completed->message));
    QTRY_VERIFY_WITH_TIMEOUT(!routerConnections.empty(),10000);
    QCOMPARE(requests.size(),qsizetype{1});
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    auto lease=storage::ProfileLease::acquire(area.path);QVERIFY(lease);
    auto pending=engine::readPendingMagnets(*lease,{},engine::MagnetNetwork::I2p);
    QVERIFY(pending);QCOMPARE(pending->size(),existingOwner?std::size_t{2}:std::size_t{1});
    QVERIFY(std::ranges::any_of(*pending,[&](const auto& row){return row.uri==link.toStdString()&&row.stopped;}));
    if(existingOwner){QVERIFY(std::ranges::any_of(*pending,[&](const auto& row){return row.uri==previous&&row.stopped;}));}
    QCOMPARE(fixture::read(area.path/"downloads.config"),std::string("d9:downloadslee"));
  }
#endif
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
  void findsPublicSubscriptionForStoppedTorrent_data() {
    QTest::addColumn<QByteArray>("networks");
    QTest::addColumn<bool>("singleton");
    QTest::addColumn<int>("bodyDownload");
    QTest::newRow("Public")<<QByteArray("l6:Publice")<<false<<0;
    QTest::newRow("Public-and-I2P")<<QByteArray("l3:I2P6:Publice")<<false<<0;
    QTest::newRow("Public-singleton")<<QByteArray("l6:Publice")<<true<<0;
    QTest::newRow("Public-body")<<QByteArray("l6:Publice")<<false<<1;
    QTest::newRow("Public-body-advertised-peer")<<QByteArray("l6:Publice")<<false<<2;
    QTest::newRow("Public-body-disabled")<<QByteArray("l6:Publice")<<false<<-1;
  }
  void findsPublicSubscriptionForStoppedTorrent() {
    namespace test=search::test;
    namespace profile=owned_i2p_test;
    QFETCH(QByteArray,networks);
    QFETCH(bool,singleton);
    QFETCH(int,bodyDownload);
    profile::Fixture area(true);
    const auto reference=core::Document::parse(profile::read(
        std::filesystem::path(BIGLYBTC_I2P_TEST_KEYS_DIR).parent_path()/"subscription-seed-reference.dat"));
    const auto* generated=reference?reference->find("new"):nullptr;
    QVERIFY(generated&&generated->find("config")&&generated->find("payload"));
    const auto config=core::Document::parse(std::string(generated->find("config")->bytes));
    QVERIFY(config&&config->find("subs")&&config->find("subs")->children.size()==1);
    const auto& original=config->find("subs")->children.front();
    const auto body=generated->find("payload")->bytes;
    const auto seed=search::makeSubscriptionSeed(original,std::string(body),1000);
    QVERIFY(seed&&!seed->anonymous&&seed->presence);
    const std::string singletonUrl="https://feeds.example.invalid/releases.atom";
    const auto id=singleton?QByteArray::fromHex("F54826D28324849F136D"):
        QByteArray::fromHex(QByteArray::fromStdString(seed->fileName).left(20));
    search::SubscriptionAssociationHint association;
    QCOMPARE(id.size(),static_cast<qsizetype>(association.shortId.size()));
    std::ranges::copy(id,association.shortId.begin());
    association.version=singleton?1:seed->presence->version;
    std::optional<std::string> singletonWire;
    if (singleton) {
      singletonWire=std::string(1,'\0')+"d1:!i208e1:vi1e1:xd3:key"+profile::b(singletonUrl)+"4:name12:Release feedee";
    } else if (!bodyDownload) {
      auto row=core::Document::parse(*core::encodeValue(original));
      QVERIFY(row&&row->replaceValue("subscribed","i0e"));
      std::filesystem::create_directory(area.path/"subs");
      profile::write(area.path/"subs"/(id.toHex().toUpper().toStdString()+".biglybt"),body);
      profile::write(area.path/"subscriptions.config","d4:subsl"+row->serialize()+"ee");
    }

    QTcpServer tcp;
    QUdpSocket udp;
    QVERIFY(tcp.listen(QHostAddress::LocalHost,0));
    QVERIFY(udp.bind(QHostAddress::LocalHost,tcp.serverPort()));
    const auto port="i"+std::to_string(tcp.serverPort())+"e";
    auto settings=storage::ConfigFile::load(*area.lease,"biglybt.config");
    QVERIFY(settings);
    auto& document=settings->document();
    for (const auto* key:{"TCP.Listen.Port","UDP.Listen.Port","UDP.NonData.Listen.Port"}) {
      QVERIFY(document.replaceValue(key,port));
    }
    for (const auto* key:{"IPV6 Enable Support","Ip Filter Enabled","PluginInfo.mldht.enabled","Plugin.mldht.enable",
        "Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable","Plugin.DHT Tracker.dhttracker.tracknormalwhenoffline"}) {
      QVERIFY(document.replaceValue(key,"i0e"));
    }
    QVERIFY(document.replaceValue("Plugin.DHT.dht.enabled","i1e"));
    QVERIFY(document.replaceValue("Bind IP","9:127.0.0.1"));
    QVERIFY(document.replaceValue("Enforce Bind IP","i1e"));
    QVERIFY(document.replaceValue("UDP.NonData.Listen.Port.Same","i1e"));
    if (bodyDownload<0) { QVERIFY(document.replaceValue("subscriptions.config.dl_subs_enable","i0e")); }
    QVERIFY(settings->save(*area.lease));
    auto state=core::Document::parse(profile::read(area.state()));
    QVERIFY(state&&state->replaceValue("attributes",profile::dict({{"networks",networks.toStdString()}})));
    profile::write(area.state(),state->serialize());
    test::SubscriptionPublicDht publicDht;
    publicDht.serve(*area.lease,*seed,std::pair{area.hash,association},singletonWire);
    namespace lt=libtorrent;
    QTemporaryDir seeding;
    QTcpServer metainfoOnly;
    std::unique_ptr<lt::session> seeder;
    if (bodyDownload>0) {
      QVERIFY(seeding.isValid());
      lt::error_code error;
      auto metadata=std::make_shared<lt::torrent_info>(lt::span<const char>{seed->metainfo},error,lt::from_span);
      QVERIFY(!error);
      if (!useSubscriptionHash(*metadata,lt::sha1_hash(lt::span<const char>{seed->publicationHash}))) {
        QSKIP("The release subscription hash SDK is unavailable");
      }
      profile::write(std::filesystem::path(seeding.path().toStdU16String())/seed->fileName,body);
      lt::settings_pack network;
      const bool alternateBodyPeer=bodyDownload==2;
      if (alternateBodyPeer) { QVERIFY(metainfoOnly.listen(QHostAddress("127.122.31.1"),publicDht.port())); }
      network.set_str(lt::settings_pack::listen_interfaces,
          "127.122.31.1:"+std::to_string(alternateBodyPeer?0:publicDht.port()));
      network.set_str(lt::settings_pack::outgoing_interfaces,"127.122.31.1");
      for (auto flag:{lt::settings_pack::enable_dht,lt::settings_pack::enable_lsd,lt::settings_pack::enable_upnp,
          lt::settings_pack::enable_natpmp}) { network.set_bool(flag,false); }
      seeder=std::make_unique<lt::session>(std::move(network));
      lt::add_torrent_params parameters;
      parameters.ti=std::move(metadata);
      parameters.save_path=seeding.path().toUtf8().toStdString();
      parameters.flags&=~(lt::torrent_flags::auto_managed|lt::torrent_flags::paused);
      parameters.flags|=lt::torrent_flags::override_trackers|lt::torrent_flags::disable_dht|lt::torrent_flags::disable_pex;
      auto torrent=seeder->add_torrent(std::move(parameters),error);
      QVERIFY(!error&&torrent.is_valid());
      QTRY_VERIFY_WITH_TIMEOUT(seeder->listen_port()&&torrent.status({}).is_seeding,7000);
      if (alternateBodyPeer) {
        QVERIFY(seeder->listen_port()!=publicDht.port());
        QVERIFY(publicDht.advertiseBody(seeder->listen_port()));
      } else { QCOMPARE(seeder->listen_port(),publicDht.port()); }
    }
    area.lease.reset();
    tcp.close();
    udp.close();

    using Bridge=app::SessionBridge;
    using Window=ui::LibraryWindow;
    Bridge bridge;
    QVERIFY(bridge.configureOwnedLoopbackChatTransport());
    Window window;
    window.setOfflinePreview(false);
    QObject::connect(&bridge,&Bridge::columnLayoutSessionReady,&window,&Window::beginColumnLayoutSession);
    QObject::connect(&bridge,&Bridge::busyChanged,&window,&Window::setBusy);
    QObject::connect(&bridge,&Bridge::snapshotReady,&window,&Window::setPresentation);
    QObject::connect(&bridge,&Bridge::subscriptionDiscoveryReady,&window,&Window::setSubscriptionDiscovery);
    QObject::connect(&window,&Window::subscriptionDiscoveryRequested,&bridge,[&](ui::SubscriptionDiscoveryCommand command) {
      const auto key=command.key;
      if (!bridge.findSubscriptions(std::move(command))) { window.refuseSubscriptionDiscovery(key); }
    });
    QObject::connect(&window,&Window::subscribeToDiscoveryRequested,&bridge,[&](ui::SubscriptionDiscoveryKey key,QByteArray sid) {
      if (!bridge.subscribeToDiscovery(key,std::move(sid))) { window.refuseSubscriptionDiscovery(key); }
    });
    QSignalSpy closed(&bridge,&Bridge::sessionClosed);
    QSignalSpy packets(&bridge,&Bridge::subscriptionDiscoveryReady);
    QVERIFY(bridge.openNormal(area.path));
    auto* table=window.findChild<QTableView*>("incomplete-torrents");
    auto* action=window.findChild<QAction*>("classic-find-subscriptions");
    QVERIFY(table&&action);
    window.show();
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&table->model()->rowCount()==1,15000);
    table->selectRow(0);
    table->setCurrentIndex(table->model()->index(0,0));
    QTRY_VERIFY(action->isEnabled());
    action->trigger();
    auto* dialog=window.findChild<QDialog*>("subscription-discovery");
    QVERIFY(dialog);
    auto* matches=dialog->findChild<QListWidget*>("subscription-matches");
    auto* subscribe=dialog->findChild<QPushButton*>("subscribe-discovered");
    auto* status=dialog->findChild<QLabel*>("subscription-search-status");
    QVERIFY(matches&&subscribe&&status);
    if (bodyDownload<0) {
      QTRY_VERIFY_WITH_TIMEOUT(!packets.empty()&&packets.back().front().value<ui::SubscriptionDiscoveryPresentation>()->finished,20000);
      QVERIFY(!subscribe->isEnabled());
      QCOMPARE(matches->count(),0);
      QCOMPARE(publicDht.reads,0U);
      QVERIFY(std::ranges::contains(publicDht.lookups,publicDht.publicationKey));
      QVERIFY(!std::ranges::contains(publicDht.lookups,publicDht.metainfoKey));
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
      QVERIFY(!std::filesystem::exists(area.path/"subscriptions.config"));
      return;
    }
    QTRY_VERIFY2_WITH_TIMEOUT(subscribe->isEnabled(),qPrintable(status->text()),20000);
    QCOMPARE(matches->count(),1);
    QCOMPARE(matches->item(0)->data(Qt::UserRole).toByteArray(),id);
    const auto associationKey=search::subscriptionAssociationDhtKey(area.hash);
    QVERIFY(associationKey&&std::ranges::contains(publicDht.lookups,std::string(associationKey->data(),associationKey->size())));
    QCOMPARE(publicDht.reads,bodyDownload>0?1U:0U);
    if (bodyDownload>0) {
      QVERIFY(std::ranges::contains(publicDht.lookups,publicDht.metainfoKey));
      QCOMPARE(profile::read(area.path/"subs"/(id.toHex().toUpper().toStdString()+".biglybt")),body);
    }
    subscribe->click();
    QTRY_VERIFY_WITH_TIMEOUT(matches->count()==1&&matches->item(0)->data(Qt::UserRole+1).toBool(),5000);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    const auto saved=core::Document::parse(profile::read(area.path/"subscriptions.config"));
    QVERIFY(saved&&saved->find("subs")->children.front().find("subscribed")->integer==1);
    if (singleton) {
      const auto* details=saved->find("subs")->children.front().find("sin_details");
      QVERIFY(details&&details->find("key")&&details->find("key")->bytes==singletonUrl);
    }
    QVERIFY(!std::filesystem::exists(std::filesystem::path(area.payloadDirectory.path().toStdString())/"owned.bin"));
  }
#endif
  void findsAndSubscribesToAnI2pFeed_data() {
    QTest::addColumn<bool>("publicFallback");
    QTest::addColumn<bool>("failedFirstPlatformRequest");
    QTest::addColumn<bool>("stopped");
    QTest::newRow("platform")<<false<<false<<false;
    QTest::newRow("platform-retries-next-id")<<false<<true<<false;
    QTest::newRow("stopped-platform")<<false<<false<<true;
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
    QTest::newRow("public-ddb-fallback")<<true<<false<<false;
    QTest::newRow("stopped-ddb-fallback")<<true<<false<<true;
#endif
  }
  void findsAndSubscribesToAnI2pFeed() {
#if BIGLYBTC_HOST_I2P_OWNER
    namespace test=search::test;
    namespace profile=owned_i2p_test;
    namespace i2p=services::i2p;
    QFETCH(bool,publicFallback);
    QFETCH(bool,failedFirstPlatformRequest);
    QFETCH(bool,stopped);
    if (!i2p::provider::privateOwnerRuntimePin()) { QSKIP("Approved private I2P SDK required"); }
    profile::Fixture area;
    const auto signedReply=test::signedPlatformReply(QString::fromUtf8(BIGLYBTC_I2P_TEST_KEYS_DIR)
        +QStringLiteral("/../subscription-seed-reference.dat"));
    const auto keys=std::filesystem::path(BIGLYBTC_I2P_TEST_KEYS_DIR);
    const auto contactWire=profile::read(keys/"dsa.sender");
    const auto contact=i2p::decodeDestination({reinterpret_cast<const i2p::Byte*>(contactWire.data()),contactWire.size()});
    QVERIFY(contact);
    test::AssociationRouter router(*contact,area.hash,signedReply);
    QVERIFY(router.listen(QHostAddress::LocalHost,0));

    const auto certificate=update::test::generatedCertificate("rpc.biglybt.com","DNS:rpc.biglybt.com");
    const auto previousTls=QSslConfiguration::defaultConfiguration();
    auto configuredTrust=previousTls;
    configuredTrust.setCaCertificates({certificate.certificate});
    QSslConfiguration::setDefaultConfiguration(configuredTrust);
    const auto restoreTrust=qScopeGuard([&] { QSslConfiguration::setDefaultConfiguration(previousTls); });
    auto serverTls=previousTls;
    serverTls.setPeerVerifyMode(QSslSocket::VerifyNone);
    serverTls.setLocalCertificate(certificate.certificate);
    serverTls.setPrivateKey(certificate.key);
    test::LoopbackSocks proxy(serverTls,signedReply.form,
        publicFallback?QByteArray(R"({"replies":[]})"):signedReply.response);
    if (failedFirstPlatformRequest) {
      search::SubscriptionAssociationHint missing{{},signedReply.version,12};
      QVERIFY(missing.shortId!=signedReply.shortId);
      router.prependAssociation(missing);
      proxy.unavailableForm=search::makeSubscriptionPlatformRequest(missing.shortId).form;
    }
    QVERIFY(proxy.listen(QHostAddress::LocalHost,0));

    auto config=storage::ConfigFile::load(*area.lease,"biglybt.config");
    QVERIFY(config);
    auto& document=config->document();
    QVERIFY(document.replaceValue("Plugin.azneti2phelper.azi2phelper.dht.enable","i1e"));
    QVERIFY(document.replaceValue("Plugin.DHT.dht.enabled",publicFallback?"i1e":"i0e"));
    QVERIFY(document.replaceValue("Plugin.mldht.enable","i0e"));
    QVERIFY(document.replaceValue("Plugin.aznettor.ext_tor","i1e"));
    QVERIFY(document.replaceValue("Plugin.aznettor.ext_socks_port","i"+std::to_string(proxy.serverPort())+"e"));
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
    test::SubscriptionPublicDht publicDht;
    std::optional<i2p::ClientIdentity> remote;
    if (publicFallback) {
      QTcpServer tcp;
      QUdpSocket udp;
      QVERIFY(tcp.listen(QHostAddress::LocalHost,0));
      QVERIFY(udp.bind(QHostAddress::LocalHost,tcp.serverPort()));
      const auto port="i"+std::to_string(tcp.serverPort())+"e";
      for (const auto* key:{"TCP.Listen.Port","UDP.Listen.Port","UDP.NonData.Listen.Port"}) {
        QVERIFY(document.replaceValue(key,port));
      }
      for (const auto* key:{"IPV6 Enable Support","Ip Filter Enabled","PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable",
          "Plugin.UPnP.natpmp.enable","Plugin.DHT Tracker.dhttracker.tracknormalwhenoffline"}) {
        QVERIFY(document.replaceValue(key,"i0e"));
      }
      QVERIFY(document.replaceValue("UDP.NonData.Listen.Port.Same","i1e"));
      QVERIFY(document.replaceValue("Bind IP","9:127.0.0.1"));
      QVERIFY(document.replaceValue("Enforce Bind IP","i1e"));
      QVERIFY(document.replaceValue("rcm.random.id","i317e"));
      QVERIFY(document.replaceValue("donations.donated","i1e"));
      publicDht.serve(*area.lease,signedReply.seed);
      const auto secret=profile::read(keys/"dsa.known-test-key");
      auto identity=i2p::makeClientIdentity(contact->wire,i2p::Bytes(256,0x51),
          {reinterpret_cast<const i2p::Byte*>(secret.data()),secret.size()});
      QVERIFY(identity);
      remote=std::move(*identity);
      router.serveSubscriptionBody(*remote,signedReply.seed,signedReply.body);
    }
#endif
    QVERIFY(config->save(*area.lease));
    auto state=core::Document::parse(profile::read(area.state()));
    QVERIFY(state&&state->replaceValue("attributes",profile::dict({
        {"networks","l3:I2Pe"},{"peersources","l3:DHTe"}})));
    profile::write(area.state(),state->serialize());
    if (stopped) {
      auto inventory=core::Document::parse(profile::read(area.path/"downloads.config"));
      const auto* rows=inventory?inventory->find("downloads"):nullptr;
      QVERIFY(rows&&rows->children.size()==1);
      auto row=core::Document::parse(core::encodeValue(rows->children.front()).value());
      QVERIFY(row&&row->replaceValue("state","i70e")&&inventory->replaceValue("downloads","l"+row->serialize()+"e"));
      profile::write(area.path/"downloads.config",inventory->serialize());
    }
    area.lease.reset();

    using Bridge=app::SessionBridge;
    using Window=ui::LibraryWindow;
    auto options=router.options();
    options.publicCoexistence=publicFallback;
    Bridge bridge(nullptr,{},{},{},options);
    if (publicFallback) { QVERIFY(bridge.configureOwnedLoopbackChatTransport()); }
    bool bodyDelivered=false;
    QTimer bodyPump;
    if (publicFallback) {
      QObject::connect(&bodyPump,&QTimer::timeout,&router,[&] {
        bodyDelivered=router.pumpBody()||bodyDelivered;
      });
      bodyPump.start(20);
    }
    Window window;
    window.setOfflinePreview(false);
    QObject::connect(&bridge,&Bridge::columnLayoutSessionReady,&window,&Window::beginColumnLayoutSession);
    QObject::connect(&bridge,&Bridge::busyChanged,&window,&Window::setBusy);
    QObject::connect(&bridge,&Bridge::snapshotReady,&window,&Window::setPresentation);
    QObject::connect(&bridge,&Bridge::subscriptionDiscoveryReady,&window,&Window::setSubscriptionDiscovery);
    QObject::connect(&window,&Window::subscriptionDiscoveryRequested,&bridge,[&](ui::SubscriptionDiscoveryCommand command) {
      const auto key=command.key;
      if (!bridge.findSubscriptions(std::move(command))) { window.refuseSubscriptionDiscovery(key); }
    });
    QObject::connect(&window,&Window::subscribeToDiscoveryRequested,&bridge,[&](ui::SubscriptionDiscoveryKey key,QByteArray sid) {
      if (!bridge.subscribeToDiscovery(key,std::move(sid))) { window.refuseSubscriptionDiscovery(key); }
    });
    QSignalSpy messages(&bridge,&Bridge::messageReady);
    QSignalSpy packets(&bridge,&Bridge::subscriptionDiscoveryReady);
    QSignalSpy closed(&bridge,&Bridge::sessionClosed);
    const auto context=[&] {
      QStringList details{router.failure,QStringLiteral("I2P lookups %1, SOCKS connections %2, HTTPS requests %3")
          .arg(router.lookups).arg(proxy.destinations.size()).arg(proxy.requests.size())};
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
      if (publicFallback) {
        details.push_back(QStringLiteral("Public DHT reads %1, Public DDB transfers %2, I2P seed lookups %3")
            .arg(publicDht.lookups.size()).arg(publicDht.reads).arg(router.bodyLookups));
        details.push_back(publicDht.failure);
      }
#endif
      for (const auto& notice:messages) { details.push_back(notice.front().toString()); }
      for (const auto& packet:packets) {
        if (auto value=qvariant_cast<ui::SubscriptionDiscoveryPresentation>(packet.front())) { details.push_back(value->status); }
      }
      return details.join(u'\n');
    };
    QVERIFY(bridge.openNormal(area.path));
    auto* table=window.findChild<QTableView*>("incomplete-torrents");
    auto* action=window.findChild<QAction*>("classic-find-subscriptions");
    QVERIFY(table&&action);
    window.show();
    QTRY_VERIFY2_WITH_TIMEOUT(!bridge.busy()&&table->model()->rowCount()==1,qPrintable(context()),15000);
    table->setCurrentIndex(table->model()->index(0,0));
    table->selectRow(0);
    QTRY_VERIFY2_WITH_TIMEOUT(action->isEnabled(),qPrintable(context()),15000);
    action->trigger();
    auto* dialog=window.findChild<QDialog*>("subscription-discovery");
    QVERIFY(dialog);
    auto* list=dialog->findChild<QListWidget*>("subscription-matches");
    auto* subscribe=dialog->findChild<QPushButton*>("subscribe-discovered");
    QVERIFY(list&&subscribe&&!subscribe->isEnabled());
    QTRY_VERIFY2_WITH_TIMEOUT(subscribe->isEnabled(),qPrintable(context()),25000);
    QCOMPARE(router.lookups,1U);
#ifdef BIGLYBTC_TEST_PUBLIC_SUBSCRIPTION_DDB
    if (publicFallback) {
      QVERIFY2(bodyDelivered,qPrintable(context()));
      QVERIFY(router.bodyLookups>0);
      QCOMPARE(publicDht.reads,1U);
      QVERIFY(publicDht.failure.isEmpty());
      QVERIFY(std::ranges::contains(publicDht.lookups,publicDht.publicationKey));
      QVERIFY(std::ranges::contains(publicDht.lookups,publicDht.metainfoKey));
      const auto privateKey=search::subscriptionAssociationDhtKey(area.hash);
      QVERIFY(privateKey);
      QVERIFY(!std::ranges::contains(publicDht.lookups,std::string(privateKey->data(),privateKey->size())));
    }
#endif
    const auto platformRequests=failedFirstPlatformRequest?2:1;
    QCOMPARE(proxy.destinations,QList<QByteArray>(platformRequests,"rpc.biglybt.com:443"));
    QCOMPARE(proxy.requests.size(),platformRequests);
    if (failedFirstPlatformRequest) { QVERIFY(proxy.requests.front().endsWith(proxy.unavailableForm)); }
    QVERIFY(proxy.requests.back().endsWith(signedReply.form));
    QCOMPARE(list->count(),1);
    const auto id=QByteArray(signedReply.shortId.data(),signedReply.shortId.size());
    QCOMPARE(list->item(0)->data(Qt::UserRole).toByteArray(),id);
    QVERIFY(!list->item(0)->data(Qt::UserRole+1).toBool());
    subscribe->click();
    QTRY_VERIFY_WITH_TIMEOUT(list->count()==1&&list->item(0)->data(Qt::UserRole+1).toBool(),5000);
    QVERIFY(!subscribe->isEnabled());
    QVERIFY(router.failure.isEmpty());
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    const auto readback=core::Document::parse(profile::read(area.path/"subscriptions.config"));
    const auto* registry=readback?readback->find("subs"):nullptr;
    QVERIFY(registry&&registry->children.size()==1);
    const auto& saved=registry->children.front();
    QVERIFY(saved.find("subscribed")&&saved.find("subscribed")->integer==1);
    QCOMPARE(profile::read(area.path/"subs"/(id.toHex().toUpper().toStdString()+".biglybt")),signedReply.body);
    if (stopped) {
      const auto inventory=core::Document::parse(profile::read(area.path/"downloads.config"));
      QVERIFY(inventory);
      const auto library=core::readLibrary(*inventory);
      QVERIFY(library&&library->downloads.size()==1);
      QCOMPARE(library->downloads.front().startup,core::StartupState::Stopped);
      QVERIFY(!std::filesystem::exists(std::filesystem::path(area.payloadDirectory.path().toStdU16String())/"owned.bin"));
    }
#else
    QSKIP("The original I2P discovery owner is unavailable");
#endif
  }

// Included in the actual Host test's private slots. No Mode/grant/factory hook.
  void normalProfileBootstrapsIdentityOnly_data(){
    QTest::addColumn<bool>("coexist");QTest::newRow("pure-normal")<<false;QTest::newRow("mixed-normal")<<true;
  }
  void normalProfileBootstrapsIdentityOnly(){
    QFETCH(bool,coexist);
    if(coexist&&!engine::PersistentSession::mixedNetworksAvailable()){QSKIP("Actual qualified mixed role unavailable");}
    namespace test=owned_i2p_test;test::Fixture f;
    auto inventory=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(inventory);auto library=core::readLibrary(*inventory);QVERIFY(library);
    auto row=core::Document::parse(core::encodeValue(inventory->find("downloads")->children[0]).value());QVERIFY(row&&row->replaceValue("state","i70e"));QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(f.path/"downloads.config",inventory->serialize());
    auto config=core::Document::parse(test::read(f.path/"biglybt.config"));QVERIFY(config);
    for(const auto* key:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Peer Source Selection Default.Tracker","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){QVERIFY(config->replaceValue(key,"i0e"));}
    if (coexist) { QVERIFY(config->replaceValue("rcm.random.id","i317e")); }
    QVERIFY(config->replaceValue("Bind IP",test::b("127.0.0.1")));QVERIFY(config->replaceValue("Enforce Bind IP","i1e"));test::write(f.path/"biglybt.config",config->serialize());
    const auto beforeConfig=test::read(f.path/"biglybt.config"),beforeState=test::read(f.state());
    const auto payload=std::filesystem::path(f.payloadDirectory.path().toStdString())/"owned.bin";QVERIFY(!std::filesystem::exists(payload));
    QVERIFY(std::filesystem::remove(f.key));f.lease.reset();QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);
    app::I2pServiceOptions options;options.routerPort=router.serverPort();options.publicCoexistence=coexist;app::SessionBridge bridge(nullptr,{},{},{},options);
    QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),packets(&bridge,&app::SessionBridge::i2pReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty(),10000);
    const bool supported=app::OwnedI2pService::available();QCOMPARE(std::filesystem::exists(f.key),supported);QCOMPARE(std::filesystem::exists(f.key.parent_path()/"dht1.config"),supported);
    if(supported){struct stat st{};QVERIFY(::stat(f.key.c_str(),&st)==0);QCOMPARE(st.st_mode&07777,mode_t(0600));const auto key=test::read(f.key),properties=test::read(f.key.parent_path()/"dht1.config");QVERIFY(!key.empty()&&!properties.empty());
      if(coexist){QVERIFY(std::filesystem::exists(f.key.parent_path()/"dest_key.dat"));QVERIFY(std::filesystem::exists(f.key.parent_path()/"dht.config"));QVERIFY(test::read(f.key.parent_path()/"dest_key.dat")!=key);}
      QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());
      const auto old=st;QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.count()==2,10000);
      QVERIFY(::stat(f.key.c_str(),&st)==0);QCOMPARE(st.st_ino,old.st_ino);QCOMPARE(st.st_mtim.tv_sec,old.st_mtim.tv_sec);QCOMPARE(st.st_mtim.tv_nsec,old.st_mtim.tv_nsec);QCOMPARE(test::read(f.key),key);QCOMPARE(test::read(f.key.parent_path()/"dht1.config"),properties);
    }
    for(const auto& signal:packets){const auto packet=qvariant_cast<ui::I2pPresentation>(signal[0]);QVERIFY(packet);QVERIFY(packet->torrents.empty());QCOMPARE(packet->trackerAnnounces,quint64(0));}
    for(const auto& signal:snapshots){const auto snapshot=qvariant_cast<ui::Presentation>(signal[0]);QVERIFY(snapshot);for(const auto& item:snapshot->items){QCOMPARE(item.providerAdmission,quint64(0));QCOMPARE(item.providerGeneration,quint64(0));}}
    QCOMPARE(connections.count(),0);QCOMPARE(test::read(f.path/"biglybt.config"),beforeConfig);QCOMPARE(test::read(f.state()),beforeState);QVERIFY(!std::filesystem::exists(payload));
    const auto expected=closed.count()+1;QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),expected,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());auto lease=storage::ProfileLease::acquire(f.path);QVERIFY(lease);
  }
  void previewDisabledAndPendingBootstrapNeverClaimAReadyOwner_data(){
    QTest::addColumn<int>("kind");for(int kind=0;kind<5;++kind){QTest::newRow(std::to_string(kind).c_str())<<kind;}
  }
  void previewDisabledAndPendingBootstrapNeverClaimAReadyOwner(){
    QFETCH(int,kind);namespace test=owned_i2p_test;test::Fixture f;
    auto inventory=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(inventory);auto row=core::Document::parse(core::encodeValue(inventory->find("downloads")->children[0]).value());QVERIFY(row&&row->replaceValue("state","i70e"));QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(f.path/"downloads.config",inventory->serialize());
    if(kind>0&&kind<4){auto config=core::Document::parse(test::read(f.path/"biglybt.config"));QVERIFY(config);const char* key=kind==1?"PluginInfo.azneti2phelper.enabled":kind==2?"Plugin.azneti2phelper.enable":"Plugin.azneti2phelper.azi2phelper.pure.enabled";QVERIFY(config->replaceValue(key,"i0e"));test::write(f.path/"biglybt.config",config->serialize());}
    QVERIFY(std::filesystem::remove(f.key));const auto marker=f.key.parent_path()/".BiglyBTC.i2p-bootstrap1";
    if(kind==4){test::write(marker,"preserved incomplete bootstrap");QVERIFY(::chmod(marker.c_str(),0600)==0);}
    const auto config=test::read(f.path/"biglybt.config"),state=test::read(f.state());f.lease.reset();QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);
    app::I2pServiceOptions options;options.routerPort=router.serverPort();app::SessionBridge bridge(nullptr,{},{},{},options);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),packets(&bridge,&app::SessionBridge::i2pReady),messages(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(kind==0?bridge.open(f.path,0):bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty(),10000);
    QVERIFY(!std::filesystem::exists(f.key));QVERIFY(!std::filesystem::exists(f.key.parent_path()/"dht1.config"));QCOMPARE(connections.count(),0);QCOMPARE(test::read(f.path/"biglybt.config"),config);QCOMPARE(test::read(f.state()),state);
    if(kind==4&&app::OwnedI2pService::available()){QVERIFY(!packets.empty());const auto packet=qvariant_cast<ui::I2pPresentation>(packets.last()[0]);QVERIFY(packet);QVERIFY(packet->state.contains(QStringLiteral("review")));QVERIFY(!packet->failure.isEmpty());QCOMPARE(test::read(marker),std::string("preserved incomplete bootstrap"));}
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());auto lease=storage::ProfileLease::acquire(f.path);QVERIFY(lease);
  }
  void cancelledNormalBootstrapJoinsAndNeverStartsAnOwner(){
    namespace test=owned_i2p_test;test::Fixture f;test::write(f.path/"downloads.config","d9:downloadslee");QVERIFY(std::filesystem::remove(f.key));f.lease.reset();
    QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);app::I2pServiceOptions options;options.routerPort=router.serverPort();app::SessionBridge bridge(nullptr,{},{},{},options);QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(f.path));bridge.cancel();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);QCOMPARE(connections.count(),0);
    if(std::filesystem::exists(f.key)){QVERIFY(std::filesystem::exists(f.key.parent_path()/"dht1.config")||std::filesystem::exists(f.key.parent_path()/".BiglyBTC.i2p-bootstrap1"));}
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());auto lease=storage::ProfileLease::acquire(f.path);QVERIFY(lease);
  }
  void laterKeyLossRefusesActualStartWithoutRegeneratingIdentity(){
#if BIGLYBTC_HOST_I2P_OWNER
    namespace test=owned_i2p_test;test::Fixture f;auto inventory=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(inventory);auto row=core::Document::parse(core::encodeValue(inventory->find("downloads")->children[0]).value());QVERIFY(row&&row->replaceValue("state","i70e"));QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(f.path/"downloads.config",inventory->serialize());
    QVERIFY(std::filesystem::remove(f.key));f.lease.reset();QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);app::I2pServiceOptions options;options.routerPort=router.serverPort();app::SessionBridge bridge(nullptr,{},{},{},options);
    QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),messages(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&!snapshots.empty(),10000);QVERIFY(std::filesystem::exists(f.key));const auto properties=test::read(f.key.parent_path()/"dht1.config"),state=test::read(f.state());QVERIFY(std::filesystem::remove(f.key));
    const auto snapshot=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(snapshot&&!snapshot->items.empty());const auto item=std::find_if(snapshot->items.begin(),snapshot->items.end(),[&](const auto& value){return value.hash==QString::fromStdString(f.hash.hex());});QVERIFY(item!=snapshot->items.end());
    QVERIFY(bridge.downloadAction({ui::Target{item->hash,snapshot->revision}},core::DownloadAction::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);
    QVERIFY(std::any_of(messages.begin(),messages.end(),[](const auto& signal){return signal[0].toString().contains(QStringLiteral("identity"),Qt::CaseInsensitive);}));
    const auto saved=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(saved);const auto library=core::readLibrary(*saved);QVERIFY(library&&!library->downloads.empty());QVERIFY(library->downloads[0].startup!=core::StartupState::Stopped);
    QVERIFY(!std::filesystem::exists(f.key));QCOMPARE(test::read(f.key.parent_path()/"dht1.config"),properties);QCOMPARE(test::read(f.state()),state);QCOMPARE(connections.count(),0);
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());auto lease=storage::ProfileLease::acquire(f.path);QVERIFY(lease);
#else
    QSKIP("Actual optional owner is unavailable; stock refusal is covered separately");
#endif
  }

  void pendingBootstrapDoesNotBlockTheOtherSelectedIdentity_data(){
    QTest::addColumn<bool>("pendingPure");
    QTest::newRow("pending-pure-valid-mixed")<<true;
    QTest::newRow("pending-mixed-valid-pure")<<false;
  }
  void pendingBootstrapDoesNotBlockTheOtherSelectedIdentity(){
#if BIGLYBTC_HOST_I2P_OWNER
    QFETCH(bool,pendingPure);
    if(!app::OwnedI2pService::available()||!engine::PersistentSession::mixedNetworksAvailable()){QSKIP("Actual qualified coexistence roles unavailable");}
    namespace test=owned_i2p_test;test::Fixture f;
    auto inventory=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(inventory);
    auto row=core::Document::parse(core::encodeValue(inventory->find("downloads")->children[0]).value());QVERIFY(row&&row->replaceValue("state","i70e"));
    QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(f.path/"downloads.config",inventory->serialize());
    if(pendingPure){auto state=core::Document::parse(test::read(f.state()));QVERIFY(state);QVERIFY(state->replaceValue("attributes",test::dict({{"networks","l6:Public3:I2Pe"},{"peersources","l7:Trackere"}})));test::write(f.state(),state->serialize());}
    auto config=core::Document::parse(test::read(f.path/"biglybt.config"));QVERIFY(config);
    for(const auto* key:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Peer Source Selection Default.Tracker","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){QVERIFY(config->replaceValue(key,"i0e"));}
    QVERIFY(config->replaceValue("rcm.random.id","i317e"));
    QVERIFY(config->replaceValue("Bind IP",test::b("127.0.0.1")));QVERIFY(config->replaceValue("Enforce Bind IP","i1e"));test::write(f.path/"biglybt.config",config->serialize());
    const auto beforeConfig=config->serialize(),beforeState=test::read(f.state()),beforeInventory=test::read(f.path/"downloads.config");
    const auto directory=f.key.parent_path();QVERIFY(std::filesystem::remove(f.key));f.lease.reset();
    QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);
    app::I2pServiceOptions options;options.routerPort=router.serverPort();options.publicCoexistence=true;app::SessionBridge bridge(nullptr,{},{},{},options);
    QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),packets(&bridge,&app::SessionBridge::i2pReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    // Both identities come from the actual startup producer, not a test key setter.
    QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.count()==1,10000);
    for(const auto* name:{"dest_key.dat","dest_key1.dat","dht.config","dht1.config"}){QVERIFY(std::filesystem::exists(directory/name));}
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());
    const std::string pendingSuffix=pendingPure?"1":"",healthySuffix=pendingPure?"":"1";
    const auto pendingKey=directory/("dest_key"+pendingSuffix+".dat"),pendingConfig=directory/("dht"+pendingSuffix+".config");
    const auto oldKey=test::read(pendingKey),oldProperties=test::read(pendingConfig);struct stat oldKeyStat{};QVERIFY(::stat(pendingKey.c_str(),&oldKeyStat)==0);
    const auto healthyKey=directory/("dest_key"+healthySuffix+".dat"),healthyConfig=directory/("dht"+healthySuffix+".config");
    QVERIFY(std::filesystem::remove(healthyKey));QVERIFY(std::filesystem::remove(healthyConfig));
    const auto marker=directory/(".BiglyBTC.i2p-bootstrap"+pendingSuffix);const std::string markerBytes="preserved independent-index review";
    test::write(marker,markerBytes);QVERIFY(::chmod(marker.c_str(),0600)==0);const auto markerTime=std::filesystem::last_write_time(marker);
    const auto firstPackets=packets.count();QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.count()==2,10000);
    // A Pure error comes first in the producer loop; Mixed must still be created.
    // The converse proves a later Mixed error does not discard the valid Pure work.
    QVERIFY(std::filesystem::exists(healthyKey));QVERIFY(std::filesystem::exists(healthyConfig));
    QVERIFY(!std::filesystem::exists(directory/(".BiglyBTC.i2p-bootstrap"+healthySuffix)));
    QVERIFY(test::read(pendingKey)==oldKey);QVERIFY(test::read(pendingConfig)==oldProperties);QCOMPARE(test::read(marker),markerBytes);QVERIFY(std::filesystem::last_write_time(marker)==markerTime);
    struct stat afterKeyStat{};QVERIFY(::stat(pendingKey.c_str(),&afterKeyStat)==0);QCOMPARE(afterKeyStat.st_ino,oldKeyStat.st_ino);QCOMPARE(afterKeyStat.st_mtim.tv_sec,oldKeyStat.st_mtim.tv_sec);QCOMPARE(afterKeyStat.st_mtim.tv_nsec,oldKeyStat.st_mtim.tv_nsec);
    QVERIFY(packets.count()>firstPackets);const auto review=qvariant_cast<ui::I2pPresentation>(packets.last()[0]);QVERIFY(review);QVERIFY(review->failure.contains(pendingPure?QStringLiteral("Pure I2P: "):QStringLiteral("Mixed I2P: ")));
    QCOMPARE(test::read(f.path/"biglybt.config"),beforeConfig);QCOMPARE(test::read(f.path/"downloads.config"),beforeInventory);QCOMPARE(test::read(f.state()),beforeState);QCOMPARE(connections.count(),0);
    QVERIFY(!std::filesystem::exists(std::filesystem::path(f.payloadDirectory.path().toStdString())/"owned.bin"));
    // Actual explicit Start must reach the unaffected route's I2CP channel. This
    // checks the later factory latch too; the loopback peer sends no fake reply.
    QVERIFY(!snapshots.empty());const auto snapshot=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(snapshot);
    const auto selected=std::find_if(snapshot->items.begin(),snapshot->items.end(),[&](const auto& item){return item.hash==QString::fromStdString(f.hash.hex());});QVERIFY(selected!=snapshot->items.end());
    QVERIFY(bridge.downloadAction({ui::Target{selected->hash,snapshot->revision}},core::DownloadAction::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&connections.count()>0,10000);
    QVERIFY(test::read(pendingKey)==oldKey);QVERIFY(test::read(pendingConfig)==oldProperties);QCOMPARE(test::read(marker),markerBytes);
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),2,15000);QVERIFY(closed.last()[1].toBool()&&closed.last()[2].toBool());
    auto held=storage::ProfileLease::acquire(f.path);QVERIFY(held);
#else
    QSKIP("Actual optional owner is unavailable; stock refusal remains covered separately");
#endif
  }
  void originalDiscoveryPortBoundary_data(){
    QTest::addColumn<bool>("mixed");QTest::addColumn<bool>("saved");QTest::addColumn<quint16>("port");
    for(bool mixed:{false,true}){for(bool saved:{false,true}){for(quint16 port:{quint16(0),quint16(1),quint16(65533),quint16(65534),quint16(65535)}){
      const auto label=QByteArray::number(port)+(mixed?"-mixed":"-pure")+(saved?"-saved":"-explicit");QTest::newRow(label.constData())<<mixed<<saved<<port;
    }}}
  }
  void originalDiscoveryPortBoundary(){
#if BIGLYBTC_HOST_I2P_OWNER
    QFETCH(bool,mixed);QFETCH(bool,saved);QFETCH(quint16,port);namespace dht=services::i2p::dht;owned_i2p_test::Fixture f;
    const auto config=owned_i2p_test::read(f.path/"biglybt.config");services::i2p::Hash hash{};hash.fill(0x35);
    const auto id=dht::makeNodeId(hash,65534,services::i2p::Bytes(14,0x21));QVERIFY(id);app::I2pServiceOptions options;
    app::I2pDiscoveryOptions hints;hints.queryPort=port;hints.nodeId=*id;app::I2pDiscoverySeed seed;seed.queryPort=65534;seed.nodeId=*id;seed.destinationHash=hash;hints.seeds.push_back(seed);
    const auto path=f.key.parent_path()/(mixed?"dht.config":"dht1.config");std::string original;
    if(saved){
      std::string encoded;unsigned accumulator=0,bits=0;for(const auto byte:*id){accumulator=(accumulator<<8)|byte;bits+=8;while(bits>=5){bits-=5;encoded+="abcdefghijklmnopqrstuvwxyz234567"[(accumulator>>bits)&31U];}}
      QCOMPARE(encoded.size(),std::size_t{32});original="# original untouched properties\nport="+std::to_string(port)+"\nnid="+encoded+"\nfuture.plugin.data=unchanged\n";owned_i2p_test::write(path,original);
    }else{options.discovery=hints;}
    const auto result=app::readI2pDiscoveryOptions(*f.lease,mixed,options);const bool valid=port>0&&port<65535;
    QCOMPARE(result.has_value(),valid);if(valid){QVERIFY(result->has_value());QCOMPARE((**result).queryPort,port);QCOMPARE((**result).localId,*id);QVERIFY(!(**result).inbound);}
    QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);if(saved){QCOMPARE(owned_i2p_test::read(path),original);}
#else
    QSKIP("The optional original I2P discovery owner is disabled in this stock build");
#endif
  }
  void explicitInboundDiscoveryPolicyRemainsSourceGatedAndHonoursSavedDisable(){
#if BIGLYBTC_HOST_I2P_OWNER
    namespace dht=services::i2p::dht;
    for(bool mixed:{false,true}){owned_i2p_test::Fixture f;services::i2p::Hash hash{};hash.fill(0x35);const auto id=dht::makeNodeId(hash,65534,services::i2p::Bytes(14,0x21));QVERIFY(id);
      app::I2pServiceOptions options;options.discovery.emplace();options.discovery->queryPort=65534;options.discovery->inbound=true;options.discovery->inboundSleeping=true;options.discovery->inboundSuspended=true;
      app::I2pDiscoverySeed seed;seed.queryPort=65534;seed.nodeId=*id;seed.destinationHash=hash;options.discovery->seeds.push_back(seed);
      const auto config=owned_i2p_test::read(f.path/"biglybt.config");auto read=app::readI2pDiscoveryOptions(*f.lease,mixed,options);QVERIFY(read&&read->has_value());QVERIFY((**read).inbound&&(**read).inboundSleeping&&(**read).inboundSuspended);QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);
      auto file=storage::ConfigFile::load(*f.lease,"biglybt.config");QVERIFY(file);QVERIFY(file->document().replaceValue("Plugin.azneti2phelper.azi2phelper.dht.enable","i0e"));QVERIFY(file->save(*f.lease));const auto disabled=owned_i2p_test::read(f.path/"biglybt.config");read=app::readI2pDiscoveryOptions(*f.lease,mixed,options);QVERIFY(read&&!read->has_value());QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),disabled);
    }
#else
    QSKIP("The optional original I2P discovery owner is disabled in this stock build");
#endif
  }
  void mixedPublicationReadsOnlyTheMixedAzureusContacts() {
#if BIGLYBTC_HOST_I2P_OWNER
    namespace dht=services::i2p::dht;
    namespace test=owned_i2p_test;
    test::Fixture fixture;
    auto config=core::Document::parse(test::read(fixture.path/"biglybt.config"));
    QVERIFY(config);
    const auto discovery=app::readI2pDiscoveryOptions(*fixture.lease,false,{});
    QVERIFY(discovery&&*discovery);
    const auto helper=fixture.key.parent_path();
    const auto mixed=helper/"dhtdata_az";
    const auto pure=helper/"dhtdata_az1";
    std::filesystem::create_directories(mixed);
    std::filesystem::create_directories(pure);
    auto contact=(**discovery).seeds.front();
    contact.destination.reset();
    contact.hash.fill(0x75);
    contact.port=20124;
    const auto node=dht::makeNodeId(contact.hash,contact.port,services::i2p::Bytes(14,0x32));
    QVERIFY(node);
    contact.id=*node;
    const std::array rows{dht::SavedContact{contact,30,1,4}};
    const auto bytes=dht::encodeSavedContacts(rows);
    QVERIFY(bytes);
    const std::string original(bytes->begin(),bytes->end());
    test::write(pure/"contacts.dat",original);
    auto routes=app::readMixedI2pPublicationOptions(*fixture.lease,*config,**discovery);
    QVERIFY(routes&&routes->seeds.size()==1&&routes->seeds.front().hash!=contact.hash);
    test::write(mixed/"contacts.saving",original);
    routes=app::readMixedI2pPublicationOptions(*fixture.lease,*config,**discovery);
    QVERIFY(routes&&routes->seeds.size()==1&&routes->seeds.front().hash==contact.hash);
    QVERIFY(!routes->inbound&&!routes->routingMaintenance);
    QVERIFY(!std::filesystem::exists(mixed/"contacts.dat"));
    QCOMPARE(test::read(mixed/"contacts.saving"),original);
    QVERIFY(config->replaceValue("Plugin.azneti2phelper.azi2phelper.mix.enabled","i0e"));
    QVERIFY(!app::readMixedI2pPublicationOptions(*fixture.lease,*config,**discovery));
#else
    QSKIP("The optional original I2P discovery owner is disabled in this stock build");
#endif
  }
  void pendingMixedSamAcceptFailurePreservesActualPublicAdmission(){
#if !BIGLYBTC_TEST_MIXED_ACCEPT_SDK
    QSKIP("Mixed SDK header unavailable");
#else
    namespace test=owned_i2p_test;namespace sam=services::i2p::provider;namespace lt=libtorrent;
    if(!engine::PersistentSession::mixedNetworksAvailable()){QSKIP("Qualified mixed SDK unavailable");}
    test::Fixture f;const auto key=f.key.parent_path()/"dest_key.dat";test::write(key,test::read(f.key));QVERIFY(::chmod(key.c_str(),0600)==0);
    auto state=core::Document::parse(test::read(f.state()));QVERIFY(state);QVERIFY(state->replaceValue("attributes",test::dict({{"networks","l6:Public3:I2Pe"},{"peersources","l7:Trackere"}})));test::write(f.state(),state->serialize());
    auto anchor=sam::ProfileSource::createMixedSession(*f.lease);QVERIFY(anchor);auto child=(*anchor)->prepareMixedChild(f.hash);QVERIFY(child);
    auto made=engine::PersistentSession::create({9411,9412,9413});QVERIFY(made);auto owner=std::move(*made);
    const auto cleanup=qScopeGuard([&]{static_cast<void>(owner->close(std::chrono::steady_clock::now()+std::chrono::seconds{2}));});
    core::QueuePolicy queue;queue.maximumDownloads=1;queue.maximumActive=1;queue.minimumDownloads=0;
    QVERIFY(owner->configureNetwork(engine::NetworkPolicy{}));QVERIFY(owner->configureQueuePolicy(queue));QVERIFY(owner->configureExternalQueue(true));QVERIFY(owner->configureMixedNetworks());
    QVERIFY(owner->configureSourcePublication([&](const core::TorrentHash& hash,const auto& operation){return (*anchor)->publish(hash,operation);},[&](const auto& operation){return (*anchor)->publishPositions(operation);}));
    QVERIFY(owner->configureMixedSourceBinding([&](const auto& source){return (*child)->bindMixedManaged(source);}));
    QVERIFY(owner->startIdle(*f.lease));QVERIFY(owner->startManaged(*f.lease,{.hash=f.hash,.queued=true,.mixedNetworks=true}));
    const auto checked=[&]{static_cast<void>(owner->poll());const auto rows=owner->managedDownloads();return rows.size()==1&&rows.front().checked;};QTRY_VERIFY_WITH_TIMEOUT(checked(),5000);
    auto managed=owner->mixedSource(f.hash);QVERIFY(managed);auto transport=owner->mixedTransport();QVERIFY(transport);
    const auto initial=owner->externalQueueSnapshot();QVERIFY(initial);QCOMPARE(initial->rows.size(),std::size_t{1});const auto binding=initial->rows.front().binding;
    QTcpServer server;QVERIFY(server.listen(QHostAddress::LocalHost,0));QPointer<QTcpSocket> control,accept;
    unsigned connections=0,hellos=0,created=0,named=0,accepts=0;QString protocolFailure;
    lt::BiglybtcMixedI2pTransportPolicyV1 policy;policy.generation=71;policy.bridge_port=server.serverPort();policy.peer_port=6881;policy.local_peer_port=6881;
    // Generated fixture capability/mask, never a user profile secret or I2CP proof.
    policy.capability.fill(0xd3);for(std::size_t i=0;i<policy.peer_id_mask.size();++i){policy.peer_id_mask[i]=static_cast<unsigned char>(i+1);}
    const auto& destination=(*anchor)->destination().hash;std::copy(destination.begin(),destination.end(),policy.public_destination_hash.begin());
    const auto capability=QByteArray(reinterpret_cast<const char*>(policy.capability.data()),static_cast<qsizetype>(policy.capability.size())).toHex();
    const auto publicHash=QByteArray(reinterpret_cast<const char*>(policy.public_destination_hash.data()),static_cast<qsizetype>(policy.public_destination_hash.size())).toHex();
    const auto consume=[&](QTcpSocket* socket){
      if(socket->bytesAvailable()>2048){protocolFailure="Generated SAM input bound";socket->abort();return;}
      while(socket->canReadLine()){
        const auto line=socket->readLine(2049);QByteArray reply;
        if(line=="HELLO VERSION MIN=3.1 MAX=3.1 BIGLYBTC_OWNER="+capability+" GENERATION=71\n"){
          ++hellos;reply="HELLO REPLY RESULT=OK VERSION=3.1\n";
        }else if(line.startsWith("SESSION CREATE STYLE=STREAM ID=")&&line.endsWith(" DESTINATION=BIGLYBTC_OWNED PUBLIC_HASH="+publicHash+"\n")&&!control){
          control=socket;++created;reply="SESSION STATUS RESULT=OK DESTINATION=AAAA\n";
        }else if(socket==control&&line=="NAMING LOOKUP NAME=ME PURPOSE=CONTROL TO_PORT=0 FROM_PORT=0\n"){
          ++named;reply="NAMING REPLY RESULT=OK NAME=ME VALUE=AAAA\n";
        }else if(socket!=control&&line.startsWith("STREAM ACCEPT ID=")&&line.endsWith(" PURPOSE=PEER TO_PORT=6881 FROM_PORT=6881\n")&&(!accept||accept->state()==QAbstractSocket::UnconnectedState)){
          accept=socket;++accepts;reply="STREAM STATUS RESULT=OK\n";
        }else{protocolFailure="Unexpected generated SAM command";socket->abort();return;}
        if(socket->write(reply)!=reply.size()){protocolFailure="Generated SAM reply write";socket->abort();return;}
      }
    };
    QObject::connect(&server,&QTcpServer::newConnection,&server,[&]{while(server.hasPendingConnections()){
      auto* socket=server.nextPendingConnection();++connections;
      if(connections>3||socket->peerAddress()!=QHostAddress::LocalHost||socket->localAddress()!=QHostAddress::LocalHost){protocolFailure="Generated SAM connection bound";socket->abort();continue;}
      socket->setReadBufferSize(2048);QObject::connect(socket,&QTcpSocket::readyRead,&server,[&,socket]{consume(socket);});consume(socket);
    }});
    QVERIFY((*transport)->configure(policy));QVERIFY((*transport)->admit(**managed,policy.generation,901));
    QTRY_VERIFY_WITH_TIMEOUT(accept&&accept->bytesToWrite()==0,5000);QVERIFY2(protocolFailure.isEmpty(),qPrintable(protocolFailure));QVERIFY(control&&control->state()==QAbstractSocket::ConnectedState);
    QCOMPARE(connections,2u);QCOMPARE(hellos,2u);QCOMPARE(created,1u);QCOMPARE(named,1u);QCOMPARE(accepts,1u);
    // Real SDK pending ACCEPT receives EOF while its current context/control,
    // real Native torrent and route remain installed. No120s wait or router.
    const auto firstAccept=accept;accept->disconnectFromHost();bool pollFailed=false;
    const auto observed=[&]{if(!owner->poll()){pollFailed=true;}return owner->lastListenerFailure().has_value();};QTRY_VERIFY_WITH_TIMEOUT(observed(),3000);
    const auto witness=owner->lastListenerFailure();QVERIFY(witness);QVERIFY(witness->sequence>0);QCOMPARE(witness->socketType,static_cast<int>(lt::socket_type_t::i2p));QCOMPARE(witness->operation,static_cast<int>(lt::operation_t::sock_accept));QVERIFY(witness->errorCode!=0);QVERIFY(witness->handledAsMixedAccept);QVERIFY(!pollFailed);
    // Actual delayed SDK rearm must reach a new pending ACCEPT under the same
    // configured context before the retained Public admission is rechecked.
    QTRY_VERIFY_WITH_TIMEOUT(accepts==2&&accept&&accept->state()==QAbstractSocket::ConnectedState&&accept->bytesToWrite()==0,5000);
    QCOMPARE(connections,3u);QCOMPARE(hellos,3u);QCOMPARE(created,1u);QCOMPARE(named,1u);QCOMPARE(accepts,2u);QVERIFY(accept.data()!=firstAccept.data());
    QVERIFY(control&&control->state()==QAbstractSocket::ConnectedState);QVERIFY2(protocolFailure.isEmpty(),qPrintable(protocolFailure));
    auto after=owner->externalQueueSnapshot();QVERIFY(after);QCOMPARE(after->rows.size(),std::size_t{1});QCOMPARE(after->rows.front().binding.hash,binding.hash);QCOMPARE(after->rows.front().binding.admission,binding.admission);
    const auto retained=owner->managedDownloads();QCOMPARE(retained.size(),std::size_t{1});QVERIFY(retained.front().retained);QVERIFY(!retained.front().failure);QVERIFY((*managed)->current());QVERIFY((*child)->prepared());QVERIFY((*anchor)->validate());
    QVERIFY((*transport)->revoke(**managed,policy.generation,901));QVERIFY((*transport)->withdraw(policy.generation));
#endif
  }
  void publicTcpListenFailureStillPoisonsActualOwner(){
    namespace lt=libtorrent;namespace test=owned_i2p_test;
    test::Fixture f;QTcpServer occupied;QVERIFY(occupied.listen(QHostAddress::LocalHost,0));
    auto made=engine::PersistentSession::create({9421,9422,9423});if(!made&&made.error()==engine::AccountingError::DependencyUnqualified){QSKIP("Qualified persistent SDK unavailable");}QVERIFY(made);auto owner=std::move(*made);
    const auto cleanup=qScopeGuard([&]{static_cast<void>(owner->close(std::chrono::steady_clock::now()+std::chrono::seconds{2}));});
    engine::NetworkPolicy network;network.mode=engine::NetworkMode::Normal;network.listenPort=occupied.serverPort();network.enforceBind=true;network.outgoingTcp=false;
    // Existing settings translation pins max_retry_port_bind=0 and disables
    // listen_system_port_fallback; the real occupied TCP bind must fail.
    QVERIFY(owner->configureNetwork(network));QVERIFY(owner->startIdle(*f.lease));
    const auto observed=[&]{static_cast<void>(owner->poll());return owner->lastListenerFailure().has_value();};QTRY_VERIFY_WITH_TIMEOUT(observed(),3000);
    const auto witness=owner->lastListenerFailure();QVERIFY(witness);QVERIFY(witness->sequence>0);QCOMPARE(witness->socketType,static_cast<int>(lt::socket_type_t::tcp));QCOMPARE(witness->operation,static_cast<int>(lt::operation_t::sock_bind));QVERIFY(witness->errorCode!=0);QVERIFY(!witness->handledAsMixedAccept);
    QVERIFY(!owner->managedAvailable());const auto polled=owner->poll();QVERIFY(!polled);QCOMPARE(polled.error(),engine::AccountingError::OwnerResetRequired);
  }
  void savedManualTagFirstPriorityAppliesToPublicOwner_data(){
    QTest::addColumn<bool>("enabled");
    QTest::newRow("enabled")<<true;
    QTest::newRow("disabled")<<false;
  }
  void savedManualTagFirstPriorityAppliesToPublicOwner(){
    QFETCH(bool,enabled);
    namespace test=owned_i2p_test;
    test::Fixture f(true);
    test::write(f.path/"tag.config",test::priorityTag());
    auto state=core::Document::parse(test::read(f.state()));
    QVERIFY(state&&state->eraseValue("announce"));
    test::write(f.state(),state->serialize());
    test::write(f.path/"fixture.torrent",test::dict({{"info",f.info}}));
    auto config=core::Document::parse(test::read(f.path/"biglybt.config"));
    QVERIFY(config&&config->replaceValue("tagmanager.enable",enabled?"i1e":"i0e"));
    test::write(f.path/"biglybt.config",config->serialize());
    auto startup=storage::TagManagerStartupMode::capture(*f.lease);
    QVERIFY(startup);
    auto made=engine::PersistentSession::create({9431,9432,9433});
    if(!made&&made.error()==engine::AccountingError::DependencyUnqualified){QSKIP("Qualified persistent SDK unavailable");}
    QVERIFY(made);
    auto owner=std::move(*made);
    const auto close=qScopeGuard([&]{static_cast<void>(owner->close(std::chrono::steady_clock::now()+std::chrono::seconds{2}));});
    QVERIFY(owner->configureNetwork(engine::NetworkPolicy{}));
    QVERIFY(owner->configureQueuePolicy(core::QueuePolicy{}));
    QVERIFY(owner->configureTagManagerStartup(*startup));
    QVERIFY(owner->startIdle(*f.lease));
    QVERIFY(owner->startManaged(*f.lease,{.hash=f.hash,.queued=true}));
    const auto applied=[&]{
      static_cast<void>(owner->poll());
      const auto rows=owner->managedDownloads();
      return rows.size()==1&&rows.front().checked&&rows.front().firstPriority==enabled;
    };
    QTRY_VERIFY_WITH_TIMEOUT(applied(),5000);
  }
  void savedManualTagLimitsPublicDownloadsAndReloadsSource(){
    namespace test=owned_i2p_test;
    test::Fixture f(true);
    auto first=core::Document::parse(test::read(f.state()));
    QVERIFY(first&&first->eraseValue("announce"));
    auto otherInfo=core::Document::parse(f.info);
    QVERIFY(otherInfo&&otherInfo->replaceValue("name",test::b("other.bin")));
    const auto rawHash=test::sha1(otherInfo->serialize());
    const auto otherHash=core::TorrentHash::parse(rawHash);
    QVERIFY(otherHash&&*otherHash!=f.hash);
    auto second=*first;
    QVERIFY(second.replaceValue("info",otherInfo->serialize()));
    test::write(f.state(),first->serialize());
    test::write(f.path/"active"/(otherHash->hex()+".dat"),second.serialize());
    test::write(f.path/"fixture.torrent",test::dict({{"info",f.info}}));
    const auto secondTorrent=f.path/"second.torrent";
    test::write(secondTorrent,test::dict({{"info",otherInfo->serialize()}}));
    auto inventory=core::Document::parse(test::read(f.path/"downloads.config"));
    QVERIFY(inventory&&inventory->find("downloads")&&inventory->find("downloads")->children.size()==1);
    auto row=core::Document::parse(core::encodeValue(inventory->find("downloads")->children.front()).value());
    QVERIFY(row&&row->replaceValue("position","i1e"));
    const auto firstRow=row->serialize();
    QVERIFY(row->replaceValue("position","i2e")&&row->replaceValue("torrent_hash",test::b(rawHash))
        &&row->replaceValue("save_file",test::b("other.bin"))&&row->replaceValue("torrent",test::b(secondTorrent.string())));
    QVERIFY(inventory->replaceValue("downloads","l"+firstRow+row->serialize()+"e"));
    test::write(f.path/"downloads.config",inventory->serialize());
    const auto settings=test::dict({{"rl.maxadl","i1e"}});
    const auto members="l"+test::b("3HMO4Z3AGGG4KURW72TGALCMHKNWBVVC")+test::b("R4JJ4MLHNRDURBCOBYXUP5B3QIB6OH7Y")+"e";
    const auto tag=test::dict({{"c",settings},{"n",test::b("One download")},{"o",members}});
    test::write(f.path/"tag.config",test::dict({{"3",test::dict({{"1",tag}})}}));
    auto startup=storage::TagManagerStartupMode::capture(*f.lease);
    QVERIFY(startup);
    auto made=engine::PersistentSession::create({9441,9442,9443});
    if(!made&&made.error()==engine::AccountingError::DependencyUnqualified){QSKIP("Qualified persistent SDK unavailable");}
    QVERIFY(made);
    auto owner=std::move(*made);
    const auto close=qScopeGuard([&]{static_cast<void>(owner->close(std::chrono::steady_clock::now()+std::chrono::seconds{2}));});
    core::QueuePolicy policy;
    policy.maximumDownloads=2;
    policy.maximumActive=2;
    QVERIFY(owner->configureNetwork(engine::NetworkPolicy{}));
    QVERIFY(owner->configureQueuePolicy(policy));
    QVERIFY(owner->configureTagManagerStartup(*startup));
    QVERIFY(owner->startIdle(*f.lease));
    QVERIFY(owner->startManaged(*f.lease,{.hash=f.hash,.queued=true}));
    QVERIFY(owner->startManaged(*f.lease,{.hash=*otherHash,.queued=true}));
    const auto limited=[&](bool expected){
      static_cast<void>(owner->poll());
      const auto rows=owner->managedDownloads();
      const auto later=std::ranges::find(rows,*otherHash,&engine::ManagedDownloadStatus::hash);
      return rows.size()==2&&later!=rows.end()&&later->checked&&
          (later->queueReason==core::QueueReason::TagDownloadLimit)==expected;
    };
    QTRY_VERIFY_WITH_TIMEOUT(limited(true),5000);
    auto saved=storage::ConfigFile::load(*f.lease,"tag.config");
    QVERIFY(saved&&saved->document().replaceValue("3","de")&&saved->save(*f.lease));
    QTRY_VERIFY_WITH_TIMEOUT(limited(false),5000);
  }
  void coordinatorNormalizationUsesBothAnchorsAndRefusedPublicationLeavesThemCurrent(){
    namespace test=owned_i2p_test;namespace sam=services::i2p::provider;
    if(!engine::PersistentSession::mixedNetworksAvailable()){QSKIP("Qualified mixed SDK unavailable; existing source controls still run");}
    test::Fixture f;const auto mixedKey=f.key.parent_path()/"dest_key.dat";test::write(mixedKey,test::read(f.key));QVERIFY(::chmod(mixedKey.c_str(),0600)==0);
    auto state=core::Document::parse(test::read(f.state()));QVERIFY(state);QVERIFY(state->replaceValue("attributes",test::dict({{"networks","l6:Public3:I2Pe"},{"peersources","l7:Trackere"}})));test::write(f.state(),state->serialize());
    auto inventory=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(inventory);
    const auto* rows=inventory->find("downloads");QVERIFY(rows&&rows->children.size()==1);
    auto row=core::Document::parse(inventory->originalBytes().substr(rows->children[0].begin,rows->children[0].end-rows->children[0].begin));QVERIFY(row);QVERIFY(row->replaceValue("position","i5e"));QVERIFY(inventory->replaceValue("downloads","l"+row->serialize()+"e"));test::write(f.path/"downloads.config",inventory->serialize());
    test::write(f.path/"tag.config",test::priorityTag());
    auto startup=storage::TagManagerStartupMode::capture(*f.lease);QVERIFY(startup);
    auto pure=sam::ProfileSource::createSession(*f.lease),mixed=sam::ProfileSource::createMixedSession(*f.lease);QVERIFY(pure&&mixed);
    auto child=(*mixed)->prepareMixedChild(f.hash);QVERIFY(child);
    auto made=engine::PersistentSession::create({9401,9402,9403});QVERIFY(made);auto owner=std::move(*made);
    const auto close=qScopeGuard([&]{static_cast<void>(owner->close(std::chrono::steady_clock::now()+std::chrono::seconds{2}));});
    core::QueuePolicy policy;policy.maximumDownloads=1;policy.maximumActive=1;policy.minimumDownloads=0;
    engine::NetworkPolicy network;QVERIFY(owner->configureNetwork(network));QVERIFY(owner->configureQueuePolicy(policy));QVERIFY(owner->configureExternalQueue(true));QVERIFY(owner->configureMixedNetworks());
    const auto positions=[&](const engine::SourceMutation& operation){return (*pure)->publishPositions([&]{return (*mixed)->publishPositions(operation);});};
    QVERIFY(owner->configureSourcePublication([&](const core::TorrentHash& hash,const auto& operation){return (*pure)->publish(hash,[&]{return (*mixed)->publish(hash,operation);});},positions));
    QVERIFY(owner->configureMixedSourceBinding([&](const auto& source){return (*child)->bindMixedManaged(source);}));
    QVERIFY(owner->startIdle(*f.lease));QVERIFY(owner->startManaged(*f.lease,{.hash=f.hash,.queued=true,.mixedNetworks=true}));
    const auto checked=[&]{static_cast<void>(owner->poll());const auto current=owner->managedDownloads();return current.size()==1&&current.front().checked;};QTRY_VERIFY_WITH_TIMEOUT(checked(),5000);
    const auto unchangedState=test::read(f.state()),config=test::read(f.path/"biglybt.config"),pureKey=test::read(f.key),mixedBytes=test::read(mixedKey),oldInventory=test::read(f.path/"downloads.config");
    app::CoexistCoordinator coordinator;coordinator.configure(policy);bool deny=false;int publications=0,operations=0;
    const engine::PositionsPublication publication=[&](const engine::SourceMutation& operation){++publications;return positions([&]()->std::expected<void,storage::Error>{
      if(deny){return std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Controlled coordinator publication refusal"});}++operations;return operation();
    });};
    QVERIFY(coordinator.tick(*owner,nullptr,*f.lease,network,publication,nullptr,&*startup));QCOMPARE(publications,1);QCOMPARE(operations,1);QVERIFY(!coordinator.positionFailure());
    QVERIFY(owner->managedDownloads().front().firstPriority);
    auto normalized=core::Document::parse(test::read(f.path/"downloads.config"));QVERIFY(normalized);auto library=core::readLibrary(*normalized);QVERIFY(library);QCOMPARE(library->downloads[0].position,std::optional<std::int64_t>{1});
    QVERIFY(test::read(f.path/"downloads.config")!=oldInventory);QVERIFY((*pure)->validate());QVERIFY((*mixed)->validate());QVERIFY((*child)->prepared());
    const auto currentInventory=test::read(f.path/"downloads.config");deny=true;coordinator.invalidatePositions();
    QVERIFY(coordinator.tick(*owner,nullptr,*f.lease,network,publication,nullptr,&*startup));QCOMPARE(publications,2);QCOMPARE(operations,1);QVERIFY(coordinator.positionFailure());QCOMPARE(coordinator.positionFailure()->message,std::string("Controlled coordinator publication refusal"));
    QCOMPARE(test::read(f.path/"downloads.config"),currentInventory);QVERIFY((*pure)->validate());QVERIFY((*mixed)->validate());QVERIFY((*child)->prepared());QVERIFY(!(*pure)->effectAuthority()->revoked());QVERIFY(!(*mixed)->effectAuthority()->revoked());
    QCOMPARE(test::read(f.state()),unchangedState);QCOMPARE(test::read(f.path/"biglybt.config"),config);QCOMPARE(test::read(f.key),pureKey);QCOMPARE(test::read(mixedKey),mixedBytes);
  }
  void privateImporterRefusesUnsupportedModesBeforeEffectsAndSavesI2pContext_data(){
    QTest::addColumn<bool>("paused");QTest::newRow("stopped")<<false;QTest::newRow("paused")<<true;
  }
  void privateImporterRefusesUnsupportedModesBeforeEffectsAndSavesI2pContext(){
    QFETCH(bool,paused);owned_i2p_test::Fixture f;
    const auto empty=owned_i2p_test::dict({{"downloads","le"},{"future",owned_i2p_test::b("retained inventory")}});
    owned_i2p_test::write(f.path/"downloads.config",empty);QVERIFY(std::filesystem::remove_all(f.path/"active")>0);
    const auto config=owned_i2p_test::read(f.path/"biglybt.config"),key=owned_i2p_test::read(f.key),input=owned_i2p_test::read(f.path/"fixture.torrent");
    const auto destination=f.path/"absent-import-data";f.lease.reset();
    QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);
    app::I2pServiceOptions options;options.routerPort=router.serverPort();app::SessionBridge bridge(nullptr,{},{},{},options);
    QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),reads(&bridge,&app::SessionBridge::torrentIntakeReady),writes(&bridge,&app::SessionBridge::torrentIntakeFinished),native(&bridge,&app::SessionBridge::nativeSessionReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&!snapshots.empty(),10000);
    const auto initial=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(initial);QVERIFY(initial->items.empty());
    const auto session=sessions.last()[0].toULongLong();QVERIFY(bridge.previewTorrentIntake({session,1,QString::fromStdString((f.path/"fixture.torrent").string())}));
    QTRY_COMPARE_WITH_TIMEOUT(reads.size(),1,10000);QTRY_VERIFY(!bridge.busy());const auto preview=qvariant_cast<ui::TorrentIntakePresentation>(reads.last()[0]);
    QVERIFY(preview);QVERIFY2(ui::validTorrentIntake(preview),qPrintable(preview->failure));QVERIFY(preview->i2pOnly);QCOMPARE(preview->hash,QString::fromStdString(f.hash.hex()));
    ui::TorrentIntakeSubmission accepted;accepted.session=session;accepted.request=1;accepted.revision=preview->revision;accepted.destination=QString::fromStdString(destination.string());accepted.start=false;accepted.decoderShowAll=preview->decoderShowAll;
    for(const auto& file:preview->files){accepted.files.push_back({file.padding,0});}
    int responses=0;
    for(int kind=0;kind<5;++kind){
      auto forged=accepted;
      if(kind==0){forged.start=true;forged.forceStart=true;}
      else if(kind==1){forged.verifyExisting=true;}
      else if(kind==2){forged.goal=core::ExistingVerificationGoal::SelectedFiles;}
      else{forged.allocation=kind==3?core::TorrentAllocationMode::Stopped:core::TorrentAllocationMode::Paused;}
      QVERIFY(bridge.importTorrentFiles(forged));++responses;QTRY_COMPARE_WITH_TIMEOUT(writes.size(),responses,10000);QTRY_VERIFY(!bridge.busy());
      const auto denied=qvariant_cast<ui::TorrentIntakeResultPresentation>(writes.last()[0]);QVERIFY(denied);QVERIFY(!denied->imported&&!denied->started&&!denied->verificationPending&&!denied->allocationPending);
      QVERIFY2(denied->failure.contains(QStringLiteral("private I2P importer")),qPrintable(denied->failure));
      QCOMPARE(owned_i2p_test::read(f.path/"downloads.config"),empty);QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(f.key),key);QCOMPARE(owned_i2p_test::read(f.path/"fixture.torrent"),input);
      QVERIFY(!std::filesystem::exists(f.path/"active"));QVERIFY(!std::filesystem::exists(f.path/"torrents"));QVERIFY(!std::filesystem::exists(f.path/"BiglyBTC.torrent-import"));QVERIFY(!std::filesystem::exists(destination));QCOMPARE(native.size(),0);QCOMPARE(connections.size(),0);QVERIFY(!router.hasPendingConnections());
    }
    accepted.paused=paused;QVERIFY(bridge.importTorrentFiles(accepted));++responses;QTRY_COMPARE_WITH_TIMEOUT(writes.size(),responses,10000);QTRY_VERIFY(!bridge.busy());
    const auto added=qvariant_cast<ui::TorrentIntakeResultPresentation>(writes.last()[0]);QVERIFY(added);QVERIFY2(added->imported,qPrintable(added->failure));QVERIFY(!added->started&&!added->verificationPending&&!added->allocationPending);QCOMPARE(added->hash,preview->hash);
    QVERIFY(!std::filesystem::exists(destination));QCOMPARE(native.size(),0);QCOMPARE(connections.size(),0);QVERIFY(!router.hasPendingConnections());
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,10000);QVERIFY(closed.front()[1].toBool()&&closed.front()[2].toBool());
    auto held=storage::ProfileLease::acquire(f.path);QVERIFY(held);
    QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(f.key),key);QCOMPARE(owned_i2p_test::read(f.path/"fixture.torrent"),input);QCOMPARE(owned_i2p_test::read(f.path/"torrents"/(f.hash.hex()+".torrent")),input);
    const auto inventory=core::Document::parse(owned_i2p_test::read(f.path/"downloads.config"));QVERIFY(inventory);const auto library=core::readLibrary(*inventory);QVERIFY(library);QCOMPARE(library->downloads.size(),std::size_t{1});
    QVERIFY(library->downloads[0].hash&&*library->downloads[0].hash==f.hash);QCOMPARE(library->downloads[0].startup,core::StartupState::Stopped);QVERIFY(!library->downloads[0].forceStart);QCOMPARE(library->paused.size(),paused?std::size_t{1}:std::size_t{0});
    if(paused){QVERIFY(library->paused[0].hash==f.hash&&!library->paused[0].forceStart);}
    const auto* future=inventory->find("future");QVERIFY(future);QCOMPARE(future->bytes,std::string("retained inventory"));
    const auto state=core::Document::parse(owned_i2p_test::read(f.state()));QVERIFY(state);const auto* attributes=state->find("attributes");QVERIFY(attributes);
    for(const auto& field:std::array<std::pair<const char*,const char*>,2>{{{"networks","I2P"},{"peersources","Tracker"}}}){
      const auto* values=attributes->find(field.first);QVERIFY(values);QCOMPARE(values->type,core::Node::Type::List);QCOMPARE(values->children.size(),std::size_t{1});QCOMPARE(values->children[0].bytes,std::string(field.second));
    }
    const auto raw=storage::originalTorrentInfoSubject(*state);QVERIFY(raw);QCOMPARE(std::string(*raw),f.info);QVERIFY(!std::filesystem::exists(destination));QVERIFY(!std::filesystem::exists(f.path/"BiglyBTC.torrent-import"));QCOMPARE(native.size(),0);QCOMPARE(connections.size(),0);
  }
  void savedPureTunnelSettingsPreserveDefaultsOverridesAndMalformedBytes(){
    const auto document=core::Document::parse("de");QVERIFY(document);
    auto options=app::readSavedI2pOptions(*document,{});QVERIFY(options);QCOMPARE(options->sessionOptions.size(),6);
    const auto value=[&](std::string key){for(const auto& pair:options->sessionOptions){if(pair.first==key){return pair.second;}}return std::string{};};
    QCOMPARE(value("inbound.length"),std::string("3"));QCOMPARE(value("outbound.quantity"),std::string("2"));
    app::I2pServiceOptions explicitOptions;explicitOptions.sessionOptions={{"inbound.length","0"}};
    options=app::readSavedI2pOptions(*document,explicitOptions);QVERIFY(options);QCOMPARE(value("inbound.length"),std::string("0"));
    const auto raw=owned_i2p_test::dict({{"Plugin.azneti2phelper.azi2phelper.i2p.inbound.hops",owned_i2p_test::b("invalid")}});
    const auto bad=core::Document::parse(raw);QVERIFY(bad);QVERIFY(!app::readSavedI2pOptions(*bad,{}));QCOMPARE(bad->serialize(),raw);
  }
  void currentI2pMeasurementsAreIsolatedFromOtherProfileAndPublicStatistics(){
    ui::StatisticsPage page;page.beginNativeSession(11);
    auto p=std::make_shared<ui::I2pPacket>();p->session=11;p->sequence=1;p->state="Downloading — I2P";p->hash="original-hash";p->payloadDownloaded=1234;p->verifiedBytes=1000;p->trackerReplies=2;
    page.setI2p(p);auto* view=page.findChild<ui::I2pStatisticsView*>("statistics-i2p");QVERIFY(view);QCOMPARE(view->presentation()->payloadDownloaded,1234);
    auto foreign=std::make_shared<ui::I2pPacket>(*p);foreign->session=12;foreign->sequence=2;foreign->payloadDownloaded=9999;page.setI2p(foreign);QCOMPARE(view->presentation()->payloadDownloaded,1234);
    auto stale=std::make_shared<ui::I2pPacket>(*p);stale->payloadDownloaded=2;page.setI2p(stale);QCOMPARE(view->presentation()->payloadDownloaded,1234);
    page.beginNativeSession(12);QVERIFY(!view->presentation());page.setI2p(p);QVERIFY(!view->presentation());
    foreign->sequence=1;page.setI2p(foreign);QCOMPARE(view->presentation()->payloadDownloaded,9999);
    ui::StatisticsNavigation nav;nav.section=10;QVERIFY(ui::validStatisticsNavigation(nav));
  }
  void privateModeKeepsOriginalStoppedIntentAndRefusesPublicFallback(){
    owned_i2p_test::Fixture f(true);const auto config=owned_i2p_test::read(f.path/"biglybt.config"),key=owned_i2p_test::read(f.key);f.lease.reset();
    app::I2pServiceOptions options;app::SessionBridge bridge(nullptr,{},{},{},options);
    QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed),observed(&bridge,&app::SessionBridge::i2pReady);
    QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!snapshots.empty(),10000);
    const auto packet=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(packet);QCOMPARE(packet->items.size(),1);QCOMPARE(packet->items.front().actionMask,0);QCOMPARE(packet->items.front().state,QString("Error"));
    QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(f.key),key);QTRY_VERIFY(!observed.empty());
    auto lease=storage::ProfileLease::acquire(f.path);QVERIFY(!lease);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,10000);QVERIFY(closed.front()[1].toBool());QVERIFY(closed.front()[2].toBool());
    lease=storage::ProfileLease::acquire(f.path);QVERIFY(lease);
  }
  void stoppedPureI2pRejectsResumeAndPersistsExplicitPause(){
    owned_i2p_test::Fixture f;auto inventory=owned_i2p_test::read(f.path/"downloads.config");auto pos=inventory.find("5:statei75e");QVERIFY(pos!=std::string::npos);inventory.replace(pos,11,"5:statei70e");owned_i2p_test::write(f.path/"downloads.config",inventory);f.lease.reset();
    app::SessionBridge bridge(nullptr,{},{},{},app::I2pServiceOptions{});QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!snapshots.empty(),10000);
    auto packet=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(packet);QCOMPARE(packet->items.front().state,QString("Stopped"));
    const auto hash=packet->items.front().hash;
    QVERIFY(packet->items.front().actionMask&ui::downloadActionBit(core::DownloadAction::Pause));
    QVERIFY(!(packet->items.front().actionMask&ui::downloadActionBit(core::DownloadAction::Resume)));
    // Reject an unavailable command without changing the saved inventory.
    QVERIFY(bridge.downloadAction({{hash,packet->revision}},core::DownloadAction::Resume));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);
    QCOMPARE(owned_i2p_test::read(f.path/"downloads.config"),inventory);
    packet=qvariant_cast<ui::Presentation>(snapshots.last()[0]);
    QVERIFY(packet);
    QVERIFY(bridge.downloadAction({{hash,packet->revision}},core::DownloadAction::Pause));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,10000);
    QVERIFY(closed.front()[1].toBool()&&closed.front()[2].toBool());
    const auto doc=core::Document::parse(owned_i2p_test::read(f.path/"downloads.config"));
    QVERIFY(doc);
    const auto library=core::readLibrary(*doc);
    QVERIFY(library);
    QCOMPARE(library->downloads.size(),1u);
    QCOMPARE(library->downloads.front().startup,core::StartupState::Stopped);
    QCOMPARE(library->paused.size(),1u);
    QVERIFY(library->downloads.front().hash==library->paused.front().hash);
  }

  void mixedSavedNetworksNeverFallBackWithoutExplicitMode_data(){
    QTest::addColumn<bool>("privateMode");QTest::addColumn<bool>("reverse");
    QTest::newRow("default-public-first")<<false<<false;QTest::newRow("default-i2p-first")<<false<<true;
    QTest::newRow("legacy-private-public-first")<<true<<false;QTest::newRow("legacy-private-i2p-first")<<true<<true;
  }
  void mixedSavedNetworksNeverFallBackWithoutExplicitMode(){
    QFETCH(bool,privateMode);QFETCH(bool,reverse);owned_i2p_test::Fixture f;
    auto state=core::Document::parse(owned_i2p_test::read(f.state()));QVERIFY(state);const auto* attributes=state->find("attributes");QVERIFY(attributes);
    auto attrs=core::Document::parse(state->originalBytes().substr(attributes->begin,attributes->end-attributes->begin));QVERIFY(attrs);
    QVERIFY(attrs->replaceValue("networks",reverse?"l3:I2P6:Publice":"l6:Public3:I2Pe"));QVERIFY(state->replaceValue("attributes",attrs->serialize()));
    const auto exactState=state->serialize();owned_i2p_test::write(f.state(),exactState);
    const auto inventory=owned_i2p_test::read(f.path/"downloads.config"),config=owned_i2p_test::read(f.path/"biglybt.config"),key=owned_i2p_test::read(f.key);f.lease.reset();
    QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);
    std::optional<app::I2pServiceOptions> options;if(privateMode){options.emplace();options->routerPort=router.serverPort();}
    app::SessionBridge bridge(nullptr,{},{},{},options);QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed),native(&bridge,&app::SessionBridge::nativeSessionReady);
    QVERIFY(bridge.open(f.path,0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!snapshots.empty(),10000);
    auto current=qvariant_cast<ui::Presentation>(snapshots.last()[0]);QVERIFY(current);QCOMPARE(current->items.size(),std::size_t{1});const auto row=current->items.front();
    QCOMPARE(row.actionMask,quint16{0});QCOMPARE(row.providerAdmission,quint64{0});QCOMPARE(row.providerGeneration,quint64{0});QVERIFY(row.networkStatus.contains(QStringLiteral("Public + I2P")));QVERIFY(row.networkStatus.contains(QStringLiteral("unavailable"),Qt::CaseInsensitive));
    // A direct forged command cannot infer Public permission from the two tokens.
    QVERIFY(bridge.downloadAction({ui::Target{row.hash,current->revision}},core::DownloadAction::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);
    QCOMPARE(owned_i2p_test::read(f.state()),exactState);QCOMPARE(owned_i2p_test::read(f.path/"downloads.config"),inventory);QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(f.key),key);
    QVERIFY(!std::filesystem::exists(std::filesystem::path(f.payloadDirectory.path().toStdString())/"owned.bin"));QCOMPARE(connections.size(),0);QCOMPARE(native.size(),0);QVERIFY(!router.hasPendingConnections());
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,10000);QVERIFY(closed.front()[1].toBool()&&closed.front()[2].toBool());auto lease=storage::ProfileLease::acquire(f.path);QVERIFY(lease);QCOMPARE(owned_i2p_test::read(f.state()),exactState);
  }

  void mixedIntakeCapabilityComesFromCurrentHostMode_data(){
    QTest::addColumn<int>("mode");QTest::newRow("default")<<0;QTest::newRow("legacy-private")<<1;QTest::newRow("explicit-coexistence")<<2;
  }
  void mixedIntakeCapabilityComesFromCurrentHostMode(){
    QFETCH(int,mode);owned_i2p_test::Fixture f;
    const auto empty=owned_i2p_test::dict({{"downloads","le"},{"future",owned_i2p_test::b("mixed-retained")}});owned_i2p_test::write(f.path/"downloads.config",empty);QVERIFY(std::filesystem::remove_all(f.path/"active")>0);
    auto settings=core::Document::parse(owned_i2p_test::read(f.path/"biglybt.config"));QVERIFY(settings);
    QVERIFY(settings->replaceValue("Bind IP",owned_i2p_test::b("127.0.0.1")));
    for(const auto* field:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Plugin.DHT.dht.enabled","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange"}){QVERIFY(settings->replaceValue(field,"i0e"));}
    if (mode==2) {
      QVERIFY(settings->replaceValue("rcm.random.id","i317e"));
      QVERIFY(settings->replaceValue("donations.donated","i1e"));
    }
    owned_i2p_test::write(f.path/"biglybt.config",settings->serialize());const auto config=settings->serialize(),key=owned_i2p_test::read(f.key),input=owned_i2p_test::read(f.path/"fixture.torrent");const auto destination=std::filesystem::path(f.payloadDirectory.path().toStdString())/"new-import";f.lease.reset();
    QTcpServer router;QVERIFY(router.listen(QHostAddress::LocalHost,0));QSignalSpy connections(&router,&QTcpServer::newConnection);
    std::optional<app::I2pServiceOptions> options;if(mode){options.emplace();options->routerPort=router.serverPort();options->publicCoexistence=mode==2;}
    app::SessionBridge bridge(nullptr,{},{},{},options);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),snapshots(&bridge,&app::SessionBridge::snapshotReady),reads(&bridge,&app::SessionBridge::torrentIntakeReady),writes(&bridge,&app::SessionBridge::torrentIntakeFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(mode==0?bridge.open(f.path,0):bridge.openNormal(f.path));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&!snapshots.empty(),10000);
    const auto session=sessions.last()[0].toULongLong();QVERIFY(bridge.previewTorrentIntake({session,1,QString::fromStdString((f.path/"fixture.torrent").string())}));QTRY_COMPARE_WITH_TIMEOUT(reads.size(),1,10000);QTRY_VERIFY(!bridge.busy());
    const auto preview=qvariant_cast<ui::TorrentIntakePresentation>(reads.last()[0]);QVERIFY(preview);QVERIFY2(ui::validTorrentIntake(preview),qPrintable(preview->failure));QCOMPARE(preview->i2pOnly,mode==1);QCOMPARE(preview->i2pAvailable,mode==2);
    const bool capable=mode==2&&engine::PersistentSession::mixedNetworksAvailable();QCOMPARE(preview->mixedAvailable,capable);
    ui::TorrentIntakeSubmission submitted;submitted.session=session;submitted.request=1;submitted.revision=preview->revision;submitted.destination=QString::fromStdString(destination.string());submitted.start=false;submitted.decoderShowAll=preview->decoderShowAll;submitted.network=ui::TorrentIntakeNetwork::Mixed;
    for(const auto& file:preview->files){submitted.files.push_back({file.padding,0});}
    // Real capability permits stopped permission persistence, never a synthetic
    // live session; the separately fenced transfer fixture supplies that proof.
    QVERIFY(bridge.importTorrentFiles(submitted));QTRY_COMPARE_WITH_TIMEOUT(writes.size(),1,10000);QTRY_VERIFY(!bridge.busy());
    const auto result=qvariant_cast<ui::TorrentIntakeResultPresentation>(writes.last()[0]);QVERIFY(result);QCOMPARE(result->imported,capable);QVERIFY(!result->started&&!result->verificationPending&&!result->allocationPending);QVERIFY(!std::filesystem::exists(destination));QCOMPARE(connections.size(),0);QVERIFY(!router.hasPendingConnections());
    if(capable){
      const auto saved=core::Document::parse(owned_i2p_test::read(f.state()));QVERIFY(saved);const auto* attrs=saved->find("attributes");QVERIFY(attrs);const auto* networks=attrs->find("networks");QVERIFY(networks);QCOMPARE(networks->children.size(),std::size_t{2});QCOMPARE(networks->children[0].bytes,std::string("Public"));QCOMPARE(networks->children[1].bytes,std::string("I2P"));
      const auto inventory=core::Document::parse(owned_i2p_test::read(f.path/"downloads.config"));QVERIFY(inventory);const auto library=core::readLibrary(*inventory);QVERIFY(library);QCOMPARE(library->downloads.size(),std::size_t{1});QCOMPARE(library->downloads[0].startup,core::StartupState::Stopped);QVERIFY(!library->downloads[0].forceStart);const auto* future=inventory->find("future");QVERIFY(future);QCOMPARE(future->bytes,std::string("mixed-retained"));QCOMPARE(owned_i2p_test::read(f.path/"torrents"/(f.hash.hex()+".torrent")),input);
    }else{QVERIFY(!result->failure.isEmpty());QCOMPARE(owned_i2p_test::read(f.path/"downloads.config"),empty);QVERIFY(!std::filesystem::exists(f.path/"active"));QVERIFY(!std::filesystem::exists(f.path/"torrents"));}
    QCOMPARE(owned_i2p_test::read(f.path/"biglybt.config"),config);QCOMPARE(owned_i2p_test::read(f.key),key);QCOMPARE(owned_i2p_test::read(f.path/"fixture.torrent"),input);QVERIFY(!std::filesystem::exists(f.path/"BiglyBTC.torrent-import"));
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,10000);QVERIFY(closed.front()[1].toBool()&&closed.front()[2].toBool());auto held=storage::ProfileLease::acquire(f.path);QVERIFY(held);
  }

  void savedMixedAndPureTunnelSettingsUseDistinctOriginalKeys(){
    const auto property=[](const app::I2pServiceOptions& options,std::string_view key){for(const auto& entry:options.sessionOptions){if(entry.first==key){return entry.second;}}return std::string{};};
    auto empty=core::Document::parse("de");QVERIFY(empty);auto pure=app::readSavedI2pOptions(*empty,{}),mixed=app::readSavedMixedI2pOptions(*empty,{});QVERIFY(pure&&mixed);
    for(const auto* key:{"inbound.length","outbound.length"}){QCOMPARE(property(*pure,key),std::string("3"));QCOMPARE(property(*mixed,key),std::string("1"));}
    for(const auto* key:{"inbound.quantity","outbound.quantity"}){QCOMPARE(property(*pure,key),std::string("2"));QCOMPARE(property(*mixed,key),std::string("2"));}
    for(const auto* key:{"inbound.lengthVariance","outbound.lengthVariance"}){QCOMPARE(property(*pure,key),std::string("0"));QCOMPARE(property(*mixed,key),std::string("0"));}
    const auto raw=owned_i2p_test::dict({{"Plugin.azneti2phelper.azi2phelper.i2p.inbound.hops","i5e"},{"Plugin.azneti2phelper.azi2phelper.mix.inbound.hops","i2e"},{"Plugin.azneti2phelper.azi2phelper.i2p.outbound.quantity","i3e"},{"Plugin.azneti2phelper.azi2phelper.mix.outbound.quantity","i4e"},{"future",owned_i2p_test::b(std::string("x\0y",3))}});
    auto configured=core::Document::parse(raw);QVERIFY(configured);pure=app::readSavedI2pOptions(*configured,{});mixed=app::readSavedMixedI2pOptions(*configured,{});QVERIFY(pure&&mixed);QCOMPARE(property(*pure,"inbound.length"),std::string("5"));QCOMPARE(property(*mixed,"inbound.length"),std::string("2"));QCOMPARE(property(*pure,"outbound.quantity"),std::string("3"));QCOMPARE(property(*mixed,"outbound.quantity"),std::string("4"));
    app::I2pServiceOptions explicitOptions;explicitOptions.routerPort=12345;explicitOptions.peerPort=4567;explicitOptions.sessionOptions={{"inbound.length","0"},{"outbound.quantity","7"},{"i2cp.leaseSetEncType","4"}};
    for(bool isMixed:{false,true}){const auto options=isMixed?app::readSavedMixedI2pOptions(*configured,explicitOptions):app::readSavedI2pOptions(*configured,explicitOptions);QVERIFY(options);QCOMPARE(options->routerPort,std::uint16_t{12345});QCOMPARE(options->peerPort,std::uint16_t{4567});QCOMPARE(property(*options,"inbound.length"),std::string("0"));QCOMPARE(property(*options,"outbound.quantity"),std::string("7"));QCOMPARE(property(*options,"i2cp.leaseSetEncType"),std::string("4"));QCOMPARE(std::ranges::count_if(options->sessionOptions,[](const auto& entry){return entry.first=="inbound.length";}),1);}
    QCOMPARE(configured->serialize(),raw);
    struct Setting{const char* key;int below,above;};const std::array<Setting,6> fields{{{"inbound.hops",-1,8},{"outbound.hops",-1,8},{"inbound.quantity",0,17},{"outbound.quantity",0,17},{"inbound.var",-4,4},{"outbound.var",-4,4}}};
    for(bool isMixed:{false,true}){for(const auto& field:fields){for(int invalid:{field.below,field.above}){
      const auto key=std::string("Plugin.azneti2phelper.azi2phelper.")+(isMixed?"mix.":"i2p.")+field.key;const auto bytes=owned_i2p_test::dict({{key,"i"+std::to_string(invalid)+"e"}});const auto bad=core::Document::parse(bytes);QVERIFY(bad);
      const auto result=isMixed?app::readSavedMixedI2pOptions(*bad,{}):app::readSavedI2pOptions(*bad,{});QVERIFY(!result);QCOMPARE(result.error().code,storage::ErrorCode::Unsupported);QCOMPARE(bad->serialize(),bytes);
    }}}
    for(bool isMixed:{false,true}){
      const auto key=std::string("Plugin.azneti2phelper.azi2phelper.")+(isMixed?"mix.":"i2p.")+"inbound.hops";const auto bytes=owned_i2p_test::dict({{key,owned_i2p_test::b("invalid")}});const auto bad=core::Document::parse(bytes);QVERIFY(bad);
      const auto denied=isMixed?app::readSavedMixedI2pOptions(*bad,explicitOptions):app::readSavedI2pOptions(*bad,explicitOptions);QVERIFY(!denied);QCOMPARE(denied.error().code,storage::ErrorCode::InvalidFormat);
      const auto other=isMixed?app::readSavedI2pOptions(*bad,{}):app::readSavedMixedI2pOptions(*bad,{});QVERIFY(other);QCOMPARE(property(*other,"inbound.length"),isMixed?std::string("3"):std::string("1"));QCOMPARE(bad->serialize(),bytes);
    }
  }
};
QTEST_MAIN(I2pClassicHostTests)
#include "i2p_classic_host_tests.moc"
