// Included only for member definitions; sealed Data is in torrent_intake.cpp.
namespace {
void validateExistingPrivateFlag(const Node& info,bool allowPrivate) {
  if(const auto* flag=info.find("private")){
    // The original tests a Java int, while the SDK tests the full integer.
    // Accept values for which the two readers agree on the torrent's privacy.
    require(flag->type==Node::Type::Integer&&(flag->integer==0
        ||(allowPrivate&&static_cast<std::uint32_t>(flag->integer)!=0)),
        ErrorCode::Unsupported,"Existing target has an unsupported private flag");
  }
}
bool supportedExistingSubscriptionIdentity(const OriginalTorrentIdentity& identity,const Node& info,
    bool allowVersioned) {
  return allowVersioned||(identity.selected==OriginalSelectedHash::V1&&identity.full.v1&&!identity.full.v2
      &&!info.find("meta version")&&!info.find("file tree"));
}

bool hasExistingSubscriptionAlias(const OriginalTorrentIdentity& identity,const core::TorrentHash& hash) {
  return hash!=identity.originalKey&&matchesOriginalTorrentKeyPrefix(identity,hash.bytes());
}

}
ExistingStoppedSubscriptionTarget::ExistingStoppedSubscriptionTarget(std::unique_ptr<Data> data)noexcept:data_(std::move(data)){}
ExistingStoppedSubscriptionTarget::ExistingStoppedSubscriptionTarget(ExistingStoppedSubscriptionTarget&&)noexcept=default;
ExistingStoppedSubscriptionTarget& ExistingStoppedSubscriptionTarget::operator=(ExistingStoppedSubscriptionTarget&&)noexcept=default;
ExistingStoppedSubscriptionTarget::~ExistingStoppedSubscriptionTarget()=default;
const ExistingStoppedSubscriptionTarget::Images& ExistingStoppedSubscriptionTarget::images()const noexcept{return data_->view;}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::current(const ProfileLease& lease,std::uint64_t session,std::string_view owner)const{
  try{require(bool(data_),ErrorCode::Conflict,"Existing target observation was consumed");auto access=take(lease.sourceAccess());data_->verify(lease,session,owner);return {};}
  catch(const Failure& error){auto value=error.error;if(value.code==ErrorCode::Missing){value.code=ErrorCode::Conflict;}return std::unexpected(std::move(value));}catch(const std::bad_alloc&){return std::unexpected(Error{ErrorCode::Io,"Insufficient memory rechecking existing target"});}
  catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Cannot safely recheck existing target"});}
}
std::expected<ExistingStoppedSubscriptionTarget,Error> ExistingStoppedSubscriptionTarget::capture(
    const ProfileLease& lease,const TorrentIntakeMetadata& metadata,const fs::path& destination,std::uint64_t session,std::stop_token stop,std::optional<SubscriptionDownloadNetwork> network){
  return captureBound(lease,metadata,destination,session,stop,false,network);
}
std::expected<ExistingStoppedSubscriptionTarget,Error> ExistingStoppedSubscriptionTarget::captureSharingVerified(
    const ProfileLease& lease,const TorrentIntakeMetadata& metadata,const fs::path& destination,std::uint64_t session,std::stop_token stop){
  return captureBound(lease,metadata,destination,session,stop,true);
}
std::expected<ExistingStoppedSubscriptionTarget,Error> ExistingStoppedSubscriptionTarget::captureBound(
    const ProfileLease& lease,const TorrentIntakeMetadata& metadata,const fs::path& destination,std::uint64_t session,std::stop_token stop,bool sharingVerified,std::optional<SubscriptionDownloadNetwork> network){
  try{
    require(session&&metadata.data_&&!stop.stop_requested(),ErrorCode::Cancelled,"Existing target capture requires a live session and metadata");
    auto access=take(lease.sourceAccess());noAcquisitionIntent(lease);
    auto data=std::make_unique<Data>();data->lease=take(lease.retain());data->session=session;data->profile=pathFromUtf8(profilePath(lease));
    data->scope(data->profile);data->scope(metadata.data_->path.parent_path());
    const auto root=data->profile,active=root/"active",archives=root/"torrents";
    for(const auto* name:ExistingRootPending){data->missing(root/name);}
    for(const auto* name:ExistingSettings){data->observe(root/name);}
    for(const auto* name:ExistingSettingsPending){data->missing(root/name);}
    const auto& fetched=data->observe(metadata.data_->path,MaximumMetadata);require(fetched&&fetched->bytes==metadata.data_->input.bytes&&unchanged(fetched->info,metadata.data_->input.info),ErrorCode::Conflict,"Fetched existing-target metainfo changed");
    const auto subject=metadataSubject(fetched->bytes,metadata.data_->filenameConversions,metadata.data_->decoderShowAll);const auto* info=subject.torrent.find("info");
    require(subject.hash==metadata.hash()&&info&&supportedExistingSubscriptionIdentity(
        subject.identity,*info,!sharingVerified&&network!=SubscriptionDownloadNetwork::I2p),
        ErrorCode::Unsupported,"Existing target has an unsupported metainfo identity");
    const auto& inventory=data->observe(root/"downloads.config");const auto& inventoryBackup=data->observe(root/"downloads.config.bak");
    if(!inventory){require(!inventoryBackup,ErrorCode::Conflict,"Existing target refuses backup-only inventory");return std::unexpected(Error{ErrorCode::Missing,"No matching actual inventory row"});}auto source=parse(inventory->bytes,Data::DocumentBytes);uniqueKeys(source.root());
    const auto library=take([&]()->std::expected<core::LibrarySnapshot,Error>{auto value=core::readLibrary(source,{Data::MaximumRows,Data::MaximumRows});if(!value||!value->issues.empty()){return std::unexpected(Error{ErrorCode::InvalidFormat,"Existing target inventory is malformed"});}return std::move(*value);}());
    const core::SavedDownload* selected=nullptr;std::set<std::string> hashes;
    for(const auto& row:library.downloads){
      require(row.hash.has_value()&&hashes.insert(row.hash->hex()).second,ErrorCode::Conflict,"Existing target inventory has unresolved/duplicate identities");
      require(!hasExistingSubscriptionAlias(subject.identity,*row.hash),ErrorCode::Conflict,
          "Existing target has an alias collision");
      data->knownHashes.push_back(row.hash->hex());
      if(*row.hash==subject.hash){require(!selected,ErrorCode::Conflict,"Existing target is not unique");selected=&row;}

    }
    if(!selected){return std::unexpected(Error{ErrorCode::Missing,"No matching actual inventory row"});}
    pathShape(destination);std::error_code pathError;require(fs::canonical(destination,pathError)==destination&&!pathError,ErrorCode::UnsafePath,"Existing target destination is not canonical");data->scope(destination);
    require(!metadata.data_->initialDestinations.size(),ErrorCode::Unsupported,"Existing target refuses metainfo destination overrides");
    validateExistingPrivateFlag(*info,!sharingVerified);
    require(selected->persistent&&selected->originalState==70&&selected->startup==core::StartupState::Stopped&&!selected->forceStart,ErrorCode::Unsupported,"Existing target must be persistent stopped70 and unforced");
    data->scope(active);data->scope(archives);
    for(const auto& row:library.downloads){
      const auto stateName=row.hash->hex()+".dat";require(data->observe(active/stateName).has_value(),ErrorCode::Conflict,"Alias checking requires every primary state");data->observe(active/(stateName+".bak"));
      for(const auto* suffix:ExistingStatePending){data->missing(active/(stateName+suffix));}
    }
    for(const auto& pause:library.paused){require(pause.hash!=subject.hash&&!hasExistingSubscriptionAlias(subject.identity,pause.hash),
        ErrorCode::Unsupported,"Paused existing target or alias is unsupported");}
    const Node* row=nullptr;if(library.legacyMap){row=&source.root().children.at(selected->sourceIndex*2+1);}else{const auto* rows=source.find("downloads");require(rows&&rows->type==Node::Type::List,ErrorCode::InvalidFormat,"Existing target rows are missing");row=&rows->children.at(selected->sourceIndex);}
    if(sharingVerified){
      const auto intent=take(readVerifiedSeedIntent(lease,subject.hash));
      require(intent&&intent->goal==core::ExistingVerificationGoal::FullTorrent&&!intent->paused&&!intent->forceStart,ErrorCode::Unsupported,"Existing share needs its genuine full-torrent verified-seeding intent; ordinary stopped downloads are not converted");
      const auto policies=compat::originalFilePolicy(*row,subject.layout.files.size());require(policies.has_value(),ErrorCode::InvalidFormat,"Existing sharing file policy is malformed");
      for(std::size_t n=0;n<policies->size();++n){require(subject.layout.files[n].padding||!(*policies)[n].skipped,ErrorCode::Unsupported,"Existing sharing requires every actual non-padding file selected");}
      for(const auto* key:{AllocationModeKey,AllocationStateKey,AllocationSnapshotKey}){require(!row->find(key),ErrorCode::Unsupported,"Existing sharing refuses allocation controller intent");}
    }else{
    for(const auto* key:{VerifiedSeedKey,VerifiedSeedGoalKey,AllocationModeKey,AllocationStateKey,AllocationSnapshotKey}){require(!row->find(key),ErrorCode::Unsupported,"Existing target has verification/allocation controller intent");}
    }
    const auto resolved=take(resolveOriginalSaveRoot(*selected,subject.layout));require(!selected->legacySavePath&&resolved.saveDirectory==pathToUtf8(destination)&&resolved.saveFile&&*resolved.saveFile==subject.layout.name,ErrorCode::Unsupported,"Existing target needs its unchanged canonical default destination");
    const auto archivePath=pathFromUtf8(selected->torrentFile);require(archivePath==archives/(subject.hash.hex()+".torrent"),ErrorCode::Unsupported,"Existing target needs its canonical primary profile archive");
    const auto& archive=data->observe(archivePath,MaximumMetadata);const auto& archiveBackup=data->observe(withSuffix(archivePath, ".bak"),MaximumMetadata);require(archive.has_value(),ErrorCode::Conflict,"Existing target has no primary archive");
    for(const auto* suffix:ExistingStatePending){data->missing(withSuffix(archivePath, suffix));}
    const auto archiveSubject=metadataSubject(archive->bytes,metadata.data_->filenameConversions,metadata.data_->decoderShowAll);
    existingSameLayout(archiveSubject.layout,subject.layout);take(matchOriginalFullHashes(archiveSubject.identity.full,subject.identity.full));require(archiveSubject.identity.selected==subject.identity.selected&&archiveSubject.hash==subject.hash,ErrorCode::Conflict,"Existing archive selected identity differs");
    data->rawInfo=std::string(take(originalTorrentInfoSubject(subject.torrent)));require(take(originalTorrentInfoSubject(archiveSubject.torrent))==data->rawInfo,ErrorCode::Conflict,"Existing archive raw info differs from fetched metainfo");
    const auto statePath=active/(subject.hash.hex()+".dat");data->statePath=statePath;data->archivePath=archivePath;const auto& state=data->observe(statePath);const auto& stateBackup=data->observe(withSuffix(statePath, ".bak"));
    require(supportsFixedStatePermissions(state->info),ErrorCode::Unsupported,"Existing fixed state does not support special permission bits");
    auto envelope=EncodedDocument::parse(state->bytes,compatibleConfigLimits());require(envelope.has_value(),ErrorCode::InvalidFormat,"Existing primary state cannot be decoded");const auto& stateDoc=envelope->document();uniqueKeys(stateDoc.root());
    const auto stateLayout=compat::originalLayout(stateDoc,100000,metadata.data_->filenameConversions,metadata.data_->decoderShowAll);require(stateLayout.has_value(),ErrorCode::InvalidFormat,"Existing state layout is unavailable");existingSameLayout(*stateLayout,subject.layout);
    require(take(originalTorrentInfoSubject(stateDoc))==data->rawInfo,ErrorCode::Conflict,"Existing state raw info differs from fetched metainfo");const auto stateIdentity=take(selectOriginalTorrentIdentity(stateDoc,{data->rawInfo,subject.identity.full}));
    take(matchOriginalFullHashes(stateIdentity.full,subject.identity.full));require(stateIdentity.selected==subject.identity.selected&&stateIdentity.originalKey==subject.hash,ErrorCode::Conflict,"Existing state identity is an alias");
    const auto* attributes=stateDoc.find("attributes");
    require(attributes&&attributes->type==Node::Type::Dictionary&&hasSubscriptionNetwork(*attributes,network),
        ErrorCode::Unsupported,"Existing target must match the subscription download network");
    if(const auto* links=attributes->find("filelinks2")){require(links->type==Node::Type::List&&links->children.empty(),ErrorCode::Unsupported,"Existing linked files are unsupported");}
    if(const auto* alternate=attributes->find("dnd_al")){require(alternate->type==Node::Type::Bytes&&alternate->bytes.empty(),ErrorCode::Unsupported,"Existing DND aliases are unsupported");}
    data->missing(active/subject.hash.hex());data->attributes=raw(stateDoc,*attributes);
    for(const auto* name:{"cache.dat","cache.dat.bak"}){data->observe(active/name);}
    for(const auto* name:ExistingCachePending){data->missing(active/name);}
    require(data->inputs.at(active/"cache.dat").has_value()||!data->inputs.at(active/"cache.dat.bak"),ErrorCode::Conflict,"Existing target refuses backup-only cache resolution");
    if(const auto& cache=data->inputs.at(active/"cache.dat")){
      auto decoded=EncodedDocument::parse(cache->bytes,compatibleConfigLimits());
      require(decoded&&decoded->compressed(),ErrorCode::InvalidFormat,"Existing cache cannot be decoded");
      auto cached=core::readStateCache(decoded->document());
      require(cached&&cached->issues.empty()&&!stateCacheContainsOriginalIdentity(*cached,subject.identity),
          ErrorCode::Conflict,"Existing target cache has an identity collision");
    }
    auto store=take(TorrentStateStore::open(lease));for(const auto& saved:library.downloads){auto actual=take(store.load(lease,*saved.hash));require(!actual.recoveredBackup(),ErrorCode::Conflict,"Alias checking refuses backup-state fallback");}
    auto otherInventory=source;
    if(library.legacyMap){std::string encoded="d";for(std::size_t n=0;n<source.root().children.size();n+=2){if(n/2!=selected->sourceIndex){encoded+=raw(source,source.root().children[n])+raw(source,source.root().children[n+1]);}}data->independence.before=encoded+'e';}
    else{const auto* rows=source.find("downloads");std::string encoded="l";for(std::size_t n=0;n<rows->children.size();++n){if(n!=selected->sourceIndex){encoded+=raw(source,rows->children[n]);}}put(otherInventory,"downloads",encoded+'e');data->independence.before=otherInventory.serialize();}
    require(subject.layout.files.size()<=4096,ErrorCode::Unsupported,"Existing target file scope exceeds bound");data->independence.hash=subject.hash;data->independence.metadata=fetched->bytes;data->independence.destination=pathToUtf8(destination);data->independence.profile=pathToUtf8(root);data->independence.filenameConversions=metadata.filenameConversions();data->independence.decoderShowAll=metadata.decoderShowAll();
    IntakeFileOptions aliasCheck{};const auto paths=physicalIntakePaths(subject.layout,destination,subject.layout.name,{},metadata.filenameConversions());for(std::size_t n=0;n<paths.size();++n){if(!subject.layout.files[n].padding&&!paths[n].empty()){aliasCheck.destinations.push_back({static_cast<std::uint32_t>(n),pathToUtf8(paths[n])});}}
    require(!aliasCheck.destinations.empty(),ErrorCode::Unsupported,"Existing target has no ordinary payload leaf");data->independence.options=std::move(aliasCheck);
    const auto view=[](const std::optional<File>& value)->std::optional<std::string_view>{return value?std::optional<std::string_view>{value->bytes}:std::nullopt;};
    data->view={subject.hash,subject.identity,data->rawInfo,inventory->bytes,archive->bytes,state->bytes,data->attributes,state->bytes,state->bytes,view(inventoryBackup),view(archiveBackup),view(stateBackup),destination,!isPublicOriginalTorrentInfo(*info)};
    require(!stop.stop_requested(),ErrorCode::Cancelled,"Existing target capture cancelled");data->verify(lease,session,{});
    // The network temp is authenticated input value, not a permanent target
    // capability. After this full capture, cleanup/crash recovery needs only
    // stored geometry and the actual archive/state/inventory target.
    if(metadata.data_->path!=archivePath&&metadata.data_->path!=statePath&&metadata.data_->path!=root/"downloads.config"){
      data->inputs.erase(metadata.data_->path);const auto tempParent=metadata.data_->path.parent_path();
      data->directories.erase(std::remove_if(data->directories.begin(),data->directories.end(),[&](const auto& observed){return observed.path==tempParent&&observed.path!=root&&observed.path!=active&&observed.path!=archives&&observed.path!=destination;}),data->directories.end());
    }
    data->bytes=data->independence.metadata.size();for(const auto& [path,value]:data->inputs){static_cast<void>(path);if(value){require(value->bytes.size()<=Data::TotalBytes-data->bytes,ErrorCode::Unsupported,"Existing frozen target exceeds total bound");data->bytes+=value->bytes.size();}}
    data->closedPaths();return ExistingStoppedSubscriptionTarget(std::move(data));
  }catch(const Failure& error){auto value=error.error;if(value.code==ErrorCode::Missing){value.code=ErrorCode::Conflict;}return std::unexpected(std::move(value));}catch(const std::bad_alloc&){return std::unexpected(Error{ErrorCode::Io,"Insufficient memory capturing existing target"});}
  catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Cannot safely capture existing target"});}
}


