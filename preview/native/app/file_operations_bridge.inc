// Included after SessionBridge::Host, within biglybtc::app.
namespace {
storage::FileOperationRequest storageRequest(const ui::FileOperationRequest& request,bool deleteArchive=false,bool recycle=false) {
  storage::FileOperationKind kind;
  switch (request.operation) {
    case ui::FileOperation::RemoveKeepData: kind=storage::FileOperationKind::RemoveKeepData;break;
    case ui::FileOperation::RemoveDeleteData: kind=recycle?storage::FileOperationKind::RemoveRecycleData:storage::FileOperationKind::RemoveDeleteData;break;
    case ui::FileOperation::Relocate: kind=storage::FileOperationKind::Relocate;break;
    case ui::FileOperation::Relink: kind=storage::FileOperationKind::Relink;break;
    case ui::FileOperation::MoveFile: kind=storage::FileOperationKind::MoveFile;break;
    case ui::FileOperation::RetargetFile: kind=storage::FileOperationKind::RetargetFile;break;
    case ui::FileOperation::ReplaceFile: kind=storage::FileOperationKind::ReplaceFile;break;
    case ui::FileOperation::RevertFile: kind=storage::FileOperationKind::RevertFile;break;
    default: throw Failure{{storage::ErrorCode::Unsupported,"Unknown file operation"}};
  }
  storage::FileOperationRequest value{identity(request.target),kind,{}};
  const bool file=request.operation>=ui::FileOperation::MoveFile&&request.operation<=ui::FileOperation::ReplaceFile;
  if(file){if(request.originalIndex<0){throw Failure{{storage::ErrorCode::InvalidFormat,"Missing original file index"}};}value.fileIndex=static_cast<std::size_t>(request.originalIndex);
    if(request.operation!=ui::FileOperation::RevertFile){value.fileDestination=std::filesystem::path(request.destinationParent.toUtf8().toStdString());}}
  else{if(request.originalIndex!=-1){throw Failure{{storage::ErrorCode::InvalidFormat,"Unexpected original file index"}};}if(!request.destinationParent.isEmpty()){value.destinationParent=std::filesystem::path(request.destinationParent.toUtf8().toStdString());}}
  if(recycle){value.trashRoot=take(storage::linuxHomeTrashRoot());}
  value.deleteTorrentFile=deleteArchive;return value;
}
bool sameFilePlan(const ui::FileOperationPlanPacket& left,const ui::FileOperationPlanPacket& right) {
  return left.request==right.request&&left.approvalScopeDigest==right.approvalScopeDigest
      &&left.sourceRoot==right.sourceRoot&&left.targetRoot==right.targetRoot
      &&left.presentFiles==right.presentFiles&&left.missingFiles==right.missingFiles
      &&left.totalBytes==right.totalBytes&&left.failure==right.failure
      &&left.unsealedPreimageDirectory==right.unsealedPreimageDirectory&&left.retainedPreimage==right.retainedPreimage&&left.priorDestinationBytes==right.priorDestinationBytes&&left.priorDestinationSha256==right.priorDestinationSha256
      &&left.deleteTorrentFile==right.deleteTorrentFile&&left.recyclePayload==right.recyclePayload&&left.archivePath==right.archivePath
      &&left.archiveBytes==right.archiveBytes&&left.archivePresent==right.archivePresent&&left.archiveInternalState==right.archiveInternalState
      &&left.archiveBackupPath==right.archiveBackupPath&&left.archiveBackupBytes==right.archiveBackupBytes&&left.archiveBackupPresent==right.archiveBackupPresent
      &&std::ranges::equal(left.paths,right.paths,[](const auto& a,const auto& b){
        return a.source==b.source&&a.destination==b.destination&&a.bytes==b.bytes&&a.present==b.present;
      });
}
ui::FileOperationPlanPresentation filePlanPacket(const ui::FileOperationRequest& request,const storage::FileOperationPreview& p) {
  auto packet=std::make_shared<ui::FileOperationPlanPacket>();packet->request=request;
  packet->approvalScopeDigest=text(p.approvalScopeDigest);packet->sourceRoot=QString::fromStdString(p.sourceRoot.string());packet->targetRoot=QString::fromStdString(p.targetRoot.string());
  if(p.replacement){packet->retainedPreimage=QString::fromStdString(p.replacement->path.string());packet->priorDestinationBytes=p.replacement->bytes;packet->priorDestinationSha256=text(p.replacement->sha256);}
  if(p.unsealedPreimageDirectory){packet->unsealedPreimageDirectory=QString::fromStdString(p.unsealedPreimageDirectory->string());}
  packet->recyclePayload=p.kind==storage::FileOperationKind::RemoveRecycleData;
  packet->presentFiles=p.presentFiles;packet->missingFiles=p.missingFiles;packet->totalBytes=p.presentBytes;
  for(const auto& file:p.files){packet->paths.push_back({QString::fromStdString(file.source.string()),QString::fromStdString(file.destination.string()),static_cast<quint64>(std::max<std::int64_t>(0,file.actualBytes)),file.present});}
  if(p.torrentArchive){const auto& archive=*p.torrentArchive;packet->deleteTorrentFile=true;packet->archivePath=QString::fromStdString(archive.path.string());packet->archiveBytes=archive.bytes;packet->archivePresent=archive.present;packet->archiveInternalState=archive.internalState;}
  if(p.torrentArchiveBackup){const auto& backup=*p.torrentArchiveBackup;packet->archiveBackupPath=QString::fromStdString(backup.path.string());packet->archiveBackupBytes=backup.bytes;packet->archiveBackupPresent=backup.present;}
  return packet;
}
}
bool SessionBridge::prepareFileOperation(ui::FileOperationRequest request) {
  if(profileClosed_||!request.session||!request.request||!request.revision||request.session!=publishedColumnLayoutSession_
      ||request.target.generation!=request.revision||request.target.hash.isEmpty()){return false;}
  const bool accepted=dispatch([this,request](std::stop_token stop){
    auto failure=std::make_shared<ui::FileOperationPlanPacket>();failure->request=request;ui::FileOperationPlanPresentation result=failure;
    try{
      if(!host_||host_->columnLayoutSession!=request.session){throw Failure{{storage::ErrorCode::Conflict,"This file-operation session is closed"}};}
      if(host_->recheckTargets.contains(request.target.hash.toStdString())){throw Failure{{storage::ErrorCode::Busy,"Wait for the actual recheck to retire before changing its files"}};}
      host_->filePlan.reset();host_->filePlanPacket.reset();
      if(request.operation==ui::FileOperation::ReviewReplacement){
        if(!host_->replacementReviewOnly||!host_->fileRecoveryRequired||host_->engine||host_->azureus||request.originalIndex!=-1||!request.destinationParent.isEmpty()||request.deleteTorrentFile.value_or(false)||request.recyclePayload.value_or(false)){throw Failure{{storage::ErrorCode::Conflict,"Reopen the profile read-only before reviewing an interrupted replacement"}};}
        host_->accepts(request.target);auto prepared=take(storage::prepareInterruptedReplacementReview(host_->lease,stop));
        if(prepared.preview().hash!=identity(request.target)){throw Failure{{storage::ErrorCode::Conflict,"Select the torrent named by the interrupted replacement"}};}
        result=filePlanPacket(request,prepared.preview());host_->filePlan.emplace(std::move(prepared));host_->filePlanPacket=result;
      }else{
      if(host_->fileRecoveryRequired||storage::hasPendingFileOperation(host_->lease)){throw Failure{{storage::ErrorCode::Conflict,"Interrupted file-operation files require explicit review"}};}
      if(take(storage::recoverTorrentIntake(host_->lease))){throw Failure{{storage::ErrorCode::Conflict,"A torrent import was recovered; refresh the library"}};}
      host_->accepts(request.target);
      if(host_->pendingTargets.contains(request.target.hash.toStdString())){throw Failure{{storage::ErrorCode::Unsupported,"Metadata must be resolved before operating on torrent files"}};}
      const bool removal=request.operation==ui::FileOperation::RemoveKeepData||request.operation==ui::FileOperation::RemoveDeleteData;
      if(request.operation>=ui::FileOperation::MoveFile){const auto held=take(storage::readVerifiedSeedIntent(host_->lease,identity(request.target)));if(held){throw Failure{{storage::ErrorCode::Unsupported,"Per-file edits of verified-existing seeds need a new approved read-only scope; no data was changed"}};}}
      if(request.operation==ui::FileOperation::RemoveKeepData&&host_->route(identity(request.target))!=Host::Route::Public){throw Failure{{storage::ErrorCode::Unsupported,"Keep Data removal currently supports only an actual Public torrent"}};}
      // This workflow preserves external metadata. Only a separate, explicit
      // deletion workflow can remove an externally referenced torrent file.
      const bool deleteArchive=removal?(request.deleteTorrentFile?*request.deleteTorrentFile:(request.operation==ui::FileOperation::RemoveKeepData?false:take(storage::torrentArchiveDeletionPreference(host_->lease,stop)))):false;
      if(!removal&&request.deleteTorrentFile.value_or(false)){throw Failure{{storage::ErrorCode::Unsupported,"Archive deletion requires a removal request"}};}
      const bool recycle=request.operation==ui::FileOperation::RemoveDeleteData?(request.recyclePayload?*request.recyclePayload:take(storage::payloadRecyclePreference(host_->lease,stop))):false;
      if(request.operation!=ui::FileOperation::RemoveDeleteData&&request.recyclePayload.value_or(false)){throw Failure{{storage::ErrorCode::InvalidFormat,"Recycling belongs only to data removal"}};}
      auto prepared=take(storage::prepareFileOperation(host_->lease,storageRequest(request,deleteArchive,recycle),stop));
      result=filePlanPacket(request,prepared.preview());host_->filePlan.emplace(std::move(prepared));host_->filePlanPacket=result;
      }
    }catch(const Failure& e){failure->failure=text(e.error.message);}
    catch(const std::exception& e){failure->failure=QString::fromUtf8(e.what());}
    QMetaObject::invokeMethod(this,[this,result]{
      QPointer<SessionBridge> guard(this);if(result->request.session==publishedColumnLayoutSession_){emit fileOperationPrepared(result);}
      if(!guard){return;}guiFileOperation_.reset();completionMonitor_->stop();busy_=false;emit busyChanged(false);
    },Qt::QueuedConnection);
  },false);
  if(accepted){guiFileOperation_=request;}return accepted;
}
std::shared_ptr<ui::FileOperationResultPacket> SessionBridge::applyPreparedFileOperation(
    const ui::FileOperationSubmission& value, std::stop_token stop,bool requireMissingLowNoiseFile,
    const std::function<void(bool beforeRetirement)>& revalidateTrackerRemoval,
    const engine::TrackerAnnounceObservation* trackerRemovalReceipt) {
    const auto request=value.plan->request;auto result=std::make_shared<ui::FileOperationResultPacket>();result->request=request;
    try{
      if(!host_||host_->columnLayoutSession!=request.session||!host_->filePlan||!host_->filePlanPacket||!sameFilePlan(*host_->filePlanPacket,*value.plan)){throw Failure{{storage::ErrorCode::Conflict,"This file-operation plan was replaced; prepare it again"}};}
      if(host_->recheckTargets.contains(request.target.hash.toStdString())){throw Failure{{storage::ErrorCode::Busy,"Wait for the actual recheck to retire before changing its files"}};}
      if(request.operation==ui::FileOperation::ReviewReplacement){
        host_->requireI2pIdle(true);
        if(storage::hasPendingCategoryDeletion(host_->lease)){throw Failure{{storage::ErrorCode::Conflict,"Category recovery prevents file replacement review"}};}
        if(!host_->replacementReviewOnly||!host_->fileRecoveryRequired||host_->engine||host_->azureus){throw Failure{{storage::ErrorCode::Conflict,"Replacement review requires the read-only reopened profile"}};}
        host_->accepts(request.target);const auto approved=value.plan->approvalScopeDigest.toStdString();
        auto current=take(storage::prepareInterruptedReplacementReview(host_->lease,stop));
        if(current.preview().hash!=identity(request.target)){throw Failure{{storage::ErrorCode::Conflict,"Recovery target changed"}};}
        const auto confirmed=take(storage::confirmFileOperation(current,approved,value.deleteConfirmed,value.archiveConfirmed));host_->filePlan.reset();
        const auto applied=storage::applyFileOperation(host_->lease,std::move(current),confirmed,nullptr,stop);
        if(!applied){host_->fileRecoveryRequired=true;throw Failure{applied.error()};}
        host_->filePlanPacket.reset();host_->known.erase(identity(request.target).hex());result->completed=true;
        if(applied->retainedPreimage){result->retainedPreimage=QString::fromStdString(applied->retainedPreimage->string());}
        // Keep this session read-only even after repair. Closing/reopening uses
        // ordinary saved queue/pause/force intent; no hidden automatic readmission.
      }else{
      host_->requireI2pIdle();
      if(host_->fileRecoveryRequired||storage::hasPendingFileOperation(host_->lease)){throw Failure{{storage::ErrorCode::Conflict,"Interrupted file-operation files require explicit review"}};}
      host_->accepts(request.target);
      auto stored=storageRequest(request,value.plan->deleteTorrentFile,value.plan->recyclePayload);
      stored.trackerRemoval=trackerRemovalReceipt!=nullptr;
      const auto prepareCurrent=[&](bool beforeRetirement){
        if(revalidateTrackerRemoval){revalidateTrackerRemoval(beforeRetirement);}
        return take(requireMissingLowNoiseFile?host_->prepareObservedLowNoiseRemoval(stored.hash,stop)
            :storage::prepareFileOperation(host_->lease,stored,stop));
      };
      if(request.operation==ui::FileOperation::RemoveKeepData&&host_->route(stored.hash)!=Host::Route::Public){throw Failure{{storage::ErrorCode::Unsupported,"Keep Data removal requires the retained Public route"}};}
      const auto approved=value.plan->approvalScopeDigest.toStdString();
      take(storage::confirmFileOperation(*host_->filePlan,approved,value.deleteConfirmed,value.archiveConfirmed));
      // Revalidate user-visible scope before stopping anything. Ordinary rates,
      // counts and active-time updates do not change this approval digest.
      auto before=prepareCurrent(true);
      take(storage::confirmFileOperation(before,approved,value.deleteConfirmed,value.archiveConfirmed));
      host_->filePlan.reset();
      if(requireMissingLowNoiseFile&&!host_->libraryTargetDetached(stored.hash,true)){
        throw Failure{{storage::ErrorCode::Busy,"Low-noise removal is waiting for the torrent owner to detach"}};
      }
      std::optional<storage::CapturedRemovalTags> removalTags;std::optional<storage::Error> removalTagWarning;
      if((request.operation==ui::FileOperation::RemoveKeepData||trackerRemovalReceipt)&&host_->normalNetwork){
        // Original will-remove captures before stop destroys the taggable.
        // This returns with NO source gate held across any SDK/Qt stop wait.
        auto captured=host_->captureHistoryRemovalTags(before,stop);
        if(captured){removalTags.emplace(std::move(*captured));}else{removalTagWarning=std::move(captured.error());}
      }
      checkpoint(stop);
      bool readmit=false,paused=false,force=false,queued=false;std::uint64_t oldAdmission=0;
      bool receivedDuringAdmission = false;
      if(host_->engine){
        const auto rows=host_->engine->managedDownloads();
        const auto found=std::ranges::find(rows,stored.hash,&engine::ManagedDownloadStatus::hash);
        if(found!=rows.end()){
          if(found->failure){throw Failure{*found->failure};}
          readmit=found->retained;paused=found->manuallyPaused;force=found->forceStart;oldAdmission=found->admission;
          receivedDuringAdmission = found->retained && found->received > 0;
        }
      }
      const auto library=take(storage::readLibraryView(host_->lease));
      for(const auto& row:library.items){if(row.saved.hash&&*row.saved.hash==stored.hash){force=row.saved.forceStart;queued=row.saved.startup==core::StartupState::Queued;}}
      for(const auto& pause:library.pauses){if(pause.hash==stored.hash){paused=true;}}
      const bool removal=request.operation==ui::FileOperation::RemoveKeepData||request.operation==ui::FileOperation::RemoveDeleteData;
      auto* manualRevision=removal&&!requireMissingLowNoiseFile?&host_->manualRevisions[stored.hash.hex()]:nullptr;
      if(manualRevision&&*manualRevision==std::numeric_limits<std::uint64_t>::max()){
        throw Failure{{storage::ErrorCode::Conflict,"Manual action identity exhausted"}};
      }
      if(manualRevision&&!trackerRemovalReceipt){
        ++*manualRevision;
        host_->timedPauses.erase(stored.hash.hex());
        host_->schedulerPaused.erase(stored.hash.hex());if(host_->scheduler){take(host_->scheduler->revokeForManual(host_->lease,stored.hash));}
      }
      const bool deleting = (request.operation == ui::FileOperation::RemoveKeepData || trackerRemovalReceipt)
          && host_->normalNetwork && stored.hash.bytes().size() == 20
          && host_->tagManagerAtOpen && host_->tagManagerAtOpen->enabled();
      bool removed=false,deletingPublished=false;
      const auto endDeleting = qScopeGuard([&]() noexcept {
        if (!deletingPublished) { return; }
        host_->deletingTagSubject.clear();
        if (removed) { return; }
        try { host_->retiredDeletingTagSubjects.insert(request.target.hash); }
        catch (const std::bad_alloc&) { /* The optional retirement fact may be unavailable. */ }
      });
      const auto publishDeleting=[&](const storage::PreparedFileOperation* accepted){
        host_->retiredDeletingTagSubjects.erase(request.target.hash);
        host_->deletingTagSubject = request.target.hash;
        deletingPublished=true;
        std::optional<std::size_t> next;
        std::size_t offset=0;
        do{
          next.reset();
          if(host_->tickConstraintTags(stop,removalTags?&*removalTags:nullptr,accepted,offset,&next)){publishManualTags();}
          if(!next||*next<=offset){break;}
          offset=*next;
        }while(accepted);
      };
      if(deleting&&!requireMissingLowNoiseFile&&!trackerRemovalReceipt){publishDeleting(nullptr);}
      const bool relocate = request.operation == ui::FileOperation::Relocate && host_->normalNetwork;
      // Use the held original facts and actual current admission counters.
      const bool observed = relocate && stored.hash.bytes().size() == 20;
      const auto scheduled = before.preview().originalMoveScheduled;
      const bool moving = observed && (scheduled.value_or(false) || receivedDuringAdmission);
      const bool direct = observed && scheduled == false && !readmit;
      if (relocate) { host_->retiredMoveTagSubjects.erase(request.target.hash); }
      const auto endMoving = qScopeGuard([&]() noexcept {
        if (moving) { host_->movingTagSubject.clear(); }
        if (!moving && !direct) { return; }
        try { host_->retiredMoveTagSubjects.insert(request.target.hash); }
        catch (const std::bad_alloc&) { /* This optional retirement observation may be unavailable. */ }
      });
      if (moving) {
        host_->movingTagSubject = request.target.hash;
        // Dispatch the accepted operation before stopping/replacing its
        // retained provider. No filesystem gate is held across this turn.
        if (host_->tickConstraintTags(stop)) { publishManualTags(); }
      }
      if(host_->engine&&!requireMissingLowNoiseFile){
        if(revalidateTrackerRemoval){revalidateTrackerRemoval(true);}
        if(trackerRemovalReceipt&&trackerRemovalReceipt->hash!=stored.hash){
          throw Failure{{storage::ErrorCode::Conflict,"The tracker removal target changed"}};
        }
        if(trackerRemovalReceipt){
          const auto stopped=host_->engine->stopManagedForTrackerRemoval(*trackerRemovalReceipt);
          // The final check can collect other torrents' replies even if this
          // receipt was superseded. Transfer the batch before leaving the turn.
          stepUnauthorisedTrackerRemoval(host_->engine->takeTrackerAnnounces(),stop,/*queueOnly=*/true);
          take(stopped);
          // The stop request only starts retirement. The managed tag subject
          // remains retained until the owner processes flush and removal.
          if(manualRevision){++*manualRevision;host_->timedPauses.erase(stored.hash.hex());}
          if(deleting){publishDeleting(nullptr);}
        }else{
          take(host_->engine->stopManaged(stored.hash));
        }
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds{6};
        for(;;){
          checkpoint(stop);const auto rows=host_->engine->managedDownloads();const auto found=std::ranges::find(rows,stored.hash,&engine::ManagedDownloadStatus::hash);
          if(found==rows.end()){break;}if(found->failure){throw Failure{*found->failure};}
          if(!found->retained){
            // Consume the actual checkpoint-derived event while its original
            // retained owner/OFD still exists, before forget destroys it.
            publishDownloadHistoryCompletionNotice(host_->consumeHistoryCompletions(stop,true));
            take(host_->engine->forgetManaged(stored.hash,removal));break;
          }
          if(std::chrono::steady_clock::now()>=deadline){throw Failure{{storage::ErrorCode::Busy,"Torrent files are still retained; no file operation was performed"}};}
          const auto poll=[&]{
            if(!revalidateTrackerRemoval){return host_->engine->poll();}
            host_->engine->observeTrackerAnnounces(true);
            const auto finish=qScopeGuard([&]{host_->engine->observeTrackerAnnounces(false);});
            auto result=host_->engine->poll();
            if(result){stepUnauthorisedTrackerRemoval(host_->engine->takeTrackerAnnounces(),stop,/*queueOnly=*/true);}
            else{host_->clearTrackerRemovalReceipts();}
            return result;
          }();
          if(!poll){throw Failure{{storage::ErrorCode::Io,"Cannot certify torrent retirement"}};}
          publishDownloadHistoryCompletionNotice(host_->consumeHistoryCompletions(stop));
          std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
      }
      // Retirement checkpoints legitimately update saved counters/time. Bind a
      // fresh execution CAS only if the exact approved path/inode scope survives.
      bool retiredTags = false;
      auto applied=[&]{
        // Retirement/SDK/Qt work is complete. Hold one cooperative FS-only turn
        // from final route/preimage validation through exact journal publication.
        auto access=take(host_->lease.sourceAccess(true));
        if(request.operation==ui::FileOperation::RemoveKeepData&&host_->route(stored.hash)!=Host::Route::Public){throw Failure{{storage::ErrorCode::Conflict,"Saved route changed while retiring the Public torrent"}};}
        if(requireMissingLowNoiseFile&&!host_->libraryTargetDetached(stored.hash,true)){
          throw Failure{{storage::ErrorCode::Busy,"Low-noise removal is waiting for the torrent owner to detach"}};
        }
        auto current=prepareCurrent(false);auto confirmed=take(storage::confirmFileOperation(current,approved,value.deleteConfirmed,value.archiveConfirmed));
        if(deleting&&requireMissingLowNoiseFile){
          take(current.onMissingLowNoiseRemovalAccepted([&](const auto& accepted){
            access.outside([&]{publishDeleting(&accepted);});
          }));
        }
        const auto removedRpcId = removal && host_->localRpc ?
            host_->localRpc->captureRemovedTorrentId(stored.hash, stop) : std::nullopt;
        storage::RemovalHistoryOutcome history;
        auto committed=storage::applyFileOperation(host_->lease,std::move(current),confirmed,nullptr,stop,&history,removalTags?&*removalTags:nullptr);
        if (committed && removedRpcId) { host_->localRpc->noteRemovedTorrent(*removedRpcId); }
        if(committed&&removalTagWarning&&!history.tagWarning){history.tagWarning=std::move(removalTagWarning);}
        // Issuance proves the exact fresh removal and its cache/inventory
        // postimages. Consume history while its captured tag source is current.
        const bool retireTags = committed && history.receipt && host_->normalNetwork
            && host_->tagManagerAtOpen && host_->tagManagerAtOpen->enabled() && host_->manualTagStore;
        std::optional<core::TorrentHash> retiredIdentity;
        if (retireTags) {
          try {
            const auto binding = host_->manualTagStore->removedMembershipIdentity(
                host_->lease,*history.receipt,committed->hash);
            if (binding) { retiredIdentity = *binding; }
          } catch (const std::bad_alloc&) { /* Auxiliary tag cleanup needs review. */ }
        }
        if(committed&&!requireMissingLowNoiseFile){
          const auto warning=host_->consumeHistoryRemoval(std::move(history),stop);
          if(!warning.isEmpty()){result->failure=warning;}
        }else if(committed&&(history.warning||history.tagWarning)){
          // Original history never monitors low-noise torrents. The same
          // removal receipt still authorizes clearing their tag memberships.
          const auto& warning=history.warning?*history.warning:*history.tagWarning;
          result->failure=tr("Torrent removed. Cleanup needs attention. %1").arg(text(warning.message));
        }
        if (retireTags) {
          const auto warn = [&]() noexcept {
            try {
              if (result->failure.isEmpty()) {
                result->failure = tr("Torrent removed. Its saved tag membership could not be cleared.");
              }
            } catch (const std::bad_alloc&) { /* The removal is already durable. */ }
          };
          try {
            if (!retiredIdentity || host_->manualTagRevision == std::numeric_limits<quint64>::max()) {
              warn();
            } else {
              auto holder = std::make_shared<storage::ManualTagSnapshot>();
              auto retired = host_->manualTagStore->retireRemovedSubject(
                  host_->lease,committed->hash,*retiredIdentity,{});
              if (!retired) { warn(); }
              else if (retired->changed) {
                ++host_->manualTagRevision;
                host_->acceptManualTagSnapshot(std::move(retired->snapshot),holder);
                retiredTags = true;
              }
            }
          } catch (const std::bad_alloc&) { warn(); }
        }
        return committed;
      }();
      if(!applied){host_->fileRecoveryRequired=storage::hasPendingFileOperation(host_->lease);throw Failure{applied.error()};}
      if (removal) {
        if (host_->engine) { host_->engine->discardTrackerHistory(stored.hash); }
        removed = true;
        if (host_->incompleteRpcImport(stored.hash)) {
          const auto cleared = host_->setRpcImportHold(stored.hash, false);
          if (!cleared) {
            if (!result->failure.isEmpty()) { result->failure += QStringLiteral("\n"); }
            result->failure += tr("Torrent removed. Cleanup needs attention. %1").arg(text(cleared.error().message));
          }
        }
        host_->retiredMoveTagSubjects.erase(request.target.hash);
        host_->retiredDeletingTagSubjects.erase(request.target.hash);
        host_->missingLowNoiseCandidates.erase(stored.hash.hex());
        host_->missingLowNoiseRetry.erase(stored.hash.hex());
      }
      if(requireMissingLowNoiseFile||trackerRemovalReceipt){
        const auto noteCleanupFailure=[&](const storage::Error& error){
          if(!result->failure.isEmpty()){result->failure+=QStringLiteral("\n");}
          result->failure+=tr("Torrent removed. Cleanup needs attention. %1").arg(text(error.message));
        };
        host_->schedulerPaused.erase(stored.hash.hex());
        if(host_->scheduler){
          const auto cleared=host_->scheduler->revokeForManual(host_->lease,stored.hash);
          if(!cleared){noteCleanupFailure(cleared.error());}
        }
        if(requireMissingLowNoiseFile&&host_->engine){
          const auto released=host_->engine->forgetManaged(stored.hash,true);
          if(!released){noteCleanupFailure(released.error());}
        }
      }
      if (retiredTags) { publishManualTags(); }
      host_->filePlanPacket.reset();host_->known.erase(stored.hash.hex());host_->admissionFailures.erase(stored.hash.hex());host_->lastManagedPhases.erase(stored.hash.hex());host_->schedulerMemberships.erase(stored.hash.hex());
      if(readmit&&!removal&&host_->engine){
        auto restarted=host_->engine->startManaged(host_->lease,{stored.hash,host_->peerPort,force,queued,paused});
        if(!restarted){host_->admissionFailures.insert_or_assign(stored.hash.hex(),restarted.error());result->failure=tr("Files updated; torrent could not restart: %1").arg(text(restarted.error().message));}
        else if(paused&&oldAdmission&&host_->scheduler){
          const auto rows=host_->engine->managedDownloads();const auto found=std::ranges::find(rows,stored.hash,&engine::ManagedDownloadStatus::hash);
          if(found==rows.end()||!found->retained||!found->manuallyPaused){result->failure=tr("Files updated; scheduler pause could not be rebound to the new torrent admission");}
          else{
            auto rebound=host_->scheduler->rebindOwnedPause(host_->lease,stored.hash,oldAdmission,found->admission,host_->manualRevisions[stored.hash.hex()]);
            if(!rebound){result->failure=tr("Files updated; torrent remains paused: %1").arg(text(rebound.error().message));}
          }
        }
      }
      if(applied->retainedPreimage){result->retainedPreimage=QString::fromStdString(applied->retainedPreimage->string());}
      result->completed=true;
      }
    }catch(const Failure& e){result->failure=text(e.error.message);result->cancelled=e.error.code==storage::ErrorCode::Cancelled;}
    catch(const std::exception& e){result->failure=QString::fromUtf8(e.what());}
    return result;
}

bool SessionBridge::executeFileOperation(ui::FileOperationSubmission value) {
  if(profileClosed_||!value.plan||value.plan->request.session!=publishedColumnLayoutSession_||!value.plan->failure.isEmpty()){return false;}
  const auto request=value.plan->request;
  const bool accepted=dispatch([this,value=std::move(value)](std::stop_token stop){
    const auto result = applyPreparedFileOperation(value, stop);
    const auto& request = result->request;
    QMetaObject::invokeMethod(this,[this,result]{
      if(result->request.session!=publishedColumnLayoutSession_){return;}guiFileOperation_.reset();emit fileOperationFinished(result);
    },Qt::QueuedConnection);
    ready(host_?host_->query({}):ui::Presentation{},request.operation==ui::FileOperation::ReviewReplacement&&result->completed?tr("Replacement recovered. Close and reopen the profile to resume normal work. Prior destination retained at %1").arg(result->retainedPreimage):result->failure.isEmpty()?(result->completed?(result->retainedPreimage.isEmpty()?tr("File operation completed"):tr("File replaced; prior destination retained at %1").arg(result->retainedPreimage)):tr("File operation cancelled")):result->failure);
  });
  if(accepted){guiFileOperation_=request;}return accepted;
}
std::expected<void, storage::Error> SessionBridge::removeLocalRpcDownload(ui::DownloadTargets targets) {
  using Code = storage::ErrorCode;
  if (targets.size() != 1) {
    return std::unexpected(storage::Error{Code::Unsupported, "Select one torrent for Keep Data removal"});
  }
  return removeKeepData(targets.front(),{});
}
std::expected<void, storage::Error> SessionBridge::removeKeepData(
    const ui::Target& target,std::stop_token stop,bool requireMissingLowNoiseFile) {
  using Code = storage::ErrorCode;
  if (!host_ || !host_->engine || !host_->engine->managedAvailable() || !host_->lastSnapshot ||
      host_->filePlan || host_->fileRecoveryRequired || host_->recoveryDrainStarted) {
    return std::unexpected(storage::Error{Code::Conflict, "A current profile without a prepared file operation is required"});
  }
  try {
    host_->accepts(target);
    host_->requireI2pIdle();
    const auto hash = identity(target);
    const auto hashKey=hash.hex();
    if(requireMissingLowNoiseFile&&!host_->libraryTargetDetached(hash,true)){
      return std::unexpected(storage::Error{Code::Busy,"Low-noise removal is waiting for the torrent owner to detach"});
    }
    if (host_->route(hash) != Host::Route::Public || host_->pendingTargets.contains(hashKey)) {
      return std::unexpected(storage::Error{Code::Unsupported, "Select a current ordinary Public torrent"});
    }
    if (storage::hasPendingFileOperation(host_->lease) || storage::hasPendingCategoryDeletion(host_->lease) ||
        storage::hasPendingOriginalCompaction(host_->lease) || storage::hasPendingTorrentIntake(host_->lease)) {
      return std::unexpected(storage::Error{Code::Conflict, "Resolve pending profile work before removing a torrent"});
    }
    take(storage::requireNoPendingSubscriptionAcquisition(host_->lease));
    const ui::FileOperationRequest request{host_->columnLayoutSession, 0, target.generation, target,
        ui::FileOperation::RemoveKeepData, {}, false};
    auto prepared=take(requireMissingLowNoiseFile?host_->prepareObservedLowNoiseRemoval(hash,stop)
        :storage::prepareFileOperation(host_->lease,storageRequest(request),stop));
    const auto plan = filePlanPacket(request, prepared.preview());
    const auto clear = qScopeGuard([this] {
      host_->filePlan.reset();
      host_->filePlanPacket.reset();
    });
    host_->filePlan.emplace(std::move(prepared));
    host_->filePlanPacket = plan;
    const auto result = applyPreparedFileOperation({plan, false, false},stop,requireMissingLowNoiseFile);
    if(requireMissingLowNoiseFile){
      // The original plugin drops the enrollment when it attempts removal.
      host_->missingLowNoiseCandidates.erase(hashKey);
      host_->missingLowNoiseRetry.erase(hashKey);
    }
    const auto session = host_->columnLayoutSession;
    if(result->completed||host_->fileRecoveryRequired){
      auto message=result->failure;
      if(message.isEmpty()&&requireMissingLowNoiseFile){message=tr("A low-noise torrent with missing data was removed.");}
      if(!message.isEmpty()){QMetaObject::invokeMethod(this,[this,session,message=std::move(message)]{
        if(!profileClosed_&&session==publishedColumnLayoutSession_){emit messageReady(message);}
      },Qt::QueuedConnection);
      }
    }
    QMetaObject::invokeMethod(this, [this, session, snapshot = host_->query({})] {
      if (!profileClosed_ && session == publishedColumnLayoutSession_) { emit snapshotReady(snapshot); }
    }, Qt::QueuedConnection);
    if (!result->completed) {
      return std::unexpected(storage::Error{result->cancelled?Code::Cancelled:Code::Io,result->failure.toStdString()});
    }
    return {};
  } catch (const Failure& error) {
    return std::unexpected(error.error);
  }
}

void SessionBridge::stepMissingLowNoiseRemoval(std::stop_token stop) {
  const auto now=std::chrono::steady_clock::now();
  if(!host_->loadMissingLowNoiseRule||now<host_->missingLowNoiseRuleDue
      ||host_->filePlan||host_->fileRecoveryRequired||host_->i2pOptions){return;}
  if(!host_->missingLowNoiseCensusTaken){
    const auto session=host_->columnLayoutSession;
    QMetaObject::invokeMethod(this,[this,session,snapshot=host_->query(stop)]{
      if(!profileClosed_&&session==publishedColumnLayoutSession_){emit snapshotReady(snapshot);}
    },Qt::QueuedConnection);
  }
  const auto& candidates=host_->missingLowNoiseCandidates;
  auto position=candidates.upper_bound(host_->missingLowNoiseCursor);
  for(std::size_t left=candidates.size();left>0;--left){
    if(position==candidates.end()){position=candidates.begin();}
    const auto& candidate=(position++)->first;
    const auto retry=host_->missingLowNoiseRetry.find(candidate);
    if(retry!=host_->missingLowNoiseRetry.end()&&now<retry->second){continue;}
    const auto hash=candidate; // The removal can refresh and replace the candidate set.
    host_->missingLowNoiseCursor=hash;
    const ui::Target target{text(hash),host_->revision};
    const auto removed=removeKeepData(target,stop,true);
    if(removed||!host_->missingLowNoiseCandidates.contains(hash)){return;}
    const auto code=removed.error().code;
    if(code==storage::ErrorCode::Unsupported||code==storage::ErrorCode::UnsafePath||code==storage::ErrorCode::InvalidFormat){
      host_->missingLowNoiseCandidates.erase(hash);
      host_->missingLowNoiseRetry.erase(hash);
    }else if(code!=storage::ErrorCode::Cancelled){
      host_->missingLowNoiseRetry.insert_or_assign(hash,now+std::chrono::seconds{5});
    }
    return;
  }
}

void SessionBridge::stepUnauthorisedTrackerRemoval(engine::TrackerAnnounceObservations observations,
    std::stop_token stop,bool queueOnly) {
  auto& owner=*host_;
  if(observations.incomplete||observations.earlierOutcomesUnobserved){owner.clearTrackerRemovalReceipts();}
  if(observations.incomplete){observations.results.clear();}
  const bool enrolling=!owner.trackerRemovalEnrolled&&std::chrono::steady_clock::now()>=owner.missingLowNoiseRuleDue;
  if(observations.results.empty()&&owner.pendingTrackerRemovals.empty()&&!enrolling){return;}
  auto discard=qScopeGuard([&]{owner.clearTrackerRemovalReceipts();});
  if((!queueOnly&&owner.filePlan)||owner.fileRecoveryRequired||owner.recoveryDrainStarted
      ||storage::hasPendingFileOperation(owner.lease)||storage::hasPendingCategoryDeletion(owner.lease)
      ||storage::hasPendingOriginalCompaction(owner.lease)||storage::hasPendingTorrentIntake(owner.lease)
      ||!storage::requireNoPendingSubscriptionAcquisition(owner.lease)){
    return;
  }
  const auto settings=storage::ConfigFile::load(owner.lease,"biglybt.config");
  const auto* enabled=settings&&settings->recoverySource()==storage::RecoverySource::Primary
      ?settings->document().find(core::applicationSetting(core::SettingId::RemoveUnauthorised)->key):nullptr;
  if(!enabled||enabled->type!=core::Node::Type::Integer||enabled->integer!=1
      ||!storage::missingLowNoiseRemovalModeAtOpen(owner.lease,stop).value_or(false)){
    if(enrolling){owner.trackerRemovalEnrolled=true;}
    return;
  }
  const auto admissions=owner.engine->managedDownloads();
  auto inventory=storage::readLibraryView(owner.lease);
  if(!inventory){return;}
  const auto selected=[&](const engine::TrackerAnnounceObservation& receipt,const std::string& key)
      ->const engine::ManagedDownloadStatus* {
    if(!owner.currentHashes.contains(key)||owner.pendingTargets.contains(key)||owner.recheckTargets.contains(key)){return nullptr;}
    const auto found=std::ranges::find(admissions,receipt.hash,&engine::ManagedDownloadStatus::hash);
    if(found==admissions.end()||found->admission!=receipt.admission||!found->retained||found->failure
        ||found->phase==engine::ManagedPhase::Stopping||found->phase==engine::ManagedPhase::Stopped
        ||!owner.engine->trackerRemovalObservationCurrent(receipt)
        ||owner.route(receipt.hash,/*requireExactPublic=*/true)!=Host::Route::Public){return nullptr;}
    const auto row=std::ranges::find_if(inventory->items,[&](const auto& item){return item.saved.hash&&*item.saved.hash==receipt.hash;});
    return row!=inventory->items.end()&&row->saved.persistent?&*found:nullptr;
  };
  using Action=core::UnauthorisedRemoval;
  const auto actionFor=[](const core::Document& config,const std::string& trackerMessage,bool complete){
    auto locale=QLocale::system();
    if(const auto* name=config.find("locale");name&&name->type==core::Node::Type::Bytes){
      locale=QLocale(text(std::string(name->bytes)));
    }
    const auto reason=locale.toLower(text(trackerMessage)).toUtf8();
    return core::nativeTrackerRemoval(config,complete,reason.toStdString());
  };
  const auto currentAction=[&](const std::string& message,bool complete){return actionFor(settings->document(),message,complete);};
  constexpr std::size_t MaximumPendingTrackerRemovals=4096;
  const auto enqueue=[&](std::string key,Host::TrackerRemoval pending,bool atEnrollment){
    auto& receipt=pending.receipt;
    if(owner.pendingTrackerRemovals.size()>=MaximumPendingTrackerRemovals){return;}
    const auto* found=selected(receipt,key);
    if(!found){return;}
    receipt.completed=(atEnrollment||receipt.completed)&&found->checked&&found->selectedComplete;
    if(pending.requireComplete&&!receipt.completed){return;}
    if(currentAction(receipt.trackerMessage,receipt.completed)==pending.action){
      owner.pendingTrackerRemovals.insert_or_assign(std::move(key),std::move(pending));
    }
  };
  for(auto& receipt:observations.results){
    checkpoint(stop);
    auto key=receipt.hash.hex();
    // A later preference change must never upgrade an earlier refusal to deletion.
    const auto action=currentAction(receipt.trackerMessage,!owner.trackerRemovalEnrolled||receipt.completed);
    const bool requireComplete=currentAction(receipt.trackerMessage,false)==Action::Keep;
    if(owner.trackerRemovalEnrolled){
      owner.pendingTrackerRemovals.erase(key);
      if(action!=Action::Keep){enqueue(std::move(key),{std::move(receipt),action,requireComplete},false);}
    }else{
      owner.startupTrackerRefusals.erase(key);
      if(owner.startupTrackerRefusals.size()<MaximumPendingTrackerRemovals
          &&action!=Action::Keep&&selected(receipt,key)){
        owner.startupTrackerRefusals.emplace(std::move(key),Host::TrackerRemoval{std::move(receipt),action,requireComplete});
      }
    }
  }
  if(enrolling){
    owner.trackerRemovalEnrolled=true;
    for(auto& [key,pending]:owner.startupTrackerRefusals){enqueue(key,std::move(pending),true);}
    owner.startupTrackerRefusals.clear();
  }
  discard.dismiss();
  if(queueOnly){return;}
  while(!owner.pendingTrackerRemovals.empty()){
    checkpoint(stop);
    auto next=owner.pendingTrackerRemovals.extract(owner.pendingTrackerRemovals.begin());
    const auto& key=next.key();
    const auto& [receipt,action,requireComplete]=next.mapped();
    const auto* found=selected(receipt,key);
    if(!found){continue;}
    const bool complete=receipt.completed&&found->checked&&found->selectedComplete;
    if((requireComplete&&!complete)||currentAction(receipt.trackerMessage,complete)!=action){continue;}
    const bool deleteData=action==Action::DeleteData||action==Action::RecycleData;
    const bool recycle=action==Action::RecycleData;
    QString notice;
    bool removed=false;
    try{
      const ui::FileOperationRequest request{owner.columnLayoutSession,0,owner.revision,{text(key),owner.revision},
          deleteData?ui::FileOperation::RemoveDeleteData:ui::FileOperation::RemoveKeepData,{},false,-1,recycle};
      auto stored=storageRequest(request,false,recycle);
      stored.trackerRemoval=true;
      auto prepared=take(storage::prepareFileOperation(owner.lease,stored,stop));
      const auto plan=filePlanPacket(request,prepared.preview());
      const auto clear=qScopeGuard([&]{owner.filePlan.reset();owner.filePlanPacket.reset();});
      owner.filePlan.emplace(std::move(prepared));owner.filePlanPacket=plan;
      const auto revalidate=[&](bool beforeRetirement){
        const auto current=storage::ConfigFile::load(owner.lease,"biglybt.config");
        if(!current||current->recoverySource()!=storage::RecoverySource::Primary
            ||!storage::missingLowNoiseRemovalModeAtOpen(owner.lease,stop).value_or(false)
            ||actionFor(current->document(),receipt.trackerMessage,complete)!=action
            ||(beforeRetirement&&!owner.engine->trackerRemovalObservationCurrent(receipt))
            ||owner.route(receipt.hash,/*requireExactPublic=*/true)!=Host::Route::Public){
          throw Failure{{storage::ErrorCode::Conflict,"Tracker removal settings or saved route changed"}};
        }
      };
      const auto result=applyPreparedFileOperation({plan,deleteData,false},stop,false,revalidate,&receipt);
      notice=result->failure;
      removed=result->completed;
      if(removed&&notice.isEmpty()){
        if(recycle){notice=tr("Tracker refusal. The torrent was removed and its files were moved to the trash.");}
        else if(deleteData){notice=tr("Tracker refusal. The torrent and its files were deleted.");}
        else{notice=tr("The tracker reported that a torrent was unauthorised. The torrent was removed.");}
      }
    }catch(const Failure& error){notice=tr("Automatic tracker removal could not finish. %1").arg(text(error.error.message));}
    const auto session=owner.columnLayoutSession;
    if(!notice.isEmpty()){
      QMetaObject::invokeMethod(this,[this,session,notice=std::move(notice)]{
        if(!profileClosed_&&session==publishedColumnLayoutSession_){emit messageReady(notice);}
      },Qt::QueuedConnection);
    }
    if(removed||owner.fileRecoveryRequired){
      QMetaObject::invokeMethod(this,[this,session,snapshot=owner.query({})]{
        if(!profileClosed_&&session==publishedColumnLayoutSession_){emit snapshotReady(snapshot);}
      },Qt::QueuedConnection);
    }
    return;
  }
}

void SessionBridge::cancelFileOperation(ui::FileOperationRequest request) {
  if(guiFileOperation_&&*guiFileOperation_==request&&busy_){cancel();}
}
bool SessionBridge::createTorrent(ui::TorrentCreationRequest request) {
  if(profileClosed_||!request.session||!request.request||!request.revision||request.session!=publishedColumnLayoutSession_){return false;}
  const bool accepted=dispatch([this,request](std::stop_token stop){
    auto result=std::make_shared<ui::TorrentCreationResultPacket>();result->session=request.session;result->request=request.request;result->revision=request.revision;
    try{
      if(!host_||host_->columnLayoutSession!=request.session){throw Failure{{storage::ErrorCode::Conflict,"This creation session is closed"}};}
      if(host_->fileRecoveryRequired){throw Failure{{storage::ErrorCode::Conflict,"Recover the interrupted file operation before creating or importing a torrent"}};}
      engine::CreateOptions options;options.source=request.options.source.toUtf8().toStdString();options.output=request.options.output.toUtf8().toStdString();
      std::error_code sourceError;const auto sourceStatus=std::filesystem::symlink_status(options.source,sourceError);
      options.layoutDescriptor=request.options.sourceKind==ui::TorrentCreationSource::LayoutDescriptor;
      if(options.layoutDescriptor){options.filenameConversions=take(storage::readOriginalFilenameConversions(host_->lease));}
      const bool sourceKindMatches=(request.options.sourceKind==ui::TorrentCreationSource::File||options.layoutDescriptor)?std::filesystem::is_regular_file(sourceStatus):request.options.sourceKind==ui::TorrentCreationSource::Directory&&std::filesystem::is_directory(sourceStatus);
      if(sourceError||!sourceKindMatches){throw Failure{{storage::ErrorCode::InvalidFormat,"Selected source type does not match the file or directory"}};}
      if(request.options.pieceSize>std::numeric_limits<std::uint32_t>::max()){throw Failure{{storage::ErrorCode::InvalidFormat,"Invalid piece size"}};}
      switch(request.options.format){
        case ui::TorrentCreationFormat::V1: options.format=engine::CreateFormat::V1;break;
        case ui::TorrentCreationFormat::V2: options.format=engine::CreateFormat::V2;break;
        case ui::TorrentCreationFormat::Hybrid: options.format=engine::CreateFormat::Hybrid;break;
        default: throw Failure{{storage::ErrorCode::InvalidFormat,"Unknown creation format"}};
      }
      options.pieceSize=static_cast<std::uint32_t>(request.options.pieceSize);options.privateTorrent=request.options.privateTorrent;options.comment=request.options.comment.toUtf8().toStdString();
      for(const auto& tier:request.options.trackerTiers){std::vector<std::string> urls;for(const auto& url:tier){urls.push_back(url.toUtf8().toStdString());}options.trackerTiers.push_back(std::move(urls));}
      options.sourceTag=request.options.sourceTag.toUtf8().toStdString();
      for(const auto& url:request.options.urlSeeds) options.urlSeeds.push_back(url.toUtf8().toStdString());
      for(const auto& url:request.options.httpSeeds) options.httpSeeds.push_back(url.toUtf8().toStdString());
      options.dhtBackup=request.options.dhtBackup;options.extraHashes=request.options.extraHashes;
      std::uint64_t sequence=0;std::optional<std::pair<std::uint64_t,std::uint64_t>> last;
      auto created=engine::createTorrent(options,[this,&request,&sequence,&last](const engine::CreateProgress& p){
        const auto progress=std::pair{p.completedBytes,p.totalBytes};if(last&&*last==progress){return;}last=progress;
        auto packet=std::make_shared<const ui::TorrentCreationProgressPacket>(ui::TorrentCreationProgressPacket{request.session,request.request,request.revision,++sequence,p.completedBytes,p.totalBytes});
        creationProgress(std::move(packet));
      },stop);
      if(!created){result->cancelled=created.error().code==engine::CreateErrorCode::Cancelled;result->failure=text(created.error().message);}
      else{
        result->outputPublished=true;result->output=QString::fromStdString(created->output.string());result->hash=text(created->selectedHash.hex());
        if(created->publication!=engine::CreatePublication::Durable){result->failure=tr("Torrent file was published, but directory synchronization failed; verify the saved file before continuing");}
        else{
          result->completed=true;
          if(request.options.importAfterCreation){
            static_cast<void>(take(storage::recoverTorrentIntake(host_->lease)));
            const auto imported=storage::importTorrent(host_->lease,created->output,options.source.parent_path(),true);
            if(!imported){result->failure=tr("Torrent created; adding it to the library failed: %1").arg(text(imported.error().message));}
          }
        }
      }
    }catch(const Failure& e){result->failure=text(e.error.message);result->cancelled=e.error.code==storage::ErrorCode::Cancelled;}
    catch(const std::exception& e){result->failure=QString::fromUtf8(e.what());}
    QMetaObject::invokeMethod(this,[this,result]{if(result->session!=publishedColumnLayoutSession_){return;}guiCreation_.reset();emit torrentCreated(result);},Qt::QueuedConnection);
    ready(host_?host_->query({}):ui::Presentation{},result->failure.isEmpty()?(result->completed?tr("Torrent created"):tr("Torrent creation cancelled")):result->failure);
  });
  if(accepted){guiCreation_=request;}return accepted;
}
void SessionBridge::cancelTorrentCreation(ui::TorrentCreationRequest request) {
  if(guiCreation_&&guiCreation_->session==request.session&&guiCreation_->request==request.request&&guiCreation_->revision==request.revision&&busy_){cancel();}
}

void SessionBridge::creationProgress(ui::TorrentCreationProgressPresentation packet) {
  {
    const std::lock_guard lock(progressMutex_);latestCreationProgress_=std::move(packet);
    if(creationProgressQueued_){return;}creationProgressQueued_=true;
  }
  QMetaObject::invokeMethod(this,[this]{
    ui::TorrentCreationProgressPresentation packet;
    {const std::lock_guard lock(progressMutex_);packet.swap(latestCreationProgress_);creationProgressQueued_=false;}
    if(packet&&guiCreation_&&guiCreation_->session==packet->session&&guiCreation_->request==packet->request&&guiCreation_->revision==packet->revision){emit torrentCreationProgress(packet);}
  },Qt::QueuedConnection);
}
