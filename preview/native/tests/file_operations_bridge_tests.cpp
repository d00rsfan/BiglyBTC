#include "session_bridge.hpp"
#include "library_window.hpp"
#include "file_operation_dialog.hpp"
#include "torrent_creation_dialog.hpp"
#include "owned_engine_fixture.hpp"
#include "full32_tag_fixture.hpp"
#include "persistent_session.hpp"
#include "profile.hpp"
#include "file_operations.hpp"
#include "encoded_document.hpp"
#include "network_policy.hpp"
#include "magnet_intake.hpp"
#include "biglybtc/saved_download_history.hpp"
#include "biglybtc/saved_download_tag_edits.hpp"
#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTableView>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <initializer_list>
#include <set>
#include <sys/stat.h>

using namespace biglybtc;
namespace {
#ifdef __linux__
std::string startupJournalTemporary;
QString startupRestoredPayload,startupInventory,startupHeldInventory;
std::atomic<bool> restoreDuringStartupJournal=false, restoredDuringStartupJournal=false;
void restorePayloadDuringStartupJournal(int fd){
 if(!restoreDuringStartupJournal.load()){return;}
 struct stat held{},named{};
 if(::fstat(fd,&held)!=0||::stat(startupJournalTemporary.c_str(),&named)!=0
     ||held.st_dev!=named.st_dev||held.st_ino!=named.st_ino){return;}
 restoreDuringStartupJournal=false;
 QFile file(startupRestoredPayload);
 const QByteArray bytes("user restored payload");
 const bool written=file.open(QIODevice::WriteOnly)&&file.write(bytes)==bytes.size()&&file.flush();
 file.close();
 restoredDuringStartupJournal=written&&QFile::rename(startupInventory,startupHeldInventory);
}
#endif
QString interruptedDirectory;
void interruptKeepData(storage::FileOperationStage stage){if(stage==storage::FileOperationStage::JournalSynced){throw std::runtime_error("simulated Keep Data pre-effect crash");}}
void interruptUnsealedReplacement(storage::FileOperationStage stage){if(stage==storage::FileOperationStage::JournalSynced){test::require(QDir().mkdir(interruptedDirectory),"Create owned unsealed crash fixture");test::write(interruptedDirectory+"/unknown","preserved");throw std::runtime_error("simulated unsealed replacement interruption");}}

core::Document parse(const QByteArray& raw) {
 auto document=core::Document::parse(raw.toStdString(),storage::compatibleConfigLimits());test::require(document.has_value(),"Parse owned file-operation fixture");return std::move(*document);
}
std::string encoded(const core::Node& node) {
 auto value=core::encodeValue(node,storage::compatibleConfigLimits());test::require(value.has_value(),"Encode owned row");return std::move(*value);
}
void edit(test::OwnedEngineFixture& f,std::initializer_list<std::pair<std::string_view,std::string>> fields) {
 auto document=parse(test::read(f.profile+"/downloads.config"));auto row=core::Document::parse(encoded(document.find("downloads")->children.at(0)),storage::compatibleConfigLimits());test::require(row.has_value(),"Own fixture row");
 for(const auto& [key,value]:fields){test::require(row->replaceValue(key,value).has_value(),"Edit generated row");}
 test::require(document.replaceValue("downloads","l"+row->serialize()+'e').has_value(),"Replace generated row");test::write(f.profile+"/downloads.config",QByteArray::fromStdString(document.serialize()));
}
core::LibrarySnapshot inventory(const test::OwnedEngineFixture& f) {
 auto document=parse(test::read(f.profile+"/downloads.config"));auto value=core::readLibrary(document);test::require(value.has_value(),"Read owned inventory");return std::move(*value);
}
ui::Presentation latest(const QSignalSpy& spy){return spy.empty()?ui::Presentation{}:qvariant_cast<ui::Presentation>(spy.last()[0]);}
std::optional<ui::LibraryItem> item(const QSignalSpy& spy,const core::TorrentHash& hash) {
 auto value=latest(spy);if(!value){return {}; }auto found=std::ranges::find(value->items,QString::fromStdString(hash.hex()),&ui::LibraryItem::hash);return found==value->items.end()?std::nullopt:std::optional{*found};
}
ui::Target target(const QSignalSpy& spy,const core::TorrentHash& hash) {
 const auto value=latest(spy);test::require(value&&item(spy,hash).has_value(),"Current real target required");return {QString::fromStdString(hash.hex()),value->revision};
}
qint64 completed(const QSignalSpy& spy,const core::TorrentHash& hash) {
 qint64 result=0;for(const auto& arguments:spy){const auto update=qvariant_cast<ui::Telemetry>(arguments[0]);if(update.target.hash==QString::fromStdString(hash.hex())){result=std::max(result,update.completed);}}return result;
}
ui::FileOperationRequest request(const QSignalSpy& rows,quint64 session,quint64 id,const core::TorrentHash& hash,ui::FileOperation operation,QString destination={}) {
 const auto selected=target(rows,hash);ui::FileOperationRequest out{session,id,selected.generation,selected,operation,std::move(destination)};out.recyclePayload=false;return out;
}

std::string savedMember(const core::TorrentHash& hash){
 const auto value=core::editSavedDownloadTags("d1:3d1:1d1:n3:oneeee",core::SavedTagAddMember{1,hash,1});test::require(value&&value->value.tags.size()==1&&value->value.tags[0].members.size()==1&&value->value.tags[0].members[0].rawId,"actual saved-member codec");return *value->value.tags[0].members[0].rawId;
}
void removalTagFixture(test::OwnedEngineFixture& f,bool unicode=false){
 libtorrent::entry value(libtorrent::entry::dictionary_type{});const auto member=savedMember(*f.hash);
 const auto add=[&](int id,const char* name,std::optional<std::string> group={}){auto& tag=value["3"][std::to_string(id)];tag["n"]=name;tag["o"]=libtorrent::entry::list_type{libtorrent::entry(member)};if(group){tag["c"]["gr"]=*group;}};
 if(unicode){add(11,"Тег10","Группа2");add(12,"тег2","группа2");add(13,"Σ10","Группа10");add(14,"σ2","группа10");add(15,"İ2");add(16,"i10");add(17,"Ω",std::string{});add(18,"😀2","emoji");add(19,"😀10","EMOJI");}
 else{add(1,"Disk10","Group2");value["3"]["1"]["c"]["vis"]=0;add(2,"Disk2","group2");add(3,"A1");add(4,"First",std::string{});add(5,"B1","Group10");add(6,"A1");}
 value["1"]["1"]["n"]="foreign category";value["1"]["1"]["o"]=libtorrent::entry::list_type{libtorrent::entry(member)};
 auto other=core::TorrentHash::parse(std::string(20,'z'));test::require(other.has_value(),"other saved hash");value["3"]["7"]["n"]="tag.unrelated.localization";value["3"]["7"]["o"]=libtorrent::entry::list_type{libtorrent::entry(savedMember(*other))};value["opaque"]=std::string("\0\xffT",3);
 test::write(f.profile+"/tag.config",QByteArray::fromStdString(test::encoded(value)));
}
ui::FileOperationPlanPresentation prepared(const QSignalSpy& spy){return spy.empty()?ui::FileOperationPlanPresentation{}:qvariant_cast<ui::FileOperationPlanPresentation>(spy.last()[0]);}
ui::FileOperationResultPresentation finished(const QSignalSpy& spy){return spy.empty()?ui::FileOperationResultPresentation{}:qvariant_cast<ui::FileOperationResultPresentation>(spy.last()[0]);}
ui::TorrentCreationResultPresentation created(const QSignalSpy& spy){return spy.empty()?ui::TorrentCreationResultPresentation{}:qvariant_cast<ui::TorrentCreationResultPresentation>(spy.last()[0]);}
ui::FileOperationSubmission copied(ui::FileOperationPlanPresentation plan,bool confirm=false){return {std::make_shared<const ui::FileOperationPlanPacket>(*plan),confirm,plan->deleteTorrentFile};}
void sameInode(const QString& path,const struct stat& before) {
 struct stat after{};test::require(::lstat(path.toStdString().c_str(),&after)==0&&S_ISREG(after.st_mode)&&after.st_dev==before.st_dev&&after.st_ino==before.st_ino,"Owned payload inode changed unexpectedly");
}
ui::TorrentCreationRequest creation(const test::OwnedEngineFixture& f,quint64 session,quint64 id,bool add) {
 const auto source=f.root.path()+QStringLiteral("/new-source.bin");test::write(source,QByteArray(65536,'q'));
 ui::TorrentCreationOptions options;options.source=source;options.output=f.root.path()+QStringLiteral("/created.torrent");options.privateTorrent=true;options.comment=QStringLiteral("owned original-compatible fixture");options.trackerTiers={{QStringLiteral("http://127.0.0.1:9/announce")}};options.importAfterCreation=add;
 return {session,id,1,std::move(options)};
}
}

#ifdef __linux__
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd){
 const auto result=__real_fsync(fd);
 if(result==0){restorePayloadDuringStartupJournal(fd);}
 return result;
}
#endif

// Actual generated profiles and real Bridge worker/held-lease boundaries.
// Engine cases require approved source runtime: no skips/unbound substitution.
class FileOperationsBridgeTests final:public QObject {
 Q_OBJECT
private slots:

 void invalidPendingRecoveryCannotPublishOrRetainWritableProfile_data(){QTest::addColumn<bool>("normal");QTest::newRow("owned-loopback-open")<<false;QTest::newRow("ordinary-open-no-admission")<<true;}
 void invalidPendingRecoveryCannotPublishOrRetainWritableProfile(){
  QFETCH(bool,normal);test::OwnedEngineFixture f(false);const auto source=f.payload+'/'+f.files[0].relative;const auto bytes=test::read(source);const auto occupied=f.root.path()+QStringLiteral("/occupied-refusal.bin");test::write(occupied,"prior");QString uncertain;
  {auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);storage::FileOperationRequest value{*f.hash,storage::FileOperationKind::ReplaceFile,{}};value.fileIndex=0;value.fileDestination=occupied.toStdString();auto plan=storage::prepareFileOperation(*lease,value);QVERIFY(plan);uncertain=QString::fromStdString(plan->preview().replacement->path.parent_path().string());const auto accepted=storage::confirmFileOperation(*plan,plan->preview().approvalScopeDigest,true);QVERIFY(accepted);interruptedDirectory=uncertain;QVERIFY(!storage::applyFileOperation(*lease,std::move(*plan),*accepted,interruptUnsealedReplacement));}
  edit(f,{{"downloaded","i17e"}}); // Valid saved library, changed exact accepted preimage: review must refuse.
  const auto inventoryBytes=test::read(f.profile+"/downloads.config"),stateBytes=test::read(f.stateFile),journalBytes=test::read(f.profile+"/BiglyBTC.file-operation");
  {auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);QVERIFY(!storage::recoverFileOperation(*lease));QVERIFY(!storage::prepareInterruptedReplacementReview(*lease));}
  app::SessionBridge bridge;QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),rows(&bridge,&app::SessionBridge::snapshotReady),native(&bridge,&app::SessionBridge::nativeSessionReady),messages(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(normal?bridge.openNormal(f.native()):bridge.open(f.native(),f.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!messages.empty(),10000);QCOMPARE(sessions.count(),0);QCOMPARE(rows.count(),0);QCOMPARE(native.count(),0);QCOMPARE(test::read(source),bytes);QCOMPARE(test::read(occupied),QByteArray("prior"));QCOMPARE(test::read(uncertain+"/unknown"),QByteArray("preserved"));QCOMPARE(test::read(f.profile+"/downloads.config"),inventoryBytes);QCOMPARE(test::read(f.stateFile),stateBytes);QCOMPARE(test::read(f.profile+"/BiglyBTC.file-operation"),journalBytes);
  {auto released=storage::ProfileLease::acquire(f.native());QVERIFY(released);} // Failure left no partial Host owning the lease.
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool()&&closed[0][2].toBool());
 }
 void unsealedReplacementReopensReadOnlyRequiresFreshConsentAndKeepsUnknownDirectory_data(){QTest::addColumn<bool>("normal");QTest::newRow("owned-loopback-open")<<false;QTest::newRow("ordinary-open-no-admission")<<true;}
 void unsealedReplacementReopensReadOnlyRequiresFreshConsentAndKeepsUnknownDirectory(){
  QFETCH(bool,normal);test::OwnedEngineFixture f(false);edit(f,{{"state","i75e"}});const auto source=f.payload+'/'+f.files[0].relative;const auto bytes=test::read(source);const auto target=f.root.path()+QStringLiteral("/occupied.bin");test::write(target,"prior");QString uncertain;
  {
    auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);storage::FileOperationRequest value{*f.hash,storage::FileOperationKind::ReplaceFile,{}};value.fileIndex=0;value.fileDestination=target.toStdString();auto plan=storage::prepareFileOperation(*lease,value);QVERIFY(plan);uncertain=QString::fromStdString(plan->preview().replacement->path.parent_path().string());const auto accepted=storage::confirmFileOperation(*plan,plan->preview().approvalScopeDigest,true);QVERIFY(accepted);
    // The observer only simulates the exact unsealed mkdir crash interval; all
    // actual source/target/control/document bytes remain the original preimages.
    interruptedDirectory=uncertain;const auto failed=storage::applyFileOperation(*lease,std::move(*plan),*accepted,interruptUnsealedReplacement);QVERIFY(!failed);QVERIFY(!storage::recoverFileOperation(*lease));const auto review=storage::prepareInterruptedReplacementReview(*lease);QVERIFY2(review.has_value(),review?"":review.error().message.c_str());
  }
  const auto beforeInventory=test::read(f.profile+"/downloads.config"),beforeState=test::read(f.stateFile);app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),native(&bridge,&app::SessionBridge::nativeSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(normal?bridge.openNormal(f.native()):bridge.open(f.native(),f.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);QCOMPARE(native.count(),0);QCOMPARE(test::read(f.stateFile),beforeState);QCOMPARE(test::read(f.profile+"/downloads.config"),beforeInventory);
  auto value=request(rows,sessions[0][0].toULongLong(),241,*f.hash,ui::FileOperation::ReviewReplacement);QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));const auto fresh=prepared(plans)->retainedPreimage;QVERIFY(!fresh.isEmpty()&&prepared(plans)->unsealedPreimageDirectory==uncertain&&!fresh.startsWith(uncertain+'/'));
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans),false)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY(!finished(results)->completed);QCOMPARE(test::read(target),QByteArray("prior"));QCOMPARE(test::read(source),bytes);
  value=request(rows,sessions[0][0].toULongLong(),242,*f.hash,ui::FileOperation::ReviewReplacement);plans.clear();results.clear();QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY(prepared(plans)->failure.isEmpty());QVERIFY(bridge.executeFileOperation(copied(prepared(plans),true)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QCOMPARE(finished(results)->retainedPreimage,fresh);QCOMPARE(test::read(fresh),QByteArray("prior"));QCOMPARE(test::read(target),bytes);QCOMPARE(test::read(uncertain+"/unknown"),QByteArray("preserved"));QVERIFY(!QFileInfo::exists(source));QCOMPARE(native.count(),0);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));
 }

 void confirmedRelocationFeedsMovingTag_data() {
  QTest::addColumn<int>("scenario");
  QTest::newRow("real-payload-move") << 0;
  QTest::newRow("metadata-only-relocation") << 1;
  QTest::newRow("saved-received-bytes") << 2;
  QTest::newRow("saved-selected-progress") << 3;
 }
 void confirmedRelocationFeedsMovingTag() {
  QFETCH(int, scenario);
  test::OwnedEngineFixture f(false);
  const bool hasPayload = scenario == 0;
  edit(f, {{"state","i70e"}, {"downloaded", scenario == 2 ? "i641e" : "i0e"},
           {"completedbytes", scenario == 3 ? "i16384e" : "i0e"}});
  auto state = parse(test::read(f.stateFile));
  auto attributes = core::Document::parse(encoded(*state.find("attributes")));
  QVERIFY(attributes && attributes->replaceValue("skipfss", "i0e")
      && state.replaceValue("attributes", attributes->serialize()));
  test::write(f.stateFile, QByteArray::fromStdString(state.serialize()));
  const auto source = f.payload+'/'+f.files.front().relative;
  const auto bytes = f.files.front().expected;
  if (hasPayload) { test::write(source, bytes); }
  else { QVERIFY(QFile::remove(source)); }
  const auto destination = f.root.path()+"/relocated";
  QVERIFY(QDir().mkpath(destination));
  const auto moved = destination+'/'+f.files.front().relative;
  {
   auto lease = storage::ProfileLease::acquire(f.native());
   QVERIFY(lease);
   const auto created = storage::ConfigFile::createMissing(*lease, "biglybt.config",
       "d6:locale5:en_GB17:tagmanager.enablei1ee");
   QVERIFY(created);
  }
  libtorrent::entry tags(libtorrent::entry::dictionary_type{});
  auto& rule = tags["3"]["1"];
  rule["n"] = "Generated moving consumer";
  rule["o"] = libtorrent::entry::list_type{};
  const auto expression = scenario == 1 ? "!isMoving()" : "hasTag(\"Moving\")&&hasTagAge(\"Moving\")==0&&isMoving()";
  rule["c"]["pp.constraint"] = libtorrent::entry::list_type{
      libtorrent::entry(expression), libtorrent::entry("am=0;")};
  const auto tagPath = f.profile+"/tag.config";
  test::write(tagPath, QByteArray::fromStdString(test::encoded(tags)));

  app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady);
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy plans(&bridge,&app::SessionBridge::fileOperationPrepared);
  QSignalSpy results(&bridge,&app::SessionBridge::fileOperationFinished);
  QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
  bool entered = false, left = false;
  connect(&bridge, &app::SessionBridge::manualTagStatisticsReady, this,
      [&](const ui::ManualTagStatisticsPresentation& packet) {
    if (!packet->membership || packet->membership->rows().size() != 1) { return; }
    const auto& tag = packet->membership->rows().front();
    if (!tag.membershipKnown) { return; }
    if (tag.resolvedHashes.size() == 1 && tag.resolvedHashes.front() == *f.hash) { entered = true; }
    if (entered && tag.resolvedCount == 0) { left = true; }
  });
  QVERIFY(bridge.openNormal(f.native()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && sessions.count() == 1 && latest(rows), 15000);
  auto command = request(rows, sessions[0][0].toULongLong(), 185, *f.hash, ui::FileOperation::Relocate, destination);
  QVERIFY(bridge.prepareFileOperation(command));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && prepared(plans), 10000);
  QVERIFY2(prepared(plans)->failure.isEmpty(), qPrintable(prepared(plans)->failure));
  QVERIFY(!entered);
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && finished(results), 15000);
  QVERIFY2(finished(results)->completed, qPrintable(finished(results)->failure));
  const auto persisted = inventory(f);
  QCOMPARE(persisted.downloads.size(), std::size_t{1});
  QCOMPARE(persisted.downloads[0].saveDirectory, destination.toStdString());
  QVERIFY(!QFileInfo::exists(source));
  if (scenario != 1) { QTRY_VERIFY_WITH_TIMEOUT(entered && left, 15000); }
  else { QTRY_VERIFY_WITH_TIMEOUT(entered && !left, 15000); }
  if (hasPayload) {
   QCOMPARE(test::read(moved), bytes);
   sameInode(moved, f.files.front().before);
  } else {
   QVERIFY(!QFileInfo::exists(moved));
  }
  QVERIFY(bridge.closeSession());
  QTRY_VERIFY_WITH_TIMEOUT(closed.count() == 1, 15000);
  QVERIFY(closed[0][1].toBool() && closed[0][2].toBool());
  const auto saved = core::readSavedDownloadTags(test::read(tagPath).toStdString());
  QVERIFY(saved && saved->tags.size() == 1 && saved->tags.front().uniqueHashes.size() == std::size_t(scenario == 1));
  QVERIFY(storage::ProfileLease::acquire(f.native()));
 }
 void actualPausedAdmissionMovesOneFileAndRechecksWithoutChangingIntent() {
  test::OwnedEngineFixture f(true);edit(f,{{"state","i70e"},{"maxdl","i8192e"}});QTRY_VERIFY_WITH_TIMEOUT(f.ready(),30000);
  const auto destination=f.root.path()+QStringLiteral("/per-file");QVERIFY(QDir().mkpath(destination));const auto moved=destination+QStringLiteral("/chosen.bin");
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),traffic(&bridge,&app::SessionBridge::progressReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),f.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),30000);QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);QTRY_VERIFY_WITH_TIMEOUT(completed(traffic,*f.hash)==test::OwnedEngineFixture::PayloadBytes,30000);
  QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Pause));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(rows,*f.hash)&&item(rows,*f.hash)->state==QStringLiteral("Paused"),10000);
  const auto original=f.payload+'/'+f.files[0].relative;const auto bytes=test::read(original);const auto sibling=f.payload+'/'+f.files.back().relative;const auto siblingBytes=test::read(sibling);const auto saved=inventory(f).downloads[0];
  auto value=request(rows,sessions[0][0].toULongLong(),180,*f.hash,ui::FileOperation::MoveFile,moved);value.originalIndex=0;
  QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));QCOMPARE(prepared(plans)->paths.size(),std::size_t(1));
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),15000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QVERIFY2(finished(results)->failure.isEmpty(),qPrintable(finished(results)->failure));
  QCOMPARE(test::read(moved),bytes);QVERIFY(!QFileInfo::exists(original));QCOMPARE(test::read(sibling),siblingBytes);sameInode(moved,f.files[0].before);
  const auto current=inventory(f);QCOMPARE(current.downloads[0].saveDirectory,saved.saveDirectory);QCOMPARE(current.downloads[0].saveFile,saved.saveFile);QCOMPARE(current.downloads[0].forceStart,saved.forceStart);QCOMPARE(current.paused.size(),std::size_t(1));QCOMPARE(current.paused[0].hash,*f.hash);QTRY_VERIFY_WITH_TIMEOUT(item(rows,*f.hash)&&item(rows,*f.hash)->state==QStringLiteral("Paused"),10000);
  const auto state=parse(test::read(f.stateFile));const auto* links=state.find("attributes")->find("filelinks2");QVERIFY(links);QVERIFY(std::ranges::any_of(links->children,[&](const core::Node& n){return n.type==core::Node::Type::Bytes&&n.bytes.ends_with(moved.toStdString());}));QCOMPARE(state.find("resume")->find("data")->find("valid")->integer,std::int64_t(0));
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));
 }
 void explicitReplacementWorkerRequiresReviewedConsentAndRetainsPriorFile() {
  test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});const auto source=f.payload+'/'+f.files[0].relative;const auto bytes=test::read(source);const auto target=f.root.path()+QStringLiteral("/occupied.bin");test::write(target,"prior destination");
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);auto value=request(rows,sessions[0][0].toULongLong(),211,*f.hash,ui::FileOperation::ReplaceFile,target);value.originalIndex=0;
  QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));const auto retained=prepared(plans)->retainedPreimage;QVERIFY(!retained.isEmpty()&&prepared(plans)->priorDestinationSha256.size()==64);QVERIFY(!QFileInfo::exists(retained));
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans),false)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY(!finished(results)->completed);QCOMPARE(test::read(source),bytes);QCOMPARE(test::read(target),QByteArray("prior destination"));
  value=request(rows,sessions[0][0].toULongLong(),212,*f.hash,ui::FileOperation::ReplaceFile,target);value.originalIndex=0;plans.clear();results.clear();QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY(prepared(plans)->failure.isEmpty());QVERIFY(bridge.executeFileOperation(copied(prepared(plans),true)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QCOMPARE(finished(results)->retainedPreimage,retained);QCOMPARE(test::read(target),bytes);QCOMPARE(test::read(retained),QByteArray("prior destination"));QVERIFY(!QFileInfo::exists(source));
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));
 }
 void originalRecycleDefaultUsesOnlyGeneratedTrashAndRequiresConfirmation() {
  test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});const auto data=f.root.path()+QStringLiteral("/xdg-data");QVERIFY(QDir().mkpath(data));
  struct Environment {QByteArray previous=qgetenv("XDG_DATA_HOME");bool present=qEnvironmentVariableIsSet("XDG_DATA_HOME");~Environment(){if(present){qputenv("XDG_DATA_HOME",previous);}else{qunsetenv("XDG_DATA_HOME");}}} environment;
  QVERIFY(qputenv("XDG_DATA_HOME",data.toUtf8()));const auto source=f.payload+'/'+f.files[0].relative;const auto bytes=test::read(source);
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);
  auto value=request(rows,sessions[0][0].toULongLong(),190,*f.hash,ui::FileOperation::RemoveDeleteData);value.deleteTorrentFile=false;value.recyclePayload.reset();
  QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));QVERIFY(prepared(plans)->recyclePayload);QVERIFY(!QFileInfo::exists(data+QStringLiteral("/Trash")));QCOMPARE(prepared(plans)->paths.size(),std::size_t(1));const auto trashData=prepared(plans)->paths[0].destination;QVERIFY(trashData.startsWith(data+QStringLiteral("/Trash/files/")));
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans),false)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY(!finished(results)->completed);QCOMPARE(test::read(source),bytes);QVERIFY(!QFileInfo::exists(data+QStringLiteral("/Trash")));
  value=request(rows,sessions[0][0].toULongLong(),191,*f.hash,ui::FileOperation::RemoveDeleteData);value.deleteTorrentFile=false;value.recyclePayload.reset();plans.clear();results.clear();QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY(prepared(plans)->failure.isEmpty());QVERIFY(bridge.executeFileOperation(copied(prepared(plans),true)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QCOMPARE(test::read(trashData),bytes);QVERIFY(!QFileInfo::exists(source));
  const auto info=data+QStringLiteral("/Trash/info/")+QFileInfo(trashData).fileName()+QStringLiteral(".trashinfo");QVERIFY(test::read(info).startsWith("[Trash Info]\nPath="));QVERIFY(inventory(f).downloads.empty());
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));
 }

 void interruptedKeepDataStartupIsReadOnlyAndNeverReplayed_data(){QTest::addColumn<bool>("normal");QTest::newRow("preview")<<false;QTest::newRow("normal")<<true;}
 void interruptedKeepDataStartupIsReadOnlyAndNeverReplayed(){
  QFETCH(bool,normal);test::OwnedEngineFixture f(false);edit(f,{{"state","i75e"}});
  {auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);auto plan=storage::prepareFileOperation(*lease,{*f.hash,storage::FileOperationKind::RemoveKeepData,{}});QVERIFY(plan);auto confirmed=storage::confirmFileOperation(*plan,plan->preview().approvalScopeDigest,false);QVERIFY(confirmed);QVERIFY(!storage::applyFileOperation(*lease,std::move(*plan),*confirmed,interruptKeepData));QVERIFY(storage::keepDataRemovalNeedsReview(*lease));}
  const auto before=test::read(f.profile+"/downloads.config"),state=test::read(f.stateFile),journal=test::read(f.profile+"/BiglyBTC.file-operation"),payload=test::read(f.payload+'/'+f.files[0].relative);
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),native(&bridge,&app::SessionBridge::nativeSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(normal?bridge.openNormal(f.native()):bridge.open(f.native(),f.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);QCOMPARE(native.count(),0);QVERIFY(item(rows,*f.hash));
  QVERIFY(bridge.prepareFileOperation(request(rows,sessions[0][0].toULongLong(),901,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY(!prepared(plans)->failure.isEmpty());
  QCOMPARE(test::read(f.profile+"/downloads.config"),before);QCOMPARE(test::read(f.stateFile),state);QCOMPARE(test::read(f.profile+"/BiglyBTC.file-operation"),journal);QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payload);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool()&&closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));QCOMPARE(test::read(f.profile+"/BiglyBTC.file-operation"),journal);
 }

 void actualWindowKeepDataUsesExistingReviewAndCancelWithoutOptimisticRemoval(){
  test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});const auto payload=test::read(f.payload+'/'+f.files[0].relative),before=test::read(f.profile+"/downloads.config");
  app::SessionBridge bridge;ui::LibraryWindow window;window.setOfflinePreview(false);window.show();
  connect(&bridge,&app::SessionBridge::snapshotReady,&window,&ui::LibraryWindow::setPresentation);connect(&bridge,&app::SessionBridge::columnLayoutSessionReady,&window,&ui::LibraryWindow::beginColumnLayoutSession);connect(&bridge,&app::SessionBridge::busyChanged,&window,&ui::LibraryWindow::setBusy);
  connect(&bridge,&app::SessionBridge::fileOperationPrepared,&window,&ui::LibraryWindow::setFileOperationPlan);connect(&bridge,&app::SessionBridge::fileOperationFinished,&window,&ui::LibraryWindow::setFileOperationResult);
  connect(&window,&ui::LibraryWindow::fileOperationPlanRequested,&bridge,[&](ui::FileOperationRequest r){if(!bridge.prepareFileOperation(r)){window.rejectFileOperationRequest(r);}});
  connect(&window,&ui::LibraryWindow::fileOperationExecuteRequested,&bridge,[&](ui::FileOperationSubmission r){if(!bridge.executeFileOperation(r)){window.rejectFileOperationSubmission(r);}});
  connect(&window,&ui::LibraryWindow::fileOperationCancelRequested,&bridge,&app::SessionBridge::cancelFileOperation);
  QSignalSpy results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&window.model().rowCount()==1,10000);window.table().selectRow(0);window.table().setCurrentIndex(window.model().index(0,0));
  auto* remove=window.findChild<QAction*>("classic-remove");QVERIFY(remove);QTRY_VERIFY(remove->isEnabled());QCOMPARE(remove->shortcut(),QKeySequence(QStringLiteral("Delete")));remove->trigger();
  QPointer<ui::FileOperationDialog> dialog=window.findChild<ui::FileOperationDialog*>();QVERIFY(dialog);QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&dialog&&dialog->plan(),10000);QVERIFY(!dialog->plan()->deleteTorrentFile);
  dialog->findChild<QPushButton*>("file-operation-cancel")->click();QTRY_VERIFY(dialog.isNull());QCOMPARE(results.count(),0);QCOMPARE(window.model().rowCount(),1);QCOMPARE(test::read(f.profile+"/downloads.config"),before);QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payload);
  remove->trigger();dialog=window.findChild<ui::FileOperationDialog*>();QVERIFY(dialog);QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&dialog&&dialog->plan(),10000);dialog->findChild<QPushButton*>("file-operation-execute")->click();
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results)&&window.model().rowCount()==0,10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payload);QVERIFY(!QFileInfo::exists(f.stateFile));
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool()&&closed[0][2].toBool());
 }
 void selectedPrivateOrMixedRouteCannotBorrowPublicRemoval_data(){QTest::addColumn<QByteArray>("networks");QTest::newRow("pure")<<QByteArray("l3:I2Pe");QTest::newRow("mixed")<<QByteArray("l6:Public3:I2Pe");}
 void selectedPrivateOrMixedRouteCannotBorrowPublicRemoval(){
  QFETCH(QByteArray,networks);test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});auto state=parse(test::read(f.stateFile));auto attrs=core::Document::parse(encoded(*state.find("attributes")),storage::compatibleConfigLimits());QVERIFY(attrs);QVERIFY(attrs->replaceValue("networks",networks.toStdString()));QVERIFY(state.replaceValue("attributes",attrs->serialize()));test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  const auto before=test::read(f.stateFile),inventoryBytes=test::read(f.profile+"/downloads.config"),payload=test::read(f.payload+'/'+f.files[0].relative);app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);QVERIFY(bridge.prepareFileOperation(request(rows,sessions[0][0].toULongLong(),950,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY(!prepared(plans)->failure.isEmpty());
  QCOMPARE(test::read(f.stateFile),before);QCOMPARE(test::read(f.profile+"/downloads.config"),inventoryBytes);QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payload);QVERIFY(!QFileInfo::exists(f.profile+"/BiglyBTC.file-operation"));QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);
 }

 void normalSessionRetiresMissingLowNoiseTorrentAfterOriginalDelay_data(){
  QTest::addColumn<bool>("stopped");
  QTest::newRow("deleting-tag-skips-history")<<true;
  QTest::newRow("late-stop-does-not-reenroll")<<false;
 }
 void normalSessionRetiresMissingLowNoiseTorrentAfterOriginalDelay(){
  QFETCH(bool,stopped);
  test::OwnedEngineFixture f(false,true);
  const auto payload=f.payload+'/'+f.files.front().relative;
  if(stopped){QVERIFY(QFile::remove(payload));}
  auto state=parse(test::read(f.stateFile));
  auto attributes=parse(QByteArray::fromStdString(encoded(*state.find("attributes"))));
  QVERIFY(attributes.replaceValue("flags","i16e"));
  const auto fileProgress="d10:downloadedli"+std::to_string(f.files.front().expected.size())+"eee";
  QVERIFY(attributes.replaceValue("filedownloaded",fileProgress));
  if(stopped){
    auto primaryAttributes=attributes;
    QVERIFY(primaryAttributes.replaceValue("flags","i0e"));
    QVERIFY(primaryAttributes.eraseValue("filedownloaded").value_or(false));
    QVERIFY(state.replaceValue("attributes",primaryAttributes.serialize()));
    const auto hash=f.hash->bytes();
    libtorrent::entry cacheRow(libtorrent::entry::dictionary_type{});
    cacheRow["hash"]=std::string(reinterpret_cast<const char*>(hash.data()),hash.size());
    cacheRow["simple"]=std::int64_t{1};
    auto entry=parse(QByteArray::fromStdString(test::encoded(cacheRow)));
    QVERIFY(entry.replaceValue("attributes",attributes.serialize()));
    const std::string emptyGzip("\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x4b\x49\x05\x00\x8b\x29\x90\x7d\x02\x00\x00\x00",22);
    auto cache=storage::EncodedDocument::parse(emptyGzip);
    QVERIFY(cache&&cache->compressed());
    QVERIFY(cache->replaceValue("state","l"+entry.serialize()+'e'));
    const auto bytes=cache->serialize();
    QVERIFY(bytes);
    test::write(f.profile+"/active/cache.dat",QByteArray::fromStdString(*bytes));
  }else{
    QVERIFY(state.replaceValue("attributes",attributes.serialize()));
  }
  test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  const auto archive=f.profile+"/torrents/"+QString::fromStdString(f.hash->hex())+".torrent";
  const auto archiveBytes=QByteArray::fromStdString(state.serialize());
  test::write(archive,archiveBytes);
  const auto archivePath=archive.toUtf8().toStdString();
  edit(f,{{"state",stopped?"i70e":"i0e"},{"forceStart","i0e"},{"torrent",std::to_string(archivePath.size())+':'+archivePath}});
  const auto preserved=f.payload+"/preserved.txt";
  test::write(preserved,"Unrelated data");
  const auto tagPath=f.profile+"/tag.config";
  std::unique_ptr<test::OwnedEngineFixture> sibling,activeSibling,queuedSibling;
  QString siblingState,siblingPayload;
  std::optional<core::TorrentHash> pendingHash;
  constexpr int deletingRules=35; // Cross the recurring automation addition cap.
  if(stopped){
    sibling=std::make_unique<test::OwnedEngineFixture>(false,false,QByteArray(131072,'a'));
    activeSibling=std::make_unique<test::OwnedEngineFixture>(false,false,QByteArray(131072,'d'));
    queuedSibling=std::make_unique<test::OwnedEngineFixture>(false,false,QByteArray(131072,'e'));
    activeSibling->requestSavedRecheck();
    queuedSibling->requestSavedRecheck();
    QVERIFY(f.hash->hex()<sibling->hash->hex());
    siblingState=f.profile+"/active/"+QString::fromStdString(sibling->hash->hex())+".dat";
    siblingPayload=sibling->payload+'/'+sibling->files.front().relative;
    auto siblingDocument=parse(test::read(sibling->stateFile));
    QVERIFY(siblingDocument.replaceValue("attributes",attributes.serialize()));
    test::write(siblingState,QByteArray::fromStdString(siblingDocument.serialize()));
    const auto activeState=f.profile+"/active/"+QString::fromStdString(activeSibling->hash->hex())+".dat";
    test::write(activeState,test::read(activeSibling->stateFile));
    const auto queuedState=f.profile+"/active/"+QString::fromStdString(queuedSibling->hash->hex())+".dat";
    test::write(queuedState,test::read(queuedSibling->stateFile));
    const auto savedRow=[&](test::OwnedEngineFixture& other,const QString& path,const char* state,const char* position){
      const auto pathBytes=path.toUtf8().toStdString();
      edit(other,{{"state",state},{"forceStart","i0e"},{"position",position},
          {"torrent",std::to_string(pathBytes.size())+':'+pathBytes}});
      const auto document=parse(test::read(other.profile+"/downloads.config"));
      return encoded(document.find("downloads")->children.front());
    };
    auto primaryInventory=parse(test::read(f.profile+"/downloads.config"));
    const auto downloads="l"+encoded(primaryInventory.find("downloads")->children.front())
        +savedRow(*sibling,siblingState,"i70e","i2e")+savedRow(*activeSibling,activeState,"i75e","i3e")
        +savedRow(*queuedSibling,queuedState,"i75e","i4e")+'e';
    QVERIFY(primaryInventory.replaceValue("downloads",downloads));
    test::write(f.profile+"/downloads.config",QByteArray::fromStdString(primaryInventory.serialize()));
    const auto path=f.profile+"/biglybt.config";
    auto settings=parse(QFile::exists(path)?test::read(path):QByteArray("de"));
    QVERIFY(settings.replaceValue("Download History Enabled","i1e"));
    QVERIFY(settings.replaceValue("locale","5:en_GB"));
    QVERIFY(settings.replaceValue("tagmanager.enable","i1e"));
    QVERIFY(settings.replaceValue("max downloads","i1e"));
    QVERIFY(settings.replaceValue("max active torrents","i1e"));
    QVERIFY(settings.replaceValue("StartStopManager_iMinSpeedForActiveDL","i0e"));
    QVERIFY(settings.replaceValue("Bind IP","9:127.0.0.1"));
    QVERIFY(settings.replaceValue("Enforce Bind IP","i1e"));
    for(const auto* name:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Server Enable UDP",
        "IPV6 Enable Support","Peer Source Selection Default.Tracker","Peer Source Selection Default.DHT",
        "Peer Source Selection Default.PeerExchange","Plugin.DHT.dht.enabled","Plugin.mldht.enable",
        "PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){
      QVERIFY(settings.replaceValue(name,"i0e"));
    }
    test::write(path,QByteArray::fromStdString(settings.serialize()));
    {
      auto lease=storage::ProfileLease::acquire(f.native());
      const auto policy=engine::readNetworkPolicy(&settings,{.mode=engine::NetworkMode::Normal});
      QVERIFY(lease&&policy);
      const auto unresolved=engine::parseMagnetIntent(
          "magnet:?xt=urn:btih:6666666666666666666666666666666666666666",f.payload.toStdString(),true,*policy);
      QVERIFY(unresolved);
      const auto saved=engine::queuePendingMagnet(*lease,*unresolved,*policy);
      QVERIFY2(saved,saved?"":saved.error().message.c_str());
      pendingHash=saved->hash;
      auto config=storage::ConfigFile::load(*lease,"biglybt.config");
      QVERIFY(config);
      const auto* pending=config->document().find("MagnetPlugin.active.magnets");
      QVERIFY(pending&&pending->children.size()==2);
      auto legacy=core::Document::parse(encoded(pending->children.back()));
      QVERIFY(legacy&&legacy->eraseValue("other_metadata").value_or(false));
      const auto originals="d"+encoded(pending->children.front())+legacy->serialize()+'e';
      QVERIFY(config->document().replaceValue("MagnetPlugin.active.magnets",originals));
      QVERIFY(config->save(*lease));
    }
    libtorrent::entry tags(libtorrent::entry::dictionary_type{});
    for(int id=1;id<=deletingRules;++id){
      const auto key=std::to_string(id);
      auto& rule=tags["3"][key];
      rule["n"]=std::string("Generated low-noise Deleting rule ")+key;
      rule["o"]=libtorrent::entry::list_type{};
      rule["c"]["pp.constraint"]=libtorrent::entry::list_type{
          libtorrent::entry("hasTag(\"Deleting\")&&isLowNoise()&&countTag(\"Deleting\")==1&&tagPosition(\"Deleting\")==0"),
          libtorrent::entry("am=0;")};
    }
    test::write(tagPath,QByteArray::fromStdString(test::encoded(tags)));
  }

  app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed),
      notices(&bridge,&app::SessionBridge::messageReady);
  QElapsedTimer elapsed;
  elapsed.start();
  QVERIFY(bridge.openNormal(f.native()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(rows,*f.hash),15000);
  QVERIFY(QFile::exists(f.stateFile));
  if(stopped){
    QVERIFY(pendingHash&&item(rows,*pendingHash));
    const auto activeAdmission=[&]{
      const auto active=item(rows,*activeSibling->hash);
      return active?active->providerAdmission:quint64{0};
    };
    QTRY_VERIFY_WITH_TIMEOUT(activeAdmission()!=0,15000);
    const auto admission=activeAdmission();
    const auto detachedQueue=[&]{
      const auto queued=item(rows,*queuedSibling->hash);
      return queued&&queued->providerAdmission==0&&queued->state==QStringLiteral("Queued");
    };
    QVERIFY(detachedQueue());
    test::write(f.profile+"/dlhistorya.config","not a history dictionary");
    QTRY_VERIFY_WITH_TIMEOUT(latest(rows)&&!item(rows,*f.hash)&&!QFile::exists(f.stateFile),66000);
    QVERIFY(elapsed.elapsed()>=60000);
    QVERIFY(item(rows,*sibling->hash)&&QFile::exists(siblingPayload));
    QVERIFY(QFile::remove(siblingPayload));
    QVERIFY(!notices.empty());
    QCOMPARE(notices.last()[0].toString(),QStringLiteral("A low-noise torrent with missing data was removed."));
    QCOMPARE(test::read(f.profile+"/dlhistorya.config"),QByteArray("not a history dictionary"));
    const auto backup=core::readSavedDownloadTags(test::read(tagPath+".bak").toStdString());
    const auto final=core::readSavedDownloadTags(test::read(tagPath).toStdString());
    const std::vector<core::TorrentHash> removed{*f.hash};
    QVERIFY(backup&&backup->tags.size()==deletingRules);
    QVERIFY(std::ranges::all_of(backup->tags,[&](const auto& tag){return tag.uniqueHashes==removed;}));
    QVERIFY(final&&final->tags.size()==deletingRules);
    QVERIFY(std::ranges::all_of(final->tags,[](const auto& tag){return tag.uniqueHashes.empty();}));
    QTest::qWait(2000);
    QVERIFY(item(rows,*sibling->hash)&&QFile::exists(siblingState));
    QCOMPARE(activeAdmission(),admission);
    QVERIFY(detachedQueue());
    QVERIFY(item(rows,*pendingHash));
    const auto remaining=inventory(f);
    QCOMPARE(remaining.downloads.size(),std::size_t{3});
    QVERIFY(std::ranges::any_of(remaining.downloads,[&](const auto& saved){return saved.hash==sibling->hash;}));
  }else{
    QTRY_VERIFY_WITH_TIMEOUT(elapsed.elapsed()>=61000,66000);
    QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Stop));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(rows,*f.hash)&&item(rows,*f.hash)->state==QStringLiteral("Stopped"),10000);
    QVERIFY(QFile::remove(payload));
    QVERIFY(bridge.refresh());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);
    QTest::qWait(2000);
    QVERIFY(item(rows,*f.hash)&&QFile::exists(f.stateFile));
    QCOMPARE(inventory(f).downloads.size(),std::size_t{1});
  }
  QCOMPARE(test::read(archive),archiveBytes);
  QCOMPARE(test::read(preserved),QByteArray("Unrelated data"));
  QVERIFY(!QFile::exists(f.profile+"/BiglyBTC.file-operation"));
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);
 }

