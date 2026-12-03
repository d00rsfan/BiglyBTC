// Included inside intake's private namespace. Fixed typed values, not authority.
using search::detail::SubscriptionDownloadNetwork;
bool hasSubscriptionNetwork(const Node& attributes,std::optional<SubscriptionDownloadNetwork> network){
  const auto* networks=attributes.find("networks");
  const std::string_view expected=network==SubscriptionDownloadNetwork::I2p?"I2P":"Public";
  return networks&&networks->type==Node::Type::List&&networks->children.size()==1&&
      networks->children.front().type==Node::Type::Bytes&&networks->children.front().bytes==expected;
}
std::string fixedPreparationBytes(const FixedSubscriptionDownloadPreparation& value){
  require(value.rawShortId.size()==10,ErrorCode::InvalidFormat,"Subscription preparation needs actual raw10 SID");std::map<std::string,std::string> fields{{"newAssociation",i(value.newAssociation?1:0)},{"sid",b(value.rawShortId)}};
  if(value.network==SubscriptionDownloadNetwork::Public){fields["explicitPublicNetwork"]="i1e";}
  if(value.network==SubscriptionDownloadNetwork::I2p){fields["explicitI2pNetwork"]="i1e";}
  if(value.category){fields["category"]="d"+b("definitions")+b(value.category->definitions)+b("name")+b(value.category->name)+'e';}
  if(value.tagActions){
    fields["tagActions"]="d"+b("enabled")+i(value.tagActions->enabled)+b("pauseFresh")+i(value.tagActions->pauseFresh?1:0)+'e';
  }
  if(value.stoppedForPreparation){fields["stoppedForPreparation"]=i(*value.stoppedForPreparation?1:0);}
  if(value.manualAutoPause){fields["manualAutoPause"]=i(*value.manualAutoPause?1:0);}
  if(value.rawCounts.seeds){fields["seeds"]=i(*value.rawCounts.seeds);}if(value.rawCounts.peers){fields["peers"]=i(*value.rawCounts.peers);}std::string out="d";for(const auto& [key,encoded]:fields){out+=b(key)+encoded;}return out+'e';
}
FixedSubscriptionDownloadPreparation fixedPreparationValue(const Node& node){
  require(node.type==Node::Type::Dictionary,ErrorCode::InvalidFormat,"Malformed fixed subscription recipe");uniqueKeys(node);const auto* sid=node.find("sid"),*changed=node.find("newAssociation"),*seeds=node.find("seeds"),*peers=node.find("peers");
  const auto* publicNetwork=node.find("explicitPublicNetwork");
  const auto* privateNetwork=node.find("explicitI2pNetwork");
  require(!publicNetwork||!privateNetwork,ErrorCode::InvalidFormat,"Multiple fixed subscription download networks");
  const auto* network=publicNetwork?publicNetwork:privateNetwork;
  const auto* category=node.find("category");
  const auto* actions=node.find("tagActions");
  const auto* stoppedForPreparation=node.find("stoppedForPreparation");
  const auto* manualAutoPause=node.find("manualAutoPause");
  require(sid&&sid->type==Node::Type::Bytes&&sid->bytes.size()==10&&changed&&changed->type==Node::Type::Integer&&(changed->integer==0||changed->integer==1)&&node.children.size()==4U+(seeds?2U:0U)+(peers?2U:0U)+(network?2U:0U)+(category?2U:0U)+(actions?2U:0U)+(stoppedForPreparation?2U:0U)+(manualAutoPause?2U:0U),ErrorCode::InvalidFormat,"Unknown fixed subscription recipe field");
  require(!network||(network->type==Node::Type::Integer&&network->integer==1),
      ErrorCode::InvalidFormat,"Invalid explicit network in subscription recipe");
  FixedSubscriptionDownloadPreparation out;out.rawShortId=std::string(sid->bytes);out.newAssociation=changed->integer==1;if(seeds){require(seeds->type==Node::Type::Integer,ErrorCode::InvalidFormat,"Invalid fixed subscription seeds");out.rawCounts.seeds=seeds->integer;}if(peers){require(peers->type==Node::Type::Integer,ErrorCode::InvalidFormat,"Invalid fixed subscription peers");out.rawCounts.peers=peers->integer;}
  if(network){out.network=publicNetwork?SubscriptionDownloadNetwork::Public:SubscriptionDownloadNetwork::I2p;}
  if(category){
    require(category->type==Node::Type::Dictionary&&category->children.size()==4U,
        ErrorCode::InvalidFormat,"Invalid category fields in subscription recipe");
    const auto* name=category->find("name");
    const auto* definitions=category->find("definitions");
    require(name&&name->type==Node::Type::Bytes&&name->bytes.size()<=4096
        &&definitions&&definitions->type==Node::Type::Bytes&&definitions->bytes.size()<=4*1024*1024,
        ErrorCode::InvalidFormat,"Subscription category recipe exceeds bounds");
    out.category=SubscriptionCategoryPreparation{std::string(name->bytes),std::string(definitions->bytes)};
  }
  if(actions){
    const auto* enabled=actions->find("enabled"),*pause=actions->find("pauseFresh");
    require(actions->type==Node::Type::Dictionary&&actions->children.size()==4U
        &&enabled&&enabled->type==Node::Type::Integer&&enabled->integer>0
        &&(static_cast<std::uint64_t>(enabled->integer)&~std::uint64_t{core::tags::assignment::LifecycleMask})==0
        &&pause&&pause->type==Node::Type::Integer&&(pause->integer==0||pause->integer==1),
        ErrorCode::InvalidFormat,"Invalid fixed subscription tag actions");
    out.tagActions=SubscriptionTagActions{static_cast<std::uint32_t>(enabled->integer),pause->integer==1};
  }
  if(stoppedForPreparation){
    require(stoppedForPreparation->type==Node::Type::Integer
        &&(stoppedForPreparation->integer==0||stoppedForPreparation->integer==1),
        ErrorCode::InvalidFormat,"Invalid stopped preparation flag in subscription recipe");
    out.stoppedForPreparation=stoppedForPreparation->integer==1;
  }
  if(manualAutoPause){
    require(!stoppedForPreparation&&manualAutoPause->type==Node::Type::Integer
        &&(manualAutoPause->integer==0||manualAutoPause->integer==1),
        ErrorCode::InvalidFormat,"Invalid manual pause in subscription recipe");
    out.manualAutoPause=manualAutoPause->integer==1;
  }
  return out;
}
constexpr std::string_view StoppedI2pSubscriptionSchema="BiglyBTC.StoppedI2pSubscriptionIntake.V1";
std::string fixedFreshRecipe(std::string_view journal,const FixedSubscriptionDownloadPreparation& value){
  const auto schema=value.network==SubscriptionDownloadNetwork::I2p?StoppedI2pSubscriptionSchema:std::string_view("BiglyBTC.StoppedPublicSubscriptionIntake.V2");
  return "d"+b("journal")+b(journal)+b("preparation")+fixedPreparationBytes(value)+b("schema")+b(schema)+'e';
}