std::expected<ExistingStoppedSubscriptionTarget,Error> ExistingStoppedSubscriptionTarget::captureAutomatic(
    const ProfileLease& lease,const TorrentIntakeMetadata& metadata,std::uint64_t session,std::stop_token stop,
    std::optional<SubscriptionDownloadNetwork> network){
  try{
    require(metadata.data_&&!stop.stop_requested(),ErrorCode::Cancelled,"Automatic existing capture needs actual metainfo");fs::path destination;
    {
      auto access=take(lease.sourceAccess());noAcquisitionIntent(lease);const auto primary=read(lease.directoryHandle(),"downloads.config",Data::DocumentBytes),backup=read(lease.directoryHandle(),"downloads.config.bak",Data::DocumentBytes);
      if(!primary){require(!backup,ErrorCode::Conflict,"Automatic existing target has backup-only inventory");return std::unexpected(Error{ErrorCode::Missing,"No matching actual inventory row"});}
      const auto source=parse(primary->bytes,Data::DocumentBytes);const auto library=core::readLibrary(source,{Data::MaximumRows,Data::MaximumRows});require(library&&library->issues.empty(),ErrorCode::InvalidFormat,"Automatic existing inventory is malformed");
      const core::SavedDownload* selected=nullptr;for(const auto& row:library->downloads){if(row.hash&&*row.hash==metadata.hash()){require(!selected,ErrorCode::Conflict,"Automatic existing target is duplicated");selected=&row;}}
      if(!selected){return std::unexpected(Error{ErrorCode::Missing,"No matching actual inventory row"});}
      const auto resolved=take(resolveOriginalSaveRoot(*selected,metadata.layout()));destination=pathFromUtf8(resolved.saveDirectory);
    }
    auto target=take(capture(lease,metadata,destination,session,stop,network));
    const auto subject=metadataSubject(metadata.data_->input.bytes,metadata.filenameConversions(),metadata.decoderShowAll());
    target.data_->automatic=AutomaticIntakeContext::capture(lease,subject,std::string(target.images().archive),metadata.filenameConversions());
    target.data_->verify(lease,session,{});return target;
  }catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Cannot capture actual retained automatic target"});}
}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::prepareAutomatic(FixedSubscriptionDownloadPreparation preparation){
  if(!data_||!data_->automatic){return std::unexpected(Error{ErrorCode::Conflict,"Actual automatic target context missing"});}return prepare(std::move(preparation));
}
const search::detail::SubscriptionAutomaticPolicyValues* ExistingStoppedSubscriptionTarget::automaticPolicy()const noexcept{return data_&&data_->automatic?&data_->automatic->policy:nullptr;}
const search::detail::SubscriptionAutomaticGeometry* ExistingStoppedSubscriptionTarget::automaticGeometry()const noexcept{return data_&&data_->automatic?&data_->automatic->geometry:nullptr;}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::prepareAutomaticArtifacts(const ProfileLease& lease,std::uint64_t session,std::string_view owner){
  try{require(data_&&data_->automatic&&data_->preparation,ErrorCode::Conflict,"Automatic existing target is not sealed");data_->verify(lease,session,owner,true,true);data_->automatic->stageOwned(lease,owner);if(!data_->automatic->copyParentScope){data_->automatic->copyParentScope=automaticDirectoryStamp(data_->automatic->copyPath.parent_path());}data_->recipe=data_->encodeRecipe();require(data_->recipe.size()<=MaximumJournal,ErrorCode::Unsupported,"Automatic target created-inode recipe exceeds bound");return {};}catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Automatic existing artifact preparation requires review"});}
}
std::expected<bool,Error> ExistingStoppedSubscriptionTarget::automaticArtifactPresent(const ProfileLease& lease,std::uint64_t session,std::string_view owner)const{
  try{require(data_&&data_->automatic,ErrorCode::Conflict,"Automatic existing context missing");data_->verify(lease,session,owner,false,true);return data_->automatic->artifactPresent(lease);}catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Cannot observe automatic existing artifact"});}
}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::publishAutomaticArtifact(const ProfileLease& lease,std::uint64_t session,std::string_view owner){
  try{require(data_&&data_->automatic,ErrorCode::Conflict,"Automatic existing context missing");data_->verify(lease,session,owner,true,true);automaticOwnerRecipe(owner,data_->recipe);data_->automatic->publish(lease,owner);return {};}catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Automatic existing artifact needs review"});}
}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::rollbackAutomaticArtifact(const ProfileLease& lease,std::uint64_t session,std::string_view owner){
  try{require(data_&&data_->automatic,ErrorCode::Conflict,"Automatic existing context missing");data_->verify(lease,session,owner,false,true);automaticOwnerRecipe(owner,data_->recipe);data_->automatic->rollback(lease,owner);return {};}catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Automatic existing artifact rollback needs review"});}
}

