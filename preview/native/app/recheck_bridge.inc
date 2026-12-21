namespace {
bool sameRecheckIntent(const core::SavedDownload& a,const core::SavedDownload& b){return a.hash==b.hash&&a.torrentFile==b.torrentFile&&a.saveDirectory==b.saveDirectory&&a.saveFile==b.saveFile&&a.legacySavePath==b.legacySavePath&&a.persistent==b.persistent&&a.originalState==b.originalState&&a.startup==b.startup&&a.forceStart==b.forceStart;}
bool sameRecheckPause(const std::optional<core::SavedPause>& a,const std::optional<core::SavedPause>& b){return a.has_value()==b.has_value()&&(!a||(a->hash==b->hash&&a->forceStart==b->forceStart&&a->owner==b->owner));}
}
void SessionBridge::stopRecheckReceiver()noexcept{if(guiRecheck_&&guiRecheck_->receiver){guiRecheck_->receiver->request_stop();}}
void SessionBridge::cancelRecheck(ui::RecheckKey key){if(guiRecheck_&&guiRecheck_->key==key){stopRecheckReceiver();}}
void SessionBridge::deliverRecheck(ui::RecheckPresentation packet){if(!packet||profileClosed_||packet->key.session!=publishedColumnLayoutSession_||!guiRecheck_||guiRecheck_->key!=packet->key||packet->sequence<=guiRecheckSequence_){return;}guiRecheckSequence_=packet->sequence;if(packet->terminal){guiRecheck_.reset();}emit recheckReady(std::move(packet));}
void SessionBridge::postRecheck(ui::RecheckPresentation packet){QMetaObject::invokeMethod(this,[this,packet=std::move(packet)]{deliverRecheck(packet);},Qt::QueuedConnection);}
bool SessionBridge::forceRecheck(ui::RecheckRequest request){
 if(profileClosed_||closingSession_||busy_||guiRecheck_||!request.key.session||!request.key.request||request.key.session!=publishedColumnLayoutSession_||request.targets.empty()||request.targets.size()>ui::LibraryModel::MaximumRows||!request.receiver||request.receiver->stop_requested()){return false;}guiRecheck_=request;guiRecheckSequence_=0;QPointer<SessionBridge> alive(this);
 const auto accepted=dispatch([this,request](std::stop_token stop){try{
  beginRecheck(request,stop);pollRecheck();if(host_){ready(host_->query({}),tr("Force Recheck accepted. Existing stopped/paused intent is preserved."));}
 }catch(const Failure& error){auto packet=std::make_shared<ui::RecheckPacket>();packet->key=request.key;packet->sequence=1;if(host_&&host_->recheckWork&&host_->recheckWork->request.key==request.key){host_->recheckWork->cancelled=true;request.receiver->request_stop();packet->sequence=++host_->recheckWork->sequence;}packet->terminal=true;packet->stage=error.error.code==storage::ErrorCode::Cancelled?ui::RecheckStage::Cancelled:ui::RecheckStage::Failed;packet->message=text(error.error.message);postRecheck(packet);failed(packet->message);}catch(...){auto packet=std::make_shared<ui::RecheckPacket>();packet->key=request.key;packet->sequence=1;if(host_&&host_->recheckWork&&host_->recheckWork->request.key==request.key){host_->recheckWork->cancelled=true;request.receiver->request_stop();packet->sequence=++host_->recheckWork->sequence;}packet->terminal=true;packet->stage=ui::RecheckStage::Failed;packet->message=tr("Recheck could not be accepted; no restart was requested.");postRecheck(packet);failed(packet->message);}
 },false);if(alive&&!accepted){guiRecheck_.reset();}return accepted;
}
void SessionBridge::beginRecheck(const ui::RecheckRequest& request,std::stop_token stop){
  checkpoint(stop);if(!host_||host_->recheckWork||!host_->normalNetwork||host_->coexistence()||host_->privateOnly()||!host_->engine||!host_->engine->managedAvailable()||host_->columnLayoutSession!=request.key.session||!host_->lastSnapshot||request.key.revision!=host_->revision){throw Failure{{storage::ErrorCode::Conflict,"Refresh the actual normal Public library before rechecking"}};}
  take(storage::requireNoPendingSubscriptionAcquisition(host_->lease));if(host_->fileRecoveryRequired||host_->recoveryDrainStarted||storage::hasPendingFileOperation(host_->lease)||storage::hasPendingCategoryDeletion(host_->lease)||storage::hasPendingTorrentIntake(host_->lease)||storage::hasPendingOriginalCompaction(host_->lease)){throw Failure{{storage::ErrorCode::Conflict,"Resolve actual profile recovery before rechecking"}};}
  auto source=take(storage::readLibraryView(host_->lease));std::map<std::string,const storage::LibraryItem*> saved;std::set<std::string> ambiguousSaved;std::map<std::string,core::SavedPause> pauses;std::set<std::string> ambiguousPauses;std::map<QString,const ui::LibraryItem*> displayed;std::map<std::string,engine::ManagedDownloadStatus> active;
  for(const auto& row:source.items){if(row.saved.hash&&!saved.emplace(row.saved.hash->hex(),&row).second){ambiguousSaved.insert(row.saved.hash->hex());}}
  for(const auto& row:source.pauses){if(!pauses.emplace(row.hash.hex(),row).second){ambiguousPauses.insert(row.hash.hex());}}
  for(const auto& row:host_->lastSnapshot->items){displayed.emplace(row.hash,&row);}for(auto& row:host_->engine->managedDownloads()){active.emplace(row.hash.hex(),std::move(row));}
  auto job=std::make_unique<Host::RecheckWork>();job->request=request;std::set<std::string> unique;
  for(const auto& target:request.targets){checkpoint(stop);if(request.receiver->stop_requested()){throw Failure{{storage::ErrorCode::Cancelled,"Recheck cancelled before acceptance"}};}host_->accepts(target);const auto hash=identity(target);const auto key=hash.hex();const auto row=saved.find(key);const auto view=displayed.find(target.hash);if(!unique.insert(key).second||ambiguousSaved.contains(key)||ambiguousPauses.contains(key)||row==saved.end()||view==displayed.end()||!view->second->canRecheck||hash.bytes().size()!=20||host_->route(hash)!=Host::Route::Public||host_->pendingIntents.contains(key)||host_->pendingTargets.contains(key)||host_->privateImports.contains(key)||host_->allocationPending.contains(key)||host_->verifiedSeedPending.contains(key)){throw Failure{{storage::ErrorCode::Unsupported,"Selected torrent is stale, controlled, or outside supported ordinary Public recheck"}};}
   const auto live=active.find(key);if(live!=active.end()&&(live->second.verificationHeld||live->second.recheck||live->second.allocationMode!=core::TorrentAllocationMode::None||live->second.phase==engine::ManagedPhase::Checking||live->second.phase==engine::ManagedPhase::Stopping)){throw Failure{{storage::ErrorCode::Busy,"Another actual controller owns the selected torrent"}};}
   const auto pause=pauses.find(key);std::optional<core::SavedPause> paused;if(pause!=pauses.end()){paused=pause->second;}const bool continueAfter=!paused&&(live!=active.end()?live->second.retained||live->second.failure.has_value():host_->admissionFailures.contains(key)||row->second->saved.originalState==100);
   job->targets.push_back({target,hash,row->second->saved,paused,continueAfter});
  }
  for(const auto& target:job->targets){host_->startupWithdrawn.insert(target.hash.hex());host_->recheckTargets.insert(target.hash.hex());}
  host_->recheckWork=std::move(job);
}

