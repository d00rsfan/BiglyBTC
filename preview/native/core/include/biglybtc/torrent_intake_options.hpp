#pragma once
#include "biglybtc/bencode.hpp"
#include <cstdint>
#include <optional>
#include <limits>
#include <string_view>
#include <string>
#include <vector>
namespace biglybtc::core {
// Original TorrentOpenOptions modes5/6. Native pending rows remain STOP70
// until actual durable allocation completes; None preserves every old caller.
enum class TorrentAllocationMode { None=0,Stopped=5,Paused=6 };
inline constexpr bool validTorrentAllocationMode(TorrentAllocationMode value) noexcept {
  return value==TorrentAllocationMode::None||value==TorrentAllocationMode::Stopped||value==TorrentAllocationMode::Paused;
}

// Original downloads.config maxdl/maxul byte rates. Zero is unlimited; negative
// original disabled values are deliberately outside this pre-add control.
inline constexpr std::int64_t MaximumTorrentIntakeRate=std::numeric_limits<std::int32_t>::max();
struct TorrentIntakeLimits {
  std::int64_t downloadBytesPerSecond=0,uploadBytesPerSecond=0;
  bool operator==(const TorrentIntakeLimits&)const=default;
};
inline constexpr bool validTorrentIntakeLimits(const TorrentIntakeLimits& value) noexcept {
  return value.downloadBytesPerSecond>=0&&value.uploadBytesPerSecond>=0
      &&value.downloadBytesPerSecond<=MaximumTorrentIntakeRate&&value.uploadBytesPerSecond<=MaximumTorrentIntakeRate;
}
// One explicit UTF8 destination leaf; no metadata name/path rewriting. Keep
// the platform's existing255-byte component limit and reserved-path boundary.
inline constexpr std::size_t MaximumTorrentIntakeSaveNameBytes=255;
inline bool validTorrentIntakeSaveName(std::string_view value) noexcept {
  if(value.empty()||value.size()>MaximumTorrentIntakeSaveNameBytes||value=="."||value==".."||value==".git"||value.starts_with(".BiglyBTC")){return false;}
#ifdef _WIN32
  if (value.find_first_of(":*?\"<>|") != value.npos || value.back() == '.' || value.back() == ' ') {
    return false;
  }
#endif
  bool visible=false;
  for(std::size_t n=0;n<value.size();){
    const auto first=static_cast<unsigned char>(value[n++]);
    if(first<0x80){if(first<0x20||first==0x7f||first=='/'||first=='\\'){return false;}visible|=first!=' ';continue;}
    visible=true;std::uint32_t code=0,minimum=0;unsigned extra=0;
    if(first>=0xc2&&first<=0xdf){code=first&31;minimum=0x80;extra=1;}
    else if(first>=0xe0&&first<=0xef){code=first&15;minimum=0x800;extra=2;}
    else if(first>=0xf0&&first<=0xf4){code=first&7;minimum=0x10000;extra=3;}else{return false;}
    for(unsigned k=0;k<extra;++k){if(n==value.size()){return false;}const auto next=static_cast<unsigned char>(value[n++]);if((next&0xc0)!=0x80){return false;}code=(code<<6)|(next&63);}
    if(code<minimum||code>0x10ffff||(code>=0xd800&&code<=0xdfff)){return false;}
  }
  return visible;
}
// Explicit original-index destinations. Missing override inherits source
// initial_linkage; present empty clears it. The final filename is converted by
// the held original filename policy; an explicit parent is never rewritten.
struct TorrentIntakeFileDestination {
  std::uint32_t index=0;
  std::string path;
  bool operator==(const TorrentIntakeFileDestination&)const=default;
};
using TorrentIntakeFileDestinations=std::vector<TorrentIntakeFileDestination>;
inline bool validTorrentIntakeFilePath(std::string_view value) noexcept {
  if (value.size() < 2 || value.size() > 4096) { return false; }
#ifdef _WIN32
  constexpr std::string_view Separators = "/\\";
  const auto drive = value[0];
  std::size_t begin = 0;
  if (value.size() >= 4 && ((drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z')) &&
      value[1] == ':' && Separators.find(value[2]) != Separators.npos) {
    begin = 3;
  } else if (Separators.find(value[0]) != Separators.npos &&
      Separators.find(value[1]) != Separators.npos) {
    // A UNC target needs both a server and a share before its file leaf.
    const auto server = value.find_first_of(Separators, 2);
    if (server == value.npos || !validTorrentIntakeSaveName(value.substr(2, server - 2))) { return false; }
    const auto share = value.find_first_of(Separators, server + 1);
    if (share == value.npos || !validTorrentIntakeSaveName(value.substr(server + 1, share - server - 1))) { return false; }
    begin = share + 1;
  } else {
    return false;
  }
#else
  constexpr std::string_view Separators = "/";
  if (value.front() != '/') { return false; }
  std::size_t begin = 1;
#endif
  while (begin < value.size()) {
    const auto end = value.find_first_of(Separators, begin);
    if (!validTorrentIntakeSaveName(value.substr(begin, end - begin))) { return false; }
    if (end == value.npos) { return true; }
    begin = end + 1;
  }
  return false;
}
inline bool validTorrentIntakeFileDestinations(const TorrentIntakeFileDestinations& values) noexcept {
  if(values.size()>4096){return false;}std::size_t bytes=0;std::uint32_t previous=0;bool first=true;
  for(const auto& value:values){
    if(value.index>=100000||(!first&&value.index<=previous)||!validTorrentIntakeFilePath(value.path)||value.path.size()>4*1024*1024-bytes){return false;}
    bytes+=value.path.size();previous=value.index;first=false;
  }
  return true;
}
// DownloadManagerState.AT_FLAGS / PIF Download.FLAG_*.
inline constexpr std::int64_t OriginalLowNoiseDownloadFlag=0x00000010;
inline constexpr std::int64_t OriginalDisableIpFilterDownloadFlag=0x00000100;
inline constexpr std::int64_t OriginalMetadataDownloadFlag=0x00000200;
inline constexpr std::int64_t OriginalSequentialDownloadFlag=0x00002000;
// Absent flags have Java's zero default. Every signed long bit is retained;
// wrong types/duplicate flags refuse instead of treating malformed data as zero.
inline std::optional<std::int64_t> originalDownloadFlags(const Node* attributes) {
  if(!attributes){return 0;}
  if(attributes->type!=Node::Type::Dictionary||attributes->children.size()%2){return {};}
  std::int64_t result=0;bool found=false;
  for(std::size_t n=0;n<attributes->children.size();n+=2){
    const auto& key=attributes->children[n];const auto& value=attributes->children[n+1];
    if(key.type!=Node::Type::Bytes){return {};}
    if(key.bytes!="flags"){continue;}
    if(found||value.type!=Node::Type::Integer){return {};}found=true;result=value.integer;
  }
  return result;
}
} // namespace biglybtc::core
