// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/bencode.hpp"
#include <optional>
#include <string_view>

namespace biglybtc::core {

struct RssPublicationDefaults {
  std::optional<std::int64_t> enabled=0;
  std::optional<std::int64_t> port=6905;
  std::optional<std::string_view> access="local";
};

inline RssPublicationDefaults rssPublicationDefaults(const Document& config) {
  const auto number=[&](std::string_view key,std::int64_t fallback) -> std::optional<std::int64_t> {
    const auto* value=config.find(key);
    if(!value){return fallback;}
    if(value->type!=Node::Type::Integer){return std::nullopt;}
    return value->integer;
  };
  RssPublicationDefaults defaults;
  defaults.enabled=number("Plugin.default.device.rss.enable",0);
  const auto migrated=number("rss.internal.migrated",0);
  if(migrated==1){
    defaults.port=number("rss.internal.config.port",6905);
    const auto* access=config.find("rss.internal.config.access");
    if(!access){defaults.access="all";}
    else if(access->type==Node::Type::Bytes){defaults.access=access->bytes;}
    else{defaults.access.reset();}
  }else if(migrated==0){
    defaults.port=number("Plugin.default.device.rss.port",6905);
    const auto localOnly=number("Plugin.default.device.rss.localonly",1);
    if(localOnly==0){defaults.access="all";}
    else if(localOnly!=1){defaults.access.reset();}
  }else{
    defaults.port.reset();
    defaults.access.reset();
  }
  return defaults;
}

} // namespace biglybtc::core