SubscriptionAdmission subscriptionAdmission(const FixedSubscriptionDownloadPreparation* fixed,
    const search::detail::SubscriptionAutomaticGeometry* automatic,bool fresh){
  using State=core::StartupState;
  const bool restart=automatic&&automatic->autoStart&&fixed
      &&fixed->stoppedForPreparation.value_or(fresh&&fixed->tagActions.has_value());
  if(!fixed||!fixed->tagActions){
    if(restart){return {State::Waiting,false,false};}
    if(!fresh){return {};}
    if(automatic){return {automatic->queued?State::Queued:State::Stopped,false,automatic->paused};}
    return {State::Stopped,false,fixed&&fixed->manualAutoPause.value_or(false)};
  }
  using namespace core::tags::assignment;
  const auto actions=*fixed->tagActions;
  detail::ArchiveTagLifecycle lifecycle{restart?State::Waiting:State::Stopped,false,
      fresh&&!restart&&actions.pauseFresh?std::optional{false}:std::nullopt};
  // The will-be-added hook sees Stopped. Then the scheduler's explicit
  // restart and the already-dispatched tag actions determine the saved intent.
  // Resolve the asynchronous actions after restart to give one replayable order.
  const auto planned=plan(actions.enabled,70,false,false);
  require(planned.has_value(),ErrorCode::Unsupported,"Unsupported subscription tag lifecycle");
  for(auto task:planned->tasks()){
    const auto effects=resolve(task,actions.enabled);
    require(effects.has_value(),ErrorCode::Unsupported,"Unsupported subscription tag action");
    for(auto effect:effects->effects()){lifecycle.apply(effect);}
  }
  return {lifecycle.startup,lifecycle.forceStart,lifecycle.pausedForceStart.has_value()};
}

