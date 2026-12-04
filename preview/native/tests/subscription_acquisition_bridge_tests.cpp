// SPDX-License-Identifier: GPL-2.0-or-later
#include "session_bridge.hpp"
#include "local_rss_publisher.hpp"
#include "encoded_document.hpp"
#include "magnet_intake.hpp"
#include "torrent_intake.hpp"
#include "subscription_metainfo_fetch.hpp"
#include "saved_subscription_seed.hpp"
#include "saved_web_route.hpp"
#include "library_window.hpp"
#include "library_commands.hpp"
#include "subscription_values.hpp"
#include "torrent_state.hpp"
#include "category_store.hpp"
#include "subscription_rss_http_fixture.hpp"
#include "subscription_versioned_metainfo_fixture.hpp"
#include "biglybtc/library.hpp"
#include "biglybtc/saved_download_history.hpp"
#include "biglybtc/saved_download_tag_edits.hpp"
#include <QAction>
#include <QApplication>
#include <QCryptographicHash>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFile>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <cstdio>
#include <optional>
#include <map>
#include <QDateTime>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QUrl>
#include <QXmlStreamReader>
#include <QtTest>
#ifndef _WIN32
#include <sys/stat.h>
#endif
namespace {
using namespace biglybtc;namespace f=subscription_http_fixture;namespace w=rss_fixture;namespace s=search;
const QByteArray Key="result-key";
QByteArray bytes(const QString& path){QFile file(path);w::require(file.open(QIODevice::ReadOnly),"Cannot read private acquisition fixture");return file.readAll();}
QByteArray metainfo(int kind=0){
  const auto v1=f::dictionary({{"length",f::integer(1)},{"name",w::b("Owned")},{"piece length",f::integer(16384)},{"pieces",w::b(QByteArray(20,'x'))}});
  if(kind==1){return f::dictionary({{"info",f::dictionary({{"file tree",f::dictionary({{"Owned",f::dictionary({{"",f::dictionary({{"length",f::integer(1)},{"pieces root",w::b(QByteArray(32,'y'))}})}})}})},{"meta version",f::integer(2)},{"name",w::b("Owned")},{"piece length",f::integer(16384)}})}});}
  if(kind==2){auto info=core::Document::parse(v1.toStdString());w::require(bool(info)&&bool(info->replaceValue("meta version","i2e"))&&bool(info->replaceValue("file tree",f::dictionary({{"Owned",f::dictionary({{"",f::dictionary({{"length",f::integer(1)},{"pieces root",w::b(QByteArray(32,'y'))}})}})}}).toStdString())),"Cannot create actual hybrid metadata");return f::dictionary({{"info",QByteArray::fromStdString(info->serialize())}});}
  auto info=core::Document::parse(v1.toStdString());
  if(kind==3){
    w::require(info&&info->replaceValue("private","i1e"),"Cannot create private torrent fixture");
  }
  return f::dictionary({{"future",w::b("opaque-torrent")},{"info",kind==3?QByteArray::fromStdString(info->serialize()):v1}});
}
// Select a fixture-owned loopback port independently of the HTTP endpoint.
// Reservations are closed before the genuine Normal Host binds; any later
// competing bind still fails through its unchanged owner/retention guards.
quint16 isolatedNormalPort(const std::string& httpUrl){
  const int httpPort=QUrl(QString::fromStdString(std::string(s::webRequestUrl(httpUrl)))).port(-1);w::require(httpPort>0,"Private HTTP endpoint has no explicit port");
  for(unsigned attempt=0;attempt<16;++attempt){
    w::Server reservation;const auto port=reservation.serverPort();QUdpSocket udp;
    if(port!=httpPort&&udp.bind(QHostAddress::LocalHost,port,QAbstractSocket::DontShareAddress)){
      udp.close();reservation.close();return port;
    }
  }
  throw std::runtime_error("Cannot reserve isolated Normal Host TCP/UDP port");
}

void prepare(f::Profile& area,const std::string& url,bool wrongHash=false,bool historyEnabled=false,const QByteArray& network={}){
  const auto normalPort=isolatedNormalPort(url);
  auto settings=storage::ConfigFile::load(*area.lease,"biglybt.config");w::require(bool(settings),"Private settings missing");
  for(const auto* key:{"Download History Enabled","TCP.Listen.Port.Enable","peercontrol.udp.public.enable","Plugin.DHT.dht.enabled","Plugin.mldht.enable","PluginInfo.mldht.enabled","Peer Source Selection Default.DHT","Peer Source Selection Default.PeerExchange","Peer Source Selection Default.Tracker","Plugin.UPnP.upnp.enable","Plugin.UPnP.natpmp.enable","IPV6 Enable Support"}){w::require(bool(settings->document().replaceValue(key,"i0e")),"Private disabled setting failed");}
  w::require(bool(settings->document().replaceValue("Download History Enabled",historyEnabled?"i1e":"i0e")),"Private history policy failed");
  for(const auto* key:{"TCP.Listen.Port","UDP.Listen.Port","UDP.NonData.Listen.Port"}){w::require(bool(settings->document().replaceValue(key,f::integer(normalPort).toStdString())),"Private isolated listener port failed");}
  w::require(bool(settings->document().replaceValue("Bind IP","9:127.0.0.1"))&&bool(settings->document().replaceValue("Enforce Bind IP","i1e"))&&bool(settings->save(*area.lease)),"Private networking isolation failed");
  w::require(bool(storage::ConfigFile::createMissing(*area.lease,"downloads.config","d9:downloadsle6:future3:rawe"))&&bool(storage::ConfigFile::createMissing(*area.lease,"tables.config","de")),"Private empty inventory failed");
  auto metadata=core::Document::parse(area.metadataRow.toStdString());w::require(bool(metadata),"Private signed metadata missing");const auto* old=metadata->find("history");w::require(old,"Private history missing");auto history=core::Document::parse(*core::encodeValue(*old));
  if(!network.isEmpty()){w::require(history&&history->replaceValue("nets",w::b(network).toStdString()),"Private subscription network setup failed");}
  w::require(bool(history)&&bool(history->replaceValue("last_scan",f::integer(QDateTime::currentMSecsSinceEpoch()).toStdString()))&&bool(history->replaceValue("num_unread","i1e"))&&bool(metadata->replaceValue("history",history->serialize())),"Private history setup failed");area.metadataRow=QByteArray::fromStdString(metadata->serialize());area.configuration=f::dictionary({{"subs","l"+area.metadataRow+"e"}});w::write(area.path+"/subscriptions.config",area.configuration);
  QJsonObject result{{"n","Owned"},{"lb","1"},{"s","4294967297"},{"p","2"},{"tf","1"},{"ts","0"},{"dl",QString::fromStdString(url)},{"future","retain-json"}};if(wrongHash){result["h"]=QString(32,'A');}
  w::write(area.resultsPath,f::dictionary({{"future_results",w::b("retain-results")},{"results","l"+f::dictionary({{"key",w::b(Key)},{"read",f::integer(0)},{"future_row",w::b("retain-row")},{"result_json",w::b(QJsonDocument(result).toJson(QJsonDocument::Compact))},{"tz",f::integer(1)}})+"e"}}));area.lease.reset();
}
void wire(app::SessionBridge& bridge,ui::LibraryWindow& window,bool preview=false){using B=app::SessionBridge;using W=ui::LibraryWindow;window.setOfflinePreview(preview);QObject::connect(&bridge,&B::snapshotReady,&window,&W::setPresentation);QObject::connect(&bridge,&B::columnLayoutSessionReady,&window,&W::beginColumnLayoutSession);QObject::connect(&bridge,&B::busyChanged,&window,&W::setBusy);QObject::connect(&bridge,&B::subscriptionCatalogReady,&window,&W::setSubscriptionCatalog);QObject::connect(&bridge,&B::subscriptionReady,&window,&W::setSubscriptionResult);QObject::connect(&window,&W::subscriptionCatalogRequested,&bridge,[&bridge](ui::SubscriptionCatalogKey key){bridge.subscriptionCatalog(key);});QObject::connect(&window,&W::subscriptionCommandRequested,&bridge,[&bridge](ui::SubscriptionCommand command){bridge.subscriptionCommand(std::move(command));});QObject::connect(&window,&W::subscriptionCancelRequested,&bridge,&B::cancelSubscription);}
app::SessionBridge::SubscriptionAcquisitionFactory factory(f::Profile& area,std::atomic<int>& made,int wrong=0){return [&area,&made,wrong](const storage::ProfileLease& lease,const std::filesystem::path& path,quint64 session,const ui::SubscriptionKey& key,const QByteArray& result,std::stop_token stop){++made;auto selected=area.selector();selected={static_cast<std::size_t>(key.sourceIndex),key.sid.toStdString(),key.publicKey.toStdString(),key.singleton?std::optional{key.singletonKey.toStdString()}:std::nullopt,key.version};auto opened=s::SubscriptionMetainfoFetch::openFixture(lease,path,session,selected,wrong==1?std::string(10,'q'):result.toStdString(),area.endpoint(),wrong==2?std::stop_token{}:stop);return opened?std::move(*opened):std::unique_ptr<s::SubscriptionMetainfoFetch>{};};}
ui::SubscriptionPresentation last(const QSignalSpy& packets){return qvariant_cast<ui::SubscriptionPresentation>(packets.last()[0]);}
bool terminal(const QSignalSpy& packets){return !packets.empty()&&last(packets)->key.action==ui::SubscriptionAction::AcquireStopped&&last(packets)->state!=ui::SubscriptionState::Started;}
QString terminalDiagnostic(const QSignalSpy& packets,int made,const w::Server& server,const QSignalSpy& notices){
  QString recent;const qsizetype first=notices.size()>3?notices.size()-3:0;
  for(qsizetype n=first;n<notices.size();++n){recent+=QString(" |messageReady=%1").arg(notices.at(n).at(0).toString().left(384));}
  if(packets.empty()){return QString("No terminal packets; factories=%1 GETs=%2").arg(made).arg(server.requests.size())+recent;}
  const auto packet=last(packets);return QString("state=%1 committed=%2 factories=%3 GETs=%4 packets=%5 message=%6").arg(static_cast<int>(packet->state)).arg(packet->committed).arg(made).arg(server.requests.size()).arg(packets.size()).arg(packet->message.left(1024))+recent;
}
ui::SubscriptionCommand command(const QSignalSpy& catalogs,const QString& destination,quint64 offset=100){const auto catalog=qvariant_cast<ui::SubscriptionCatalogPresentation>(catalogs.last()[0]);return {{catalog->key.session,catalog->key.page,catalog->key.request+offset,catalog->generation,catalog->sources.front().key,ui::SubscriptionAction::AcquireStopped},{Key},std::make_shared<std::stop_source>(),destination};}
QString destination(f::Profile& area){const auto path=area.root.filePath("payload");w::require(QDir().mkpath(path),"Cannot create private save directory");return path;}
struct ExistingFiles {core::TorrentHash hash;QString archivePath,statePath;QByteArray inventory,archive,state;};
ExistingFiles existingStopped(f::Profile& area,const QString& save,int mode,storage::TorrentIntakeNetwork network=storage::TorrentIntakeNetwork::Public,
    const QByteArray& metadata=metainfo()){
  auto held=storage::ProfileLease::acquire(area.path.toStdString());w::require(bool(held),"Cannot own actual existing-target fixture");
  const auto input=area.root.filePath("existing-input.torrent");w::write(input,metadata);auto hash=storage::importTorrent(*held,input.toStdString(),save.toStdString(),true,nullptr,false,network);w::require(bool(hash),"Genuine prior stopped intake failed");
  const auto encoded=QByteArray(reinterpret_cast<const char*>(hash->bytes().data()),static_cast<qsizetype>(hash->bytes().size()));const auto upper=QString::fromLatin1(encoded.toHex().toUpper());const auto statePath=area.path+"/active/"+upper+".dat",archivePath=area.path+"/torrents/"+upper+".torrent";
  auto store=storage::TorrentStateStore::open(*held);w::require(bool(store),"Actual existing state store failed");auto state=store->loadAttributes(*held,*hash);if(!state){throw std::runtime_error("Actual existing attribute snapshot failed: code="+std::to_string(static_cast<int>(state.error().code))+" "+state.error().message);}const auto* attributes=state->document().find("attributes");auto encodedAttributes=core::encodeValue(*attributes);w::require(bool(encodedAttributes),"Actual existing attributes missing");auto attrs=core::Document::parse(*encodedAttributes);w::require(bool(attrs)&&bool(attrs->replaceValue("fixture_existing_unknown","li17e3:rawe")),"Cannot retain unknown existing state");
  if(mode==1){w::require(bool(attrs->replaceValue("Plugin.<internal>.azsubs.subs_info",f::dictionary({{"lc",f::integer(17)},{"s","l"+w::b("other12345")+w::b(area.shortId)+"e"},{"unknown",w::b("retained-map")}}).toStdString())),"Cannot seed actual existing membership");
    w::require(bool(attrs->replaceValue("flags","i8192e")),"Cannot seed an unrelated original download flag");}
  if(mode==3){w::require(bool(attrs->replaceValue("scsrc","i0e"))&&bool(attrs->replaceValue("scrapecache","i999e")),"Cannot seed real prior raw cache");}
  auto saved=store->saveAttributes(*held,*state,attrs->serialize());if(!saved){throw std::runtime_error("Actual existing attribute publication failed: code="+std::to_string(static_cast<int>(saved.error().code))+" "+saved.error().message);}
  if(mode>=2){auto config=storage::ConfigFile::load(*held,"subscriptions.config");w::require(bool(config),"Actual subscription configuration missing");const auto* rows=config->document().find("subs");auto first=core::encodeValue(rows->children[0]);w::require(bool(first),"Actual saved subscription row missing");auto selected=core::Document::parse(*first);w::require(bool(selected)&&bool(selected->replaceValue("assoc",("l"+f::dictionary({{"h",w::b(encoded)},{"w",f::integer(123)}})+"e").toStdString()))&&bool(config->document().replaceValue("subs","l"+selected->serialize()+"e"))&&bool(config->save(*held)),"Cannot prepare genuine duplicate subscription association");}
  auto results=core::Document::parse(bytes(area.resultsPath).toStdString());w::require(bool(results),"Actual result fixture missing");const auto* rows=results->find("results");auto first=core::encodeValue(rows->children[0]);w::require(bool(first),"Actual result row missing");auto result=core::Document::parse(*first);auto object=QJsonDocument::fromJson(QByteArray::fromStdString(std::string(result->find("result_json")->bytes))).object();if(mode==3){object.remove("s");object.remove("p");}else{object["p"]="2147483648";}w::require(bool(result->replaceValue("result_json",w::b(QJsonDocument(object).toJson(QJsonDocument::Compact)).toStdString()))&&bool(results->replaceValue("results","l"+result->serialize()+"e")),"Cannot preserve actual saved raw counts");w::write(area.resultsPath,QByteArray::fromStdString(results->serialize()));
  return {*hash,archivePath,statePath,bytes(area.path+"/downloads.config"),bytes(archivePath),bytes(statePath)};
}
void absentIntent(f::Profile& area){for(const auto* name:{"BiglyBTC.subscription-acquire","BiglyBTC.torrent-import",".subscriptions-native-write"}){for(const auto* suffix:{"",".saving",".bak"}){w::require(!QFile::exists(area.path+"/"+name+suffix),"Unexpected acquisition journal retained");}}}
}
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
// Local one-shot value handback only. This path is an output owner, never a
// caller-supplied profile/URL or production effect permission.
const QString StateHandbackParent=QStringLiteral("/home/yurii/Java/BiglyBT/build/i2p-discovery-20261101/p08-rss-fetch-20261106/next-subscriptions-20261106/acquisition-source-20261106/next-existing-download-study/original-state-handback/owned-native-fixture");
const QString StateHandbackReceipt=StateHandbackParent+"/native-state-export.json";
constexpr const char* StateHandbackEnvironment="BIGLYBTC_ORIGINAL_STATE_FIXTURE_EXPORT";
QString digest(const QByteArray& value){return QString::fromLatin1(QCryptographicHash::hash(value,QCryptographicHash::Sha256).toHex());}
QString canonicalDirectory(const QString& path){const QFileInfo file(path);w::require(file.isDir()&&!file.isSymLink()&&file.canonicalFilePath()==QDir::cleanPath(path),"Unsafe handback owner directory");return file.canonicalFilePath();}
void handbackParent(){
  canonicalDirectory(StateHandbackParent);const auto temporary=canonicalDirectory(StateHandbackParent+"/tmp");
  w::require(qEnvironmentVariable("TMPDIR")==temporary&&QDir::tempPath()==temporary,"Handback requires its exact private TMPDIR");
}
QJsonObject filePin(const QString& path){const QFileInfo file(path);w::require(file.isFile()&&!file.isSymLink()&&file.size()<=64*1024*1024,"Unsafe handback fixture file");const auto value=bytes(path);return {{"bytes",QString::number(value.size())},{"sha256",digest(value)}};}
void equalPin(const QString& path,const QJsonObject& pin){w::require(filePin(path)==pin,"Handback changed an immutable fixture file");}
void stateCandidateAbsence(const QString& profile,const QString& stem){
  for(const auto* name:{"BiglyBTC.subscription-acquire","BiglyBTC.torrent-import",".subscriptions-native-write"}){
    for(const auto* suffix:{"",".saving",".bak"}){w::require(!QFileInfo::exists(profile+"/"+name+suffix),"Pending handback owner intent");}
  }
  for(const auto* suffix:{".saving","._az"}){w::require(!QFileInfo::exists(profile+"/active/"+stem+".dat"+suffix),"Pending handback state writer");}
}
void exportOriginalStateFixture(f::Profile& area,const QString& save,const QByteArray& hash){
  if(qEnvironmentVariableIsEmpty(StateHandbackEnvironment)){return;}
  w::require(qEnvironmentVariable(StateHandbackEnvironment)=="qualified-fresh-v1","Unknown handback export mode");handbackParent();
  const auto root=canonicalDirectory(area.root.path()),profile=canonicalDirectory(area.path);w::require(root.startsWith(StateHandbackParent+"/tmp/")&&profile==root+"/profile"&&!area.lease,"Fixture escaped owned generated root");
  {auto probe=storage::ProfileLease::acquire(profile.toStdString());w::require(bool(probe),"Native did not release the export lease");}
  const auto stem=QString::fromLatin1(hash.toHex().toUpper());w::require(hash.size()==20&&area.shortId.size()==10,"Unexpected fixture identity");stateCandidateAbsence(profile,stem);
  QJsonObject pins;QDirIterator files(profile,QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot,QDirIterator::Subdirectories);qsizetype count=0;quint64 total=0;
  while(files.hasNext()){const auto path=files.next();const auto info=QFileInfo(path);w::require(!info.isSymLink()&&info.isFile()&&++count<=128,"Unbounded handback fixture inventory");total+=static_cast<quint64>(info.size());w::require(total<=128ULL*1024*1024,"Handback fixture aggregate bound");pins.insert(QDir(profile).relativeFilePath(path),filePin(path));}
  const auto statePath=profile+"/active/"+stem+".dat";const auto state=bytes(statePath);w::require(state.size()<=256*1024,"Handback state receipt bound");
  const QJsonObject receipt{{"schema","BiglyBTC.OwnedOriginalStateFixture.V1"},{"fixture_root",root},{"profile",profile},{"payload",save},{"hash",stem},{"selected_sid",QString::fromLatin1(area.shortId.toHex().toUpper())},{"scsrc","1"},{"scrapecache","4294967298"},{"state_before_base64",QString::fromLatin1(state.toBase64())},{"profile_files_before_Java",pins},{"body_relative",QDir(profile).relativeFilePath(area.bodyPath)},{"results_relative",QDir(profile).relativeFilePath(area.resultsPath)},{"Native_joined_and_lease_released",true}};
  const auto encoded=QJsonDocument(receipt).toJson(QJsonDocument::Compact);w::require(encoded.size()<=1024*1024,"Handback receipt bound");QFile output(StateHandbackReceipt);w::require(output.open(QIODevice::WriteOnly|QIODevice::NewOnly)&&output.write(encoded+"\n")==encoded.size()+1&&output.flush(),"Cannot publish new handback receipt");output.close();area.root.setAutoRemove(false);
  std::puts("PASS_NATIVE_PUBLIC_STATE_FIXTURE_EXPORTED");
}
// Exact bencode values: dictionaries have unique unordered keys; lists stay ordered.
bool sameHandbackValue(const core::Node& a,const core::Node& b,unsigned depth=0){
  if(depth>128||a.type!=b.type){return false;}
  if(a.type==core::Node::Type::Integer){return a.integer==b.integer;}
  if(a.type==core::Node::Type::Bytes){return a.bytes==b.bytes;}
  if(a.children.size()!=b.children.size()){return false;}
  if(a.type==core::Node::Type::List){
    for(std::size_t n=0;n<a.children.size();++n){if(!sameHandbackValue(a.children[n],b.children[n],depth+1)){return false;}}
    return true;
  }
  if(a.type!=core::Node::Type::Dictionary||a.children.size()%2!=0){return false;}
  std::map<std::string_view,const core::Node*> left,right;
  for(std::size_t n=0;n<a.children.size();n+=2){
    if(a.children[n].type!=core::Node::Type::Bytes||b.children[n].type!=core::Node::Type::Bytes||!left.emplace(a.children[n].bytes,&a.children[n+1]).second||!right.emplace(b.children[n].bytes,&b.children[n+1]).second){return false;}
  }
  for(const auto& [key,value]:left){const auto found=right.find(key);if(found==right.end()||!sameHandbackValue(*value,*found->second,depth+1)){return false;}}
  return true;
}
std::string_view rawHandbackInfo(const core::Document& document){
  const auto* info=document.find("info");w::require(info&&info->type==core::Node::Type::Dictionary&&!info->changed&&info->begin<info->end&&info->end<=document.originalBytes().size(),"Missing actual unchanged raw info");
  return std::string_view(document.originalBytes()).substr(info->begin,info->end-info->begin);
}
int originalStateReturn(){
  w::require(qEnvironmentVariableIsEmpty(StateHandbackEnvironment),"Readback is separate from export");handbackParent();const auto encoded=bytes(StateHandbackReceipt);w::require(encoded.size()<=1024*1024,"Handback receipt bound");const auto json=QJsonDocument::fromJson(encoded);w::require(json.isObject(),"Invalid handback receipt");const auto receipt=json.object();w::require(receipt.value("schema")=="BiglyBTC.OwnedOriginalStateFixture.V1"&&receipt.value("Native_joined_and_lease_released").toBool(),"Wrong handback fixture schema");
  const auto root=canonicalDirectory(receipt.value("fixture_root").toString()),profile=canonicalDirectory(receipt.value("profile").toString());w::require(root.startsWith(StateHandbackParent+"/tmp/")&&profile==root+"/profile","Readback escaped owned generated fixture");
  const auto stem=receipt.value("hash").toString();const auto sid=QByteArray::fromHex(receipt.value("selected_sid").toString().toLatin1()),rawHash=QByteArray::fromHex(stem.toLatin1());w::require(rawHash.size()==20&&stem==QString::fromLatin1(rawHash.toHex().toUpper())&&sid.size()==10&&receipt.value("selected_sid").toString()==QString::fromLatin1(sid.toHex().toUpper()),"Invalid handback identity");stateCandidateAbsence(profile,stem);
  {auto lease=storage::ProfileLease::acquire(profile.toStdString());w::require(bool(lease),"Cannot own returned Native fixture");auto store=storage::TorrentStateStore::open(*lease);w::require(bool(store),"Cannot open returned Native state store");auto hash=core::TorrentHash::parse(rawHash.toStdString());w::require(bool(hash),"Returned hash invalid");auto actual=store->loadAttributes(*lease,*hash);w::require(bool(actual)&&!actual->recoveredBackup(),"Returned primary state was not read");
  const auto before=core::Document::parse(QByteArray::fromBase64(receipt.value("state_before_base64").toString().toLatin1()).toStdString());w::require(bool(before),"Missing genuine original Native state");const auto* oldAttrs=before->find("attributes");const auto* attrs=actual->document().find("attributes");w::require(oldAttrs&&attrs&&attrs->find("scsrc")&&attrs->find("scrapecache")&&attrs->find("scsrc")->integer==1&&attrs->find("scrapecache")->integer==4294967298LL,"Public returned cache mismatch");
  const auto* oldMap=oldAttrs->find("Plugin.<internal>.azsubs.subs_info");const auto* map=attrs->find("Plugin.<internal>.azsubs.subs_info");w::require(oldMap&&map,"Returned SID map missing");auto expected=core::Document::parse(*core::encodeValue(*oldMap));w::require(bool(expected)&&bool(expected->replaceValue("native_original_handback",w::b("public-DownloadManagerState-V1").toStdString()))&&sameHandbackValue(*map,expected->root()),"Returned SID order/opaque map changed");
  const auto* beforeResume=before->find("resume");const auto* returnedResume=actual->document().find("resume");w::require(beforeResume&&returnedResume&&beforeResume->type==core::Node::Type::Dictionary&&returnedResume->type==core::Node::Type::Dictionary,"Actual fresh resume section missing");const auto* beforeResumeData=beforeResume->find("data");w::require(beforeResumeData&&beforeResumeData->type==core::Node::Type::Dictionary&&beforeResumeData->find("resume data")&&beforeResumeData->find("resume data")->type==core::Node::Type::Bytes,"Actual Native resume piece flags missing");
  w::require(rawHandbackInfo(*before)==rawHandbackInfo(actual->document()),"Returned raw info bytes changed");
  for(const auto* key:{"resume","resume_history","tracker_cache","future"}){const auto* a=before->find(key);const auto* b=actual->document().find(key);w::require((a==nullptr)==(b==nullptr)&&(!a||sameHandbackValue(*a,*b)),"Returned resume/opaque property changed");}
  const auto pins=receipt.value("profile_files_before_Java").toObject();for(const auto& name:QStringList{"downloads.config","torrents/"+stem+".torrent","subscriptions.config",receipt.value("body_relative").toString(),receipt.value("results_relative").toString()}){w::require(!name.startsWith("/")&&!name.split('/').contains("..")&&pins.contains(name),"Invalid immutable return path");equalPin(profile+"/"+name,pins.value(name).toObject());}
  w::require(bytes(profile+"/active/"+stem+".dat.bak")==QByteArray::fromBase64(receipt.value("state_before_base64").toString().toLatin1()),"Original did not retain exact previous primary backup");const auto result=QJsonDocument::fromJson(bytes(profile+"/original-download-state-handback.json")).object();w::require(result.value("status")=="PASS_PUBLIC_STATE_PROPERTY_HANDBACK"&&result.value("hash")==stem&&result.value("selected_sid")==receipt.value("selected_sid")&&result.value("cache_after")=="4294967298"&&result.value("state_after_sha256").toString().toLower()==digest(bytes(profile+"/active/"+stem+".dat"))&&result.value("state_before_sha256").toString().toLower()==digest(QByteArray::fromBase64(receipt.value("state_before_base64").toString().toLatin1())),"Missing public Original handback proof");
  }{auto probe=storage::ProfileLease::acquire(profile.toStdString());w::require(bool(probe),"Readback retained profile aliases");}
  std::puts("PASS_NATIVE_PUBLIC_STATE_HANDBACK_RETURN");return 0;
}
#endif

