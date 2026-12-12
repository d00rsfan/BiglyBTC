// SPDX-License-Identifier: GPL-2.0-or-later
#include "metasearch_values.hpp"
#include "search_numbers.hpp"
#include "biglybtc/saved_search_engines.hpp"
#include <algorithm>
#include <bit>
#include <limits>
#include <new>
#include <set>
namespace biglybtc::search {
namespace {
using E=MetasearchValueError;using N=core::Node;
struct Failure {E error;std::string_view reason;};
void require(bool ok,E error,std::string_view reason="Malformed saved search definition"){if(!ok){throw Failure{error,reason};}}
bool utf8(std::string_view s){
  for(std::size_t i=0;i<s.size();){const auto lead=static_cast<unsigned char>(s[i++]);if(lead<128){continue;}unsigned count=0;std::uint32_t value=0,min=0;
    if(lead>=0xc2&&lead<=0xdf){count=1;value=lead&31;min=0x80;}else if(lead>=0xe0&&lead<=0xef){count=2;value=lead&15;min=0x800;}else if(lead>=0xf0&&lead<=0xf4){count=3;value=lead&7;min=0x10000;}else{return false;}
    if(count>s.size()-i){return false;}while(count--){const auto c=static_cast<unsigned char>(s[i++]);if((c&0xc0)!=0x80){return false;}value=(value<<6)|(c&63);}if(value<min||value>0x10ffff||(value>=0xd800&&value<=0xdfff)){return false;}
  }return true;
}
bool unique(const N& n){if(n.type==N::Type::Dictionary){std::set<std::string_view> keys;for(std::size_t i=0;i<n.children.size();i+=2){if(i+1>=n.children.size()||n.children[i].type!=N::Type::Bytes||!keys.insert(n.children[i].bytes).second){return false;}}}return std::ranges::all_of(n.children,[](const auto& c){return unique(c);});}
std::optional<std::string> text(const N& row,std::string_view key,std::size_t limit=4096){const auto* n=row.find(key);if(!n){return {};}require(n->type==N::Type::Bytes,E::Malformed);require(n->bytes.size()<=limit,E::Limit);require(utf8(n->bytes)&&n->bytes.find('\0')==n->bytes.npos,E::Malformed);return std::string(n->bytes);}
std::int32_t integer(const N& row,std::string_view key,std::int32_t fallback){const auto* n=row.find(key);if(!n){return fallback;}require(n->type==N::Type::Integer,E::Malformed);return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(n->integer));}
bool emptyText(const N& n,std::string_view key){auto value=text(n,key);return !value||value->empty();}
bool emptyList(const N& n,std::string_view key){const auto* p=n.find(key);return !p||(p->type==N::Type::List&&p->children.empty());}
#include "metasearch_pattern_syntax.inc"
MetasearchRecipe recipe(const N& n){
  require(n.type==N::Type::Dictionary&&unique(n),E::Malformed);const auto type=integer(n,"type",0);require(type==1||type==2||type==4,E::Unsupported,"This engine type is not supported");
  require(integer(n,"az_version",5)>=1&&integer(n,"az_version",5)<=5&&integer(n,"version",1)>=1,E::Unsupported,"This engine version is not supported");
  const auto selected=integer(n,"selected",0);require(selected==1||selected==2,E::Inactive,"This saved engine is not enabled");require(integer(n,"source",0)>=0&&integer(n,"source",0)<=3,E::Unsupported);
  const bool needsAuth=integer(n,"web.needs_auth",0)!=0;
  require(emptyText(n,"web.dl_link_css")&&emptyList(n,"l1_map")&&emptyList(n,"l2_map"),E::Unsupported,"This engine requires additional result transformations");
  const auto auth=text(n,"web.auth_method");require(!auth||*auth=="transparent"||*auth=="proxy",E::Unsupported);
  static_cast<void>(text(n,"web.login_page"));
  static_cast<void>(text(n,"web.full_cookies"));
  constexpr std::string_view allowed[]{"web.search_url_format","web.maps","web.needs_auth","web.auth_method","web.login_page","web.required_cookies","web.full_cookies","web.auto_date","web.time_zone","web.date_format","web.dl_link_css","web.icon_url"};
  for(std::size_t i=0;i<n.children.size();i+=2){const auto key=n.children[i].bytes;require(!(key.starts_with("web.")&&std::ranges::find(allowed,key)==std::end(allowed))&&key!="headers"&&key!="plugin_id"&&key!="plugin"&&key!="provider",E::Unsupported);}
  auto url=text(n,"web.search_url_format",2048);require(url&&!url->empty(),E::Malformed);auto expanded=expandMetasearchQuery(*url,"value");require(bool(expanded),expanded?E::Malformed:expanded.error(),"This query URL or method is not supported");
  MetasearchRecipe out;out.configuredUrl=std::move(*url);out.kind=type==1?MetasearchRecipeKind::Regex:type==2?MetasearchRecipeKind::Json:MetasearchRecipeKind::Rss;
  out.requiresAuthentication=needsAuth;
  if (const auto* names=n.find("web.required_cookies")) {
    require(names->type==N::Type::List&&names->children.size()<=64,E::Malformed,"Invalid saved cookie names");
    for (const auto& cookie:names->children) {
      require(cookie.type==N::Type::Bytes&&!cookie.bytes.empty()&&cookie.bytes.size()<=256&&
          std::ranges::all_of(cookie.bytes,[](unsigned char c){return c>=33&&c<=126&&c!=';'&&c!='=';}),
          E::Malformed,"Invalid saved cookie name");
      out.requiredCookies.emplace_back(cookie.bytes);
    }
  }
  const auto* maps=n.find("web.maps");require(maps&&maps->type==N::Type::List,E::Malformed);require(maps->children.size()<=64,E::Limit);
  const auto readRankSetting=[&](std::string_view key,float fallback){
    const auto setting=text(n,key,128);
    if(!setting){return fallback;}
    const auto decoded=parseMetasearchFloat(*setting);
    require(decoded.has_value(),E::Malformed,"Malformed saved rank setting");
    return *decoded;
  };
  out.rankBias=readRankSetting("rank_bias",1.0f);
  out.rankPreference=readRankSetting("pref_count",0.0f);
  if(type==4){require(maps->children.empty(),E::Unsupported);return out;}
  std::size_t captures=0;
  if(type==1){out.resultPattern=text(n,"regex.pattern",2048).value_or("");while(!out.resultPattern.empty()&&static_cast<unsigned char>(out.resultPattern.front())<=32){out.resultPattern.erase(0,1);}while(!out.resultPattern.empty()&&static_cast<unsigned char>(out.resultPattern.back())<=32){out.resultPattern.pop_back();}const auto syntax=inspectMetasearchPattern(out.resultPattern);require(bool(syntax)&&!syntax->nullable,E::Unsupported,"This result pattern is outside the bounded Java subset");captures=syntax->captures;}
  out.rankDivisorPath=text(n,"rank.divisor.path").value_or("");
  if(type!=2){require(out.rankDivisorPath.empty(),E::Unsupported);}
  out.resultPath=text(n,"json.path").value_or("");
  if(!out.resultPath.empty()){std::size_t offset=0;while(offset<out.resultPath.size()){const auto end=out.resultPath.find('.',offset);auto part=std::string_view(out.resultPath).substr(offset,end==std::string::npos?end:end-offset);require(!part.empty(),E::Unsupported);if(part.front()=='['){require(part.size()>2&&part.back()==']'&&std::ranges::all_of(part.substr(1,part.size()-2),[](unsigned char c){return c>='0'&&c<='9';}),E::Unsupported);}offset=end==std::string::npos?out.resultPath.size():end+1;}require(out.resultPath.back()!='.',E::Unsupported);}
  require(!maps->children.empty(),E::Unsupported);
  for(const auto& m:maps->children){require(m.type==N::Type::Dictionary,E::Malformed);auto name=text(m,"name");const auto field=integer(m,"field",0);auto filter=text(m,"post_filter",2048).value_or("");const auto filterSyntax=inspectMetasearchPattern(filter);require(bool(filterSyntax),E::Unsupported,"This post-filter is outside the bounded Java subset");if(!name){continue;}mappingSource(*name,type==1,captures);constexpr int fields[]{1,2,3,4,5,6,7,10,11,12,13,14,102,103,104,105,200};require(std::ranges::find(fields,field)!=std::end(fields)||(type==2&&field==201),E::Unsupported,"This engine uses an unsupported result field");out.mappings.push_back({std::move(*name),field,std::move(filter)});}
  return out;
}
}
std::optional<float> parseMetasearchFloat(std::string_view value) noexcept {
  return parseSearchFloat(value);
}
std::expected<MetasearchPatternInfo,E> inspectMetasearchPattern(std::string_view value){try{
  require(value.size()<=2048,E::Limit);require(std::ranges::all_of(value,[](unsigned char c){return c>=32&&c<=126;}),E::Unsupported);PatternSyntax parser{value};const bool nullable=parser.expression();require(parser.at==value.size(),E::Unsupported);return MetasearchPatternInfo{parser.captures,nullable};
}catch(const Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}}
std::expected<void,E> validateMetasearchRecipeQuery(const MetasearchRecipe& recipe,std::string_view query){try{
  for(const auto& mapping:recipe.mappings){if(mapping.postFilter.find("%s")==mapping.postFilter.npos){continue;}
    require(std::ranges::all_of(query,[](unsigned char c){return c>=32&&c<127;}),E::Unsupported);std::string escaped;
    for(const auto c:query){if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_')){escaped+='\\';}escaped+=c;}
    std::string pattern;bool inClass=false;
    for(std::size_t at=0;at<mapping.postFilter.size();++at){const auto c=mapping.postFilter[at];
      if(c=='\\'){require(at+1<mapping.postFilter.size()&&mapping.postFilter.substr(at+1,2)!="%s",E::Unsupported);pattern+=c;pattern+=mapping.postFilter[++at];continue;}
      if(c=='['){inClass=true;}if(c==']'){inClass=false;}if(c=='%'&&mapping.postFilter.substr(at,2)=="%s"){require(!inClass,E::Unsupported);pattern+=escaped;++at;}else{pattern+=c;}
    }require(bool(inspectMetasearchPattern(pattern)),E::Unsupported);
  }return {};
}catch(const Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}
}
std::expected<MetasearchRequestParts,E> metasearchRequestParts(std::string_view expanded) noexcept {
  constexpr std::string_view marker="azmethod=",basic="azmethod=post_basic:";
  const auto method=expanded.find(marker);
  if (method==expanded.npos) { return MetasearchRequestParts{expanded,{}}; }
  if (!method||(expanded[method-1]!='?'&&expanded[method-1]!='&')||
      !expanded.substr(method).starts_with(basic)||expanded.find('?')>=method) {
    return std::unexpected(E::Unsupported);
  }
  return MetasearchRequestParts{expanded.substr(0,method-1),expanded.substr(method+basic.size())};
}

std::expected<std::string,E> expandMetasearchQuery(std::string_view format,std::string_view query){try{
  require(format.size()<=2048&&query.size()<=1024,E::Limit);require(utf8(query)&&query.find('\0')==query.npos,E::Malformed);require(!query.empty(),E::Unsupported);
  const auto target=format.starts_with("i2p:")?format.substr(4):format;require(target.starts_with("http://")||target.starts_with("https://"),E::Unsupported);require(metasearchRequestParts(format).has_value()&&format.find(":COOKIE:")==format.npos&&format.find('#')==format.npos,E::Unsupported);
  std::string encoded;constexpr char Hex[]="0123456789ABCDEF";for(const unsigned char c:query){if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'||c=='*'){encoded+=static_cast<char>(c);}else if(c==' '){encoded+='+';}else{encoded+='%';encoded+=Hex[c>>4];encoded+=Hex[c&15];}}
  std::string out;const auto authorityEnd=format.find_first_of("/?#",format.find("://")+3);const auto hex=[](unsigned char c){return (c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F');};
  for(std::size_t i=0;i<format.size();++i){const auto c=static_cast<unsigned char>(format[i]);require(c>=33&&c<=126&&c!='\\',E::Unsupported);if(c!='%'){out+=static_cast<char>(c);continue;}if(i+1<format.size()&&format[i+1]=='s'){require(authorityEnd!=format.npos&&i>=authorityEnd,E::Unsupported);out+=encoded;++i;}else{require(i+2<format.size()&&hex(format[i+1])&&hex(format[i+2]),E::Unsupported);out.append(format.substr(i,3));i+=2;}}
  require(out.size()<=4096,E::Limit);return out;
}catch(const Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}}
std::expected<MetasearchCatalog,E> readMetasearchCatalog(std::string bytes){try{
  auto inventory=core::readSavedSearchEngines(bytes);require(bool(inventory),E::Malformed);MetasearchCatalog out;out.source=inventory->source;std::set<std::string_view> rootKeys;for(std::size_t n=0;n<out.source->root().children.size();n+=2){require(rootKeys.insert(out.source->root().children[n].bytes).second,E::Malformed);}const auto* list=out.source->find("engines");if(!list){return out;}require(list->type==N::Type::List,E::Malformed);
  for(const auto& passive:inventory->engines){MetasearchCatalogRow row;row.selected={passive.sourceIndex,passive.id.value_or(0),passive.uid.value_or("")};row.name=passive.name.value_or("");row.type=passive.type;row.selectionState=passive.selected;row.origin=passive.origin;
    try{require(passive.id&&passive.uid&&!passive.uid->empty()&&passive.uid->size()<=256,E::Malformed);require(!passive.duplicateId&&!passive.duplicateUid,E::Ambiguous,"The saved engine identity is ambiguous");require(utf8(row.name),E::Malformed);const auto& source=list->children.at(passive.sourceIndex);row.recipe=recipe(source);
      const auto* icon=source.find("web.icon_url");if(icon&&icon->type==N::Type::Bytes&&icon->bytes.size()<=2048&&utf8(icon->bytes)){row.iconUrl=std::string(icon->bytes);}
    }catch(const Failure& e){row.issue=e.error;row.diagnostic=e.reason;}out.rows.push_back(std::move(row));}
  return out;
}catch(const Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}}
} // namespace biglybtc::search