std::string subscriptionAdmissionInventory(std::string_view inventory,const core::TorrentHash& target,
    const SubscriptionAdmission& desired){
  using State=core::StartupState;
  if(desired.startup==State::Stopped&&!desired.force&&!desired.paused){return std::string(inventory);}
  auto source=parse(std::string(inventory),MaximumInventory);
  const auto library=core::readLibrary(source);
  require(library&&library->issues.empty(),ErrorCode::InvalidFormat,"Subscription admission inventory is malformed");
  const core::SavedDownload* selected=nullptr;
  for(const auto& row:library->downloads){
    if(row.hash!=target){continue;}
    require(!selected,ErrorCode::Conflict,"Subscription admission target is not unique");selected=&row;
  }
  require(selected&&selected->persistent&&selected->startup==State::Stopped&&selected->originalState==70
      &&!selected->forceStart,ErrorCode::Conflict,"Subscription admission needs its genuine stopped row");
  require(std::ranges::none_of(library->paused,[&](const auto& pause){return pause.hash==target;}),
      ErrorCode::Conflict,"Subscription admission cannot replace a saved pause");
  const auto* rows=source.find("downloads");
  const Node& row=library->legacyMap?source.root().children.at(selected->sourceIndex*2+1):rows->children.at(selected->sourceIndex);
  auto changed=parse(raw(source,row));
  take(detail::writeArchiveTagLifecycle(changed,*selected,{desired.startup,desired.force,std::nullopt}));
  if(library->legacyMap){put(source,source.root().children.at(selected->sourceIndex*2).bytes,changed.serialize());}
  else{
    require(rows&&rows->type==Node::Type::List,ErrorCode::InvalidFormat,"Subscription admission rows are missing");
    std::string list="l";
    for(std::size_t n=0;n<rows->children.size();++n){list+=n==selected->sourceIndex?changed.serialize():raw(source,rows->children[n]);}
    put(source,"downloads",list+'e');
  }
  if(desired.paused){take(detail::writeArchiveTagPause(source,target,false));}
  const auto encoded=source.serialize();
  const auto checked=core::readLibrary(parse(encoded,MaximumInventory));
  require(checked&&checked->issues.empty(),ErrorCode::InvalidFormat,"Cannot recheck subscription admission inventory");
  const auto found=std::ranges::find_if(checked->downloads,[&](const auto& value){return value.hash==target;});
  require(found!=checked->downloads.end()&&found->startup==desired.startup&&found->forceStart==desired.force,
      ErrorCode::Conflict,"Subscription admission derivative failed validation");
  const auto pause=std::ranges::find_if(checked->paused,[&](const auto& value){return value.hash==target;});
  require((pause!=checked->paused.end())==desired.paused&&checked->paused.size()==library->paused.size()+(desired.paused?1U:0U)
      &&(!desired.paused||(!pause->forceStart&&pause->owner==1)),ErrorCode::Conflict,"Subscription admission pause failed validation");
  return encoded;
}

