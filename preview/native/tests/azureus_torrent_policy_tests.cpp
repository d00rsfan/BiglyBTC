// SPDX-License-Identifier: GPL-2.0-or-later
#include "azureus_torrent.hpp"
#include "original_torrent_identity_lt.hpp"
#include "../platform/utf8_path.hpp"
#include <libtorrent/entry.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/hasher.hpp>
#include <libtorrent/torrent_info.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
namespace {
using namespace biglybtc;namespace lt=libtorrent;namespace fs=std::filesystem;
std::size_t assertions=0;
void require(bool okay,const char* message){++assertions;if(!okay){throw std::runtime_error(message);}}
std::string encode(const lt::entry& value){std::string out;lt::bencode(std::back_inserter(out),value);return out;}
void write(const fs::path& path,const lt::entry& value){
 fs::create_directories(path.parent_path());
 auto staged=path;
 staged+=".fixture-next";
 std::ofstream stream(staged,std::ios::binary|std::ios::trunc);
 stream<<encode(value);
 stream.close();
 require(bool(stream),"Generated document write");
 // Saved state is replaced by name in the app, even for same-size changes.
 // Publishing a new identity also works when two saves share a clock tick.
 fs::rename(staged,path);
}
struct Fixture {
 fs::path root;lt::entry state{lt::entry::dictionary_type{}},config{lt::entry::dictionary_type{}},inventory{lt::entry::dictionary_type{}};
 std::optional<engine::AzureusTorrentTarget> target;std::optional<storage::ProfileLease> lease;
 Fixture(){
  const auto parent = fs::canonical(fs::temp_directory_path()).make_preferred();
  const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
  unsigned attempt = 0;
  do {
    root = parent / platform::pathFromUtf8(
        "BiglyBTC Azureus тест " + std::to_string(tick) + '-' + std::to_string(++attempt));
  } while (!fs::create_directory(root));
#ifndef _WIN32
  fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace);
#endif
  fs::create_directory(root / "active");
  state["info"]["name"]="generated.bin";state["info"]["length"]=3;state["info"]["piece length"]=16384;state["info"]["pieces"]=lt::hasher("abc",3).final().to_string();
  state["announce"]="https://tracker.invalid/announce?passkey=generated-secret";state["attributes"]["networks"]=lt::entry::list_type{lt::entry("Public")};state["attributes"]["peersources"]=lt::entry::list_type{lt::entry("DHT")};
  state["attributes"]["pluginoptions"]["mldht"]["enableannounce"]=0;state["azureus_properties"]["dht_backup_enable"]=1;
  config["TCP.Listen.Port"]=44444;config["UDP.Listen.Port"]=44444;config["Plugin.DHT.dht.enabled"]=1;config["Plugin.mlDHT.enable"]=0;
  save(true);auto held=storage::ProfileLease::acquire(root);require(bool(held),"Generated lease");lease=std::move(*held);
 }
 ~Fixture(){lease.reset();std::error_code ec;fs::remove_all(root,ec);}
 void saveState(){write(root/"active"/(target->hash.hex()+".dat"),state);}
 void save(bool newIdentity=false){
  if(newIdentity||!target){lt::error_code ec;const auto bytes=encode(state);lt::torrent_info info(lt::span<const char>(bytes.data(),bytes.size()),ec,lt::from_span);require(!ec,"Generated metadata");auto doc=core::Document::parse(bytes);require(bool(doc),"Generated source");auto identity=storage::originalTorrentIdentityFromLibtorrent(*doc,info);require(bool(identity),"Generated full identity");target.emplace(engine::AzureusTorrentTarget{identity->originalKey,identity->full,17,44444,44444,false,false,false,{},31,std::make_shared<std::atomic<bool>>(true)});
   lt::entry row(lt::entry::dictionary_type{});row["torrent_hash"]=std::string(reinterpret_cast<const char*>(target->hash.bytes().data()),target->hash.bytes().size());row["torrent"]=platform::pathToUtf8(root/"active"/(target->hash.hex()+".dat"));row["save_dir"]=platform::pathToUtf8(root/"payload");row["save_file"]="generated.bin";row["state"]=0;row["persistent"]=1;inventory["downloads"]=lt::entry::list_type{row};
  }
  write(root/"biglybt.config",config);write(root/"downloads.config",inventory);saveState();
 }
};
void codec(){core::SharedUdpEndpoint origin{{8,8,8,8},6881,4};const auto encoded=engine::encodeAzureusPeer(51413,51414,6881,true);require(encoded=="51413;C;51414","Original tracker encoding");auto peer=engine::decodeAzureusPeer(encoded,1,origin);require(peer&&peer->tcp.port==51413&&peer->udpPort==51414&&peer->crypto&&!peer->seeding,"Original downloading value");
 peer=engine::decodeAzureusPeer(" 51413 ;C; 51414 ",2,origin);require(peer&&peer->seeding,"Original trim and seed flag");
 require(engine::encodeAzureusPeer(51413,6881,6881,false)=="51413","No redundant UDP field");
 for(const auto* text:{"https://tracker.invalid/?passkey=generated-secret","host.invalid:80","0","65536","-1","51413;65536","1:2:3","51413\n","10.0.0.1:6881","127.0.0.1:6881"}){require(!engine::decodeAzureusPeer(text,1,origin),"Malformed/nonpublic/URL value rejected");}
 require(!engine::decodeAzureusPeer("51413",0x10,origin),"Chat/rating flags never become torrent peers");
 origin.address={};origin.address[0]=0x20;origin.address[1]=1;origin.address[2]=0x48;origin.address[3]=0x60;origin.length=16;peer=engine::decodeAzureusPeer("51413",2,origin);require(peer&&peer->tcp.length==16&&peer->udpPort==6881,"IPv6 originator retains numeric address");
 origin={{127,23,1,2},6881,4};require(engine::decodeAzureusPeer("51413",1,origin,true).has_value(),"Explicit owned scope");require(!engine::decodeAzureusPeer("51413",1,origin),"Owned peer cannot escape into Public scope");
}
void presencePublication(){
 using Decision=engine::PresenceDecision;
 using Op=engine::PresenceOperation;
 Fixture f;
 std::vector<engine::AzureusTorrentTarget> targets;
 for(int i=0;i<4;++i){
   f.state["info"]["name"]="generated"+std::to_string(i)+".bin";
   auto previous=f.inventory["downloads"].list();
   f.save(true);
   auto& downloads=f.inventory["downloads"].list();
   downloads.front()["state"]=70;
   if(i){downloads.insert(downloads.end(),previous.begin(),previous.end());}
   auto target=*f.target;
   target.tcpPort=target.udpPort=0;
   target.scrapeOnly=true;
   target.presence=engine::AzureusPresence::Tracker;
   targets.push_back(target);
 }
 f.config["Plugin.DHT Tracker.dhttracker.presencepubmax"]=1;
 f.save();
 auto made=engine::AzureusTorrentSources::create(*f.lease);
 require(bool(made),"Presence publication owner");
 auto& source=**made;
 int reservations=0;
 const auto check=[&](int index,Op operation){
   return source.checkPresence(targets[index],operation,[&]() -> std::expected<void,storage::Error>{
     ++reservations;
     return {};
   });
 };
 const auto failed=source.checkPresence(targets[0],Op::Claim,[]() -> std::expected<void,storage::Error>{
   return std::unexpected(storage::Error{storage::ErrorCode::Io,"Reservation failed"});
 });
 require(!failed&&check(0,Op::Lookup)==Decision::Allowed,"Failed version reservation leaves claim open");
 require(check(0,Op::Publish)==Decision::Denied,"No write before presence completion");
 require(check(0,Op::Claim)==Decision::Allowed&&check(0,Op::Publish)==Decision::Allowed,"First presence write authorised");
 require(check(0,Op::Lookup)==Decision::Published&&check(0,Op::Claim)==Decision::Published,"No duplicate presence");
 const auto original=targets[0].live;
 targets[0].live=std::make_shared<std::atomic<bool>>(true);
 require(check(0,Op::Publish)==Decision::Denied,"New ticket cannot reuse old authorisation");
 targets[0].live=original;
 f.config["Enable.Proxy"]=1;
 f.save();
 require(check(0,Op::Publish)==Decision::Allowed,"Proxy without SOCKS permits write");
 f.config["Enable.SOCKS"]=1;
 f.save();
 require(check(0,Op::Publish)==Decision::Denied,"SOCKS revokes pending write");
 require(check(1,Op::Lookup)==Decision::Allowed&&check(1,Op::Claim)==Decision::Suppressed,"SOCKS permits lookup at exact limit and suppresses put");
 f.config["Enable.SOCKS"]=0;
 f.save();
 require(check(1,Op::Publish)==Decision::Denied&&check(1,Op::Lookup)==Decision::Published,"Suppressed download remains counted");
 require(check(2,Op::Lookup)==Decision::Capped,"Above configured presence limit");
 require(check(2,Op::Claim)==Decision::Capped&&reservations==1,
     "Suppression, duplicate and cap checks never reserve a version");
 const auto raw=targets[2].hash.bytes();
 f.config["my.created.torrents"]=lt::entry::list_type{lt::entry(std::string(reinterpret_cast<const char*>(raw.data()),raw.size()))};
 f.save();
 require(check(2,Op::Lookup)==Decision::Allowed&&check(2,Op::Claim)==Decision::Allowed,"Created torrent bypasses cap");
 f.config["Plugin.DHT Tracker.dhttracker.presencepubmax"]=0;
 f.save();
 require(check(3,Op::Lookup)==Decision::Allowed,"Zero disables limit");
 f.state["attributes"]["parameters"]["stats.download.added.time"]=1234;
 f.saveState();
 targets[3].generation.added=1234;
 require(check(3,Op::Claim)==Decision::Allowed,"Native timestamp permits initial claim");
 f.state["attributes"]["parameters"]["stats.download.added.time"]=2345;
 f.saveState();
 require(check(3,Op::Publish)==Decision::Denied,"Replacement revokes stale native ticket");
 targets[3].generation.added=2345;
 require(check(3,Op::Lookup)==Decision::Allowed,"Native re-add without intermediate scan resets publication");
 const auto own=targets[3].hash.bytes();
 f.config["my.created.torrents"]=lt::entry::list_type{lt::entry(std::string(reinterpret_cast<const char*>(own.data()),own.size()))};
 f.state["attributes"]["parameters"]["stats.download.added.time"]=std::int64_t{4102444800000};
 f.state["attributes"]["scrapecache"]=31;
 f.save();
 const auto candidates=source.savedScrapes();
 require(candidates&&std::ranges::any_of(*candidates,[&](const auto& row){
   return row.hash==targets[3].hash&&row.createdHere&&row.newlyCreated&&
       row.generation.added==4102444800000;
 }),"Fresh native creation bypasses swarm threshold and initial delay");
 auto& downloads=f.inventory["downloads"].list();
 const auto removed=downloads.back();
 downloads.pop_back();
 f.save();
 require(check(0,Op::Publish)==Decision::Denied,"Removed download loses write authorisation");
 downloads.push_back(removed);
 f.save();
 require(check(0,Op::Lookup)==Decision::Allowed&&check(0,Op::Publish)==Decision::Denied,"Re-added download needs a fresh lookup");
}
void incrementalPresence(){
 Fixture f;
 auto& rows=f.inventory["downloads"].list();
 rows.front()["state"]=70;
 // Put the valid torrent on the second page behind 64 missing state files.
 for(unsigned i=1;i<=64;++i){
   auto row=rows.front();
   std::string key(20,'\0');
   key.back()=static_cast<char>(i);
   row["torrent_hash"]=key;
   rows.push_back(std::move(row));
 }
 f.save();
 auto made=engine::AzureusTorrentSources::create(*f.lease);
 require(bool(made),"Incremental presence owner");
 auto& source=**made;
 const auto first=source.savedScrapes();
 require(first&&first->empty(),"First page excludes missing metadata");
 for(int i=0;i<3;++i){
   f.config["fixture_revision"]=i;
   write(f.root/"biglybt.config",f.config);
   const auto page=source.savedScrapes();
   require(page&&page->size()==1&&page->front().hash==f.target->hash,
       "Saves preserve scan progress and previously admitted stopped targets");
 }
 rows.erase(rows.begin());
 write(f.root/"downloads.config",f.inventory);
 const auto removed=source.savedScrapes();
 require(removed&&removed->empty(),"Removed target pruned before its page is scanned");
}
void stoppedPresence(){
 using namespace std::chrono_literals;
 using Mode=engine::AzureusPresence;
 require(engine::presenceDelay(Mode::Decentralised,0)==2min&&
     engine::presenceDelay(Mode::Decentralised,299999)==7min-1ms,"Decentralised presence window");
 require(engine::presenceDelay(Mode::Tracker,0)==5min&&
     engine::presenceDelay(Mode::Tracker,1799999)==35min-1ms,"Tracker presence window");
 Fixture f;
 f.inventory["downloads"].list().front()["state"]=70;
 f.save();
 auto made=engine::AzureusTorrentSources::create(*f.lease);
 require(bool(made),"Presence owner");
 auto& source=**made;
 auto target=*f.target;
 target.tcpPort=target.udpPort=0;
 target.scrapeOnly=true;
 target.presence=Mode::Tracker;
 const auto candidates=source.savedScrapes();
 require(candidates&&candidates->size()==1&&candidates->front().presence==Mode::Tracker&&
     source.check(target)==true,"Stopped public tracker presence");
 require(source.checkPeerDelivery(target)==false&&source.check(target,true)==false,"No delivery or withdrawal");
 f.config["dhtplugin.track.only.decentralised"]=1;
 f.save();
 require(source.check(target)==false,"Respect decentralised-only setting");
 f.state["announce"]="dht://public";
 f.saveState();
 require(source.check(target)==false,"Stale tracker schedule rejected");
 target.presence=Mode::Decentralised;
 require(source.check(target)==true,"Stopped decentralised presence");
 f.state["attributes"]["flags"]=512;
 f.saveState();
 require(source.check(target)==false,"Metadata downloads excluded");
 f.state["attributes"]["flags"]=0;
 f.state["attributes"]["scrapecache"]=(std::int64_t{15}<<32)+16;
 f.saveState();
 require(source.check(target)==false,"Skip healthy swarm above thirty");
 f.state["attributes"]["scrapecache"]=(std::int64_t{15}<<32)+15;
 f.saveState();
 require(source.check(target)==true,"Include swarm at thirty");
 f.inventory["downloads"].list().front()["state"]=75;
 f.save();
 require(source.check(target)==false,"Queue transition revokes presence");
 target.presence=Mode::None;
 require(source.check(target)==true,"Queued scrape remains separate");
}
void policy(){Fixture f;auto made=engine::AzureusTorrentSources::create(*f.lease);require(bool(made),"Source owner");auto& source=**made;auto allowed=[&]{auto value=source.check(*f.target);require(bool(value),"Source check");return *value;};
 require(allowed(),"Public DHT independent of mlDHT disable");const auto parses=source.parses();for(int i=0;i<100;++i){require(allowed(),"Stable source reused");}require(source.parses()==parses,"No repeated unchanged document parsing");
 require(source.checkPeerDelivery(*f.target) == true, "DHT peer results are accepted by default");
 auto& trackerOptions = f.state["attributes"]["pluginoptions"]["azbpdhdtracker"];
 trackerOptions["enableannounce"] = 0;
 f.saveState();
 require(allowed() && source.checkPeerDelivery(*f.target) == false,
     "Disabled plugin results leave Azureus lookup and publication enabled");
 trackerOptions["enableannounce"] = 1;
 f.saveState();
 require(allowed() && source.checkPeerDelivery(*f.target) == true,
     "Re-enabled plugin results are delivered without changing source permission");
 trackerOptions["enableannounce"] = "invalid";
 f.saveState();
 require(allowed() && source.checkPeerDelivery(*f.target) == false,
     "Malformed saved plugin options block peer delivery without disabling lookup");
 f.state["attributes"]["pluginoptions"].dict().erase("azbpdhdtracker");
 f.saveState();
 auto wrong=*f.target;wrong.full.v1->front()^=std::byte{1};require(source.check(wrong)==false,"Memo remains bound to complete identity");
 f.state["attributes"]["peersources"]=lt::entry::list_type{lt::entry("Tracker")};f.save();require(!allowed(),"Disabled DHT source");
 f.state["attributes"]["peersources"]=lt::entry::list_type{lt::entry("DHT")};f.state["attributes"]["peersourcesdenied"]=lt::entry::list_type{lt::entry("DHT")};f.save();require(!allowed(),"Denied DHT source");f.state["attributes"].dict().erase("peersourcesdenied");
 f.state["attributes"]["networks"]=lt::entry::list_type{lt::entry("I2P")};f.save();require(!allowed(),"No Public permission");f.state["attributes"]["networks"]=lt::entry::list_type{lt::entry("Public")};
 f.state["azureus_properties"]["dht_backup_enable"]=0;f.save();require(!allowed(),"Backup disabled");
 f.state["announce"]="dht://generated.dht/announce";f.state["attributes"]["peersources"]=lt::entry::list_type{};f.save();require(allowed(),"Java trackerless peer-source exception");
 f.state["announce"]="https://tracker.invalid/announce?passkey=generated-secret";f.state["azureus_properties"]["dht_backup_enable"]=1;f.state["attributes"]["peersources"]=lt::entry::list_type{lt::entry("DHT")};f.save();f.target->trackerHealthy=true;require(!allowed(),"Healthy tracker without measured limited selection");f.target->swarmSize=10;require(allowed(),"Small healthy swarm limited tracking");f.target->swarmSize=1000;f.target->selection=100;require(!allowed(),"Stable large swarm sampling");
 f.state["azureus_properties"]["dht_backup_requested"]=1;f.save();require(allowed(),"Explicit torrent backup request");f.state["azureus_properties"].dict().erase("dht_backup_requested");f.config["Plugin.DHT Tracker.dhttracker.tracknormalwhenoffline"]=0;f.save();require(allowed(),"Original always-track option");
 f.target->live->store(false);require(!allowed(),"Revoked admission");require(source.check(*f.target,true)==true,"Previously public withdrawal remains possible");f.target->live->store(true);
 f.inventory["downloads"].list().front()["state"]=70;f.save();require(!allowed(),"Stopped torrent cannot publish");require(source.check(*f.target,true)==true,"Stop permits only separately typed withdrawal");
 f.inventory["downloads"].list().front()["state"]=0;f.config["Plugin.DHT.dht.enabled"]=0;f.save();require(!allowed(),"Global DHT disabled");f.config["Plugin.DHT.dht.enabled"]=1;
 f.state["info"]["private"]=1;f.save(true);require(!allowed(),"Actual private identity refused before lookup/publication");require(source.check(*f.target,true)==false,"Private source cannot authorise withdrawal disclosure");
 require(!fs::exists(f.root/"payload"),"No payload opened or created by source checks");
}
}
int main(){try{codec();policy();stoppedPresence();incrementalPresence();presencePublication();std::cout<<"PASS Azureus peer codec/source policy: "<<assertions<<" assertions; unchanged parses memoised; private/passkey source withheld\n";return 0;}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}}
