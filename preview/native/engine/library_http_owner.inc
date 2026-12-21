// Included before the UDP owner: both transports share the same retained
// library/URL response and never attach a torrent or open a payload file.
detail::LibraryHttpTracker libraryHttp;
std::shared_ptr<detail::DormantSeedDemand> dormantSeedDemand;
detail::SubscriptionSeedOwner subscriptionSeeds;
detail::PublicSubscriptionDownload subscriptionDownload;
std::uint64_t subscriptionDownloadSequence=0;
bool watchingPrivateSeeds=false;
bool resumedDormantListener=false;
void refreshDormantListener() {
  if(!session){return;}
  const bool idle=phase==AccountingState::Idle&&managed.empty()&&magnets.empty()&&!registered;
  if(!watchingPrivateSeeds&&!subscriptionSeeds.listening()&&!subscriptionDownload.active()){
    if(std::exchange(resumedDormantListener,false)&&idle){session->pause();}
    return;
  }
  if(idle&&!closingAdmission&&!tagRateProblem&&session->is_paused()){
    session->resume();
    resumedDormantListener=true;
  }
}
using DormantRequest=detail::DormantSeedDemand::Request;
using DormantTransport=detail::DormantSeedDemand::Transport;
static std::optional<std::string> configuredTrackerScope(const std::string& targetScope,const std::string& configuration){
  const auto digest=detail::originalTrackerUrlDigest(targetScope+configuration);
  if(!digest){return std::nullopt;}
  constexpr char hex[]="0123456789abcdef";
  std::string scope;
  scope.reserve(64);
  for(const auto byte:*digest){scope+=hex[byte>>4];scope+=hex[byte&15];}
  return scope;
}
bool dormantTrackerActivation(const SavedMainlineScrapeTarget& target,bool regularAuthority) const {
  return dormantSeedDemand&&regularAuthority&&target.dormantPrivateSeed&&dormantSeedDemand->awaitingTracker(discoveryHash(target.hash));
}
void finishDormantTracker(const core::TorrentHash& hash,DormantRequest request,std::string_view key={},std::int64_t stamp=0){
  if(dormantSeedDemand&&hash.bytes().size()==20){dormantSeedDemand->finishTracker(discoveryHash(hash),request,key,stamp);}
}
std::int64_t dormantTrackerStamp(const core::QueueTrackerTerminal& terminal,std::int64_t stamp){
  return terminal.kind==core::QueueTrackerTerminalKind::Scrape&&terminal.comparable
      &&terminal.complete>=0&&terminal.incomplete>0&&terminal.downloaded>=-1?stamp:0;
}
// Independent same-OFD ownership outlives an optional Mainline service close.
// It is released after all HTTP work and the torrent session have joined.
std::shared_ptr<const storage::ProfileLease> regularTrackerLease;
void releaseRegularTrackerLease()noexcept {
  if(mainlineLease==regularTrackerLease.get()){mainlineLease=nullptr;}
  regularTrackerLease.reset();
}
std::map<std::string,std::int64_t> libraryHttpObservedWall,libraryHttpObservedNanos;
void observeLibraryHttpTime(const std::string& key,const core::QueueTrackerTerminal& terminal,std::int64_t stamp){
  const auto old=libraryHttpObservedNanos.find(key);
  if(old==libraryHttpObservedNanos.end()||stamp>old->second){
    libraryHttpObservedNanos.insert_or_assign(key,stamp);libraryHttpObservedWall.insert_or_assign(key,terminal.observedWallMillis);}
}
std::vector<LibraryTrackerResponse> regularTrackerViews;
bool regularTrackerRefreshKnown=true;
std::set<std::string> stoppedPublishUnavailable;
struct StoppedPublishObservation {
  LibraryTrackerResponse view;
  std::string responseKey;
  std::optional<core::QueueTrackerScrapeStatistics> statistics{};
};
std::vector<StoppedPublishObservation> stoppedPublishViews;
struct DormantTrackerReceipt {
  std::string key, scope;
  std::int64_t stamp, wallMillis;
  bool operator==(const DormantTrackerReceipt&) const = default;
};
std::map<std::string,DormantTrackerReceipt> dormantTrackerReceipts;
const DormantTrackerReceipt* confirmedDormantTracker(const core::TorrentHash& hash) const {
  if(!dormantSeedDemand||hash.bytes().size()!=20||!libraryRegularTrackerMode()||!networkBinding
      ||!network||network->proxy.kind!=NetworkProxyKind::None||mainlineScrapes.revoked(hash)||!libraryUdpUnadmitted(hash)){return nullptr;}
  const auto receipt=dormantTrackerReceipts.find(hash.hex());
  return receipt!=dormantTrackerReceipts.end()
      &&dormantSeedDemand->confirmed(discoveryHash(hash),receipt->second.key,receipt->second.stamp,receipt->second.scope)?&receipt->second:nullptr;
}
bool usableSavedTrackerSwarm(const LibraryTrackerResponse& row) const {
  return !row.admission && row.response.type==core::QueueOriginalScrapeType::Success
      && row.response.content && row.response.content->seeds>=0 && row.response.content->peers>=0
      && row.observedWallMillis>0 && !mainlineScrapes.revoked(row.hash) && libraryUdpUnadmitted(row.hash);
}
std::optional<SavedTrackerSwarm> savedAzureusSwarm(const std::string& key) const {
  const auto scrape=azureusScrapes.find(key);
  const auto ticket=azureusTickets.find(key);
  if(scrape==azureusScrapes.end()||scrape->second.completedSeconds<=0||ticket==azureusTickets.end()||
      !ticket->second.scrapeOnly||!libraryUdpUnadmitted(ticket->second.hash)||!azureusSources||
      !networkBinding||!networkBindingCurrent(*networkBinding)){return {};}
  const auto allowed=azureusSources->check(ticket->second);
  if(!allowed||!*allowed){return {};}
  const auto& counts=scrape->second;
  return SavedTrackerSwarm{{counts.seeders,counts.leechers,true,true},counts.completedSeconds*1000,false,false,true};
}
std::optional<std::string> savedTrackerAggregate(const core::TorrentHash& hash) const {
  const LibraryTrackerResponse* latest=nullptr;
  for(const auto& row:regularTrackerViews){
    if(row.hash==hash && (!latest||row.observedWallMillis>latest->observedWallMillis) && usableSavedTrackerSwarm(row)){
      latest=&row;
    }
  }
  const auto encode=[](std::int64_t observed,std::int32_t seeds,std::int32_t peers){
    return std::to_string(observed/60000)+","+std::to_string(seeds)+","+std::to_string(peers);
  };
  // Restore the same observation used to select a deferred seed.
  if(latest){
    const auto& counts=*latest->response.content;
    return encode(latest->observedWallMillis,counts.seeds,counts.peers);
  }
  if(mainline&&network&&network->dht&&libraryUdpUnadmitted(hash)){
    const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if(const auto estimate=mainlineScrapes.queuedTrackerlessEstimate(hash,now)){
      return encode(estimate->startedWallMillis,estimate->counts.seeds,estimate->counts.peers);
    }
  }
  if(const auto source=savedAzureusSwarm(hash.hex())){
    return encode(source->observedWallMillis,source->swarm.seeds,source->swarm.peers);
  }
  return std::nullopt;
}
Clock::time_point regularTrackerRefresh{};
bool libraryHttpRegularMode()const noexcept {
  return network&&network->mode==NetworkMode::Normal&&network->httpTrackers
      &&(network->proxy.kind==NetworkProxyKind::None||(network->proxy.kind==NetworkProxyKind::Socks5&&network->proxy.trackers));
}
bool libraryUdpRegularMode()const noexcept {
  return network&&network->mode==NetworkMode::Normal&&network->udpTrackers&&network->proxy.kind==NetworkProxyKind::None;
}
bool libraryRegularTrackerMode()const noexcept {return libraryHttpRegularMode()||libraryUdpRegularMode();}
bool dormantSeedWatchAvailable() const noexcept {
  return !registered && !tagRateProblem && session && queuePolicy && queuePolicy->lightSeedingEnabled &&
      queuePolicy->reservedLightSeedSlots > 0 && network && network->proxy.kind == NetworkProxyKind::None &&
      network->context == NetworkPolicyContext::ExistingLibraryPublic && libraryRegularTrackerMode();
}
// Current normal admissions are borrowed for metadata authentication only.
// Their actual ring is the sole LT terminal producer; no status sampling or
// hidden handle is introduced by this regular HTTP consumer.
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error> regularTrackerTargets(SavedTrackerPurpose purpose,std::vector<std::string>* inventory=nullptr,const core::TorrentHash* onlyHash=nullptr,bool* stoppedPublicationKnown=nullptr){
  std::vector<ManagedMainlineScrapeObservation> active;
  for(const auto& [key,entry]:managed){(void)key;const auto& value=*entry;
    if(!sameMainlineProfileLease()||!value.token||!value.status.admission||value.token->number!=value.status.admission
        ||value.storage.identity().originalKey!=value.status.hash||!value.status.retained||!value.status.checked||value.status.failure
        ||value.stop||value.removing||value.manualPaused||value.policyHeld||value.status.verificationHeld||value.seedIntent||value.allocationIntent
        ||!value.handle.is_valid()||!value.trackerResponse||!value.trackerResponse->sole()||value.trackerResponse->admission!=value.status.admission
        ||!value.trackerResponse->installed.load(std::memory_order_acquire)||value.trackerResponse->lost.load(std::memory_order_acquire)
        ||(value.status.phase!=ManagedPhase::Downloading&&value.status.phase!=ManagedPhase::Seeding)){continue;}
    const auto handle=managedByHandle.find(value.handle);if(handle==managedByHandle.end()||handle->second!=&value){continue;}
    active.push_back({&value.storage,value.status.admission,value.status.complete});
  }
  auto targets=readCurrentMainlineScrapeTargets(*mainlineLease,active,true,inventory,purpose,onlyHash,&savedTrackerMetadata,stoppedPublicationKnown);
  if(!targets){return targets;}
  // The live Mainline path keeps its existing scope/producer. Only genuine
  // permission-excluded rows, or a policy with no Mainline service, enter this
  // independent regular path. An error cannot be interpreted as no owner.
  if(mainline&&network&&network->dht&&network->proxy.kind==NetworkProxyKind::None){
    auto owned=readCurrentMainlineScrapeTargets(*mainlineLease,active,true,nullptr,SavedTrackerPurpose::MainlineBackup,onlyHash,&savedTrackerMetadata);if(!owned){return std::unexpected(owned.error());}
    if(!owned->empty()&&!targets->empty()){
      std::set<std::pair<std::string,std::uint64_t>> owners;
      for(const auto& item:*owned){owners.emplace(item.hash.hex(),item.admission);}
      std::erase_if(*targets,[&](const auto& target){
        return owners.contains({target.hash.hex(),target.admission});
      });
    }
  }
  return targets;
}
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error> regularTierTargets(std::vector<std::string>* inventory=nullptr,const core::TorrentHash* onlyHash=nullptr){
  auto targets=regularTrackerTargets(SavedTrackerPurpose::RegularSavedTiers,inventory,onlyHash);if(!targets){return targets;}
  std::erase_if(*targets,[&](const auto& target){
    if(target.admission||target.configuredTrackers.size()<2||target.configuredTrackers.size()>8){return true;}
    bool udp=false;
    for(const auto& member:target.configuredTrackers){
      if(member.url.starts_with("udp://")){
        udp=true;if(!libraryUdpRegularMode()||!networkBinding||!detail::libraryUdpRoute(networkBinding->effective,member.url,true)){return true;}
      }else if(!libraryHttpRegularMode()||!networkBinding||!detail::libraryHttpRoute(networkBinding->effective,member.url)){return true;}
    }
    return !udp; // Existing HTTP-only tier authority keeps its original scope.
  });return targets;
}
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error> regularHttpTargets(std::vector<std::string>* inventory=nullptr,bool includeTiers=true,const core::TorrentHash* onlyHash=nullptr,bool* stoppedPublicationKnown=nullptr){
  auto targets=regularTrackerTargets(SavedTrackerPurpose::RegularHttp,inventory,onlyHash,stoppedPublicationKnown);if(!targets){return targets;}
  // This transport owns HTTP(S), never silently tries a mixed UDP tier.
  std::erase_if(*targets,[](const auto& target){const auto http=[](const auto& url){return url.starts_with("http://")||url.starts_with("https://");};
    return !http(target.configuredTracker)||std::ranges::any_of(target.configuredTrackers,[&](const auto& item){return !http(item.url);});});
  if(includeTiers){auto tiers=regularTierTargets(nullptr,onlyHash);if(!tiers){return tiers;}
    for(auto& group:*tiers){if(std::ranges::any_of(group.configuredTrackers,[](const auto& member){return member.url.starts_with("http://")||member.url.starts_with("https://");})){targets->push_back(std::move(group));}}}
  return targets;
}
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error> regularUdpTargets(std::vector<std::string>* inventory=nullptr,bool includeTiers=true,const core::TorrentHash* onlyHash=nullptr,bool* stoppedPublicationKnown=nullptr){
  auto targets=regularTrackerTargets(SavedTrackerPurpose::RegularUdp,inventory,onlyHash,stoppedPublicationKnown);if(!targets){return targets;}
  // A single UDP URL retains its original regular scope; saved tiers are separate.
  std::erase_if(*targets,[](const auto& target){return !target.configuredTrackers.empty()||!target.configuredTracker.starts_with("udp://");});
  if(includeTiers){auto tiers=regularTierTargets(nullptr,onlyHash);if(!tiers){return tiers;}targets->insert(targets->end(),std::make_move_iterator(tiers->begin()),std::make_move_iterator(tiers->end()));}
  return targets;
}
std::expected<std::vector<SavedMainlineScrapeTarget>,storage::Error> regularTrackerTargets(std::vector<std::string>* inventory=nullptr,const core::TorrentHash* onlyHash=nullptr,bool* stoppedPublicationKnown=nullptr){
  std::vector<SavedMainlineScrapeTarget> result;
  if(libraryHttpRegularMode()){auto rows=regularHttpTargets(inventory,false,onlyHash,stoppedPublicationKnown);if(!rows){return rows;}result=std::move(*rows);}
  if(libraryUdpRegularMode()){auto rows=regularUdpTargets(inventory,false,onlyHash,stoppedPublicationKnown);if(!rows){return rows;}result.insert(result.end(),std::make_move_iterator(rows->begin()),std::make_move_iterator(rows->end()));}
  if(libraryUdpRegularMode()){auto tiers=regularTierTargets(inventory,onlyHash);if(!tiers){return tiers;}result.insert(result.end(),std::make_move_iterator(tiers->begin()),std::make_move_iterator(tiers->end()));}
  return result;
}