#ifdef __linux__
 void normalSessionDoesNotRetryLowNoiseRemovalAfterThePayloadReturns(){
  test::OwnedEngineFixture f(false,true);
  const auto payload=f.payload+'/'+f.files.front().relative;
  QVERIFY(QFile::remove(payload));
  auto state=parse(test::read(f.stateFile));
  auto attrs=parse(QByteArray::fromStdString(encoded(*state.find("attributes"))));
  QVERIFY(attrs.replaceValue("flags","i16e"));
  QVERIFY(attrs.replaceValue("filedownloaded","d10:downloadedli"+std::to_string(f.files.front().expected.size())+"eee"));
  QVERIFY(state.replaceValue("attributes",attrs.serialize()));
  test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  edit(f,{{"state","i70e"},{"forceStart","i0e"}});
  auto settings=parse(QByteArray("de"));
  QVERIFY(settings.replaceValue("Bind IP","9:127.0.0.1"));
  QVERIFY(settings.replaceValue("Enforce Bind IP","i1e"));
  for(const auto* name:{"IPV6 Enable Support","Plugin.DHT.dht.enabled","Plugin.mldht.enable",
      "PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){
    QVERIFY(settings.replaceValue(name,"i0e"));
  }
  test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(settings.serialize()));
  const auto journal=f.profile+"/BiglyBTC.file-operation";
  startupJournalTemporary=(journal+".BiglyBTC.fileop-saving").toStdString();
  startupRestoredPayload=payload;
  startupInventory=f.profile+"/downloads.config";
  startupHeldInventory=startupInventory+".held-by-test";
  const auto savedInventory=test::read(startupInventory);
  restoredDuringStartupJournal=false;
  restoreDuringStartupJournal=true;
  const auto disarm=qScopeGuard([]{restoreDuringStartupJournal=false;});
  app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QElapsedTimer startup;
  startup.start();
  QVERIFY(bridge.openNormal(f.native()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(rows,*f.hash),15000);
  QTRY_VERIFY_WITH_TIMEOUT(restoredDuringStartupJournal.load(),75000);
  QVERIFY(!QFile::exists(startupInventory));
  QVERIFY(!QFile::exists(startupInventory+".bak"));
  QVERIFY(bridge.refresh());
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),3000);
  QCOMPARE(test::read(payload),QByteArray("user restored payload"));
  QVERIFY(!QFile::exists(journal));
  QVERIFY(QFile::rename(startupHeldInventory,startupInventory));
  QCOMPARE(test::read(startupInventory),savedInventory);
  QVERIFY(QFile::rename(payload,payload+".moved"));
  QVERIFY(startup.elapsed()<65000);
  QTest::qWait(6500);
  QCOMPARE(test::read(payload+".moved"),QByteArray("user restored payload"));
  QVERIFY(item(rows,*f.hash)&&QFile::exists(f.stateFile)&&!QFile::exists(journal));
  QCOMPARE(inventory(f).downloads.size(),std::size_t{1});
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);
 }