struct SubscriptionStateImages {
  std::string base,prepared,associated;
  std::optional<std::string> createdCategoryDefinitions;
};
std::string subscriptionStateAttributes(std::string_view bytes){
  auto envelope=EncodedDocument::parse(std::string(bytes),compatibleConfigLimits());require(envelope.has_value(),ErrorCode::InvalidFormat,"Cannot decode subscription state");
  uniqueKeys(envelope->document().root());const auto* node=envelope->document().find("attributes");require(!node||node->type==Node::Type::Dictionary,ErrorCode::InvalidFormat,"Subscription state attributes are malformed");return node?raw(envelope->document(),*node):std::string("de");
}
std::string withSubscriptionStateAttributes(const std::string& before,const std::string& attributes){
  if(subscriptionStateAttributes(before)==attributes){return before;}
  auto envelope=EncodedDocument::parse(before,compatibleConfigLimits());require(envelope.has_value(),ErrorCode::InvalidFormat,"Cannot decode subscription state");const auto original=envelope->document();
  require(envelope->replaceValue("attributes",attributes).has_value(),ErrorCode::InvalidFormat,"Subscription state edit exceeds bound");const auto encoded=envelope->serialize();require(encoded.has_value(),ErrorCode::InvalidFormat,"Cannot encode subscription state");
  auto checked=EncodedDocument::parse(*encoded,compatibleConfigLimits());require(checked.has_value(),ErrorCode::InvalidFormat,"Cannot reparse subscription state");
  require(take(originalTorrentInfoSubject(original))==take(originalTorrentInfoSubject(checked->document())),ErrorCode::Conflict,"Subscription edit changed raw torrent info");
  for(std::size_t n=0;n<original.root().children.size();n+=2){const auto& key=original.root().children[n];if(key.bytes=="attributes"){continue;}const auto* next=checked->document().find(key.bytes);require(next&&raw(original,original.root().children[n+1])==raw(checked->document(),*next),ErrorCode::Conflict,"Subscription edit changed unrelated state");}
  return *encoded;
}
std::string subscriptionAttributesValue(std::string attributes,const FixedSubscriptionDownloadPreparation& preparation,bool callback,search::detail::SubscriptionRawScrapeCounts counts){
  require(preparation.rawShortId.size()==10,ErrorCode::InvalidFormat,"Subscription preparation needs actual raw10 SID");
  auto value=search::detail::planSubscriptionDownloadValues(std::move(attributes),preparation.rawShortId,callback,counts);
  if(!value){const auto code=value.error()==search::detail::SubscriptionDownloadValueError::Memory?ErrorCode::Io:value.error()==search::detail::SubscriptionDownloadValueError::Limit?ErrorCode::Unsupported:ErrorCode::InvalidFormat;fail(code,"Subscription download preparation refused");}
  return std::move(value->attributes);
}
SubscriptionStateImages fixedSubscriptionStateImages(std::string base,const FixedSubscriptionDownloadPreparation& preparation,bool cacheAlreadyPrepared){
  const auto original=subscriptionStateAttributes(base);const auto cached=cacheAlreadyPrepared?original:subscriptionAttributesValue(original,preparation,false,preparation.rawCounts);
  auto prepared=withSubscriptionStateAttributes(base,cached);
  auto callback=subscriptionAttributesValue(cached,preparation,preparation.newAssociation,{});
  if(preparation.network){
    auto attributes=core::Document::parse(std::move(callback),compatibleConfigLimits());
    require(attributes.has_value(),ErrorCode::InvalidFormat,"Cannot read subscription network attributes");
    require(hasSubscriptionNetwork(attributes->root(),preparation.network),
        ErrorCode::Conflict,"Subscription intake target differs from the explicit network");
    const auto flags=core::originalDownloadFlags(&attributes->root());
    // DownloadManagerState.FLAG_INITIAL_NETWORKS_SET preserves the explicit choice on Java reopen.
    require(flags.has_value(),ErrorCode::InvalidFormat,"Invalid download flags for subscription preparation");
    put(*attributes,"flags",i(*flags|0x1000));
    callback=attributes->serialize();
  }
  std::optional<std::string> createdCategoryDefinitions;
  if(preparation.category){
    const auto& category=*preparation.category;
    const auto state="d10:attributes"+callback+"e";
    const auto assignment=core::readSavedCategoryAssignment(category.definitions,state);
    require(assignment.has_value(),ErrorCode::InvalidFormat,"Cannot read the existing subscription target category");
    if(!assignment->resolved){
      const auto definition=core::editSavedCategories(category.definitions,core::SavedCategoryCreate{category.name});
      require(definition.has_value(),ErrorCode::Unsupported,"Invalid subscription category definition");
      const auto& definitions=definition->value.source->originalBytes();
      require(definitions.size()<=4*1024*1024,ErrorCode::Unsupported,"Subscription category definitions exceed bounds");
      const auto edited=core::assignSavedCategory(definitions,state,category.name);
      require(edited.has_value(),ErrorCode::InvalidFormat,"Cannot prepare subscription target category");
      if(edited->encodedAttributes){callback=*edited->encodedAttributes;}
      if(definition->changed){createdCategoryDefinitions=definitions;}
    }
  }
  auto associated=withSubscriptionStateAttributes(prepared,callback);
  return {std::move(base),std::move(prepared),std::move(associated),std::move(createdCategoryDefinitions)};
}
struct FixedStateObservation {File primary;std::optional<File> saving;std::uint8_t primaryMatches=0;std::optional<std::uint8_t> savingMatches;};
std::uint8_t fixedStateMatches(std::string_view bytes,const std::array<std::string_view,3>& images){
  std::uint8_t matches=0;for(unsigned n=0;n<images.size();++n){if(bytes==images[n]){matches=static_cast<std::uint8_t>(matches|(1U<<n));}}require(matches!=0,ErrorCode::Conflict,"Subscription state is not an owned fixed image");return matches;
}
FixedStateObservation observeFixedSubscriptionState(StateHandle active,const std::string& name,const std::optional<File>& backup,const std::array<std::string_view,3>& images){
  absent(active,name+".bak.saving");absent(active,name+".saving.bak");absent(active,name+".import");
  const auto actualBackup=read(active,name+".bak",MaximumInventory);require(bool(actualBackup)==bool(backup)&&(!backup||(actualBackup->bytes==backup->bytes&&unchanged(actualBackup->info,backup->info))),ErrorCode::Conflict,"Frozen subscription state backup changed");
  auto current=read(active,name,MaximumInventory);require(current.has_value(),ErrorCode::Conflict,"Subscription state primary is absent");auto stage=read(active,name+".saving",MaximumInventory);
  const auto index=fixedStateMatches(current->bytes,images);std::optional<std::uint8_t> staged;if(stage){staged=fixedStateMatches(stage->bytes,images);}return {std::move(*current),std::move(stage),index,staged};
}
void retireFixedSubscriptionStage(StateHandle active,const fs::path& name,const File& expected){
  const auto now=read(active,name,MaximumInventory);require(now&&now->bytes==expected.bytes&&unchanged(now->info,expected.info),ErrorCode::Conflict,"Owned subscription state stage changed");
  take(detail::retireStateFile(active, name, expected.info));
  take(detail::syncStateDirectory(active));
}
void publishFixedSubscriptionState(const ProfileLease& lease,StateHandle active,const std::string& name,const std::optional<File>& backup,const std::array<std::string_view,3>& images,unsigned desired,std::string_view owner,void(*observer)(SubscriptionDownloadStateStage)=nullptr){
  require(desired<images.size()&&!owner.empty(),ErrorCode::Conflict,"Missing fixed subscription state recipe or owner");acquisitionOwnerCurrent(lease,owner);
  const auto before=observeFixedSubscriptionState(active,name,backup,images);const auto savingName=name+".saving";auto stage=before.saving;
  if(before.primary.bytes==images[desired]){if(stage){acquisitionOwnerCurrent(lease,owner);retireFixedSubscriptionStage(active,savingName,*stage);}return;}
  if(stage&&stage->bytes!=images[desired]){acquisitionOwnerCurrent(lease,owner);retireFixedSubscriptionStage(active,savingName,*stage);stage.reset();}
  const auto mode = detail::stateWriteMode(before.primary.info);
  if (!stage) {
    acquisitionOwnerCurrent(lease, owner);
    const auto written = writeStage(active, savingName, images[desired], mode, &before.primary.info);
    stage = read(active, savingName, MaximumInventory);
    require(stage && unchanged(written, stage->info) && stage->bytes == images[desired],
        ErrorCode::Conflict, "Created subscription state stage changed");
  }
#ifndef _WIN32
  const auto held = openStage(active, savingName, stage->info);
  if (stage->info.group != before.primary.info.group || detail::stateWriteMode(stage->info) != mode) {
    setIntakePermissions(held.get(), mode, &before.primary.info);
    stage = read(active, savingName, MaximumInventory);
    require(stage && unchanged(take(stateStamp(held.get())), stage->info) && stage->bytes == images[desired],
        ErrorCode::Conflict, "Resumed subscription state stage changed");
  }
  take(detail::syncStateFile(held.get()));
  take(detail::syncStateDirectory(active));
#endif
  if(observer){observer(SubscriptionDownloadStateStage::SavingSynced);}
  const auto ready=observeFixedSubscriptionState(active,name,backup,images);require(ready.primary.bytes==before.primary.bytes&&unchanged(ready.primary.info,before.primary.info)&&ready.saving&&ready.saving->bytes==stage->bytes&&unchanged(ready.saving->info,stage->info),ErrorCode::Conflict,"Subscription state CAS preimage changed");
  acquisitionOwnerCurrent(lease,owner);move(active, savingName, name, true, stage->info);
  const auto after=observeFixedSubscriptionState(active,name,backup,images);require(after.primary.bytes==images[desired]&&!after.saving,ErrorCode::Conflict,"Subscription state postimage is not verified");acquisitionOwnerCurrent(lease,owner);
}