static RpcTrackerScrape rpcScrapeStatistics(const core::QueueTrackerScrapeStatistics& stats,
    const auto& counts) {
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
  const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  const auto next = now >= 0 && wall >= 0 && stats.nextRegularMillis >= now
      ? wall / 1000 + (stats.nextRegularMillis - now) / 1000 : 0;
  return {stats.observedWallMillis / 1000, next, counts.seeds, counts.peers, stats.downloaded, stats.failed};
}

bool trackerRouteAvailable(const storage::ProfileLease& lease, std::string_view url) {
  const auto& binding = networkBinding->effective;
  if (url.starts_with("udp://")) {
    return libraryUdpRegularMode() && detail::libraryUdpRoute(binding, url, true) &&
        detail::libraryUdpConfiguration(lease, &binding);
  }
  if (!libraryHttpRegularMode()) { return false; }
  const auto route = detail::libraryHttpRoute(binding, url);
  return route && detail::libraryHttpConfiguration(lease, route->scrape.scheme() == "https", nullptr, &binding);
}

// Java's scraper retains the last response after the host stops publishing.
// This lookup never registers a request or changes tracker selection.
void collectTrackerHistory(const storage::ProfileLease& lease, const core::TorrentHash& hash,
    RpcTrackerScrapes& scrapes) {
  const auto prefix = hash.hex() + ":";
  // A newly attached observer may have no response yet. Avoid reading the
  // library again until at least one URL has usable history.
  auto first = trackerResponses.lower_bound(prefix);
  while (first != trackerResponses.end() && first->first.starts_with(prefix) &&
      !first->second->settledScrapeStatistics()) { ++first; }
  if (first == trackerResponses.end() || !first->first.starts_with(prefix) ||
      !mainlineLease || !lease.sharesOwnership(*mainlineLease) || !networkBinding ||
      !networkBindingCurrent(*networkBinding)) { return; }
  const auto targets = readCurrentMainlineScrapeTargets(lease, {}, true, nullptr, SavedTrackerPurpose::History, &hash);
  if (!targets || targets->size() != 1) { return; }
  const auto collect = [&](const std::string& url, const std::string& key) {
    const auto response = trackerResponses.find(key);
    if (response == trackerResponses.end()) { return; }
    const auto stats = response->second->settledScrapeStatistics();
    const auto content = response->second->response().content;
    if (!stats || stats->observedWallMillis <= 0 || !content) { return; }
    if (stats->fromAnnounce) {
      if (!detail::announceHistoryAllowed(lease, networkBinding->effective, url, mixedNetworks)) { return; }
    } else if (!trackerRouteAvailable(lease, url)) { return; }
    scrapes.try_emplace(existingTrackerRuntimeUrl(url), rpcScrapeStatistics(*stats, *content));
  };
  const auto& target = targets->front();
  if (target.configuredTrackers.empty()) { collect(target.configuredTracker, target.trackerResponseKey); }
  for (const auto& member : target.configuredTrackers) { collect(member.url, member.responseKey); }
}

