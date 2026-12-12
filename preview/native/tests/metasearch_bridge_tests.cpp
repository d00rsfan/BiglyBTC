// SPDX-License-Identifier: GPL-2.0-or-later
#include "session_bridge.hpp"
#include "library_window.hpp"
#include "metasearch_page.hpp"
#include "torrent_intake_dialog.hpp"
#include "metasearch_fixture.hpp"
#include "metasearch_metainfo_fetch.hpp"
#include "biglybtc/library.hpp"
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QFileInfo>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkProxy>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTableView>
#include <QTableWidget>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtTest>
using namespace biglybtc;
namespace {
namespace f=metasearch_fixture;namespace w=rss_fixture;namespace s=search;
QByteArray metadata(){return f::dictionary({{"future",w::b("opaque-metainfo")},{"info",f::dictionary({{"length",f::integer(1)},{"name",w::b("Owned search")},{"piece length",f::integer(16384)},{"pieces",w::b(QByteArray(20,'x'))}})}});}
QByteArray response(const std::string& direct){QJsonArray rows;rows.push_back(QJsonObject{{"title",QStringLiteral("Owned μ <b>literal</b>")},{"size","1024"},{"seeds","7"},{"peers","2"},{"download",QString::fromStdString(direct)}});rows.push_back(QJsonObject{{"title","Visible magnet"},{"seeds","99"},{"download","magnet:?xt=urn:btih:0123456789012345678901234567890123456789"}});return QJsonDocument(QJsonObject{{"rows",rows}}).toJson(QJsonDocument::Compact);}
quint16 port(){for(unsigned n=0;n<16;++n){w::Server reservation;const auto p=reservation.serverPort();QUdpSocket udp;if(udp.bind(QHostAddress::LocalHost,p,QAbstractSocket::DontShareAddress)){udp.close();reservation.close();return p;}}throw std::runtime_error("Cannot reserve independent Normal Host TCP/UDP endpoint");}
void prepare(f::Profile& area, bool enableRpc = false){
 const auto peer=port();auto config=storage::ConfigFile::load(*area.lease,"biglybt.config");w::require(bool(config),"Actual private settings missing");
 for(const auto* name:{"Download History Enabled","TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Peer Source Selection Default.Tracker","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable","IPV6 Enable Support"}){w::require(bool(config->document().replaceValue(name,"i0e")),"Cannot isolate private saved settings");}
 if(enableRpc){w::require(bool(config->document().replaceValue("TCP.Listen.Port.Enable","i1e")),"Cannot enable the private RPC fixture owner");}
 for(const auto* name:{"TCP.Listen.Port","UDP.Listen.Port","UDP.NonData.Listen.Port"}){w::require(bool(config->document().replaceValue(name,f::integer(peer).toStdString())),"Cannot set private listener port");}
 const auto payload=area.root.filePath("payload");w::require(QDir().mkpath(payload),"Cannot create actual destination");
 w::require(bool(config->document().replaceValue("Bind IP","9:127.0.0.1"))&&bool(config->document().replaceValue("Enforce Bind IP","i1e"))&&bool(config->document().replaceValue("Default save path",w::b(payload.toUtf8()).toStdString()))&&bool(config->save(*area.lease)),"Cannot save private bind/destination");
 w::require(bool(storage::ConfigFile::createMissing(*area.lease,"downloads.config","d9:downloadslee"))&&bool(storage::ConfigFile::createMissing(*area.lease,"tables.config","de")),"Cannot create actual empty inventory");area.lease.reset();
}
app::SessionBridge::MetasearchFetchFactory factory(f::Profile& area,std::atomic<int>& calls){return [&area,&calls](const storage::ProfileLease& lease,const std::filesystem::path& path,quint64 session,const ui::MetasearchEngineKey& selected,const QString& query,std::stop_token receiver){++calls;auto actual=s::MetasearchHttpFetch::openFixture(lease,path,session,{static_cast<std::size_t>(selected.sourceIndex),selected.id,selected.uid.toStdString()},query.toUtf8().toStdString(),area.endpoint(),receiver);return actual?std::move(*actual):std::unique_ptr<s::MetasearchHttpFetch>{};};}
app::SessionBridge::MetasearchMetainfoFactory metaFactory(f::Profile& area,std::atomic<int>& calls,bool detached=false){return [&area,&calls,detached](const storage::ProfileLease& lease,const std::filesystem::path& path,quint64 session,const s::SavedMetasearchResultHandle& actual,std::stop_token receiver){++calls;auto opened=s::MetasearchMetainfoFetch::openFixture(lease,path,session,actual,area.endpoint(),detached?std::stop_token{}:receiver);return opened?std::move(*opened):std::unique_ptr<s::MetasearchMetainfoFetch>{};};}
void wire(app::SessionBridge& bridge,ui::LibraryWindow& window,bool preview=false){using B=app::SessionBridge;using W=ui::LibraryWindow;window.setOfflinePreview(preview);
 QObject::connect(&bridge,&B::snapshotReady,&window,&W::setPresentation);QObject::connect(&bridge,&B::columnLayoutSessionReady,&window,&W::beginColumnLayoutSession);QObject::connect(&bridge,&B::busyChanged,&window,&W::setBusy);QObject::connect(&bridge,&B::intakeDefaultsReady,&window,&W::setIntakeDefaults);
 QObject::connect(&bridge,&B::metasearchCatalogReady,&window,&W::setMetasearchCatalog);QObject::connect(&bridge,&B::metasearchReady,&window,&W::setMetasearchResult);QObject::connect(&bridge,&B::metasearchDownloadReady,&window,&W::setMetasearchDownloadResult);QObject::connect(&bridge,&B::torrentIntakeFinished,&window,&W::setTorrentIntakeFinished);
 QObject::connect(&window,&W::metasearchCatalogRequested,&bridge,[&](ui::MetasearchCatalogKey key){if(!bridge.metasearchCatalog(key)){window.rejectMetasearchCatalog(key);}});QObject::connect(&window,&W::metasearchRequested,&bridge,[&](ui::MetasearchQueryCommand command){if(!bridge.metasearchQuery(command)){window.rejectMetasearchSearch(command);}});QObject::connect(&window,&W::metasearchCancelRequested,&bridge,&B::cancelMetasearch);QObject::connect(&window,&W::metasearchDownloadRequested,&bridge,[&](ui::MetasearchDownloadCommand command){if(!bridge.metasearchDownload(command)){window.rejectMetasearchDownload(command);}});QObject::connect(&window,&W::metasearchDownloadCancelRequested,&bridge,&B::cancelMetasearchDownload);QObject::connect(&window,&W::torrentIntakeSubmitted,&bridge,[&](ui::TorrentIntakeSubmission submission){if(!bridge.importTorrentFiles(submission)){window.rejectTorrentIntakeSubmission(submission);}});
}
ui::MetasearchPresentation last(const QSignalSpy& packets){return packets.empty()?ui::MetasearchPresentation{}:qvariant_cast<ui::MetasearchPresentation>(packets.last()[0]);}
bool terminal(const QSignalSpy& packets){const auto p=last(packets);return p&&(p->state==ui::MetasearchState::Ready||p->state==ui::MetasearchState::Rejected||p->state==ui::MetasearchState::Cancelled);}
ui::MetasearchDownloadPresentation download(const QSignalSpy& packets){return packets.empty()?ui::MetasearchDownloadPresentation{}:qvariant_cast<ui::MetasearchDownloadPresentation>(packets.last()[0]);}
bool downloadTerminal(const QSignalSpy& packets){const auto p=download(packets);return p&&p->state!=ui::MetasearchDownloadState::Started;}
QString diagnostic(const QSignalSpy& packets){const auto p=last(packets);return p?QString("state=%1 rows=%2 message=%3").arg(static_cast<int>(p->state)).arg(p->rows.size()).arg(p->message.left(512)):QString("no packets");}
void submit(ui::LibraryWindow& window){auto* page=window.metasearchPage();w::require(page,"Actual search page missing");page->findChild<QLineEdit*>("metasearch-query")->setText(QStringLiteral("linux μ"));page->findChild<QPushButton*>("metasearch-submit")->click();}
int directRow(QTableWidget& table){for(int row=0;row<table.rowCount();++row){if(table.item(row,0)->text().startsWith("Owned")){return row;}}return -1;}

QByteArray rpcExchange(quint16 port, const QByteArray& request) {
  QTcpSocket socket;
  socket.setProxy(QNetworkProxy::NoProxy);
  socket.connectToHost(QHostAddress::LocalHost, port);
  w::require(QTest::qWaitFor([&] { return socket.state() == QAbstractSocket::ConnectedState; }, 4000), "Connect to the local RPC listener");
  w::require(socket.write(request) == request.size(), "Send the local search request");
  QByteArray bytes;
  w::require(QTest::qWaitFor([&] {
    bytes += socket.readAll();
    return socket.state() == QAbstractSocket::UnconnectedState;
  }, 5000), "Receive the local search reply");
  return bytes;
}
}
class MetasearchBridgeTests final:public QObject {
 Q_OBJECT
private slots:
 void searchRpcDrainsEachEngineInBothFormatsAndCancelsOutstandingWork() {
  w::Server first, second;
  second.holdReply = true;
  const QString hash = QStringLiteral("CI2FM6ASGRLHQERUKZ4BENBWPAJDIVTY");
  const QJsonObject row{{"title", QStringLiteral("Owned μ")}, {"size", "1024"}, {"seeds", "7"},
      {"peers", "2"}, {"hash", hash}, {"date", "2026-01-01T03:04:05Z"}, {"rank", "0.5"}};
  auto duplicate = row;
  duplicate.insert("title", "Duplicate hash");
  first.body = QJsonDocument(QJsonObject{{"rows", QJsonArray{row, duplicate}}}).toJson(QJsonDocument::Compact);
  second.body = QByteArrayLiteral("{\"rows\":[{\"title\":\"Second engine result\"}]}");
  f::Profile area(first.url("/search?q=%s"));
  auto saved = core::Document::parse(f::engine(first.url("/search?q=%s")).toStdString());
  QVERIFY(saved && saved->find("web.maps"));
  auto maps = core::encodeValue(*saved->find("web.maps"));
  QVERIFY(maps && !maps->empty());
  maps->pop_back();
  *maps += (f::mapping("hash", 200) + f::mapping("date", 2) + f::mapping("rank", 201) + 'e').toStdString();
  QVERIFY(saved->replaceValue("web.maps", *maps));
  area.setRows(QByteArray::fromStdString(saved->serialize()) + f::engine(second.url("/search?q=%s"), 8, "secondary-json"));
  prepare(area, true);
  const auto inventory = f::bytes(area.path + "/downloads.config");
  std::atomic<int> queries{0};
  app::SessionBridge bridge(nullptr, {}, {}, {}, {}, {}, {}, {}, {}, {}, factory(area, queries));
  QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady), endpoints(&bridge, &app::SessionBridge::localRpcReady),
      closed(&bridge, &app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !ready.isEmpty(), 10000);
  QVERIFY(bridge.startLocalRpc(0, "generated-user", "generated-token"));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && endpoints.size() == 1, 10000);
  const auto rpcPort = static_cast<quint16>(endpoints.last()[1].toUInt());
  QVERIFY(rpcPort);
  const QByteArray auth = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
  QByteArray session;
  const auto wire = [&](const QByteArray& body, bool authorized = true) {
    return rpcExchange(rpcPort, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(rpcPort) +
        "\r\n" + (authorized ? auth : QByteArray{}) + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
  };
  const auto challenge = wire({});
  constexpr QByteArrayView sessionHeader("\r\nx-transmission-session-id: ");
  const auto startHeader = challenge.toLower().indexOf(sessionHeader);
  QVERIFY(startHeader >= 0);
  const auto startValue = startHeader + sessionHeader.size();
  const auto token = challenge.mid(startValue, challenge.indexOf("\r\n", startValue) - startValue);
  QVERIFY(!token.isEmpty());
  session = "X-Transmission-Session-Id: " + token + "\r\n";
  const auto rpc = [&](QString method, const QJsonObject& args, bool modern = false) {
    QJsonObject call{{"method", method}};
    if (modern) { call.insert("jsonrpc", "2.0"); call.insert("id", 20); }
    call.insert(modern ? "params" : "arguments", args);
    const auto response = wire(QJsonDocument(call).toJson(QJsonDocument::Compact));
    return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
  };
  QVERIFY(wire(R"({"method":"vuze-search-start","arguments":{"expression":"denied"}})", false).startsWith("HTTP/1.1 401"));
  const auto begin = rpc("vuze-search-start", {{"expression", QStringLiteral("linux μ")}});
  QCOMPARE(begin.value("result"), QJsonValue("success"));
  const auto opened = begin.value("arguments").toObject();
  const auto sid = opened.value("sid").toString();
  QVERIFY(QRegularExpression(QStringLiteral("^[A-Z2-7]{26}$")).match(sid).hasMatch());
  auto engines = opened.value("engines").toArray();
  QCOMPARE(engines.size(), 2);
  const auto primary = engines.first().toObject();
  QCOMPARE(primary.value("id"), QJsonValue("owned-json"));
  QCOMPARE(primary.value("type"), QJsonValue("json"));
  QCOMPARE(primary.value("selected"), QJsonValue("manual"));
  QCOMPARE(primary.value("source"), QJsonValue("local"));
  QTRY_VERIFY_WITH_TIMEOUT(!second.requests.isEmpty(), 10000);
  QCOMPARE(queries.load(), 2);
  QCOMPARE(first.requests.size(), 1);
  QVERIFY(first.requests.first().startsWith("GET /search?q=linux+%CE%BC "));
  const QJsonObject select{{"sid", sid}};
  const auto partial = rpc("vuze_search_get_results", select, true).value("result").toObject();
  QCOMPARE(partial.value("complete"), QJsonValue(false));
  QCOMPARE(partial.value("sid"), QJsonValue(sid));
  const auto entries = partial.value("engines").toArray();
  QCOMPARE(entries.size(), 2);
  const auto finished = entries.first().toObject();
  QCOMPARE(finished.value("complete"), QJsonValue(true));
  const auto results = finished.value("results").toArray();
  QCOMPARE(results.size(), 1);
  const auto hit = results.first().toObject();
  QCOMPARE(hit.value("n"), row.value("title"));
  QCOMPARE(hit.value("lb"), QJsonValue("1024"));
  QCOMPARE(hit.value("s"), QJsonValue("7"));
  QCOMPARE(hit.value("p"), QJsonValue("2"));
  QCOMPARE(hit.value("h"), QJsonValue(hash));
  QCOMPARE(hit.value("ts"), QJsonValue("1767236645000"));
  QCOMPARE(hit.value("l"), QJsonValue("1.0 kB"));
  QCOMPARE(hit.value("r"), QJsonValue("0.5"));
  const auto repeated = rpc("vuze-search-get-results", select).value("arguments").toObject();
  QVERIFY(!repeated.value("engines").toArray().first().toObject().contains("results"));
  second.release();
  QJsonObject lastReply;
  const auto readFinal = [&] {
    if (!lastReply.value("complete").toBool()) {
      lastReply = rpc("vuze-search-get-results", select).value("arguments").toObject();
    }
    return lastReply.value("complete").toBool();
  };
  QTRY_VERIFY_WITH_TIMEOUT(readFinal(), 10000);
  QCOMPARE(lastReply.value("engines").toArray().last().toObject().value("results").toArray().first().toObject().value("n"),
      QJsonValue("Second engine result"));
  QVERIFY(rpc("vuze_search_get_results", select, true).contains("error"));

  first.holdReply = true;
  const auto next = rpc("vuze_search_start", {{"expression", "cancel me"}}, true).value("result").toObject().value("sid");
  QVERIFY(next.isString() && next.toString() != sid);
  QTRY_COMPARE_WITH_TIMEOUT(first.requests.size(), 2, 10000);
  const QJsonObject cancel{{"sid", next}};
  QCOMPARE(rpc("vuze_search_cancel", cancel, true).value("result").toObject().value("complete"), QJsonValue(true));
  QVERIFY(rpc("vuze_search_get_results", cancel, true).contains("error"));
  QCOMPARE(second.requests.size(), 1);
  first.release();
  second.rawReply = "HTTP/1.1 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  const auto fresh = rpc("vuze_search_start", {{"expression", "one engine fails"}}, true).value("result").toObject().value("sid");
  QVERIFY(fresh.isString());
  const QJsonObject failedSearch{{"sid", fresh}};
  bool obtainedFirst = false;
  lastReply = {};
  const auto finishWithFailure = [&] {
    if (lastReply.value("complete").toBool()) { return true; }
    lastReply = rpc("vuze_search_get_results", failedSearch, true).value("result").toObject();
    const auto perEngine = lastReply.value("engines").toArray();
    if (!perEngine.isEmpty()) { obtainedFirst |= !perEngine.first().toObject().value("results").toArray().isEmpty(); }
    return lastReply.value("complete") == QJsonValue(true);
  };
  QTRY_VERIFY_WITH_TIMEOUT(finishWithFailure(), 10000);
  QVERIFY(obtainedFirst);
  QVERIFY(lastReply.value("engines").toArray().last().toObject().value("error").isString());
  QCOMPARE(f::bytes(area.path + "/downloads.config"), inventory);
  QCOMPARE(f::bytes(area.path + "/metasearch.config"), area.primary);
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
 }

 void i2pResultIsReviewedAndSavedStoppedOnI2p() {
  w::Server proxy;
  proxy.body=response("i2p:http://results.i2p/owned.torrent");
  f::Profile area("i2p:http://search.i2p/search?q=%s");
  w::configureI2pProxy(area.path,proxy.serverPort());
  prepare(area);
  const auto before=f::bytes(area.path+"/downloads.config");
  app::SessionBridge bridge;
  ui::LibraryWindow window;
  wire(bridge,window);
  window.show();
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady);
  QSignalSpy packets(&bridge,&app::SessionBridge::metasearchReady);
  QSignalSpy downloads(&bridge,&app::SessionBridge::metasearchDownloadReady);
  QSignalSpy imports(&bridge,&app::SessionBridge::torrentIntakeFinished);
  QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);

  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  window.findChild<QAction*>("classic-search")->trigger();
  QTRY_VERIFY(!bridge.busy()&&catalogs.size()==1);
  submit(window);
  QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);
  QCOMPARE(last(packets)->state,ui::MetasearchState::Ready);
  QCOMPARE(proxy.requests.size(),qsizetype{1});
  const auto& rows=last(packets)->rows;
  const auto magnet=std::ranges::find(rows,QStringLiteral("Visible magnet"),&ui::MetasearchResultRow::title);
  QVERIFY(magnet!=rows.end()&&!magnet->downloadable);
  auto* page=window.metasearchPage();
  auto* table=page->findChild<QTableWidget*>("metasearch-results");
  const auto row=directRow(*table);
  QVERIFY(row>=0);
  table->selectRow(row);
  proxy.body=metadata();
  auto* reviewButton=page->findChild<QPushButton*>("metasearch-download");
  QVERIFY(reviewButton->isEnabled());
  reviewButton->click();
  QTRY_VERIFY_WITH_TIMEOUT(downloadTerminal(downloads),15000);
  const auto review=download(downloads);
  QVERIFY2(review->state==ui::MetasearchDownloadState::ReviewReady,qPrintable(review->message));
  QVERIFY(review->review&&review->review->i2pOnly);
  QCOMPARE(proxy.requests.size(),qsizetype{2});
  QVERIFY(proxy.requests.last().startsWith("GET http://results.i2p/owned.torrent HTTP/1.1\r\n"));
  QCOMPARE(f::bytes(area.path+"/downloads.config"),before);

  auto* dialog=window.findChild<ui::TorrentIntakeDialog*>();
  QVERIFY(dialog&&dialog->isVisible());
  auto* files=dialog->findChild<QTableView*>("import-file-table");
  auto* mode=dialog->findChild<QComboBox*>("import-start-mode");
  QVERIFY(files&&mode);
  QTRY_COMPARE(files->model()->rowCount(),1);
  QTRY_VERIFY(!mode->isEnabled());
  QCOMPARE(mode->currentData().toInt(),static_cast<int>(ui::TorrentIntakeStartMode::Stopped));
  dialog->findChild<QLineEdit*>("import-destination")->setText(area.root.filePath("payload"));
  auto* confirm=dialog->findChild<QPushButton*>("import-confirm");
  QVERIFY(confirm);
  QTRY_VERIFY(confirm->isEnabled());
  confirm->click();
  QTRY_COMPARE_WITH_TIMEOUT(imports.size(),1,15000);
  const auto imported=qvariant_cast<ui::TorrentIntakeResultPresentation>(imports.last()[0]);
  QVERIFY2(imported&&imported->imported,qPrintable(imported ? imported->failure : QString{}));
  QVERIFY(!imported->started);
  const auto savedBytes=f::bytes(area.path+"/active/"+imported->hash+".dat");
  const auto saved=core::Document::parse(savedBytes.toStdString());
  QVERIFY(saved);
  const auto* attributes=saved->find("attributes");
  QVERIFY(attributes);
  const auto* networks=attributes->find("networks");
  QVERIFY(networks&&networks->children.size()==1&&networks->children.front().bytes=="I2P");
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
 }
 void actualFederationKeepsSourceFailuresAndStoppedReviewHasNoEarlyEffects(){
  w::Server query,failed,meta;meta.body=metadata();query.body=response(meta.url("/owned.torrent"));failed.rawReply="HTTP/1.1 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  f::Profile area(query.url("/search?q=%s"));area.setRows(f::engine(query.url("/search?q=%s"))+f::engine(failed.url("/rss?q=%s"),8,"other-rss",4)+f::engine(query.url(),9,"unsupported",1));prepare(area);const auto before=f::bytes(area.path+"/downloads.config");std::atomic<int> queries{0},metas{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},{},factory(area,queries),metaFactory(area,metas));ui::LibraryWindow window;wire(bridge,window);window.resize(1200,800);window.show();
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady),packets(&bridge,&app::SessionBridge::metasearchReady),metadataPackets(&bridge,&app::SessionBridge::metasearchDownloadReady),imports(&bridge,&app::SessionBridge::torrentIntakeFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);QCOMPARE(queries.load(),0);window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&catalogs.size()==1,5000);const auto catalog=qvariant_cast<ui::MetasearchCatalogPresentation>(catalogs.last()[0]);QCOMPARE(catalog->engines.size(),std::size_t{3});QVERIFY(!catalog->engines[2].queryable);QVERIFY(!catalog->engines[2].reason.isEmpty());submit(window);QTRY_VERIFY2_WITH_TIMEOUT(terminal(packets),qPrintable(diagnostic(packets)),20000);QCOMPARE(last(packets)->state,ui::MetasearchState::Ready);QCOMPARE(last(packets)->rows.size(),std::size_t{2});QCOMPARE(queries.load(),2);QVERIFY(last(packets)->message.contains("failures"));QVERIFY(last(packets)->engines[1].state==ui::MetasearchEngineState::Failed);QVERIFY(!last(packets)->engines[1].message.isEmpty());QVERIFY(query.requests.front().contains("linux+%CE%BC"));QCOMPARE(f::bytes(area.path+"/downloads.config"),before);QCOMPARE(metas.load(),0);
  auto* table=window.metasearchPage()->findChild<QTableWidget*>("metasearch-results");QCOMPARE(table->rowCount(),2);table->sortItems(2,Qt::DescendingOrder);QCOMPARE(table->item(0,0)->text(),QStringLiteral("Visible magnet"));table->selectRow(0);QVERIFY(window.metasearchPage()->findChild<QPushButton*>("metasearch-download")->isEnabled());QVERIFY(!window.findChild<ui::TorrentIntakeDialog*>());QCOMPARE(f::bytes(area.path+"/downloads.config"),before);
  const auto capture=qEnvironmentVariable("BIGLYBTC_METASEARCH_UI_CAPTURE_PATH");if(!capture.isEmpty()){QVERIFY2(window.grab().save(capture,"PNG"),"Actual populated classic Search window capture failed");}
  const auto row=directRow(*table);QVERIFY(row>=0);table->selectRow(row);window.metasearchPage()->findChild<QPushButton*>("metasearch-download")->click();QTRY_VERIFY_WITH_TIMEOUT(downloadTerminal(metadataPackets),15000);QVERIFY2(download(metadataPackets)->state==ui::MetasearchDownloadState::ReviewReady,qPrintable(download(metadataPackets)->message));const auto actualReviewPacket=download(metadataPackets);const auto review=actualReviewPacket->review;QVERIFY(ui::validTorrentIntake(review));QVERIFY(QFileInfo::exists(review->source.metadata));QCOMPARE(f::bytes(area.path+"/downloads.config"),before);QCOMPARE(metas.load(),1);QCOMPARE(meta.requests.size(),qsizetype{1});auto* dialog=window.findChild<ui::TorrentIntakeDialog*>();QVERIFY(dialog&&dialog->isVisible());auto* mode=dialog->findChild<QComboBox*>("import-start-mode");QVERIFY(mode);QCOMPARE(mode->currentData().toInt(),static_cast<int>(ui::TorrentIntakeStartMode::Stopped));QTRY_VERIFY(!mode->isEnabled());dialog->findChild<QLineEdit*>("import-destination")->setText(area.root.filePath("payload"));QTRY_VERIFY(dialog->findChild<QPushButton*>("import-confirm")->isEnabled());dialog->findChild<QPushButton*>("import-confirm")->click();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&imports.size()==1,15000);const auto imported=qvariant_cast<ui::TorrentIntakeResultPresentation>(imports.last()[0]);QVERIFY2(imported->imported,qPrintable(imported->failure));QVERIFY(!imported->started);QTRY_VERIFY(!QFileInfo::exists(review->source.metadata));QVERIFY(!dialog->isVisible());window.setMetasearchDownloadResult(actualReviewPacket);QVERIFY(!dialog->isVisible());window.findChild<QAction*>("classic-close-tab")->trigger();window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY(!bridge.busy()&&catalogs.size()==2);window.setMetasearchDownloadResult(actualReviewPacket);QVERIFY(!dialog->isVisible());QCOMPARE(metas.load(),1);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);const auto lock=storage::ProfileLease::acquire(area.path.toStdString());QVERIFY(lock);auto inventory=storage::ConfigFile::load(*lock,"downloads.config");QVERIFY(inventory);auto actual=core::readLibrary(inventory->document());QVERIFY(actual);QCOMPARE(actual->downloads.size(),std::size_t{1});QCOMPARE(actual->downloads[0].startup,core::StartupState::Stopped);QVERIFY(!actual->downloads[0].forceStart);QVERIFY(query.failure.isEmpty()&&meta.failure.isEmpty());
 }
 void cancellationAndNewQueryRevokeOldKeysThenRecoverWithoutAutoSearch(){
  w::Server query,meta;query.holdReply=true;meta.body=metadata();query.body=response(meta.url());f::Profile area(query.url("/search?q=%s"));prepare(area);std::atomic<int> queries{0},metas{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},{},factory(area,queries),metaFactory(area,metas));ui::LibraryWindow window;wire(bridge,window);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady),packets(&bridge,&app::SessionBridge::metasearchReady),downloads(&bridge,&app::SessionBridge::metasearchDownloadReady),closed(&bridge,&app::SessionBridge::sessionClosed),commands(&window,&ui::LibraryWindow::metasearchRequested);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY(!bridge.busy()&&catalogs.size()==1);submit(window);QTRY_COMPARE_WITH_TIMEOUT(query.requests.size(),qsizetype{1},15000);const auto first=qvariant_cast<ui::MetasearchQueryCommand>(commands.last()[0]);window.metasearchPage()->findChild<QPushButton*>("metasearch-cancel")->click();QVERIFY(first.receiver->stop_requested());QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);QCOMPARE(last(packets)->state,ui::MetasearchState::Cancelled);query.release();packets.clear();submit(window);QTRY_VERIFY2_WITH_TIMEOUT(terminal(packets),qPrintable(diagnostic(packets)),15000);QCOMPARE(last(packets)->state,ui::MetasearchState::Ready);QCOMPARE(queries.load(),2);const auto old=*last(packets);const auto latest=qvariant_cast<ui::MetasearchQueryCommand>(commands.last()[0]);QVERIFY(!latest.receiver->stop_requested());window.findChild<QAction*>("classic-close-tab")->trigger();QVERIFY(latest.receiver->stop_requested());QVERIFY(!window.metasearchPage());window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY(!bridge.busy()&&catalogs.size()==2);window.setMetasearchResult(std::make_shared<const ui::MetasearchPacket>(old));QCOMPARE(window.metasearchPage()->findChild<QTableWidget*>("metasearch-results")->rowCount(),0);ui::MetasearchDownloadCommand stale{{old.key,old.rows.front().key,old.key.request+100},std::make_shared<std::stop_source>()};QVERIFY(!bridge.metasearchDownload(stale));QCOMPARE(metas.load(),0);QCOMPARE(downloads.size(),0);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void savedSourceRevocationAcrossReviewCannotPersistAndCancelRemovesOwnedTemp(){
  w::Server query,meta;query.body=response(meta.url());meta.body=metadata();f::Profile area(query.url("/search?q=%s"));prepare(area);const auto before=f::bytes(area.path+"/downloads.config");std::atomic<int> queries{0},metas{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},{},factory(area,queries),metaFactory(area,metas));ui::LibraryWindow window;wire(bridge,window);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady),packets(&bridge,&app::SessionBridge::metasearchReady),downloads(&bridge,&app::SessionBridge::metasearchDownloadReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY(!bridge.busy()&&catalogs.size()==1);submit(window);QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);QCOMPARE(last(packets)->state,ui::MetasearchState::Ready);auto* table=window.metasearchPage()->findChild<QTableWidget*>("metasearch-results");table->selectRow(directRow(*table));window.metasearchPage()->findChild<QPushButton*>("metasearch-download")->click();QTRY_VERIFY_WITH_TIMEOUT(downloadTerminal(downloads),15000);QVERIFY2(download(downloads)->state==ui::MetasearchDownloadState::ReviewReady,qPrintable(download(downloads)->message));const auto cancelledReview=download(downloads)->review;auto* cancelledDialog=window.findChild<ui::TorrentIntakeDialog*>();QVERIFY(cancelledDialog&&cancelledDialog->isVisible());cancelledDialog->reject();QTRY_VERIFY_WITH_TIMEOUT(download(downloads)->state==ui::MetasearchDownloadState::Cancelled&&!QFileInfo::exists(cancelledReview->source.metadata),10000);QCOMPARE(f::bytes(area.path+"/downloads.config"),before);downloads.clear();QTRY_VERIFY(window.metasearchPage()->findChild<QPushButton*>("metasearch-download")->isEnabled());window.metasearchPage()->findChild<QPushButton*>("metasearch-download")->click();QTRY_VERIFY_WITH_TIMEOUT(downloadTerminal(downloads),15000);QVERIFY2(download(downloads)->state==ui::MetasearchDownloadState::ReviewReady,qPrintable(download(downloads)->message));const auto owned=download(downloads)->review;QCOMPARE(metas.load(),2);const auto source=area.primary;w::write(area.path+"/metasearch.config",f::catalog(f::engine(query.url("/changed?q=%s"))));
  ui::TorrentIntakeSubmission submission;submission.session=owned->source.session;submission.request=owned->source.request;submission.revision=owned->revision;submission.destination=area.root.filePath("payload");submission.start=false;submission.decoderShowAll=owned->decoderShowAll;for(const auto& file:owned->files){submission.files.push_back({file.padding,0});}QSignalSpy imports(&bridge,&app::SessionBridge::torrentIntakeFinished);QVERIFY(bridge.importTorrentFiles(submission));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&imports.size()==1,10000);QVERIFY(!qvariant_cast<ui::TorrentIntakeResultPresentation>(imports.last()[0])->imported);QCOMPARE(f::bytes(area.path+"/downloads.config"),before);QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(owned->source.metadata),10000);w::write(area.path+"/metasearch.config",source);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void previewAndForgedPassiveKeyNeverCreateTransport(){
  w::Server query;f::Profile area(query.url("/search?q=%s"));prepare(area);std::atomic<int> queries{0},metas{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},{},factory(area,queries),metaFactory(area,metas));ui::LibraryWindow window;wire(bridge,window,true);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady),packets(&bridge,&app::SessionBridge::metasearchReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(area.path.toStdString(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY(!bridge.busy()&&catalogs.size()==1);const auto c=qvariant_cast<ui::MetasearchCatalogPresentation>(catalogs.last()[0]);QVERIFY(!c->normalNetwork);QCOMPARE(c->engines.size(),std::size_t{1});ui::MetasearchQueryCommand forged{{c->key.session,c->key.page,c->key.request+100,c->generation},QStringLiteral("query"),{c->engines.front().key},std::make_shared<std::stop_source>()};QVERIFY(bridge.metasearchQuery(forged));QTRY_VERIFY(!bridge.busy()&&terminal(packets));QCOMPARE(last(packets)->state,ui::MetasearchState::Rejected);ui::MetasearchDownloadCommand fake{{forged.key,{1,1},forged.key.request+1},std::make_shared<std::stop_source>()};QVERIFY(bridge.metasearchDownload(fake));QTRY_VERIFY(!bridge.busy());QCOMPARE(queries.load(),0);QCOMPARE(metas.load(),0);QCOMPARE(query.connections,0);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
 }
 void detachedConcreteMetainfoReceiverIsRejectedBeforeDns(){
  w::Server query,meta;query.body=response(meta.url());meta.body=metadata();f::Profile area(query.url("/search?q=%s"));prepare(area);std::atomic<int> queries{0},metas{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},{},{},{},factory(area,queries),metaFactory(area,metas,true));ui::LibraryWindow window;wire(bridge,window);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::metasearchCatalogReady),packets(&bridge,&app::SessionBridge::metasearchReady),downloads(&bridge,&app::SessionBridge::metasearchDownloadReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-search")->trigger();QTRY_VERIFY(!bridge.busy()&&catalogs.size()==1);submit(window);QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);QCOMPARE(last(packets)->state,ui::MetasearchState::Ready);auto* table=window.metasearchPage()->findChild<QTableWidget*>("metasearch-results");table->selectRow(directRow(*table));window.metasearchPage()->findChild<QPushButton*>("metasearch-download")->click();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&downloadTerminal(downloads),5000);QCOMPARE(download(downloads)->state,ui::MetasearchDownloadState::Rejected);QCOMPARE(metas.load(),1);QCOMPARE(meta.connections,0);QVERIFY(!window.findChild<ui::TorrentIntakeDialog*>());QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
};
QTEST_MAIN(MetasearchBridgeTests)
#include "metasearch_bridge_tests.moc"
