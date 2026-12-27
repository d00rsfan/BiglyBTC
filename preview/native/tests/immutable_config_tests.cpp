// SPDX-License-Identifier: GPL-2.0-or-later
#include "profile.hpp"
#include "biglybtc/unique_dictionary.hpp"
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <thread>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>
using namespace biglybtc;
namespace fs=std::filesystem;
namespace {
int families=0;std::size_t assertions=0;
void check(bool condition,const char* message){++assertions;if(!condition){throw std::runtime_error(message);}}
std::string b(std::string_view s){return std::to_string(s.size())+":"+std::string(s);}
template<class T>T take(std::expected<T,storage::Error> result){check(bool(result),result?"":result.error().message.c_str());return std::move(*result);}
struct Area {
 fs::path root;storage::ProfileLease lease;
 static fs::path make(){char path[]="/tmp/biglybtc-config-snapshots-XXXXXX";const auto* value=::mkdtemp(path);check(value!=nullptr,"Create generated root");return value;}
 Area():root(make()),lease(take(storage::ProfileLease::acquire(root))){}
 ~Area(){std::error_code error;fs::remove_all(root,error);}
 void write(std::string_view name,std::string_view bytes){std::ofstream f(root/std::string(name),std::ios::binary|std::ios::trunc);f.write(bytes.data(),std::streamsize(bytes.size()));f.flush();check(bool(f),"Write generated metadata");}
 std::string read(std::string_view name){std::ifstream f(root/std::string(name),std::ios::binary);return {std::istreambuf_iterator<char>(f),{}};}
 storage::ConfigFile load(std::string name="sample.config",core::Limits limits=storage::compatibleConfigLimits()){return take(storage::ConfigFile::load(lease,std::move(name),limits));}
};
core::Document document(std::string raw){auto parsed=core::Document::parse(std::move(raw),storage::compatibleConfigLimits());check(bool(parsed),"Parse generated document");return std::move(*parsed);}
std::string raw(int value=1){return "d1:ni"+std::to_string(value)+"e6:opaqued3:raw"+b(std::string("\0\xffQ",3))+"ee";}
std::int64_t integer(const core::Document& d){const auto* n=d.find("n");check(n&&n->type==core::Node::Type::Integer,"Expected generated integer");return n->integer;}
std::string gzip(std::string_view raw){z_stream stream{};check(::deflateInit2(&stream,Z_BEST_SPEED,Z_DEFLATED,31,8,Z_DEFAULT_STRATEGY)==Z_OK,"Initialise generated gzip");std::string result(::deflateBound(&stream,static_cast<uLong>(raw.size())),'\0');stream.next_in=reinterpret_cast<Bytef*>(const_cast<char*>(raw.data()));stream.avail_in=static_cast<uInt>(raw.size());stream.next_out=reinterpret_cast<Bytef*>(result.data());stream.avail_out=static_cast<uInt>(result.size());const auto code=::deflate(&stream,Z_FINISH);const auto size=stream.total_out;::deflateEnd(&stream);check(code==Z_STREAM_END,"Encode generated gzip");result.resize(size);return result;}
storage::EncodedDocument decoded(Area& area,std::string key,std::string bytes,core::Limits limits=storage::compatibleConfigLimits()){auto value=area.lease.decodeMetadataSnapshot(key,std::move(bytes),limits);check(bool(value),"Decode generated metadata snapshot");return std::move(*value);}
template<class F>void family(const char* name,F&& body){body();++families;std::cout<<"PASS "<<name<<'\n';}
}
int main(){try{
 family("configuration dictionary order and duplicate keys",[]{
  // Document::parse rejects duplicates before this helper could see them.
  const auto valid=[](std::initializer_list<std::string_view> keys){
   core::Node root(core::Node::Type::Dictionary);
   for(auto key:keys){
    root.children.emplace_back(core::Node::Type::Bytes).bytes=key;
    root.children.emplace_back(core::Node::Type::Integer);
   }
   return core::hasUniqueDictionaryKeys(root);
  };
  check(valid({})&&valid({"","a"}),"Sorted keys including empty key");
  check(valid({"z","a"}),"Unsorted distinct keys remain supported");
  check(!valid({"a","a"}),"Adjacent duplicate");
  check(!valid({"a","z","a"}),"Duplicate across a sorted prefix");
  check(!valid({"z","a","b","a"}),"Duplicate after an inversion");
  check(!core::hasUniqueDictionaryKeys(document("le").root()),"A list is not a dictionary");
 });
 family("copy isolation, no-op and failed edit preserve borrowed trees",[]{
  auto original=document(raw());auto copy=original;const auto* root=&original.root();const auto* borrowed=copy.find("opaque");check(&copy.root()==root,"Cheap immutable snapshot");check(copy.setInteger("n",1)&&&copy.root()==root,"No-op does not detach");check(!copy.replaceValue("opaque","broken")&&&copy.root()==root&&copy.find("opaque")==borrowed,"Rejected edit preserves borrowed pointer");check(copy.setInteger("n",2),"Edit detached copy");check(integer(original)==1&&integer(copy)==2&&&copy.root()!=root,"Copy does not change original");auto branch=copy;check(bool(branch.replaceValue("opaque","d1:xi9ee")),"Replace nested value");check(copy.find("opaque")->find("raw")&&branch.find("opaque")->find("x"),"Nested replacement stays isolated");check(original.serialize()==raw(),"Original bytes remain exact");check(integer(document(copy.serialize()))==2,"Modified snapshot round trip");
 });
 family("separate snapshots may edit concurrently",[]{auto original=document(raw());auto a=original,c=original;bool firstOK=false,secondOK=false;std::jthread first([&]{firstOK=a.setInteger("n",7);});std::jthread second([&]{secondOK=c.setInteger("n",8);});first.join();second.join();check(firstOK&&secondOK,"Both snapshot edits succeeded");check(integer(original)==1&&integer(a)==7&&integer(c)==8,"Concurrent snapshots remain independent");});
 family("retained config loads share one immutable tree",[]{Area a;a.write("sample.config",raw());std::vector<storage::ConfigFile> held;std::set<const core::Node*> roots;for(int n=0;n<128;++n){held.push_back(a.load());roots.insert(&held.back().document().root());}const auto stats=a.lease.configReadCacheStatistics();check(roots.size()==1,"Retained readers do not clone trees");check(stats.loads==128&&stats.parses==1&&stats.hits==127,"One parse across repeated readers");check(stats.entries==1&&stats.retainedBytes<=64*1024*1024,"Bounded cache");});
 family("mutations detach, successful save refreshes, stale CAS refuses",[]{Area a;a.write("sample.config",raw());auto changed=a.load(),stale=a.load();check(changed.document().setInteger("n",9),"Local edit");check(integer(a.load().document())==1,"Unsaved edit cannot poison cache");check(bool(changed.save(a.lease)),"Compatible save");check(integer(a.load().document())==9,"Fresh bytes invalidate cached parse");check(stale.document().setInteger("n",8),"Stale edit");const auto saved=stale.save(a.lease);check(!saved&&saved.error().code==storage::ErrorCode::Conflict,"Stale snapshot cannot overwrite actual save");check(a.read("sample.config")==raw(9),"Opaque and byte ordering preserved");});
 family("external same-size edits with restored mtime are still observed",[]{Area a;a.write("sample.config",raw());auto stale=a.load();struct stat before{},after{};check(::stat((a.root/"sample.config").c_str(),&before)==0,"Initial file identity");a.write("sample.config",raw(2));const timespec times[]{before.st_atim,before.st_mtim};check(::utimensat(AT_FDCWD,(a.root/"sample.config").c_str(),times,0)==0,"Restore generated mtime");check(::stat((a.root/"sample.config").c_str(),&after)==0&&before.st_ino==after.st_ino&&before.st_size==after.st_size&&before.st_mtim.tv_sec==after.st_mtim.tv_sec&&before.st_mtim.tv_nsec==after.st_mtim.tv_nsec,"Same size/inode/mtime fixture");check(integer(a.load().document())==2,"Full-byte check sees changed content");check(a.lease.configReadCacheStatistics().parses==2,"Changed bytes reparse");check(stale.document().setInteger("n",3)&&!stale.save(a.lease),"Original CAS still rejects stale writes");});
 family("actual lease aliases share cache, independent profiles do not",[]{Area a,other;a.write("sample.config",raw(1));other.write("sample.config",raw(2));auto first=a.load();auto alias=take(a.lease.retain());auto same=take(storage::ConfigFile::load(*alias,"sample.config"));check(&first.document().root()==&same.document().root(),"Same OFD aliases share cache");check(integer(other.load().document())==2,"Other actual profile is isolated");check(a.lease.configReadCacheStatistics().hits==1&&other.lease.configReadCacheStatistics().hits==0,"Separate cache lineages");});
 family("strict limits cannot borrow a permissive cached parse",[]{Area a;a.write("sample.config",raw());auto first=a.load();auto strict=storage::compatibleConfigLimits();strict.nodes=2;const auto limited=storage::ConfigFile::load(a.lease,"sample.config",strict);check(!limited&&limited.error().code==storage::ErrorCode::InvalidFormat,"Node limit still enforced");strict=storage::compatibleConfigLimits();strict.inputBytes=4;check(!storage::ConfigFile::load(a.lease,"sample.config",strict),"Fresh input bound enforced");check(integer(a.load().document())==1,"Strict refusal does not poison valid cache");});
 family("recovery priority stays fresh after corrupt or absent primary",[]{Area a;a.write("sample.config",raw());auto first=a.load();a.write("sample.config.bak",raw(7));a.write("sample.config","broken");auto recovered=a.load();check(recovered.recoverySource()==storage::RecoverySource::Backup&&integer(recovered.document())==7,"Backup selected after actual corrupt primary");a.write("sample.config",raw());auto restored=a.load();check(restored.recoverySource()==storage::RecoverySource::Primary&&integer(restored.document())==1,"Restored primary wins cached recovery");fs::remove(a.root/"sample.config");a.write("sample.config.saving",raw(8));auto saving=a.load();check(saving.recoverySource()==storage::RecoverySource::Saving&&integer(saving.document())==8,"Missing primary retains original saving priority");});
 family("entry eviction does not invalidate retained snapshots",[]{Area a;std::optional<core::Document> retained;for(int n=0;n<12;++n){const auto name="generated"+std::to_string(n)+".config";a.write(name,raw(n));auto loaded=a.load(name);if(n==0){retained=loaded.document();}}const auto stats=a.lease.configReadCacheStatistics();check(stats.entries==8&&stats.evictions==4&&stats.retainedBytes<=64*1024*1024,"Bounded LRU entry count");check(retained&&integer(*retained)==0&&retained->serialize()==raw(0),"Evicted backing tree stays alive for retained reader");});
 family("capacity budget evicts large parsed trees",[]{Area a;const auto large="d1:ni1e4:blob"+b(std::string(9*1024*1024,'p'))+'e';for(int n=0;n<8;++n){const auto name="large"+std::to_string(n)+".config";a.write(name,large);auto loaded=a.load(name);check(integer(loaded.document())==1,"Large generated document intact");}const auto stats=a.lease.configReadCacheStatistics();check(stats.evictions>0&&stats.entries<8&&stats.retainedBytes<=64*1024*1024,"Byte capacity independently bounded");});
 family("symlink and nonregular primary cannot use cached bytes",[]{Area a;a.write("sample.config",raw());auto first=a.load();a.write("other.config",raw());fs::remove(a.root/"sample.config");fs::create_symlink("other.config",a.root/"sample.config");check(!storage::ConfigFile::load(a.lease,"sample.config"),"Cache does not bypass no-follow");});
 family("gzip snapshots reuse decoded tree and preserve compressed bytes",[]{Area a;const auto compressed=gzip(raw());auto first=decoded(a,"active/cache.dat",compressed);check(first.compressed()&&first.originalBytes()==compressed,"Exact gzip backing retained");for(int n=0;n<127;++n){auto copy=decoded(a,"active/cache.dat",compressed);check(&copy.document().root()==&first.document().root(),"Decoded immutable tree shared");}const auto stats=a.lease.configReadCacheStatistics();check(stats.parses==1&&stats.hits==127,"One gzip decode across repeated snapshots");auto copy=first;check(copy.setInteger("n",4),"Detach encoded snapshot");check(integer(first.document())==1&&integer(copy.document())==4,"Encoded snapshot edit isolation");auto unchanged=first.serialize(),changed=copy.serialize();check(unchanged&&*unchanged==compressed&&changed&&*changed!=compressed,"Exact original gzip survives independent edit");auto reparsed=storage::EncodedDocument::parse(*changed,storage::compatibleConfigLimits());check(reparsed&&integer(reparsed->document())==4,"Modified gzip round trip");});
 family("large Java state cache survives repeated startup reads",[]{
  Area a;
  // Many small nodes, like a large library's state dictionaries. A tiny
  // gzip stream can occupy more than the ordinary 64 MiB after parsing.
  std::string plain="d1:ni1e5:statel";
  for(int i=0;i<750000;++i){plain+="i0e";}
  plain+="ee";
  const auto compressed=gzip(plain);
  const auto first=decoded(a,"active/cache.dat",compressed);
  constexpr std::size_t mib=1024*1024;
  check(first.storageBytes()>64*mib&&first.storageBytes()<128*mib,"Exercise large decoded tree");
  a.write("downloads.config",raw());
  const auto inventory=a.load("downloads.config");
  for(int n=0;n<12;++n){
   const auto current=decoded(a,"active/cache.dat",compressed);
   check(&first.document().root()==&current.document().root(),"Repeated restore must reuse the decoded state tree");
   check(&inventory.document().root()==&a.load("downloads.config").document().root(),"Inventory stays cached");
  }
  auto stats=a.lease.configReadCacheStatistics();
  check(stats.parses==2&&stats.hits==24&&stats.entries==2&&stats.retainedBytes<=192*mib,"Bounded shared snapshots");
  for(int n=0;n<10;++n){
   const auto name="extra"+std::to_string(n)+".config";
   a.write(name,raw(n));
   a.load(name);
  }
  const auto retained=decoded(a,"active/cache.dat",compressed);
  check(&first.document().root()==&retained.document().root(),"Ordinary churn must not evict the state cache");
  stats=a.lease.configReadCacheStatistics();
  check(stats.entries==8&&stats.evictions==4,"The state cache occupies one of eight entries");
  const auto updated=decoded(a,"active/cache.dat",gzip(raw(2)));
  check(integer(updated.document())==2&&integer(first.document())==1,"Changed cache replaces only the retained snapshot");
  check(a.lease.configReadCacheStatistics().retainedBytes<64*mib,"Release large tree from cache after replacement");
 });
 family("restore reuses state rows with excess vector capacity",[]{
  Area a;
  std::string row="l";
  for(int i=0;i<145;++i){row+="i0e";}
  row+='e';
  std::string plain="d5:statel";
  for(int i=0;i<5600;++i){plain+=row;}
  plain+="ee";
  const auto compressed=gzip(plain);
  const auto first=decoded(a,"active/cache.dat",compressed);
  const auto again=decoded(a,"active/cache.dat",compressed);
  check(&first.document().root()==&again.document().root(),"Reuse state tree despite unused child capacity");
  check(again.document().serialize()==plain,"Compaction preserves decoded state bytes");
  check(a.lease.configReadCacheStatistics().retainedBytes<=128*1024*1024,"State budget remains bounded");
 });
 family("gzip cache still enforces CRC and decoding quotas",[]{Area a;const auto plain="d1:ni1e4:blob"+b(std::string(4096,'p'))+'e';const auto compressed=gzip(plain);auto first=decoded(a,"active/cache.dat",compressed);auto corrupt=compressed;corrupt.back()^=1;check(!a.lease.decodeMetadataSnapshot("active/cache.dat",corrupt,storage::compatibleConfigLimits()),"Corrupt current gzip cannot borrow cached content");auto limits=storage::compatibleConfigLimits();limits.inputBytes=300;check(compressed.size()<300,"Generated compression bomb control");auto limited=a.lease.decodeMetadataSnapshot("active/cache.dat",compressed,limits);check(!limited&&limited.error()==storage::CodecError::Limit,"Decoded-byte limit still applies");limits=storage::compatibleConfigLimits();limits.nodes=2;check(!a.lease.decodeMetadataSnapshot("active/cache.dat",compressed,limits),"Cached decoded tree cannot bypass strict node limit");check(integer(decoded(a,"active/cache.dat",compressed).document())==1,"Valid snapshot remains readable after failures");});
 family("plain and encoded snapshot domains do not collide",[]{Area a;a.write("sample.config",raw());auto plain=a.load();auto encoded=decoded(a,"sample.config",raw());check(!encoded.compressed()&&encoded.originalBytes()==raw(),"Plain encoded-document backing");check(integer(a.load().document())==1&&integer(decoded(a,"sample.config",raw()).document())==1,"Both cache domains retain content");const auto stats=a.lease.configReadCacheStatistics();check(stats.entries==2&&stats.hits==2,"Independent typed entries share one budget");});
 family("gzip concatenation and all snapshot types share bounds",[]{Area a;const auto concatenated=gzip("d1:n")+gzip("i1ee");auto doc=decoded(a,"active/cache.dat",concatenated);check(doc.compressed()&&integer(doc.document())==1&&doc.originalBytes()==concatenated,"Original multi-member gzip semantics");for(int n=0;n<12;++n){auto value=decoded(a,"generated/"+std::to_string(n),gzip(raw(n)));check(integer(value.document())==n,"Typed LRU result");}const auto stats=a.lease.configReadCacheStatistics();check(stats.entries==8&&stats.evictions>0&&stats.retainedBytes<=64*1024*1024,"Shared metadata/config memory and entry bounds");const auto before=stats.entries;auto longKey=decoded(a,std::string(1024,'k'),gzip(raw(9)));check(integer(longKey.document())==9&&a.lease.configReadCacheStatistics().entries==before,"Oversized labels remain uncached");});
 family("validated replacement preserves state and inventory publication order",[]{
   Area a;
   a.write("sample.config",raw(1));
   auto inventory=a.load();
   int fences=0;
   const auto fence=[&]()->std::expected<void,storage::Error>{++fences;return {};};
   check(!inventory.saveReplacement(a.lease,"le",fence)&&fences==0,"Reject malformed replacement before state publication");
   const auto failure=inventory.saveReplacement(a.lease,raw(2),[&]()->std::expected<void,storage::Error>{
     ++fences;return std::unexpected(storage::Error{storage::ErrorCode::Io,"Generated fence failure"});
   });
   check(!failure&&fences==1&&a.read("sample.config")==raw(1),"Failed state fence preserves inventory");
   const auto stale=inventory.saveReplacement(a.lease,raw(2),[&]()->std::expected<void,storage::Error>{
     a.write("sample.config",raw(3));return {};
   });
   check(!stale&&stale.error().code==storage::ErrorCode::Conflict&&a.read("sample.config")==raw(3),"Recheck exact inventory after state publication");
   auto current=a.load();
   check(bool(current.saveReplacement(a.lease,raw(4),fence))&&a.read("sample.config.bak")==raw(3),"Keep previous valid generation");
   const auto stats=a.lease.configReadCacheStatistics();
   check(integer(a.load().document())==4&&a.lease.configReadCacheStatistics().hits==stats.hits+1,"Read newly published bytes using their verified parsed snapshot");
   a.write("sample.config",raw(5));
   check(integer(a.load().document())==5,"Replacing a primed file invalidates its cached document");
 });
 std::cout<<"PASS_IMMUTABLE_CONFIG "<<families<<" families "<<assertions<<" assertions\n";return 0;
}catch(const std::exception& e){std::cerr<<"FAIL_IMMUTABLE_CONFIG "<<e.what()<<'\n';return 1;}}