std::expected<bool, storage::Error> dormantIncomingReady(
    const storage::ProfileLease& lease, const core::TorrentHash& hash) {
  if (!watchingPrivateSeeds || !dormantSeedDemand || !dormantSeedWatchAvailable() ||
      hash.bytes().size() != 20 || !libraryUdpUnadmitted(hash) || mainlineScrapes.revoked(hash) ||
      !dormantSeedDemand->watches(discoveryHash(hash)) || !mainlineLease || !lease.sharesOwnership(*mainlineLease) ||
      !networkBinding || !networkBindingCurrent(*networkBinding)) { return false; }

  const auto& binding = networkBinding->effective;
  if ((!binding.incomingTcp && !binding.incomingUtp) || !session->listen_port() || session->is_paused()) {
    return false;
  }

  // The targeted read revalidates the saved queue entry and tracker authority
  // before reporting the watch, including changes since it was installed.
  const auto targets = regularTrackerTargets(nullptr, &hash);
  if (!targets) { return std::unexpected(targets.error()); }
  const auto hasRoute = [&](std::string_view url) { return trackerRouteAvailable(lease, url); };
  return std::ranges::any_of(*targets, [&](const auto& target) {
    if (target.hash != hash || target.admission || !target.dormantPrivateSeed) { return false; }
    if (target.configuredTrackers.empty()) { return hasRoute(target.configuredTracker); }
    return std::ranges::any_of(target.configuredTrackers, [&](const auto& member) { return hasRoute(member.url); });
  });
}