class SubscriptionAcquisitionBridgeTests final:public QObject {
 Q_OBJECT
private slots:
 void emptyRssCategoryUsesAnEphemeralSocketAndHonorsRecovery(){
  QTemporaryDir area;
  QVERIFY(area.isValid());
  auto lease=storage::ProfileLease::acquire(area.path().toStdString());
  QVERIFY(lease);
  const auto defaults=app::readLocalRssSettings(*lease);
  QVERIFY(defaults&&!defaults->enabled);
  QVERIFY(storage::ConfigFile::createMissing(*lease,"biglybt.config",
      f::dictionary({{"Plugin.azintrss.Enable",f::integer(1)},
          {"PluginInfo.azintrss.enabled",f::integer(0)}}).toStdString()));
  const auto disabled=app::readLocalRssSettings(*lease);
  QVERIFY(!disabled&&disabled.error().code==storage::ErrorCode::Unsupported);
  const auto category=f::dictionary({{"name",w::b("__all__")},{"attr",f::dictionary({{"at_rss_gen",w::b("true")}})}});
  QVERIFY(storage::ConfigFile::createMissing(*lease,"categories.config",f::dictionary({{"categories","l"+category+"e"}}).toStdString()));
  app::LocalRssPublisher publisher(*lease,1,[]() -> search::SavedSubscriptionService& {
    throw std::logic_error("Subscription history is unused in this fixture");
  });
  QVERIFY(publisher.start(0));
  app::LocalRssSettings settings;
  settings.enabled=true;
  settings.port=publisher.port();
  auto request=[&]{
    QTcpSocket socket;
    QObject::connect(&socket,&QTcpSocket::connected,&socket,[&]{
      socket.write("GET /categories/__all__ HTTP/1.1\r\nHost: localhost:"+QByteArray::number(settings.port)+"\r\n\r\n");
    });
    QByteArray response;
    QObject::connect(&socket,&QTcpSocket::readyRead,&socket,[&]{response+=socket.readAll();});
    socket.connectToHost(QHostAddress::LocalHost,settings.port);
    QElapsedTimer timer;
    timer.start();
    while(socket.state()!=QAbstractSocket::UnconnectedState&&timer.elapsed()<5000){
      publisher.poll(settings,{});
      QTest::qWait(5);
    }
    return response;
  };
  const auto empty=request();
  QVERIFY2(empty.startsWith("HTTP/1.1 200 OK"),empty.constData());
  QVERIFY(!empty.contains("<item>"));
  QVERIFY(!QFile::exists(area.filePath("downloads.config")));
  w::write(area.filePath("BiglyBTC.category-delete.config"),"de");
  QVERIFY(request().startsWith("HTTP/1.1 503 Service Unavailable"));
 }
 void rssPublisherCompatibleSettings(){
  QTemporaryDir area;
  QVERIFY(area.isValid());
  auto lease=storage::ProfileLease::acquire(area.path().toStdString());
  QVERIFY(lease);
  const auto file=area.filePath("biglybt.config");
  const auto legacy=f::dictionary({{"Plugin.default.device.rss.enable","i1e"},
      {"Plugin.default.device.rss.localonly","i0e"},{"Plugin.default.device.rss.port","i7200e"}});
  w::write(file,legacy);
  auto settings=app::readLocalRssSettings(*lease);
  QVERIFY(settings&&settings->enabled&&settings->port==7200);
  auto migrated=core::Document::parse(legacy.toStdString());
  QVERIFY(migrated&&migrated->replaceValue("rss.internal.migrated","i1e"));
  QVERIFY(migrated->replaceValue("rss.internal.config.port","i7201e"));
  w::write(file,QByteArray::fromStdString(migrated->serialize()));
  settings=app::readLocalRssSettings(*lease);
  QVERIFY(settings&&settings->enabled&&settings->port==7201);
  QVERIFY(migrated->replaceValue("rss.internal.config.access","5:other"));
  w::write(file,QByteArray::fromStdString(migrated->serialize()));
  settings=app::readLocalRssSettings(*lease);
  QVERIFY(!settings&&settings.error().code==storage::ErrorCode::Unsupported);
  QVERIFY(migrated->replaceValue("rss.internal.config.port","3:bad"));
  w::write(file,QByteArray::fromStdString(migrated->serialize()));
  settings=app::readLocalRssSettings(*lease);
  QVERIFY(!settings&&settings.error().code==storage::ErrorCode::InvalidFormat);
  QVERIFY(migrated->replaceValue("Plugin.default.device.rss.enable","3:bad"));
  QVERIFY(migrated->replaceValue("Plugin.azintrss.Enable","i1e"));
  QVERIFY(migrated->replaceValue("Plugin.azintrss.Access","5:local"));
  QVERIFY(migrated->replaceValue("Plugin.azintrss.Port","i7202e"));
  w::write(file,QByteArray::fromStdString(migrated->serialize()));
  settings=app::readLocalRssSettings(*lease);
  QVERIFY(settings&&settings->enabled&&settings->port==7202);
 }
 void publishesCurrentProfileFeedsOnLoopback(){
  w::Server origin;
  f::Profile area(origin.url());
  prepare(area,origin.url("/owned.torrent"),false,false,"Public");
  const auto publicDownload=existingStopped(area,destination(area),0);
  const auto privatePath=area.root.filePath("private-payload");
  QVERIFY(QDir().mkpath(privatePath));
  const auto privateDownload=existingStopped(area,privatePath,0,storage::TorrentIntakeNetwork::Public,metainfo(3));
  constexpr auto PublicId="MZS473EPET5GAO4UBR3NYAG2TYTAT4ZC";
  constexpr auto PrivateId="DRIH23RNXE2F7AJG4KHVFJ26UQSL5OP5";
  QCOMPARE(publicDownload.hash.hex(),std::string("6665CFEC8F24FA603B940C76DC00DA9E2609F322"));
  QCOMPARE(privateDownload.hash.hex(),std::string("1C507D6E2DB9345F8126E28F52A75EA424BEB9FD"));
  const auto thumbnail=QByteArray::fromBase64("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/lZkAAAAASUVORK5CYII=");
  auto publicState=core::Document::parse(bytes(publicDownload.statePath).toStdString());
  QVERIFY(publicState&&publicState->replaceValue("azureus_properties",f::dictionary(
      {{"Content",f::dictionary({{"Thumbnail",w::b(thumbnail)}})}}).toStdString()));
  const QByteArray udpTracker="udp://tracker.example:6969/announce";
  const QByteArray wsTracker="wss://tracker.example/announce";
  const QByteArray httpTracker="http://127.0.0.1:1/announce";
  const QByteArray httpSeed="http://seed.example/seed";
  const QByteArray webSeed="https://seed.example/torrent/";
  QVERIFY(publicState->replaceValue("announce",w::b("http://tracker.i2p./announce").toStdString()));
  QVERIFY(publicState->replaceValue("announce-list",("llel"+w::b(udpTracker)+w::b("udp://tracker.example/announce")
      +w::b("http://tracker.example:0/announce")+w::b("http://@tracker.example/announce")
      +w::b("https://user:password@tracker.example/announce")+w::b(httpTracker)+"el"
      +w::b("http://tracker.onion./announce")+"el"+w::b(wsTracker)+"ee").toStdString()));
  QVERIFY(publicState->replaceValue("httpseeds",("l"+w::b(httpSeed)+w::b(wsTracker)+"e").toStdString()));
  QVERIFY(publicState->replaceValue("url-list",("l"+w::b("file:///generated-private-path")+w::b(webSeed)+"e").toStdString()));
  w::write(publicDownload.statePath,QByteArray::fromStdString(publicState->serialize()));
  QTcpServer reservation;
  QVERIFY(reservation.listen(QHostAddress::LocalHost,0));
  auto port=reservation.serverPort();
  const auto initialPort=port;
  const auto path=area.path+"/biglybt.config";
  {
    auto lease=storage::ProfileLease::acquire(area.path.toStdString());
    QVERIFY(lease);
    auto settings=storage::ConfigFile::load(*lease,"biglybt.config");
    QVERIFY(settings);
    auto& document=settings->document();
    QVERIFY(document.replaceValue("Plugin.default.device.rss.enable","i1e"));
    QVERIFY(document.replaceValue("Plugin.default.device.rss.port",f::integer(port).toStdString()));
    QVERIFY(document.replaceValue("subscriptions.config.rss_enable","i1e"));
    QVERIFY(settings->save(*lease));
    const auto category=f::dictionary({{"name",w::b("__all__")},{"attr",f::dictionary({{"at_rss_gen",w::b("true")}})}});
    QVERIFY(storage::ConfigFile::createMissing(*lease,"categories.config",f::dictionary({{"categories","l"+category+"e"}}).toStdString()));
    const auto tag=f::dictionary({{"n",w::b("Generated feed tag")},{"c",f::dictionary({{"rss.enable","i1e"}})},
        {"o","l"+w::b(PublicId)+w::b(PrivateId)+"e"}});
    QVERIFY(storage::ConfigFile::createMissing(*lease,"tag.config",f::dictionary({{"3",f::dictionary({{"7",tag}})}}).toStdString()));
  }
  reservation.close();
  auto cachedResults=core::Document::parse(bytes(area.resultsPath).toStdString());
  QVERIFY(cachedResults&&cachedResults->find("results"));
  auto result=core::Document::parse(*core::encodeValue(cachedResults->find("results")->children.front()));
  QVERIFY(result&&result->find("result_json"));
  auto fields=QJsonDocument::fromJson(QByteArray::fromStdString(std::string(result->find("result_json")->bytes))).object();
  fields["n"]=QStringLiteral("Ow\vned");
  fields["dbl"]=QStringLiteral("");
  QVERIFY(result->replaceValue("result_json",w::b(QJsonDocument(fields).toJson(QJsonDocument::Compact)).toStdString()));
  QVERIFY(cachedResults->replaceValue("results","l"+result->serialize()+"e"));
  w::write(area.resultsPath,QByteArray::fromStdString(cachedResults->serialize()));
  auto subscriptions=core::Document::parse(area.configuration.toStdString());
  auto unsubscribed=core::Document::parse(area.metadataRow.toStdString());
  QVERIFY(subscriptions&&unsubscribed);
  QVERIFY(unsubscribed->replaceValue("name",w::b("Unsubscribed fixture").toStdString()));
  QVERIFY(unsubscribed->replaceValue("public_key",w::b("other generated key").toStdString()));
  QVERIFY(unsubscribed->eraseValue("sin_details"));
  QVERIFY(unsubscribed->replaceValue("subscribed","i0e"));
  QVERIFY(subscriptions->replaceValue("subs","l"+area.metadataRow.toStdString()+unsubscribed->serialize()+"e"));
  w::write(area.path+"/subscriptions.config",QByteArray::fromStdString(subscriptions->serialize()));
  const auto results=bytes(area.resultsPath);
  app::SessionBridge bridge;
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  const auto config=bytes(path);

  auto request=[&](const QByteArray& target,const QByteArray& authority){
    QTcpSocket socket;
    QByteArray response;
    QObject::connect(&socket,&QTcpSocket::connected,&socket,[&]{
      socket.write("GET "+target+" HTTP/1.1\r\nHost: "+authority+"\r\nConnection: close\r\n\r\n");
    });
    QObject::connect(&socket,&QTcpSocket::readyRead,&socket,[&]{response+=socket.readAll();});
    socket.connectToHost(QHostAddress::LocalHost,port);
    QElapsedTimer deadline;
    deadline.start();
    while(socket.state()!=QAbstractSocket::UnconnectedState&&deadline.elapsed()<6000){QTest::qWait(10);}
    return response;
  };
  auto authority="127.0.0.1:"+QByteArray::number(port);
  QByteArray listing;
  const auto ready=[&]{listing=request("/subscriptions",authority);return listing.startsWith("HTTP/1.1 200 OK");};
  QTRY_VERIFY_WITH_TIMEOUT(ready(),7000);
  QVERIFY(!listing.contains("Unsubscribed fixture"));
  const QByteArray anchor="href=\"/subscriptions/";
  const auto begin=listing.indexOf(anchor);
  QVERIFY(begin>=0);
  const QByteArray feed="/subscriptions/"+listing.mid(begin+anchor.size(),16);
  QVERIFY(request(feed,"external.example").startsWith("HTTP/1.1 403 Forbidden"));
  const auto response=request(feed,authority);
  QVERIFY(response.startsWith("HTTP/1.1 200 OK"));
  const auto boundary=response.indexOf("\r\n\r\n");
  QVERIFY(boundary>0);
  QXmlStreamReader xml(response.sliced(boundary+4));
  bool item=false;
  bool title=false;
  bool link=false;
  while(!xml.atEnd()){
    xml.readNext();
    if(xml.isStartElement()&&xml.name()==u"item"){item=true;}
    if(item&&xml.isStartElement()&&xml.name()==u"title"){title=xml.readElementText()==u"Owned";}
    if(item&&xml.isStartElement()&&xml.name()==u"link"){link=xml.readElementText().endsWith(u"/owned.torrent");}
  }
  QVERIFY(!xml.hasError()&&item&&title&&link);
  const auto home=request("/",authority);
  for(const auto* expected:{"/categories","/subscriptions","/tags"}){QVERIFY(home.contains(expected));}
  for(const auto* target:{"/categories/__all__","/tags/3-7"}){
    const auto feedResponse=request(target,authority);
    QVERIFY2(feedResponse.startsWith("HTTP/1.1 200 OK"),feedResponse.constData());
    QVERIFY(feedResponse.contains(QByteArray("magnet:?xt=urn:btih:")+PublicId));
    QVERIFY(!feedResponse.contains(PrivateId));
    QXmlStreamReader reader(feedResponse.sliced(feedResponse.indexOf("\r\n\r\n")+4));
    bool localGuid=false;
    while(!reader.atEnd()){
      reader.readNext();
      if(reader.isStartElement()&&reader.name()==u"guid"){
        localGuid=reader.attributes().value(u"isPermaLink")==u"false";
      }
    }
    QVERIFY(!reader.hasError()&&localGuid);
  }
  for(const auto& target:{feed,QByteArray("/categories/__all__"),QByteArray("/tags/3-7")}){
    const auto jsonResponse=request(target+"?format=json",authority);
    QVERIFY2(jsonResponse.startsWith("HTTP/1.1 200 OK"),jsonResponse.constData());
    QVERIFY(jsonResponse.contains("Content-Type: application/json; charset=UTF-8"));
    const auto data=jsonResponse.sliced(jsonResponse.indexOf("\r\n\r\n")+4);
    const auto json=QJsonDocument::fromJson(data).object();
    QCOMPARE(json.value("xml-converter").toString(),QStringLiteral("BiglyBT"));
    const auto rss=json.value("rss").toObject();
    QCOMPARE(rss.value("version").toDouble(),2.0);
    const auto items=rss.value("channel").toObject().value("item");
    QVERIFY(items.isArray());
    QCOMPARE(items.toArray().size(),1);
    const auto item=items.toArray().first().toObject();
    if(target==feed){QCOMPARE(item.value("title").toString(),QStringLiteral("Owned"));}
    else{
      QCOMPARE(item.value("vuze:assethash").toString(),QString::fromLatin1(PublicId));
      QVERIFY(!data.contains(PrivateId));
    }
  }
  QVERIFY(request("/tags/3-999",authority).startsWith("HTTP/1.1 404 Not Found"));
  const auto torrentPath=QByteArray("/tags/GetTorrent?hash=")+PublicId;
  const auto imagePath=QByteArray("/tags/GetThumbnail?hash=")+PublicId;
  const auto torrent=request(torrentPath,authority);
  QVERIFY(torrent.startsWith("HTTP/1.1 200 OK")&&torrent.contains("Content-Type: application/x-bittorrent"));
  auto exported=core::Document::parse(torrent.sliced(torrent.indexOf("\r\n\r\n")+4).toStdString());
  QVERIFY(exported&&exported->find("info")&&!exported->find("azureus_properties")&&!exported->find("attributes"));
  QVERIFY(exported->find("announce")&&exported->find("announce-list")&&exported->find("url-list")&&exported->find("httpseeds"));
  QCOMPARE(exported->find("announce")->bytes,std::string_view(udpTracker.constData(),udpTracker.size()));
  QCOMPARE(*core::encodeValue(*exported->find("announce-list")),("ll"+w::b(udpTracker)+w::b(httpTracker)+"el"+w::b(wsTracker)+"ee").toStdString());
  QCOMPARE(*core::encodeValue(*exported->find("httpseeds")),("l"+w::b(httpSeed)+"e").toStdString());
  QCOMPARE(*core::encodeValue(*exported->find("url-list")),("l"+w::b(webSeed)+"e").toStdString());
  QCOMPARE(*core::encodeValue(*exported->find("info")),*core::encodeValue(*publicState->find("info")));
  const QByteArray routePrefix="https://tracker.example/";
  const auto largeUrl=w::b(routePrefix+QByteArray(4096-routePrefix.size(),'a'));
  const auto manyRoutes=largeUrl.repeated(2050);
  QVERIFY(manyRoutes.size()>8*1024*1024);
  for(const auto* field:{"announce-list","url-list"}){
    auto oversized=core::Document::parse(publicState->serialize(),storage::compatibleConfigLimits());
    QVERIFY(oversized);
    const auto routes=std::string_view(field)=="announce-list"?"ll"+manyRoutes+"ee":"l"+manyRoutes+"e";
    QVERIFY(oversized->replaceValue(field,routes.toStdString()));
    w::write(publicDownload.statePath,QByteArray::fromStdString(oversized->serialize()));
    QVERIFY(request(torrentPath,authority).startsWith("HTTP/1.1 503 Service Unavailable"));
  }
  w::write(publicDownload.statePath,QByteArray::fromStdString(publicState->serialize()));
  const auto image=request(imagePath,authority);
  QVERIFY(image.startsWith("HTTP/1.1 200 OK")&&image.contains("Content-Type: image/png"));
  QCOMPARE(image.sliced(image.indexOf("\r\n\r\n")+4),thumbnail);
  QVERIFY(request(QByteArray("/tags/GetTorrent?hash=")+PrivateId,authority).startsWith("HTTP/1.1 404 Not Found"));
  QCOMPARE(bytes(path),config);
  QSignalSpy edits(&bridge,&app::SessionBridge::manualTagCommandFinished);
  ui::ManualTagCommand edit;
  edit.session=sessions.front().front().toULongLong();
  edit.request=1;
  QVERIFY(bridge.manualTagCommand(edit));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&edits.size()==1,10000);
  const auto loaded=qvariant_cast<ui::ManualTagCommandPresentation>(edits.last().front());
  QVERIFY(loaded&&loaded->status==ui::ManualTagCommandStatus::Loaded&&loaded->writable);
  edit.request=2;
  edit.generation=loaded->generation;
  edit.kind=ui::ManualTagCommandKind::SetRssEnabled;
  edit.tagId=7;
  edit.rssEnabled=false;
  QVERIFY(bridge.manualTagCommand(edit));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&edits.size()==2,10000);
  const auto saved=qvariant_cast<ui::ManualTagCommandPresentation>(edits.last().front());
  QVERIFY(saved&&saved->status==ui::ManualTagCommandStatus::Saved);
  QVERIFY(request("/tags/3-7",authority).startsWith("HTTP/1.1 404 Not Found"));
  QVERIFY(request(torrentPath,authority).startsWith("HTTP/1.1 404 Not Found"));
  QVERIFY(request("/categories/__all__",authority).startsWith("HTTP/1.1 200 OK"));
  QSignalSpy categoryEdits(&bridge,&app::SessionBridge::categoryCommandFinished);
  ui::CategoryCommand categoryEdit;
  categoryEdit.session=edit.session;
  categoryEdit.request=1;
  QVERIFY(bridge.categoryCommand(categoryEdit));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&categoryEdits.size()==1,10000);
  const auto categoryLoaded=qvariant_cast<ui::CategoryCommandPresentation>(categoryEdits.last().front());
  QVERIFY(categoryLoaded&&categoryLoaded->status==ui::CategoryCommandStatus::Loaded&&categoryLoaded->writable);
  categoryEdit.request=2;
  categoryEdit.generation=categoryLoaded->generation;
  categoryEdit.kind=ui::CategoryCommandKind::SetRssEnabled;
  categoryEdit.name=QStringLiteral("__all__");
  categoryEdit.rssEnabled=false;
  QVERIFY(bridge.categoryCommand(categoryEdit));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&categoryEdits.size()==2,10000);
  const auto categorySaved=qvariant_cast<ui::CategoryCommandPresentation>(categoryEdits.last().front());
  QVERIFY(categorySaved&&categorySaved->status==ui::CategoryCommandStatus::Saved);
  QVERIFY(request("/categories/__all__",authority).startsWith("HTTP/1.1 404 Not Found"));
  QVERIFY(request(feed,authority).startsWith("HTTP/1.1 200 OK"));
  QCOMPARE(bytes(area.resultsPath),results);
  QCOMPARE(origin.connections,0);

  QSignalSpy options(&bridge,&app::SessionBridge::optionsReady),optionSaves(&bridge,&app::SessionBridge::optionsSaved);
  QVERIFY(bridge.loadOptions({edit.session,1}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&options.size()==1,10000);
  const auto settings=qvariant_cast<ui::OptionsPresentation>(options.last().front());
  QVERIFY(settings&&settings->snapshot);
  QVERIFY(reservation.listen(QHostAddress::LocalHost,0));
  const auto changedPort=reservation.serverPort();
  QVERIFY(changedPort!=initialPort);
  reservation.close();
  QVERIFY(bridge.saveOptions({edit.session,1,settings->revision,{{core::SettingId::RssPublishingPort,std::int64_t(changedPort)}}}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&optionSaves.size()==1,10000);
  const auto changed=qvariant_cast<ui::OptionsSavePresentation>(optionSaves.last().front());
  QVERIFY2(changed&&changed->saved&&changed->snapshot,changed?qPrintable(changed->failure):"Missing save result");
  // The stock preview SDK has no managed engine, so Options already reports a restart.
  QCOMPARE(changed->restartRequired,settings->restartRequired);
  port=changedPort;
  authority="127.0.0.1:"+QByteArray::number(port);
  const auto rebinding=[&]{return request(feed,authority).startsWith("HTTP/1.1 200 OK");};
  QTRY_VERIFY_WITH_TIMEOUT(rebinding(),7000);
  QVERIFY(reservation.listen(QHostAddress::LocalHost,initialPort));
  reservation.close();
  QVERIFY(bridge.saveOptions({edit.session,1,changed->snapshot->revision,{{core::SettingId::RssPublishingEnabled,false}}}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&optionSaves.size()==2,10000);
  const auto stopped=qvariant_cast<ui::OptionsSavePresentation>(optionSaves.last().front());
  QVERIFY2(stopped&&stopped->saved,stopped?qPrintable(stopped->failure):"Missing save result");
  QCOMPARE(stopped->restartRequired,settings->restartRequired);
  QTRY_VERIFY_WITH_TIMEOUT(reservation.isListening()||reservation.listen(QHostAddress::LocalHost,changedPort),5000);
  reservation.close();
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
  QVERIFY(request(feed,authority).isEmpty());
  QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void actualNormalStoppedImportAssociatesAndReadsWithoutStarting(){
  w::Server server;server.body=metainfo();f::Profile area(server.url());prepare(area,server.url("/owned.torrent?literal=1"),false,true);const auto body=bytes(area.bodyPath),beforeConfig=bytes(area.path+"/subscriptions.config");const auto save=destination(area);std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));ui::LibraryWindow window;wire(bridge,window);QSignalSpy notices(&bridge,&app::SessionBridge::messageReady);
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.count()==1,15000);QCOMPARE(made.load(),0);window.findChild<QAction*>("classic-subscriptions")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);QCOMPARE(made.load(),0);QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));
  const auto diagnostic=[&]{return QString("factories=%1 GETs=%2 packets=%3 message=%4").arg(made.load()).arg(server.requests.size()).arg(packets.size()).arg(packets.empty()?QString{}:last(packets)->message);};QTRY_VERIFY2_WITH_TIMEOUT(terminal(packets),qPrintable(diagnostic()),15000);QVERIFY2(last(packets)->state==ui::SubscriptionState::Ready,qPrintable(terminalDiagnostic(packets,made.load(),server,notices)));QVERIFY(last(packets)->committed);QCOMPARE(made.load(),1);QCOMPARE(server.requests.size(),qsizetype{1});QVERIFY(server.requests[0].startsWith("GET /owned.torrent?literal=1 HTTP/1.1\r\n"));QVERIFY(!server.requests[0].contains("info_hash="));
  const auto inventory=core::Document::parse(bytes(area.path+"/downloads.config").toStdString());QVERIFY(inventory);auto library=core::readLibrary(*inventory);QVERIFY(library&&library->downloads.size()==1);const auto& added=library->downloads.front();QVERIFY(added.hash&&!added.forceStart&&added.originalState==70&&added.downloaded==0);QCOMPARE(QString::fromStdString(added.saveDirectory),save);QVERIFY(QDir(save).entryList(QDir::AllEntries|QDir::NoDotAndDotDot).empty());
  const auto hash=QByteArray(reinterpret_cast<const char*>(added.hash->bytes().data()),static_cast<qsizetype>(added.hash->bytes().size()));const auto state=core::Document::parse(bytes(area.path+"/active/"+QString::fromLatin1(hash.toHex().toUpper())+".dat").toStdString());QVERIFY(state);const auto* attrs=state->find("attributes");QVERIFY(attrs&&attrs->find("scsrc")&&attrs->find("scrapecache"));QCOMPARE(attrs->find("scsrc")->integer,std::int64_t{1});QCOMPARE(attrs->find("scrapecache")->integer,std::int64_t{4294967298});QCOMPARE(attrs->find("networks")->children[0].bytes,std::string("Public"));const auto* callback=attrs->find("Plugin.<internal>.azsubs.subs_info");QVERIFY(callback&&callback->find("s")&&callback->find("s")->children.size()==1);QCOMPARE(callback->find("s")->children[0].bytes,area.shortId.toStdString());
  const auto history=core::readSavedDownloadHistory(bytes(area.path+"/dlhistorya.config").toStdString());QVERIFY(history&&history->records.size()==1&&history->records[0].hash==hash.toStdString());QCOMPARE(history->records[0].completeTime,std::int64_t{0});
  auto config=core::Document::parse(bytes(area.path+"/subscriptions.config").toStdString());auto prior=core::Document::parse(beforeConfig.toStdString());QVERIFY(config&&prior);const auto& row=config->find("subs")->children[0];QCOMPARE(row.find("assoc")->children.size(),std::size_t{1});QCOMPARE(row.find("assoc")->children[0].find("h")->bytes,hash.toStdString());QCOMPARE(row.find("history")->find("last_scan")->integer,prior->find("subs")->children[0].find("history")->find("last_scan")->integer);QCOMPARE(row.find("fixture_future")->bytes,std::string("preserve"));auto results=s::parseSubscriptionResults(bytes(area.resultsPath).toStdString());QVERIFY(results&&results->rows.size()==1&&results->rows[0].read&&!results->rows[0].deleted);QCOMPARE(bytes(area.bodyPath),body);absentIntent(area);
  QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));QVERIFY(server.failure.isEmpty());
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
  exportOriginalStateFixture(area,save,hash);
