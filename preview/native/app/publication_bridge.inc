namespace {
bool actualPublicationPolicyHold(const engine::ManagedDownloadStatus& actual)noexcept{
 if(actual.manuallyPaused){return true;}if(!actual.queueReason){return false;}
 switch(*actual.queueReason){
  case core::QueueReason::ManualPause:case core::QueueReason::Stopped:
  case core::QueueReason::DownloadLimit:case core::QueueReason::ActiveLimit:
  case core::QueueReason::TagDownloadLimit:case core::QueueReason::TagSeedLimit:
  case core::QueueReason::StalledLimit:case core::QueueReason::UploadLimit:
  case core::QueueReason::IgnoreShareRatio:case core::QueueReason::IgnoreZeroPeers:
  case core::QueueReason::IgnoreSeedCount:case core::QueueReason::IgnorePeerSeedRatio:
  case core::QueueReason::TimedRotation:return true;
  default:return false; // Runnable, preparing, checking and unavailable facts.
 }
}
std::optional<ui::PublicationSource> publicationSource(std::optional<storage::RecoverySource> value){if(!value){return {};}switch(*value){case storage::RecoverySource::Backup:return ui::PublicationSource::Backup;case storage::RecoverySource::Saving:return ui::PublicationSource::Saving;default:return ui::PublicationSource::Primary;}}
QString trackerObservation(const tracker::TrackerCatalog& catalog){if(!catalog.listener.running){return catalog.listener.joined?SessionBridge::tr("Actual tracker at last refresh: stopped; no owned listener."):SessionBridge::tr("Actual tracker at last refresh: owned listener is joining.");}auto address=catalog.listener.endpoint?text(catalog.listener.endpoint->announceUrl):QString{};
 if(catalog.listener.endpoint){
   const auto& observed=*catalog.listener.endpoint;
   for(const auto* url:{&observed.httpAnnounceUrl,&observed.udpAnnounceUrl,&observed.httpsAnnounceUrl}){
     if(!url->empty()&&*url!=observed.announceUrl){address+=QStringLiteral(" / ")+text(*url);}
   }
 }
 return SessionBridge::tr("Actual tracker at last refresh: %1; %2 accepted connections, %3 completed requests.").arg(address).arg(catalog.listener.acceptedConnections).arg(catalog.listener.completedRequests);}
}
void SessionBridge::notePublicationUncertainty(ui::PublicationPacket& packet){if(!host_||!host_->trackerService){return;}try{const auto actual=host_->trackerService->catalog(host_->lease,host_->columnLayoutSession);if(actual&&actual->needsReview){packet.uncertain=true;packet.state=ui::PublicationState::NeedsReview;if(!actual->failure.empty()){packet.message+=tr("\nTracker publication needs review: %1").arg(text(actual->failure));}}}catch(...){}}
void SessionBridge::stopPublicationReceiver()noexcept{const auto receiver=guiPublication_?guiPublication_->receiver:std::shared_ptr<std::stop_source>{};if(receiver){receiver->request_stop();}}
void SessionBridge::cancelPublication(ui::PublicationCommandKey key){if(guiPublication_&&guiPublication_->key==key){const auto receiver=guiPublication_->receiver;if(receiver){receiver->request_stop();}}}
void SessionBridge::finishPublicationDispatch(){startingPublication_=false;completionMonitor_->stop();busy_=false;emit busyChanged(false);}
void SessionBridge::deliverPublicationCatalog(ui::PublicationCatalogPresentation packet){if(!packet||!guiPublicationCatalog_||packet->key!=*guiPublicationCatalog_||profileClosed_||packet->key.session!=publishedColumnLayoutSession_){return;}guiPublicationCatalog_.reset();emit publicationCatalogReady(std::move(packet));}
void SessionBridge::deliverPublication(ui::PublicationPresentation packet){if(!packet||profileClosed_||packet->key.session!=publishedColumnLayoutSession_){return;}if(!guiPublication_||guiPublication_->key!=packet->key){if(packet->committed||packet->uncertain||packet->backgroundAccepted){emit messageReady(packet->message);}return;}if(guiPublication_->receiver->stop_requested()&&(packet->state==ui::PublicationState::Started||packet->state==ui::PublicationState::ReviewReady)&&!packet->committed){return;}if(packet->state!=ui::PublicationState::Started&&packet->state!=ui::PublicationState::ReviewReady){guiPublication_.reset();}emit publicationReady(std::move(packet));}
void SessionBridge::postPublication(ui::PublicationPresentation packet){QMetaObject::invokeMethod(this,[this,packet=std::move(packet)]{deliverPublication(packet);},Qt::QueuedConnection);}
void SessionBridge::publicationDispatchInterrupted(){QPointer<SessionBridge> alive(this);if(startingPublication_&&guiPublication_){auto p=std::make_shared<ui::PublicationPacket>();p->key=guiPublication_->key;p->state=ui::PublicationState::Cancelled;p->message=tr("Pending publication action cancelled");startingPublication_=false;const auto receiver=guiPublication_->receiver;receiver->request_stop();if(!alive){return;}deliverPublication(p);if(!alive){return;}}if(guiPublicationCatalog_){auto p=std::make_shared<ui::PublicationCatalogPacket>();p->key=*guiPublicationCatalog_;p->warning=tr("Service read interrupted; refresh after the current operation.");deliverPublicationCatalog(p);}}
ui::PublicationCatalogPresentation SessionBridge::readPublicationCatalog(ui::PublicationCatalogKey key){
 auto p=std::make_shared<ui::PublicationCatalogPacket>();p->key=key;p->generation=key.request;
 if(!host_||key.session!=host_->columnLayoutSession){p->warning=tr("Profile changed");return p;}p->normal=host_->normalNetwork&&!host_->fileRecoveryRequired&&!host_->recoveryDrainStarted&&!host_->privateOnly()&&!host_->coexistence();
 if(key.kind==ui::PublicationKind::Shares){auto actual=take(host_->sharing().catalog(host_->lease,key.session));host_->shareCatalog.emplace(std::move(actual));host_->shareCatalogUi=key.request;const auto& catalog=*host_->shareCatalog;p->shares=catalog.source;p->source=publicationSource(catalog.sourceKind);p->needsReview=catalog.needsRecovery;p->warning=text(catalog.warning);quint64 id=0;for(const auto& row:catalog.rows){const auto owned=std::ranges::any_of(host_->publishedShares,[&](const auto& v){return v.second->description().selected.file==row.selected.file&&v.second->description().selected.cacheFile==row.selected.cacheFile;});p->rows.push_back({++id,static_cast<quint64>(row.selected.sourceIndex),row.available,false,owned,row.removable,text(row.refusal)});}auto tracker=take(host_->tracker().catalog(host_->lease,key.session));p->listenerRunning=tracker.listener.running;p->runtime=trackerObservation(tracker);if(tracker.listener.endpoint){p->announceUrl=text(tracker.listener.endpoint->announceUrl);}}
 else {
   auto actual = take(host_->tracker().catalog(host_->lease, key.session));
   host_->trackerCatalog.emplace(std::move(actual));
   host_->trackerCatalogUi = key.request;
   const auto& catalog = *host_->trackerCatalog;
   if (catalog.saved) { p->hosting = std::make_shared<const core::SavedHosting>(*catalog.saved); }
   p->source = publicationSource(catalog.sourceKind);
   p->needsReview = catalog.needsReview;
   p->warning = text(catalog.failure);
   p->listenerRunning = catalog.listener.running;
   p->runtime = trackerObservation(catalog);
   if (catalog.listener.endpoint) { p->announceUrl = text(catalog.listener.endpoint->announceUrl); }
   if (catalog.configuredEndpoint) {
     p->configuredBind = text(catalog.configuredEndpoint->numericBind);
     p->configuredPort = catalog.configuredEndpoint->port;
   }
   quint64 id = 0;
   for (const auto& row : catalog.rows) {
     auto reason = text(row.reason);
     if (row.published && p->normal && host_->engine && catalog.saved) {
       const auto& savedRow = catalog.saved->records.at(row.key.sourceIndex);
       const auto hash = core::TorrentHash::parse(*savedRow.hash);
       const auto observed = hash ? host_->engine->publishedTrackerResponse(*hash) : std::nullopt;
       if (observed && observed->response.content) {
         const auto& counts = *observed->response.content;
         if (observed->response.type == core::QueueOriginalScrapeType::Success && counts.seeds >= 0 && counts.peers >= 0) {
           reason = tr("Remote tracker at last scrape: %1 seeds, %2 leechers.").arg(counts.seeds).arg(counts.peers);
         } else if (observed->response.type == core::QueueOriginalScrapeType::Error) {
           reason = tr("The remote tracker scrape failed.");
         }
       }
     }
     if (row.runtime) {
       if (!reason.isEmpty()) { reason += QLatin1Char('\n'); }
       reason += tr("Actual owned runtime at last refresh: %1 seeds, %2 leechers; %3 announces, %4 scrapes.")
           .arg(row.runtime->seeds).arg(row.runtime->leechers).arg(row.runtime->announces).arg(row.runtime->scrapes);
     }
     p->rows.push_back({++id, static_cast<quint64>(row.key.sourceIndex), row.eligible,
         row.eligible && !row.serving, row.serving, row.eligible || row.published, std::move(reason)});
   }
 }
 return p;
}
bool SessionBridge::publicationCatalog(ui::PublicationCatalogKey key){if(profileClosed_||closingSession_||busy_||guiPublicationCatalog_||!key.session||!key.page||!key.request||key.session!=publishedColumnLayoutSession_){return false;}guiPublicationCatalog_=key;QPointer<SessionBridge> alive(this);const auto accepted=dispatch([this,key](std::stop_token stop){auto p=std::make_shared<ui::PublicationCatalogPacket>();p->key=key;try{checkpoint(stop);if(!host_||host_->columnLayoutSession!=key.session||key.request<=host_->publicationLastRequest){throw Failure{{storage::ErrorCode::Conflict,"Service catalog request is stale"}};}host_->publicationLastRequest=key.request;p=std::make_shared<ui::PublicationCatalogPacket>(*readPublicationCatalog(key));}catch(const Failure& e){p->warning=text(e.error.message);}catch(...){p->warning=tr("Owned service catalog could not be read");}QMetaObject::invokeMethod(this,[this,p]{QPointer<SessionBridge> guard(this);finishPublicationDispatch();if(guard){deliverPublicationCatalog(p);}},Qt::QueuedConnection);},false);if(alive&&!accepted){guiPublicationCatalog_.reset();}return accepted;}
void SessionBridge::beginSharePublication(sharing::SavedShareHandle actual, ui::PublicationPacket& packet,
    std::stop_token token, bool& savedMutationEntered) {
  const auto session = host_->columnLayoutSession;
  if (!host_->engine || !host_->engine->managedAvailable()) {
    throw Failure{{storage::ErrorCode::Unsupported, "The actual managed seed owner is unavailable"}};
  }
  const auto& descriptor=actual.description();
  const auto library=take(storage::readLibraryView(host_->lease));const auto existing=std::ranges::find_if(library.items,[&](const auto& v){return v.saved.hash&&*v.saved.hash==descriptor.hash;});std::optional<storage::ExistingStoppedSubscriptionTarget> stoppedTarget;if(existing!=library.items.end()){stoppedTarget.emplace(take(storage::ExistingStoppedSubscriptionTarget::captureSharingVerified(host_->lease,actual.metadata(),descriptor.intakeDestination,session,token)));}

  const auto controllersAvailable=[&]{
   if(!stoppedTarget){take(host_->subscriptionTargetAvailable(descriptor.hash));return;}
   // This actual storage-built stopped/full-verified target is not a hash or
   // cached map grant. Its current proof includes the exact saved intent.
   take(stoppedTarget->current(host_->lease,session));const auto& hash=stoppedTarget->images().hash;
   const auto refused=[] {throw Failure{{storage::ErrorCode::Conflict,"The sharing target is still controlled by a live or pending operation"}};};
   if(hash!=descriptor.hash||host_->i2p||host_->mixed||host_->fileRecoveryRequired||host_->recoveryDrainStarted){refused();}
   const auto key=hash.hex();if(host_->pendingIntents.contains(key)||host_->pendingTargets.contains(key)||host_->privateImports.contains(key)||host_->allocationPending.contains(key)){refused();}
   // verifiedSeedPending also contains saved retry bookkeeping after actual
   // retirement/reopen. The captured intent is validated above; actual owners
   // below must still be absent, including retired-but-unforgotten statuses.
   if(!host_->engine||!host_->engine->managedAvailable()){refused();}
   for(const auto& row:host_->engine->managedDownloads()){if(row.hash==hash){refused();}}
   for(const auto& row:host_->engine->pendingMagnets()){if(row.hash==hash){refused();}}
  };controllersAvailable();
  if(existing==library.items.end()){std::vector<compat::FilePolicy> files;for(const auto& file:actual.metadata().layout().files){files.push_back({file.padding,0});}storage::IntakeHistoryOutcome history;take(host_->publishTarget(descriptor.hash,[&]()->std::expected<void,storage::Error>{auto current=actual.current(host_->lease,session);if(!current){return std::unexpected(current.error());}auto gate=host_->lease.sourceAccess();if(!gate||gate->revision()!=*current||token.stop_requested()){return std::unexpected(storage::Error{storage::ErrorCode::Cancelled,"Share changed or publication cancelled before import"});}savedMutationEntered=true;auto imported=storage::importTorrentWithFileOptions(host_->lease,actual.metadata(),descriptor.intakeDestination,true,files,nullptr,false,token,{},false,false,false,std::nullopt,std::nullopt,true,std::nullopt,core::ExistingVerificationGoal::FullTorrent,core::TorrentAllocationMode::None,storage::TorrentIntakeNetwork::Public,&history);if(!imported){return std::unexpected(imported.error());}if(*imported!=descriptor.hash){return std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Share intake identity changed"});}return {};}));host_->publicationImported=true;packet.committed=true;static_cast<void>(host_->consumeHistoryIntake(std::move(history),token));}
  take(actual.current(host_->lease,session));controllersAvailable();
  if(stoppedTarget){
   const auto intent=take(storage::readVerifiedSeedIntent(host_->lease,descriptor.hash));if(!intent){throw Failure{{storage::ErrorCode::Conflict,"The captured sharing verification intent disappeared"}};}
   if(intent->state==storage::VerifiedSeedState::Released){
    take(host_->publishTarget(descriptor.hash,[&]()->std::expected<void,storage::Error>{
     const auto current=actual.current(host_->lease,session);if(!current){return std::unexpected(current.error());}auto gate=host_->lease.sourceAccess();
     if(!gate||gate->revision()!=*current||token.stop_requested()){return std::unexpected(storage::Error{storage::ErrorCode::Cancelled,"Share changed or retry cancelled before its saved verification reset"});}
     const auto bound=stoppedTarget->current(host_->lease,session);if(!bound){return std::unexpected(bound.error());}if(token.stop_requested()){return std::unexpected(storage::Error{storage::ErrorCode::Cancelled,"Share retry cancelled before its saved verification reset"});}
     savedMutationEntered=true;return storage::resetVerifiedSeedForRetry(host_->lease,descriptor.hash);
    }));packet.committed=true;host_->publicationImported=true; /* Accepted saved change, including a genuine retry reset. */stoppedTarget.reset();
   }
  }
  checkpoint(token);
  auto retained = std::make_unique<sharing::SavedShareHandle>(std::move(actual));
  take(retained->current(host_->lease, session));
  take(host_->startPublic({.hash=retained->description().hash,.verifyExisting=true}));
  host_->publishingShare = std::move(retained);
  host_->publicationStopping = false;
  host_->publicationRemove = false;
  packet.state = ui::PublicationState::Started;
  packet.message = tr("Share imported stopped; the actual engine is checking existing payload before seeding and tracker registration.");
}
bool SessionBridge::publicationCommand(ui::PublicationCommand command){
 if(profileClosed_||closingSession_||busy_||guiPublication_||!command.receiver||command.receiver->stop_requested()||!command.key.session||!command.key.page||!command.key.request||command.key.session!=publishedColumnLayoutSession_){return false;}guiPublication_=command;startingPublication_=true;QPointer<SessionBridge> alive(this);
 const bool accepted=dispatch([this,command](std::stop_token stop){auto p=std::make_shared<ui::PublicationPacket>();p->key=command.key;bool savedMutationEntered=false;try{
  checkpoint(stop);if(!host_||host_->columnLayoutSession!=command.key.session||command.key.request<=host_->publicationLastRequest||host_->publicationCommand||host_->publishingShare){throw Failure{{storage::ErrorCode::Busy,"An owned publication operation is active or stale"}};}host_->publicationLastRequest=command.key.request;host_->publicationImported=false;host_->publicationCancelled=false;host_->publicationQueueDeadline.reset();
  if(!host_->normalNetwork||host_->privateOnly()||host_->coexistence()||host_->fileRecoveryRequired||host_->recoveryDrainStarted){throw Failure{{storage::ErrorCode::Unsupported,"Owned publication requires an available normal Public profile"}};}take(storage::requireNoPendingSubscriptionAcquisition(host_->lease));if(storage::hasPendingFileOperation(host_->lease)||storage::hasPendingCategoryDeletion(host_->lease)||storage::hasPendingTorrentIntake(host_->lease)||storage::hasPendingOriginalCompaction(host_->lease)){throw Failure{{storage::ErrorCode::Conflict,"Finish profile recovery before publication"}};}
  const bool shares=command.key.kind==ui::PublicationKind::Shares;if(command.key.catalogGeneration!=(shares?host_->shareCatalogUi:host_->trackerCatalogUi)){throw Failure{{storage::ErrorCode::Conflict,"Refresh the displayed service catalog before acting"}};}
  using Action=ui::PublicationAction;const bool shareAction=command.key.action==Action::ReviewFile||command.key.action==Action::ReviewDirectory||command.key.action==Action::PublishShare||command.key.action==Action::StopShare||command.key.action==Action::RemoveShare||command.key.action==Action::RecoverShares;if(shares!=shareAction){throw Failure{{storage::ErrorCode::Conflict,"The action does not belong to this displayed service"}};}
  const auto shared=command.receiver->get_token();std::stop_source joined;std::stop_callback a(shared,[&]{joined.request_stop();});std::stop_callback b(stop,[&]{joined.request_stop();});const auto token=joined.get_token();checkpoint(token);
  using A=ui::PublicationAction;
  if(command.key.action==A::ConfigureHttp){host_->publicationCommand=command;host_->shareReview.reset();p->review=ui::PublicationReview{++host_->publicationRevision,tr("Configure Owned HTTP Tracker"),tr("Proposed numeric address: %1\nPort: %2 (zero requests an automatic loopback port)\n\nKnown-only HTTP sharing is enabled explicitly. Outbound tracker NAT probes will be disabled. Unsupported TLS, UDP and authentication policies are preserved and refused; they are not silently changed. No listener starts until the separate Start Tracker action.").arg(command.bind).arg(command.port),tr("Save HTTP Configuration")};p->state=ui::PublicationState::ReviewReady;p->message=tr("Review the explicit HTTP configuration before saving.");}
  else if(command.key.action==A::ReviewFile||command.key.action==A::ReviewDirectory){auto endpoint=take(host_->tracker().endpoint(host_->lease,command.key.session));const auto path=command.path.toUtf8();if(path.isEmpty()||path.size()>4096||path.contains('\0')||QString::fromUtf8(path)!=command.path){throw Failure{{storage::ErrorCode::UnsafePath,"Select one valid file or whole-directory path"}};}host_->shareReview=take(host_->sharing().prepareCreatePersistent(host_->lease,command.key.session,platform::pathFromUtf8(path.toStdString()),command.key.action==A::ReviewFile?core::SavedShareKind::File:core::SavedShareKind::Directory,endpoint,shared));host_->publicationCommand=command;p->review=ui::PublicationReview{++host_->publicationRevision,tr("Create Persistent Share"),tr("Source: %1\nKind: %2\nOwned tracker: %3\n\nCreation hashes this actual source and saves a persistent v1 share/cache. It does not start seeding. Publish is a separate action which imports stopped, verifies existing data, then registers and hosts it. Payload data is never deleted here.").arg(text(platform::pathToUtf8(host_->shareReview->source)),command.key.action==A::ReviewFile?tr("File"):tr("Whole directory"),text(host_->shareReview->announceUrl)),tr("Create Persistent Share")};p->state=ui::PublicationState::ReviewReady;p->message=tr("Review persistent share creation.");}
  else if(command.key.action==A::StartListener){auto endpoint=take(host_->tracker().startListener(host_->lease,command.key.session,token));p->backgroundAccepted=true;p->state=ui::PublicationState::Completed;p->message=tr("Owned tracker started at %1. Closing this page does not stop it.").arg(text(endpoint.description().announceUrl));}
  else if(command.key.action==A::StopListener){static_cast<void>(take(host_->tracker().stopListener(host_->lease,command.key.session,token)));p->state=ui::PublicationState::Completed;p->message=tr("Owned tracker stopped and joined.");}
  else if(command.key.action==A::RecoverShares){take(host_->sharing().recover(host_->lease,command.key.session));p->state=ui::PublicationState::Completed;p->message=tr("Owned share recovery completed; refresh the actual records.");}
  else if(shares){if(!host_->shareCatalog||!command.row||command.row>host_->shareCatalog->rows.size()){throw Failure{{storage::ErrorCode::Conflict,"The selected share key is stale"}};}const auto row=host_->shareCatalog->rows[static_cast<std::size_t>(command.row-1)];
   if(command.key.action==A::StopShare||command.key.action==A::RemoveShare){
    if(command.key.action==A::RemoveShare&&!row.removable){throw Failure{{storage::ErrorCode::Unsupported,row.refusal}};}
    const auto owned=std::ranges::find_if(host_->publishedShares,[&](const auto& item){return item.second->description().selected.file==row.selected.file&&item.second->description().selected.cacheFile==row.selected.cacheFile;});
    if(owned==host_->publishedShares.end()){
     if(command.key.action==A::StopShare){throw Failure{{storage::ErrorCode::Conflict,"No owned live sharing admission exists for this displayed row"}};}
     const auto removed=take(host_->sharing().remove(host_->lease,command.key.session,row.selected,host_->shareCatalog->generation,token));p->committed=removed.truth==sharing::ShareMutationTruth::Committed;p->uncertain=removed.truth==sharing::ShareMutationTruth::Uncertain;p->state=p->uncertain?ui::PublicationState::NeedsReview:ui::PublicationState::Completed;p->message=text(removed.message);
    }else{
     host_->retiringShares.erase(owned->first);host_->publishingShare=std::move(owned->second);host_->publishedShares.erase(owned);host_->publicationCommand=command;host_->publicationSelected=row.selected;host_->publicationShareGeneration=host_->shareCatalog->generation;host_->publicationStopping=true;host_->publicationRemove=command.key.action==A::RemoveShare;
     savedMutationEntered=true;static_cast<void>(take(host_->libraryCommand(host_->publishingShare->description().hash,core::DownloadAction::Stop)));p->committed=true;if(host_->engine){take(host_->engine->stopManaged(host_->publishingShare->description().hash));}p->state=ui::PublicationState::Started;p->message=tr("Stopping the owned sharing admission before changing saved records. Payload data is kept.");
    }
   }else if(command.key.action==A::PublishShare){
    if(!row.available){throw Failure{{storage::ErrorCode::Unsupported,row.refusal}};}
    if(!host_->engine||!host_->engine->managedAvailable()){throw Failure{{storage::ErrorCode::Unsupported,"The actual managed seed owner is unavailable"}};}
    const auto endpoint=take(host_->tracker().endpoint(host_->lease,command.key.session));
    auto selected=row.selected;
    auto generation=host_->shareCatalog->generation;
    auto retained=host_->sharing().retainShare(host_->lease,command.key.session,selected,generation);
    if (!retained && retained.error().code==storage::ErrorCode::Missing) {
      const auto live=std::ranges::any_of(host_->publishedShares,[&](const auto& item) {
        return item.second->description().selected.file==selected.file;
      });
      if(live){throw Failure{{storage::ErrorCode::Conflict,"Stop the live share before rebuilding its missing cache"}};}
      const auto repaired=take(host_->sharing().repairMissingShare(host_->lease,command.key.session,selected,generation,endpoint,token));
      if (repaired) {
        if (repaired->truth==sharing::ShareMutationTruth::Uncertain) {
          savedMutationEntered=true;
          throw Failure{{storage::ErrorCode::Conflict,repaired->message}};
        }
        p->committed=true;
        host_->publicationImported=true;
        host_->shareCatalogUi=0;
        selected=*repaired->selected;
        generation=take(host_->sharing().catalog(host_->lease,command.key.session)).generation;
        retained=host_->sharing().retainShare(host_->lease,command.key.session,selected,generation);
      }
    }
    beginSharePublication(take(std::move(retained)), *p, token, savedMutationEntered);
    host_->publicationCommand=command;
   }else{throw Failure{{storage::ErrorCode::Unsupported,"Unsupported share action"}};}
  } else {
   if (!host_->trackerCatalog || !command.row || command.row > host_->trackerCatalog->rows.size()) {
    throw Failure{{storage::ErrorCode::Conflict, "The selected tracker key is stale"}};
   }
   const auto row = host_->trackerCatalog->rows[static_cast<std::size_t>(command.row - 1)].key;
   const auto session = command.key.session;
   auto& tracker = host_->tracker();
   if (command.key.action == A::StartHost) {
    const auto started = take(tracker.start(host_->lease, session, row, token));
    p->committed = true;
    const auto& saved = started.saved->records.at(row.sourceIndex);
    if (host_->engine && saved.passive == false) {
     const auto hash = core::TorrentHash::parse(*saved.hash);
     const auto announce = take(tracker.libraryHostAnnounce(host_->lease, session, *hash));
     if (announce) { take(host_->engine->updateLibraryHostAnnounce(host_->lease, *hash, *announce)); }
    }
   } else if (command.key.action == A::StopHost) {
    static_cast<void>(take(tracker.stop(host_->lease, session, row, token)));
   } else if (command.key.action == A::RemoveHost) {
    static_cast<void>(take(tracker.remove(host_->lease, session, row, token)));
   } else {
    throw Failure{{storage::ErrorCode::Unsupported, "Unsupported tracker action"}};
   }
   p->committed = true;
   p->state = ui::PublicationState::Completed;
   p->message = tr("Actual tracker registration updated.");
  }
 }catch(const Failure& e){p->state=e.error.code==storage::ErrorCode::Cancelled?ui::PublicationState::Cancelled:ui::PublicationState::Rejected;p->message=text(e.error.message);if(p->committed){p->message=tr("Accepted saved library/share changes are retained. This action did not finish: %1").arg(p->message);}notePublicationUncertainty(*p);}catch(...){p->message=tr("Owned publication action failed; inspect recovery state before retrying.");}
 if(p->state==ui::PublicationState::Rejected||p->state==ui::PublicationState::Cancelled||p->state==ui::PublicationState::NeedsReview){
  if(savedMutationEntered&&p->state!=ui::PublicationState::Cancelled){p->uncertain=true;p->state=ui::PublicationState::NeedsReview;}
  if(host_&&host_->publicationCommand&&host_->publicationCommand->key==command.key){
   command.receiver->request_stop();host_->shareReview.reset();if(host_->sharingService){host_->sharingService->cancel();}
   if(host_->publishingShare){const auto hash=host_->publishingShare->description().hash;if(host_->engine){static_cast<void>(host_->engine->stopManaged(hash));}host_->retiringShares.insert(hash.hex());host_->publishedShares.insert_or_assign(hash.hex(),std::move(host_->publishingShare));p->uncertain=true;p->state=ui::PublicationState::NeedsReview;p->message+=tr("\nThe owned admission was asked to stop and remains retained for explicit retirement/review. No registration, removal or saved-write retry follows this terminal result.");}
   host_->publicationCommand.reset();host_->publicationSelected.reset();host_->publicationImported=false;
  }
 }
 QMetaObject::invokeMethod(this,[this,p]{QPointer<SessionBridge> guard(this);finishPublicationDispatch();if(guard){deliverPublication(p);}},Qt::QueuedConnection);
 },false);if(alive&&!accepted){guiPublication_.reset();startingPublication_=false;}return accepted;
}
bool SessionBridge::confirmPublication(ui::PublicationConfirmation confirm){
 if(profileClosed_||closingSession_||busy_||!guiPublication_||guiPublication_->key!=confirm.key||!confirm.revision||!guiPublication_->receiver||guiPublication_->receiver->stop_requested()||confirm.key.session!=publishedColumnLayoutSession_){return false;}startingPublication_=true;QPointer<SessionBridge> alive(this);
 const bool accepted=dispatch([this,confirm](std::stop_token stop){auto p=std::make_shared<ui::PublicationPacket>();p->key=confirm.key;try{
  checkpoint(stop);if(!host_||!host_->publicationCommand||host_->publicationCommand->key!=confirm.key||host_->publicationRevision!=confirm.revision||host_->columnLayoutSession!=confirm.key.session){throw Failure{{storage::ErrorCode::Conflict,"This publication review is stale"}};}const auto command=*host_->publicationCommand;std::stop_source linked;std::stop_callback a(command.receiver->get_token(),[&]{linked.request_stop();});std::stop_callback b(stop,[&]{linked.request_stop();});const auto token=linked.get_token();checkpoint(token);
  if(confirm.key.action==ui::PublicationAction::ConfigureHttp){static_cast<void>(take(host_->tracker().configure(host_->lease,confirm.key.session,{command.bind.toUtf8().toStdString(),command.port},token)));p->committed=true;p->state=ui::PublicationState::Completed;p->message=tr("Reviewed HTTP tracker configuration saved; NAT probes disabled. Start Tracker is still explicit.");}
  else if(host_->shareReview&&(confirm.key.action==ui::PublicationAction::ReviewFile||confirm.key.action==ui::PublicationAction::ReviewDirectory)){
   const auto progress=[this,key=confirm.key](const engine::CreateProgress& actual){auto value=std::make_shared<ui::PublicationPacket>();value->key=key;value->state=ui::PublicationState::Started;value->message=tr("Creating persistent share from the actual source…");value->completedBytes=actual.completedBytes;value->totalBytes=actual.totalBytes;postPublication(value);};
   const auto result=take(host_->sharing().confirmCreate(host_->lease,confirm.key.session,host_->shareReview->key,progress,token));p->committed=result.truth==sharing::ShareMutationTruth::Committed;p->uncertain=result.truth==sharing::ShareMutationTruth::Uncertain;p->state=p->uncertain?ui::PublicationState::NeedsReview:ui::PublicationState::Completed;p->message=text(result.message);if(p->message.isEmpty()){p->message=p->committed?tr("Persistent share created. Select it and Publish to verify and host the actual data."):tr("Share creation needs recovery or review; do not repeat it blindly.");}
  }else{throw Failure{{storage::ErrorCode::Conflict,"The actual creation plan is unavailable"}};}
 }catch(const Failure& e){if(!p->committed&&!p->uncertain){p->state=e.error.code==storage::ErrorCode::Cancelled?ui::PublicationState::Cancelled:ui::PublicationState::Rejected;}p->message=text(e.error.message);notePublicationUncertainty(*p);}catch(...){p->state=ui::PublicationState::NeedsReview;p->uncertain=true;p->message=tr("Publication confirmation failed; inspect recovery before retrying.");}
 if(host_){host_->publicationCommand.reset();host_->shareReview.reset();}
 QMetaObject::invokeMethod(this,[this,p]{QPointer<SessionBridge> guard(this);finishPublicationDispatch();if(guard){deliverPublication(p);}},Qt::QueuedConnection);
 },false);if(alive&&!accepted){startingPublication_=false;}return accepted;
}
void SessionBridge::pollShareRescan(std::stop_token stop) {
  if (!host_->normalNetwork || !host_->trackerService || host_->fileRecoveryRequired ||
      host_->recoveryDrainStarted || host_->privateOnly() || host_->coexistence() || stop.stop_requested()) { return; }
  const auto session = host_->columnLayoutSession;
  bool attemptedSeed = false;
  try {
    const auto endpoint = host_->trackerService->endpoint(host_->lease, session);
    if (!endpoint) { return; }
    if (host_->rescanSeed) {
      const auto prior = std::ranges::find_if(host_->publishedShares, [&](const auto& share) {
        return share.second->description().selected.file == host_->rescanSeed->file;
      });
      if (prior != host_->publishedShares.end() && !host_->retiringShares.contains(prior->first)) {
        if (prior->second->description().selected.cacheFile == host_->rescanSeed->cacheFile) { host_->finishRescanSeed(); }
        return;
      }
      if (!host_->engine || !host_->engine->managedAvailable()) { return; }
      if (!storage::requireNoPendingSubscriptionAcquisition(host_->lease) || guardedLibraryRecovery(host_->lease) ||
          storage::hasPendingTorrentIntake(host_->lease) || storage::hasPendingOriginalCompaction(host_->lease)) { return; }
      attemptedSeed = true;
      if (prior != host_->publishedShares.end()) {
        throw Failure{{storage::ErrorCode::Conflict, "Retire the former share before publishing its replacement"}};
      }
      const auto catalog = take(host_->sharing().catalog(host_->lease, session));
      auto handle = take(host_->sharing().retainShare(host_->lease, session, *host_->rescanSeed, catalog.generation));
      ui::PublicationPacket packet;
      bool savedMutationEntered = false;
      beginSharePublication(std::move(handle), packet, stop, savedMutationEntered);
      return;
    }

    auto scan = host_->sharing().pollRescan(host_->lease, session, *endpoint, std::chrono::steady_clock::now(), stop);
    if (scan && *scan) {
      host_->shareCatalog.reset();
      host_->shareCatalogUi = 0;
      if ((*scan)->truth == sharing::ShareMutationTruth::Committed && (*scan)->selected) {
        host_->rescanSeed = std::move((*scan)->selected);
      } else {
        reportIdlePollFailure(session, text((*scan)->message));
      }
    } else if (!scan && scan.error().code != storage::ErrorCode::Cancelled && scan.error().code != storage::ErrorCode::Conflict) {
      qWarning("Saved share rescan: %s", scan.error().message.c_str());
    }
  } catch (const Failure& error) {
    host_->publicationImported = false;
    reportIdlePollFailure(session, tr("Saved share rescan could not start seeding: %1").arg(text(error.error.message)));
    if (attemptedSeed && !stop.stop_requested()) {
      try { host_->finishRescanSeed(); }
      catch (const Failure& failure) { reportIdlePollFailure(session, text(failure.error.message)); }
    }
  }
}
void SessionBridge::pollPublications(std::stop_token stop){
 if(!host_){return;}if(host_->trackerService){const auto polled=host_->trackerService->poll(host_->lease,host_->columnLayoutSession);if(!polled){reportIdlePollFailure(host_->columnLayoutSession,text(polled.error().message));}}
 const auto reportRssIssue=[&](QString detail){
  if(host_->rssPublisherIssue==detail){return;}
  host_->rssPublisherIssue=std::move(detail);
  if(!host_->rssPublisherIssue.isEmpty()){reportIdlePollFailure(host_->columnLayoutSession,host_->rssPublisherIssue);}
 };
 if(host_->normalNetwork&&!host_->fileRecoveryRequired&&!host_->recoveryDrainStarted
     &&storage::requireNoPendingSubscriptionAcquisition(host_->lease)&&!guardedLibraryRecovery(host_->lease)){
  const auto settings=readLocalRssSettings(host_->lease);
  if(!settings||!settings->enabled){
   host_->localRss.reset();
   host_->rssFailedPort=0;
   reportRssIssue(settings?QString{}:text(settings.error().message));
  }else{
   if(!host_->localRss||host_->localRss->port()!=settings->port){
    host_->localRss.reset();
    const auto now=std::chrono::steady_clock::now();
    if(host_->rssFailedPort!=settings->port||host_->rssBindRetryAt<=now){
     auto publisher=std::make_unique<LocalRssPublisher>(host_->lease,host_->columnLayoutSession,[this]() -> auto& {return ensureSubscriptions();});
     if(publisher->start(settings->port)){
      host_->localRss=std::move(publisher);
      host_->rssFailedPort=0;
      reportRssIssue({});
     }else{
      host_->rssFailedPort=settings->port;
      host_->rssBindRetryAt=now+std::chrono::seconds(5);
      reportRssIssue(tr("Could not start the local RSS publisher on port %1").arg(settings->port));
     }
    }
   }
   if(host_->localRss){host_->localRss->poll(*settings,stop);}
  }
 }else{
  host_->localRss.reset();
  host_->rssFailedPort=0;
  reportRssIssue({});
 }
 // Background ownership is independent of retired GUI tokens; actual source
 // revocation still stops only the real admissions retained by this Host.
 for(auto it=host_->publishedShares.begin();it!=host_->publishedShares.end();){
  const auto hash=it->second->description().hash;bool erase=false;
  if(host_->retiringShares.contains(it->first)){++it;continue;}
  try{
   if(!it->second->current(host_->lease,host_->columnLayoutSession)){
    static_cast<void>(take(host_->libraryCommand(hash,core::DownloadAction::Stop)));if(host_->engine){take(host_->engine->stopManaged(hash));}
    auto catalog=take(host_->tracker().catalog(host_->lease,host_->columnLayoutSession));if(catalog.saved){for(const auto& saved:catalog.saved->records){if(!saved.hash){continue;}const auto actual=core::TorrentHash::parse(*saved.hash);if(!actual||*actual!=hash){continue;}for(const auto& row:catalog.rows){if(row.key.sourceIndex==saved.sourceIndex&&row.serving){static_cast<void>(take(host_->tracker().stop(host_->lease,host_->columnLayoutSession,row.key,{})));break;}}}}
    if (host_->engine) {
      const auto active = host_->engine->managedDownloads();
      const auto former = std::ranges::find(active, hash, &engine::ManagedDownloadStatus::hash);
      if (former != active.end()) {
        if (former->retained) { ++it; continue; }
        static_cast<void>(host_->consumeHistoryCompletions({},true));
        take(host_->engine->forgetRevokedSharedSeed(hash, former->admission));
      }
    }
    host_->retiringShares.erase(it->first);
    erase = true;
   }
  }catch(const Failure& error){host_->retiringShares.insert(it->first);reportIdlePollFailure(host_->columnLayoutSession,tr("Owned share source changed; retirement needs explicit review: %1").arg(text(error.error.message)));}
  if(erase){it=host_->publishedShares.erase(it);}else{++it;}
 }
 if (!host_->publicationCommand && !host_->publishingShare) {
   pollShareRescan(stop);
   return;
 }
 const auto command = host_->publicationCommand;
 const auto token = command ? command->receiver->get_token() : stop;
 const bool cancelled = token.stop_requested();
 if(!host_->publishingShare){if(cancelled){if(host_->sharingService){host_->sharingService->cancel();}host_->shareReview.reset();host_->publicationCommand.reset();auto p=std::make_shared<ui::PublicationPacket>();p->key=command->key;p->state=ui::PublicationState::Cancelled;p->message=tr("Pending review cancelled; accepted background services are unchanged.");postPublication(p);}return;}
 auto p=std::make_shared<ui::PublicationPacket>();if(command){p->key=command->key;}p->committed=host_->publicationImported;
 try{
  const auto& actual=*host_->publishingShare;const auto descriptor=actual.description();const auto hash=descriptor.hash;const auto active=host_->engine?host_->engine->managedDownloads():std::vector<engine::ManagedDownloadStatus>{};const auto managed=std::ranges::find(active,hash,&engine::ManagedDownloadStatus::hash);
  if(cancelled||(!host_->publicationStopping&&!actual.current(host_->lease,host_->columnLayoutSession))){host_->publicationCancelled=true;host_->publicationStopping=true;host_->publicationRemove=false;static_cast<void>(take(host_->libraryCommand(hash,core::DownloadAction::Stop)));if(host_->engine&&managed!=active.end()&&managed->retained){take(host_->engine->stopManaged(hash));}}
  if(host_->publicationStopping){
   if(managed!=active.end()&&managed->retained){return;}
   if(host_->engine&&managed!=active.end()){static_cast<void>(host_->consumeHistoryCompletions({},true));take(host_->engine->forgetManaged(hash));}
   auto tracker=take(host_->tracker().catalog(host_->lease,host_->columnLayoutSession));
   const auto keyFor=[&](const tracker::TrackerCatalog& value)->std::optional<tracker::TrackerRowKey>{if(!value.saved){return {};}for(const auto& record:value.saved->records){if(record.hash){auto decoded=core::TorrentHash::parse(*record.hash);if(decoded&&*decoded==hash){for(const auto& row:value.rows){if(row.key.sourceIndex==record.sourceIndex){return row.key;}}}}}return {};};
   if(auto row=keyFor(tracker)){tracker=take(host_->tracker().stop(host_->lease,host_->columnLayoutSession,*row,{}));if(host_->publicationRemove){if(auto current=keyFor(tracker)){static_cast<void>(take(host_->tracker().remove(host_->lease,host_->columnLayoutSession,*current,{})));}}}
   host_->publishedShares.erase(hash.hex());
   if(host_->publicationRemove){if(!host_->publicationSelected){throw Failure{{storage::ErrorCode::Conflict,"The original removal selector is unavailable"}};}const auto selected=*host_->publicationSelected;host_->publishingShare.reset();auto removed=take(host_->sharing().remove(host_->lease,host_->columnLayoutSession,selected,host_->publicationShareGeneration,{}));p->committed=removed.truth==sharing::ShareMutationTruth::Committed;p->uncertain=removed.truth==sharing::ShareMutationTruth::Uncertain;p->state=p->uncertain?ui::PublicationState::NeedsReview:ui::PublicationState::Completed;p->message=text(removed.message);if(p->message.isEmpty()){p->message=tr("Share removed. Payload and any stopped library copy are kept.");}}
   else{p->state=ui::PublicationState::Completed;p->message=host_->publicationCancelled?tr("Publication cancelled; any accepted intake remains stopped. Payload is kept."):tr("Owned seeding and tracker hosting stopped. Saved share and payload are kept.");}
  }else{
   if(!host_->engine){throw Failure{{storage::ErrorCode::Unsupported,"The actual seed owner is unavailable"}};}
   const auto verified=host_->engine->validateSharedSeed(host_->lease,actual.metadata(),descriptor.intakeDestination);
   if(!verified){if(managed!=active.end()&&managed->failure){throw Failure{*managed->failure};}if(managed!=active.end()&&(managed->verificationHeld||managed->verifiedSeeding==engine::VerifiedSeedingPhase::Checking||managed->phase==engine::ManagedPhase::Checking)){return;}if(managed!=active.end()&&managed->verifiedSeeding==engine::VerifiedSeedingPhase::Released&&(managed->phase==engine::ManagedPhase::Queued||managed->phase==engine::ManagedPhase::Paused)){
    const bool policyHeld=actualPublicationPolicyHold(*managed);
    if(!policyHeld){const auto now=std::chrono::steady_clock::now();if(!host_->publicationQueueDeadline){host_->publicationQueueDeadline=now+std::chrono::seconds(30);}if(now<*host_->publicationQueueDeadline){return;}}
    host_->publishedShares.insert_or_assign(hash.hex(),std::move(host_->publishingShare));p->backgroundAccepted=true;p->state=policyHeld?ui::PublicationState::Completed:ui::PublicationState::NeedsReview;
    p->message=policyHeld?tr("Saved share admission is held by the actual queue or pause policy and is not hosted. Existing queue/user controls are preserved; Stop Sharing can retire this admission."):tr("The actual seed did not become available within the queue-observation wait. Its saved admission remains under existing queue/user policy and is not hosted. Review or Stop Sharing before retrying.");
   }else{throw Failure{verified.error()};}}
   else{auto catalog=take(host_->tracker().registerShare(host_->lease,host_->columnLayoutSession,actual,*host_->engine,token));p->committed=true;
   std::optional<tracker::TrackerRowKey> target;if(catalog.saved){for(const auto& saved:catalog.saved->records){if(saved.hash){const auto id=core::TorrentHash::parse(*saved.hash);if(id&&*id==hash){for(const auto& row:catalog.rows){if(row.key.sourceIndex==saved.sourceIndex){target=row.key;break;}}}}}}
   if(!target){throw Failure{{storage::ErrorCode::Conflict,"Actual tracker registration returned no matching owned row"}};}static_cast<void>(take(host_->tracker().start(host_->lease,host_->columnLayoutSession,*target,token)));take(engine::announceSharedSeed(*host_->engine,host_->lease,actual.metadata(),descriptor.intakeDestination));host_->publishedShares.insert_or_assign(hash.hex(),std::move(host_->publishingShare));p->backgroundAccepted=true;p->state=ui::PublicationState::Completed;p->message=tr("Actual payload verified and seeding; its owned tracker registration is serving. Page close does not stop publication.");}
  }
 }catch(const Failure& e){p->state=ui::PublicationState::Rejected;p->message=text(e.error.message);if(host_->publishingShare&&host_->engine){static_cast<void>(host_->engine->stopManaged(host_->publishingShare->description().hash));}if(p->committed){p->message=tr("Accepted share/library changes are retained. Publication could not finish: %1").arg(p->message);}notePublicationUncertainty(*p);}
 catch(...){p->state=ui::PublicationState::NeedsReview;p->uncertain=true;p->message=tr("Publication needs review. Accepted data was retained; no automatic retry was made.");}
 host_->publishingShare.reset();host_->publicationCommand.reset();host_->publicationQueueDeadline.reset();host_->shareReview.reset();host_->publicationImported=false;
 if (command) { postPublication(p); }
 else {
   const auto session = host_->columnLayoutSession;
   if (!cancelled) {
     try { host_->finishRescanSeed(); }
     catch (const Failure& error) { reportIdlePollFailure(session, text(error.error.message)); }
   }
   QMetaObject::invokeMethod(this, [this, session, message = p->message] {
     if (!profileClosed_ && session == publishedColumnLayoutSession_) { emit messageReady(message); }
   }, Qt::QueuedConnection);
 }
 if(host_){try{auto snapshot=host_->query({});const auto session=host_->columnLayoutSession;QMetaObject::invokeMethod(this,[this,snapshot=std::move(snapshot),session]{if(!profileClosed_&&publishedColumnLayoutSession_==session){emit snapshotReady(snapshot);}},Qt::QueuedConnection);}catch(...){}}
}
void SessionBridge::closeWorkerPublications(){
 if(!host_){return;}if(host_->publicationCommand&&host_->publicationCommand->receiver){host_->publicationCommand->receiver->request_stop();}host_->publicationCommand.reset();host_->publicationQueueDeadline.reset();host_->publishingShare.reset();host_->publishedShares.clear();host_->retiringShares.clear();host_->rescanSeed.reset();host_->shareReview.reset();
 if(host_->trackerService){const auto closed=host_->trackerService->close();if(!closed.listenerJoined||!closed.connectionsJoined||!closed.leaseReleased){throw Failure{{storage::ErrorCode::Conflict,"Owned tracker has not joined/released; this profile remains retained"}};}if(closed.checkpointFailure){const auto message=text(closed.checkpointFailure->message);const auto session=host_->columnLayoutSession;QMetaObject::invokeMethod(this,[this,message,session]{if(!profileClosed_&&session==publishedColumnLayoutSession_){emit messageReady(tr("Tracker stopped; statistics checkpoint needs review: %1").arg(message));}},Qt::QueuedConnection);}host_->trackerService.reset();}
 if(host_->sharingService){take(host_->sharingService->close());host_->sharingService.reset();}host_->shareCatalog.reset();host_->trackerCatalog.reset();
}