std::expected<void,Error> ExistingStoppedSubscriptionTarget::prepare(FixedSubscriptionDownloadPreparation preparation){
  try{
    require(data_&&!data_->preparation,ErrorCode::Conflict,"Existing-target preparation is absent or already sealed");auto access=take(data_->lease->sourceAccess());data_->verify(*data_->lease,data_->session,{});
    const auto attributes=parse(data_->attributes,Data::DocumentBytes);
    require(hasSubscriptionNetwork(attributes.root(),preparation.network),ErrorCode::Conflict,
        "Existing target network differs from its fixed preparation");
    data_->states=fixedSubscriptionStateImages(std::string(data_->view.state),preparation,false);data_->preparation=std::move(preparation);data_->bindViews();data_->closedPaths();auto recipe=data_->encodeRecipe();require(recipe.size()<=MaximumJournal,ErrorCode::Unsupported,"Existing target recipe exceeds bound");data_->recipe=std::move(recipe);return {};
  }catch(const Failure& error){return std::unexpected(error.error);}catch(const std::bad_alloc&){return std::unexpected(Error{ErrorCode::Io,"Insufficient memory preparing existing target"});}
  catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Cannot prepare existing target state"});}
}
std::string_view ExistingStoppedSubscriptionTarget::frozenRecipe()const noexcept{return data_?std::string_view(data_->recipe):std::string_view{};}
const FixedSubscriptionDownloadPreparation* ExistingStoppedSubscriptionTarget::fixedPreparation()const noexcept{return data_&&data_->preparation?&*data_->preparation:nullptr;}
SubscriptionAdmission ExistingStoppedSubscriptionTarget::admission()const noexcept{return data_?data_->admission:SubscriptionAdmission{};}
std::optional<SubscriptionInventoryChange> ExistingStoppedSubscriptionTarget::inventoryChange()const noexcept{
  if(!data_||!data_->changesAdmission()){return {};}
  return SubscriptionInventoryChange{data_->view.inventory,data_->admissionInventory,data_->view.inventoryBackup};
}
std::optional<std::string_view> ExistingStoppedSubscriptionTarget::createdCategoryDefinitions()const noexcept{
  return data_&&data_->states.createdCategoryDefinitions?std::optional<std::string_view>{*data_->states.createdCategoryDefinitions}:std::nullopt;
}
std::expected<ExistingStoppedSubscriptionTarget::StateObservation,Error> ExistingStoppedSubscriptionTarget::inspectState(const ProfileLease& lease,std::uint64_t session,std::string_view owner)const{
  try{
    require(data_&&data_->preparation&&!data_->recipe.empty()&&!owner.empty(),ErrorCode::Conflict,"Existing-target owned recipe is not sealed");auto access=take(lease.sourceAccess());data_->verify(lease,session,owner,false,true);auto active=directory(data_->statePath.parent_path());
    const auto observed=observeFixedSubscriptionState(active.get(),pathToUtf8(data_->statePath.filename()),data_->inputs.at(withSuffix(data_->statePath, ".bak")),{data_->states.base,data_->states.prepared,data_->states.associated});
    const auto& original=*data_->inputs.at(data_->statePath);require(observed.primary.info.mode==original.info.mode&&observed.primary.info.group==original.info.group,ErrorCode::Conflict,"Existing state permissions changed");
    return StateObservation{observed.primaryMatches,observed.savingMatches};
  }catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Existing target state needs preserved review"});}
}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::publishPreparedState(const ProfileLease& lease,std::uint64_t session,std::string_view owner){
  try{
    require(data_&&data_->preparation&&!data_->recipe.empty(),ErrorCode::Conflict,"Existing target fixed preparation missing");auto access=take(lease.sourceAccess(true));data_->verify(lease,session,owner,true,true);const auto phase=take(inspectState(lease,session,owner));require((phase.primaryIs(StatePhase::Base)||phase.primaryIs(StatePhase::Prepared))&&(!phase.savingMatches||phase.savingIs(StatePhase::Prepared)),ErrorCode::Conflict,"Existing forward state crossed another fixed phase");auto active=directory(data_->statePath.parent_path());
    publishFixedSubscriptionState(lease,active.get(),pathToUtf8(data_->statePath.filename()),data_->inputs.at(withSuffix(data_->statePath, ".bak")),{data_->states.base,data_->states.prepared,data_->states.associated},1,owner);
    data_->verify(lease,session,owner,true,true);static_cast<void>(take(inspectState(lease,session,owner)));return {};
  }catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Existing target preparation publication needs review"});}
}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::publishAssociationState(const ProfileLease& lease,std::uint64_t session,std::string_view owner,void(*observer)(SubscriptionDownloadStateStage)){
  try{
    require(data_&&data_->preparation&&!data_->recipe.empty(),ErrorCode::Conflict,"Existing target fixed preparation missing");auto access=take(lease.sourceAccess(true));data_->verify(lease,session,owner,true,true);const auto phase=take(inspectState(lease,session,owner));require((phase.primaryIs(StatePhase::Prepared)||phase.primaryIs(StatePhase::Associated))&&(!phase.savingMatches||phase.savingIs(StatePhase::Associated)),ErrorCode::Conflict,"Existing forward state crossed another fixed phase");auto active=directory(data_->statePath.parent_path());
    publishFixedSubscriptionState(lease,active.get(),pathToUtf8(data_->statePath.filename()),data_->inputs.at(withSuffix(data_->statePath, ".bak")),{data_->states.base,data_->states.prepared,data_->states.associated},2,owner,observer);
    data_->verify(lease,session,owner,true,true);static_cast<void>(take(inspectState(lease,session,owner)));return {};
  }catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Existing target callback publication needs review"});}
}
std::expected<void,Error> ExistingStoppedSubscriptionTarget::rollbackState(const ProfileLease& lease,std::uint64_t session,std::string_view owner){
  try{
    require(data_&&data_->preparation&&!data_->recipe.empty(),ErrorCode::Conflict,"Existing target fixed preparation missing");auto access=take(lease.sourceAccess(true));data_->verify(lease,session,owner,false,true);static_cast<void>(take(inspectState(lease,session,owner)));auto active=directory(data_->statePath.parent_path());
    publishFixedSubscriptionState(lease,active.get(),pathToUtf8(data_->statePath.filename()),data_->inputs.at(withSuffix(data_->statePath, ".bak")),{data_->states.base,data_->states.prepared,data_->states.associated},0,owner);
    data_->verify(lease,session,owner,false,true);static_cast<void>(take(inspectState(lease,session,owner)));return {};
  }catch(const Failure& error){return std::unexpected(error.error);}catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Existing target rollback needs preserved review"});}
}

