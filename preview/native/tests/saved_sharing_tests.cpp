// SPDX-License-Identifier: GPL-2.0-or-later
#include "saved_sharing_service.hpp"
#include "embedded_tracker.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
using namespace biglybtc;namespace sh=sharing;namespace tr=tracker;
namespace {
constexpr std::uint64_t Session=781;
template<class T> QString failure(const std::expected<T,storage::Error>& value){return value?QStringLiteral("No storage error"):QString::fromStdString(value.error().message);}
thread_local int fault=-1;thread_local bool tripped=false;thread_local QString faultProfile;
void must(bool ok,const char* why){if(!ok){throw std::runtime_error(why);}}
QByteArray b(QByteArray value){return QByteArray::number(value.size())+':'+value;}
QByteArray dict(std::initializer_list<std::pair<QByteArray,QByteArray>> values){std::map<QByteArray,QByteArray> sorted(values.begin(),values.end());QByteArray result="d";for(const auto& [key,value]:sorted){result+=b(key)+value;}return result+'e';}
void write(const QString& path,const QByteArray& value){QFile file(path);must(file.open(QIODevice::WriteOnly|QIODevice::Truncate)&&file.write(value)==value.size()&&file.flush(),"Private sharing fixture write failed");}
QByteArray bytes(const QString& path){QFile file(path);return file.open(QIODevice::ReadOnly)?file.readAll():QByteArray{};}
core::Document parse(const QByteArray& value){auto result=core::Document::parse(value.toStdString());must(bool(result),"Private sharing fixture parse failed");return std::move(*result);}
struct Area {
 QTemporaryDir root;QString path,source;std::optional<storage::ProfileLease> lease;
 explicit Area(bool directory=false){must(root.isValid(),"No private sharing root");path=root.filePath("profile");must(QDir().mkpath(path),"No private sharing profile");write(path+"/biglybt.config",dict({{"future",b("global-unknown")}}));write(path+"/sharing.config",dict({{"resources","le"},{"future",dict({{"opaque",b("share-unknown")}})}}));source=root.filePath(directory?"bundle":"payload.bin");if(directory){must(QDir().mkpath(source+"/sub")&&QDir().mkpath(source+"/empty-child"),"No actual directory payload");write(source+"/sub/data.bin",QByteArray(32768,'q'));}else{write(source,QByteArray(32768,'q'));}auto actual=storage::ProfileLease::acquire(path.toStdString());must(bool(actual),"No real sharing lease");lease.emplace(std::move(*actual));}
};
std::unique_ptr<tr::EmbeddedTrackerService> openTracker(Area& a){auto value=tr::EmbeddedTrackerService::open(*a.lease,a.path.toStdString(),Session,tr::TrackerServiceMode::Normal);must(bool(value),"Actual tracker open failed");return std::move(*value);}
std::unique_ptr<sh::SavedSharingService> openSharing(Area& a,sh::SharingMode mode=sh::SharingMode::Normal){auto value=sh::SavedSharingService::open(*a.lease,a.path.toStdString(),Session,mode);must(bool(value),"Actual sharing open failed");return std::move(*value);}
tr::OwnedTrackerEndpoint endpoint(Area& a,tr::EmbeddedTrackerService& owner){must(bool(owner.configure(*a.lease,Session,{"127.0.0.1",0},{})),"Actual HTTP configuration failed");auto actual=owner.startListener(*a.lease,Session,{});must(bool(actual),"Actual owned tracker endpoint failed");return std::move(*actual);}
std::expected<sh::ShareMutationOutcome,storage::Error> create(Area& a,sh::SavedSharingService& owner,const tr::OwnedTrackerEndpoint& actual,const QString& source,bool directory=false){auto plan=owner.prepareCreatePersistent(*a.lease,Session,source.toStdString(),directory?core::SavedShareKind::Directory:core::SavedShareKind::File,actual);if(!plan){return std::unexpected(plan.error());}return owner.confirmCreate(*a.lease,Session,plan->key);}
bool failureAt(int fd){
 if(fault<0||tripped||faultProfile.isEmpty()){return false;}const auto owner=bytes(faultProfile+"/BiglyBTC.sharing-intent");auto doc=core::Document::parse(owner.toStdString());if(!doc){return false;}const auto* phase=doc->find("phase"),*operation=doc->find("op");if(!phase||!operation||(operation->bytes!="create"&&operation->bytes!="refresh"&&operation->bytes!="regenerate"&&operation->bytes!="add-child")){return false;}if(fault==5&&phase->integer==1){write(faultProfile+"/shares/.BiglyBTC-sharing-create/created.torrent","foreign staging bytes");tripped=true;return false;}if(phase->integer!=2){return false;}
 const auto* cache=doc->find("cache"),*after=doc->find("after");if(!cache||!after){return false;}const auto target=faultProfile+"/shares/"+QString::fromUtf8(cache->bytes.data(),static_cast<qsizetype>(cache->bytes.size()));const bool cachePresent=QFile::exists(target);struct stat held{},profile{};const auto name=faultProfile.toUtf8();const bool root=::fstat(fd,&held)==0&&::stat(name.constData(),&profile)==0&&held.st_dev==profile.st_dev&&held.st_ino==profile.st_ino;
 if(fault==0&&root&&!cachePresent&&!QFile::exists(faultProfile+"/BiglyBTC.sharing-intent.saving")){return true;}if(fault==1&&cachePresent&&bytes(faultProfile+"/sharing.config").toStdString()!=after->bytes){return true;}if(fault==2&&root&&QFile::exists(faultProfile+"/sharing.config.saving")){return true;}return fault==3&&root&&bytes(faultProfile+"/sharing.config").toStdString()==after->bytes;
}
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd){const int result=__real_fsync(fd);if(result==0){try{if(failureAt(fd)){tripped=true;errno=EIO;return -1;}}catch(...){tripped=true;errno=EIO;return -1;}}return result;}
class SavedSharingTests final:public QObject {
 Q_OBJECT
private slots:
 void scheduledRescanRegeneratesChangedShares_data(){
  QTest::addColumn<bool>("directory");
  QTest::addColumn<int>("cut");
  QTest::newRow("file") << false << -1;
  QTest::newRow("directory") << true << -1;
  QTest::newRow("recover-before-config") << false << 1;
  QTest::newRow("recover-after-config") << true << 3;
  QTest::newRow("foreign-previous-cache") << false << 4;
 }
 void scheduledRescanRegeneratesChangedShares(){
  using namespace std::chrono_literals;
  QFETCH(bool,directory);
  QFETCH(int,cut);
  Area area(directory);
  auto trackerOwner=openTracker(area);
  auto actualEndpoint=endpoint(area,*trackerOwner);
  auto owner=openSharing(area);
  const auto original=create(area,*owner,actualEndpoint,area.source,directory);
  QVERIFY2(original,qPrintable(failure(original)));
  QVERIFY(original->selected);
  const auto oldCache=area.path+"/shares/"+QString::fromStdString(original->selected->cacheFile);
  const auto persistent=owner->catalog(*area.lease,Session);
  QVERIFY(persistent);
  const auto before=owner->retainShare(*area.lease,Session,*original->selected,persistent->generation);
  QVERIFY(before);
  const auto oldHash=before->description().hash;
  const auto changedFile=directory?area.source+"/sub/data.bin":area.source;
  const auto changed=bytes(changedFile)+" extended";
  write(changedFile,changed);
  const auto now=std::chrono::steady_clock::now();
  const auto tick=[&](auto time){return owner->pollRescan(*area.lease,Session,actualEndpoint,time);};
  const auto disabled=tick(now);
  QVERIFY(disabled&&!*disabled);
  auto settings=storage::ConfigFile::load(*area.lease,"biglybt.config");
  QVERIFY(settings);
  QVERIFY(settings->document().replaceValue("Sharing Rescan Enable","i1e"));
  QVERIFY(settings->document().replaceValue("Sharing Rescan Period","i1e"));
  QVERIFY(settings->save(*area.lease));
  const auto armed=tick(now+2s);
  QVERIFY(armed&&!*armed);
  const auto stillPersistent=tick(now+3s);
  QVERIFY(stillPersistent&&!*stillPersistent);
  QVERIFY(QFile::exists(oldCache));
  auto saved=bytes(area.path+"/sharing.config");
  QCOMPARE(saved.count("10:persistent4:true"),1);
  saved.replace("10:persistent4:true","10:persistent5:false");
  write(area.path+"/sharing.config",saved);
  faultProfile=area.path;
  fault=cut==4?1:cut;
  tripped=false;
  const auto rescan=tick(now+4s);
  fault=-1;
  QVERIFY2(rescan,qPrintable(failure(rescan)));
  QVERIFY(*rescan);
  if (cut>=0) {
    QVERIFY(tripped);
    QCOMPARE((*rescan)->truth,sh::ShareMutationTruth::Uncertain);
    QVERIFY(QFile::exists(oldCache));
    if (cut==4) {
      write(oldCache,"replacement cache");
      QVERIFY(!owner->recover(*area.lease,Session));
      QCOMPARE(bytes(oldCache),QByteArray("replacement cache"));
      QCOMPARE(bytes(changedFile),changed);
      return;
    }
    const auto recovered=owner->recover(*area.lease,Session);
    QVERIFY2(recovered,qPrintable(failure(recovered)));
  } else {
    QCOMPARE((*rescan)->truth,sh::ShareMutationTruth::Committed);
  }
  QVERIFY(!QFile::exists(oldCache));
  const auto after=owner->catalog(*area.lease,Session);
  QVERIFY(after&&after->rows.size()==1&&!after->needsRecovery);
  QVERIFY(after->rows.front().selected.cacheFile!=original->selected->cacheFile);
  const auto retained=owner->retainShare(*area.lease,Session,after->rows.front().selected,after->generation);
  QVERIFY2(retained,qPrintable(failure(retained)));
  QVERIFY(retained->description().hash!=oldHash);
  QCOMPARE(retained->metadata().layout().bytes,static_cast<std::int64_t>(changed.size()));
  QCOMPARE(bytes(changedFile),changed);
  QVERIFY(owner->close());
  owner=openSharing(area);
  const auto pending=tick(now+5s);
  QVERIFY2(pending&&*pending&&(*pending)->selected,qPrintable(failure(pending)));
  QCOMPARE(*(*pending)->selected,after->rows.front().selected);
  auto wrong=*(*pending)->selected;
  wrong.cacheFile=original->selected->cacheFile;
  QVERIFY(!owner->acknowledgeRescanSeed(*area.lease,Session,wrong));
  QVERIFY(owner->acknowledgeRescanSeed(*area.lease,Session,*(*pending)->selected));
  const auto unchanged=tick(now+5s);
  QVERIFY(unchanged&&!*unchanged);
  QVERIFY(trackerOwner->close().leaseReleased);
 }
 void scheduledDirectoryContentsAddsChildren_data(){
  QTest::addColumn<bool>("recursive");
  QTest::addColumn<bool>("persistent");
  QTest::addColumn<bool>("interrupt");
  QTest::newRow("recursive-files") << true << false << false;
  QTest::newRow("flat-whole-child-directory") << false << true << false;
  QTest::newRow("recover-child-addition") << true << false << true;
 }
 void scheduledDirectoryContentsAddsChildren(){
  using namespace std::chrono_literals;
  QFETCH(bool,recursive);
  QFETCH(bool,persistent);
  QFETCH(bool,interrupt);
  Area area(true);
  QVERIFY(QDir().rmdir(area.source+"/empty-child"));
  write(area.source+"/direct.bin","direct payload");
  const auto outside=area.root.filePath("outside.bin");
  write(outside,"outside the saved share");
  QVERIFY(QFile::link(outside,area.source+"/outside-link.bin"));
  const auto root=dict({{"file",b(area.source.toUtf8())},{"props",dict({{"persistent",b(persistent?"true":"false")}})},
      {"recursive",recursive?"i1e":"i0e"},{"type","i3e"}});
  write(area.path+"/sharing.config",dict({{"resources","l"+root+'e'},{"untouched",b("saved field")}}));
  auto trackerOwner=openTracker(area);
  auto actualEndpoint=endpoint(area,*trackerOwner);
  auto owner=openSharing(area);
  auto settings=storage::ConfigFile::load(*area.lease,"biglybt.config");
  QVERIFY(settings&&settings->document().replaceValue("Sharing Rescan Enable","i1e")
      &&settings->document().replaceValue("Sharing Rescan Period","i1e")&&settings->save(*area.lease));
  const auto base=std::chrono::steady_clock::now();
  const auto tick=[&](auto time){return owner->pollRescan(*area.lease,Session,actualEndpoint,time);};
  const auto armed=tick(base);
  QVERIFY(armed&&!*armed);
  const auto scouted=tick(base+1s);
  QVERIFY2(scouted,qPrintable(failure(scouted)));
  QVERIFY(!*scouted);
  faultProfile=area.path;
  fault=interrupt?1:-1;
  tripped=false;
  const auto first=tick(base+1s+1ms);
  fault=-1;
  QVERIFY2(first,qPrintable(failure(first)));
  QVERIFY(*first);
  if (interrupt) {
    QVERIFY(tripped&&(*first)->truth==sh::ShareMutationTruth::Uncertain);
    const auto recovered=owner->recover(*area.lease,Session);
    QVERIFY2(recovered,qPrintable(failure(recovered)));
  } else {
    QCOMPARE((*first)->truth,sh::ShareMutationTruth::Committed);
  }
  const auto pending=tick(base+1s+2ms);
  QVERIFY2(pending&&*pending&&(*pending)->selected,qPrintable(failure(pending)));
  QVERIFY(owner->acknowledgeRescanSeed(*area.lease,Session,*(*pending)->selected));
  const auto second=tick(base+1s+2ms);
  QVERIFY2(second,qPrintable(failure(second)));
  QVERIFY(*second);
  QCOMPARE((*second)->truth,sh::ShareMutationTruth::Committed);
  QVERIFY((*second)->selected&&owner->acknowledgeRescanSeed(*area.lease,Session,*(*second)->selected));
  const auto catalog=owner->catalog(*area.lease,Session);
  QVERIFY(catalog&&catalog->rows.size()==3);
  const auto leaf=(area.source+"/direct.bin").toStdString();
  const auto nested=(area.source+(recursive?"/sub/data.bin":"/sub")).toStdString();
  const auto child=[&](const std::string& name){return std::ranges::find_if(catalog->rows,[&](const auto& row){return row.selected.file==name;});};
  const auto direct=child(leaf),subtree=child(nested);
  QVERIFY(direct!=catalog->rows.end()&&subtree!=catalog->rows.end());
  const auto& records=catalog->source->records;
  QCOMPARE(records[direct->selected.sourceIndex].kind,core::SavedShareKind::File);
  QCOMPARE(records[subtree->selected.sourceIndex].kind,recursive?core::SavedShareKind::File:core::SavedShareKind::Directory);
  QCOMPARE(records[direct->selected.sourceIndex].persistent,std::optional{persistent});
  QCOMPARE(records[subtree->selected.sourceIndex].persistent,std::optional{persistent});
  QVERIFY(owner->retainShare(*area.lease,Session,direct->selected,catalog->generation));
  QVERIFY(owner->retainShare(*area.lease,Session,subtree->selected,catalog->generation));
  QCOMPARE(bytes(outside),QByteArray("outside the saved share"));
  QCOMPARE(parse(bytes(area.path+"/sharing.config")).find("untouched")->bytes,std::string_view("saved field"));
  for (int turn=0;turn<4;++turn) {
    const auto repeated=tick(base+3s+turn*1ms);
    QVERIFY2(repeated,qPrintable(failure(repeated)));
    QVERIFY(!*repeated);
  }
  QVERIFY(trackerOwner->close().leaseReleased);
 }
 void actualFileAndDirectoryCreationRestoresAndCurrentSurvivesUnrelatedRows_data(){QTest::addColumn<bool>("directory");QTest::newRow("file")<<false;QTest::newRow("whole-directory-with-empty-child")<<true;}
 void actualFileAndDirectoryCreationRestoresAndCurrentSurvivesUnrelatedRows(){
  QFETCH(bool,directory);Area area(directory);const auto original=parse(bytes(area.path+"/sharing.config"));{auto preview=openSharing(area,sh::SharingMode::ReadOnlyPreview);auto catalog=preview->catalog(*area.lease,Session);QVERIFY2(catalog,qPrintable(failure(catalog)));QVERIFY(catalog->sourceKind==storage::RecoverySource::Primary&&catalog->rows.empty());QVERIFY(!QFile::exists(area.path+"/shares"));QVERIFY(preview->close());}
  auto trackerOwner=openTracker(area);auto actualEndpoint=endpoint(area,*trackerOwner);auto owner=openSharing(area);auto made=create(area,*owner,actualEndpoint,area.source,directory);QVERIFY2(made,qPrintable(QString::fromStdString(made?std::string{}:made.error().message)));QCOMPARE(made->truth,sh::ShareMutationTruth::Committed);QVERIFY(made->selected);auto catalog=owner->catalog(*area.lease,Session);QVERIFY(catalog&&catalog->rows.size()==1&&catalog->rows[0].available);const auto cachePath=area.path+"/shares/"+QString::fromStdString(catalog->rows[0].selected.cacheFile);QVERIFY(::chmod(cachePath.toUtf8().constData(),0664)==0);QVERIFY(::chmod(QFileInfo(cachePath).absolutePath().toUtf8().constData(),0775)==0);auto retained=owner->retainShare(*area.lease,Session,catalog->rows[0].selected,catalog->generation);QVERIFY(retained);QVERIFY(retained->current(*area.lease,Session));QCOMPARE(retained->metadata().layout().multifile,directory);QCOMPARE(retained->metadata().hash(),retained->description().hash);QCOMPARE(retained->description().intakeDestination,std::filesystem::path(area.source.toStdString()).parent_path());QCOMPARE(retained->metadata().layout().bytes,std::int64_t{32768});
  auto saved=parse(bytes(area.path+"/sharing.config"));QCOMPARE(saved.find("future")->children[1].bytes,original.find("future")->children[1].bytes);QVERIFY(sh::supportedShareCacheName(made->selected->cacheFile));QVERIFY(QFile::exists(area.path+"/shares/"+QString::fromStdString(made->selected->cacheFile)));QVERIFY(!QFile::exists(area.path+"/BiglyBTC.sharing-intent"));QVERIFY(!QFile::exists(area.path+"/shares/.BiglyBTC-sharing-create"));
  const auto second=area.root.filePath("second.bin");write(second,"another actual source");auto other=create(area,*owner,actualEndpoint,second);QVERIFY(other&&other->truth==sh::ShareMutationTruth::Committed);QVERIFY(retained->current(*area.lease,Session));auto unrelated=storage::ConfigFile::createMissing(*area.lease,"unrelated.config","de");QVERIFY(unrelated);QVERIFY(retained->current(*area.lease,Session));QVERIFY(owner->close());QVERIFY(!retained->current(*area.lease,Session));QVERIFY(::chmod((area.path+"/shares").toUtf8().constData(),0775)==0);
  owner=openSharing(area);auto restored=owner->catalog(*area.lease,Session);QVERIFY(restored&&restored->rows.size()==2);auto actual=owner->retainShare(*area.lease,Session,restored->rows[0].selected,restored->generation);QVERIFY(actual&&actual->current(*area.lease,Session));auto removed=owner->remove(*area.lease,Session,restored->rows[1].selected,restored->generation);QVERIFY(removed&&removed->truth==sh::ShareMutationTruth::Committed);QVERIFY(QFile::exists(second));QVERIFY(actual->current(*area.lease,Session));QVERIFY(owner->close());const auto closed=trackerOwner->close();QVERIFY(closed.listenerJoined&&closed.connectionsJoined&&closed.leaseReleased);area.lease.reset();QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void missingOrChangedPayloadCanBeRemovedWithoutLiveEndpoint_data(){QTest::addColumn<bool>("missing");QTest::newRow("missing-source")<<true;QTest::newRow("changed-source-and-tracker-policy")<<false;}
 void missingOrChangedPayloadCanBeRemovedWithoutLiveEndpoint(){
  QFETCH(bool,missing);Area area;auto trackerOwner=openTracker(area);auto actualEndpoint=endpoint(area,*trackerOwner);auto owner=openSharing(area);auto made=create(area,*owner,actualEndpoint,area.source);QVERIFY2(made,qPrintable(failure(made)));QVERIFY(made->selected);auto catalog=owner->catalog(*area.lease,Session);QVERIFY(catalog);if(missing){QVERIFY(QFile::remove(area.source));}else{write(area.source,"changed actual payload must survive removal");auto settings=storage::ConfigFile::load(*area.lease,"biglybt.config");QVERIFY(settings&&settings->document().replaceValue("Sharing Protocol","3:DHT")&&settings->save(*area.lease));}const auto payloadBefore=bytes(area.source);auto removed=owner->remove(*area.lease,Session,catalog->rows[0].selected,catalog->generation);QVERIFY2(removed,qPrintable(QString::fromStdString(removed?std::string{}:removed.error().message)));QCOMPARE(removed->truth,sh::ShareMutationTruth::Committed);QCOMPARE(bytes(area.source),payloadBefore);QCOMPARE(QFile::exists(area.source),!missing);QVERIFY(!QFile::exists(area.path+"/shares/"+QString::fromStdString(made->selected->cacheFile)));QVERIFY(owner->close());QVERIFY(trackerOwner->close().leaseReleased);
 }
 void removeOriginalNonpersistentShare_data(){
  QTest::addColumn<bool>("explicitProperty");
  QTest::newRow("changed-file-with-false-property") << true;
  QTest::newRow("whole-directory-without-property") << false;
 }
 void removeOriginalNonpersistentShare(){
  QFETCH(bool, explicitProperty);
  Area area(!explicitProperty);
  auto trackerOwner = openTracker(area);
  auto actualEndpoint = endpoint(area, *trackerOwner);
  auto owner = openSharing(area);
  auto made = create(area, *owner, actualEndpoint, area.source, !explicitProperty);
  QVERIFY2(made, qPrintable(failure(made)));
  QVERIFY(made->selected);
  const auto other = area.root.filePath("neighbor.bin");
  write(other, "neighbor payload");
  auto neighbor = create(area, *owner, actualEndpoint, other);
  QVERIFY(neighbor && neighbor->selected);

  const auto config = area.path + "/sharing.config";
  auto active = parse(bytes(config));
  auto persisted = owner->catalog(*area.lease, Session);
  QVERIFY(persisted && persisted->rows.size() == 2);
  const auto raw = active.originalBytes();
  const auto& rows = active.find("resources")->children;
  auto original = parse(QByteArray::fromStdString(raw.substr(rows[0].begin, rows[0].end - rows[0].begin)));
  const auto unaffected = raw.substr(rows[1].begin, rows[1].end - rows[1].begin);
  if (explicitProperty) { QVERIFY(original.replaceValue("props", "d10:persistent5:falsee")); }
  else { const auto erased = original.eraseValue("props"); QVERIFY(erased && *erased); }
  QVERIFY(active.replaceValue("resources", "l" + original.serialize() + unaffected + "e"));
  write(config, QByteArray::fromStdString(active.serialize()));

  const auto compatible = owner->catalog(*area.lease, Session);
  QVERIFY(compatible && compatible->rows.size() == 2 && compatible->rows[0].available);
  auto retained = owner->retainShare(*area.lease, Session, compatible->rows[0].selected, compatible->generation);
  QVERIFY2(retained, qPrintable(failure(retained)));
  QVERIFY(retained->current(*area.lease, Session));

  const auto payload = explicitProperty ? area.source : area.source + "/sub/data.bin";
  const QByteArray changed("changed content in non-persistent share");
  write(payload, changed);
  QVERIFY(!retained->current(*area.lease, Session));
  const auto cache = area.path + "/shares/" + QString::fromStdString(made->selected->cacheFile);
  const auto neighborCache = area.path + "/shares/" + QString::fromStdString(neighbor->selected->cacheFile);
  const auto neighborBefore = bytes(neighborCache);
  QVERIFY(!neighborBefore.isEmpty() && QFile::exists(cache));
  QVERIFY(!owner->remove(*area.lease, Session, persisted->rows[0].selected, persisted->generation));
  auto observed = owner->catalog(*area.lease, Session);
  QVERIFY(observed && observed->rows.size() == 2 && !observed->rows[0].available && observed->rows[0].removable);
  QVERIFY(!owner->retainShare(*area.lease, Session, observed->rows[0].selected, observed->generation));
  auto removed = owner->remove(*area.lease, Session, observed->rows[0].selected, observed->generation);
  QVERIFY2(removed, qPrintable(failure(removed)));
  QCOMPARE(removed->truth, sh::ShareMutationTruth::Committed);
  QCOMPARE(bytes(payload), changed);
  QVERIFY(!QFile::exists(cache));
  QCOMPARE(bytes(other), QByteArray("neighbor payload"));
  QCOMPARE(bytes(neighborCache), neighborBefore);
  const auto saved = parse(bytes(config));
  const auto& remaining = saved.find("resources")->children;
  QCOMPARE(remaining.size(), std::size_t{1});
  QCOMPARE(saved.originalBytes().substr(remaining[0].begin, remaining[0].end - remaining[0].begin), unaffected);
  QCOMPARE(saved.find("future")->children[1].bytes, std::string("share-unknown"));
  QVERIFY(owner->close());
  QVERIFY(trackerOwner->close().leaseReleased);
  qInfo("PASS selected non-persistent share removal preserves changed payload and neighboring cache");
 }
 void cancellationOrChangedPreparationHasZeroPublication_data(){QTest::addColumn<int>("mode");QTest::newRow("request-cancel")<<0;QTest::newRow("source-change")<<1;QTest::newRow("endpoint-retired")<<2;}
 void cancellationOrChangedPreparationHasZeroPublication(){
  QFETCH(int,mode);Area area;auto trackerOwner=openTracker(area);auto actualEndpoint=endpoint(area,*trackerOwner);auto owner=openSharing(area);std::stop_source receiver;auto review=owner->prepareCreatePersistent(*area.lease,Session,area.source.toStdString(),core::SavedShareKind::File,actualEndpoint,receiver.get_token());QVERIFY2(review,qPrintable(failure(review)));const auto before=bytes(area.path+"/sharing.config");if(mode==0){receiver.request_stop();}if(mode==1){write(area.source,"changed source");}if(mode==2){QVERIFY(trackerOwner->stopListener(*area.lease,Session,{}));}auto made=owner->confirmCreate(*area.lease,Session,review->key);QVERIFY(!made);QCOMPARE(bytes(area.path+"/sharing.config"),before);QVERIFY(!QFile::exists(area.path+"/shares"));QVERIFY(!QFile::exists(area.path+"/BiglyBTC.sharing-intent"));QVERIFY(owner->close());QVERIFY(trackerOwner->close().leaseReleased);
 }
 void actualSourceGuardRejectsMutation_data(){QTest::addColumn<int>("mode");QTest::newRow("cache-symlink")<<0;QTest::newRow("effective-overlay-policy")<<1;QTest::newRow("selected-row-unknown-edit")<<2;}
 void actualSourceGuardRejectsMutation(){
  QFETCH(int,mode);Area area;auto trackerOwner=openTracker(area);auto actualEndpoint=endpoint(area,*trackerOwner);auto owner=openSharing(area);auto made=create(area,*owner,actualEndpoint,area.source);QVERIFY2(made,qPrintable(failure(made)));auto catalog=owner->catalog(*area.lease,Session);QVERIFY(catalog);auto retained=owner->retainShare(*area.lease,Session,catalog->rows[0].selected,catalog->generation);QVERIFY(retained);if(mode==0){const auto cache=area.path+"/shares/"+QString::fromStdString(catalog->rows[0].selected.cacheFile);QVERIFY(QFile::rename(cache,cache+".original"));QVERIFY(QFile::link(cache+".original",cache));}if(mode==1){auto settings=storage::ConfigFile::load(*area.lease,"biglybt.config");QVERIFY(settings&&settings->document().replaceValue("Network Selection Default.I2P","i1e")&&settings->save(*area.lease));}if(mode==2){auto config=storage::ConfigFile::load(*area.lease,"sharing.config");QVERIFY(config);const auto* list=config->document().find("resources");QVERIFY(list&&list->children.size()==1);auto encoded=core::encodeValue(list->children[0]);QVERIFY(encoded);auto row=core::Document::parse(*encoded);QVERIFY(row&&row->replaceValue("future","7:changed"));QVERIFY(config->document().replaceValue("resources","l"+row->serialize()+"e")&&config->save(*area.lease));}QVERIFY(!retained->current(*area.lease,Session));QVERIFY(owner->close());QVERIFY(trackerOwner->close().leaseReleased);
 }
 void rebuildMissingNonpersistentCache_data(){
  QTest::addColumn<int>("cut");
  QTest::newRow("whole-directory-missing-cache-parent") << -2;
  QTest::newRow("file-missing-cache") << -1;
  QTest::newRow("replay-from-ready-intent") << 0;
  QTest::newRow("replay-after-cache-renamed") << 1;
  QTest::newRow("replay-after-config-saving") << 2;
  QTest::newRow("replay-after-config-replaced") << 3;
 }
 void rebuildMissingNonpersistentCache(){
  QFETCH(int, cut);
  const bool directory=cut==-2;
  Area area(directory);
  auto trackerOwner=openTracker(area);
  auto actualEndpoint=endpoint(area,*trackerOwner);
  auto owner=openSharing(area);
  const auto made=create(area,*owner,actualEndpoint,area.source,directory);
  QVERIFY2(made,qPrintable(failure(made)));
  QVERIFY(made->selected);
  const QString config=area.path+"/sharing.config";
  const auto missing=area.path+"/shares/"+QString::fromStdString(made->selected->cacheFile);
  const auto persistent=owner->catalog(*area.lease,Session);
  QVERIFY(persistent);
  const auto initial=owner->retainShare(*area.lease,Session,*made->selected,persistent->generation);
  QVERIFY(initial);
  const auto hash=initial->description().hash;
  QVERIFY(QFile::remove(missing));
  if (directory) { QVERIFY(QDir().rmdir(QFileInfo(missing).absolutePath())); }
  const auto skipped=owner->repairMissingShare(*area.lease,Session,*made->selected,persistent->generation,actualEndpoint);
  QVERIFY(skipped && !*skipped);
  auto original=bytes(config);
  QCOMPARE(original.count("10:persistent4:true"),1);
  original.replace("10:persistent4:true","10:persistent5:false");
  write(config,original);
  const auto catalog=owner->catalog(*area.lease,Session);
  QVERIFY(catalog && catalog->rows.size()==1 && catalog->rows.front().available);
  QVERIFY(!owner->retainShare(*area.lease,Session,*made->selected,catalog->generation));
  faultProfile=area.path;
  tripped=false;
  fault=cut;
  const auto rebuilt=owner->repairMissingShare(*area.lease,Session,*made->selected,catalog->generation,actualEndpoint);
  fault=-1;
  QVERIFY2(rebuilt,qPrintable(failure(rebuilt)));
  QVERIFY(*rebuilt);
  if (cut>=0) {
    QVERIFY(tripped);
    QCOMPARE((*rebuilt)->truth,sh::ShareMutationTruth::Uncertain);
    write(missing,"cache restored independently during recovery");
    QVERIFY(owner->close());
    owner=openSharing(area);
    const auto recovered=owner->recover(*area.lease,Session);
    QVERIFY2(recovered,qPrintable(failure(recovered)));
    QCOMPARE(bytes(missing),QByteArray("cache restored independently during recovery"));
  } else {
    QCOMPARE((*rebuilt)->truth,sh::ShareMutationTruth::Committed);
    QVERIFY(!QFile::exists(missing));
  }
  const auto after=owner->catalog(*area.lease,Session);
  QVERIFY(after && !after->needsRecovery && after->rows.size()==1);
  QVERIFY(after->rows.front().selected.cacheFile!=made->selected->cacheFile);
  QVERIFY(after->source->records.front().persistent==false);
  const auto retained=owner->retainShare(*area.lease,Session,after->rows.front().selected,after->generation);
  QVERIFY2(retained,qPrintable(failure(retained)));
  QCOMPARE(retained->description().hash,hash);
  QVERIFY(retained->current(*area.lease,Session));
  QVERIFY(!QFile::exists(area.path+"/BiglyBTC.sharing-intent"));
  QVERIFY(!QFile::exists(area.path+"/shares/.BiglyBTC-sharing-create"));
  QVERIFY(owner->close());
  QVERIFY(trackerOwner->close().leaseReleased);
 }
 void realFsyncCutsRecoverKnownStatesAndPreserveForeignCache_data(){QTest::addColumn<int>("cut");QTest::newRow("ready-intent")<<0;QTest::newRow("cache-renamed")<<1;QTest::newRow("config-saving-synced")<<2;QTest::newRow("config-primary-renamed")<<3;QTest::newRow("foreign-cache-retained-for-review")<<4;QTest::newRow("foreign-unsealed-stage-retained")<<5;}
 void realFsyncCutsRecoverKnownStatesAndPreserveForeignCache(){
  QFETCH(int,cut);Area area;auto trackerOwner=openTracker(area);auto actualEndpoint=endpoint(area,*trackerOwner);auto owner=openSharing(area);auto review=owner->prepareCreatePersistent(*area.lease,Session,area.source.toStdString(),core::SavedShareKind::File,actualEndpoint);QVERIFY2(review,qPrintable(failure(review)));faultProfile=area.path;fault=cut==4?1:cut;tripped=false;auto result=owner->confirmCreate(*area.lease,Session,review->key);fault=-1;QVERIFY(tripped);QVERIFY(result&&result->truth==sh::ShareMutationTruth::Uncertain);const auto beforeOwner=bytes(area.path+"/BiglyBTC.sharing-intent");QVERIFY(!beforeOwner.isEmpty());auto journal=parse(beforeOwner);if(cut==5){const auto staged=area.path+"/shares/.BiglyBTC-sharing-create/created.torrent";QCOMPARE(bytes(staged),QByteArray("foreign staging bytes"));QVERIFY(!owner->recover(*area.lease,Session));QCOMPARE(bytes(staged),QByteArray("foreign staging bytes"));QCOMPARE(bytes(area.path+"/BiglyBTC.sharing-intent"),beforeOwner);QVERIFY(owner->close());QVERIFY(trackerOwner->close().leaseReleased);return;}const auto* cache=journal.find("cache");QVERIFY(cache);const auto path=area.path+"/shares/"+QString::fromUtf8(cache->bytes.data(),static_cast<qsizetype>(cache->bytes.size()));if(cut==4){write(path,"foreign cache bytes");const auto before=bytes(area.path+"/sharing.config");QVERIFY(!owner->recover(*area.lease,Session));QCOMPARE(bytes(path),QByteArray("foreign cache bytes"));QCOMPARE(bytes(area.path+"/sharing.config"),before);QCOMPARE(bytes(area.path+"/BiglyBTC.sharing-intent"),beforeOwner);}else{QVERIFY(owner->recover(*area.lease,Session));auto catalog=owner->catalog(*area.lease,Session);QVERIFY(catalog&&!catalog->needsRecovery&&catalog->rows.size()==1);auto actual=owner->retainShare(*area.lease,Session,catalog->rows[0].selected,catalog->generation);QVERIFY(actual&&actual->current(*area.lease,Session));QVERIFY(!QFile::exists(area.path+"/BiglyBTC.sharing-intent"));QVERIFY(!QFile::exists(area.path+"/sharing.config.saving"));QVERIFY(!QFile::exists(area.path+"/shares/.BiglyBTC-sharing-create"));}QVERIFY(owner->close());QVERIFY(trackerOwner->close().leaseReleased);area.lease.reset();QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
};
QTEST_GUILESS_MAIN(SavedSharingTests)
#include "saved_sharing_tests.moc"
