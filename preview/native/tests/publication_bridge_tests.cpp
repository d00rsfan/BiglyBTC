// SPDX-License-Identifier: GPL-2.0-or-later
#include "session_bridge.hpp"
#include "library_window.hpp"
#include "publication_controls.hpp"
#include "publication_review_dialog.hpp"
#include "saved_service_pages.hpp"
#include "saved_sharing_service.hpp"
#include "embedded_tracker.hpp"
#include "download_archive.hpp"
#include "biglybtc/saved_download_tags.hpp"
#include "original_identity_digest.hpp"
#include "owned_engine_fixture.hpp"
#include "torrent_intake.hpp"
#include <QAction>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QTableView>
#include <QTabWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtTest>
using namespace biglybtc;
namespace {
std::string b(const std::string& value){return std::to_string(value.size())+":"+value;}
struct Profile {
 QTemporaryDir root{QStringLiteral("/tmp/biglybtc-publication-ui-XXXXXX")};QString path,payload,source;
 Profile(){test::require(root.isValid(),"Private publication root missing");path=root.path()+"/profile";payload=root.path()+"/payload";source=payload+"/Shared sample.bin";test::write(source,QByteArray(65536,'s'));test::write(path+"/biglybt.config","de");test::write(path+"/downloads.config","d9:downloadsle14:unknown.futureli7e3:rawee");test::write(path+"/tables.config","de");test::write(path+"/sharing.config","d9:resourcesle14:unknown.futureli9e3:rawee");test::write(path+"/tracker.config","d8:torrentsle14:unknown.futureli8e3:rawee");
  auto lease=storage::ProfileLease::acquire(path.toStdString());test::require(bool(lease),"Cannot acquire actual fixture profile");auto settings=storage::ConfigFile::load(*lease,"biglybt.config");test::require(bool(settings),"Actual settings missing");quint16 port=0;for(unsigned attempt=0;attempt<16&&!port;++attempt){QTcpServer tcp;QUdpSocket udp;if(tcp.listen(QHostAddress::LocalHost,0)&&udp.bind(QHostAddress::LocalHost,tcp.serverPort(),QAbstractSocket::DontShareAddress)){port=tcp.serverPort();}}test::require(port!=0,"Cannot choose isolated TCP/UDP fixture endpoint");
  for(const auto* key:{"Download History Enabled","peercontrol.udp.public.enable","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable","IPV6 Enable Support"}){test::require(bool(settings->document().replaceValue(key,"i0e")),"Cannot isolate actual normal policy");}
  // This fixture checks publication effects independently of discovery initialization.
  test::require(bool(settings->document().replaceValue("rcm.random.id", "i317e")),
      "Reuse a generated original discovery identity");
  // Explicit ordinary saved policy for a new tracker with no prior swarm:
  // rank=None has no scrape startup gate; Any first priority uses the real
  // accepted seeding duration instead of requiring a synthetic download ratio.
  for(const auto& [key,value]:{std::pair{"TCP.Listen.Port.Enable","i1e"},std::pair{"StartStopManager_iRankType","i0e"},std::pair{"StartStopManager_iFirstPriority_SeedingMinutes","i60e"},std::pair{"StartStopManager_bFirstPriority_ignore0Peer","i0e"},std::pair{"StartStopManager_bIgnore0Peers","i0e"}}){test::require(bool(settings->document().replaceValue(key,value)),"Cannot configure actual ordinary positive seeding policy");}
  for(const auto* key:{"TCP.Listen.Port","UDP.Listen.Port","UDP.NonData.Listen.Port"}){test::require(bool(settings->document().replaceValue(key,"i"+std::to_string(port)+"e")),"Cannot configure private engine endpoint");}test::require(bool(settings->document().replaceValue("Peer Source Selection Default.Tracker","i1e"))&&bool(settings->document().replaceValue("Bind IP","9:127.0.0.1"))&&bool(settings->document().replaceValue("Enforce Bind IP","i1e"))&&bool(settings->document().replaceValue("Default save path",b(payload.toStdString())))&&bool(settings->save(*lease)),"Cannot save isolated normal profile");
 }
};
void wire(app::SessionBridge& bridge,ui::LibraryWindow& window,bool preview=false){using B=app::SessionBridge;using W=ui::LibraryWindow;window.setOfflinePreview(preview);QObject::connect(&bridge,&B::snapshotReady,&window,&W::setPresentation);QObject::connect(&bridge,&B::columnLayoutSessionReady,&window,&W::beginColumnLayoutSession);QObject::connect(&bridge,&B::busyChanged,&window,&W::setBusy);QObject::connect(&bridge,&B::publicationCatalogReady,&window,&W::setPublicationCatalog);QObject::connect(&bridge,&B::publicationReady,&window,&W::setPublicationResult);QObject::connect(&window,&W::publicationCatalogRequested,&bridge,[&](ui::PublicationCatalogKey key){if(!bridge.publicationCatalog(key)){window.rejectPublicationCatalog(key);}});QObject::connect(&window,&W::publicationRequested,&bridge,[&](ui::PublicationCommand command){if(!bridge.publicationCommand(command)){window.rejectPublication(command);}});QObject::connect(&window,&W::publicationConfirmed,&bridge,[&](ui::PublicationConfirmation command){if(!bridge.confirmPublication(command)){window.rejectPublicationConfirmation(command);}});QObject::connect(&window,&W::publicationCancelRequested,&bridge,&B::cancelPublication);}
void navigate(ui::LibraryWindow& window,ui::PublicationKind kind){auto* action=window.findChild<QAction*>(kind==ui::PublicationKind::Shares?"classic-my-shares":"classic-my-tracker");test::require(action,"Actual classic navigation action missing");action->trigger();}
QPushButton* button(ui::LibraryWindow& window,ui::PublicationKind kind,const char* id){auto* controls=window.publicationControls(kind);test::require(controls,"Owned publication controls missing");auto* value=controls->findChild<QPushButton*>(QLatin1String(id));test::require(value,"Actual publication button missing");return value;}
ui::PublicationPresentation last(const QSignalSpy& values){return values.empty()?ui::PublicationPresentation{}:qvariant_cast<ui::PublicationPresentation>(values.last()[0]);}
bool terminal(const QSignalSpy& values){const auto p=last(values);return p&&p->state!=ui::PublicationState::Started&&p->state!=ui::PublicationState::ReviewReady;}
QString diagnostic(const QSignalSpy& values){const auto p=last(values);return p?p->message:QStringLiteral("No actual publication packet");}
void selectShare(ui::LibraryWindow& window){auto* controls=window.publicationControls(ui::PublicationKind::Shares);auto* page=dynamic_cast<ui::SavedSharesPage*>(controls->parentWidget());test::require(page,"Actual share page missing");page->table().selectRow(0);}
}
class PublicationBridgeTests final:public QObject {
 Q_OBJECT
private slots:
 void queuedRefreshKeepsAnAlreadyRequestedReview() {
  QTableView table;
  ui::PublicationControls controls(ui::PublicationKind::Shares, &table);
  const ui::PublicationCatalogKey key{1, 1, 1, ui::PublicationKind::Shares};
  controls.beginSession(key.session, key.page);
  controls.setCatalogPending(key);
  auto catalog = std::make_shared<ui::PublicationCatalogPacket>();
  catalog->key = key;
  catalog->generation = 1;
  catalog->normal = true;
  catalog->listenerRunning = true;
  controls.setCatalog(catalog);
  controls.findChild<QLineEdit*>("share-source-path")->setText(QStringLiteral("/fixture/payload"));
  std::shared_ptr<std::stop_source> request;
  connect(&controls, &ui::PublicationControls::commandRequested, this,
      [&](const ui::PublicationCommand& command) { request = command.receiver; });
  controls.setAvailable(true, false);
  controls.findChild<QPushButton*>("share-review-file")->click();
  QVERIFY(request && !request->stop_requested());
  QCoreApplication::sendPostedEvents(&controls, QEvent::MetaCall);
  QVERIFY(!request->stop_requested());
 }
 void actualConfigureCreatePublishStopAndReopen_data(){
  QTest::addColumn<bool>("originalNonpersistent");
  QTest::addColumn<bool>("missingCache");
  QTest::newRow("persistent")<<false<<false;
  QTest::newRow("compatible-nonpersistent")<<true<<false;
  QTest::newRow("rebuild-missing-nonpersistent-cache")<<true<<true;
 }
 void actualConfigureCreatePublishStopAndReopen(){
  QFETCH(bool,originalNonpersistent);
  QFETCH(bool,missingCache);
  Profile area;app::SessionBridge bridge;ui::LibraryWindow window;wire(bridge,window);window.resize(1280,800);window.show();QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),packets(&bridge,&app::SessionBridge::publicationReady),catalogs(&bridge,&app::SessionBridge::publicationCatalogReady),closed(&bridge,&app::SessionBridge::sessionClosed);QSignalSpy catalogRequests(&window,&ui::LibraryWindow::publicationCatalogRequested);QSignalSpy librarySnapshots(&bridge,&app::SessionBridge::snapshotReady);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);navigate(window,ui::PublicationKind::Tracker);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Tracker,"tracker-configure-http")->isEnabled());auto initial=qvariant_cast<ui::PublicationCatalogPresentation>(catalogs.last()[0]);QVERIFY(!initial->listenerRunning);QVERIFY(initial->rows.empty());
  button(window,ui::PublicationKind::Tracker,"tracker-configure-http")->click();QTRY_VERIFY(!bridge.busy()&&last(packets)&&last(packets)->state==ui::PublicationState::ReviewReady);auto* dialog=window.findChild<ui::PublicationReviewDialog*>();QVERIFY(dialog&&dialog->isVisible());QVERIFY(dialog->findChild<QPlainTextEdit*>()->toPlainText().contains("NAT"));QVERIFY(!QFileInfo::exists(area.path+"/biglybt.config.saving"));const auto before=test::read(area.path+"/biglybt.config");dialog->reject();QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),5000);QCOMPARE(last(packets)->state,ui::PublicationState::Cancelled);QCOMPARE(test::read(area.path+"/biglybt.config"),before);
  packets.clear();button(window,ui::PublicationKind::Tracker,"tracker-configure-http")->click();QTRY_VERIFY(!bridge.busy()&&last(packets)&&last(packets)->state==ui::PublicationState::ReviewReady);dialog->findChild<QPushButton*>("publication-review-confirm")->click();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&terminal(packets),10000);QVERIFY2(last(packets)->committed,qPrintable(diagnostic(packets)));QTRY_VERIFY(button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->isEnabled());packets.clear();button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->click();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&terminal(packets),10000);QVERIFY2(last(packets)->backgroundAccepted,qPrintable(diagnostic(packets)));
  // Closing the page retires only GUI work, not the accepted listener.
  auto* trackerPage=window.publicationControls(ui::PublicationKind::Tracker)->parentWidget();const auto oldPage=window.publicationControls(ui::PublicationKind::Tracker)->page();QVERIFY(QMetaObject::invokeMethod(&window.mainTabs(),"tabCloseRequested",Qt::DirectConnection,Q_ARG(int,window.mainTabs().indexOf(trackerPage))));QTRY_VERIFY(!window.publicationControls(ui::PublicationKind::Tracker));navigate(window,ui::PublicationKind::Tracker);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Tracker,"tracker-stop-listener")->isEnabled());QVERIFY(window.publicationControls(ui::PublicationKind::Tracker)->page()!=oldPage);
  navigate(window,ui::PublicationKind::Shares);QTRY_VERIFY(!bridge.busy()&&window.publicationControls(ui::PublicationKind::Shares));auto* path=window.publicationControls(ui::PublicationKind::Shares)->findChild<QLineEdit*>("share-source-path");QVERIFY(path);path->setText(area.source);QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-review-file")->isEnabled());packets.clear();button(window,ui::PublicationKind::Shares,"share-review-file")->click();QTRY_VERIFY(!bridge.busy()&&last(packets)&&last(packets)->state==ui::PublicationState::ReviewReady);dialog->findChild<QPushButton*>("publication-review-confirm")->click();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&terminal(packets),15000);QVERIFY2(last(packets)->committed,qPrintable(diagnostic(packets)));QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());selectShare(window);QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-publish")->isEnabled());
  const auto config=area.path+"/sharing.config";
  const auto markNonpersistent=[&]{
    auto bytes=test::read(config);
    if(bytes.count("10:persistent4:true")!=1){return false;}
    bytes.replace("10:persistent4:true","10:persistent5:false");
    test::write(config,bytes);
    return true;
  };
  QString missingPath;
  if(originalNonpersistent){
    QVERIFY(markNonpersistent());
    if (missingCache) {
      const auto stored=core::Document::parse(test::read(config).toStdString());
      QVERIFY(stored && stored->find("resources") && stored->find("resources")->children.size()==1);
      const auto* cache=stored->find("resources")->children.front().find("ifile");
      QVERIFY(cache);
      missingPath=area.path+"/shares/"+QString::fromUtf8(cache->bytes);
      QVERIFY(QFile::remove(missingPath));
    }
    button(window,ui::PublicationKind::Shares,"publication-refresh")->click();
    QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());
    selectShare(window);
    QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-publish")->isEnabled());
  }
  for(int attempt=0;attempt<3;++attempt){packets.clear();button(window,ui::PublicationKind::Shares,"share-publish")->click();QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),20000);QVERIFY2(last(packets)->backgroundAccepted,qPrintable(diagnostic(packets)));QVERIFY(QFileInfo::exists(area.source));
   if (missingCache && attempt==0) {
     const auto rebuilt=core::Document::parse(test::read(config).toStdString());
     QVERIFY(rebuilt && rebuilt->find("resources") && rebuilt->find("resources")->children.size()==1);
     const auto* cache=rebuilt->find("resources")->children.front().find("ifile");
     QVERIFY(cache && QFileInfo::exists(area.path+"/shares/"+QString::fromUtf8(cache->bytes)));
     QVERIFY(!QFileInfo::exists(missingPath));
     QVERIFY(!QFileInfo::exists(area.path+"/BiglyBTC.sharing-intent"));
   }
   navigate(window,ui::PublicationKind::Tracker);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Tracker,"publication-refresh")->isEnabled());const auto oldCatalogCount=catalogs.size(),requestsBefore=catalogRequests.size();button(window,ui::PublicationKind::Tracker,"publication-refresh")->click();QCOMPARE(catalogRequests.size(),requestsBefore+1);const auto expected=qvariant_cast<ui::PublicationCatalogKey>(catalogRequests.last()[0]);QCOMPARE(expected.kind,ui::PublicationKind::Tracker);QCOMPARE(expected.page,window.publicationControls(ui::PublicationKind::Tracker)->page());
   const auto matchingTracker=[&]()->ui::PublicationCatalogPresentation{for(qsizetype i=oldCatalogCount;i<catalogs.size();++i){const auto p=qvariant_cast<ui::PublicationCatalogPresentation>(catalogs[i][0]);if(p&&p->key==expected){return p;}}return {};};
   const auto serving=[&]{const auto p=matchingTracker();return p&&p->listenerRunning&&p->rows.size()==1&&p->rows.front().canStop;};
   const auto evidence=[&]{const auto p=matchingTracker();QString value=QStringLiteral("attempt=%1 tracker request=%2 packets=%3 matched=%4").arg(attempt).arg(expected.request).arg(catalogs.size()-oldCatalogCount).arg(p?1:0);if(const auto action=last(packets)){value+=QStringLiteral(" action=%1").arg(action->message.left(2048));}if(!librarySnapshots.empty()){const auto actual=qvariant_cast<ui::Presentation>(librarySnapshots.last()[0]);if(actual){value+=QStringLiteral(" actualLibraryRows=%1").arg(actual->items.size());for(const auto& item:actual->items){value+=QStringLiteral(" [state=%1 admission=%2 detail=%3]").arg(item.state.left(256)).arg(item.providerAdmission).arg(item.networkStatus.left(512));}}}if(p){value+=QStringLiteral(" running=%1 rows=%2 serving=%3 warning=%4 runtime=%5").arg(p->listenerRunning?1:0).arg(p->rows.size()).arg(!p->rows.empty()&&p->rows.front().canStop?1:0).arg(p->warning.left(1024),p->runtime.left(2048));}return value;};QTRY_VERIFY2_WITH_TIMEOUT(!bridge.busy()&&serving(),qPrintable(evidence()),10000);
   navigate(window,ui::PublicationKind::Shares);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());selectShare(window);QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-stop")->isEnabled());if(attempt==0){const auto capture=qEnvironmentVariable("BIGLYBTC_PUBLICATION_CAPTURE_PATH");if(!capture.isEmpty()){QVERIFY(window.grab().save(capture,"PNG"));}}packets.clear();button(window,ui::PublicationKind::Shares,"share-stop")->click();QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);QVERIFY2(last(packets)->state==ui::PublicationState::Completed,qPrintable(diagnostic(packets)));QVERIFY(QFileInfo::exists(area.source));QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());selectShare(window);QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-publish")->isEnabled());
   if(attempt==1){QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==2,15000);navigate(window,ui::PublicationKind::Tracker);QTRY_VERIFY(button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->isEnabled());packets.clear();button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->click();QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);QVERIFY2(last(packets)->backgroundAccepted,qPrintable(diagnostic(packets)));navigate(window,ui::PublicationKind::Shares);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());button(window,ui::PublicationKind::Shares,"publication-refresh")->click();QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());selectShare(window);QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-publish")->isEnabled());}
  }
  if(!originalNonpersistent){QVERIFY(markNonpersistent());}
  const QByteArray payload("updated source kept by Remove Share");
  test::write(area.source, payload);
  button(window,ui::PublicationKind::Shares,"publication-refresh")->click();
  QTRY_VERIFY(!bridge.busy() && button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());
  selectShare(window);
  QTRY_VERIFY(!button(window,ui::PublicationKind::Shares,"share-stop")->isEnabled() &&
      !button(window,ui::PublicationKind::Shares,"share-publish")->isEnabled() &&
      button(window,ui::PublicationKind::Shares,"share-remove")->isEnabled());
  packets.clear();
  button(window,ui::PublicationKind::Shares,"share-remove")->click();
  QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);
  QVERIFY2(last(packets)->committed && !last(packets)->uncertain,qPrintable(diagnostic(packets)));
  QCOMPARE(test::read(area.source), payload);
  const auto savedShares = core::Document::parse(test::read(config).toStdString());
  QVERIFY(savedShares && savedShares->find("resources") && savedShares->find("resources")->children.empty());
  qInfo("PASS actual desktop preserves payload when removing the selected non-persistent share");
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 10000);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),2,15000);auto lease=storage::ProfileLease::acquire(area.path.toStdString());QVERIFY(lease);auto inventory=storage::ConfigFile::load(*lease,"downloads.config");QVERIFY(inventory);auto library=core::readLibrary(inventory->document());QVERIFY(library);QCOMPARE(library->downloads.size(),std::size_t{1});QCOMPARE(library->downloads[0].startup,core::StartupState::Stopped);
 }
 void ordinaryStoppedDownloadDoesNotGainVerificationAuthority(){
  Profile area;{
   auto lease=storage::ProfileLease::acquire(area.path.toStdString());QVERIFY(lease);auto tracker=tracker::EmbeddedTrackerService::open(*lease,area.path.toStdString(),77,tracker::TrackerServiceMode::Normal);QVERIFY(tracker);auto shares=sharing::SavedSharingService::open(*lease,area.path.toStdString(),77,sharing::SharingMode::Normal);QVERIFY(shares);QVERIFY((*tracker)->configure(*lease,77,{"127.0.0.1",0},{}));auto endpoint=(*tracker)->startListener(*lease,77,{});QVERIFY(endpoint);auto review=(*shares)->prepareCreatePersistent(*lease,77,area.source.toStdString(),core::SavedShareKind::File,*endpoint);QVERIFY(review);auto result=(*shares)->confirmCreate(*lease,77,review->key);QVERIFY(result&&result->selected);auto catalog=(*shares)->catalog(*lease,77);QVERIFY(catalog);auto handle=(*shares)->retainShare(*lease,77,*result->selected,catalog->generation);QVERIFY(handle);QVERIFY(storage::importTorrent(*lease,handle->metadata().source(),handle->description().intakeDestination,true));QVERIFY((*shares)->close());const auto joined=(*tracker)->close();QVERIFY(joined.listenerJoined&&joined.connectionsJoined&&joined.leaseReleased);
  }
  const auto before=test::read(area.path+"/downloads.config"),payload=test::read(area.source);app::SessionBridge bridge;ui::LibraryWindow window;wire(bridge,window);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),packets(&bridge,&app::SessionBridge::publicationReady),closed(&bridge,&app::SessionBridge::sessionClosed);QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);navigate(window,ui::PublicationKind::Tracker);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->isEnabled());button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->click();QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);QVERIFY2(last(packets)->backgroundAccepted,qPrintable(diagnostic(packets)));navigate(window,ui::PublicationKind::Shares);QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Shares,"publication-refresh")->isEnabled());selectShare(window);QTRY_VERIFY(button(window,ui::PublicationKind::Shares,"share-publish")->isEnabled());packets.clear();button(window,ui::PublicationKind::Shares,"share-publish")->click();QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);QCOMPARE(last(packets)->state,ui::PublicationState::Rejected);QVERIFY(!last(packets)->committed&&!last(packets)->backgroundAccepted);QVERIFY(last(packets)->message.contains("verified-seeding intent"));QCOMPARE(test::read(area.path+"/downloads.config"),before);QCOMPARE(test::read(area.source),payload);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void normalWorkerSeedsNewAndRegeneratedShareTorrents(){
  Profile area;
  const auto config=area.path+"/sharing.config";
  const auto directory=b(area.payload.toStdString());
  const auto row="d4:file"+directory+"9:recursivei1e4:typei3ee";
  test::write(config,QByteArray::fromStdString("d9:resourcesl"+row+"ee"));
  {
   auto lease=storage::ProfileLease::acquire(area.path.toStdString());
   QVERIFY(lease);
   auto tracker=tracker::EmbeddedTrackerService::open(*lease,area.path.toStdString(),91,tracker::TrackerServiceMode::Normal);
   QVERIFY(tracker&&(*tracker)->configure(*lease,91,{"127.0.0.1",0},{}));
   QVERIFY((*tracker)->close().leaseReleased);
   auto settings=storage::ConfigFile::load(*lease,"biglybt.config");
   QVERIFY(settings&&settings->document().replaceValue("Sharing Rescan Enable","i1e")
       &&settings->document().replaceValue("Sharing Rescan Period","i1e")&&settings->save(*lease));
  }
  app::SessionBridge bridge;
  ui::LibraryWindow window;
  wire(bridge,window);
  window.show();
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
  QSignalSpy packets(&bridge,&app::SessionBridge::publicationReady);
  QSignalSpy messages(&bridge,&app::SessionBridge::messageReady);
  QSignalSpy catalogs(&bridge,&app::SessionBridge::publicationCatalogReady);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  navigate(window,ui::PublicationKind::Tracker);
  QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->isEnabled());
  button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->click();
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&terminal(packets),10000);
  QVERIFY2(last(packets)->backgroundAccepted,qPrintable(diagnostic(packets)));
  const auto childCache=[&]()->QString{
   QFile snapshot(config);
   if (!snapshot.open(QIODevice::ReadOnly)) { return {}; }
   const auto catalog=sharing::readSharingValues(snapshot.readAll().toStdString());
   if (!catalog || catalog->rows.size()!=2 || catalog->rows.back().selected.file!=area.source.toStdString()) { return {}; }
   const auto cache=area.path+"/shares/"+QString::fromStdString(catalog->rows.back().selected.cacheFile);
   return QFileInfo::exists(cache)?cache:QString{};
  };
  const auto started=[&]{return std::ranges::count_if(messages, [](const auto& values) {
    return values.front().toString().startsWith("Actual payload verified and seeding");
  });};
  const auto observations=[&]{
    QStringList lines;
    for (const auto& values : messages) { lines.append(values.front().toString()); }
    return lines.join('\n');
  };
  QTRY_VERIFY_WITH_TIMEOUT(!childCache().isEmpty()&&started()==1,15000);
  const auto firstCache=childCache();
  const QByteArray replacement(98304,'t');
  test::write(area.source,replacement);
  QTRY_VERIFY2_WITH_TIMEOUT(!childCache().isEmpty()&&childCache()!=firstCache&&started()==2,qPrintable(observations()),20000);
  QVERIFY(!QFileInfo::exists(firstCache));
  QCOMPARE(test::read(area.source),replacement);

  QTRY_VERIFY(!bridge.busy()&&button(window,ui::PublicationKind::Tracker,"publication-refresh")->isEnabled());
  const auto priorCatalogs=catalogs.size();
  button(window,ui::PublicationKind::Tracker,"publication-refresh")->click();
  QTRY_VERIFY(!bridge.busy()&&catalogs.size()>priorCatalogs);
  const auto tracker=qvariant_cast<ui::PublicationCatalogPresentation>(catalogs.last()[0]);
  QVERIFY(tracker&&tracker->listenerRunning);
  QCOMPARE(tracker->rows.size(),std::size_t{2});
  QVERIFY(!tracker->rows.front().canStop&&tracker->rows.back().canStop);
  const auto metainfo=core::Document::parse(test::read(childCache()).toStdString());
  QVERIFY(metainfo);
  const auto torrent=storage::digestOriginalTorrentIdentity(*metainfo);
  QVERIFY(torrent);
  const auto key=torrent->originalKey.bytes();
  const QByteArray encodedKey(reinterpret_cast<const char*>(key.data()),static_cast<qsizetype>(key.size()));
  QUrl scrape(tracker->announceUrl);
  scrape.setPath(QStringLiteral("/scrape"));
  QNetworkAccessManager network;
  const QNetworkRequest request(QUrl::fromEncoded(scrape.toEncoded()+"?info_hash="+encodedKey.toPercentEncoding()));
  qint64 seeds=0;
  QElapsedTimer timer;
  timer.start();
  while (seeds==0&&timer.elapsed()<15000) {
   auto* reply=network.get(request);
   QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(),5000);
   const auto response=core::Document::parse(reply->readAll().toStdString());
   reply->deleteLater();
   QVERIFY(response);
   const auto* files=response->find("files");
   const auto* row=files?files->find({encodedKey.constData(),static_cast<std::size_t>(encodedKey.size())}):nullptr;
   const auto* complete=row?row->find("complete"):nullptr;
   QVERIFY(complete&&complete->type==core::Node::Type::Integer);
   seeds=complete->integer;
   if (seeds==0) { QTest::qWait(500); }
  }
  QCOMPARE(seeds,qint64{1});
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
 }
 void normalWorkerRestoresAndRunsForceStartTag_data() {
  QTest::addColumn<bool>("hostTorrent");
  QTest::addColumn<bool>("listenerRunning");
  QTest::addColumn<bool>("addHostAnnounce");
  QTest::addColumn<bool>("startHostAfterAdmission");
  QTest::newRow("force-start-and-script") << false << false << false << false;
  QTest::newRow("host-starts-listener") << true << false << true << false;
  QTest::newRow("host-preserves-listener") << true << true << true << false;
  QTest::newRow("host-keeps-original-announce") << true << false << false << false;
  QTest::newRow("start-host-on-live-torrent") << true << true << true << true;
  QTest::newRow("start-host-on-live-torrent-with-announce-disabled") << true << true << false << true;
 }
 void archivePublishShowsRemoteCountsInMyTracker_data() {
  QTest::addColumn<bool>("live");
  QTest::newRow("stopped-primary-scrape") << false;
  QTest::newRow("live-http-alternate") << true;
 }
 void archivePublishShowsRemoteCountsInMyTracker() {
  QFETCH(bool, live);
  Profile area;
  QTcpServer remote;
  QVERIFY(remote.listen(QHostAddress::LocalHost, 0));
  const auto announce = "http://127.0.0.1:" + std::to_string(remote.serverPort()) + "/announce";
  QTcpServer primary;
  if (live) { QVERIFY(primary.listen(QHostAddress::LocalHost, 0)); }
  const auto firstAnnounce = live ? "http://127.0.0.1:" + std::to_string(primary.serverPort()) + "/announce" : announce;
  const auto tiers = live ? "13:announce-listll" + b(firstAnnounce) + "el" + b(announce) + "ee" : std::string{};
  const auto payload = test::read(area.source);
  const auto torrent = area.root.path() + "/remote.torrent";
  const auto name = QFileInfo(area.source).fileName().toStdString();
  quint16 rpcPort = 0;
  if (!live) {
   QTcpServer reservation;
   QVERIFY(reservation.listen(QHostAddress::LocalHost));
   rpcPort = reservation.serverPort();
   const auto configPath = area.path + "/biglybt.config";
   auto config = core::Document::parse(test::read(configPath).toStdString());
   const auto tokenHash = QCryptographicHash::hash(QByteArrayView("generated-token"), QCryptographicHash::Sha1);
   QVERIFY(config && config->replaceValue("PluginInfo.xmwebui.enabled", "i1e") &&
       config->replaceValue("Plugin.xmwebui.Enable", "i1e") &&
       config->replaceValue("Plugin.xmwebui.Password Enable", "i1e") &&
       config->replaceValue("Plugin.xmwebui.Port", "i" + std::to_string(rpcPort) + "e") &&
       config->replaceValue("Plugin.xmwebui.Protocol", "4:HTTP") &&
       config->replaceValue("Plugin.xmwebui.Mode", "4:full") &&
       config->replaceValue("Plugin.xmwebui.User", b("generated-user")) &&
       config->replaceValue("Plugin.xmwebui.Password", b(tokenHash.toStdString())));
   test::write(configPath, QByteArray::fromStdString(config->serialize()));
  }
  std::string pieces;
  for (qsizetype offset = 0; offset < payload.size(); offset += 16384) {
   pieces += QCryptographicHash::hash(payload.mid(offset, 16384), QCryptographicHash::Sha1).toStdString();
  }
  test::write(torrent, QByteArray::fromStdString("d8:announce" + b(firstAnnounce) + tiers + "4:infod6:lengthi"
      + std::to_string(payload.size()) + "e4:name" + b(name) + "12:piece lengthi16384e6:pieces" + b(pieces) + "ee"));
  QByteArray hash;
  {
   auto lease = storage::ProfileLease::acquire(area.path.toStdString());
   QVERIFY(lease);
   const auto imported = storage::importTorrent(*lease, torrent.toStdString(), area.payload.toStdString(), true);
   QVERIFY(imported);
   hash = QByteArray::fromStdString(imported->hex());
   const auto stateFile = area.path + "/active/" + QString::fromUtf8(hash) + ".dat";
   auto state = core::Document::parse(test::read(stateFile).toStdString());
   QVERIFY(state && state->replaceValue("resume", "d4:datad11:resume data4:\1\1\1\1" "5:validi1eee"));
   auto attrs = core::Document::parse(core::encodeValue(*state->find("attributes")).value());
   QVERIFY(attrs && attrs->replaceValue("skipfss", "i0e") &&
       (live || attrs->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e")) &&
       state->replaceValue("attributes", attrs->serialize()));
   test::write(stateFile, QByteArray::fromStdString(state->serialize()));
   const auto inventoryFile = area.path + "/downloads.config";
   auto inventory = core::Document::parse(test::read(inventoryFile).toStdString());
   QVERIFY(inventory);
   auto row = core::Document::parse(core::encodeValue(inventory->find("downloads")->children.front()).value());
   QVERIFY(row && row->replaceValue("downloaded", "i1024e") && inventory->replaceValue("downloads", "l" + row->serialize() + "e"));
   test::write(inventoryFile, QByteArray::fromStdString(inventory->serialize()));
   const std::array<std::string, 1> tags{"Publish"};
   const auto archived = storage::archiveStoppedDownload(*lease, *imported, 1700000000000, tags);
   QVERIFY2(archived, archived ? "" : archived.error().message.c_str());
   const QByteArray actions = live ? "4:pp.8i1e7:pp.8192i1e" : "7:pp.8192i1e";
   test::write(area.path + "/tag.config", "d1:3d1:1d1:cd" + actions + "e1:n7:Publish1:oleeee");
  }
  int scrapes = 0;
  int primaryAnnounces = 0, selectedAnnounces = 0;
  QString failure;
  const auto key = QByteArray::fromHex(hash);
  const auto respond = [](QTcpSocket& socket, const QByteArray& body) {
   socket.write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
   socket.disconnectFromHost();
  };
  QObject::connect(&primary, &QTcpServer::newConnection, &primary, [&] {
   while (auto* socket = primary.nextPendingConnection()) {
    auto header = std::make_shared<QByteArray>();
    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket, header] {
     *header += socket->readAll();
     if (!header->contains("\r\n\r\n")) { return; }
     if (header->startsWith("GET /announce?")) { ++primaryAnnounces; }
     respond(*socket, "d14:failure reason19:Primary unavailablee");
    });
   }
  });
  QObject::connect(&remote, &QTcpServer::newConnection, &remote, [&] {
   while (auto* socket = remote.nextPendingConnection()) {
    auto header = std::make_shared<QByteArray>();
    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket, header] {
     *header += socket->readAll();
     if (!header->contains("\r\n\r\n")) { return; }
     const auto line = header->left(header->indexOf("\r\n"));
     if (live && line.startsWith("GET /announce?")) {
      ++selectedAnnounces;
      respond(*socket, "d8:completei5e10:incompletei6e8:intervali300e5:peers0:e");
      return;
     }
     const auto prefix = QByteArray("GET /scrape?info_hash=");
     if (!line.startsWith(prefix) || QByteArray::fromPercentEncoding(line.mid(prefix.size()).split(' ').front()) != key) {
      failure = QString::fromUtf8(line);
      socket->abort();
      return;
     }
     ++scrapes;
     respond(*socket, QByteArray("d5:filesd20:") + key + "d8:completei5e10:downloadedi9e10:incompletei6eeee");
    });
   }
  });
  app::SessionBridge bridge;
  ui::LibraryWindow window;
  wire(bridge, window);
  QSignalSpy sessions(&bridge, &app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy restores(&bridge, &app::SessionBridge::downloadArchiveLoaded);
  QSignalSpy catalogs(&bridge, &app::SessionBridge::publicationCatalogReady);
  QSignalSpy packets(&bridge, &app::SessionBridge::publicationReady);
  QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && sessions.size() == 1, 15000);
  QVERIFY(bridge.restoreArchivedDownloads(sessions.first().first().toULongLong(), {QString::fromUtf8(hash)}, false));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !restores.empty(), 15000);
  const auto restored = qvariant_cast<ui::DownloadArchivePresentation>(restores.last().first());
  QVERIFY(restored && restored->rows.empty() && restored->error.isEmpty());
  navigate(window, ui::PublicationKind::Tracker);
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !catalogs.empty(), 10000);
  if (live) {
   QTRY_VERIFY_WITH_TIMEOUT(primaryAnnounces > 0 && selectedAnnounces > 0, 25000);
  } else {
   QTRY_COMPARE_WITH_TIMEOUT(scrapes, 1, 25000);
  }
  QVERIFY2(failure.isEmpty(), qPrintable(failure));
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < 20000) {
   const auto catalog = qvariant_cast<ui::PublicationCatalogPresentation>(catalogs.last().first());
   QVERIFY(catalog && !catalog->listenerRunning && catalog->rows.size() == 1);
   if (catalog->rows.front().reason.contains("5 seeds, 6 leechers")) { break; }
   const auto count = catalogs.size();
   button(window, ui::PublicationKind::Tracker, "publication-refresh")->click();
   QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && catalogs.size() > count, 5000);
   QTest::qWait(200);
  }
  auto* controls = window.publicationControls(ui::PublicationKind::Tracker);
  auto* page = static_cast<ui::SavedHostingPage*>(controls->parentWidget());
  page->table().selectRow(0);
  QVERIFY(controls->findChild<QLabel*>("publication-status")->text().contains("5 seeds, 6 leechers"));
  if (!live) {
   QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
   QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
   QTRY_COMPARE_WITH_TIMEOUT(listening.size(), 1, 5000);
   QCOMPARE(listening.first().at(1).toUInt(), uint(rpcPort));
   QNetworkAccessManager client;
   client.setProxy(QNetworkProxy::NoProxy);
   QNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/transmission/rpc").arg(rpcPort)));
   request.setRawHeader("Authorization", "Basic " + QByteArray("generated-user:generated-token").toBase64());
   request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
   const QByteArray query = R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackerStats"]}})";
   auto* challenge = client.post(request, query);
   QTRY_VERIFY_WITH_TIMEOUT(challenge->isFinished(), 4000);
   QCOMPARE(challenge->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 409);
   const auto token = challenge->rawHeader("X-Transmission-Session-Id");
   QVERIFY(!token.isEmpty());
   request.setRawHeader("X-Transmission-Session-Id", token);
   auto* reply = client.post(request, query);
   QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 4000);
   const auto body = QJsonDocument::fromJson(reply->readAll()).object();
   QCOMPARE(body.value("result"), QJsonValue("success"));
   const auto rows = body.value("arguments").toObject().value("torrents").toArray();
   QCOMPARE(rows.size(), 1);
   const auto trackers = rows.first().toObject().value("trackerStats").toArray();
   QCOMPARE(trackers.size(), 5);
   const auto stats = trackers.first().toObject();
   QCOMPARE(stats.value("seederCount"), QJsonValue(5));
   QCOMPARE(stats.value("leecherCount"), QJsonValue(6));
   QCOMPARE(stats.value("downloadCount"), QJsonValue(9));
   QCOMPARE(stats.value("announceState"), QJsonValue(0));
   QCOMPARE(stats.value("lastAnnouncePeerCount"), QJsonValue(-1));
   QCOMPARE(stats.value("lastScrapeResult"), QJsonValue("Scrape OK"));
   QVERIFY(stats.value("lastAnnounceTime").toInteger() > 0);
   QVERIFY(stats.value("nextAnnounceTime").toInteger() > stats.value("lastAnnounceTime").toInteger());
  }
  auto* remove = button(window, ui::PublicationKind::Tracker, "tracker-remove-row");
  QVERIFY(remove->isEnabled());
  remove->click();
  QTRY_VERIFY_WITH_TIMEOUT(terminal(packets), 10000);
  QVERIFY2(last(packets)->committed, qPrintable(diagnostic(packets)));
  const auto saved = core::Document::parse(test::read(area.path + "/tracker.config").toStdString());
  QVERIFY(saved && saved->find("torrents") && saved->find("torrents")->children.empty());
  QCOMPARE(scrapes, live ? 0 : 1);
  QCOMPARE(test::read(area.source), payload);
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 10000);
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
 }
 void normalWorkerRestoresAndRunsForceStartTag(){
  QFETCH(bool, hostTorrent);
  QFETCH(bool, listenerRunning);
  QFETCH(bool, addHostAnnounce);
  QFETCH(bool, startHostAfterAdmission);
  Profile area;
  QTcpServer originalTracker;
  QVERIFY(originalTracker.listen(QHostAddress::LocalHost, 0));
  const auto originalAnnounce = "http://127.0.0.1:" + std::to_string(originalTracker.serverPort()) + "/announce";
  int originalAnnounces = 0;
  QObject::connect(&originalTracker, &QTcpServer::newConnection, &originalTracker, [&] {
   while (auto* peer = originalTracker.nextPendingConnection()) {
    auto header = std::make_shared<QByteArray>();
    QObject::connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
    QObject::connect(peer, &QTcpSocket::readyRead, peer, [&, peer, header] {
     *header += peer->readAll();
     if (!header->contains("\r\n\r\n")) { return; }
     if (header->startsWith("GET /announce?")) { ++originalAnnounces; }
     const QByteArray body = "d8:intervali300e5:peers0:e";
     peer->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
         + QByteArray::number(body.size()) + "\r\n\r\n" + body);
     peer->disconnectFromHost();
    });
   }
  });
  std::optional<core::TorrentHash> archivedHash;
  std::uint16_t trackerPort = 0;
  {
   auto lease=storage::ProfileLease::acquire(area.path.toStdString());
   QVERIFY(lease);
   auto tracker=tracker::EmbeddedTrackerService::open(*lease,area.path.toStdString(),93,tracker::TrackerServiceMode::Normal);
   auto shares=sharing::SavedSharingService::open(*lease,area.path.toStdString(),93,sharing::SharingMode::Normal);
   QVERIFY(tracker&&shares&&(*tracker)->configure(*lease,93,{"127.0.0.1",0},{}));
   auto endpoint=(*tracker)->startListener(*lease,93,{});
   QVERIFY(endpoint);
   trackerPort = endpoint->description().port;
   auto review=(*shares)->prepareCreatePersistent(*lease,93,area.source.toStdString(),core::SavedShareKind::File,*endpoint);
   QVERIFY(review);
   const auto created=(*shares)->confirmCreate(*lease,93,review->key);
   const auto catalog=(*shares)->catalog(*lease,93);
   QVERIFY(created&&created->selected&&catalog);
   const auto held=(*shares)->retainShare(*lease,93,*created->selected,catalog->generation);
   QVERIFY(held);
   const auto hash=storage::importTorrent(*lease,held->metadata().source(),held->description().intakeDestination,true);
   QVERIFY(hash);
   archivedHash=*hash;
   const auto active=area.path+"/active/"+QString::fromStdString(hash->hex())+".dat";
   auto state=core::Document::parse(test::read(active).toStdString());
   QVERIFY(state);
   if (hostTorrent) {
    QVERIFY(state->replaceValue("announce", b(originalAnnounce)));
    if (!addHostAnnounce) {
     const auto configFile = area.path + "/biglybt.config";
     auto config = core::Document::parse(test::read(configFile).toStdString());
     QVERIFY(config && config->replaceValue("Tracker Host Add Our Announce URLs", "i0e"));
     test::write(configFile, QByteArray::fromStdString(config->serialize()));
    }
   }
   const auto& layout=held->metadata().layout();
   const auto pieceCount=(layout.bytes+layout.pieceLength-1)/layout.pieceLength;
   // The share fixture just hashed this complete payload. Save the complete
   // checkpoint format an eligible stopped archive would already carry.
   QVERIFY(state->replaceValue("resume","d4:datad11:resume data"+b(std::string(static_cast<std::size_t>(pieceCount),'\1'))+"5:validi1eee"));
   test::write(active,QByteArray::fromStdString(state->serialize()));
   const std::array<std::string,1> tags{"Force"};
   const auto archived=storage::archiveStoppedDownload(*lease,*hash,1700000000000,tags);
   QVERIFY2(archived,archived ? "" : archived.error().message.c_str());
   if (startHostAfterAdmission) {
    const auto key = hash->bytes();
    const auto identifier = b({reinterpret_cast<const char*>(key.data()), key.size()});
    test::write(area.path + "/tracker.config", QByteArray::fromStdString("d8:torrentsld4:hash" + identifier
        + "7:passivei0e10:persistenti1e6:statusi1eeee"));
   }
   const auto actions = hostTorrent ? (startHostAfterAdmission ? "" : "7:pp.4096i1e7:pp.8192i1e")
       : "7:eos.scr" + b("plugin(simpleapi,method=addtag&tag=From+archive;method=setcategory&category=Restored+category;"
           "method=alert&type=info&caption=Restored&details=Verified;method=playsound&file=%3Cdefault%3E)")
           + "5:pp.32i1e";
   test::write(area.path+"/tag.config", QByteArray::fromStdString("d1:3d1:1d1:cd" + actions + "4:pp.8i1ee1:n5:Force1:oleeee"));
  }
  app::SessionBridge bridge;
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy library(&bridge,&app::SessionBridge::snapshotReady);
  QSignalSpy archive(&bridge,&app::SessionBridge::downloadArchiveLoaded);
  QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
  QSignalSpy catalogs(&bridge,&app::SessionBridge::publicationCatalogReady);
  QSignalSpy publications(&bridge,&app::SessionBridge::publicationReady);
  QSignalSpy categories(&bridge,&app::SessionBridge::categoryCommandFinished);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  const auto hash=QString::fromStdString(archivedHash->hex());
  const auto session = sessions.first().first().toULongLong();
  quint64 previousCategoryGeneration = 0;
  if (!hostTorrent) {
   ui::CategoryCommand read;
   read.session = session;
   read.request = 1;
   QVERIFY(bridge.categoryCommand(read));
   QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && categories.size() == 1, 10000);
   const auto catalog = qvariant_cast<ui::CategoryCommandPresentation>(categories.first().first());
   QVERIFY(catalog && catalog->status == ui::CategoryCommandStatus::Loaded);
   previousCategoryGeneration = catalog->generation;
  }
  QTcpSocket retainedConnection;
  if (listenerRunning) {
   QVERIFY(bridge.publicationCatalog({session, 1, 1, ui::PublicationKind::Tracker}));
   QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !catalogs.empty(), 10000);
   const auto catalog = qvariant_cast<ui::PublicationCatalogPresentation>(catalogs.last().first());
   QVERIFY(catalog && !catalog->listenerRunning);
   ui::PublicationCommand start;
   start.key = {session, 1, 2, catalog->generation, ui::PublicationKind::Tracker, ui::PublicationAction::StartListener};
   start.receiver = std::make_shared<std::stop_source>();
   QVERIFY(bridge.publicationCommand(start));
   QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && terminal(publications), 10000);
   QVERIFY2(last(publications)->backgroundAccepted, qPrintable(diagnostic(publications)));
   retainedConnection.connectToHost(QHostAddress::LocalHost, trackerPort);
   QTRY_COMPARE(retainedConnection.state(), QAbstractSocket::ConnectedState);
  }
  QVERIFY(bridge.restoreArchivedDownloads(session,{hash},false));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!archive.empty(),15000);
  const auto restored=qvariant_cast<ui::DownloadArchivePresentation>(archive.last().first());
  QVERIFY(restored);
  QVERIFY2(restored->error.isEmpty(),qPrintable(restored->error));
  QVERIFY(restored->rows.empty());
  const auto live=[&] {
   if (library.empty()) { return false; }
   const auto snapshot=qvariant_cast<ui::Presentation>(library.last().first());
   return snapshot&&std::ranges::any_of(snapshot->items,[&](const auto& row) {
    return row.hash==hash&&row.providerAdmission!=0;
   });
  };
  QTRY_VERIFY_WITH_TIMEOUT(live(),10000);
  const auto inventory=core::Document::parse(test::read(area.path+"/downloads.config").toStdString());
  QVERIFY(inventory);
  const auto saved=core::readLibrary(*inventory);
  QVERIFY(saved&&saved->downloads.size()==1&&saved->downloads.front().forceStart);
  if (!hostTorrent) {
   QVERIFY(restored->notifications.size()==2);
   const auto* alert=std::get_if<core::ArchiveAlert>(&restored->notifications[0]);
   const auto* sound=std::get_if<core::ArchiveSound>(&restored->notifications[1]);
   QVERIFY(alert&&alert->caption=="Restored"&&alert->details.ends_with("\n\nVerified")&&!alert->error);
   QVERIFY(sound&&sound->file=="<default>");
   const auto tags = core::readSavedDownloadTags(test::read(area.path + "/tag.config").toStdString());
   QVERIFY(tags && std::ranges::any_of(tags->tags, [&](const auto& tag) {
    return tag.rawName == "From archive" && tag.uniqueHashes == std::vector{*archivedHash};
   }));
   const auto state = core::Document::parse(test::read(area.path + "/active/" + hash + ".dat").toStdString());
   QVERIFY(state && state->find("attributes") && state->find("attributes")->find("category"));
   QCOMPARE(state->find("attributes")->find("category")->bytes, std::string_view("Restored category"));
   const auto current = qvariant_cast<ui::Presentation>(library.last().first());
   QVERIFY(current);
   ui::CategoryCommand stale;
   stale.session = session;
   stale.request = 2;
   stale.generation = previousCategoryGeneration;
   stale.kind = ui::CategoryCommandKind::Assign;
   stale.target = {hash, current->revision};
   QVERIFY(bridge.categoryCommand(stale));
   QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && categories.size() == 2, 10000);
   const auto catalog = qvariant_cast<ui::CategoryCommandPresentation>(categories.last().first());
   QVERIFY(catalog && catalog->status == ui::CategoryCommandStatus::Rejected && catalog->categories);
   QVERIFY(std::ranges::any_of(catalog->categories->categories, [](const auto& category) {
    return category.name == "Restored category";
   }));
  }
  const auto binaryHash = QByteArray::fromHex(hash.toUtf8());
  const auto scrape = "GET /scrape?info_hash=" + binaryHash.toPercentEncoding() + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  int localSeeds = 0;
  const auto checkScrape = [&](QTcpSocket& socket) {
   if (socket.state() != QAbstractSocket::ConnectedState) {
    socket.connectToHost(QHostAddress::LocalHost, trackerPort);
    QTRY_COMPARE(socket.state(), QAbstractSocket::ConnectedState);
   }
   QCOMPARE(socket.write(scrape), scrape.size());
   QTRY_COMPARE_WITH_TIMEOUT(socket.state(), QAbstractSocket::UnconnectedState, 5000);
   const auto reply = socket.readAll();
   const auto header = reply.indexOf("\r\n\r\n");
   QVERIFY(reply.startsWith("HTTP/1.1 200") && header >= 0);
   const auto response = core::Document::parse(reply.mid(header + 4).toStdString());
   const auto* files = response ? response->find("files") : nullptr;
   const auto* row = files ? files->find({binaryHash.constData(), static_cast<std::size_t>(binaryHash.size())}) : nullptr;
   const auto* complete = row ? row->find("complete") : nullptr;
   QVERIFY(complete && complete->type == core::Node::Type::Integer);
   localSeeds = static_cast<int>(complete->integer);
  };
  const auto checkHostedSeed = [&] {
   QElapsedTimer announceTime;
   announceTime.start();
   while (localSeeds != 1 && announceTime.elapsed() < 15000) {
    QTest::qWait(200);
    QTcpSocket probe;
    checkScrape(probe);
   }
   QCOMPARE(localSeeds, 1);
   if (!startHostAfterAdmission) { QCOMPARE(originalAnnounces, 0); }
  };
  if (hostTorrent) {
   if (listenerRunning) { QCOMPARE(retainedConnection.state(), QAbstractSocket::ConnectedState); }
   checkScrape(retainedConnection);
   if (startHostAfterAdmission) {
    QTRY_VERIFY_WITH_TIMEOUT(originalAnnounces > 0, 10000);
    const auto before = qvariant_cast<ui::Presentation>(library.last().first());
    QVERIFY(before);
    const auto retained = std::ranges::find(before->items, hash, &ui::LibraryItem::hash);
    QVERIFY(retained != before->items.end() && retained->providerAdmission);
    QVERIFY(bridge.publicationCatalog({session, 1, 3, ui::PublicationKind::Tracker}));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && catalogs.size() >= 2, 10000);
    const auto catalog = qvariant_cast<ui::PublicationCatalogPresentation>(catalogs.last().first());
    QVERIFY(catalog && catalog->rows.size() == 1 && catalog->rows.front().canStart);
    publications.clear();
    ui::PublicationCommand start;
    start.key = {session, 1, 4, catalog->generation, ui::PublicationKind::Tracker, ui::PublicationAction::StartHost};
    start.row = catalog->rows.front().row;
    start.receiver = std::make_shared<std::stop_source>();
    QVERIFY(bridge.publicationCommand(start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && terminal(publications), 10000);
    QVERIFY2(last(publications)->state == ui::PublicationState::Completed, qPrintable(diagnostic(publications)));
    const auto after = qvariant_cast<ui::Presentation>(library.last().first());
    QVERIFY(after);
    const auto same = std::ranges::find(after->items, hash, &ui::LibraryItem::hash);
    QVERIFY(same != after->items.end());
    QCOMPARE(same->providerAdmission, retained->providerAdmission);
   }
   if (addHostAnnounce) {
    checkHostedSeed();
   } else {
    QTRY_VERIFY_WITH_TIMEOUT(originalAnnounces > 0, 10000);
    QTcpSocket probe;
    checkScrape(probe);
    QCOMPARE(localSeeds, 0);
   }
   const auto tracker = core::readSavedHosting(core::Document::parse(test::read(area.path+"/tracker.config").toStdString()).value());
   QVERIFY(tracker && tracker->records.size() == 1 && tracker->records.front().status == 2
       && tracker->records.front().passive == false);
  }
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
  if (hostTorrent) {
   const auto state = core::Document::parse(test::read(area.path + "/active/" + hash + ".dat").toStdString());
   QVERIFY(state && state->find("announce") && state->find("announce")->bytes == originalAnnounce
       && !state->find("announce-list"));
   app::SessionBridge reopened;
   QSignalSpy ready(&reopened, &app::SessionBridge::columnLayoutSessionReady);
   QSignalSpy closedAgain(&reopened, &app::SessionBridge::sessionClosed);
   QVERIFY(reopened.openNormal(area.path.toStdString()));
   QTRY_VERIFY_WITH_TIMEOUT(!reopened.busy() && ready.size() == 1, 15000);
   QTcpSocket socket;
   checkScrape(socket);
   if (addHostAnnounce) { checkHostedSeed(); }
   QVERIFY(reopened.closeSession());
   QTRY_COMPARE_WITH_TIMEOUT(closedAgain.size(), 1, 15000);
  }
 }
 void previewAndForgedDomainCannotStartOrCreate_data(){QTest::addColumn<bool>("preview");QTest::newRow("preview-zero-effects")<<true;QTest::newRow("normal-wrong-service-domain")<<false;}
 void previewAndForgedDomainCannotStartOrCreate(){
  QFETCH(bool,preview);Profile area;const auto before=test::read(area.path+"/biglybt.config");app::SessionBridge bridge;ui::LibraryWindow window;wire(bridge,window,preview);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::publicationCatalogReady),packets(&bridge,&app::SessionBridge::publicationReady),closed(&bridge,&app::SessionBridge::sessionClosed);QVERIFY(preview?bridge.open(area.path.toStdString(),0):bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);navigate(window,ui::PublicationKind::Tracker);QTRY_VERIFY(!bridge.busy()&&!catalogs.empty());const auto actual=qvariant_cast<ui::PublicationCatalogPresentation>(catalogs.last()[0]);QVERIFY(!actual->listenerRunning);QCOMPARE(actual->normal,!preview);if(preview){QVERIFY(!button(window,ui::PublicationKind::Tracker,"tracker-start-listener")->isEnabled());}ui::PublicationCommand forged;forged.key={actual->key.session,actual->key.page,actual->key.request+100,actual->generation,ui::PublicationKind::Tracker,preview?ui::PublicationAction::StartListener:ui::PublicationAction::ReviewFile};forged.path=area.source;forged.receiver=std::make_shared<std::stop_source>();QVERIFY(bridge.publicationCommand(forged));QTRY_VERIFY(!bridge.busy()&&terminal(packets));QCOMPARE(last(packets)->state,ui::PublicationState::Rejected);QVERIFY(!bridge.confirmPublication({forged.key,1}));QCOMPARE(test::read(area.path+"/biglybt.config"),before);QCOMPARE(test::read(area.source),QByteArray(65536,'s'));QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
};
QTEST_MAIN(PublicationBridgeTests)
#include "publication_bridge_tests.moc"
