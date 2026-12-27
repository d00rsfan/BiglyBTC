// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "profile.hpp"

#include <algorithm>
#include <type_traits>
#include <variant>

namespace biglybtc::storage {

// Immutable parsed roots only. Every lookup follows a fresh existing readFile
// with its regular-file/no-follow/stability checks and compares ALL bytes.
// This cache never supplies a write permit, mtime certificate or CAS bypass.
struct ParsedConfigCache {
  static constexpr std::size_t MaximumEntries=8,MaximumBytes=64*1024*1024;
  // One of the eight entries can hold Java's library-wide state cache.
  // Its decoded tree can exceed 100 MiB even for a 2 MiB gzip. Keep it
  // separate from the ordinary budget so downloads.config stays hot too.
  static constexpr std::size_t MaximumStateBytes=128*1024*1024;
  static constexpr std::string_view StateName="active/cache.dat";
  struct StateRows;
  static std::expected<const core::Node*,Error> stateRow(const core::Node& stateList, std::string_view key);
  struct Entry {
    std::string name;
    core::Limits limits;
    std::variant<core::Document,EncodedDocument> document;
    std::size_t bytes;
    std::shared_ptr<const StateRows> rows{};
    bool stateCache() const {
      return name==StateName&&std::holds_alternative<EncodedDocument>(document);
    }
  };
  void prepareStateRows(Entry& entry);
  std::vector<Entry> entries;
  ConfigReadCacheStatistics statistics;
  static void increment(std::uint64_t& value)noexcept {if(value!=std::numeric_limits<std::uint64_t>::max()){++value;}}
  static bool same(const core::Limits& a,const core::Limits& b)noexcept {
    return a.inputBytes==b.inputBytes&&a.stringBytes==b.stringBytes&&a.nodes==b.nodes&&a.depth==b.depth;
  }
  template<class Document> std::optional<Document> find(std::string_view name,const core::Limits& limits,std::string_view bytes) {
    for(auto it=entries.begin();it!=entries.end();++it){
      if(it->name!=name||!same(it->limits,limits)){continue;}
      const auto* document=std::get_if<Document>(&it->document);if(!document||document->originalBytes()!=bytes){continue;}
      if constexpr (std::is_same_v<Document,EncodedDocument>) {
        if (it->stateCache()) { prepareStateRows(*it); }
      }
      Document result=*document;increment(statistics.hits);std::rotate(it,it+1,entries.end());return result;
    }return {};
  }
  template<class Document> void remember(std::string_view name,core::Limits limits,Document& document) {
    const bool state=std::is_same_v<Document,EncodedDocument>&&name==StateName;
    const auto limit=state?MaximumStateBytes:MaximumBytes;
    if(name.size()>512){return;}
    const auto overhead=sizeof(Entry)+name.size()+64;
    if(overhead>limit){return;}
    auto payload=document.storageBytes();
    // Thousands of growing child vectors can push the initial Java
    // cache over budget until restoration has removed enough rows.
    // Compact only a fresh oversized state tree, before indexing it.
    if(state&&payload>limit-overhead){
      document.compactUnsharedTree();
      payload=document.storageBytes();
    }
    if(payload>limit-overhead){return;}
    const auto bytes=payload+overhead;

    // Only one state snapshot, even across different decode limits. A
    // lookup still requires identical limits and fresh, byte-equal input.
    std::size_t ordinaryBytes=0;
    for(auto it=entries.begin();it!=entries.end();){
      if(it->name==name&&std::holds_alternative<Document>(it->document)
          &&(state||same(it->limits,limits))){
        statistics.retainedBytes-=it->bytes;
        it=entries.erase(it);
      }else{
        if(!it->stateCache()){ordinaryBytes+=it->bytes;}
        ++it;
      }
    }
    while(entries.size()>=MaximumEntries||(!state&&bytes>MaximumBytes-ordinaryBytes)){
      const auto oldest=std::ranges::find_if_not(entries,&Entry::stateCache);
      ordinaryBytes-=oldest->bytes;
      statistics.retainedBytes-=oldest->bytes;
      entries.erase(oldest);
      increment(statistics.evictions);
    }
    entries.push_back({std::string(name),limits,document,bytes});statistics.retainedBytes+=bytes;statistics.entries=entries.size();
  }
};

} // namespace biglybtc::storage