#endif
 }
 void subscriptionCategoryFillsOnlyUncategorizedTargets_data(){
  QTest::addColumn<int>("mode");
  QTest::newRow("fresh-creates-missing-definition")<<0;
  QTest::newRow("fresh-reuses-definition")<<1;
  QTest::newRow("existing-creates-missing-definition")<<2;
  QTest::newRow("existing-preserves-category")<<3;
  QTest::newRow("fresh-extends-existing-definitions")<<4;
 }
 void subscriptionCategoryFillsOnlyUncategorizedTargets(){
  QFETCH(int,mode);
  w::Server server;server.body=metainfo();
  f::Profile area(server.url());
  prepare(area,server.url("/owned.torrent"));
  f::configureCategory(area);
  const auto save=destination(area);
  const auto categoryFile=area.path+"/categories.config";
  const std::string display=mode==3?"Previously assigned":f::SubscriptionCategory.toStdString();
  const auto initialDefinitions=core::editSavedCategories("d6:future3:rawe",
      core::SavedCategoryCreate{mode==4?"Other definition":display});
  QVERIFY(initialDefinitions);
  const auto seeded=QByteArray::fromStdString(initialDefinitions->value.source->originalBytes());
  const bool haveDefinition=mode==1||mode==3||mode==4;
  if(haveDefinition){
    w::write(categoryFile,seeded);
    w::write(categoryFile+".bak","d6:future3:olde");
  }
  std::optional<ExistingFiles> existing;
  if(mode==2||mode==3){existing=existingStopped(area,save,0);}
  if(mode==3){
    auto lease=storage::ProfileLease::acquire(area.path.toStdString());
    QVERIFY(lease);
    auto categories=storage::CategoryStore::open(*lease);
    QVERIFY(categories);
    const auto snapshot=(*categories)->snapshot();
    QVERIFY(snapshot);
    const auto target=(*categories)->readTarget(*snapshot,existing->hash);
    QVERIFY(target);
    QVERIFY((*categories)->assign(*snapshot,*target,display));
  }

  std::atomic<int> made{0};
  app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),
      catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),
      notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed),
      categories(&bridge,&app::SessionBridge::categoryCommandFinished);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  const auto session=sessions.front().front().toULongLong();
  ui::CategoryCommand categoryCommand;
  categoryCommand.session=session;categoryCommand.request=1;
  QVERIFY(bridge.categoryCommand(categoryCommand));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&categories.size()==1,5000);
  QVERIFY(bridge.subscriptionCatalog({session,1,1}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&catalogs.size()==1,10000);
  QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));
  QTRY_VERIFY2_WITH_TIMEOUT(terminal(packets),qPrintable(terminalDiagnostic(packets,made.load(),server,notices)),15000);
  QVERIFY2(last(packets)->state==ui::SubscriptionState::Ready,qPrintable(terminalDiagnostic(packets,made.load(),server,notices)));
  QVERIFY(last(packets)->committed);
  QCOMPARE(made.load(),1);
  const auto inventory=core::Document::parse(bytes(area.path+"/downloads.config").toStdString());
  QVERIFY(inventory);
  const auto library=core::readLibrary(*inventory);
  QVERIFY(library&&library->downloads.size()==1&&library->downloads.front().hash);
  if(existing){
    QCOMPARE(bytes(area.path+"/downloads.config"),existing->inventory);
    QCOMPARE(bytes(existing->archivePath),existing->archive);
  }
  const auto definitions=bytes(categoryFile);
  if(haveDefinition){
    QCOMPARE(bytes(categoryFile+".bak"),QByteArray("d6:future3:olde"));
    if(mode==4){
      const auto extended=core::editSavedCategories(seeded.toStdString(),core::SavedCategoryCreate{display});
      QVERIFY(extended&&extended->changed);
      QCOMPARE(definitions.toStdString(),extended->value.source->originalBytes());
    }else{QCOMPARE(definitions,seeded);}
  }else{
    QVERIFY(!QFile::exists(categoryFile+".bak"));
  }
  const auto key=QString::fromStdString(library->downloads.front().hash->hex());
  const auto assignment=core::readSavedCategoryAssignment(definitions.toStdString(),
      bytes(area.path+"/active/"+key+".dat").toStdString());
  QVERIFY(assignment&&assignment->resolved&&assignment->declaredName==display);
  categoryCommand.request=2;
  QVERIFY(bridge.categoryCommand(categoryCommand));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&categories.size()==2,5000);
  const auto displayed=qvariant_cast<ui::CategoryCommandPresentation>(categories.last().front());
  QVERIFY(displayed&&displayed->status==ui::CategoryCommandStatus::Loaded&&displayed->categories);
  QCOMPARE(std::ranges::count_if(displayed->categories->categories,[](const auto& value){
    return value.kind==core::SavedCategoryKind::User;
  }),mode==4?2:1);
  const auto results=s::parseSubscriptionResults(bytes(area.resultsPath).toStdString());
  QVERIFY(results&&results->rows.size()==1&&results->rows.front().read);
  QVERIFY(!QFile::exists(categoryFile+".new"));
  absentIntent(area);
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
  QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void stoppedI2pResultUsesSavedProxyAndNetwork_data(){
  QTest::addColumn<QString>("existingNetwork");
  QTest::addColumn<bool>("privateSession");
  QTest::addColumn<bool>("privateTorrent");
  QTest::addColumn<int>("versioned");
  QTest::newRow("fresh")<<QString{}<<false<<false<<-1;
  QTest::newRow("fresh-private-v1-on-i2p")<<QString{}<<false<<true<<-1;
  QTest::newRow("existing-i2p")<<QString("I2P")<<false<<false<<-1;
  QTest::newRow("existing-private-v1-on-i2p")<<QString("I2P")<<false<<true<<-1;
  for(std::size_t i=0;i<subscription_versioned_fixture::Torrents.size();++i){
    const auto& fixture=subscription_versioned_fixture::Torrents.at(i);
    QTest::newRow(qPrintable(QString("reject-")+fixture.name))<<QString{}<<false<<false<<int(i);
  }
  QTest::newRow("reject-existing-public")<<QString("Public")<<false<<false<<-1;
#if BIGLYBTC_HOST_I2P_OWNER
  QTest::newRow("active-private-owner")<<QString{}<<true<<false<<-1;
  QTest::newRow("existing-private-v1-with-active-i2p-owner")<<QString("I2P")<<true<<true<<-1;
#endif
 }
 void subscriptionTagLookupUsesSavedUidAndMembership_data(){
  QTest::addColumn<int>("mode");
  QTest::newRow("missing-tag-file")<<0;
  QTest::newRow("missing-tag-id")<<1;
  QTest::newRow("existing-member")<<2;
  QTest::newRow("assign-fresh-torrent")<<3;
  QTest::newRow("disabled-tag-manager")<<4;
  QTest::newRow("different-tag-type-same-id")<<5;
  QTest::newRow("tag-write-in-progress")<<6;
  QTest::newRow("replace-stale-member-and-queue-download")<<7;
  QTest::newRow("assign-existing-stopped-torrent")<<8;
  QTest::newRow("assignment-action-needs-executor")<<9;
  QTest::newRow("start-tag-queues-fresh-torrent")<<10;
  QTest::newRow("force-tag-starts-existing-torrent")<<11;
  QTest::newRow("resume-tag-clears-fresh-auto-pause")<<12;
  QTest::newRow("pause-tag-sees-stopped-torrent")<<13;
#ifndef _WIN32
  QTest::newRow("force-tag-retains-existing-inventory-access-mode")<<14;
#endif
  QTest::newRow("fresh-manual-pause-without-tag")<<15;
  QTest::newRow("fresh-manual-pause-with-stop-tag")<<16;
  QTest::newRow("manual-pause-uses-java-int-width")<<17;
  QTest::newRow("stale-member-with-unsupported-action")<<18;
 }
 void subscriptionTagLookupUsesSavedUidAndMembership(){
  QFETCH(int,mode);
  w::Server server;server.body=metainfo();
  f::Profile area(server.url());
  prepare(area,server.url("/owned.torrent"));
  const auto save=destination(area);
  const auto uid=(std::int64_t{mode==5?2:3}<<32)|7;
  const bool configuredTag=mode!=15&&mode!=17;
  if(configuredTag){f::configureTag(area,uid);}
  if(mode==4||mode==12||(mode>=15&&mode<=17)){
    auto lease=storage::ProfileLease::acquire(area.path.toStdString());
    QVERIFY(lease);
    auto settings=storage::ConfigFile::load(*lease,"biglybt.config");
    QVERIFY(settings&&settings->document().replaceValue(
        mode==4?"tagmanager.enable":"Default Start Torrents Stopped Auto Pause",
        mode==4?"i0e":mode==17?"i4294967296e":"i1e")
        &&settings->save(*lease));
  }
  const auto tagPath=area.path+"/tag.config";
  const bool forceTag=mode==11||mode==14;
  if(mode==8||forceTag){(void)existingStopped(area,save,0);}
#ifndef _WIN32
  const auto inventoryPath=QFile::encodeName(area.path+"/downloads.config");
  struct stat inventoryBefore{};
  if(mode==14){
    QCOMPARE(::chmod(inventoryPath.constData(),02640),0);
    QCOMPARE(::stat(inventoryPath.constData(),&inventoryBefore),0);
    QCOMPARE(inventoryBefore.st_mode&07777,mode_t{02640});
  }
#endif
  QByteArray tags;
  if(mode!=0&&configuredTag){
    const std::map<int,QByteArray> configured{{7,"d4:pp.2i1ee"},{9,"d7:pp.1024i1ee"},{10,"d4:pp.2i1ee"},
        {11,"d4:pp.8i1ee"},{12,"d6:pp.128i1ee"},{13,"d5:pp.64i1ee"},{14,"d4:pp.8i1ee"},{16,"d4:pp.4i1ee"},{18,"d7:pp.1024i1ee"}};
    tags=mode==1?f::dictionary({{"3",f::dictionary({{"8",f::dictionary({{"n",w::b("Feed tag")},{"o","le"}})}})}})
        :f::subscriptionTagDefinition(configured.contains(mode)?configured.at(mode):"d6:rl.fpsi1ee");
    if(mode==2||mode==7||mode==18){
      if(mode==2){(void)existingStopped(area,save,0);}
      const auto input=area.root.filePath("tagged-input.torrent");
      w::write(input,metainfo());
      const auto torrent=storage::inspectTorrentIntake(input.toStdString());
      QVERIFY(torrent);
      const auto included=core::editSavedDownloadTags(tags.toStdString(),
          core::SavedTagAddMember{7,torrent->hash(),123});
      QVERIFY(included&&included->changed);
      tags=QByteArray::fromStdString(included->value.source->originalBytes());
      if(mode==7){
        const auto other=core::editSavedDownloadTags(tags.toStdString(),
            core::SavedTagAddMember{8,torrent->hash(),234});
        QVERIFY(other&&other->changed);
        tags=QByteArray::fromStdString(other->value.source->originalBytes());
      }
    }
    w::write(tagPath,tags);
    w::write(tagPath+".bak","de");
#ifndef _WIN32
    if(mode==3){
      QVERIFY(QFile::setPermissions(tagPath,QFileDevice::ReadOwner|QFileDevice::WriteOwner
          |QFileDevice::ReadGroup|QFileDevice::WriteGroup));
    }
#endif
  }
  if(mode==6){w::write(tagPath+".saving","de");}
  const auto before=bytes(area.path+"/downloads.config");
  const auto resultsBefore=bytes(area.resultsPath);

  std::atomic<int> made{0};
  app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),
      catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),
      notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed),
      tagCommands(&bridge,&app::SessionBridge::manualTagCommandFinished);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  const auto session=sessions.front().front().toULongLong();
  const auto tagResult=[&]{return qvariant_cast<ui::ManualTagCommandPresentation>(tagCommands.last().front());};
  ui::ManualTagCommand tagCommand;
  tagCommand.session=session;
  std::optional<qint32> retiredTag;
  if(mode==8){
    tagCommand.request=1;
    QVERIFY(bridge.manualTagCommand(tagCommand));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&tagCommands.size()==1,5000);
    tagCommand.request=2;tagCommand.generation=tagResult()->generation;
    tagCommand.kind=ui::ManualTagCommandKind::Create;tagCommand.name="Temporary";
    QVERIFY(bridge.manualTagCommand(tagCommand));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&tagCommands.size()==2,5000);
    retiredTag=tagResult()->createdId;
    QVERIFY(retiredTag);
    tagCommand.request=3;tagCommand.generation=tagResult()->generation;
    tagCommand.kind=ui::ManualTagCommandKind::Remove;tagCommand.tagId=*retiredTag;
    QVERIFY(bridge.manualTagCommand(tagCommand));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&tagCommands.size()==3,5000);
    QVERIFY(tagResult()->changed);
    tags=bytes(tagPath);
  }
  QVERIFY(bridge.subscriptionCatalog({session,1,1}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&catalogs.size()==1,10000);
  QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));
  QTRY_VERIFY2_WITH_TIMEOUT(terminal(packets),qPrintable(terminalDiagnostic(packets,made.load(),server,notices)),15000);
  const bool assigned=mode==3||mode==7||mode==8||(mode>=10&&mode<=16&&configuredTag);
  const bool accepted=mode<=4||assigned||!configuredTag;
  std::optional<core::TorrentHash> hash;
  QVERIFY2(last(packets)->state==(accepted?ui::SubscriptionState::Ready:ui::SubscriptionState::Rejected),
      qPrintable(terminalDiagnostic(packets,made.load(),server,notices)));
  QCOMPARE(last(packets)->committed,accepted);
  if(accepted){
    const auto inventory=core::Document::parse(bytes(area.path+"/downloads.config").toStdString());
    QVERIFY(inventory);
    const auto library=core::readLibrary(*inventory);
    QVERIFY(library&&library->downloads.size()==1&&library->downloads.front().hash);
    hash=library->downloads.front().hash;
    if(mode==7||mode>=10){
      QCOMPARE(library->downloads.front().originalState,std::int64_t{forceTag?0:(mode==13||mode>=15)?70:75});
      QCOMPARE(library->downloads.front().forceStart,forceTag);
      const bool expectedPaused=mode==15||mode==16;
      QCOMPARE(library->paused.size(),std::size_t{expectedPaused?1U:0U});
      if(expectedPaused){
        QCOMPARE(library->paused.front().hash,*hash);
        QVERIFY(!library->paused.front().forceStart);
        QCOMPARE(library->paused.front().owner,std::int64_t{1});
      }
    }
  }