#endif

 void actualNormalWindowTransferRemovalMovesOnlyExistingHistory_data(){QTest::addColumn<int>("historyMode");QTest::newRow("enabled-actual-active-to-dead")<<0;QTest::newRow("unicode-common-literal-names-and-groups")<<3;QTest::newRow("disabled-no-event-write")<<1;QTest::newRow("corrupt-auxiliary-warning-removal-stays-saved")<<2;}
 void actualNormalWindowTransferRemovalMovesOnlyExistingHistory(){
  QFETCH(int,historyMode);test::OwnedEngineFixture f(false,true);edit(f,{{"state","i70e"},{"maxdl","i8192e"}});QTRY_VERIFY_WITH_TIMEOUT(f.ready(),30000);
  QTcpServer tracker;
  QVERIFY(tracker.listen(QHostAddress::LocalHost,0));
  const auto hashBytes = f.hash->bytes();
  const QByteArray trackerHash(reinterpret_cast<const char*>(hashBytes.data()),static_cast<qsizetype>(hashBytes.size()));
  int announces = 0;
  bool malformed = false;
  connect(&tracker,&QTcpServer::newConnection,&tracker,[&] {
   while (tracker.hasPendingConnections()) {
    auto* socket = tracker.nextPendingConnection();
    auto pending = std::make_shared<QByteArray>();
    connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
    connect(socket,&QTcpSocket::readyRead,socket,[&,socket,pending] {
     *pending += socket->readAll();
     if (pending->size() > 16384) { malformed = true; socket->abort(); return; }
     if (!pending->contains("\r\n\r\n")) { return; }
     const auto fields = pending->left(pending->indexOf("\r\n")).split(' ');
     const auto target = fields.value(1);
     const bool scrape = target.startsWith("/scrape?");
     bool matched = false;
     for (const auto& field : target.mid(target.indexOf('?')+1).split('&')) {
      if (field.startsWith("info_hash=") && QByteArray::fromPercentEncoding(field.mid(10)) == trackerHash) {
       matched = true;
      }
     }
     if (fields.size() != 3 || fields[0] != "GET" || (!scrape && !target.startsWith("/announce?")) || !matched) {
      malformed = true;
      socket->abort();
      return;
     }
     QByteArray body;
     if (scrape) {
      libtorrent::entry reply(libtorrent::entry::dictionary_type{});
      auto& record = reply["files"][trackerHash.toStdString()];
      record["complete"] = 0;
      record["incomplete"] = 1;
      record["downloaded"] = 0;
      body = QByteArray::fromStdString(test::encoded(reply));
     } else {
      ++announces;
      QByteArray peer("\x7f\0\0\x01",4);
      peer.append(static_cast<char>(f.port()>>8));
      peer.append(static_cast<char>(f.port()));
      body = "d8:intervali3600e5:peers6:" + peer + 'e';
     }
     socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: "
         + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
     socket->disconnectFromHost();
     pending->clear();
    });
   }
  });
  auto state=parse(test::read(f.stateFile));auto attrs=core::Document::parse(encoded(*state.find("attributes")),storage::compatibleConfigLimits());QVERIFY(attrs);QVERIFY(attrs->replaceValue("stats.download.added.time","i42000e"));QVERIFY(attrs->replaceValue("parameters","d25:stats.download.added.timei51000ee"));QVERIFY(state.replaceValue("attributes",attrs->serialize()));const auto url=QStringLiteral("http://127.0.0.1:%1/announce").arg(tracker.serverPort()).toUtf8();QVERIFY(state.replaceValue("announce",std::to_string(url.size())+':'+url.toStdString()));test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  libtorrent::entry config(libtorrent::entry::dictionary_type{});config["Bind IP"]="127.0.0.1";config["Enforce Bind IP"]=1;
  for(const auto* field:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Server Enable UDP","IPV6 Enable Support","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){config[field]=0;}
  config["Peer Source Selection Default.Tracker"]=1;config["Tracker Client Enable TCP"]=1;config["Download History Enabled"]=historyMode==1?0:1;config["opaque.history.remove"]=std::string("\0\xffR",3);test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(test::encoded(config)));
  const auto cfg=parse(test::read(f.profile+"/biglybt.config"));const auto policy=engine::readNetworkPolicy(&cfg,{.mode=engine::NetworkMode::Normal});QVERIFY(policy);QVERIFY(policy->bindAddresses==std::vector<std::string>{"127.0.0.1"}&&policy->outgoingTcp&&policy->httpTrackers&&!policy->incomingTcp&&!policy->incomingUtp&&!policy->outgoingUtp&&!policy->udpTrackers&&!policy->dht&&!policy->pex&&!policy->lsd&&!policy->upnp&&!policy->natpmp);
  const auto hash=f.hash->bytes();const std::string rawHash(reinterpret_cast<const char*>(hash.data()),hash.size());core::DownloadHistoryNewRecord old;old.uid=core::originalDownloadHistoryUid(rawHash,42000);old.hash=rawHash;old.name="Existing genuine active fixture";old.saveLocation=(f.payload+'/'+f.files[0].relative).toStdString();old.size=test::OwnedEngineFixture::PayloadBytes;old.addTime=51000;old.completeTime=123;old.tags={"historic-tag"};const auto history=core::editSavedDownloadHistory("d6:opaque3:rawe",core::DownloadHistoryAppend{old});QVERIFY(history);
  auto active=core::Document::parse(history->value.source->originalBytes());QVERIFY(active);const auto& row=active->find("records")->children.front();auto record=core::Document::parse(active->originalBytes().substr(row.begin,row.end-row.begin));QVERIFY(record);QVERIFY(record->replaceValue("opaque.removal","d4:keep2:"+std::string("\0\xff",2)+"e"));QVERIFY(active->replaceValue("records","l"+record->serialize()+"e"));const auto activeBefore=QByteArray::fromStdString(active->serialize());test::write(f.profile+"/dlhistorya.config",historyMode==2?QByteArray("not a history dictionary"):activeBefore);test::write(f.profile+"/dlhistoryd.config","d6:opaque4:deade");
  removalTagFixture(f,historyMode==3);const auto tagsBefore=test::read(f.profile+"/tag.config");
  app::SessionBridge bridge;ui::LibraryWindow window;window.setOfflinePreview(false);window.show();
  connect(&bridge,&app::SessionBridge::snapshotReady,&window,&ui::LibraryWindow::setPresentation);connect(&bridge,&app::SessionBridge::columnLayoutSessionReady,&window,&ui::LibraryWindow::beginColumnLayoutSession);connect(&bridge,&app::SessionBridge::busyChanged,&window,&ui::LibraryWindow::setBusy);
  connect(&bridge,&app::SessionBridge::fileOperationPrepared,&window,&ui::LibraryWindow::setFileOperationPlan);connect(&bridge,&app::SessionBridge::fileOperationFinished,&window,&ui::LibraryWindow::setFileOperationResult);
  connect(&window,&ui::LibraryWindow::fileOperationPlanRequested,&bridge,[&](ui::FileOperationRequest r){if(!bridge.prepareFileOperation(r)){window.rejectFileOperationRequest(r);}});connect(&window,&ui::LibraryWindow::fileOperationExecuteRequested,&bridge,[&](ui::FileOperationSubmission r){if(!bridge.executeFileOperation(r)){window.rejectFileOperationSubmission(r);}});connect(&window,&ui::LibraryWindow::fileOperationCancelRequested,&bridge,&app::SessionBridge::cancelFileOperation);
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),traffic(&bridge,&app::SessionBridge::progressReady),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy rechecked(&bridge,&app::SessionBridge::recheckReady);
  QSignalSpy messages(&bridge,&app::SessionBridge::messageReady);
  const auto terminalRecheck = [&] {
   return rechecked.empty() ? ui::RecheckPresentation{}
       : qvariant_cast<ui::RecheckPresentation>(rechecked.last()[0]);
  };
  QVERIFY(bridge.openNormal(f.native()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows)&&item(rows,*f.hash),30000);
  // Normal startup deliberately refuses an invented resume map. Check the
  // generated payload through the same explicit action that a user can run.
  const auto checkTarget = target(rows,*f.hash);
  const ui::RecheckKey checkKey{sessions.last()[0].toULongLong(),1,checkTarget.generation};
  QVERIFY(bridge.forceRecheck({checkKey,{checkTarget},std::make_shared<std::stop_source>()}));
  QTRY_VERIFY_WITH_TIMEOUT(terminalRecheck()&&terminalRecheck()->terminal,30000);
  const auto scan = terminalRecheck();
  QVERIFY2(scan->stage == ui::RecheckStage::Finished, qPrintable(scan->message));
  QVERIFY(scan->pieceMapSaved && !scan->resumed && !scan->saveUncertain);
  // Start must target the final snapshot emitted just before this message.
  QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(messages,[&](const auto& args){
    return args.front().toString()==scan->message;
  }),5000);
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(rows)->revision>checkTarget.generation,10000);
  QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Start));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&completed(traffic,*f.hash)>0,30000);
  QVERIFY(announces>0&&!malformed);
  window.table().selectRow(0);window.table().setCurrentIndex(window.model().index(0,0));auto* remove=window.findChild<QAction*>("classic-remove");QVERIFY(remove);QTRY_VERIFY(remove->isEnabled());remove->trigger();QPointer<ui::FileOperationDialog> dialog=window.findChild<ui::FileOperationDialog*>();QVERIFY(dialog);QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&dialog&&dialog->plan(),10000);QVERIFY(!dialog->plan()->deleteTorrentFile);const auto before=QDateTime::currentMSecsSinceEpoch();dialog->findChild<QPushButton*>("file-operation-execute")->click();
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results)&&window.model().rowCount()==0,15000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QVERIFY(!QFileInfo::exists(f.stateFile));QVERIFY(inventory(f).downloads.empty());for(const auto& file:f.files){sameInode(f.payload+'/'+file.relative,file.before);}const auto retiredPayload=test::read(f.payload+'/'+f.files[0].relative);
  if(historyMode==0||historyMode==3){QVERIFY2(finished(results)->failure.isEmpty(),qPrintable(finished(results)->failure));const auto a=core::readSavedDownloadHistory(test::read(f.profile+"/dlhistorya.config").toStdString()),d=core::readSavedDownloadHistory(test::read(f.profile+"/dlhistoryd.config").toStdString());QVERIFY(a&&d);QVERIFY(a->records.empty());QCOMPARE(d->records.size(),std::size_t{1});const auto& removed=d->records.front();QCOMPARE(removed.uid,old.uid);QVERIFY(removed.hash==old.hash);QCOMPARE(removed.addTime,old.addTime);const std::vector<std::string> expectedTags=historyMode==3?std::vector<std::string>{"Ω","😀2","😀10","тег2","Тег10","σ2","Σ10","İ2","i10"}:std::vector<std::string>{"First","Disk2","Disk10","B1","A1","A1"};QVERIFY(removed.tags==expectedTags);QVERIFY(removed.removeTime>=before&&removed.removeTime<=QDateTime::currentMSecsSinceEpoch());const auto* opaque=d->source->find("records")->children[0].find("opaque.removal");QVERIFY(opaque);QCOMPARE(d->source->originalBytes().substr(opaque->begin,opaque->end-opaque->begin),"d4:keep2:"+std::string("\0\xff",2)+"e");QCOMPARE(d->source->find("opaque")->bytes,std::string_view("dead"));}
  else if(historyMode==1){QCOMPARE(test::read(f.profile+"/dlhistorya.config"),activeBefore);QCOMPARE(test::read(f.profile+"/dlhistoryd.config"),QByteArray("d6:opaque4:deade"));}
  else{QVERIFY(!finished(results)->failure.isEmpty());QCOMPARE(test::read(f.profile+"/dlhistorya.config"),QByteArray("not a history dictionary"));QCOMPARE(test::read(f.profile+"/dlhistoryd.config"),QByteArray("d6:opaque4:deade"));}
  const auto retiredTags = core::editSavedDownloadTags(tagsBefore.toStdString(), core::SavedTagRetireSubject{*f.hash});
  QVERIFY(retiredTags && retiredTags->changed);
  QCOMPARE(test::read(f.profile+"/tag.config"), QByteArray::fromStdString(retiredTags->value.source->originalBytes()));
  QCOMPARE(test::read(f.profile+"/tag.config.bak"), tagsBefore);
  const auto deadBefore=test::read(f.profile+"/dlhistoryd.config");QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed[0][1].toBool()&&closed[0][2].toBool());QVERIFY(bridge.openNormal(f.native()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(rows)&&latest(rows)->items.empty(),15000);QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),retiredPayload);QCOMPARE(test::read(f.profile+"/dlhistoryd.config"),deadBefore);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),2,15000);QVERIFY(storage::ProfileLease::acquire(f.native()));
 }

 void trackerRefusalUsesTheSavedPublicRoute_data(){
  QTest::addColumn<bool>("explicitPublic");
  QTest::addColumn<bool>("deleteData");
  QTest::addColumn<bool>("consent");
  QTest::addColumn<bool>("recycle");
  QTest::addColumn<bool>("revoke");
  QTest::newRow("two-explicit-public-torrents-keep-payloads")<<true<<false<<false<<true<<false;
  QTest::newRow("implicit-route-keeps-torrent")<<false<<true<<true<<false<<false;
  QTest::newRow("imported-setting-keeps-files-and-torrents")<<true<<true<<false<<false<<false;
  QTest::newRow("native-opt-in-recycles")<<true<<true<<true<<true<<false;
  QTest::newRow("native-opt-in-deletes")<<true<<true<<true<<false<<false;
  QTest::newRow("revoked-consent-discards-queued-refusals")<<true<<true<<true<<false<<true;
 }
 void trackerRefusalUsesTheSavedPublicRoute() {
  QFETCH(bool,explicitPublic);
  QFETCH(bool,deleteData);
  QFETCH(bool,consent);
  QFETCH(bool,recycle);
  QFETCH(bool,revoke);
  test::OwnedEngineFixture f(false);
  const auto data=f.root.path()+QStringLiteral("/tracker-trash-test");
  QVERIFY(QDir().mkpath(data));
  const auto previous=qgetenv("XDG_DATA_HOME");
  const auto restore=qScopeGuard([&]{
    if(previous.isNull()){qunsetenv("XDG_DATA_HOME");}else{qputenv("XDG_DATA_HOME",previous);}
  });
  QVERIFY(qputenv("XDG_DATA_HOME",data.toUtf8()));
  QTcpServer tracker;
  QVERIFY(tracker.listen(QHostAddress::LocalHost,0));
  int refusals=0;
  std::set<QByteArray> announced;
  connect(&tracker,&QTcpServer::newConnection,&tracker,[&]{
    while(auto* socket=tracker.nextPendingConnection()){
      auto request=std::make_shared<QByteArray>();
      connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
      connect(socket,&QTcpSocket::readyRead,socket,[&,socket,request]{
        *request+=socket->readAll();
        if(!request->contains("\r\n\r\n")){return;}
        const QByteArray reason="Torrent is NOT AUTHORISED on this tracker";
        const auto body="d14:failure reason"+QByteArray::number(reason.size())+':'+reason+'e';
        if(request->startsWith("GET /announce?")){
          ++refusals;
          const auto begin=request->indexOf("info_hash=");
          const auto end=request->indexOf('&',begin);
          if(begin>=0&&end>begin){announced.insert(request->mid(begin,end-begin));}
        }
        socket->write("HTTP/1.1 200 OK\r\nContent-Length: "+QByteArray::number(body.size())
            +"\r\nConnection: close\r\n\r\n"+body);
        socket->disconnectFromHost();
      });
    }
  });

  const auto payload=f.payload+'/'+f.files.front().relative;
  test::write(payload,f.files.front().expected);
  edit(f,{{"state","i70e"},{"forceStart","i0e"}});
  auto state=parse(test::read(f.stateFile));
  const auto url=QStringLiteral("http://127.0.0.1:%1/announce").arg(tracker.serverPort()).toStdString();
  QVERIFY(state.replaceValue("announce",std::to_string(url.size())+':'+url));
  if(!explicitPublic){
    auto attributes=parse(QByteArray::fromStdString(encoded(*state.find("attributes"))));
    QVERIFY(attributes.eraseValue("networks").value_or(false));
    QVERIFY(state.replaceValue("attributes",attributes.serialize()));
  }
  test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  f.requestSavedRecheck();
  std::unique_ptr<test::OwnedEngineFixture> second;
  QString secondState,secondPayload;
  if(explicitPublic){
    second=std::make_unique<test::OwnedEngineFixture>(false,false,QByteArray(131072,'f'));
    secondState=f.profile+"/active/"+QString::fromStdString(second->hash->hex())+".dat";
    secondPayload=second->payload+'/'+second->files.front().relative;
    test::write(secondPayload,second->files.front().expected);
    auto metadata=parse(test::read(second->stateFile));
    QVERIFY(metadata.replaceValue("announce",std::to_string(url.size())+':'+url));
    test::write(second->stateFile,QByteArray::fromStdString(metadata.serialize()));
    second->requestSavedRecheck();
    test::write(secondState,test::read(second->stateFile));
    const auto secondTorrent=secondState.toStdString();
    edit(*second,{{"state","i70e"},{"forceStart","i0e"},{"position","i2e"},
        {"torrent",std::to_string(secondTorrent.size())+':'+secondTorrent}});
    const auto otherInventory=parse(test::read(second->profile+"/downloads.config"));
    auto combined=parse(test::read(f.profile+"/downloads.config"));
    const auto combinedRows="l"+encoded(combined.find("downloads")->children.front())
        +encoded(otherInventory.find("downloads")->children.front())+'e';
    QVERIFY(combined.replaceValue("downloads",combinedRows));
    test::write(f.profile+"/downloads.config",QByteArray::fromStdString(combined.serialize()));
  }
  libtorrent::entry settings(libtorrent::entry::dictionary_type{});
  settings["Bind IP"]="127.0.0.1";
  settings["Enforce Bind IP"]=1;
  for(const auto* name:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Server Enable UDP",
      "IPV6 Enable Support","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange",
      "Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable",
      "Plugin.UPnP.natpmp.enable"}){settings[name]=0;}
  settings["Peer Source Selection Default.Tracker"]=1;
  settings["Tracker Client Enable TCP"]=1;
  settings["Plugin..download.removerules.unauthorised"]=1;
  if(deleteData){settings["Plugin..download.removerules.unauthorised.data"]=1;}
  if(consent){settings["BiglyBTC.tracker.removal.allow.data"]=1;}
  if(!recycle){settings["Move Deleted Data To Recycle Bin"]=0;}
  test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(test::encoded(settings)));

  app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy rechecked(&bridge,&app::SessionBridge::recheckReady);
  QSignalSpy messages(&bridge,&app::SessionBridge::messageReady);
  QElapsedTimer elapsed;
  elapsed.start();
  QVERIFY(bridge.openNormal(f.native()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&item(rows,*f.hash),15000);
  const auto selected=target(rows,*f.hash);
  ui::DownloadTargets checking{selected};
  if(second){QVERIFY(item(rows,*second->hash));checking.push_back(target(rows,*second->hash));}
  const ui::RecheckKey checkKey{sessions.last()[0].toULongLong(),1,selected.generation};
  QVERIFY(bridge.forceRecheck({checkKey,checking,std::make_shared<std::stop_source>()}));
  const auto lastRecheck=[&]{return rechecked.empty()?ui::RecheckPresentation{}
      :qvariant_cast<ui::RecheckPresentation>(rechecked.last()[0]);};
  QTRY_VERIFY_WITH_TIMEOUT(lastRecheck()&&lastRecheck()->terminal,15000);
  QVERIFY2(lastRecheck()->pieceMapSaved,qPrintable(lastRecheck()->message));
  // The terminal progress event precedes the final snapshot. Earlier
  // snapshots can also have a newer revision than the initial selection.
  // The bridge posts the terminal message immediately after the final rows.
  QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(messages,[&](const auto& args){
    return args.front().toString()==lastRecheck()->message;
  }),5000);
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(rows)->revision > selected.generation &&
      item(rows,*f.hash) && item(rows,*f.hash)->canRecheck &&
      (!second || (item(rows,*second->hash) && item(rows,*second->hash)->canRecheck)),5000);
  QVERIFY(refusals==0&&item(rows,*f.hash)&&QFile::exists(f.stateFile));
  ui::DownloadTargets starting{target(rows,*f.hash)};
  if(second){starting.push_back(target(rows,*second->hash));}
  QVERIFY(bridge.downloadAction(starting,core::DownloadAction::ForceStart));
  QTRY_COMPARE_WITH_TIMEOUT(announced.size(),starting.size(),20000);
  QVERIFY(elapsed.elapsed()<60000&&item(rows,*f.hash));
  if(revoke){
    tracker.close();
    QTest::qWait(1500);
    QSignalSpy reads(&bridge,&app::SessionBridge::optionsReady),writes(&bridge,&app::SessionBridge::optionsSaved);
    const auto session=sessions.last()[0].toULongLong();
    QTRY_VERIFY(!bridge.busy());
    QVERIFY(bridge.loadOptions({session,1}));
    QTRY_VERIFY(!reads.empty()&&!bridge.busy());
    auto version=qvariant_cast<ui::OptionsPresentation>(reads.last()[0])->revision;
    quint64 requestId=1;
    for(bool allow:{false,true}){
      QVERIFY(bridge.saveOptions({session,++requestId,version,{{core::SettingId::AllowAutomaticTrackerDeletion,allow}}}));
      QTRY_VERIFY(!writes.empty()&&!bridge.busy());
      const auto saved=qvariant_cast<ui::OptionsSavePresentation>(writes.takeLast()[0]);
      QVERIFY2(saved&&saved->saved&&saved->snapshot,"Save deletion consent");
      version=saved->snapshot->revision;
    }
    QVERIFY(elapsed.elapsed()<60000);
  }
  const bool remove=explicitPublic&&(!deleteData||consent)&&!revoke;
  if(remove){
    QTRY_VERIFY_WITH_TIMEOUT(!item(rows,*f.hash)&&!QFile::exists(f.stateFile)
        &&!item(rows,*second->hash)&&!QFile::exists(secondState),65000);
    QVERIFY(elapsed.elapsed()>=60000);
    QVERIFY(inventory(f).downloads.empty());
  }else{
    QTRY_VERIFY_WITH_TIMEOUT(elapsed.elapsed()>=64000,65000);
    QVERIFY(item(rows,*f.hash)&&QFile::exists(f.stateFile));
    if(second){QVERIFY(item(rows,*second->hash)&&QFile::exists(secondState));}
    QCOMPARE(inventory(f).downloads.size(),starting.size());
  }
  const QDir trash(data+QStringLiteral("/Trash/files"));
  if(remove&&deleteData){
    QVERIFY(!QFile::exists(payload)&&!QFile::exists(secondPayload));
    if(recycle){
      const auto files=trash.entryList(QDir::Files);
      QCOMPARE(files.size(),2);
      QList<QByteArray> contents;
      for(const auto& file:files){contents.append(test::read(trash.filePath(file)));}
      QVERIFY(contents.contains(f.files.front().expected));
      QVERIFY(contents.contains(second->files.front().expected));
    }else{QVERIFY(!trash.exists());}
  }else{
    QVERIFY(!trash.exists());
    QCOMPARE(test::read(payload),f.files.front().expected);
    sameInode(payload,f.files.front().before);
    if(second){
      QCOMPARE(test::read(secondPayload),second->files.front().expected);
      sameInode(secondPayload,second->files.front().before);
    }
  }
  QVERIFY(!QFile::exists(f.profile+"/BiglyBTC.file-operation"));
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);
 }

 void confirmedKeepDataRemovalPublishesDeletingAndPreservesPreStopHistory() {
  test::OwnedEngineFixture f(false);
  edit(f,{{"state","i70e"}});
  auto state = parse(test::read(f.stateFile));
  auto attrs = core::Document::parse(encoded(*state.find("attributes")),storage::compatibleConfigLimits());
  QVERIFY(attrs);
  QVERIFY(attrs->replaceValue("stats.download.added.time","i42000e"));
  QVERIFY(attrs->replaceValue("parameters","d25:stats.download.added.timei51000ee"));
  QVERIFY(state.replaceValue("attributes",attrs->serialize()));
  test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  {
   auto lease = storage::ProfileLease::acquire(f.native());
   QVERIFY(lease);
   const auto settings = storage::ConfigFile::createMissing(*lease,"biglybt.config",
       "d6:locale5:en_GB17:tagmanager.enablei1e24:Download History Enabledi1ee");
   QVERIFY(settings);
  }
  libtorrent::entry tags(libtorrent::entry::dictionary_type{});
  auto& rule = tags["3"]["1"];
  rule["n"] = "Generated Deleting rule";
  rule["o"] = libtorrent::entry::list_type{};
  rule["c"]["pp.constraint"] = libtorrent::entry::list_type{
      libtorrent::entry("hasTag(\"Deleting\")&&hasTagAge(\"Deleting\")==0&&countTag(\"Deleting\")==1"),
      libtorrent::entry("am=0;")};
  tags["3"]["2"]["n"] = "Historic membership";
  tags["3"]["2"]["o"] = libtorrent::entry::list_type{libtorrent::entry(savedMember(*f.hash))};
  const auto tagPath = f.profile+"/tag.config";
  const auto originalTags = QByteArray::fromStdString(test::encoded(tags));
  test::write(tagPath,originalTags);
  const auto hash = f.hash->bytes();
  const std::string rawHash(reinterpret_cast<const char*>(hash.data()),hash.size());
  core::DownloadHistoryNewRecord old;
  old.uid = core::originalDownloadHistoryUid(rawHash,42000);
  old.hash = rawHash;
  old.name = "Generated stopped download";
  old.saveLocation = (f.payload+'/'+f.files.front().relative).toStdString();
  old.size = test::OwnedEngineFixture::PayloadBytes;
  old.addTime = 51000;
  old.tags = {"Previous fallback"};
  const auto history = core::editSavedDownloadHistory("de",core::DownloadHistoryAppend{old});
  QVERIFY(history);
  test::write(f.profile+"/dlhistorya.config",QByteArray::fromStdString(history->value.source->originalBytes()));
  const auto payload = f.payload+'/'+f.files.front().relative;
  const auto originalPayload = test::read(payload);
  app::SessionBridge bridge;
  QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady), sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady);
  QSignalSpy plans(&bridge,&app::SessionBridge::fileOperationPrepared), results(&bridge,&app::SessionBridge::fileOperationFinished);
  QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(f.native()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !sessions.empty() && item(rows,*f.hash),15000);
  QVERIFY(bridge.prepareFileOperation(request(rows,sessions[0][0].toULongLong(),93001,*f.hash,ui::FileOperation::RemoveKeepData)));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && prepared(plans),10000);
  QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));
  QCOMPARE(test::read(tagPath),originalTags);
  auto rejected = std::make_shared<ui::FileOperationPlanPacket>(*prepared(plans));
  rejected->approvalScopeDigest += 'x';
  QVERIFY(bridge.executeFileOperation({rejected,false,false}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && results.count() == 1,10000);
  QVERIFY(finished(results) && !finished(results)->completed);
  QCOMPARE(test::read(tagPath),originalTags);
  QVERIFY(QFileInfo::exists(f.stateFile));
  QVERIFY(bridge.prepareFileOperation(request(rows,sessions[0][0].toULongLong(),93002,*f.hash,ui::FileOperation::RemoveKeepData)));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && plans.count() == 2,10000);
  QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && results.count() == 2,15000);
  QVERIFY2(finished(results)->completed && finished(results)->failure.isEmpty(),qPrintable(finished(results)->failure));
  const auto interim = core::readSavedDownloadTags(test::read(tagPath+".bak").toStdString());
  const auto after = core::readSavedDownloadTags(test::read(tagPath).toStdString());
  QVERIFY(interim && after && interim->tags.size() == 2 && after->tags.size() == 2);
  const std::vector<core::TorrentHash> subject{*f.hash};
  QVERIFY(interim->tags[0].uniqueHashes == subject && interim->tags[1].uniqueHashes == subject);
  QVERIFY(after->tags[0].uniqueHashes.empty() && after->tags[1].uniqueHashes.empty());
  const auto dead = core::readSavedDownloadHistory(test::read(f.profile+"/dlhistoryd.config").toStdString());
  const std::vector<std::string> preStop{"Historic membership"};
  QVERIFY(dead && dead->records.size() == 1 && dead->records[0].tags == preStop);
  QVERIFY(!QFileInfo::exists(f.stateFile) && inventory(f).downloads.empty());
  QCOMPARE(test::read(payload),originalPayload);
  sameInode(payload,f.files.front().before);
  QVERIFY(bridge.closeSession());
  QTRY_VERIFY_WITH_TIMEOUT(closed.count() == 1,15000);
  QVERIFY(closed[0][1].toBool() && closed[0][2].toBool());
  QVERIFY(storage::ProfileLease::acquire(f.native()));
 }

 void actualRemovalTagCapturePreservesPreviousTagsWhenUnavailable_data(){
  QTest::addColumn<int>("scenario");QTest::newRow("disabled-startup-mode-not-current-toggle")<<0;QTest::newRow("empty-list-preserves-old")<<1;QTest::newRow("localized-name-unavailable")<<2;QTest::newRow("unicode-reference-properties-unavailable")<<3;QTest::newRow("case-equal-order-ambiguous")<<4;QTest::newRow("saving-candidate-read-only")<<5;QTest::newRow("externally-stale-actual-store")<<6;QTest::newRow("malformed-whole-namespace")<<7;QTest::newRow("more-than-history-bound-never-truncates")<<8;QTest::newRow("original-invalid-property-skips-member")<<9;QTest::newRow("aliased-canonical-group-lookup-unavailable")<<10;QTest::newRow("malformed-utf8-name-preserved")<<11;QTest::newRow("group-reference-properties-unavailable")<<12;QTest::newRow("unicode-case-equal-order-ambiguous")<<13;
 }
 void actualRemovalTagCapturePreservesPreviousTagsWhenUnavailable(){
  QFETCH(int,scenario);test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});auto state=parse(test::read(f.stateFile));auto attrs=core::Document::parse(encoded(*state.find("attributes")),storage::compatibleConfigLimits());QVERIFY(attrs);QVERIFY(attrs->replaceValue("stats.download.added.time","i42000e"));QVERIFY(attrs->replaceValue("parameters","d25:stats.download.added.timei51000ee"));QVERIFY(state.replaceValue("attributes",attrs->serialize()));test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  libtorrent::entry settings(libtorrent::entry::dictionary_type{});settings["Bind IP"]="127.0.0.1";settings["Enforce Bind IP"]=1;for(const auto* key:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Server Enable UDP","Peer Source Selection Default.Tracker","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){settings[key]=0;}if(scenario==0){settings["tagmanager.enable"]=0;}test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(test::encoded(settings)));
  if(scenario!=1){libtorrent::entry tags(libtorrent::entry::dictionary_type{});const auto member=savedMember(*f.hash);const auto add=[&](std::string id,std::string name){tags["3"][id]["n"]=std::move(name);tags["3"][id]["o"]=libtorrent::entry::list_type{libtorrent::entry(member)};};add("1",scenario==2?"tag.completed":scenario==3?std::string("\xea\x9f\x8b"):scenario==11?std::string("\xc0\xaf"):scenario==13?"ТЕГ":"A");if(scenario==4){add("2","a");}if(scenario==12){tags["3"]["1"]["c"]["gr"]=std::string("\xea\x9f\x8b");}if(scenario==13){add("2","тег");}if(scenario==7){tags["3"]["2"]["n"]="unrelated malformed";tags["3"]["2"]["o"]=1;}if(scenario==8){for(int n=2;n<=257;++n){add(std::to_string(n),"Tag"+std::to_string(n));}}if(scenario==9){tags["3"]["1"]["p"]=libtorrent::entry::list_type{libtorrent::entry(1)};}if(scenario==10){tags["3"].dict().erase("1");add("01","A");tags["3"]["01"]["c"]["gr"]="not-original-canonical-group";}test::write(f.profile+"/tag.config",QByteArray::fromStdString(test::encoded(tags)));if(scenario==5){test::write(f.profile+"/tag.config.saving","preserved uncertainty");}}
  const auto hash=f.hash->bytes();const std::string raw(reinterpret_cast<const char*>(hash.data()),hash.size());core::DownloadHistoryNewRecord old;old.uid=core::originalDownloadHistoryUid(raw,42000);old.hash=raw;old.name="Old active";old.saveLocation=(f.payload+'/'+f.files[0].relative).toStdString();old.size=test::OwnedEngineFixture::PayloadBytes;old.addTime=51000;old.tags={"prior-tag"};const auto active=core::editSavedDownloadHistory("de",core::DownloadHistoryAppend{old});QVERIFY(active);test::write(f.profile+"/dlhistorya.config",QByteArray::fromStdString(active->value.source->originalBytes()));
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed),tagReads(&bridge,&app::SessionBridge::manualTagCommandFinished);
  QVERIFY(bridge.openNormal(f.native()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&item(rows,*f.hash),15000);
  if(scenario==0){settings["tagmanager.enable"]=1;test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(test::encoded(settings)));}
  if(scenario==6){ui::ManualTagCommand read;read.session=sessions[0][0].toULongLong();read.request=91001;read.kind=ui::ManualTagCommandKind::Reload;QVERIFY(bridge.manualTagCommand(read));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!tagReads.empty(),10000);auto changed=parse(test::read(f.profile+"/tag.config"));QVERIFY(changed.replaceValue("opaque.external","i1e"));test::write(f.profile+"/tag.config",QByteArray::fromStdString(changed.serialize()));}
  const auto tagBefore=QFileInfo::exists(f.profile+"/tag.config")?test::read(f.profile+"/tag.config"):QByteArray{};
  QVERIFY(bridge.prepareFileOperation(request(rows,sessions[0][0].toULongLong(),92001,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));
  const auto dead=core::readSavedDownloadHistory(test::read(f.profile+"/dlhistoryd.config").toStdString());QVERIFY(dead);QCOMPARE(dead->records.size(),std::size_t{1});QVERIFY(dead->records[0].tags==old.tags);QVERIFY(!QFileInfo::exists(f.stateFile));QVERIFY(inventory(f).downloads.empty());if(scenario>=2){QVERIFY(!finished(results)->failure.isEmpty());}else{QVERIFY2(finished(results)->failure.isEmpty(),qPrintable(finished(results)->failure));}
  if (scenario == 1) {
    QVERIFY(!QFileInfo::exists(f.profile+"/tag.config"));
  } else {
    const bool retires = scenario == 2 || scenario == 3 || scenario == 4 || scenario == 7
        || scenario == 8 || scenario == 11 || scenario == 12 || scenario == 13;
    if (retires) {
      const auto retiredTags = core::editSavedDownloadTags(tagBefore.toStdString(), core::SavedTagRetireSubject{*f.hash});
      QVERIFY(retiredTags && retiredTags->changed);
      QCOMPARE(test::read(f.profile+"/tag.config"), QByteArray::fromStdString(retiredTags->value.source->originalBytes()));
    } else {
      QCOMPARE(test::read(f.profile+"/tag.config"), tagBefore);
    }
  }
  if (scenario == 5) {
    QCOMPARE(test::read(f.profile+"/tag.config.saving"), QByteArray("preserved uncertainty"));
  }
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed[0][1].toBool()&&closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));
 }
 void actualFull32RemovalUsesPreparedSelectedOriginalTaggable_data(){
  QTest::addColumn<int>("scenario");QTest::newRow("pure-v2-selected20-full32-v")<<0;QTest::newRow("hybrid-default-v1-is-not-v2-prefix")<<1;QTest::newRow("hybrid-selected-v2-keeps-v1-history-h")<<2;QTest::newRow("full32-unavailable-tag-retains-prior-after-move")<<3;QTest::newRow("selected20-alias-cannot-borrow-history-identity")<<4;QTest::newRow("selected20-state-standalone-withholds-retirement")<<5;
 }
 void actualFull32RemovalUsesPreparedSelectedOriginalTaggable(){
  QFETCH(int,scenario);const auto& proof=test::Full32TagFixtures[scenario<3?scenario:0];test::OwnedEngineFixture f(false);
  const auto decode=[](std::string_view hex){return QByteArray::fromHex(QByteArray(hex.data(),static_cast<int>(hex.size())));};const auto full=decode(proof.fullV2),selected=decode(proof.selected),v1=decode(proof.fullV1);
  const auto runtime=core::TorrentHash::parse(std::string_view(full.constData(),static_cast<std::size_t>(full.size()))),original=core::TorrentHash::parse(std::string_view(selected.constData(),static_cast<std::size_t>(selected.size())));QVERIFY(runtime&&original&&runtime->bytes().size()==32&&original->bytes().size()==20);
  auto state=parse(QByteArray(proof.metainfo.data(),static_cast<int>(proof.metainfo.size())));const auto prior=parse(test::read(f.stateFile));auto attrs=core::Document::parse(encoded(*prior.find("attributes")),storage::compatibleConfigLimits());QVERIFY(attrs);QVERIFY(attrs->replaceValue("stats.download.added.time","i42000e"));QVERIFY(attrs->replaceValue("parameters","d25:stats.download.added.timei51000ee"));QVERIFY(state.replaceValue("attributes",attrs->serialize()));
  QVERIFY(QFile::remove(f.stateFile));f.hash=*runtime;f.stateFile=f.profile+"/active/"+QString::fromStdString(runtime->hex())+".dat";test::write(f.stateFile,QByteArray::fromStdString(state.serialize()));
  QByteArray payload(4097,'\0');for(qsizetype n=0;n<payload.size();++n){payload[n]=static_cast<char>(n*17+3);}test::write(f.payload+'/'+f.files[0].relative,payload);f.files[0].expected=payload;
  auto inventoryDoc=parse(test::read(f.profile+"/downloads.config"));auto row=parse(QByteArray::fromStdString(encoded(inventoryDoc.find("downloads")->children[0])));QVERIFY(row.replaceValue("torrent_hash",std::to_string(full.size())+":"+full.toStdString()));QVERIFY(row.replaceValue("torrent",std::to_string(f.stateFile.toUtf8().size())+":"+f.stateFile.toUtf8().toStdString()));QVERIFY(row.replaceValue("state","i70e"));std::string rows="l"+row.serialize();
  if(scenario==4){auto alias=row;const auto aliasPath=f.profile+"/active/"+QString::fromStdString(original->hex())+".dat";test::write(aliasPath,QByteArray::fromStdString(state.serialize()));QVERIFY(alias.replaceValue("torrent_hash",std::to_string(selected.size())+":"+selected.toStdString()));QVERIFY(alias.replaceValue("torrent",std::to_string(aliasPath.toUtf8().size())+":"+aliasPath.toUtf8().toStdString()));rows+=alias.serialize();}rows+='e';QVERIFY(inventoryDoc.replaceValue("downloads",rows));test::write(f.profile+"/downloads.config",QByteArray::fromStdString(inventoryDoc.serialize()));
  libtorrent::entry settings(libtorrent::entry::dictionary_type{});settings["Bind IP"]="127.0.0.1";settings["Enforce Bind IP"]=1;for(const auto* key:{"TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Server Enable UDP","Peer Source Selection Default.Tracker","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable"}){settings[key]=0;}test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(test::encoded(settings)));
  libtorrent::entry tags(libtorrent::entry::dictionary_type{});tags["3"]["1"]["n"]=scenario==3?std::string("\xc0\xaf"):std::string("Original selected tag");tags["3"]["1"]["o"]=libtorrent::entry::list_type{libtorrent::entry(savedMember(*original))};tags["3"]["2"]["n"]="Wrong full32 runtime ID";tags["3"]["2"]["o"]=libtorrent::entry::list_type{libtorrent::entry(savedMember(*runtime))};const auto tagBytes=QByteArray::fromStdString(test::encoded(tags));test::write(f.profile+"/tag.config",tagBytes);
  if (scenario == 5) {
    const auto alias = f.profile+"/active/"+QString::fromStdString(original->hex())+".dat";
    test::write(alias,QByteArray::fromStdString(state.serialize()));
  }
  core::DownloadHistoryNewRecord old;old.uid=core::originalDownloadHistoryUid(selected.toStdString(),42000);old.hash=(v1.isEmpty()?selected:v1).toStdString();old.hashV2=full.toStdString();old.name="Old full32 active";old.saveLocation=(f.payload+'/'+f.files[0].relative).toStdString();old.size=4097;old.addTime=51000;old.tags={"prior-tag"};const auto active=core::editSavedDownloadHistory("de",core::DownloadHistoryAppend{old});QVERIFY(active);const auto activeBytes=QByteArray::fromStdString(active->value.source->originalBytes());test::write(f.profile+"/dlhistorya.config",activeBytes);
  app::SessionBridge bridge;QSignalSpy views(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(f.native()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&item(views,*runtime),15000);QVERIFY(bridge.prepareFileOperation(request(views,sessions[0][0].toULongLong(),93001,*runtime,ui::FileOperation::RemoveKeepData)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));
  QVERIFY(!QFileInfo::exists(f.stateFile));
  QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payload);
  const auto tagAfter = test::read(f.profile+"/tag.config");
  if (scenario == 4 || scenario == 5) {
    QCOMPARE(tagAfter,tagBytes);
  } else {
    const auto expected = core::editSavedDownloadTags(tagBytes.toStdString(),core::SavedTagRetireSubject{*original});
    QVERIFY(expected && expected->changed);
    QCOMPARE(tagAfter,QByteArray::fromStdString(expected->value.source->originalBytes()));
    const std::vector<core::TorrentHash> nativeOnly{*runtime};
    QVERIFY(expected->value.tags[0].uniqueHashes.empty() && expected->value.tags[1].uniqueHashes == nativeOnly);
  }
  if(scenario==4){QCOMPARE(test::read(f.profile+"/dlhistorya.config"),activeBytes);QVERIFY(!QFileInfo::exists(f.profile+"/dlhistoryd.config"));QVERIFY(!finished(results)->failure.isEmpty());QCOMPARE(inventory(f).downloads.size(),std::size_t(1));}
  else{const auto dead=core::readSavedDownloadHistory(test::read(f.profile+"/dlhistoryd.config").toStdString());QVERIFY(dead&&dead->records.size()==1);const auto& moved=dead->records[0];QCOMPARE(moved.uid,old.uid);QVERIFY(moved.hash==old.hash&&moved.hashV2==old.hashV2);QVERIFY(moved.tags==(scenario==3?old.tags:std::vector<std::string>{"Original selected tag"}));QCOMPARE(!finished(results)->failure.isEmpty(),scenario==3||scenario==5);QVERIFY(inventory(f).downloads.empty());}
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed[0][1].toBool()&&closed[0][2].toBool());QVERIFY(storage::ProfileLease::acquire(f.native()));
 }

 void initTestCase() {
  QCOMPARE(QGuiApplication::platformName(),QStringLiteral("offscreen"));QApplication::setQuitOnLastWindowClosed(false);
  auto owner=engine::PersistentSession::create({801,802,803});QVERIFY2(owner.has_value(),"File-operation real-owner cohort requires approved source runtime; no skip");
  const auto close=(*owner)->close(std::chrono::steady_clock::now()+std::chrono::seconds{5});QVERIFY(close.sessionJoined);
 }
 void liveReadOnlyPreviewAndDefensiveDialogCopyThenRemoveKeep() {
  test::OwnedEngineFixture f(false,true);edit(f,{{"state","i70e"},{"maxdl","i8192e"}});QTRY_VERIFY_WITH_TIMEOUT(f.ready(),30000);
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),traffic(&bridge,&app::SessionBridge::progressReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),f.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),30000);
  QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);QTRY_VERIFY_WITH_TIMEOUT(completed(traffic,*f.hash)>0,30000);
  const auto beforeInventory=test::read(f.profile+"/downloads.config"),beforeState=test::read(f.stateFile);const auto beforeProgress=completed(traffic,*f.hash);
  struct stat inventoryStamp{},stateStamp{};QCOMPARE(::lstat((f.profile+"/downloads.config").toStdString().c_str(),&inventoryStamp),0);QCOMPARE(::lstat(f.stateFile.toStdString().c_str(),&stateStamp),0);
  ui::FileOperationDialog dialog;connect(&bridge,&app::SessionBridge::busyChanged,&dialog,&ui::FileOperationDialog::setBusy);connect(&bridge,&app::SessionBridge::fileOperationPrepared,&dialog,&ui::FileOperationDialog::setPlan);connect(&bridge,&app::SessionBridge::fileOperationFinished,&dialog,&ui::FileOperationDialog::setResult);
  connect(&dialog,&ui::FileOperationDialog::planRequested,&bridge,[&](ui::FileOperationRequest value){QVERIFY(bridge.prepareFileOperation(value));});connect(&dialog,&ui::FileOperationDialog::executeRequested,&bridge,[&](ui::FileOperationSubmission value){QVERIFY(bridge.executeFileOperation(std::move(value)));});
  const auto selected=target(rows,*f.hash);QVERIFY(dialog.beginOperation(sessions[0][0].toULongLong(),selected.generation,selected,ui::FileOperation::RemoveKeepData));dialog.show();
  QVERIFY(dialog.findChild<QPushButton*>("file-operation-cancel")->isDefault());QVERIFY(!dialog.findChild<QPushButton*>("file-operation-execute")->autoDefault());
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&dialog.plan()&&prepared(plans),10000);QVERIFY(prepared(plans)->failure.isEmpty());QVERIFY(dialog.plan()!=prepared(plans));
  QCOMPARE(prepared(plans)->presentFiles,quint64(1));QCOMPARE(prepared(plans)->missingFiles,quint64(0));QCOMPARE(prepared(plans)->totalBytes,quint64(test::OwnedEngineFixture::PayloadBytes));
  QCOMPARE(test::read(f.profile+"/downloads.config"),beforeInventory);QCOMPARE(test::read(f.stateFile),beforeState);
  sameInode(f.profile+"/downloads.config",inventoryStamp);sameInode(f.stateFile,stateStamp);
  QTRY_VERIFY_WITH_TIMEOUT(completed(traffic,*f.hash)>beforeProgress,15000);QVERIFY(item(rows,*f.hash));QVERIFY(item(rows,*f.hash)->state!=QStringLiteral("Stopped"));
  dialog.accept();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),15000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QVERIFY(!dialog.isVisible());
  QVERIFY(inventory(f).downloads.empty());for(const auto& file:f.files){sameInode(f.payload+'/'+file.relative,file.before);}QVERIFY(!QFileInfo::exists(f.stateFile));
  const auto retiredBytes=test::read(f.payload+'/'+f.files[0].relative);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(rows)&&latest(rows)->items.empty(),10000);QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),retiredBytes);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),2,10000);auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);
 }
 void pausedLiveMovePreservesCountersPauseAndRequiredRecheck() {
  test::OwnedEngineFixture f(true,true);edit(f,{{"state","i70e"},{"maxdl","i8192e"},{"downloaded","i1000e"},{"uploaded","i500e"}});QTRY_VERIFY_WITH_TIMEOUT(f.ready(),30000);
  const auto destination=f.root.path()+QStringLiteral("/relocated");QVERIFY(QDir().mkpath(destination));
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),traffic(&bridge,&app::SessionBridge::progressReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),f.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),30000);QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);QTRY_VERIFY_WITH_TIMEOUT(completed(traffic,*f.hash)>0,30000);
  QVERIFY(bridge.downloadAction({target(rows,*f.hash)},core::DownloadAction::Pause));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(rows,*f.hash)&&item(rows,*f.hash)->state==QStringLiteral("Paused"),10000);
  const auto value=request(rows,sessions[0][0].toULongLong(),50,*f.hash,ui::FileOperation::Relocate,destination);QVERIFY(bridge.prepareFileOperation(value));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY2(prepared(plans)->failure.isEmpty(),qPrintable(prepared(plans)->failure));
  QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),15000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));QVERIFY2(finished(results)->failure.isEmpty(),qPrintable(finished(results)->failure));
  QTRY_VERIFY_WITH_TIMEOUT(item(rows,*f.hash)&&item(rows,*f.hash)->state==QStringLiteral("Paused"),10000);
  auto saved=inventory(f);QCOMPARE(saved.downloads.size(),std::size_t(1));QCOMPARE(saved.downloads[0].saveDirectory,destination.toStdString());QVERIFY(saved.downloads[0].downloaded&&*saved.downloads[0].downloaded>1000);QVERIFY(saved.downloads[0].uploaded&&*saved.downloads[0].uploaded>=500);
  QCOMPARE(saved.paused.size(),std::size_t(1));QCOMPARE(saved.paused[0].hash,*f.hash);
  const auto state=parse(test::read(f.stateFile));const auto* resume=state.find("resume");QVERIFY(resume);const auto* data=resume->find("data");QVERIFY(data);const auto* valid=data->find("valid");QVERIFY(valid);QCOMPARE(valid->type,core::Node::Type::Integer);QCOMPARE(valid->integer,std::int64_t(0));
  const auto* pieces=data->find("resume data");QVERIFY(pieces);QCOMPARE(pieces->type,core::Node::Type::Bytes);QCOMPARE(pieces->bytes.size(),std::size_t(test::OwnedEngineFixture::PayloadBytes/16384));QVERIFY(std::ranges::all_of(pieces->bytes,[](char value){return value==2;}));
  for(const auto& file:f.files){QVERIFY(!QFileInfo::exists(f.payload+'/'+file.relative));sameInode(destination+'/'+file.relative,file.before);}
  QVERIFY(QDir(destination).entryList(QDir::Files|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);
 }
 void stoppedRelinkRetainsSourceAndDeleteRequiresNewConfirmedPlan() {
  test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});const auto destination=f.root.path()+QStringLiteral("/existing");QVERIFY(QDir().mkpath(destination));
  const auto oldPath=f.payload+'/'+f.files[0].relative,newPath=destination+'/'+f.files[0].relative;QVERIFY(QFile::copy(oldPath,newPath));const auto bytes=test::read(oldPath);
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);const auto session=sessions[0][0].toULongLong();
  QVERIFY(bridge.prepareFileOperation(request(rows,session,70,*f.hash,ui::FileOperation::Relink,destination)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);QVERIFY(prepared(plans)->failure.isEmpty());QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&finished(results),10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));
  QCOMPARE(test::read(oldPath),bytes);QCOMPARE(test::read(newPath),bytes);QCOMPARE(inventory(f).downloads[0].saveDirectory,destination.toStdString());
  QVERIFY(bridge.prepareFileOperation(request(rows,session,71,*f.hash,ui::FileOperation::RemoveDeleteData)));QTRY_COMPARE_WITH_TIMEOUT(plans.count(),2,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(prepared(plans)->failure.isEmpty());
  const auto inventoryBefore=test::read(f.profile+"/downloads.config");QVERIFY(bridge.executeFileOperation(copied(prepared(plans),false)));QTRY_COMPARE_WITH_TIMEOUT(results.count(),2,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(!finished(results)->completed);QCOMPARE(test::read(f.profile+"/downloads.config"),inventoryBefore);QCOMPARE(test::read(newPath),bytes);
  QVERIFY(bridge.prepareFileOperation(request(rows,session,72,*f.hash,ui::FileOperation::RemoveDeleteData)));QTRY_COMPARE_WITH_TIMEOUT(plans.count(),3,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(bridge.executeFileOperation(copied(prepared(plans),true)));QTRY_COMPARE_WITH_TIMEOUT(results.count(),3,10000);QTRY_VERIFY(!bridge.busy());QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));
  QVERIFY(!QFileInfo::exists(newPath));QCOMPARE(test::read(oldPath),bytes);QVERIFY(inventory(f).downloads.empty());QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);
 }
 void archivePreferenceFromHeldProfile_data(){QTest::addColumn<int>("preference");QTest::newRow("original-default")<<-1;QTest::newRow("saved-keep")<<0;QTest::newRow("saved-nonzero")<<2;}
 void archivePreferenceFromHeldProfile(){
  QFETCH(int,preference);test::OwnedEngineFixture f(false);const auto archive=f.root.path()+QStringLiteral("/saved.torrent");test::write(archive,test::read(f.stateFile));
  const auto nativePath=archive.toUtf8().toStdString();edit(f,{{"state","i70e"},{"torrent",std::to_string(nativePath.size())+':'+nativePath}});
  if(preference>=0){auto config=parse("de");test::require(config.replaceValue("def.deletetorrent","i"+std::to_string(preference)+'e').has_value(),"archive setting");test::require(config.replaceValue("opaque.options","li7e3:rawe").has_value(),"unknown setting");test::write(f.profile+"/biglybt.config",QByteArray::fromStdString(config.serialize()));}
  const auto payload=test::read(f.payload+'/'+f.files[0].relative),metadata=test::read(archive);
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);const auto session=sessions[0][0].toULongLong();
  QVERIFY(bridge.prepareFileOperation(request(rows,session,401,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);
  const auto plan=prepared(plans);QVERIFY2(plan->failure.isEmpty(),qPrintable(plan->failure));QVERIFY(!plan->deleteTorrentFile);QVERIFY(plan->archivePath.isEmpty());
  auto explicitArchive=request(rows,session,402,*f.hash,ui::FileOperation::RemoveKeepData);explicitArchive.deleteTorrentFile=true;
  QVERIFY(bridge.prepareFileOperation(explicitArchive));QTRY_COMPARE_WITH_TIMEOUT(plans.count(),2,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(prepared(plans)->deleteTorrentFile);
  QVERIFY(bridge.executeFileOperation({prepared(plans),false,false}));QTRY_COMPARE_WITH_TIMEOUT(results.count(),1,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(!finished(results)->completed);QCOMPARE(test::read(archive),metadata);QVERIFY(!inventory(f).downloads.empty());
  QVERIFY(bridge.prepareFileOperation(request(rows,session,403,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_COMPARE_WITH_TIMEOUT(plans.count(),3,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(!prepared(plans)->deleteTorrentFile);
  const auto previousResults=results.count();QVERIFY(bridge.executeFileOperation(copied(prepared(plans))));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&results.count()>previousResults,10000);QVERIFY2(finished(results)->completed,qPrintable(finished(results)->failure));
  QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payload);QVERIFY(QFileInfo::exists(archive));QCOMPARE(test::read(archive),metadata);
  if(preference<0){QVERIFY(!QFileInfo::exists(f.profile+"/biglybt.config"));}
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);
 }
 void changedDisplayedScopeAndStaleTargetRejectBeforeAnyMutation() {
  test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});const auto inventoryBefore=test::read(f.profile+"/downloads.config"),stateBefore=test::read(f.stateFile),payloadBefore=test::read(f.payload+'/'+f.files[0].relative);
  app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),plans(&bridge,&app::SessionBridge::fileOperationPrepared),results(&bridge,&app::SessionBridge::fileOperationFinished),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);const auto session=sessions[0][0].toULongLong();
  QVERIFY(bridge.prepareFileOperation(request(rows,session,80,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&prepared(plans),10000);
  auto tampered=std::make_shared<ui::FileOperationPlanPacket>(*prepared(plans));tampered->paths[0].source=QStringLiteral("/not-approved");QVERIFY(bridge.executeFileOperation({tampered,false}));QTRY_COMPARE_WITH_TIMEOUT(results.count(),1,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(!finished(results)->completed);
  QVERIFY(bridge.prepareFileOperation(request(rows,session,81,*f.hash,ui::FileOperation::RemoveKeepData)));QTRY_COMPARE_WITH_TIMEOUT(plans.count(),2,10000);QTRY_VERIFY(!bridge.busy());const auto stale=prepared(plans);const auto revision=latest(rows)->revision;
  QVERIFY(bridge.refresh());QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(rows)->revision>revision,10000);QVERIFY(bridge.executeFileOperation(copied(stale)));QTRY_COMPARE_WITH_TIMEOUT(results.count(),2,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(!finished(results)->completed);
  QCOMPARE(test::read(f.profile+"/downloads.config"),inventoryBefore);QCOMPARE(test::read(f.stateFile),stateBefore);QCOMPARE(test::read(f.payload+'/'+f.files[0].relative),payloadBefore);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);
 }
 void actualCreatorOnlyImportsWhenExplicitAndImportIsStopped_data(){QTest::addColumn<bool>("add");QTest::newRow("create-only")<<false;QTest::newRow("explicit-stopped-import")<<true;}
 void actualCreatorOnlyImportsWhenExplicitAndImportIsStopped() {
  QFETCH(bool,add);test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});app::SessionBridge bridge;QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady),sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),results(&bridge,&app::SessionBridge::torrentCreated),progress(&bridge,&app::SessionBridge::torrentCreationProgress),traffic(&bridge,&app::SessionBridge::progressReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!sessions.empty()&&latest(rows),10000);auto value=creation(f,sessions[0][0].toULongLong(),90,add);const auto source=test::read(value.options.source);
  auto wrong=value;wrong.session++;QVERIFY(!bridge.createTorrent(wrong));QVERIFY(!QFileInfo::exists(value.options.output));QVERIFY(bridge.createTorrent(value));wrong=value;wrong.request++;bridge.cancelTorrentCreation(wrong);
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&created(results),15000);const auto result=created(results);QVERIFY2(result->completed,qPrintable(result->failure));QVERIFY(result->outputPublished);QVERIFY(!result->cancelled);QVERIFY(result->failure.isEmpty());QCOMPARE(test::read(value.options.source),source);QVERIFY(!progress.empty());QCOMPARE(traffic.count(),0);
  const auto raw=test::read(value.options.output);libtorrent::error_code error;libtorrent::torrent_info torrent(libtorrent::span<const char>(raw.constData(),static_cast<std::size_t>(raw.size())),error,libtorrent::from_span);QVERIFY(!error);
  const auto hash=core::TorrentHash::parse(torrent.info_hashes().v1.to_string());QVERIFY(hash);QCOMPARE(result->hash,QString::fromStdString(hash->hex()));
  for(const auto& args:progress){const auto packet=qvariant_cast<ui::TorrentCreationProgressPresentation>(args[0]);QVERIFY(packet&&packet->session==value.session&&packet->request==value.request&&packet->revision==value.revision&&packet->sequence>0&&packet->completedBytes<=packet->totalBytes);}
  const auto saved=inventory(f);QCOMPARE(saved.downloads.size(),std::size_t(add?2:1));if(add){const auto found=std::ranges::find_if(saved.downloads,[&](const auto& row){return row.hash&&*row.hash==*hash;});QVERIFY(found!=saved.downloads.end());QCOMPARE(found->startup,core::StartupState::Stopped);QVERIFY(!found->forceStart);}
  const auto published=test::read(value.options.output);value.request++;QVERIFY(bridge.createTorrent(value));QTRY_COMPARE_WITH_TIMEOUT(results.count(),2,10000);QTRY_VERIFY(!bridge.busy());QVERIFY(!created(results)->completed);QCOMPARE(test::read(value.options.output),published);QCOMPARE(inventory(f).downloads.size(),saved.downloads.size());
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);value.request++;QVERIFY(!bridge.createTorrent(value));auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);
 }
 void actualWindowResultCanDeleteWindowWhileBridgeCompletes() {
  test::OwnedEngineFixture f(false);edit(f,{{"state","i70e"}});app::SessionBridge bridge;QPointer<ui::LibraryWindow> window=new ui::LibraryWindow;
  struct Cleanup {QPointer<ui::LibraryWindow> window;~Cleanup(){delete window.data();}} cleanup{window};
  connect(&bridge,&app::SessionBridge::snapshotReady,window,&ui::LibraryWindow::setPresentation);connect(&bridge,&app::SessionBridge::columnLayoutSessionReady,window,&ui::LibraryWindow::beginColumnLayoutSession);connect(&bridge,&app::SessionBridge::busyChanged,window,&ui::LibraryWindow::setBusy);
  connect(&bridge,&app::SessionBridge::torrentCreationProgress,window,&ui::LibraryWindow::setTorrentCreationProgress);connect(&bridge,&app::SessionBridge::torrentCreated,window,&ui::LibraryWindow::setTorrentCreationResult);
  connect(window,&ui::LibraryWindow::torrentCreateRequested,&bridge,[&](ui::TorrentCreationRequest value){if(!bridge.createTorrent(value)&&window){window->rejectTorrentCreationRequest(value);}});
  QSignalSpy results(&bridge,&app::SessionBridge::torrentCreated),closed(&bridge,&app::SessionBridge::sessionClosed);QVERIFY(bridge.open(f.native(),0));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);window->show();
  auto* action=window->findChild<QAction*>("classic-create-torrent");QVERIFY(action);QVERIFY(action->isEnabled());action->trigger();auto* dialog=window->findChild<ui::TorrentCreationDialog*>();QVERIFY(dialog);
  const auto source=f.root.path()+QStringLiteral("/window-source.bin");test::write(source,QByteArray(32768,'w'));dialog->findChild<QLineEdit*>("torrent-creation-source")->setText(source);dialog->findChild<QLineEdit*>("torrent-creation-output")->setText(f.root.path()+QStringLiteral("/window.torrent"));
  dialog->findChild<QPlainTextEdit*>("torrent-creation-trackers")->setPlainText(QStringLiteral("http://127.0.0.1:9/announce"));
  connect(dialog,&QDialog::finished,&bridge,[&](int){delete window.data();});dialog->accept();QTRY_VERIFY_WITH_TIMEOUT(window.isNull()&&!bridge.busy()&&created(results),15000);QVERIFY2(created(results)->completed,qPrintable(created(results)->failure));
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,10000);QVERIFY(closed[0][1].toBool());QVERIFY(closed[0][2].toBool());auto lease=storage::ProfileLease::acquire(f.native());QVERIFY(lease);
 }
};
QTEST_MAIN(FileOperationsBridgeTests)
#include "file_operations_bridge_tests.moc"