bool libraryHttpAdmissionCurrent(const SavedMainlineScrapeTarget& target)const noexcept{
  if(!target.admission){return libraryUdpUnadmitted(target.hash);}
  const auto found=managed.find(target.hash.hex());if(found==managed.end()){return false;}const auto& value=*found->second;
  const auto response=trackerResponses.find(target.trackerResponseKey);
  return value.token&&value.token->number==target.admission&&value.status.admission==target.admission&&value.status.retained&&value.status.checked
      &&!value.status.failure&&!value.stop&&!value.removing&&!value.manualPaused&&!value.policyHeld&&!value.status.verificationHeld
      &&!value.seedIntent&&!value.allocationIntent&&value.handle.is_valid()&&value.trackerResponse&&value.trackerResponse->sole()
      &&value.trackerResponse->admission==target.admission&&value.trackerResponse->installed.load(std::memory_order_acquire)
      &&!value.trackerResponse->lost.load(std::memory_order_acquire)&&response!=trackerResponses.end()&&value.trackerResponse->response==response->second
      &&(value.status.phase==ManagedPhase::Downloading||value.status.phase==ManagedPhase::Seeding);
}
// No transport is invoked: this source proof enables passive counts for the
// sole original BT helper only. General active helper selection remains absent.
void refreshActiveUdpTrackerCounts(){
  for(auto& [key,value]:managed){(void)key;value->activeUdpTrackerScope.reset();}
  if(!libraryUdpRegularMode()||!mainlineLease||!networkBinding||!networkBindingCurrent(*networkBinding)){return;}
  const auto config=detail::libraryUdpConfiguration(*mainlineLease,&networkBinding->effective);if(!config){return;}
  std::vector<ManagedMainlineScrapeObservation> active;
  for(const auto& [key,entry]:managed){(void)key;const auto& value=*entry;
    if(!sameMainlineProfileLease()||!value.token||value.token->number!=value.status.admission||!value.status.admission
        ||!value.status.retained||!value.status.checked||value.status.failure||value.stop||value.removing||value.manualPaused||value.policyHeld
        ||value.status.verificationHeld||value.seedIntent||value.allocationIntent||!value.handle.is_valid()||!value.trackerResponse
        ||value.trackerResponse->sole()||value.trackerResponse->admission!=value.status.admission
        ||(value.status.phase!=ManagedPhase::Downloading&&value.status.phase!=ManagedPhase::Seeding)){continue;}
    const auto handle=managedByHandle.find(value.handle);if(handle==managedByHandle.end()||handle->second!=&value){continue;}
    active.push_back({&value.storage,value.status.admission,value.status.complete});
  }
  if (active.empty()) { return; }
  auto targets=readCurrentMainlineScrapeTargets(*mainlineLease,active,true,nullptr,SavedTrackerPurpose::ActiveSingleUdpTier,nullptr,&savedTrackerMetadata);if(!targets){return;}
  for(const auto& target:*targets){
    if(!target.admission||mainlineScrapes.revoked(target.hash)
        ||std::ranges::any_of(target.configuredTrackers,[&](const auto& member){return !detail::libraryUdpRoute(networkBinding->effective,member.url,true);})){continue;}
    const auto at=managed.find(target.hash.hex());if(at==managed.end()){continue;}auto& value=*at->second;
    if(value.status.admission!=target.admission||!value.trackerResponse||!value.trackerResponse->drain()){continue;}
    value.activeUdpTrackerScope=target.scope+*config;
  }
}
std::uint64_t libraryHttpNonce=0;
struct TrackerRemovalScrape {
  detail::LibraryHttpTracker::Request request;
  std::string reason;
  bool completedAtReceipt=false;
};
std::optional<TrackerRemovalScrape> trackerRemovalScrape;
void cancelLibraryHttp(const core::TorrentHash* hash=nullptr,bool onlyMainline=false) noexcept {
  const auto matches=[&](const detail::LibraryHttpTracker::Request& request){
    return (!hash||request.hash==*hash)&&(!onlyMainline||!request.regularAuthority);
  };
  if(trackerRemovalScrape&&matches(trackerRemovalScrape->request)){trackerRemovalScrape.reset();}
  for(auto& [key,value]:managed){
    (void)key;
    if(value->trackerRemovalHttpRequest&&matches(*value->trackerRemovalHttpRequest)){
      value->trackerRemovalHttpRequest.reset();
    }
  }
  if(const auto* request=libraryHttp.active();request&&matches(*request)){
    finishDormantTracker(request->hash,{DormantTransport::Http,request->nonce});
    const auto row=trackerResponses.find(request->responseKey);if(row!=trackerResponses.end()){row->second->cancelRequest();}libraryHttp.cancel();
  }
}
bool libraryHttpAuthorise(const detail::LibraryHttpTracker::Request& request) noexcept {
  try{
    if(!mainlineLease||!networkBinding||!network||network->mode!=NetworkMode::Normal||!network->httpTrackers
        ||(request.regularAuthority?!libraryHttpRegularMode():(!mainline||!network->dht||network->proxy.kind!=NetworkProxyKind::None))||!networkBindingCurrent(*networkBinding)
        ||(!request.publishedStopped&&mainlineScrapes.revoked(request.hash))){return false;}
    auto fresh=request.regularAuthority?regularHttpTargets(nullptr,true,&request.hash):readCurrentMainlineScrapeTargets(*mainlineLease,{},true,nullptr,SavedTrackerPurpose::MainlineBackup,&request.hash,&savedTrackerMetadata);if(!fresh){return false;}
    const auto row=std::ranges::find(*fresh,request.hash,&SavedMainlineScrapeTarget::hash);
    const auto target=row==fresh->end()?std::nullopt:selectConfiguredMainlineTracker(*row,request.responseKey);
    if(!target||target->publishedStopped!=request.publishedStopped||!libraryHttpAdmissionCurrent(*target)||target->scope!=request.scope
        ||(request.removalAdmission&&(target->admission!=request.removalAdmission||!target->configuredTrackers.empty()))){return false;}
    const auto route=detail::libraryHttpRoute(networkBinding->effective,target->configuredTracker);
    const auto config=detail::libraryHttpConfiguration(*mainlineLease,route&&route->scrape.scheme()=="https",nullptr,&networkBinding->effective);
    return route&&config&&detail::libraryHttpRouteScope(*route,config->scope)==request.configuration;
  }catch(...){return false;}
}
Managed* currentTrackerRemovalScrape(const detail::LibraryHttpTracker::Request& request){
  const auto found=managed.find(request.hash.hex());
  if(found==managed.end()){return nullptr;}
  auto& value=*found->second;
  return value.status.admission==request.removalAdmission&&libraryHttpAuthorise(request)?&value:nullptr;
}
bool trackerRemovalScrapeUninterrupted(const Managed& value,const detail::LibraryHttpTracker::Request& request)const noexcept {
  return trackerOutcomeGapSequence!=UINT64_MAX&&trackerOutcomeGapSequence==request.removalGapAtDispatch
      &&value.trackerOutcomeSequence==request.removalOutcomeAtDispatch;
}
void publishTrackerRemovalScrape(){
  if(auto pending=std::exchange(trackerRemovalScrape,std::nullopt)){
    auto* value=currentTrackerRemovalScrape(pending->request);
    if(value&&trackerRemovalScrapeUninterrupted(*value,pending->request)){
      recordTrackerRemovalOutcome(*value,pending->reason,pending->completedAtReceipt,std::move(pending->request));
    }
  }
}
void observeTrackerRemovalScrape(detail::LibraryHttpTracker::Result& scrape,bool countResponseAccepted){
  if(!scrape.request.removalAdmission||(!scrape.terminal.comparable&&!scrape.failureReason)){return;}
  auto* value=currentTrackerRemovalScrape(scrape.request);
  if(!value){return;}
  using Order=detail::TrackerRemovalOutcomeOrder;
  const auto collectedSdkNanos=std::chrono::duration_cast<std::chrono::nanoseconds>(lt::clock_type::now().time_since_epoch()).count();
  const auto order=orderTrackerRemovalOutcome(*value,scrape.observedSdkNanos,collectedSdkNanos);
  if(order==Order::Older){return;}
  const bool canArm=order==Order::Current&&countResponseAccepted&&trackerRemovalScrapeUninterrupted(*value,scrape.request)
      &&scrape.failureReason&&!scrape.failureReason->empty();
  // A current explicit result clears cached removal even after an alert gap
  // or a superseding statistics update. Only an uninterrupted refusal can arm it.
  recordTrackerRemovalOutcome(*value,{});
  if(canArm){
    // Wait for a new SDK alert collection before publishing the refusal.
    scrape.request.removalOutcomeAtDispatch=value->trackerOutcomeSequence;
    trackerRemovalScrape.emplace(TrackerRemovalScrape{
        std::move(scrape.request),std::move(*scrape.failureReason),trackerRemovalComplete(*value)});
  }
}
std::expected<std::optional<QByteArray>,storage::Error> libraryHttpAuthenticate(
    const detail::LibraryHttpTracker::Request& request,const detail::LibraryHttpRoute& challenged,const QByteArray& realm){
  const auto changed=[](){return std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Saved tracker authentication source changed"});};
  try{
    if(!libraryHttpAuthorise(request)){return changed();}
    auto targets=request.regularAuthority?regularHttpTargets(nullptr,true,&request.hash):readCurrentMainlineScrapeTargets(*mainlineLease,{},true,nullptr,SavedTrackerPurpose::MainlineBackup,&request.hash,&savedTrackerMetadata);if(!targets){return changed();}
    const auto row=std::ranges::find(*targets,request.hash,&SavedMainlineScrapeTarget::hash);
    const auto target=row==targets->end()?std::nullopt:selectConfiguredMainlineTracker(*row,request.responseKey);
    if(!target||target->publishedStopped!=request.publishedStopped||!libraryHttpAdmissionCurrent(*target)||target->scope!=request.scope){return changed();}
    const auto base=detail::libraryHttpRoute(networkBinding->effective,target->configuredTracker);if(!base){return changed();}
    std::optional<storage::ConfigFile> snapshot;
    auto config=detail::libraryHttpConfiguration(*mainlineLease,base->scrape.scheme()=="https",&snapshot,&networkBinding->effective);
    if(!config||detail::libraryHttpRouteScope(*base,config->scope)!=request.configuration){return changed();}
    auto credential=detail::libraryHttpSavedBasic(snapshot?&snapshot->document():nullptr,challenged,realm);
    if(!libraryHttpAuthorise(request)){return changed();}return credential;
  }catch(...){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Saved tracker authentication is unavailable"});}
}
void advanceLibraryHttp(Clock::time_point now){
  if(!libraryHttp.active()){return;}const auto responseKey=libraryHttp.active()->responseKey;
  const auto hash=libraryHttp.active()->hash;
  const DormantRequest request{DormantTransport::Http,libraryHttp.active()->nonce};
  const auto millis=std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  const auto wall=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto result=libraryHttp.poll(millis,wall,[&](const auto& request){return libraryHttpAuthorise(request);},
      [&](const auto& request,const auto& route,const auto& realm){return libraryHttpAuthenticate(request,route,realm);});
  const auto response=trackerResponses.find(responseKey);
  if(!result){if(response!=trackerResponses.end()){response->second->cancelRequest();}finishDormantTracker(hash,request);libraryHttp.cancel();mainlineScrapeFailure=result.error();return;}
  if(*result){
    auto& scrape=**result;
    std::int64_t stamp=0;
    bool accepted=false;
    if(response!=trackerResponses.end()){
      accepted=response->second->observeChronological(scrape.terminal,scrape.observedNanos);
      response->second->cancelRequest(); // This exact Qt operation settled even if a newer producer already won.
      if(accepted&&(scrape.terminal.comparable||scrape.terminal.definitiveFailure)){
        observeLibraryHttpTime(responseKey,scrape.terminal,scrape.observedNanos);
        stamp=dormantTrackerStamp(scrape.terminal,scrape.observedNanos);
      }
    }
    observeTrackerRemovalScrape(scrape,accepted);
    finishDormantTracker(hash,request,responseKey,stamp);
  }
  else if(!libraryHttp.active()){if(response!=trackerResponses.end()){response->second->cancelRequest();}finishDormantTracker(hash,request);}
}
bool prepareLibraryHttp(SavedMainlineScrapeTarget& target,std::int64_t now,bool& pendingEligibility,
    bool regularPoll=false,bool dispatch=true,bool regularAuthority=false,bool* configurationFailed=nullptr){
  pendingEligibility=false;
  if(!mainlineLease||!networkBinding||!network||!network->httpTrackers||!networkBindingCurrent(*networkBinding)||!libraryHttpAdmissionCurrent(target)){return false;}
  const auto route=detail::libraryHttpRoute(networkBinding->effective,target.configuredTracker);if(!route){return false;}
  const auto config=detail::libraryHttpConfiguration(*mainlineLease,route&&route->scrape.scheme()=="https",nullptr,&networkBinding->effective);
  if(!config){if(configurationFailed){*configurationFailed=true;}return false;}
  const auto configuration=detail::libraryHttpRouteScope(*route,config->scope);
  auto scope=configuredTrackerScope(target.scope,configuration);
  if(!scope){return false;}
  auto found=trackerResponses.find(target.trackerResponseKey);
  if(found==trackerResponses.end()){
    if(trackerResponses.size()>=MaximumSavedTrackerResponses){return false;}
    found=trackerResponses.emplace(target.trackerResponseKey,std::make_shared<core::QueueOriginalTrackerResponse>()).first;
  }
  // An accepted refusal needs the next SDK alert collection before another
  // HTTP operation can produce a removal decision for a different admission.
  if(dispatch&&!trackerRemovalScrape&&!libraryHttp.active()&&!libraryUdp.active()&&(regularPoll?
      found->second->regularPollDue(now,dormantTrackerActivation(target,regularAuthority)):found->second->regularDue(now))){
    if(libraryHttpNonce==UINT64_MAX){return false;}
    detail::LibraryHttpTracker::Request request{target.hash,target.trackerResponseKey,target.scope,configuration,
        ++libraryHttpNonce,regularAuthority,target.publishedStopped};
    if(regularAuthority&&target.admission&&!target.publishedStopped&&target.configuredTrackers.empty()){
      const auto owner=managed.find(target.hash.hex());
      if(owner!=managed.end()&&owner->second->status.admission==target.admission){
        request.removalAdmission=target.admission;
        request.removalOutcomeAtDispatch=owner->second->trackerOutcomeSequence;
        request.removalGapAtDispatch=trackerOutcomeGapSequence;
        request.removalDispatchedSdkNanos=std::chrono::duration_cast<std::chrono::nanoseconds>(
            lt::clock_type::now().time_since_epoch()).count();
      }
    }
    const auto wall=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const DormantRequest dormantRequest{DormantTransport::Http,request.nonce};
    if(dormantSeedDemand&&regularAuthority&&target.dormantPrivateSeed){
      dormantSeedDemand->beginTracker(discoveryHash(target.hash),dormantRequest,*scope);
    }
    auto started=libraryHttp.start(std::move(request),*route,now,wall,config->singleOnly,config->trustAnchors);
    if(!started){finishDormantTracker(target.hash,dormantRequest);mainlineScrapeFailure=started.error();return false;}found->second->requested();
  }
  if(const auto* request=libraryHttp.active();request&&request->hash==target.hash&&request->responseKey==target.trackerResponseKey&&request->scope==target.scope&&request->configuration==configuration){pendingEligibility=found->second->eligibleDuringOwnedRequest();}
  target.scope=std::move(*scope);return true;
}