#ifndef _WIN32
  if(mode==14){
    struct stat inventoryAfter{};
    QCOMPARE(::stat(inventoryPath.constData(),&inventoryAfter),0);
    QCOMPARE(inventoryAfter.st_mode&0777,mode_t{0640});
    QCOMPARE(inventoryAfter.st_gid,inventoryBefore.st_gid);
  }
#endif
  const auto results=s::parseSubscriptionResults(bytes(area.resultsPath).toStdString());
  QVERIFY(results&&results->rows.size()==1);
  QCOMPARE(results->rows.front().read,accepted);
  if(!accepted||mode==2||mode==8){QCOMPARE(bytes(area.path+"/downloads.config"),before);}
  if(!accepted){QCOMPARE(bytes(area.resultsPath),resultsBefore);}
  if(mode==0||!configuredTag){
    QVERIFY(!QFile::exists(tagPath));
    QVERIFY(!QFile::exists(tagPath+".bak"));
  }else if(assigned){
    const auto saved=core::readSavedDownloadTags(bytes(tagPath).toStdString());
    QVERIFY(saved&&saved->tags.size()==2);
    const auto* selected=saved->source->find("3")->find("7");
    QVERIFY(selected&&selected->find("p")&&selected->find("p")->children.size()==1);
    const auto* time=selected->find("p")->children.front().find("a");
    QVERIFY(time&&time->integer>0);
    auto base=tags.toStdString();
    if(mode==7){
      QVERIFY(time->integer>123);
      const auto removed=core::editSavedDownloadTags(base,core::SavedTagRetireSubject{*hash});
      QVERIFY(removed&&removed->changed);
      base=removed->value.source->originalBytes();
    }
    const auto expected=core::editSavedDownloadTags(base,core::SavedTagAddMember{7,*hash,time->integer});
    QVERIFY(expected&&expected->changed);
    QCOMPARE(saved->source->originalBytes(),expected->value.source->originalBytes());
    QCOMPARE(bytes(tagPath+".bak"),tags);
    QVERIFY(!QFile::exists(tagPath+".saving"));
    if(retiredTag){
      tagCommand.request=4;tagCommand.kind=ui::ManualTagCommandKind::Reload;
      QVERIFY(bridge.manualTagCommand(tagCommand));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&tagCommands.size()==4,5000);
      tagCommand.request=5;tagCommand.generation=tagResult()->generation;
      tagCommand.kind=ui::ManualTagCommandKind::Create;tagCommand.name="After subscription";
      QVERIFY(bridge.manualTagCommand(tagCommand));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&tagCommands.size()==5,5000);
      QCOMPARE(tagResult()->createdId,std::optional<qint32>{*retiredTag+1});
    }
  }else{
    QCOMPARE(bytes(tagPath),tags);
    QCOMPARE(bytes(tagPath+".bak"),QByteArray("de"));
  }
  absentIntent(area);
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
 }
 void stoppedI2pResultUsesSavedProxyAndNetwork(){
  QFETCH(QString,existingNetwork);QFETCH(bool,privateSession);QFETCH(bool,privateTorrent);QFETCH(int,versioned);
  w::Server proxy;
  proxy.body=versioned<0?metainfo(privateTorrent?3:0)
      :subscription_versioned_fixture::Torrents.at(static_cast<std::size_t>(versioned)).metadata;
  f::Profile area("http://feeds.i2p/subscription.xml",nullptr,false,{},true,privateTorrent);
  w::configureI2pProxy(area.path,proxy.serverPort());
  const auto url="http://files.i2p:"+std::to_string(proxy.serverPort())+"/owned.torrent";
  prepare(area,"i2p:"+url,false,false,"I2P");
  const auto save=destination(area);
  std::optional<ExistingFiles> existing;
  if(!existingNetwork.isEmpty()){
    const auto network=existingNetwork=="I2P"?storage::TorrentIntakeNetwork::I2p:storage::TorrentIntakeNetwork::Public;
    existing=existingStopped(area,save,0,network,proxy.body);
  }
  const auto beforeResults=bytes(area.resultsPath),beforeConfig=bytes(area.path+"/subscriptions.config");
  const auto initialInventory=bytes(area.path+"/downloads.config");
  QTcpServer router;
  unsigned routerConnections=0;
  std::optional<app::I2pServiceOptions> options;
  std::optional<core::TorrentHash> neighbor;
  if(privateSession){
    QVERIFY(QFile::setPermissions(area.path,QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner));
    QVERIFY(router.listen(QHostAddress::LocalHost,0));
    QObject::connect(&router,&QTcpServer::newConnection,&router,[&]{
      while(router.hasPendingConnections()){
        ++routerConnections;
        router.nextPendingConnection()->setReadBufferSize(4096);
      }
    });
    options.emplace();
    options->routerPort=router.serverPort();
    auto held=storage::ProfileLease::acquire(area.path.toStdString());
    QVERIFY(held);
    auto settings=storage::ConfigFile::load(*held,"biglybt.config");
    QVERIFY(settings);
    for(const auto* key:{"PluginInfo.azneti2phelper.enabled","Plugin.azneti2phelper.enable","Plugin.azneti2phelper.azi2phelper.pure.enabled"}){
      QVERIFY(settings->document().replaceValue(key,"i1e"));
    }
    QVERIFY(settings->document().replaceValue("tagmanager.enable","i0e"));
    QVERIFY(settings->save(*held));
    const auto input=area.root.filePath("neighbor.torrent");
    const auto info=f::dictionary({{"length",f::integer(1)},{"name",w::b("Neighbor")},
        {"piece length",f::integer(16384)},{"pieces",w::b(QByteArray(20,'y'))}});
    w::write(input,f::dictionary({{"announce",w::b("http://"+QByteArray(52,'a')+".b32.i2p:80/announce")},{"info",info}}));
    const auto imported=storage::importTorrent(*held,input.toStdString(),save.toStdString(),true,nullptr,false,storage::TorrentIntakeNetwork::I2p);
    QVERIFY2(imported,imported?"":imported.error().message.c_str());
    const auto queued=storage::applyLibraryCommand(*held,*imported,core::DownloadAction::Queue,{});
    QVERIFY2(queued,queued?"":queued.error().message.c_str());
    neighbor=*imported;
  }
  app::SessionBridge bridge(nullptr,{},{},{},options);
  ui::LibraryWindow window;wire(bridge,window);
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),notices(&bridge,&app::SessionBridge::messageReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  ui::I2pPresentation i2p;
  QObject::connect(&bridge,&app::SessionBridge::i2pReady,&bridge,[&](ui::I2pPresentation value){i2p=std::move(value);});
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  std::optional<ui::I2pTorrentPacket> priorAdmission;
  if(privateSession){
    const auto diagnostic=[&]{
      return QString("I2P owner %1, rows %2, router connections %3. %4")
          .arg(i2p?i2p->state:QString{},QString::number(i2p?i2p->torrents.size():0),
              QString::number(routerConnections),i2p?i2p->failure:QString{});
    };
    QTRY_VERIFY2_WITH_TIMEOUT(i2p&&i2p->torrents.size()==1&&i2p->torrents.front().admission,qPrintable(diagnostic()),10000);
    priorAdmission=i2p->torrents.front();
    QCOMPARE(priorAdmission->hash,QString::fromStdString(neighbor->hex()));
  }
  window.findChild<QAction*>("classic-subscriptions")->trigger();
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);
  const auto beforeInventory=existing
      ?privateSession?bytes(area.path+"/downloads.config"):existing->inventory
      :QByteArray{};
  QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));
  QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);
  QCOMPARE(proxy.requests.size(),qsizetype{1});
  QVERIFY(proxy.requests.front().startsWith(QByteArray::fromStdString("GET "+url+" HTTP/1.1\r\n")));
  QVERIFY(proxy.failure.isEmpty());
  if(existing){
    QCOMPARE(bytes(area.path+"/downloads.config"),beforeInventory);
    QCOMPARE(bytes(existing->archivePath),existing->archive);
  }
  if(existingNetwork=="Public"||versioned>=0){
    QCOMPARE(last(packets)->state,ui::SubscriptionState::Rejected);
    QVERIFY(!last(packets)->committed);
    if(existing){QCOMPARE(bytes(existing->statePath),existing->state);}
    else{QCOMPARE(bytes(area.path+"/downloads.config"),initialInventory);}
    QCOMPARE(bytes(area.resultsPath),beforeResults);
    QCOMPARE(bytes(area.path+"/subscriptions.config"),beforeConfig);
    absentIntent(area);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    return;
  }
  QVERIFY2(last(packets)->state==ui::SubscriptionState::Ready,qPrintable(terminalDiagnostic(packets,0,proxy,notices)));
  QVERIFY(last(packets)->committed);
  const auto inventory=core::Document::parse(bytes(area.path+"/downloads.config").toStdString());
  QVERIFY(inventory);
  const auto library=core::readLibrary(*inventory);
  QVERIFY(library&&library->downloads.size()==(privateSession?2U:1U));
  const auto addedIt=std::ranges::find_if(library->downloads,[&](const auto& row){return row.hash!=neighbor;});
  QVERIFY(addedIt!=library->downloads.end());
  const auto& added=*addedIt;
  QVERIFY(added.hash&&added.originalState==70&&!added.forceStart&&added.downloaded==0);
  const auto state=core::Document::parse(bytes(area.path+"/active/"+QString::fromStdString(added.hash->hex())+".dat").toStdString());
  QVERIFY(state&&state->find("attributes"));
  const auto* attributes=state->find("attributes");
  const auto* networks=attributes->find("networks"),*flags=attributes->find("flags");
  QVERIFY(networks&&networks->type==core::Node::Type::List&&networks->children.size()==1);
  QCOMPARE(networks->children.front().bytes,std::string("I2P"));
  QVERIFY(flags&&flags->type==core::Node::Type::Integer&&(flags->integer&0x1000)!=0);
  const auto* callback=attributes->find("Plugin.<internal>.azsubs.subs_info");
  QVERIFY(callback&&callback->find("s")&&callback->find("s")->children.size()==1);
  QCOMPARE(callback->find("s")->children.front().bytes,area.shortId.toStdString());
  const auto config=core::Document::parse(bytes(area.path+"/subscriptions.config").toStdString());
  QVERIFY(config&&config->find("subs"));
  const auto& subscription=config->find("subs")->children.front();
  const auto* associations=subscription.find(privateTorrent?"BiglyBTC.local.assoc":"assoc");
  QVERIFY(associations&&associations->children.size()==1);
  if(privateTorrent){QVERIFY(!subscription.find("assoc"));}
  const auto results=s::parseSubscriptionResults(bytes(area.resultsPath).toStdString());
  QVERIFY(results&&results->rows.size()==1&&results->rows.front().read);
  if(priorAdmission){
    const auto sequence=i2p?i2p->sequence:0;
    QTRY_VERIFY_WITH_TIMEOUT(i2p&&i2p->sequence>sequence&&i2p->torrents.size()==1,5000);
    const auto& current=i2p->torrents.front();
    QCOMPARE(current.hash,priorAdmission->hash);
    QCOMPARE(current.admission,priorAdmission->admission);
    QCOMPARE(current.generation,priorAdmission->generation);
    QVERIFY2(current.failure.isEmpty(),qPrintable(current.failure));
  }
  absentIntent(area);
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
  QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void cancelBeforeBodyCommitAndFreshAttemptRecovers(){
  w::Server server;server.body=metainfo();server.holdBody=true;f::Profile area(server.url());prepare(area,server.url("/owned.torrent"));const auto config=bytes(area.path+"/subscriptions.config"),results=bytes(area.resultsPath),inventory=bytes(area.path+"/downloads.config");
  const auto save=area.root.filePath(QStringLiteral("данные-下載"));
  QVERIFY(QDir().mkpath(save));
  std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));ui::LibraryWindow window;wire(bridge,window);QSignalSpy notices(&bridge,&app::SessionBridge::messageReady);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-subscriptions")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);auto first=command(catalogs,save);QVERIFY(bridge.subscriptionCommand(first));QTRY_COMPARE_WITH_TIMEOUT(server.bodyPrefixBytes,1,10000);first.receiver->request_stop();bridge.cancelSubscription(first.key);QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);QCOMPARE(last(packets)->state,ui::SubscriptionState::Cancelled);QVERIFY(!last(packets)->committed);QCOMPARE(bytes(area.path+"/downloads.config"),inventory);QCOMPARE(bytes(area.path+"/subscriptions.config"),config);QCOMPARE(bytes(area.resultsPath),results);absentIntent(area);
  server.release();server.holdBody=false;QVERIFY(bridge.subscriptionCommand(command(catalogs,save,101)));QTRY_VERIFY_WITH_TIMEOUT(terminal(packets)&&last(packets)->key.request!=first.key.request,15000);QVERIFY2(last(packets)->state==ui::SubscriptionState::Ready,qPrintable(terminalDiagnostic(packets,made.load(),server,notices)));QVERIFY(last(packets)->committed);QCOMPARE(made.load(),2);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));QVERIFY(server.failure.isEmpty());
  const auto saved=core::Document::parse(bytes(area.path+"/downloads.config").toStdString());
  QVERIFY(saved);
  const auto library=core::readLibrary(*saved);
  QVERIFY(library&&library->downloads.size()==1);
  QCOMPARE(QDir::fromNativeSeparators(QString::fromStdString(library->downloads.front().saveDirectory)),save);
 }
 void unsupportedMetainfoLeavesSourceAndInventoryUntouched_data(){QTest::addColumn<int>("mode");QTest::newRow("saved-hash-mismatch")<<3;}
 void unsupportedMetainfoLeavesSourceAndInventoryUntouched(){QFETCH(int,mode);w::Server server;server.body=metainfo(mode==3?0:mode);f::Profile area(server.url());prepare(area,server.url("/owned.torrent"),mode==3);const auto config=bytes(area.path+"/subscriptions.config"),results=bytes(area.resultsPath),inventory=bytes(area.path+"/downloads.config");const auto save=destination(area);std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));ui::LibraryWindow window;wire(bridge,window);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),closed(&bridge,&app::SessionBridge::sessionClosed);QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-subscriptions")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);QCOMPARE(last(packets)->state,ui::SubscriptionState::Rejected);QVERIFY(!last(packets)->committed);QCOMPARE(bytes(area.path+"/downloads.config"),inventory);QCOMPARE(bytes(area.path+"/subscriptions.config"),config);QCOMPARE(bytes(area.resultsPath),results);absentIntent(area);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));}
 void previewAndDetachedReceiverDoNotAcquire_data(){QTest::addColumn<int>("mode");QTest::newRow("preview-zero-factory")<<0;QTest::newRow("genuine-owner-other-result")<<1;QTest::newRow("genuine-owner-detached-receiver")<<2;}
 void previewAndDetachedReceiverDoNotAcquire(){QFETCH(int,mode);const bool preview=mode==0;w::Server server;server.body=metainfo();f::Profile area(server.url());prepare(area,server.url("/owned.torrent"));if(mode==1){auto values=core::Document::parse(bytes(area.resultsPath).toStdString());w::require(bool(values),"Private results missing");const auto* rows=values->find("results");auto original=core::encodeValue(rows->children[0]);w::require(bool(original),"Private result missing");auto second=core::Document::parse(*original);w::require(bool(second)&&bool(second->replaceValue("key",w::b(QByteArray(10,'q')).toStdString()))&&bool(values->replaceValue("results","l"+*original+second->serialize()+"e")),"Cannot save a second genuine unread result");w::write(area.resultsPath,QByteArray::fromStdString(values->serialize()));}const auto config=bytes(area.path+"/subscriptions.config"),results=bytes(area.resultsPath),inventory=bytes(area.path+"/downloads.config");const auto save=destination(area);std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made,mode==1?1:2));ui::LibraryWindow window;wire(bridge,window,preview);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),closed(&bridge,&app::SessionBridge::sessionClosed);QVERIFY(preview?bridge.open(area.path.toStdString(),0):bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-subscriptions")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),10000);QCOMPARE(last(packets)->state,ui::SubscriptionState::Rejected);QCOMPARE(made.load(),preview?0:1);QCOMPARE(server.connections,0);QCOMPARE(bytes(area.path+"/downloads.config"),inventory);QCOMPARE(bytes(area.path+"/subscriptions.config"),config);QCOMPARE(bytes(area.resultsPath),results);absentIntent(area);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));}
 void versionedSubscriptionKeepsOriginalKey_data(){
  QTest::addColumn<int>("kind");
  QTest::addColumn<int>("existingKind");
  QTest::addColumn<QString>("obstruction");
  for(std::size_t i=0;i<subscription_versioned_fixture::Torrents.size();++i){
    const auto& fixture=subscription_versioned_fixture::Torrents[i];
    QTest::newRow(qPrintable(QString("fresh-")+fixture.name))<<int(i)<<-1<<QString{};
    QTest::newRow(qPrintable(QString("existing-")+fixture.name))<<int(i)<<int(i)<<QString{};
  }
  QTest::newRow("hybrid-alternate-key-collision")<<2<<1<<QString{};
  QTest::newRow("v2-full-cache-key")<<0<<-1<<QString("cache-full-v2");
  QTest::newRow("hybrid-fresh-alternate-v1-cache-key")<<2<<-1<<QString("cache-v1");
  QTest::newRow("hybrid-fresh-alternate-v2-cache-key")<<1<<-1<<QString("cache-full-v2");
  QTest::newRow("hybrid-existing-alternate-v2-cache-key")<<1<<1<<QString("cache-full-v2");
  QTest::newRow("hybrid-fresh-alternate-v1-pending")<<2<<-1<<QString("magnet-v1");
  QTest::newRow("hybrid-fresh-alternate-v2-pending")<<1<<-1<<QString("magnet-full-v2");
  QTest::newRow("hybrid-existing-alternate-v2-pending")<<1<<1<<QString("magnet-full-v2");
#ifdef BIGLYBTC_EXPECT_QUALIFIED_ENGINE
  QTest::newRow("hybrid-fresh-alternate-v1-live-import")<<2<<-1<<QString("magnet-live-v1");
  QTest::newRow("hybrid-fresh-alternate-v2-live-import")<<1<<-1<<QString("magnet-live-full-v2");
#endif
  QTest::newRow("hybrid-disabled-i2p-magnet")<<2<<-1<<QString("magnet-disabled-v1");
  QTest::newRow("hybrid-alternate-pause-prefix")<<1<<-1<<QString("pause-full-v2");
  QTest::newRow("hybrid-v2-with-rss-sha1")<<2<<-1<<QString("rss-sha1");
  QTest::newRow("hybrid-v2-with-wrong-rss-sha1")<<2<<-1<<QString("rss-sha1-mismatch");
  QTest::newRow("pure-v2-prefix-is-not-rss-sha1")<<0<<-1<<QString("rss-pure-v2-prefix");
  QTest::newRow("full-already-associated-hybrid")<<2<<2<<QString("rss-capacity-associated");
  QTest::newRow("full-needs-new-hybrid-association")<<2<<-1<<QString("rss-capacity-new");
  QTest::newRow("unrelated-maggot-request")<<2<<-1<<QString("magnet-maggot-other-v1");
  QTest::newRow("matching-maggot-owner")<<2<<-1<<QString("magnet-maggot-matching-v1");
 }
 void versionedSubscriptionKeepsOriginalKey(){
  QFETCH(int,kind);
  QFETCH(int,existingKind);
  QFETCH(QString,obstruction);
  const bool existing=existingKind>=0;
  const auto& fixture=subscription_versioned_fixture::Torrents.at(static_cast<std::size_t>(kind));
  w::Server server;
  server.body=fixture.metadata;
  f::Profile area(server.url(),nullptr,false,{},false,true);
  prepare(area,server.url("/owned.torrent"),false,true,"Public");
  const auto save=destination(area);
  std::optional<ExistingFiles> prior;
  if(existing){
    const auto& previous=subscription_versioned_fixture::Torrents.at(static_cast<std::size_t>(existingKind));
    prior=existingStopped(area,save,0,storage::TorrentIntakeNetwork::Public,previous.metadata);
    QCOMPARE(prior->hash.hex(),std::string(previous.key));
  }
  if(obstruction.startsWith("rss-")){
    auto results=core::Document::parse(bytes(area.resultsPath).toStdString());
    QVERIFY(results&&results->find("results"));
    const auto& row=results->find("results")->children.front();
    auto document=core::Document::parse(*core::encodeValue(row));
    QVERIFY(document&&document->find("result_json"));
    auto object=QJsonDocument::fromJson(QByteArray::fromStdString(std::string(document->find("result_json")->bytes))).object();
    auto hash=QString("J73YSTWPEHX7UBFZAQWQKO7HL4JYQNNL");
    if(obstruction.endsWith("-mismatch")){hash=QString(32,'A');}
    if(kind==0){hash=QString("4LZBBGRVSUW57TSPMIGRP2LWIGPE27AJ");}
    object["h"]=hash;
    QVERIFY(document->replaceValue("result_json",w::b(QJsonDocument(object).toJson(QJsonDocument::Compact)).toStdString()));
    QVERIFY(results->replaceValue("results","l"+document->serialize()+"e"));
    w::write(area.resultsPath,QByteArray::fromStdString(results->serialize()));
  }
  const bool atCapacity=obstruction.startsWith("rss-capacity-");
  const bool alreadyAssociated=obstruction=="rss-capacity-associated";
  if(atCapacity){
    const auto path=area.path+"/subscriptions.config";
    auto config=core::Document::parse(bytes(path).toStdString());
    QVERIFY(config&&config->find("subs"));
    auto row=core::Document::parse(*core::encodeValue(config->find("subs")->children.front()));
    QVERIFY(row);
    QByteArray associations="l";
    for(int n=0;n<256;++n){
      QByteArray key(20,'q');key.front()=static_cast<char>(n);
      if(n==0&&alreadyAssociated){key=QByteArray::fromHex(fixture.key);}
      associations+=f::dictionary({{"h",w::b(key)},{"w",f::integer(123)}});
    }
    QVERIFY(row->replaceValue("assoc",(associations+'e').toStdString())&&config->replaceValue("subs","l"+row->serialize()+"e"));
    w::write(path,QByteArray::fromStdString(config->serialize()));
  }
  QByteArray alternate;
  if(!obstruction.isEmpty()&&!obstruction.startsWith("rss-")){
    const auto document=core::Document::parse(fixture.metadata.toStdString());
    QVERIFY(document);
    auto info=storage::originalTorrentInfoSubject(*document);
    QVERIFY(info);
    const auto algorithm=obstruction.endsWith("-v1")?QCryptographicHash::Sha1:QCryptographicHash::Sha256;
    alternate=QCryptographicHash::hash(QByteArrayView(info->data(),qsizetype(info->size())),algorithm);
  }
  const auto cachePath=area.path+"/active/cache.dat";
  const bool cacheObstruction=obstruction.startsWith("cache-");
  if(cacheObstruction){
    QVERIFY(QDir().mkpath(area.path+"/active"));
    const auto empty=QByteArray::fromHex("1f8b08000000000002ff4b4905008b29907d02000000");
    auto cache=storage::EncodedDocument::parse(empty.toStdString());
    QVERIFY(cache&&cache->compressed());
    QVERIFY(cache->replaceValue("state",("ld4:hash"+w::b(alternate)+"ee").toStdString()));
    auto encoded=cache->serialize();
    QVERIFY(encoded);
    w::write(cachePath,QByteArray::fromStdString(*encoded));
  }
  if(obstruction.startsWith("pause-")){
    alternate.back()=static_cast<char>(alternate.back()^1);
    const auto path=area.path+"/downloads.config";
    auto inventory=core::Document::parse(bytes(path).toStdString());
    QVERIFY(inventory&&inventory->replaceValue("pause_data",("l"+w::b(alternate)+"e").toStdString()));
    w::write(path,QByteArray::fromStdString(inventory->serialize()));
  }
  const bool pendingMagnet=obstruction.startsWith("magnet-");
  const bool liveMagnet=obstruction.startsWith("magnet-live-");
  const bool maggot=obstruction.startsWith("magnet-maggot-");
  const bool unrelatedMaggot=obstruction=="magnet-maggot-other-v1";
  const bool i2pMagnet=maggot||obstruction.startsWith("magnet-disabled-");
  if(unrelatedMaggot){alternate.back()=static_cast<char>(alternate.back()^1);}
  const auto magnetUri=[&]{
    const auto prefix=obstruction.endsWith("-v1")?QString("magnet:?xt=urn:btih:"):QString("magnet:?xt=urn:btmh:1220");
    return prefix+QString::fromLatin1(alternate.toHex());
  };
  QString pendingHash;
  if(pendingMagnet){
    // Public recovery loads this saved intent in both builds. The qualified
    // runtime also exercises the desktop import command in separate rows.
    const engine::NetworkPolicy policy;
    const auto network=i2pMagnet?engine::MagnetNetwork::I2p:engine::MagnetNetwork::Public;
    const auto uri=i2pMagnet?magnetUri()+"&net=I2P":magnetUri();
    auto parsed=engine::parseMagnetIntent(uri.toStdString(),save.toStdString(),true,policy,network);
    QVERIFY(parsed);
    pendingHash=QString::fromStdString(parsed->hash.hex());
    if(!liveMagnet){
      auto lease=storage::ProfileLease::acquire(area.path.toStdString());
      QVERIFY(lease&&engine::queuePendingMagnet(*lease,*parsed,policy,network));
      if(i2pMagnet){
        auto config=storage::ConfigFile::load(*lease,"biglybt.config");
        QVERIFY(config&&config->document().replaceValue("Plugin.Magnet URI Handler.MagnetPlugin.recover.magnets","i0e"));
        if(maggot){
          const auto* active=config->document().find("MagnetPlugin.active.magnets");
          QVERIFY(active&&active->children.size()==2);
          const auto key=QByteArray::fromStdString(std::string(active->children.front().bytes));
          auto row=core::Document::parse(*core::encodeValue(active->children[1]));
          QVERIFY(row&&row->find("args"));
          auto args=QByteArray::fromStdString(std::string(row->find("args")->bytes));
          args+="&maggot_sha1=fixture";
          QVERIFY(row->replaceValue("args",w::b(args).toStdString()));
          QVERIFY(config->document().replaceValue("MagnetPlugin.active.magnets","d"+w::b(key).toStdString()+row->serialize()+"e"));
        }
        QVERIFY(config->save(*lease));
      }
    }
  }
  const auto beforeInventory=bytes(area.path+"/downloads.config");
  const auto beforeResults=bytes(area.resultsPath),beforeConfig=bytes(area.path+"/subscriptions.config");
  std::atomic<int> made{0};
  app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));
  QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),
      snapshots(&bridge,&app::SessionBridge::snapshotReady),
      catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),
      packets(&bridge,&app::SessionBridge::subscriptionReady),notices(&bridge,&app::SessionBridge::messageReady),
      closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);
  if(liveMagnet){QVERIFY(bridge.magnetImport(magnetUri(),save));}
  if(pendingMagnet&&!i2pMagnet){
    QString state;
    const auto recovered=[&]{
      if((liveMagnet&&bridge.busy())||snapshots.empty()){return false;}
      const auto latest=qvariant_cast<ui::Presentation>(snapshots.last().front());
      if(!latest){return false;}
      return std::ranges::any_of(latest->items,[&](const auto& row){
        if(row.hash!=pendingHash){return false;}
        state=QStringLiteral("%1: %2").arg(row.state,row.networkStatus);
#ifdef BIGLYBTC_EXPECT_QUALIFIED_ENGINE
        return row.state==QStringLiteral("Resolving metadata");
#else
        return row.state==QStringLiteral("Magnet needs attention")&&row.actionMask==0;
#endif
      });
    };
    QTRY_VERIFY2_WITH_TIMEOUT(recovered(),qPrintable(state),15000);
  }
  if(pendingMagnet){
    const auto config=core::Document::parse(bytes(area.path+"/biglybt.config").toStdString());
    QVERIFY(config&&config->find("MagnetPlugin.active.magnets"));
    QCOMPARE(config->find("MagnetPlugin.active.magnets")->children.size(),std::size_t{2});
  }
  const auto beforeCache=cacheObstruction?bytes(cachePath):QByteArray{};
  const auto pendingSettings=pendingMagnet?bytes(area.path+"/biglybt.config"):QByteArray{};
