// Included inside worker-affine SessionBridge::Host. No GUI/provider callback.
  std::unique_ptr<storage::CategoryStore> categoryStore;
  storage::CategorySnapshot categorySnapshot;
  storage::CategoryDeletionRecovery categoryRecovery;
  bool categoryRecoveryStartup=false,recoveryDrainOffered=false,recoveryDrainStarted=false;
  storage::CategoryTargetSnapshot categoryAssignment;
  ui::Target categorySelection;
  std::shared_ptr<const core::SavedCategories> categorySource;
  quint64 categoryRevision=0,lastCategoryRequest=0;
  void invalidateCategoryRead(){
    if(categoryRevision==std::numeric_limits<quint64>::max()){
      throw Failure{{storage::ErrorCode::Unsupported,"Category presentation revisions are exhausted"}};
    }
    ++categoryRevision;categoryRecovery={};categorySnapshot={};categorySource.reset();categoryAssignment={};categorySelection={};
  }
  void acceptCategories(storage::CategorySnapshot value,
      const std::shared_ptr<storage::CategorySnapshot>& holder){
    *holder=std::move(value);categorySnapshot=*holder;
    categorySource=std::shared_ptr<const core::SavedCategories>(holder,holder->categories());
  }
  void reloadCategories(std::stop_token stop){
    auto holder=std::make_shared<storage::CategorySnapshot>();invalidateCategoryRead();
    // Explicit read only: preserve recovery journals/candidates, never replay.
    if(categoryStore&&categoryStore->recoveryRequired()){take(categoryStore->close());categoryStore.reset();}
    if(!categoryStore){categoryStore=take(storage::CategoryStore::open(lease,stop));acceptCategories(take(categoryStore->snapshot()),holder);}
    else{acceptCategories(take(categoryStore->reload(stop)),holder);}
    categoryRecovery=take(categoryStore->inspectRemove(categorySnapshot,stop));
  }
  void categoryState(ui::CategoryCommandPacket& packet)const{
    packet.generation=categoryRevision;packet.libraryRevision=revision;
    packet.categories=categorySource;packet.writable=categorySnapshot.writable();
    packet.readState=!categorySnapshot.valid()?ui::CategoryReadState::Failed:
        categorySnapshot.missing()?ui::CategoryReadState::Missing:ui::CategoryReadState::Ready;
    packet.deletionSupported=categoryStore&&categoryDeletionSupported(*categoryStore);
    packet.recoveryRequired=categoryStore&&categoryStore->recoveryRequired();
    using Source=storage::CategoryDeletionRecovery;using View=ui::CategoryRecoveryInfo;
    switch(categoryRecovery.state){
      case Source::State::None:packet.recovery.state=View::State::None;break;
      case Source::State::Resumable:packet.recovery.state=View::State::Resumable;break;
      case Source::State::Review:packet.recovery.state=View::State::Review;break;
    }
    packet.recovery.name=text(categoryRecovery.name);packet.recovery.reason=text(categoryRecovery.reason);
    packet.recovery.acknowledgedMembers=categoryRecovery.acknowledgedMembers;
    packet.recovery.totalMembers=categoryRecovery.totalMembers;
    packet.recovery.definitionAcknowledged=categoryRecovery.definitionAcknowledged;
    packet.restartRequired=categoryRecoveryStartup;
  }
  void categoryTarget(ui::CategoryCommandPacket& packet,const ui::Target& target,std::stop_token stop){
    accepts(target);const auto hash=identity(target);
    if(pendingTargets.contains(hash.hex())){throw Failure{{storage::ErrorCode::Unsupported,"Resolve magnet metadata before assigning a category"}};}
    const auto source=take(categoryStore->readTarget(categorySnapshot,hash,stop));
    const auto* assigned=source.assignment();
    if(!assigned){throw Failure{{storage::ErrorCode::Conflict,"Category target is unavailable"}};}
    categoryAssignment=source;categorySelection=target;
    packet.target=target;packet.assignmentLoaded=true;packet.assignmentResolved=assigned->resolved;
    if(assigned->declaredName){packet.assignedName=text(*assigned->declaredName);}
  }
  void invalidateCategoryCaches(){
    schedulerMemberships.clear();schedulerTagsLoaded=false;schedulerTagsAvailable=false;schedulerLastTick={};
    manualResolvedLibrary=0;manualMembership.reset();
  }
  void noteSubscriptionCategory(const SavedSubscriptionAcquisition::Outcome& outcome){
    if(!outcome.associated||!outcome.categoryPrepared){return;}
    invalidateCategoryCaches();
    categoryAssignment={};categorySelection={};
    if(!outcome.categoryCreation){return;}
    noteCategoryCreation(*outcome.categoryCreation);
  }
  void noteCategoryCreation(const SavedSubscriptionAcquisition::CategoryCreation& creation){
    if(categoryStore){
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
      const auto before=categorySnapshot;
#endif
      auto holder=std::make_shared<storage::CategorySnapshot>();
      invalidateCategoryRead();
      if(auto refreshed=categoryStore->reloadAfterCreation(creation.before,creation.name)){
        acceptCategories(std::move(*refreshed),holder);
        categoryRecovery=take(categoryStore->inspectRemove(categorySnapshot));
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
        if(chats&&before.valid()){
          chats->observeCategoryDefinitionChange(lease,before,categorySnapshot,creation.name,true);
        }
#endif
      }
    }
    if(normalNetwork&&constraintNormalReady&&tagManagerAtOpen&&tagManagerAtOpen->enabled()){
      const auto before=core::readSavedCategories(creation.before);
      const auto after=core::readSavedCategories(creation.after);
      if(before&&after){
        if(!constraintWorker){
          constraintWorker=take(TagConstraintWorker::activate(lease,columnLayoutSession,*tagManagerAtOpen));
        }
        constraintWorker->recordCategoryDefinitionChange(*before,*after,creation.name,true);
      }
    }
  }
  std::expected<void,storage::Error> rebaseCategoryOwners(const core::TorrentHash& hash){
    // Both APIs are FS/pure only, selecting their real retained admission.
    // In particular the I2P facade must not dispatch Qt inside publication.
    if(engine){auto rebased=engine->rebaseCategory(lease,hash);if(!rebased){return std::unexpected(rebased.error());}}
    if(i2p){auto rebased=i2p->rebaseCategory(lease,hash);if(!rebased){return std::unexpected(rebased.error());}}
    return {};
  }
  bool simpleApiAssignmentAvailable(const core::TorrentHash& hash) const {
    const auto key = hash.hex();
    if (!normalNetwork || !engine || !lastSnapshot || replacementReviewOnly || !engine->managedAvailable() ||
        fileRecoveryRequired || recoveryDrainStarted || i2p || mixed || recheckTargets.contains(key) ||
        pendingIntents.contains(key) || pendingTargets.contains(key) || privateImports.contains(key) ||
        allocationPending.contains(key) || verifiedSeedPending.contains(key) ||
        incompleteRpcImport(hash) ||
        storage::hasPendingCategoryDeletion(lease) || storage::hasPendingFileOperation(lease) ||
        storage::hasPendingOriginalCompaction(lease) || storage::hasPendingTorrentIntake(lease)) {
      return false;
    }
    for (const auto& pending : engine->pendingMagnets()) {
      if (pending.hash == hash) { return false; }
    }
    for (const auto& row : engine->managedDownloads()) {
      using Phase = engine::ManagedPhase;
      if (row.hash == hash && (row.failure || row.recheck || row.verificationHeld ||
          row.allocationMode != core::TorrentAllocationMode::None || row.phase == Phase::Stopping ||
          row.phase == Phase::Failed || row.phase == Phase::Allocating)) { return false; }
    }
    return lastSnapshot->revision == revision && currentHashes.contains(key);
  }
  std::expected<void, storage::Error> setSimpleApiCategory(
      const core::TorrentHash& hash, const std::optional<std::string>& name) {
    using Code = storage::ErrorCode;
    const auto conflict = [] {
      return std::unexpected(storage::Error{Code::Conflict, "Resolve category or torrent ownership before assignment"});
    };
    std::unique_ptr<storage::CategoryStore> store;
    try {
      if (!simpleApiAssignmentAvailable(hash) || (categoryStore && categoryStore->recoveryRequired())) {
        return conflict();
      }
      store = take(storage::CategoryStore::open(lease));
      auto definitions = take(store->snapshot());
      auto target = take(store->readTarget(definitions, hash));
      if (!definitions.writable() || !target.writable() || !target.assignment()) { return conflict(); }
      const auto before = target.assignment()->source;
      std::optional<SavedSubscriptionAcquisition::CategoryCreation> creation;
      bool changed = false;
      auto result = publishTarget(hash, [&]() -> std::expected<void, storage::Error> {
        if (name) {
          const auto created = store->create(definitions, *name);
          if (!created) { return std::unexpected(created.error()); }
          if (created->createdName) {
            creation.emplace(SavedSubscriptionAcquisition::CategoryCreation{*created->createdName,
                std::string(definitions.categories()->source->originalBytes()),
                std::string(created->snapshot.categories()->source->originalBytes())});
            definitions = created->snapshot;
            auto fresh = store->readTarget(definitions, hash);
            if (!fresh) { return std::unexpected(fresh.error()); }
            if (!fresh->assignment() || fresh->assignment()->source->originalBytes() != before->originalBytes()) {
              return conflict();
            }
            target = std::move(*fresh);
          }
        }
        auto assigned = store->assign(definitions, target, name);
        if (!assigned) { return std::unexpected(assigned.error()); }
        changed = assigned->changed;
        return changed ? rebaseCategoryOwners(hash) : std::expected<void, storage::Error>{};
      });
      if (creation || changed) {
        invalidateCategoryCaches();
        categoryAssignment = {};
        categorySelection = {};
        // Creation may be durable even if assignment failed. Refresh both
        // observers independently and preserve the actual write outcome.
        if (creation) {
          try { noteCategoryCreation(*creation); }
          catch (...) { qWarning("Simple API category saved but observers could not refresh"); }
        }
        try { query({}); }
        catch (...) { qWarning("Simple API category library refresh failed"); }
      }
      take(std::move(result));
      return {};
    } catch (const Failure& failure) {
      if (store && store->recoveryRequired()) {
        categoryStore = std::move(store);
        invalidateCategoryCaches();
        invalidateCategoryRead();
      }
      return std::unexpected(failure.error);
    }
  }
  bool categoryRetainedOwners()const{
    // Actual owner observations, outside any source gate. An idle engine alone
    // does not prevent category recovery or ordinary close.
    if(i2p||mixed){return true;}
    if(engine){
      for(const auto& row:engine->managedDownloads()){if(row.retained){return true;}}
      for(const auto& row:engine->pendingMagnets()){if(row.retained){return true;}}
    }
    return false;
  }
  void requireCategoryInventoryWritable()const{
    if(recoveryDrainStarted||(storage::hasPendingCategoryDeletion(lease)||storage::hasPendingFileOperation(lease))){
      throw Failure{{storage::ErrorCode::Conflict,"Profile recovery is pending; guarded inventory/state writes require explicit recovery or review"}};
    }
  }
  ui::Details categoryDetails(const ui::Target& target){
    const auto value = engine?take(engine::queryCurrentTorrent(*engine,lease,identity(target))).details:take(engine::queryTorrent(lease,identity(target)));
    auto name = text(value.displayName && !value.displayName->empty() ? *value.displayName : value.name);
    if (const auto known = this->known.find(target.hash.toStdString()); known != this->known.end() && !known->second.name.isEmpty()) {
      name = known->second.name; // The original cache can own a newer display name.
    }
    known.insert_or_assign(target.hash.toStdString(), Known{name, value.bytes});
    auto files = std::make_shared<ui::FileDetails>();
    files->target = target;
    files->canEdit = engine && engine->managedAvailable() && !fileRecoveryRequired && !storage::hasPendingOriginalCompaction(lease);
    if (engine) {
      for (const auto& active : engine->managedDownloads()) {
        if (active.hash == identity(target) && (active.failure || active.phase==engine::ManagedPhase::Stopping)) { files->canEdit = false; }
      }
    }
    files->canCompact = compactionReady();
    std::vector<bool> compactable(value.entries.size(), false);
    if (files->canCompact) {
      // Read-only source/default resolution; the mutating primitive repeats all
      // geometry/control/path/alias checks under this same worker-held lease.
      auto store = take(storage::TorrentStateStore::open(lease));
      const auto state = take(store.load(lease, identity(target)));
      const auto layout = storage::readOriginalLayout(lease,state.document());
      const auto* attributes = state.document().find("attributes");
      const auto empty = core::Document::parse("de");
      if (layout && empty) {
        const auto kinds = storage::resolveOriginalStorageTypes(lease, identity(target), *layout,
            attributes ? *attributes : empty->root());
        if (kinds && !kinds->unsupportedConversion && kinds->actual.size() == compactable.size()) {
          for (std::size_t index = 0; index < compactable.size(); ++index) {
            compactable[index] = kinds->actual[index] == storage::OriginalStorageKind::Linear
                && kinds->requested[index] == storage::OriginalStorageKind::Linear;
          }
        }
      }
    }
    files->items.reserve(value.entries.size());
    for (const auto& file : value.entries) {
      files->items.push_back({file.index, text(file.path), file.bytes, file.priority, file.skipped, file.padding,
          !file.padding && compactable[static_cast<std::size_t>(file.index)]});
    }
    return {target,name,value.bytes,std::move(files)};
  }
