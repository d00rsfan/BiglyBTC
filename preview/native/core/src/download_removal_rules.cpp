// SPDX-License-Identifier: GPL-2.0-or-later
#include "biglybtc/download_removal_rules.hpp"
#include "biglybtc/torrent_intake_options.hpp"

namespace biglybtc::core {

bool missingLowNoiseRemovalEnabled(const Document& config) noexcept {
  const auto* enabled=config.find("PluginInfo.azbpremovalrules.enabled");
  return !enabled||(enabled->type==Node::Type::Integer&&static_cast<std::uint32_t>(enabled->integer)!=0);
}

std::optional<std::int64_t> readLowNoiseRemovalDownloaded(const Node* attributes) noexcept {
  const auto flags=originalDownloadFlags(attributes);
  if(!flags||(*flags&OriginalLowNoiseDownloadFlag)==0){return std::nullopt;}
  const auto* saved=attributes->find("filedownloaded");
  if(!saved){return 0;}
  if(saved->type!=Node::Type::Dictionary){return std::nullopt;}
  const auto* downloaded=saved->find("downloaded");
  if(!downloaded){return 0;}
  if(downloaded->type!=Node::Type::List){return std::nullopt;}
  if(downloaded->children.empty()){return 0;}
  const auto& value=downloaded->children.front();
  if(value.type!=Node::Type::Integer||value.integer<0){return std::nullopt;}
  return value.integer;
}

}
