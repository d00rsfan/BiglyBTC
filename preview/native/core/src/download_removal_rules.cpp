// SPDX-License-Identifier: GPL-2.0-or-later
#include "biglybtc/download_removal_rules.hpp"
#include "biglybtc/application_settings.hpp"
#include "biglybtc/torrent_intake_options.hpp"

namespace biglybtc::core {

namespace {
std::optional<bool> ruleSetting(const Document& config,SettingId id) noexcept {
  const auto& field=*applicationSetting(id);
  const auto* value=config.find(field.key);
  if(!value){return std::get<bool>(*field.defaultValue);}
  if(value->type!=Node::Type::Integer||(value->integer!=0&&value->integer!=1)){return std::nullopt;}
  return value->integer!=0;
}
}


bool missingLowNoiseRemovalEnabled(const Document& config) noexcept {
  const auto* enabled=config.find("PluginInfo.azbpremovalrules.enabled");
  return !enabled||(enabled->type==Node::Type::Integer&&static_cast<std::uint32_t>(enabled->integer)!=0);
}

UnauthorisedRemoval unauthorisedTrackerRemoval(const Document& config,bool persistent,bool complete,
    std::string_view loweredTrackerMessage) noexcept {
  if(!persistent||!ruleSetting(config,SettingId::RemoveUnauthorised).value_or(false)
      ||(!loweredTrackerMessage.contains("not authori")&&!loweredTrackerMessage.contains("unauthori"))){
    return UnauthorisedRemoval::Keep;
  }
  const auto seedingOnly=ruleSetting(config,SettingId::RemoveUnauthorisedSeedingOnly);
  const auto deleteData=ruleSetting(config,SettingId::RemoveUnauthorisedData);
  if(!seedingOnly||!deleteData||(*seedingOnly&&!complete)){return UnauthorisedRemoval::Keep;}
  return *deleteData?UnauthorisedRemoval::DeleteData:UnauthorisedRemoval::KeepData;
}

UnauthorisedRemoval nativeTrackerRemoval(const Document& config,bool complete,
    std::string_view loweredTrackerMessage) noexcept {
  using Action=UnauthorisedRemoval;
  const auto action=unauthorisedTrackerRemoval(config,true,complete,loweredTrackerMessage);
  if(action!=Action::DeleteData){return action;}
  if(!ruleSetting(config,SettingId::AllowAutomaticTrackerDeletion).value_or(false)){
    return Action::Keep;
  }
  const auto* recycle=config.find("Move Deleted Data To Recycle Bin");
  if(!recycle){return Action::RecycleData;}
  if(recycle->type!=Node::Type::Integer){return Action::Keep;}
  if(recycle->integer==1){return Action::RecycleData;}
  return recycle->integer==0?Action::DeleteData:Action::Keep;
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
