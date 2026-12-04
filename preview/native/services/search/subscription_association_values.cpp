// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_association_values.hpp"
#include <algorithm>
#include <set>
namespace biglybtc::search::detail {
namespace {
using E=SubscriptionValueError;
constexpr core::Limits Limits{4*1024*1024,4*1024*1024,100000,64};
constexpr std::size_t OriginalDefaultMaximum=256;
bool unique(const core::Node& node){if(node.type==core::Node::Type::Dictionary){std::set<std::string_view> keys;for(std::size_t i=0;i<node.children.size();i+=2){if(!keys.insert(node.children[i].bytes).second){return false;}}}return std::ranges::all_of(node.children,[](const auto& child){return unique(child);});}
}
std::expected<SubscriptionAssociationValues,E> parseSubscriptionAssociations(std::string raw){try{
  auto document=core::Document::parse(std::move(raw),Limits);
  if(!document||document->root().type!=core::Node::Type::Dictionary||!unique(document->root())){
    return std::unexpected(E::Malformed);
  }
  SubscriptionAssociationValues out;
  out.metadata=std::make_shared<const core::Document>(std::move(*document));
  const auto read=[&](std::string_view key,std::optional<std::string>& encoded,
      std::vector<SubscriptionAssociationValue>& rows)->std::expected<void,E>{
    const auto* values=out.metadata->find(key);
    if(!values){return {};}
    if(values->type!=core::Node::Type::List){return std::unexpected(E::Malformed);}
    if(values->children.size()>4096){return std::unexpected(E::Limit);}
    encoded=out.metadata->originalBytes().substr(values->begin,values->end-values->begin);
    for(const auto& value:values->children){
      const auto* hash=value.find("h");
      const auto* when=value.find("w");
      if(value.type!=core::Node::Type::Dictionary||!hash||hash->type!=core::Node::Type::Bytes
          ||hash->bytes.size()!=20||!when||when->type!=core::Node::Type::Integer){
        return std::unexpected(E::Malformed);
      }
      SubscriptionAssociationValue row;
      std::copy_n(reinterpret_cast<const std::byte*>(hash->bytes.data()),row.hash.size(),row.hash.begin());
      row.when=when->integer;
      row.encoded=out.metadata->originalBytes().substr(value.begin,value.end-value.begin);
      rows.push_back(std::move(row));
    }
    return {};
  };
  const auto publishable=read("assoc",out.originalList,out.rows);
  if(!publishable){return std::unexpected(publishable.error());}
  const auto local=read(LocalAssociationKey,out.originalLocalList,out.localRows);
  if(!local){return std::unexpected(local.error());}
  return out;
}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}}

SubscriptionAssociationCapacity subscriptionAssociationCapacity(const SubscriptionAssociationValues& state,
    const std::optional<SubscriptionAssociationHash>& known)noexcept{
  const auto matches=[&](const auto& row){return row.hash==*known;};
  if(known&&(std::ranges::any_of(state.rows,matches)||std::ranges::any_of(state.localRows,matches))){
    return SubscriptionAssociationCapacity::AlreadyPresent;
  }
  return state.rows.size()+state.localRows.size()<OriginalDefaultMaximum
      ?SubscriptionAssociationCapacity::AppendWithoutEviction
      :SubscriptionAssociationCapacity::OriginalRandomEvictionRequired;
}

std::expected<SubscriptionAssociationValueChange,E> planSubscriptionAssociationValue(
    const SubscriptionAssociationValues& state,const SubscriptionAssociationHash& hash,
    std::int64_t now,bool localOnly){try{
  const auto capacity=subscriptionAssociationCapacity(state,hash);
  // Original appends and then evicts a randomly selected older entry.
  if(capacity==SubscriptionAssociationCapacity::OriginalRandomEvictionRequired){
    return std::unexpected(E::Unsupported);
  }
  SubscriptionAssociationValueChange result{state.originalList.value_or(""),false,state.originalLocalList};
  const bool alreadyPresent=capacity==SubscriptionAssociationCapacity::AlreadyPresent;
  if(alreadyPresent&&!localOnly){return result;}
  const auto list=[](const auto& rows,const SubscriptionAssociationHash* omit){
    std::string encoded="l";
    for(const auto& row:rows){if(!omit||row.hash!=*omit){encoded+=row.encoded;}}
    return encoded;
  };
  const auto legacy=std::ranges::find(state.rows,hash,&SubscriptionAssociationValue::hash);
  if(localOnly&&legacy!=state.rows.end()){result.encodedList=list(state.rows,&hash)+'e';}
  if(localOnly&&std::ranges::find(state.localRows,hash,&SubscriptionAssociationValue::hash)!=state.localRows.end()){
    return result;
  }
  auto entry=legacy==state.rows.end()?std::string{}:legacy->encoded;
  if(entry.empty()){
    entry="d1:h20:";
    entry.append(reinterpret_cast<const char*>(hash.data()),hash.size());
    entry+="1:wi"+std::to_string(now)+"ee";
  }
  if(localOnly){result.localList=list(state.localRows,nullptr)+entry+'e';}
  else{result.encodedList=list(state.rows,nullptr)+entry+'e';}
  result.changed=!alreadyPresent;
  if(result.encodedList.size()+(result.localList?result.localList->size():0)>Limits.inputBytes){
    return std::unexpected(E::Limit);
  }
  return result;
}catch(const std::bad_alloc&){return std::unexpected(E::Memory);}}
} // namespace biglybtc::search::detail
