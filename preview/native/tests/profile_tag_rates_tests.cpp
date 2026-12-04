// SPDX-License-Identifier: GPL-2.0-or-later
#include "profile_tag_rates.hpp"
#include "magnet_intake.hpp"
#include "profile_prepared_tag_attachment.hpp"
#include "sdk_network_rates.hpp"
#include "persistent_session.hpp"
#include "owned_engine_fixture.hpp"
#include <QtTest>
#include "tag_rate_capacity.hpp"
#include <libtorrent/entry.hpp>
#include <future>
using namespace biglybtc;using namespace std::chrono_literals;
namespace {
std::string text(std::string_view s){return std::to_string(s.size())+":"+std::string(s);}
std::string base32(const core::TorrentHash& hash){constexpr char chars[]="ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";std::string out;unsigned bits=0,buffer=0;for(auto value:hash.bytes()){buffer=(buffer<<8)|std::to_integer<unsigned char>(value);bits+=8;while(bits>=5){bits-=5;out+=chars[(buffer>>bits)&31];}}if(bits){out+=chars[(buffer<<(5-bits))&31];}return out;}
QByteArray tag(const core::TorrentHash& hash,std::string rate){return QByteArray::fromStdString("d1:3d1:7d1:cd7:rl.down"+rate+"e1:n13:Generated tag1:ol"+text(base32(hash))+"eeee");}
auto lease(const test::OwnedEngineFixture& fixture){auto held=storage::ProfileLease::acquire(fixture.native());test::require(bool(held),"Generated profile lease");return std::move(*held);}
auto owner(){auto result=engine::PersistentSession::create({901,902,903});test::require(bool(result),"Qualified actual owner");return std::move(*result);}
}
class ProfileTagRatesTests final:public QObject {
 Q_OBJECT
private slots:
 void idleCommonNetworkAdmissionDoesNotReadDamagedTags(){
  if(!engine::SdkNetworkRates::supportsOriginalProtocol()){QSKIP("Exact Original policy SDK lane only");}
  test::OwnedEngineFixture fixture(false);auto held=lease(fixture);test::write(fixture.profile+"/tag.config","damaged-generated-tag-source");
  const auto before=test::read(fixture.profile+"/tag.config"),state=test::read(fixture.stateFile),inventory=test::read(fixture.profile+"/downloads.config");
  auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);auto rates=engine::ProfileTagRates::openDeferred(held,*mode);QVERIFY(rates);
  QVERIFY((*rates)->configureOriginalLanBypass(true));QVERIFY((*rates)->configureOriginalProtocol(false,true));QVERIFY((*rates)->configureNetworkRates({16384,32768},{8192,4096}));
  libtorrent::session sdk(test::localSettings());QVERIFY((*rates)->admitIdleSession(sdk));QVERIFY(sdk.get_torrents().empty());
  QVERIFY(!(*rates)->prepare(*fixture.hash,sdk));QCOMPARE(test::read(fixture.profile+"/tag.config"),before);QCOMPARE(test::read(fixture.stateFile),state);QCOMPARE(test::read(fixture.profile+"/downloads.config"),inventory);
  QVERIFY((*rates)->release(sdk));QVERIFY((*rates)->close());
 }
 void publicV2MagnetAttachmentRequiresTheFullSavedUriAndCurrentMembership(){
  test::OwnedEngineFixture fixture(false),other(false);
  auto held=lease(fixture),foreign=lease(other);
  test::write(fixture.profile+"/biglybt.config","de");
  test::write(other.profile+"/biglybt.config","de");
  const engine::NetworkPolicy network;
  const auto uri="magnet:?xt=urn:btmh:1220"+std::string(64,'a');
  const auto parsed=engine::parseMagnetIntent(uri,fixture.payload.toStdString(),true,network);
  QVERIFY(parsed);
  const auto saved=engine::queuePendingMagnet(held,*parsed,network);
  QVERIFY(saved);
  const auto foreignSaved=engine::queuePendingMagnet(foreign,*parsed,network);
  QVERIFY(foreignSaved&&engine::validatePendingMagnet(foreign,*foreignSaved,network));
  auto differentUri=uri;
  differentUri.back()='b';
  const auto different=engine::parseMagnetIntent(differentUri,fixture.payload.toStdString(),true,network);
  QVERIFY(different);
  QCOMPARE(different->hash,saved->hash);
  QVERIFY(different->requested!=saved->requested);

  auto mode=storage::TagManagerStartupMode::capture(held);
  QVERIFY(mode&&mode->enabled());
  auto rates=engine::ProfileTagRates::open(held,*mode);
  QVERIFY(rates);
  libtorrent::session sdk(test::localSettings()),sibling(test::localSettings());
  auto& owner=**rates;
  QVERIFY(owner.admitIdleSession(sibling));
  QVERIFY(!owner.prepareAttachment(saved->hash,saved->requested,sdk));
  const auto expectedMismatch=owner.prepareV2MagnetAttachment(held,*saved,network,different->requested,sdk);
  QVERIFY(!expectedMismatch);
  QCOMPARE(expectedMismatch.error().message,std::string("Pending Public v2 magnet requires the full saved identity"));
  auto stale=*different;
  stale.sourceEntry=saved->sourceEntry;
  QVERIFY(!owner.prepareV2MagnetAttachment(held,stale,network,stale.requested,sdk));
  const auto wrongOwner=owner.prepareV2MagnetAttachment(foreign,*foreignSaved,network,foreignSaved->requested,sdk);
  QVERIFY(!wrongOwner);
  QCOMPARE(wrongOwner.error().message,std::string("Pending v2 magnet belongs to another profile"));

  auto attach=[&]{return owner.prepareV2MagnetAttachment(held,*saved,network,saved->requested,sdk);};
  auto pending=attach();
  QVERIFY(pending&&(*pending)->current());
  const auto limits=fixture.profile+"/tag.config";
  const auto ambiguous=tag(saved->hash,"i16384e");
  test::write(limits,ambiguous);
  QVERIFY(owner.synchronize(sdk));
  QVERIFY(!sdk.is_paused()&&!sibling.is_paused());
  QVERIFY(!(*pending)->current());
  QVERIFY(!attach());
  QVERIFY(sdk.get_torrents().empty());
  QCOMPARE(test::read(limits),ambiguous);

  test::write(limits,tag(saved->hash,"i0e"));
  auto bound=attach();
  QVERIFY(bound);
  auto parameters=engine::metadataOnlyParameters(*saved,network,
      std::filesystem::path(fixture.native())/"generated-metadata-only");
  QVERIFY(parameters);
  parameters->flags|=libtorrent::torrent_flags::paused;
  QVERIFY((*bound)->install(*parameters));
  libtorrent::error_code error;
  const auto handle=sdk.add_torrent(std::move(*parameters),error);
  QVERIFY(!error&&handle.is_valid()&&(*bound)->boundTo(handle));
  QVERIFY(!sdk.is_paused()&&!sibling.is_paused());
  for(int change=0;change<2;++change){
    test::write(limits,ambiguous);
    QVERIFY(!owner.synchronize(sdk));
    QVERIFY(sdk.is_paused()&&sibling.is_paused());
    QCOMPARE(test::read(limits),ambiguous);
    test::write(limits,tag(saved->hash,"i0e"));
    QVERIFY(owner.synchronize(sdk));
    QVERIFY(!sdk.is_paused()&&!sibling.is_paused());
  }
  sdk.remove_torrent(handle);
  QTRY_VERIFY_WITH_TIMEOUT(!handle.is_valid(),5000);
  QVERIFY(owner.synchronize(sdk));
  auto next=attach();
  QVERIFY(next&&(*next)->current());
  QVERIFY(owner.release(sdk));
  QVERIFY(owner.release(sibling));
  QVERIFY(owner.close());
 }
 void expiredCommonSdkDoesNotBlockFreshPolicyAdmission(){
  if(!engine::SdkNetworkRates::supportsOriginalProtocol()){QSKIP("Exact Original policy SDK lane only");}
  test::OwnedEngineFixture fixture(false);auto held=lease(fixture);auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);auto rates=engine::ProfileTagRates::openDeferred(held,*mode);QVERIFY(rates);
  QVERIFY((*rates)->configureNetworkRates({16384,32768},{8192,4096}));
  {libtorrent::session sdk(test::localSettings());QVERIFY((*rates)->admitIdleSession(sdk));QVERIFY(!(*rates)->configureOriginalLanBypass(true));}
  // Genuine SDK shutdown leaves only weak ownership in the profile controller.
  QVERIFY((*rates)->configureOriginalLanBypass(true));QVERIFY((*rates)->configureOriginalProtocol(false,true));QVERIFY((*rates)->configureNetworkRates({4096,8192},{2048,1024}));
  libtorrent::session next(test::localSettings());QVERIFY((*rates)->admitIdleSession(next));QVERIFY((*rates)->release(next));QVERIFY((*rates)->close());
 }
 void liveCommonNetworkUpdatesRequireReleasedSourceGate(){
  if(!engine::SdkNetworkRates::supportsOriginalProtocol()){QSKIP("Exact Original policy SDK lane only");}
  test::OwnedEngineFixture fixture(false);auto held=lease(fixture);auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);auto rates=engine::ProfileTagRates::openDeferred(held,*mode);QVERIFY(rates);
  QVERIFY((*rates)->configureNetworkRates({16384,32768},{8192,4096}));libtorrent::session first(test::localSettings()),second(test::localSettings());QVERIFY((*rates)->admitIdleSession(first));QVERIFY((*rates)->admitIdleSession(second));
  {auto gate=held.sourceAccess();QVERIFY(gate);QVERIFY(!(*rates)->configureNetworkRates({4096,8192},{2048,1024}));QVERIFY(!(*rates)->configureOriginalProtocol(false,true));}
  QVERIFY((*rates)->configureNetworkRates({4096,8192},{2048,1024}));QVERIFY((*rates)->configureOriginalProtocol(false,true));QVERIFY((*rates)->release(first));QVERIFY((*rates)->release(second));QVERIFY((*rates)->close());
 }
 void unsupportedPreflight_data(){QTest::addColumn<QByteArray>("rate");for(const auto& rate:{QByteArray("i2147483647e"),QByteArray("3:bad")}){QTest::newRow(rate.constData())<<rate;}}
 void unsupportedPreflight(){
  QFETCH(QByteArray,rate);test::OwnedEngineFixture fixture(false);auto held=lease(fixture);const auto original=test::read(fixture.stateFile),inventory=test::read(fixture.profile+"/downloads.config");
  test::write(fixture.profile+"/tag.config",tag(*fixture.hash,rate.toStdString()));const auto source=test::read(fixture.profile+"/tag.config");
  auto service=owner();auto result=service->startManaged(held,{*fixture.hash,0,false,false});
  QVERIFY(!result);QCOMPARE(result.error().code,storage::ErrorCode::Unsupported);QVERIFY(service->managedDownloads().empty());
  QCOMPARE(test::read(fixture.stateFile),original);QCOMPARE(test::read(fixture.profile+"/downloads.config"),inventory);QCOMPARE(test::read(fixture.profile+"/tag.config"),source);QVERIFY(fixture.intact(false));
  QVERIFY(!QFile::exists(fixture.profile+"/tag.config.bak"));QVERIFY(!QFile::exists(fixture.profile+"/tag.config.saving"));
  QVERIFY(!service->tcpListenPort());
  const auto closed=service->close(std::chrono::steady_clock::now()+5s);
  QVERIFY(closed.sessionJoined && closed.retirement.storageReleased && !closed.retirement.peerCounters);
 }
 void extendedSourceReadiness_data(){QTest::addColumn<int>("bytes");for(int n:{-1,1,9}){QTest::newRow(qPrintable(QString::number(n)))<<n;}}
 void extendedSourceReadiness(){
  QFETCH(int,bytes);test::OwnedEngineFixture fixture(false);auto held=lease(fixture);test::write(fixture.profile+"/tag.config",tag(*fixture.hash,"i"+std::to_string(bytes)+"e"));const auto source=test::read(fixture.profile+"/tag.config"),state=test::read(fixture.stateFile);
  auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);auto rates=engine::ProfileTagRates::open(held,*mode);QVERIFY(rates);libtorrent::session sdk(test::localSettings());
  auto ready=(*rates)->prepare(*fixture.hash,sdk);QCOMPARE(bool(ready),engine::SdkTagRateGroup::supports({0,bytes}));
  if(ready){auto store=storage::ManualTagStore::open(held);QVERIFY(store);auto snapshot=(*store)->snapshot();QVERIFY(snapshot);const std::array<std::int32_t,1> ids{7};auto proof=(*rates)->prepareSource(held,**store,*snapshot,ids,sdk);QVERIFY(proof);QVERIFY(proof->matches(held,**store,*snapshot,7));}
  QVERIFY((*rates)->close());QCOMPARE(test::read(fixture.profile+"/tag.config"),source);QCOMPARE(test::read(fixture.stateFile),state);
 }
 void disabledDownloadStartupAndSourceRemoval(){
  test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),10000);auto held=lease(fixture);test::write(fixture.profile+"/tag.config",tag(*fixture.hash,"i-1e"));auto service=owner();
  if(!engine::SdkTagRateGroup::supports({0,-1})){QVERIFY(!service->startManaged(held,{*fixture.hash,fixture.port(),false,false}));return;}
  auto started=service->startManaged(held,{*fixture.hash,fixture.port(),false,false});QVERIFY2(started,started?"":started.error().message.c_str());
  const auto end=std::chrono::steady_clock::now()+1500ms;while(std::chrono::steady_clock::now()<end){QVERIFY(service->poll());QTest::qWait(25);}QVERIFY(!service->tagRateFailure());QCOMPARE(service->managedDownloads().front().received,std::uint64_t{0});
  test::write(fixture.profile+"/tag.config",tag(*fixture.hash,"i0e"));QTRY_VERIFY_WITH_TIMEOUT(service->poll()&&!service->tagRateFailure()&&service->managedDownloads().front().complete,15000);
  const auto closed=service->close(std::chrono::steady_clock::now()+10s);QVERIFY(closed.sessionJoined);QVERIFY(!closed.checkpointFailure);QVERIFY(fixture.intact());
 }
 void fullQualifiedCohortRestoresBeforePayload(){
  test::OwnedEngineFixture fixture(false);auto held=lease(fixture);libtorrent::entry saved(libtorrent::entry::dictionary_type{});
  for(int id=1;id<=int(storage::MaximumTagRateGroups);++id){auto& row=saved["3"][std::to_string(id)];row["n"]="Generated capacity tag";row["c"]["rl.down"]=16384;row["o"]=libtorrent::entry::list_type{};row["o"].list().emplace_back(base32(*fixture.hash));}
  test::write(fixture.profile+"/tag.config",QByteArray::fromStdString(test::encoded(saved)));const auto original=test::read(fixture.profile+"/tag.config");auto service=owner();
  auto started=service->startManaged(held,{*fixture.hash,0,true,false,true});QVERIFY2(started,started?"":started.error().message.c_str());QVERIFY(!service->tagRateFailure());QCOMPARE(service->managedDownloads().size(),std::size_t{1});QCOMPARE(service->managedDownloads().front().received,std::uint64_t{0});
  auto closed=service->close(std::chrono::steady_clock::now()+10s);QVERIFY(closed.sessionJoined&&!closed.checkpointFailure);QCOMPARE(test::read(fixture.profile+"/tag.config"),original);QVERIFY(fixture.intact(false));
 }
 void disabledModeAndForeignSource(){
  test::OwnedEngineFixture first(false),second(false);auto held=lease(first),foreign=lease(second);
  test::write(first.profile+"/biglybt.config","d17:tagmanager.enablei0ee");test::write(first.profile+"/tag.config","unreadable disabled source");
  auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);QVERIFY(!mode->enabled());
  auto rates=engine::ProfileTagRates::open(held,*mode);QVERIFY(rates);QVERIFY(!engine::ProfileTagRates::open(foreign,*mode));
  auto wrong=std::async(std::launch::async,[&]{return (*rates)->close();});QVERIFY(!wrong.get());QVERIFY((*rates)->close());
 }
 void noncanonicalNumericRateKeysRefuseBeforeResumeMutation(){
  test::OwnedEngineFixture fixture(false);auto held=lease(fixture);auto source=tag(*fixture.hash,"i16384e");source.replace("1:7d","2:07d");test::write(fixture.profile+"/tag.config",source);const auto state=test::read(fixture.stateFile);auto service=owner();auto attempted=service->startManaged(held,{*fixture.hash,0,false,false});QVERIFY(!attempted);QCOMPARE(test::read(fixture.stateFile),state);QCOMPARE(test::read(fixture.profile+"/tag.config"),source);
 }
 void damagedSourceAndRecoveryAreNeverRepaired(){
  test::OwnedEngineFixture fixture(false);auto held=lease(fixture);auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);
  const auto raw=tag(*fixture.hash,"i16384e");test::write(fixture.profile+"/tag.config.bak",raw);
  QVERIFY(!engine::ProfileTagRates::open(held,*mode));QVERIFY(!QFile::exists(fixture.profile+"/tag.config"));
  test::write(fixture.profile+"/tag.config",raw);test::write(fixture.profile+"/tag.config.saving",raw);
  QVERIFY(!engine::ProfileTagRates::open(held,*mode));QCOMPARE(test::read(fixture.profile+"/tag.config.bak"),raw);QCOMPARE(test::read(fixture.profile+"/tag.config.saving"),raw);
 }
 void idleCloseReleasesStartupModeWhileOwnerLives(){
  QTemporaryDir directory;QVERIFY(directory.isValid());auto service=owner();
  {
   auto held=storage::ProfileLease::acquire(directory.path().toStdString());QVERIFY(held);
   auto mode=storage::TagManagerStartupMode::capture(*held);QVERIFY(mode);
   QVERIFY(service->configureTagManagerStartup(*mode));QVERIFY(service->startIdle(*held));
   const auto closed=service->close(std::chrono::steady_clock::now()+5s);QVERIFY(closed.sessionJoined);
  }
  auto reopened=storage::ProfileLease::acquire(directory.path().toStdString());QVERIFY(reopened);
 }
 void rateCloseReleasesSourceWhileSdkAndObjectLive(){
  QTemporaryDir directory;QVERIFY(directory.isValid());libtorrent::session sdk(test::localSettings());
  std::unique_ptr<engine::ProfileTagRates> rates;
  {
   auto held=storage::ProfileLease::acquire(directory.path().toStdString());QVERIFY(held);
   auto hash=core::TorrentHash::parse(std::string(20,'x'));QVERIFY(hash);test::write(directory.path()+"/tag.config",tag(*hash,"i16384e"));
   auto mode=storage::TagManagerStartupMode::capture(*held);QVERIFY(mode);
   auto result=engine::ProfileTagRates::open(*held,*mode);QVERIFY(result);rates=std::move(*result);
   QVERIFY(rates->prepare(*hash,sdk));QVERIFY(rates->close());
  }
  auto reopened=storage::ProfileLease::acquire(directory.path().toStdString());QVERIFY(reopened);
 }
 void positiveStartupAndSourceRecovery(){
  test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),10000);auto actualLease=std::make_unique<storage::ProfileLease>(lease(fixture));auto& held=*actualLease;
  test::write(fixture.profile+"/tag.config",tag(*fixture.hash,"i16384e"));const auto source=test::read(fixture.profile+"/tag.config");
  auto mode=storage::TagManagerStartupMode::capture(held);QVERIFY(mode);auto service=owner();QVERIFY(service->configureTagManagerStartup(*mode));
  auto started=service->startManaged(held,{*fixture.hash,fixture.port(),false,false});QVERIFY2(started,started?"":started.error().message.c_str());
  QVERIFY(!service->configureTagManagerStartup(*mode));
  const auto sample=[&]{auto all=service->managedDownloads();return all.front();};
  const auto limitEnd=std::chrono::steady_clock::now()+3s;while(std::chrono::steady_clock::now()<limitEnd){QVERIFY(service->poll());QTest::qWait(25);}
  QVERIFY(sample().received<100000);QVERIFY(!service->tagRateFailure());
  test::write(fixture.profile+"/tag.config.saving",source);
  const auto heldBySource=[&]{if(!service->poll()){return false;}return bool(service->tagRateFailure());};QTRY_VERIFY_WITH_TIMEOUT(heldBySource(),4000);
  QVERIFY(QFile::remove(fixture.profile+"/tag.config.saving"));
  // Actual current primary change removes the group without writing any data.
  test::write(fixture.profile+"/tag.config",tag(*fixture.hash,"i0e"));
  const auto recovered=[&]{if(!service->poll()){return false;}return !service->tagRateFailure()&&sample().complete;};QTRY_VERIFY_WITH_TIMEOUT(recovered(),15000);
  const auto closed=service->close(std::chrono::steady_clock::now()+10s);QVERIFY(closed.sessionJoined);QVERIFY(!closed.checkpointFailure);QVERIFY(fixture.intact());
  mode=std::unexpected(storage::Error{storage::ErrorCode::Missing,"released test startup mode"});actualLease.reset();
  service.reset(); // ManagedStorage retains its separate certification lease until destruction.
  auto reopened=storage::ProfileLease::acquire(fixture.native());QVERIFY(reopened);

 }
};
QTEST_GUILESS_MAIN(ProfileTagRatesTests)
#include "profile_tag_rates_tests.moc"
