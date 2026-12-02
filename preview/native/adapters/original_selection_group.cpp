#include "../platform/utf8_path.hpp"
#include "original_payload_io.hpp"
#include "original_storage_defaults.hpp"
#include "original_selection_group.hpp"
#include "file_policy_commands.hpp"
#include "file_storage_selection_source.hpp"
#include "biglybtc/file_selection_intent.hpp"
#include "biglybtc/file_storage_selection.hpp"
#include "torrent_state.hpp"
#include "torrent_intake.hpp"
#include <algorithm>
#include <array>
#include <climits>
#include <map>
#include <openssl/evp.h>
#include <set>

namespace biglybtc::storage {
namespace {
namespace fs=std::filesystem;
using namespace fileop;
using platform::pathFromUtf8;
using platform::pathToUtf8;
using Node=core::Node;using Kind=OriginalStorageKind;
using Source=detail::StorageSelectionSource;using File=detail::StorageSelectionFile;
using Observer=void(*)(OriginalSelectionGroupStage);
constexpr std::size_t Maximum=64*1024*1024;
constexpr std::string_view Journal=".BiglyBTC.linear-to-compact",Saving=".BiglyBTC.linear-to-compact.saving";
constexpr std::string_view Magic="BIGLYBTC-UNSKIP-GROUP-1\n";
template<class T>T take(std::expected<T,Error> value){if(!value){throw Failure{value.error()};}return std::move(*value);}
void done(std::expected<void,Error> value){if(!value){throw Failure{value.error()};}}
template<class F>auto guarded(F&& call)->decltype(call()){
  try{return call();}catch(const Failure& e){return std::unexpected(e.error);}
  catch(...){return std::unexpected(Error{ErrorCode::Io,"Selection conversion interrupted;retain pending group for stopped recovery"});}
}
void observe(Observer call,OriginalSelectionGroupStage stage){if(call){call(stage);}}
std::string b(std::string_view s){return std::to_string(s.size())+':'+std::string(s);}
std::string i(std::uint64_t n){require(n<=INT64_MAX,ErrorCode::Unsupported,"Selection value exceeds journal range");return 'i'+std::to_string(n)+'e';}
std::string dict(const std::map<std::string,std::string>& values){std::string out="d";for(const auto&[key,value]:values){out+=b(key)+value;}return out+'e';}
core::Document parse(std::string s){auto limits=compatibleConfigLimits();limits.inputBytes=limits.stringBytes=Maximum;auto d=core::Document::parse(std::move(s),limits);require(d&&d->root().type==Node::Type::Dictionary,ErrorCode::InvalidFormat,"Invalid selection dictionary");return std::move(*d);}
std::string encoded(const Node& n){auto limits=compatibleConfigLimits();limits.inputBytes=limits.stringBytes=Maximum;auto value=core::encodeValue(n,limits);require(value.has_value(),ErrorCode::InvalidFormat,"Selection value exceeds bounds");return std::move(*value);}
const Node& field(const Node& n,std::string_view key,Node::Type type){const auto* p=n.find(key);require(p&&p->type==type,ErrorCode::InvalidFormat,"Missing selection journal field");return *p;}
std::string text(const Node& n,std::string_view key){return std::string(field(n,key,Node::Type::Bytes).bytes);}
std::uint64_t number(const Node& n,std::string_view key){const auto v=field(n,key,Node::Type::Integer).integer;require(v>=0,ErrorCode::InvalidFormat,"Negative selection journal value");return static_cast<std::uint64_t>(v);}
void put(core::Document& d,std::string_view key,std::string value){require(d.replaceValue(key,std::move(value)).has_value(),ErrorCode::InvalidFormat,"Selection edit exceeds bounds");}
std::string normalizedAttributes(std::string attrs){auto d=parse(std::move(attrs));for(const auto* key:{"storetypes","resumecomplete","BiglyBTC.compactConversion"}){require(d.eraseValue(key).has_value(),ErrorCode::InvalidFormat,"Cannot normalize selection attributes");}return encoded(d.root());}
std::string stamp(const FileStamp& s){return dict({{"device",i(s.device)},{"inode",i(s.inode)},{"bytes",i(s.size)},{"mtime",i(s.modified.tv_sec)},{"mtimeNs",i(s.modified.tv_nsec)},{"ctime",i(s.changed.tv_sec)},{"ctimeNs",i(s.changed.tv_nsec)}});}
bool sameStamp(const FileStamp& s,const Node& n){return s.links==1&&s.owned&&s.regular&&s.size>=0&&number(n,"device")==static_cast<std::uint64_t>(s.device)&&number(n,"inode")==static_cast<std::uint64_t>(s.inode)&&number(n,"bytes")==static_cast<std::uint64_t>(s.size)&&number(n,"mtime")==static_cast<std::uint64_t>(s.modified.tv_sec)&&number(n,"mtimeNs")==static_cast<std::uint64_t>(s.modified.tv_nsec)&&number(n,"ctime")==static_cast<std::uint64_t>(s.changed.tv_sec)&&number(n,"ctimeNs")==static_cast<std::uint64_t>(s.changed.tv_nsec);}
Fd payload(const File& file){
  require(file.stamp.has_value(),ErrorCode::Missing,"Selection conversion requires present owned data");
  const auto parent=directory(file.path.parent_path());
  auto native=take(detail::openOriginalPayloadAt(parent.get(),file.path.filename(),detail::OriginalPayloadAccess::ReadWrite));
  const auto held=heldFileStamp(native.get());
  require(unchanged(held,*file.stamp)&&held.links==1,ErrorCode::Conflict,"Selection payload changed before open");
  return Fd(native.release());
}
std::string rangeHash(FileHandle fd,std::uint64_t offset,std::uint64_t size){
  require(offset<=INT64_MAX&&size<=static_cast<std::uint64_t>(INT64_MAX)-offset,ErrorCode::InvalidFormat,"Selection hash range overflow");
  std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> md(EVP_MD_CTX_new(),EVP_MD_CTX_free);require(md&&EVP_DigestInit_ex(md.get(),EVP_sha256(),nullptr)==1,ErrorCode::Io,"Cannot initialize selection digest");
  std::array<char,65536> buffer{};for(std::uint64_t at=0;at<size;){const auto count=static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(),size-at));const auto n=detail::readStateAt(fd,buffer.data(),count,offset+at);require(n>0&&EVP_DigestUpdate(md.get(),buffer.data(),static_cast<std::size_t>(n))==1,ErrorCode::Io,"Cannot read selection range");at+=static_cast<std::uint64_t>(n);}
  std::array<unsigned char,32> value{};unsigned sizeOut=0;require(EVP_DigestFinal_ex(md.get(),value.data(),&sizeOut)==1&&sizeOut==value.size(),ErrorCode::Io,"Cannot finalize selection digest");constexpr char hex[]="0123456789abcdef";std::string out;for(auto c:value){out+=hex[c>>4];out+=hex[c&15];}return out;
}
core::TorrentHash decodeHash(std::string hex){require(hex.size()==40||hex.size()==64,ErrorCode::InvalidFormat,"Invalid group hash length");std::string raw;for(std::size_t p=0;p<hex.size();p+=2){const auto digit=[](char c){return c>='0'&&c<='9'?c-'0':c>='A'&&c<='F'?c-'A'+10:-1;};const auto a=digit(hex[p]),z=digit(hex[p+1]);require(a>=0&&z>=0,ErrorCode::InvalidFormat,"Invalid group hash");raw+=static_cast<char>((a<<4)|z);}auto result=core::TorrentHash::parse(raw);require(result.has_value(),ErrorCode::InvalidFormat,"Invalid group hash value");return *result;}
struct Inventory {core::Document document;core::LibrarySnapshot library;core::SavedDownload saved;std::string row;};
Inventory inventory(const ProfileLease& lease,const core::TorrentHash& hash){auto raw=read(pathFromUtf8(profilePath(lease))/"downloads.config",Maximum);require(raw.bytes.has_value(),ErrorCode::Missing,"Selection inventory absent");auto document=parse(*raw.bytes);auto library=core::readLibrary(document);require(library&&library->issues.empty(),ErrorCode::InvalidFormat,"Selection inventory invalid");std::optional<core::SavedDownload> saved;for(const auto& row:library->downloads){if(row.hash&&*row.hash==hash){require(!saved,ErrorCode::Conflict,"Duplicate selection identity");saved=row;}}require(saved&&saved->persistent,ErrorCode::Missing,"Selected persistent download absent");const auto& row=library->legacyMap?document.root().children.at(saved->sourceIndex*2+1):document.find("downloads")->children.at(saved->sourceIndex);auto bytes=encoded(row);return {std::move(document),std::move(*library),std::move(*saved),std::move(bytes)};}
FileOperationRequest sourceRequest(const core::TorrentHash& hash,const std::string& row,const std::string& policy){return {hash,FileOperationKind::SetFilePolicies,{},policy,row};}
std::string currentPolicy(const std::string& row,std::size_t count){auto d=parse(row);auto policy=compat::originalFilePolicy(d.root(),count);require(policy.has_value(),ErrorCode::InvalidFormat,"Invalid current group priorities");auto encoding=compat::encodeOriginalFilePolicy(*policy);require(encoding.has_value(),ErrorCode::InvalidFormat,"Invalid current group policy encoding");return *encoding;}
void missingAllowed(const File& f,const Node& attrs,const std::string& row){
  require(!f.stamp,ErrorCode::Conflict,"Missing group source appeared");auto saved=parse(row);const auto* allocated=saved.find("allocated");if(!allocated||static_cast<std::uint32_t>(number(saved.root(),"allocated"))!=1){return;}
  const auto& all=field(attrs,"BiglyBTC.selectionAbsent",Node::Type::Dictionary);const auto& proof=field(all,std::to_string(f.index),Node::Type::Dictionary);require(proof.children.size()==8&&text(proof,"path")==pathToUtf8(f.path),ErrorCode::Conflict,"Missing group source lacks its original absence receipt");auto anchor=directory(pathFromUtf8(text(proof,"anchor")));const auto id=heldFileStamp(anchor.get());const auto& device=field(proof,"device",Node::Type::Bytes);const auto& inode=field(proof,"inode",Node::Type::Bytes);require(id.owned&&device.bytes==std::to_string(id.device)&&inode.bytes==std::to_string(id.inode),ErrorCode::Conflict,"Missing group source volume changed");
}
bool needsHandoff(const Source& source){if(std::ranges::any_of(source.files,[](const auto& f){return !f.stamp;})){return true;}auto attrs=parse(source.requestedAttributes);if(const auto* receipts=attrs.find("BiglyBTC.selectionAbsent")){require(receipts->type==Node::Type::Dictionary,ErrorCode::InvalidFormat,"Invalid group absence receipts");if(!receipts->children.empty()){return true;}}for(const auto* key:{"dnd_pfx","dnd_sf","dnd_al"}){if(const auto* n=attrs.find(key)){require(n->type==Node::Type::Bytes,ErrorCode::InvalidFormat,"Invalid group DND setting");if(!n->bytes.empty()){return true;}}}return false;}
FileOperationRequest handoffRequest(const core::Document& record,const core::TorrentHash& hash){auto request=sourceRequest(hash,text(record.root(),"row"),text(record.root(),"policy"));request.postSkipIntentEncoding=text(record.root(),"mask");return request;}