#ifndef BIGLYBTC_EXPECT_QUALIFIED_ENGINE
  if(obstruction=="magnet-full-v2"&&existingKind<0){
    notices.clear();
    const auto fresh=QStringLiteral("magnet:?xt=urn:btmh:1220")+QString(64,u'7');
    QVERIFY(bridge.magnetImport(fresh,save));
    const auto unavailable=[&]{
      return !bridge.busy()&&std::ranges::any_of(notices,[](const auto& event){
        return event.front().toString().contains(QStringLiteral("No managed engine is available"));
      });
    };
    QTRY_VERIFY_WITH_TIMEOUT(unavailable(),15000);
    QCOMPARE(bytes(area.path+"/biglybt.config"),pendingSettings);
  }
#endif
  QVERIFY(bridge.subscriptionCatalog({sessions.front().front().toULongLong(),1,1}));
  QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&catalogs.size()==1,10000);
  QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));
  QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);
  if((existing&&existingKind!=kind)||(!obstruction.isEmpty()&&obstruction!="rss-sha1"&&!alreadyAssociated&&!unrelatedMaggot)){
    QCOMPARE(last(packets)->state,ui::SubscriptionState::Rejected);
    QVERIFY(!last(packets)->committed);
    QCOMPARE(bytes(area.path+"/downloads.config"),beforeInventory);
    if(prior){
      QCOMPARE(bytes(prior->archivePath),prior->archive);
      QCOMPARE(bytes(prior->statePath),prior->state);
    }
    if(cacheObstruction){QCOMPARE(bytes(cachePath),beforeCache);}
    if(pendingMagnet){QCOMPARE(bytes(area.path+"/biglybt.config"),pendingSettings);}
    QVERIFY(!QFile::exists(area.path+"/dlhistorya.config"));
    QCOMPARE(bytes(area.resultsPath),beforeResults);
    QCOMPARE(bytes(area.path+"/subscriptions.config"),beforeConfig);
    absentIntent(area);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
    return;
  }
  QVERIFY2(last(packets)->state==ui::SubscriptionState::Ready,
      qPrintable(terminalDiagnostic(packets,made.load(),server,notices)));
  QCOMPARE(made.load(),1);
  const auto inventory=bytes(area.path+"/downloads.config");
  if(prior){QCOMPARE(inventory,prior->inventory);}
  const auto saved=core::Document::parse(inventory.toStdString());
  QVERIFY(saved);
  const auto library=core::readLibrary(*saved);
  QVERIFY(library&&library->downloads.size()==1&&library->downloads.front().hash);
  const auto& row=library->downloads.front();
  QCOMPARE(row.hash->hex(),std::string(fixture.key));
  QCOMPARE(row.originalState,std::int64_t{70});
  QCOMPARE(bytes(QString::fromStdString(row.torrentFile)),fixture.metadata);
  const auto config=core::Document::parse(bytes(area.path+"/subscriptions.config").toStdString());
  QVERIFY(config&&config->find("subs")&&config->find("subs")->children.size()==1);
  const auto* associations=config->find("subs")->children.front().find("assoc");
  QVERIFY(associations&&associations->children.size()==(alreadyAssociated?256U:1U));
  const auto* associated=associations->children.front().find("h");
  QVERIFY(associated);
  QCOMPARE(QByteArray::fromStdString(std::string(associated->bytes)).toHex().toUpper(),QByteArray(fixture.key));
  if(alreadyAssociated){QCOMPARE(associations->children.front().find("w")->integer,std::int64_t{123});}
  if(unrelatedMaggot){
    const auto beforePending=core::Document::parse(pendingSettings.toStdString());
    const auto afterPending=core::Document::parse(bytes(area.path+"/biglybt.config").toStdString());
    QVERIFY(beforePending&&afterPending&&beforePending->find("MagnetPlugin.active.magnets")
        &&afterPending->find("MagnetPlugin.active.magnets"));
    const auto afterMap=core::encodeValue(*afterPending->find("MagnetPlugin.active.magnets"));
    const auto beforeMap=core::encodeValue(*beforePending->find("MagnetPlugin.active.magnets"));
    QVERIFY(beforeMap&&afterMap);
    QCOMPARE(*afterMap,*beforeMap);
  }
  QCOMPARE(QFile::exists(area.path+"/dlhistorya.config"),!existing);
  absentIntent(area);
  QVERIFY(bridge.closeSession());
  QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);
  auto lease=storage::ProfileLease::acquire(area.path.toStdString());
  QVERIFY(lease);
  const auto permit=lease->sourceAccess();
  QVERIFY(permit);
  const auto& subscription=config->find("subs")->children.front();
  const auto* publication=subscription.find("hash");
  QVERIFY(publication);
  const auto records=s::savedSubscriptionAssociationPublications(*lease,*permit,publication->bytes,
      s::SubscriptionSeedNetwork::Public,1000);
  QVERIFY(records&&records->size()==1);
  QCOMPARE(records->front().applicationKey,"subscription:assoc:"+std::string(fixture.key));
 }
 void actualExistingStoppedTargetLinksWithoutImportOrNewHistory_data(){QTest::addColumn<int>("mode");QTest::newRow("new-association-new-download-sid")<<0;QTest::newRow("new-association-existing-download-sid")<<1;QTest::newRow("duplicate-sub-association-no-sid-repair")<<2;QTest::newRow("duplicate-sub-association-missing-counts-keeps-cache")<<3;QTest::newRow("private-v1-existing-member")<<4;QTest::newRow("private-v1-existing-legacy-association")<<5;}
 void actualExistingStoppedTargetLinksWithoutImportOrNewHistory(){
  QFETCH(int,mode);
  const bool privateTorrent=mode>=4;
  if(privateTorrent){mode=mode==4?0:2;}
  w::Server server;server.body=metainfo(privateTorrent?3:0);f::Profile area(server.url(),nullptr,false,{},false,privateTorrent);prepare(area,server.url("/owned.torrent"),false,true,mode==1?QByteArray("Public"):QByteArray{});const auto save=destination(area);
  const auto existing=existingStopped(area,save,mode,storage::TorrentIntakeNetwork::Public,server.body);const auto body=bytes(area.bodyPath);std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));ui::LibraryWindow window;wire(bridge,window);QSignalSpy notices(&bridge,&app::SessionBridge::messageReady);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-subscriptions")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);QVERIFY(bridge.subscriptionCommand(command(catalogs,save)));QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);QVERIFY2(last(packets)->state==ui::SubscriptionState::Ready,qPrintable(terminalDiagnostic(packets,made.load(),server,notices)));QVERIFY(last(packets)->committed);QVERIFY(last(packets)->message.startsWith("Already present; linked and marked read."));QCOMPARE(made.load(),1);QCOMPARE(server.requests.size(),qsizetype{1});QCOMPARE(bytes(area.path+"/downloads.config"),existing.inventory);QCOMPARE(bytes(existing.archivePath),existing.archive);QCOMPARE(bytes(area.bodyPath),body);QVERIFY(!QFile::exists(area.path+"/dlhistorya.config"));QVERIFY(QDir(save).entryList(QDir::AllEntries|QDir::NoDotAndDotDot).empty());
  auto state=storage::EncodedDocument::parse(bytes(existing.statePath).toStdString());QVERIFY(state);const auto* attrs=state->document().find("attributes");QVERIFY(attrs&&attrs->find("fixture_existing_unknown"));QCOMPARE(core::encodeValue(*attrs->find("fixture_existing_unknown")).value(),std::string("li17e3:rawe"));const auto* map=attrs->find("Plugin.<internal>.azsubs.subs_info");
  if(mode==1){const auto* flags=attrs->find("flags");QVERIFY(flags&&flags->type==core::Node::Type::Integer);QCOMPARE(flags->integer,std::int64_t{0x3000});}
  if(mode>=2){QVERIFY(!map);}else{QVERIFY(map&&map->find("s"));QCOMPARE(map->find("s")->children.size(),mode==1?std::size_t{2}:std::size_t{1});QCOMPARE(map->find("s")->children.back().bytes,area.shortId.toStdString());if(mode==1){QCOMPARE(map->find("lc")->integer,std::int64_t{17});QCOMPARE(map->find("unknown")->bytes,std::string("retained-map"));}}
  QVERIFY(attrs->find("scsrc")&&attrs->find("scrapecache"));QCOMPARE(attrs->find("scsrc")->integer,mode==3?std::int64_t{0}:std::int64_t{1});QCOMPARE(attrs->find("scrapecache")->integer,mode==3?std::int64_t{999}:std::int64_t{4294967296LL});auto results=s::parseSubscriptionResults(bytes(area.resultsPath).toStdString());QVERIFY(results&&results->rows.size()==1&&results->rows[0].read);auto config=core::Document::parse(bytes(area.path+"/subscriptions.config").toStdString());QVERIFY(config);const auto& subscription=config->find("subs")->children.front();
  const auto* associations=subscription.find(privateTorrent?"BiglyBTC.local.assoc":"assoc");
  QVERIFY(associations&&associations->children.size()==1);
  if(mode>=2){QCOMPARE(associations->children[0].find("w")->integer,std::int64_t{123});}
  if(privateTorrent){
    const auto* publishable=subscription.find("assoc");
    QVERIFY(!publishable||publishable->children.empty());
  }
  absentIntent(area);
  const auto finalState=bytes(existing.statePath),finalConfig=bytes(area.path+"/subscriptions.config");const auto firstRequest=last(packets)->key.request;QVERIFY(bridge.subscriptionCommand(command(catalogs,save,101)));QTRY_VERIFY_WITH_TIMEOUT(terminal(packets)&&last(packets)->key.request!=firstRequest,10000);QCOMPARE(last(packets)->state,ui::SubscriptionState::Rejected);QVERIFY(!last(packets)->committed);QCOMPARE(made.load(),1);QCOMPARE(bytes(existing.statePath),finalState);QCOMPARE(bytes(area.path+"/subscriptions.config"),finalConfig);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));
 }
 void existingTargetArtifactsAndDestinationCannotBecomeHashPermission_data(){QTest::addColumn<int>("mode");QTest::newRow("missing-real-archive")<<0;QTest::newRow("corrupt-real-state")<<1;QTest::newRow("different-chosen-destination")<<2;}
 void existingTargetArtifactsAndDestinationCannotBecomeHashPermission(){
  QFETCH(int,mode);w::Server server;server.body=metainfo();f::Profile area(server.url());prepare(area,server.url("/owned.torrent"));const auto save=destination(area);const auto existing=existingStopped(area,save,0);QString selectedDestination=save;
  if(mode==2){selectedDestination=area.root.filePath("different-payload");QVERIFY(QDir().mkpath(selectedDestination));}
  std::atomic<int> made{0};app::SessionBridge bridge(nullptr,{},{},{},{},{},{},factory(area,made));ui::LibraryWindow window;wire(bridge,window);QSignalSpy sessions(&bridge,&app::SessionBridge::columnLayoutSessionReady),catalogs(&bridge,&app::SessionBridge::subscriptionCatalogReady),packets(&bridge,&app::SessionBridge::subscriptionReady),closed(&bridge,&app::SessionBridge::sessionClosed);
  QVERIFY(bridge.openNormal(area.path.toStdString()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&sessions.size()==1,15000);window.findChild<QAction*>("classic-subscriptions")->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!catalogs.empty()&&!packets.empty(),10000);
  // Mutate after normal startup, so this tests the actual acquisition capture
  // path rather than a separate startup/review refusal.
  if(mode==0){QVERIFY(QFile::remove(existing.archivePath));}else if(mode==1){w::write(existing.statePath,existing.state+"x");}
  const auto stateBefore=bytes(existing.statePath),configBefore=bytes(area.path+"/subscriptions.config"),resultsBefore=bytes(area.resultsPath);
  QVERIFY(bridge.subscriptionCommand(command(catalogs,selectedDestination)));QTRY_VERIFY_WITH_TIMEOUT(terminal(packets),15000);QCOMPARE(last(packets)->state,ui::SubscriptionState::Rejected);QVERIFY(!last(packets)->committed);QCOMPARE(made.load(),1);QCOMPARE(bytes(area.path+"/downloads.config"),existing.inventory);QCOMPARE(bytes(existing.statePath),stateBefore);QCOMPARE(bytes(area.path+"/subscriptions.config"),configBefore);QCOMPARE(bytes(area.resultsPath),resultsBefore);
  if(mode==0){QVERIFY(!QFile::exists(existing.archivePath));}else{QCOMPARE(bytes(existing.archivePath),existing.archive);}absentIntent(area);QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);QVERIFY(storage::ProfileLease::acquire(area.path.toStdString()));

 }

};
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
std::optional<int> dispatchOriginalStateHandback(const QStringList& arguments){
  if(arguments.size()==2&&arguments[1]=="--original-state-handback-return"){try{return originalStateReturn();}catch(const std::exception& error){std::fprintf(stderr,"Owned state return failed: %.256s\n",error.what());return 12;}}
  if(arguments.contains("--original-state-handback-return")){return 2;}
  if(!qEnvironmentVariableIsEmpty(StateHandbackEnvironment)){
    if(qEnvironmentVariable(StateHandbackEnvironment)!="qualified-fresh-v1"||arguments.size()!=2||arguments[1]!="actualNormalStoppedImportAssociatesAndReadsWithoutStarting"){return 2;}
    try{handbackParent();w::require(!QFileInfo::exists(StateHandbackReceipt)&&!QFileInfo(StateHandbackReceipt).isSymLink(),"Owned export already exists");}catch(const std::exception& error){std::fprintf(stderr,"Owned export setup failed: %.256s\n",error.what());return 13;}
  }
  return std::nullopt;
}
// Preserve installed Qt6.12 initMain, AA_Use96Dpi, source-path and qExec setup.
QTEST_MAIN_WRAPPER(SubscriptionAcquisitionBridgeTests,
  QTEST_MAIN_SETUP()
  const auto dispatched=dispatchOriginalStateHandback(QCoreApplication::arguments());
  if(dispatched){return *dispatched;}
)
#else
QTEST_MAIN(SubscriptionAcquisitionBridgeTests)
#endif
#include "subscription_acquisition_bridge_tests.moc"