std::expected<void, storage::Error> SessionBridge::recheckLocalRpcDownloads(ui::DownloadTargets targets) {
  if (!host_) {
    return std::unexpected(storage::Error{storage::ErrorCode::Conflict, "A current download owner is required"});
  }
  // Only the desktop dialog has a progress request ID.
  const ui::RecheckRequest request{{host_->columnLayoutSession, 0, host_->revision},
      std::move(targets), std::make_shared<std::stop_source>()};
  try {
    beginRecheck(request, {});
    pollRecheck();
    return {};
  } catch (const Failure& error) {
    return std::unexpected(error.error);
  }
}

void SessionBridge::pollRecheck(){
 if(!host_||!host_->recheckWork){return;}auto& job=*host_->recheckWork;const auto& target=job.targets.at(job.index);auto packet=std::make_shared<ui::RecheckPacket>();packet->key=job.request.key;packet->target=target.displayed;packet->targetIndex=job.index+1;packet->totalTargets=job.targets.size();packet->sequence=++job.sequence;
 const bool showProgress = job.request.key.request != 0;
 const auto publishProgress = [&] { if (showProgress) { postRecheck(packet); } };
 const auto finish=[&]{
  if (job.index < job.targets.size() && host_->timedPauses.erase(target.hash.hex())) {
    packet->message += tr(" Timed resume cancelled. Review the torrent before resuming.");
  }
  host_->recheckTargets.clear();host_->recheckWork.reset();try{publishProgress();const auto session=host_->columnLayoutSession;auto snapshot=host_->query({});const auto message=packet->message;QMetaObject::invokeMethod(this,[this,snapshot=std::move(snapshot),session,message]{if(!profileClosed_&&session==publishedColumnLayoutSession_){QPointer<SessionBridge> guard(this);emit snapshotReady(snapshot);if(guard){emit messageReady(message);}}},Qt::QueuedConnection);}catch(...){}};
 try{
  job.cancelled=job.cancelled||job.request.receiver->stop_requested();auto states=host_->engine->managedDownloads();const auto live=std::ranges::find(states,target.hash,&engine::ManagedDownloadStatus::hash);
  if(!job.scanStarted&&job.cancelled&&!job.retirementRequested){packet->stage=ui::RecheckStage::Cancelled;packet->terminal=true;packet->message=tr("Recheck cancelled before transfer retirement; no scan or resume-map save was started. Saved startup intent is unchanged.");finish();return;}
  if(!job.scanStarted){packet->stage=ui::RecheckStage::Retiring;packet->message=tr("Retiring the actual selected transfer before reading payload…");
   if(!job.retirementRequested){if(live!=states.end()){take(host_->engine->stopManaged(target.hash));}job.retirementRequested=true;job.retirementDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);}
   if(live!=states.end()&&live->retained){if(std::chrono::steady_clock::now()>=*job.retirementDeadline){throw Failure{{storage::ErrorCode::Busy,"The actual transfer has not retired; recheck did not begin"}};}publishProgress();return;}
   if(live!=states.end()){static_cast<void>(host_->consumeHistoryCompletions({},true));take(host_->engine->forgetManaged(target.hash));}
   if(job.cancelled){packet->stage=ui::RecheckStage::Cancelled;packet->terminal=true;packet->message=tr("Recheck cancelled; the current transfer remains retired. Saved startup intent is unchanged and may apply on a later reopen.");finish();return;}
   take(host_->engine->startManagedRecheck(host_->lease,target.hash,job.request.receiver->get_token()));
   host_->retiredRecheckTags.erase(target.hash.hex());
   job.scanStarted=true;job.retirementDeadline.reset();packet->stage=ui::RecheckStage::Checking;packet->message=tr("Reading and checking the actual existing pieces without repair…");publishProgress();return;
  }
  if(job.cancelled&&!job.cancelForwarded&&live!=states.end()&&live->recheck&&(live->recheck->phase==engine::ManagedRecheckPhase::Checking||live->recheck->phase==engine::ManagedRecheckPhase::Retiring)){take(host_->engine->cancelManagedRecheck(target.hash));job.cancelForwarded=true;}
  if(live==states.end()||!live->recheck){throw Failure{{storage::ErrorCode::Conflict,"The actual recheck observation is unavailable"}};}const auto actual=*live->recheck;
  if(actual.scannedBytes<0||actual.totalBytes<0||actual.goodPieces<0||actual.badPieces<0||actual.missingPieces<0||actual.unknownPieces<0){throw Failure{{storage::ErrorCode::Io,"Actual recheck progress is invalid"}};}
  packet->scannedBytes=static_cast<quint64>(actual.scannedBytes);packet->totalBytes=static_cast<quint64>(actual.totalBytes);packet->goodPieces=static_cast<quint64>(actual.goodPieces);packet->badPieces=static_cast<quint64>(actual.badPieces);packet->missingPieces=static_cast<quint64>(actual.missingPieces);packet->unknownPieces=static_cast<quint64>(actual.unknownPieces);packet->pieceMapSaved=actual.pieceMapSaved;packet->saveUncertain=actual.saveUncertain;
  if(actual.phase==engine::ManagedRecheckPhase::Checking||actual.phase==engine::ManagedRecheckPhase::Retiring||live->retained){packet->stage=actual.phase==engine::ManagedRecheckPhase::Checking?ui::RecheckStage::Checking:ui::RecheckStage::Retiring;packet->message=job.cancelled?tr("Cancelling the actual recheck and retiring its handles…"):tr("Checking actual pieces; saved transfer intent is unchanged…");publishProgress();return;}
  if (const auto sample = host_->engine->latest();
      sample && host_->tagManagerAtOpen && host_->tagManagerAtOpen->enabled()) {
   const auto key = target.hash.hex();
   std::erase_if(host_->retiredRecheckTags, [&](const auto& row) {
    return row.second != sample->identity || !host_->currentHashes.contains(row.first);
   });
   if (host_->currentHashes.contains(key)) {
    host_->retiredRecheckTags.insert_or_assign(key, sample->identity);
   }
  }
  packet->targetFinished=true;packet->stage=actual.phase==engine::ManagedRecheckPhase::Finished?ui::RecheckStage::Finished:actual.phase==engine::ManagedRecheckPhase::Cancelled?ui::RecheckStage::Cancelled:ui::RecheckStage::Failed;
  if(live->failure||actual.saveUncertain||actual.phase==engine::ManagedRecheckPhase::Failed){packet->terminal=true;packet->message=live->failure?text(live->failure->message):tr("The checked resume map needs review; no automatic restart was requested.");finish();return;}
  take(host_->engine->forgetManaged(target.hash));
  if(job.cancelled||actual.phase==engine::ManagedRecheckPhase::Cancelled){packet->terminal=true;packet->stage=ui::RecheckStage::Cancelled;packet->message=tr("Recheck cancelled and retired. Saved startup intent is unchanged and may apply on a later reopen.");finish();return;}
  if(!actual.pieceMapSaved){throw Failure{{storage::ErrorCode::Conflict,"Recheck finished without a saved compatible piece map; restart was withheld"}};}
  auto current=take(storage::readLibraryView(host_->lease));const auto row=std::ranges::find_if(current.items,[&](const auto& item){return item.saved.hash&&*item.saved.hash==target.hash;});std::optional<core::SavedPause> paused;for(const auto& pause:current.pauses){if(pause.hash==target.hash){if(paused){throw Failure{{storage::ErrorCode::Conflict,"Pause identity became ambiguous during recheck"}};}paused=pause;}}
  if(row==current.items.end()||!sameRecheckIntent(target.saved,row->saved)||!sameRecheckPause(target.paused,paused)||host_->route(target.hash)!=Host::Route::Public){throw Failure{{storage::ErrorCode::Conflict,"Saved target intent changed during recheck; the map was saved but no restart was requested"}};}
  if(target.continueAfter&&!paused&&!job.request.receiver->stop_requested()){
   if(row->saved.startup==core::StartupState::Stopped){static_cast<void>(take(host_->libraryCommand(target.hash,target.saved.forceStart?core::DownloadAction::ForceStart:core::DownloadAction::Queue)));}
   if(job.request.receiver->stop_requested()){job.cancelled=true;}else{take(host_->startPublic({.hash=target.hash,.forceStart=target.saved.forceStart,.queued=!target.saved.forceStart}));packet->resumed=true;}
  }
  packet->message=packet->resumed?tr("Checked piece map saved. The previously active torrent returned to its ordinary queue and may download missing or corrupt pieces."):tr("Checked piece map saved; the torrent's stopped/paused intent is preserved.");
  if(job.request.receiver->stop_requested()){packet->stage=ui::RecheckStage::Cancelled;packet->terminal=true;packet->message+=tr(" Further queued rechecks were cancelled.");finish();return;}
  if(++job.index==job.targets.size()){packet->terminal=true;finish();return;}job.scanStarted=false;job.retirementRequested=false;job.cancelForwarded=false;job.retirementDeadline.reset();publishProgress();
 }catch(const Failure& error){if(job.scanStarted){static_cast<void>(host_->engine->cancelManagedRecheck(target.hash));}packet->stage=ui::RecheckStage::Failed;packet->terminal=true;packet->message=text(error.error.message);finish();}
 catch(...){if(job.scanStarted){static_cast<void>(host_->engine->cancelManagedRecheck(target.hash));}packet->stage=ui::RecheckStage::Failed;packet->terminal=true;packet->message=tr("Recheck did not finish. Actual owned handles and saved data remain protected; review the result before retrying.");finish();}
}
void SessionBridge::closeWorkerRecheck(){if(!host_||!host_->recheckWork){return;}auto& job=*host_->recheckWork;job.request.receiver->request_stop();job.cancelled=true;if(job.scanStarted&&host_->engine){for(const auto& row:host_->engine->managedDownloads()){if(row.hash==job.targets.at(job.index).hash&&row.recheck&&(row.recheck->phase==engine::ManagedRecheckPhase::Checking||row.recheck->phase==engine::ManagedRecheckPhase::Retiring)){take(host_->engine->cancelManagedRecheck(row.hash));job.cancelForwarded=true;break;}}}}
