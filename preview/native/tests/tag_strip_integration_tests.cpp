// SPDX-License-Identifier: GPL-2.0-or-later
#include "library_window.hpp"
#include "tag_strip.hpp"
#include "tag_strip_profile.hpp"
#include <QTableView>
#include <QLineEdit>
#include <QToolButton>
#include <QMenu>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QFile>
#include <QTest>
#include <algorithm>
using namespace biglybtc;
namespace {
std::string b(std::string_view x){return std::to_string(x.size())+":"+std::string(x);}
std::string dict(std::vector<std::pair<std::string,std::string>> rows){std::sort(rows.begin(),rows.end());std::string out="d";for(const auto& [k,v]:rows){out+=b(k)+v;}return out+"e";}
std::string hashBytes(unsigned seed){return std::string(20,char(0xa0 + seed));}
core::TorrentHash hash(unsigned seed){return core::TorrentHash::parse(hashBytes(seed)).value();}
std::string base32(std::string_view bytes){const char* alpha="ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";unsigned bits=0,buffer=0;std::string out;for(const auto c:bytes){buffer=(buffer<<8)|static_cast<unsigned char>(c);bits+=8;while(bits>=5){bits-=5;out+=alpha[(buffer>>bits)&31];}}if(bits){out+=alpha[(buffer<<(5-bits))&31];}return out;}
ui::TagStripPresentation data(quint64 session,unsigned count=2){
 std::vector<std::pair<std::string,std::string>> tags;for(unsigned i=0;i<count;++i){const auto member=base32(hashBytes(i%2+1));tags.emplace_back(std::to_string(i+1),dict({{"n",b(i?"Generated Tag "+std::to_string(i+1):"Generated & Tag 1")},{"c",dict({{"gr",b("Generated Group "+std::to_string(i/4))},{"vis","i0e"},{"flag",i%2?"i0e":"i1e"}})},{"o","l"+b(member)+(i ? "" : b(base32(hashBytes(4))))+"e"}}));}
 auto tagSource=core::readSavedDownloadTags(dict({{"3",dict(tags)}}));auto cats=core::readSavedCategories(dict({{"categories","l"+dict({{"name",b("Category 2")}})+dict({{"name",b("Category 10")}})+"e"}}));const std::array hashes{hash(1),hash(2),hash(3),hash(4)};return ui::makeTagStripData(session,1,1,*tagSource,*cats,hashes).value();
}
std::shared_ptr<ui::LibraryPresentation> snapshot(quint64 session,unsigned tags=2){auto out=std::make_shared<ui::LibraryPresentation>();out->revision=1;out->tagStrip=data(session,tags);out->tagStripSettings.categories=true;out->inlineDetails=false;for(unsigned i=1;i<=4;++i){ui::LibraryItem row;row.key=row.hash=QString::fromStdString(hash(i).hex());row.name=QString("Generated torrent %1").arg(i);row.state="Stopped";row.assumedComplete=i>2;row.bytes=100;row.completed=i>2?100:50;row.originalValues[5]=i%2?QString("Category 2"):QString("Category 10");out->items.push_back(row);}return out;}
QToolButton* button(ui::TagStrip* strip,const QString& name){for(auto* item:strip->findChildren<QToolButton*>()){if(item->text().replace("&&","&")==name){return item;}}return nullptr;}
}
class TagStripIntegrationTests final:public QObject {
 Q_OBJECT
private slots:
 void originalProfileSettingsPreservePortUnknownsAndRejectStale(){
  QTemporaryDir dir;auto lease=storage::ProfileLease::acquire(dir.path().toStdString());QVERIFY(lease);QVERIFY(storage::ConfigFile::createMissing(*lease,"biglybt.config",dict({{"TCP.Listen.Port","i51413e"},{"opaque",b("generated-secret-extension")},{"Library.ShowTagButtons.Align","i4294967298e"}})));auto cfg=storage::ConfigFile::load(*lease,"biglybt.config");QVERIFY(cfg);const auto before=ui::readTagStripSettings(&cfg->document());auto next=before;next.categories=true;next.tagsCompletedOnly=true;next.filtersOnly=true;auto saved=app::saveTagStripSettings(*lease,before,next);QVERIFY(saved&&*saved==next);cfg=storage::ConfigFile::load(*lease,"biglybt.config");QVERIFY(cfg);QCOMPARE(cfg->document().find("TCP.Listen.Port")->integer,std::int64_t{51413});QCOMPARE(cfg->document().find("opaque")->bytes,std::string_view("generated-secret-extension"));QCOMPARE(cfg->document().find("Library.ShowTagButtons.Align")->integer,std::int64_t{4294967298});const auto exact=cfg->document().serialize();QVERIFY(!app::saveTagStripSettings(*lease,before,next));cfg=storage::ConfigFile::load(*lease,"biglybt.config");QCOMPARE(cfg->document().serialize(),exact);QVERIFY(app::saveTagStripSettings(*lease,next,next));
  QTemporaryDir fresh;auto empty=storage::ProfileLease::acquire(fresh.path().toStdString());QVERIFY(empty);ui::TagStripSettings defaults;auto first=defaults;first.categories=true;QVERIFY(app::saveTagStripSettings(*empty,defaults,first));auto loaded=storage::ConfigFile::load(*empty,"biglybt.config");QVERIFY(loaded&&ui::readTagStripSettings(&loaded->document())==first);
 }
 void bothTablesHaveIndependentOriginalFiltersAndStableButtons(){
  ui::LibraryWindow window;window.beginColumnLayoutSession(71);auto value=snapshot(71);window.setPresentation(value);window.resize(1150,700);window.show();QTest::qWait(10);auto* leech=window.findChild<ui::TagStrip*>("leech-tag-strip");auto* seed=window.findChild<ui::TagStrip*>("seed-tag-strip");auto* lt=window.findChild<QTableView*>("incomplete-torrents");auto* st=window.findChild<QTableView*>("complete-torrents");QVERIFY(leech&&seed&&lt&&st);QVERIFY(leech->height()<50&&seed->height()<50);QCOMPARE(lt->model()->rowCount(),2);QCOMPARE(st->model()->rowCount(),2);auto* category=button(leech,"Category 2");auto* tag=button(leech,"Generated & Tag 1");QVERIFY(category&&tag);QTest::mouseClick(category,Qt::LeftButton);QCOMPARE(lt->model()->rowCount(),1);QCOMPARE(st->model()->rowCount(),2);QTest::mouseClick(category,Qt::LeftButton);QCOMPARE(lt->model()->rowCount(),2);QVERIFY(leech->selection().selected()==QSet<QString>{ui::AllTagChip});QTest::mouseClick(tag,Qt::LeftButton);QCOMPARE(lt->model()->rowCount(),1);auto* other=button(leech,"Generated Tag 2");QVERIFY(other);QTest::mouseClick(other,Qt::LeftButton,Qt::ControlModifier);QCOMPARE(lt->model()->rowCount(),2);auto* name=window.findChild<QLineEdit*>("classic-name-filter");QVERIFY(name);name->setText("torrent 1");QCOMPARE(lt->model()->rowCount(),1);QCOMPARE(st->model()->rowCount(),0);name->clear();const QPointer<QToolButton> preserved(tag);++value->revision;value->items[0].liveUploadRate=100;window.setPresentation(value);QVERIFY(preserved&&preserved==button(leech,"Generated & Tag 1"));QCOMPARE(leech->selection().selected().size(),2);QCOMPARE(lt->model()->rowCount(),2);
  if(const auto file=qEnvironmentVariable("BIGLYBTC_TAG_STRIP_SCREENSHOT");!file.isEmpty()){QVERIFY(window.grab().save(file));}
 }
 void tagChipsMatchHexLettersInBothTables(){
  ui::LibraryWindow window;
  window.beginColumnLayoutSession(72);
  window.setPresentation(snapshot(72));
  window.resize(1150,700);
  window.show();

  auto* leech = window.findChild<ui::TagStrip*>("leech-tag-strip");
  auto* seed = window.findChild<ui::TagStrip*>("seed-tag-strip");
  auto* incomplete = window.findChild<QTableView*>("incomplete-torrents");
  auto* complete = window.findChild<QTableView*>("complete-torrents");
  QVERIFY(leech && seed && incomplete && complete);
  auto* leechTag = button(leech,"Generated & Tag 1");
  auto* seedTag = button(seed,"Generated & Tag 1");
  auto* leechCategory = button(leech,"Category 10");
  auto* seedCategory = button(seed,"Category 2");
  QVERIFY(leechTag && seedTag && leechCategory && seedCategory);
  const auto soleRowName = [](QTableView* table) {
   auto* model = table->model();
   return model->rowCount() == 1
       ? model->index(0,0).data().toString() : QString{};
  };

  QTest::mouseClick(leechTag,Qt::LeftButton);
  QCOMPARE(soleRowName(incomplete),QStringLiteral("Generated torrent 1"));
  QCOMPARE(complete->model()->rowCount(),2);
  QTest::mouseClick(seedTag,Qt::LeftButton);
  QCOMPARE(soleRowName(complete),QStringLiteral("Generated torrent 4"));
  QCOMPARE(soleRowName(incomplete),QStringLiteral("Generated torrent 1"));
  QTest::mouseClick(leechCategory,Qt::LeftButton);
  QTest::mouseClick(seedCategory,Qt::LeftButton);
  QCOMPARE(soleRowName(incomplete),QStringLiteral("Generated torrent 2"));
  QCOMPARE(soleRowName(complete),QStringLiteral("Generated torrent 3"));
 }
 void settingsAreSharedAndOldProfileMenusCannotWrite(){
  ui::LibraryWindow window;window.beginColumnLayoutSession(81);window.setPresentation(snapshot(81));window.show();QTest::qWait(10);auto* strip=window.findChild<ui::TagStrip*>("leech-tag-strip");QVERIFY(strip);QSignalSpy writes(&window,&ui::LibraryWindow::tagStripSettingsRequested);strip->contextMenu(strip->mapToGlobal(QPoint(5,5)));auto* menu=strip->findChild<QMenu*>("classic-tag-strip-menu");QVERIFY(menu);QAction* tags=nullptr;for(auto* action:menu->actions()){if(action->text()=="Show Tags"){tags=action;}}QVERIFY(tags&&tags->isChecked());tags->trigger();QCOMPARE(writes.size(),1);auto command=qvariant_cast<ui::TagStripSettingsCommand>(writes[0][0]);QCOMPARE(command.session,quint64{81});QVERIFY(command.expected.tags&&!command.value.tags);window.setTagStripSettingsResult({82,command.request,command.value,{}});QVERIFY(button(strip,"Generated & Tag 1"));window.setTagStripSettingsResult({81,command.request,command.value,{}});QVERIFY(!button(strip,"Generated & Tag 1"));auto* other=window.findChild<ui::TagStrip*>("seed-tag-strip");QVERIFY(other&&!button(other,"Generated & Tag 1"));window.beginColumnLayoutSession(82);auto rebound=snapshot(82);rebound->revision=2;window.setPresentation(rebound);QVERIFY(button(strip,"Generated & Tag 1"));tags->trigger();QCOMPARE(writes.size(),1);menu->hide();QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
 }
 void holdAndInternalDropUseOneBoundedCurrentSessionRequest(){
  ui::LibraryWindow window;window.beginColumnLayoutSession(101);window.setPresentation(snapshot(101));window.show();QTest::qWait(10);auto* strip=window.findChild<ui::TagStrip*>("leech-tag-strip");auto* table=window.findChild<QTableView*>("incomplete-torrents");QVERIFY(strip&&table);table->selectionModel()->select(QItemSelection(table->model()->index(0,0),table->model()->index(1,0)),QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);auto* tag=button(strip,"Generated & Tag 1");QVERIFY(tag);QSignalSpy calls(&window,&ui::LibraryWindow::tagChipAssignmentRequested);QTest::mousePress(tag,Qt::LeftButton);QTRY_COMPARE_WITH_TIMEOUT(calls.size(),1,1500);QTest::mouseRelease(tag,Qt::LeftButton);auto first=qvariant_cast<ui::TagChipAssignmentCommand>(calls[0][0]);QCOMPARE(first.targets.size(),std::size_t{2});QVERIFY(first.longPress);QCOMPARE(first.tagId,std::optional<qint32>{1});QVERIFY(strip->selection().selected()==QSet<QString>{ui::AllTagChip});window.setTagChipAssignmentResult({101,first.request,2,2,2,false,{}});QByteArray mime="session:101\n";for(const auto& target:first.targets){mime+=target.hash.toLatin1()+'\n';}strip->assignmentDropped(tag->property("chipKey").toString(),nullptr,mime);QCOMPARE(calls.size(),1);strip->assignmentDropped(tag->property("chipKey").toString(),table,mime);QCOMPARE(calls.size(),2);auto next=qvariant_cast<ui::TagChipAssignmentCommand>(calls[1][0]);QVERIFY(!next.longPress);QCOMPARE(next.targets.size(),std::size_t{2});window.setTagChipAssignmentResult({101,next.request,2,2,2,false,{}});const auto key=tag->property("chipKey").toString();window.beginColumnLayoutSession(102);auto rebound=snapshot(102);rebound->revision=2;window.setPresentation(rebound);QVERIFY(button(strip,"Generated & Tag 1"));strip->assignmentDropped(key,table,mime);QCOMPARE(calls.size(),2);
 }
 void manyChipsWrapWithoutBlockingWindowHeightResize(){
  ui::LibraryWindow window;window.beginColumnLayoutSession(91);window.setPresentation(snapshot(91,160));window.resize(900,700);window.show();QTest::qWait(20);window.resize(700,520);QTest::qWait(20);QVERIFY(window.minimumSizeHint().height()<700);QVERIFY(window.height()<700);for(auto* strip:window.findChildren<ui::TagStrip*>()){QVERIFY(strip->height()<=120);QVERIFY(strip->findChildren<QToolButton*>().size()>=160);}
 }
};
QTEST_MAIN(TagStripIntegrationTests)
#include "tag_strip_integration_tests.moc"