std::expected<void,Error> ExistingStoppedSubscriptionTarget::publishAdmissionState(
    const ProfileLease& lease,std::uint64_t session,std::string_view owner,bool forward,
    void(*observer)(SubscriptionDownloadStateStage)){
  try{
    const auto change=inventoryChange();
    require(change&&!owner.empty(),ErrorCode::Conflict,"Existing subscription admission requires its owned recipe");
    auto access=take(lease.sourceAccess(true));
    data_->verify(lease,session,owner,forward,true);
    const auto intent=parse(std::string(owner),MaximumJournal);
    require(text(intent.find("plan"))==data_->recipe,ErrorCode::Conflict,
        "Existing subscription admission requires its exact owner recipe");
    publishFixedSubscriptionState(lease,lease.directoryHandle(),"downloads.config",
        data_->inputs.at(data_->profile/"downloads.config.bak"),{change->before,change->before,change->after},
        forward?2U:0U,owner,observer);
    data_->verify(lease,session,owner,forward,true);
    return {};
  }catch(const Failure& error){return std::unexpected(error.error);}
  catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Existing subscription admission publication needs review"});}
}


std::expected<ExistingStoppedSubscriptionTarget,Error> ExistingStoppedSubscriptionTarget::restore(
    const ProfileLease& lease,const TorrentIntakeMetadata& metadata,const fs::path& destination,std::uint64_t session,std::string recipe,std::string_view owner){
  try{
    require(session&&metadata.data_&&!recipe.empty()&&recipe.size()<=MaximumJournal,ErrorCode::InvalidFormat,"Existing target recovery inputs are missing or unbounded");auto access=take(lease.sourceAccess());existingReadonlyOwner(lease,owner);
    auto record=parse(recipe,MaximumJournal);uniqueKeys(record.root());
    std::optional<std::string> automaticContext;
    if(const auto* schema=record.find("schema");schema&&schema->type==Node::Type::Bytes&&schema->bytes=="BiglyBTC.ExistingStoppedSubscriptionTarget.V2"){
      require(record.root().children.size()==6,ErrorCode::InvalidFormat,"Unknown automatic existing target wrapper");
      automaticContext=text(record.find("automatic"));
      record=parse(text(record.find("target")),MaximumJournal);
      uniqueKeys(record.root());
    }
    require(record.root().children.size()==18,ErrorCode::InvalidFormat,"Unknown existing target recipe field");
    const auto textField=[&](std::string_view key){const auto* value=record.find(key);require(value&&value->type==Node::Type::Bytes,ErrorCode::InvalidFormat,"Existing target recipe field missing");return std::string(value->bytes);};
    require(textField("schema")=="BiglyBTC.ExistingStoppedSubscriptionTarget.V1",ErrorCode::Unsupported,"Unknown existing-target recipe version");
    auto data=std::make_unique<Data>();data->lease=take(lease.retain());data->session=session;data->profile=pathFromUtf8(profilePath(lease));require(textField("profile")==pathToUtf8(data->profile)&&textField("destination")==pathToUtf8(destination),ErrorCode::Conflict,"Existing target recovery path changed");pathShape(destination);std::error_code pathError;require(fs::canonical(destination,pathError)==destination&&!pathError,ErrorCode::Conflict,"Existing target destination changed");
    const auto* showAll=record.find("showAll"),*fixed=record.find("preparation"),*files=record.find("files"),*scopes=record.find("directories");require(showAll&&showAll->type==Node::Type::Integer&&(showAll->integer==0||showAll->integer==1)&&fixed&&files&&files->type==Node::Type::Dictionary&&scopes&&scopes->type==Node::Type::Dictionary,ErrorCode::InvalidFormat,"Existing target recovery structure invalid");
    const auto conversions=textField("conversions");const bool decoderShowAll=showAll->integer==1;const auto fetched=textField("metadata");require(fetched.size()<=Data::TotalBytes,ErrorCode::Unsupported,"Existing recovery metainfo exceeds total bound");data->bytes=fetched.size();const auto subject=metadataSubject(fetched,conversions,decoderShowAll);const auto* info=subject.torrent.find("info");
    data->preparation=fixedPreparationValue(*fixed);
    require(subject.hash==metadata.hash()&&info&&initialFileDestinations(subject).empty()
        &&supportedExistingSubscriptionIdentity(subject.identity,*info,data->preparation->network!=SubscriptionDownloadNetwork::I2p),
        ErrorCode::Unsupported,"Existing target recovery requires its actual supported metainfo identity");
    validateExistingPrivateFlag(*info,true);
    data->view.localAssociation=!isPublicOriginalTorrentInfo(*info);
    data->view.hash=subject.hash;data->view.identity=subject.identity;data->view.destination=destination;data->rawInfo=std::string(take(originalTorrentInfoSubject(subject.torrent)));data->statePath=data->profile/"active"/(subject.hash.hex()+".dat");data->archivePath=data->profile/"torrents"/(subject.hash.hex()+".torrent");
    require(files->children.size()/2<32768,ErrorCode::Unsupported,"Existing recovery candidate set exceeds bound");
    for(std::size_t n=0;n<files->children.size();n+=2){const auto path = pathFromUtf8(std::string(files->children[n].bytes));pathShape(path);const auto relative=path.lexically_relative(data->profile);require(!relative.empty()&&*relative.begin()!="..",ErrorCode::UnsafePath,"Existing recovery observation escaped profile");const auto& value=files->children[n+1];std::optional<File> file;
      if(value.type==Node::Type::Integer){require(value.integer==0,ErrorCode::InvalidFormat,"Existing missing observation malformed");}
      else{require(value.type==Node::Type::Dictionary&&value.children.size()==4,ErrorCode::InvalidFormat,"Existing observation malformed");const auto* bytes=value.find("bytes"),*stamp=value.find("stamp");require(bytes&&bytes->type==Node::Type::Bytes&&stamp,ErrorCode::InvalidFormat,"Existing observation data missing");const auto maximum=(path==data->archivePath||path==withSuffix(data->archivePath, ".bak"))?MaximumMetadata:Data::DocumentBytes;require(bytes->bytes.size()<=maximum,ErrorCode::Unsupported,"Existing recovery document exceeds captured bound");auto infoValue=existingStampValue(*stamp);require(infoValue.regular&&infoValue.owned&&infoValue.links==1&&infoValue.size>=0&&static_cast<std::uint64_t>(infoValue.size)==bytes->bytes.size()&&bytes->bytes.size()<=Data::TotalBytes-data->bytes,ErrorCode::InvalidFormat,"Existing observation ownership/bounds invalid");data->bytes+=bytes->bytes.size();file=File{std::string(bytes->bytes),infoValue};}
      require(data->inputs.emplace(path,std::move(file)).second,ErrorCode::InvalidFormat,"Duplicate existing observation path");
    }
    const auto inventoryAt=data->inputs.find(data->profile/"downloads.config");require(inventoryAt!=data->inputs.end()&&inventoryAt->second,ErrorCode::InvalidFormat,"Existing recovery inventory missing");auto source=parse(inventoryAt->second->bytes,Data::DocumentBytes);uniqueKeys(source.root());const auto library=core::readLibrary(source,{Data::MaximumRows,Data::MaximumRows});require(library&&library->issues.empty(),ErrorCode::InvalidFormat,"Existing recovery inventory invalid");
    const core::SavedDownload* selected=nullptr;std::set<std::string> hashes;for(const auto& row:library->downloads){require(row.hash&&hashes.insert(row.hash->hex()).second,ErrorCode::Conflict,"Existing recovery identities unresolved/duplicated");require(!hasExistingSubscriptionAlias(subject.identity,*row.hash),ErrorCode::Conflict,"Existing recovery has an alias collision");data->knownHashes.push_back(row.hash->hex());if(*row.hash==subject.hash){selected=&row;}}
    require(selected&&selected->persistent&&selected->originalState==70&&selected->startup==core::StartupState::Stopped&&!selected->forceStart,ErrorCode::Conflict,"Existing recovery target is no longer stopped/unforced");for(const auto& pause:library->paused){require(pause.hash!=subject.hash&&!hasExistingSubscriptionAlias(subject.identity,pause.hash),
        ErrorCode::Conflict,"Existing recovery target or alias is paused");}
    const Node* selectedRow=library->legacyMap?&source.root().children.at(selected->sourceIndex*2+1):&source.find("downloads")->children.at(selected->sourceIndex);for(const auto* key:{VerifiedSeedKey,VerifiedSeedGoalKey,AllocationModeKey,AllocationStateKey,AllocationSnapshotKey}){require(!selectedRow->find(key),ErrorCode::Conflict,"Existing recovery target has controller intent");}
    const auto resolved=take(resolveOriginalSaveRoot(*selected,subject.layout));require(!selected->legacySavePath&&resolved.saveFile&&resolved.saveDirectory==pathToUtf8(destination)&&*resolved.saveFile==subject.layout.name&&pathFromUtf8(selected->torrentFile)==data->archivePath&&!intersectsSaveName(destination/pathFromUtf8(subject.layout.name),data->profile),ErrorCode::Conflict,"Existing recovery target location changed");
    data->closedPaths();const auto& archive=data->inputs.at(data->archivePath),&base=data->inputs.at(data->statePath);require(archive&&base&&supportsFixedStatePermissions(base->info)&&metadata.data_->path==data->archivePath&&metadata.data_->input.bytes==archive->bytes&&unchanged(metadata.data_->input.info,archive->info),ErrorCode::Conflict,"Existing recovery needs its actual canonical archive descriptor");
    const auto archived=metadataSubject(archive->bytes,conversions,decoderShowAll);existingSameLayout(archived.layout,subject.layout);require(archived.identity.selected==subject.identity.selected&&archived.hash==subject.hash&&take(originalTorrentInfoSubject(archived.torrent))==data->rawInfo,ErrorCode::Conflict,"Existing archive differs from full frozen metainfo identity");take(matchOriginalFullHashes(archived.identity.full,subject.identity.full));
    auto state=EncodedDocument::parse(base->bytes,compatibleConfigLimits());require(state.has_value(),ErrorCode::InvalidFormat,"Existing recovery base state malformed");uniqueKeys(state->document().root());require(take(originalTorrentInfoSubject(state->document()))==data->rawInfo,ErrorCode::Conflict,"Existing recovery base raw info differs");const auto identity=take(selectOriginalTorrentIdentity(state->document(),{data->rawInfo,subject.identity.full}));require(identity.selected==subject.identity.selected&&identity.originalKey==subject.hash,ErrorCode::Conflict,"Existing recovery base identity is aliased");take(matchOriginalFullHashes(identity.full,subject.identity.full));
    const auto stateLayout=compat::originalLayout(state->document(),100000,conversions,decoderShowAll);require(stateLayout.has_value(),ErrorCode::InvalidFormat,"Existing recovery geometry unavailable");existingSameLayout(*stateLayout,subject.layout);
    const auto* attributes=state->document().find("attributes");
    require(attributes&&attributes->type==Node::Type::Dictionary&&hasSubscriptionNetwork(*attributes,data->preparation->network),
        ErrorCode::Conflict,"Existing recovery target differs from its fixed network");
    if(const auto* links=attributes->find("filelinks2")){require(links->type==Node::Type::List&&links->children.empty(),ErrorCode::Conflict,"Existing recovery target has file aliases");}if(const auto* alternate=attributes->find("dnd_al")){require(alternate->type==Node::Type::Bytes&&alternate->bytes.empty(),ErrorCode::Conflict,"Existing recovery target has DND alias");}
    const auto frozenAbsent=[&](const fs::path& path){const auto found=data->inputs.find(path);require(found!=data->inputs.end()&&!found->second,ErrorCode::InvalidFormat,"Existing recipe contains a pending recovery observation");};for(const auto* name:ExistingRootPending){frozenAbsent(data->profile/name);}for(const auto* name:ExistingSettingsPending){frozenAbsent(data->profile/name);}for(const auto& hash:data->knownHashes){for(const auto* suffix:ExistingStatePending){frozenAbsent(data->profile/"active"/(hash+".dat"+suffix));}}for(const auto* suffix:ExistingStatePending){frozenAbsent(withSuffix(data->archivePath, suffix));}for(const auto* name:ExistingCachePending){frozenAbsent(data->profile/"active"/name);}frozenAbsent(data->profile/"active"/subject.hash.hex());
    const auto& cache=data->inputs.at(data->profile/"active/cache.dat"),&cacheBackup=data->inputs.at(data->profile/"active/cache.dat.bak");
    require(cache||!cacheBackup,ErrorCode::Conflict,"Existing recovery has backup-only cache");
    if(cache){
      auto decoded=EncodedDocument::parse(cache->bytes,compatibleConfigLimits());
      require(decoded&&decoded->compressed(),ErrorCode::InvalidFormat,"Existing recovery cache invalid");
      auto values=core::readStateCache(decoded->document());
      require(values&&values->issues.empty()&&!stateCacheContainsOriginalIdentity(*values,subject.identity),
          ErrorCode::Conflict,"Existing recovery cache has an identity collision");
    }
    const std::set<fs::path> expectedScopes{data->profile,data->profile/"active",data->profile/"torrents",destination};std::set<fs::path> actualScopes;for(std::size_t n=0;n<scopes->children.size();n+=2){auto path = pathFromUtf8(std::string(scopes->children[n].bytes));require(expectedScopes.contains(path)&&actualScopes.insert(path).second,ErrorCode::InvalidFormat,"Unknown existing recovery directory scope");auto saved=existingStampValue(scopes->children[n+1]);require(saved.directory&&saved.owned,ErrorCode::InvalidFormat,"Existing recovery directory ownership invalid");auto held=directory(path);data->directories.push_back({path,std::move(held),saved});}require(actualScopes==expectedScopes,ErrorCode::InvalidFormat,"Missing existing recovery directory scope");
    auto otherInventory=source;if(library->legacyMap){std::string encoded="d";for(std::size_t n=0;n<source.root().children.size();n+=2){if(n/2!=selected->sourceIndex){encoded+=raw(source,source.root().children[n])+raw(source,source.root().children[n+1]);}}data->independence.before=encoded+'e';}else{const auto* rows=source.find("downloads");std::string encoded="l";for(std::size_t n=0;n<rows->children.size();++n){if(n!=selected->sourceIndex){encoded+=raw(source,rows->children[n]);}}put(otherInventory,"downloads",encoded+'e');data->independence.before=otherInventory.serialize();}
    require(subject.layout.files.size()<=4096,ErrorCode::Unsupported,"Existing recovery file count exceeds bound");data->independence.hash=subject.hash;data->independence.metadata=fetched;data->independence.destination=pathToUtf8(destination);data->independence.profile=pathToUtf8(data->profile);data->independence.filenameConversions=conversions;data->independence.decoderShowAll=decoderShowAll;IntakeFileOptions aliasCheck{};const auto paths=physicalIntakePaths(subject.layout,destination,subject.layout.name,{},conversions);for(std::size_t n=0;n<paths.size();++n){if(!subject.layout.files[n].padding&&!paths[n].empty()){aliasCheck.destinations.push_back({static_cast<std::uint32_t>(n),pathToUtf8(paths[n])});}}require(!aliasCheck.destinations.empty(),ErrorCode::Unsupported,"Existing recovery has no payload leaf");data->independence.options=std::move(aliasCheck);
    if(automaticContext){
      data->automatic=AutomaticIntakeContext::restore(lease,subject,archive->bytes,conversions,*automaticContext);
      if(data->preparation->stoppedForPreparation){
        const auto& primary=data->inputs.at(data->profile/"biglybt.config");
        const auto& backup=data->inputs.at(data->profile/"biglybt.config.bak");
        const auto& context=*data->automatic;
        require(primary&&primary->bytes==context.settings.bytes&&unchanged(primary->info,context.settings.info)
            &&bool(backup)==bool(context.settingsBackup)
            &&(!backup||(backup->bytes==context.settingsBackup->bytes&&unchanged(backup->info,context.settingsBackup->info))),
            ErrorCode::Conflict,"Existing automatic recovery settings witnesses differ");
      }
    }
    data->states=fixedSubscriptionStateImages(base->bytes,*data->preparation,false);data->bindViews();data->recipe=data->encodeRecipe();require(data->recipe==recipe,ErrorCode::InvalidFormat,"Existing recipe is not closed/canonical");
    // Readonly owner-candidate validation precedes coordinator promotion. This
    // constructs no forward policy grant and accepts no generic state override.
    data->checkDirectories();data->checkInputs(false,true);auto active=directory(data->statePath.parent_path());const auto actual=observeFixedSubscriptionState(active.get(),pathToUtf8(data->statePath.filename()),data->inputs.at(withSuffix(data->statePath, ".bak")),{data->states.base,data->states.prepared,data->states.associated});require(actual.primary.info.mode==base->info.mode&&actual.primary.info.group==base->info.group,ErrorCode::Conflict,"Existing recovery state permissions changed");data->checkInputs(false,true);data->checkDirectories();existingReadonlyOwner(lease,owner);
    return ExistingStoppedSubscriptionTarget(std::move(data));
  }catch(const Failure& error){auto value=error.error;if(value.code==ErrorCode::Missing){value.code=ErrorCode::Conflict;}return std::unexpected(std::move(value));}catch(const std::bad_alloc&){return std::unexpected(Error{ErrorCode::Io,"Insufficient memory restoring existing target"});}
  catch(...){return std::unexpected(Error{ErrorCode::Conflict,"Existing target recovery requires preserved review"});}
}