std::vector<std::int32_t> kinds(const Node& attrs){const auto& list=field(attrs,"storetypes",Node::Type::List);require(!list.children.empty()&&list.children.size()<=10000,ErrorCode::InvalidFormat,"Selection requires complete storage kinds");std::vector<std::int32_t> result;for(const auto& n:list.children){require(n.type==Node::Type::Bytes&&(n.bytes=="L"||n.bytes=="C"||n.bytes=="R"||n.bytes=="X"),ErrorCode::InvalidFormat,"Unknown selection storage kind");result.push_back(n.bytes=="L"?1:n.bytes=="C"?2:n.bytes=="R"?3:4);}return result;}
struct Intent {std::vector<std::int32_t> before,after;std::vector<std::uint8_t> converted;};
Intent intent(const Node& attrs,const std::string& beforeRow,const std::string& policy,const std::string& mask){
  Intent result;result.before=kinds(attrs);result.after=result.before;result.converted.resize(result.before.size());auto chosen=parse(mask);auto read=compat::readOriginalFileSelectionIntent(chosen.root(),result.before.size());require(read&&!read->skipped,ErrorCode::InvalidFormat,"Invalid group unskip mask");
  auto row=parse(beforeRow);auto before=compat::originalFilePolicy(row.root(),result.before.size());std::vector<OriginalStorageKind> constructorKinds;for(const auto kind:result.before){constructorKinds.push_back(static_cast<OriginalStorageKind>(kind));}const auto canonical=take(readOriginalFilePolicies(row.root(),constructorKinds));put(row,"file_priorities_c",policy);auto after=compat::originalFilePolicy(row.root(),result.before.size());require(before&&after,ErrorCode::InvalidFormat,"Invalid group policy");
  for(std::size_t p=0;p<result.before.size();++p){const bool captured=(result.before[p]==2||result.before[p]==4)&&!(*before)[p].skipped&&(*after)[p].skipped&&(*before)[p].priority==0&&(*after)[p].priority==0&&canonical.restored[p]==(*after)[p];require(read->changed[p]?!(*after)[p].skipped:((*before)[p]==(*after)[p]||captured),ErrorCode::InvalidFormat,"Group policy changes outside selected mask");}
  auto plan=compat::originalSkipStoragePlan(result.before,read->changed,false);require(plan&&!plan->empty(),ErrorCode::InvalidFormat,"Group contains no C/X conversion");for(const auto& step:*plan){for(std::size_t p=0;p<step.files.size();++p){if(step.files[p]){result.after[p]=step.target;result.converted[p]=1;}}}return result;
}
std::string afterRow(const std::string& row,const std::string& policy){auto value=parse(row);put(value,"file_priorities_c",policy);return encoded(value.root());}
std::optional<std::string> control(const Source& source,std::size_t index,Kind kind){const auto leaf=originalControlLeaf(index,kind);for(const auto& c:source.controls){if(c.path.filename()==leaf&&c.before.bytes){return c.before.bytes;}}for(const auto& c:source.controls){if(c.path.filename()==leaf+".bak"&&c.before.bytes){return c.before.bytes;}}return {};}
bool ownCompactIntent(const Node& attrs,const File& file){if(const auto* list=attrs.find("BiglyBTC.compactConversion")){require(list->type==Node::Type::List,ErrorCode::InvalidFormat,"Malformed compact group intent");for(const auto& row:list->children){if(number(row,"index")==file.index){require(file.stamp&&number(row,"device")==static_cast<std::uint64_t>(file.stamp->device)&&number(row,"inode")==static_cast<std::uint64_t>(file.stamp->inode),ErrorCode::Conflict,"Compact group intent inode differs");return true;}}}return false;}
bool prefix(const fs::path& path){
  const auto named=inspect(path);if(!named){return false;}
  const auto parent=directory(path.parent_path());const auto fd=take(detail::openStateFile(parent.get(),path.filename()));
  const auto held=heldFileStamp(fd.get());require(unchanged(held,*named)&&held.links==1,ErrorCode::Conflict,"Pending storage journal changed");
  std::array<char,64> bytes{};const auto count=detail::readStateAt(fd.get(),bytes.data(),Magic.size(),0);
  require(count>=0,ErrorCode::Io,"Cannot read pending storage journal");
  return count==static_cast<std::ptrdiff_t>(Magic.size())&&std::string_view(bytes.data(),Magic.size())==Magic;
}
std::string envelope(const std::string& body){return std::string(Magic)+dict({{"payload",b(body)},{"sha256",b(digest(body))}});}
core::Document decode(const Raw& raw){require(raw.bytes&&raw.bytes->starts_with(Magic),ErrorCode::InvalidFormat,"Wrong selection journal magic");auto outer=parse(raw.bytes->substr(Magic.size()));auto body=text(outer.root(),"payload");require(text(outer.root(),"sha256")==digest(body),ErrorCode::InvalidFormat,"Selection journal checksum differs");auto d=parse(std::move(body));require(number(d.root(),"version")==1,ErrorCode::InvalidFormat,"Unknown group version");return d;}
std::string makeRecord(const ProfileLease& lease,const FileOperationRequest& request,const Source& source,const Intent& desired){
  std::string files="l";for(const auto& file:source.files){auto fields=std::map<std::string,std::string>{{"index",i(file.index)},{"path",b(pathToUtf8(file.path))},{"offset",i(file.geometry.torrentOffset)},{"bytes",i(file.geometry.fileBytes)},{"piece",i(file.geometry.pieceBytes)},{"requested",i(static_cast<unsigned>(file.requested))},{"physical",i(static_cast<unsigned>(file.physical))}};
    if(file.stamp){fields["stamp"]=stamp(*file.stamp);}else{fields["stamp"]="le";}
    if(desired.converted[file.index]){if(!file.stamp){missingAllowed(file,parse(source.requestedAttributes).root(),source.row);require(!control(source,file.index,Kind::Compact)&&!control(source,file.index,Kind::Reordered),ErrorCode::Conflict,"Missing group data retains original controls");files+=dict(fields);continue;}
      require(!control(source,file.index,desired.before[file.index]==2?Kind::Reordered:Kind::Compact),ErrorCode::Unsupported,"Converted group file has conflicting control families");
      auto fd=payload(file);const auto bytes=control(source,file.index,file.physical);require(bytes.has_value(),ErrorCode::Unsupported,"Packed group requires existing valid original controls");
      require(file.physical==(desired.before[file.index]==2?Kind::Compact:Kind::ReorderedCompact)||file.physical==(desired.before[file.index]==2?Kind::Compact:Kind::Reordered),ErrorCode::Unsupported,"Requested and physical group kinds differ");
      auto owner=take(OriginalControl::open(lease,request.hash.hex(),file.index,file.physical,false));require(owner!=nullptr,ErrorCode::Missing,"Group control directory absent");auto accepted=take(owner->loadValidated(file.geometry));require(accepted==bytes,ErrorCode::Conflict,"Group control selection differs");auto io=take(OriginalFileIo::open(fd.get(),file.geometry,file.physical,accepted,{},false,false));require(!io.recoveryPending(),ErrorCode::Unsupported,"Group cannot resolve a pending reordered swap");
      if(desired.before[file.index]==2){require(file.geometry.pieceBytes<=256*1024*1024,ErrorCode::Unsupported,"Group compact piece exceeds stream bound");fields["prefixHash"]=b(rangeHash(fd.get(),0,static_cast<std::uint64_t>(file.stamp->size)));}
    }
    files+=dict(fields);
  }
  std::string controls="l";for(const auto& c:source.controls){controls+=dict({{"path",b(pathToUtf8(c.path))},{"before",c.before.bytes?b(*c.before.bytes):"le"},{"stamp",c.before.stamp?stamp(*c.before.stamp):"le"}});}
  return dict({{"version",i(1)},{"profile",b(profilePath(lease))},{"device",i(source.profileDevice)},{"inode",i(source.profileInode)},{"hash",b(request.hash.hex())},{"row",b(source.row)},{"policy",b(*request.selectionPolicyEncoding)},{"mask",b(*request.selectionIntentEncoding)},{"attributes",b(source.requestedAttributes)},{"info",b(source.infoSha256)},{"filename",b(source.filenameConversions)},{"decoder",i(source.decoderShowAll)},{"pieces",i(source.pieceCount)},{"files",files+'e'},{"controls",controls+'e'}});
}
void writeJournal(const ProfileLease& lease,const std::string& bytes,Observer observer){
  const auto root=pathFromUtf8(profilePath(lease));
  require(!inspect(root/Journal)&&!inspect(root/Saving),ErrorCode::Conflict,"Another storage journal appeared");
  const auto fd=take(detail::stageStateFile(lease.directoryHandle(),Saving,bytes,0600));
  sync(fd.get());observe(observer,OriginalSelectionGroupStage::SavingSynced);
  done(detail::publishStateFile(lease.directoryHandle(),Saving,Journal,fd.get(),false));
  sync(lease.directoryHandle());observe(observer,OriginalSelectionGroupStage::JournalSynced);
}
// Validate the complete current source and ALL candidate controls before any
// state/payload write. Journal fields never grant arbitrary paths or geometry.
struct Work {File file;Fd fd;std::shared_ptr<OriginalControl> control;std::optional<OriginalFileIo> io;bool complete=false;std::uint64_t originalBytes=0;};
struct Prepared {core::TorrentHash hash;std::string row,policy;Intent desired;Source source;std::vector<Work> files;};
Prepared prepare(const ProfileLease& lease,const core::Document& record){const auto& root=record.root();auto hash=decodeHash(text(root,"hash"));auto before=parse(text(root,"attributes"));auto desired=intent(before.root(),text(root,"row"),text(root,"policy"),text(root,"mask"));
  auto saved=inventory(lease,hash);const auto expectedAfter=afterRow(text(root,"row"),text(root,"policy"));require(saved.row==text(root,"row")||saved.row==expectedAfter,ErrorCode::Conflict,"Group saved row changed");auto source=take(detail::readStorageSelectionSource(lease,sourceRequest(hash,saved.row,currentPolicy(saved.row,desired.before.size()))));
  require(text(root,"profile")==profilePath(lease)&&source.profileDevice==number(root,"device")&&source.profileInode==number(root,"inode")&&source.pieceCount==number(root,"pieces")&&source.infoSha256==text(root,"info")&&source.filenameConversions==text(root,"filename")&&source.decoderShowAll==static_cast<bool>(number(root,"decoder"))&&number(root,"decoder")<=1,ErrorCode::Conflict,"Group source/profile/context changed");
  auto current=parse(source.requestedAttributes);require(normalizedAttributes(source.requestedAttributes)==normalizedAttributes(text(root,"attributes")),ErrorCode::Conflict,"Group original attributes changed");
  const auto* oldHint=before.find("resumecomplete"),*hint=current.find("resumecomplete");const bool sameHint=bool(oldHint)==bool(hint)&&(!hint||encoded(*oldHint)==encoded(*hint));require(sameHint||(hint&&hint->type==Node::Type::Integer&&hint->integer==1),ErrorCode::Conflict,"Group resume hint changed outside its conversion");
  if(const auto* pending=current.find("BiglyBTC.compactConversion")){require(pending->type==Node::Type::List,ErrorCode::InvalidFormat,"Invalid group conversion progress");for(const auto& row:pending->children){const auto index=number(row,"index");require(index<desired.converted.size()&&desired.converted[index]&&desired.before[index]==2,ErrorCode::Conflict,"Group contains an unrelated compact conversion intent");}}
  auto currentKinds=kinds(current.root());require(currentKinds.size()==desired.before.size(),ErrorCode::Conflict,"Group file census changed");

  for(std::size_t p=0;p<currentKinds.size();++p){require(currentKinds[p]==desired.before[p]||(desired.converted[p]&&currentKinds[p]==desired.after[p]),ErrorCode::Conflict,"Group requested kinds changed");}
  const auto& rows=field(root,"files",Node::Type::List);require(rows.children.size()==source.files.size(),ErrorCode::InvalidFormat,"Group physical census differs");std::vector<Work> work;std::set<std::size_t> converted;
  for(std::size_t n=0;n<source.files.size();++n){const auto& f=source.files[n];const auto& old=rows.children[n];require(f.index==number(old,"index")&&f.index<desired.before.size()&&f.path==pathFromUtf8(text(old,"path"))&&f.geometry.torrentOffset==number(old,"offset")&&f.geometry.fileBytes==number(old,"bytes")&&f.geometry.pieceBytes==number(old,"piece")&&number(old,"requested")==static_cast<std::uint64_t>(desired.before[f.index]),ErrorCode::Conflict,"Group mapping/geometry changed");
    const auto* oldStamp=old.find("stamp");require(oldStamp!=nullptr,ErrorCode::InvalidFormat,"Group stamp missing");
    if(!desired.converted[f.index]){require(f.requested==static_cast<Kind>(desired.before[f.index])&&static_cast<unsigned>(f.physical)==number(old,"physical")&&(f.stamp?sameStamp(*f.stamp,*oldStamp):(oldStamp->type==Node::Type::List&&oldStamp->children.empty())),ErrorCode::Conflict,"Unconverted group source changed");continue;}
    converted.insert(f.index);if(oldStamp->type==Node::Type::List){require(oldStamp->children.empty()&&!f.stamp,ErrorCode::Conflict,"Missing group payload appeared");missingAllowed(f,before.root(),text(root,"row"));require(!control(source,f.index,Kind::Compact)&&!control(source,f.index,Kind::Reordered)&&!ownCompactIntent(current.root(),f),ErrorCode::Conflict,"Missing group payload acquired controls");const bool complete=currentKinds[f.index]==desired.after[f.index];require(currentKinds[f.index]==desired.before[f.index]||complete,ErrorCode::Conflict,"Missing group requested type changed");work.push_back({f,Fd{},{},std::nullopt,complete,0});continue;}require(f.stamp&&oldStamp->type==Node::Type::Dictionary&&static_cast<std::uint64_t>(f.stamp->device)==number(*oldStamp,"device")&&static_cast<std::uint64_t>(f.stamp->inode)==number(*oldStamp,"inode"),ErrorCode::Conflict,"Converted group payload replaced or absent");auto fd=payload(f);auto owner=take(OriginalControl::open(lease,hash.hex(),f.index,static_cast<Kind>(desired.before[f.index]),false));require(owner!=nullptr,ErrorCode::Missing,"Group control directory missing");bool complete=false;
    const auto accepted=take(owner->loadValidated(f.geometry));const bool pending=ownCompactIntent(current.root(),f);
    if(desired.before[f.index]==2){require(static_cast<Kind>(number(old,"physical"))==Kind::Compact&&static_cast<std::uint64_t>(f.stamp->size)<=f.geometry.fileBytes&&static_cast<std::uint64_t>(f.stamp->size)>=number(*oldStamp,"bytes"),ErrorCode::Conflict,"Group compact extent differs");require(rangeHash(fd.get(),0,number(*oldStamp,"bytes"))==text(old,"prefixHash"),ErrorCode::Conflict,"Group compact preimage changed");
      complete=currentKinds[f.index]==1&&!pending&&!accepted;require(!complete||static_cast<std::uint64_t>(f.stamp->size)==f.geometry.fileBytes,ErrorCode::Conflict,"Completed group linear extent differs");require(complete||accepted.has_value()||(pending&&currentKinds[f.index]==1&&static_cast<std::uint64_t>(f.stamp->size)==f.geometry.fileBytes),ErrorCode::Conflict,"Unfinished group compact control missing");
      if(!pending&&!complete){require(sameStamp(*f.stamp,*oldStamp)&&currentKinds[f.index]==2,ErrorCode::Conflict,"Unjournalled compact group mutation");}
    }else{require(sameStamp(*f.stamp,*oldStamp)&&accepted.has_value()&&!pending,ErrorCode::Conflict,"Group reordered source changed");complete=currentKinds[f.index]==3;}
    const auto ioKind=desired.before[f.index]==2&&!accepted?Kind::Linear:complete?Kind::Reordered:static_cast<Kind>(number(old,"physical"));
    auto io=take(OriginalFileIo::open(fd.get(),f.geometry,ioKind,accepted,owner->publisher(),false,pending&&ioKind==Kind::Compact));require(!io.recoveryPending(),ErrorCode::Conflict,"Group reordered recovery is pending");
    require(saved.row!=expectedAfter||complete||expectedAfter==text(root,"row"),ErrorCode::Conflict,"Group flags appeared before conversion acknowledgement");work.push_back({f,std::move(fd),std::move(owner),std::move(io),complete,number(*oldStamp,"bytes")});
  }
  for(std::size_t p=0;p<desired.converted.size();++p){require(!desired.converted[p]||converted.contains(p),ErrorCode::InvalidFormat,"Group includes padding or an absent mapping");}
  const auto& controls=field(root,"controls",Node::Type::List);require(controls.children.size()==source.controls.size(),ErrorCode::InvalidFormat,"Group control census differs");
  for(std::size_t n=0;n<source.controls.size();++n){const auto& now=source.controls[n];const auto& old=controls.children[n];require(now.path==pathFromUtf8(text(old,"path")),ErrorCode::InvalidFormat,"Group control path differs");bool retired=false;
    for(const auto& w:work){if(desired.before[w.file.index]==2){const auto leaf=originalControlLeaf(w.file.index,Kind::Compact);if(now.path.filename()==leaf||now.path.filename()==leaf+".bak"){retired=currentKinds[w.file.index]==1;}}}
    const auto* bytes=old.find("before"),*s=old.find("stamp");require(bytes&&s,ErrorCode::InvalidFormat,"Group control preimage missing");const auto beforeBytes=bytes->type==Node::Type::Bytes?std::optional<std::string>(bytes->bytes):std::nullopt;require(beforeBytes||(bytes->type==Node::Type::List&&bytes->children.empty()),ErrorCode::InvalidFormat,"Invalid optional group control");
    if(!now.before.bytes&&retired){continue;}require(now.before.bytes==beforeBytes&&(!now.before.stamp||(s->type==Node::Type::Dictionary&&sameStamp(*now.before.stamp,*s))),ErrorCode::Conflict,"Group original control changed");
    if(now.before.bytes){const auto it=std::ranges::find_if(work,[&](const Work& w){const auto leaf=originalControlLeaf(w.file.index,static_cast<Kind>(desired.before[w.file.index]));return now.path.filename()==leaf||now.path.filename()==leaf+".bak";});if(it!=work.end()){done(OriginalFileIo::validateControl(it->file.geometry,static_cast<Kind>(desired.before[it->file.index]),*now.before.bytes));}}
  }
  return {hash,std::move(saved.row),text(root,"policy"),std::move(desired),std::move(source),std::move(work)};
}
void publishPolicy(const ProfileLease& lease,const Prepared& work){auto config=take(ConfigFile::load(lease,"downloads.config"));auto library=take(core::readLibrary(config.document()).transform_error([](const auto&){return Error{ErrorCode::InvalidFormat,"Invalid group inventory"};}));require(library.issues.empty(),ErrorCode::InvalidFormat,"Invalid group inventory issues");const core::SavedDownload* selected=nullptr;for(const auto& row:library.downloads){if(row.hash&&*row.hash==work.hash){require(!selected,ErrorCode::Conflict,"Duplicate group identity");selected=&row;}}require(selected!=nullptr,ErrorCode::Conflict,"Group selected row missing");const auto* rows=config.document().find("downloads");const auto& current=library.legacyMap?config.document().root().children.at(selected->sourceIndex*2+1):rows->children.at(selected->sourceIndex);const auto before=encoded(current);const auto after=afterRow(work.row,work.policy);require(before==work.row||before==after,ErrorCode::Conflict,"Group row changed before final flags");if(before==after){return;}
  auto updated=parse(before);put(updated,"file_priorities_c",work.policy);if(library.legacyMap){require(config.document().replaceValue(*selected->legacyKey,updated.serialize()).has_value(),ErrorCode::InvalidFormat,"Cannot edit legacy group row");}else{std::string list="l";for(std::size_t n=0;n<rows->children.size();++n){list+=n==selected->sourceIndex?updated.serialize():encoded(rows->children[n]);}require(config.document().replaceValue("downloads",list+'e').has_value(),ErrorCode::InvalidFormat,"Cannot edit group row");}done(config.save(lease));
}
void releasePayloads(Prepared& work) {
  for(auto& file:work.files){file.io.reset();file.fd={};}
}
OriginalCompactionResult execute(const ProfileLease& lease,const Raw& journal,Observer observer,void(*conversion)(OriginalStorageConversionStage),bool recovered){const auto record=decode(journal);auto work=prepare(lease,record);check(pathFromUtf8(profilePath(lease))/Journal,journal,Maximum);done(requireNoPendingSubscriptionAcquisition(lease));
  if(hasPendingFileOperation(lease)){require(needsHandoff(work.source)&&std::ranges::all_of(work.files,[](const auto& f){return f.complete;}),ErrorCode::Conflict,"Unexpected file operation before selection conversion completion");releasePayloads(work);done(detail::handoffSelectionFileOperation(lease,handoffRequest(record,work.hash),journal,observer));std::uint64_t before=0,after=0;for(const auto& file:work.files){before+=file.originalBytes;if(file.file.stamp){after+=file.file.stamp->size;}}OriginalCompactionResult result{work.hash,0,before,after,true};result.selectionExpanded=true;result.convertedFiles=work.files.size();return result;}
  auto store=take(TorrentStateStore::open(lease));auto state=take(store.beginUpdate(lease,work.hash));
  auto resume=parse(state.document().find("resume")?encoded(*state.document().find("resume")):"de");auto data=parse(resume.find("data")?encoded(*resume.find("data")):"de");
  put(data,"valid","i0e");put(data,"blocks","de");put(data,"resume data",b(std::string(static_cast<std::size_t>(work.source.pieceCount),'\2')));put(resume,"data",data.serialize());done(state.replaceSection("resume",resume.serialize()));
  auto attrs=parse(work.source.requestedAttributes);put(attrs,"resumecomplete","i1e");done(state.replaceSection("attributes",attrs.serialize()));done(store.save(lease,state));observe(observer,OriginalSelectionGroupStage::ResumePublished);
  std::uint64_t oldBytes=0,newBytes=0;std::size_t count=0;for(const auto kind:{2,4}){for(auto& file:work.files){if(work.desired.before[file.file.index]!=kind){continue;}++count;oldBytes+=file.originalBytes;
    for(const auto& pinned:work.files){if(!pinned.file.stamp){require(!inspect(pinned.file.path),ErrorCode::Conflict,"Missing group payload appeared before conversion");continue;}const auto named=inspect(pinned.file.path);require(named&&unchanged(*named,heldFileStamp(pinned.fd.get())),ErrorCode::Conflict,"Group payload name changed before conversion");}if(!file.complete){
    if(!file.file.stamp){const auto* currentAttrs=state.document().find("attributes");require(currentAttrs,ErrorCode::InvalidFormat,"Missing converted group attributes");auto updated=parse(encoded(*currentAttrs));auto types=kinds(updated.root());types[file.file.index]=work.desired.after[file.file.index];std::string values="l";for(auto type:types){values+=type==1?"1:L":type==2?"1:C":type==3?"1:R":"1:X";}put(updated,"storetypes",values+'e');done(state.replaceSection("attributes",updated.serialize()));done(store.save(lease,state));}
    else if(kind==2){done(expandOwnedOriginalCompact(lease,store,state,file.file.index,file.fd.get(),*file.io,file.control,conversion));}
    else{done(unskipOwnedOriginalReordered(lease,store,state,file.file.index,file.fd.get(),*file.io,file.control,conversion,true));}
  }if(file.file.stamp){const auto current=heldFileStamp(file.fd.get());newBytes+=static_cast<std::uint64_t>(current.size);}observe(observer,OriginalSelectionGroupStage::FileConverted);}}
  // Re-read the full mapping,other torrents,controls and completed kinds before
  // changing skipped fields. Partial conversion is retained,never rolled back.
  releasePayloads(work);
  (void)prepare(lease,record);done(requireNoPendingSubscriptionAcquisition(lease));if(needsHandoff(work.source)){done(detail::handoffSelectionFileOperation(lease,handoffRequest(record,work.hash),journal,observer));observe(observer,OriginalSelectionGroupStage::PoliciesPublished);observe(observer,OriginalSelectionGroupStage::Completed);OriginalCompactionResult result{work.hash,0,oldBytes,newBytes,recovered};result.selectionExpanded=true;result.convertedFiles=count;return result;}publishPolicy(lease,work);observe(observer,OriginalSelectionGroupStage::PoliciesPublished);check(pathFromUtf8(profilePath(lease))/Journal,journal,Maximum);erase(pathFromUtf8(profilePath(lease))/Journal,*journal.stamp);observe(observer,OriginalSelectionGroupStage::Completed);OriginalCompactionResult result{work.hash,0,oldBytes,newBytes,recovered};result.selectionExpanded=true;result.convertedFiles=count;return result;
}
}
std::expected<bool,Error> convertOriginalSelectionGroup(const ProfileLease& lease,const FileOperationRequest& request,Observer observer,void(*conversion)(OriginalStorageConversionStage)){
 return guarded([&]()->std::expected<bool,Error>{require(request.kind==FileOperationKind::SetFilePolicies&&request.selectionPolicyEncoding&&request.expectedSelectionEntry&&request.selectionIntentEncoding,ErrorCode::InvalidFormat,"Group requires complete explicit selection");require(!hasPendingOriginalCompaction(lease)&&!hasPendingFileOperation(lease)&&!hasPendingTorrentIntake(lease),ErrorCode::Conflict,"Existing profile transaction prevents selection group");done(requireNoPendingSubscriptionAcquisition(lease));auto plain=request;plain.selectionIntentEncoding.reset();plain.postSkipIntentEncoding.reset();auto row=parse(*request.expectedSelectionEntry);auto mask=parse(*request.selectionIntentEncoding);const auto& bytes=field(mask.root(),"mask",Node::Type::Bytes);require(!bytes.bytes.empty()&&bytes.bytes.size()<=10000,ErrorCode::InvalidFormat,"Invalid group mask census");auto current=compat::originalFilePolicy(row.root(),bytes.bytes.size());require(current.has_value(),ErrorCode::InvalidFormat,"Invalid group input priorities");plain.selectionPolicyEncoding=*compat::encodeOriginalFilePolicy(*current);auto source=take(detail::readStorageSelectionSource(lease,plain));auto attrs=parse(source.requestedAttributes);auto desired=intent(attrs.root(),source.row,*request.selectionPolicyEncoding,*request.selectionIntentEncoding);
  bool physical=false;for(const auto& f:source.files){if(desired.converted[f.index]){physical=physical||control(source,f.index,Kind::Compact).has_value()||control(source,f.index,Kind::Reordered).has_value();if(f.geometry.fileBytes>f.geometry.pieceBytes-f.geometry.torrentOffset%f.geometry.pieceBytes){physical=true;}}}if(!physical){return false;}
  if(const auto* pending=attrs.find("BiglyBTC.compactConversion")){require(pending->type==Node::Type::List&&pending->children.empty(),ErrorCode::Conflict,"Earlier compact conversion needs its owner");}
  if(needsHandoff(source)){auto preflight=request;preflight.selectionIntentEncoding.reset();preflight.postSkipIntentEncoding=request.selectionIntentEncoding;auto checked=take(prepareFileOperation(lease,preflight));(void)checked;}
  const auto body=makeRecord(lease,request,source,desired);const Raw draft{envelope(body),{}};require(draft.bytes->size()<=Maximum,ErrorCode::InvalidFormat,"Group journal exceeds bounds");auto decoded=decode(draft);(void)prepare(lease,decoded);writeJournal(lease,*draft.bytes,observer);const auto journal=read(pathFromUtf8(profilePath(lease))/Journal,Maximum);(void)execute(lease,journal,observer,conversion,false);return true;
 });
}
std::expected<bool,Error> isOriginalSelectionGroupPending(const ProfileLease& lease){return guarded([&]()->std::expected<bool,Error>{const auto root=pathFromUtf8(profilePath(lease));return prefix(root/Journal)||prefix(root/Saving);});}
namespace {
std::expected<OriginalCompactionResult,Error> recoverOriginalSelectionGroupImpl(const ProfileLease& lease,
    Observer observer,void(*conversion)(OriginalStorageConversionStage),const core::TorrentHash* archivedHash=nullptr,
    const detail::ArchiveFileSelection* selection=nullptr){
 return guarded([&]()->std::expected<OriginalCompactionResult,Error>{done(requireNoPendingSubscriptionAcquisition(lease));const auto root=pathFromUtf8(profilePath(lease));auto journal=read(root/Journal,Maximum),saving=read(root/Saving,Maximum);
  if (selection) {
    const auto record = decode(journal.bytes ? journal : saving);
    const auto& fields = record.root();
    const auto before = parse(text(fields, "row"));
    const auto mask = parse(text(fields, "mask"));
    require(decodeHash(text(fields, "hash")) == *archivedHash && detail::matchesArchiveFileSelection(
        before.root(), mask.root(), text(fields, "policy"), *selection), ErrorCode::Conflict,
        "Storage conversion does not belong to the pending archive file selection");
  }
  if(!journal.bytes){require(saving.bytes.has_value(),ErrorCode::Missing,"Selection group absent");auto record=decode(saving);(void)prepare(lease,record);check(root/Saving,saving,Maximum);require(saving.stamp.has_value(),ErrorCode::Conflict,"Saved group stamp is absent");renamePayload(lease.directoryHandle(),Saving,*saving.stamp,lease.directoryHandle(),Journal);journal=read(root/Journal,Maximum);}
  else{require(!saving.bytes,ErrorCode::Conflict,"Unexpected second selection journal");}
  return execute(lease,journal,observer,conversion,true);
 });
}
}
std::expected<OriginalCompactionResult,Error> recoverOriginalSelectionGroup(const ProfileLease& lease,Observer observer,
    void(*conversion)(OriginalStorageConversionStage)) {
  return recoverOriginalSelectionGroupImpl(lease,observer,conversion);
}
std::expected<void,Error> detail::recoverArchiveSelectionGroup(const ProfileLease& lease, const core::TorrentHash& hash,
    const ArchiveFileSelection& action) {
  const auto recovered = recoverOriginalSelectionGroupImpl(lease,nullptr,nullptr,&hash,&action);
  if (!recovered) { return std::unexpected(recovered.error()); }
  return {};
}
}
