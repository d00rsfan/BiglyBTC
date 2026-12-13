// This code is compiled in the actual PersistentSession translation unit.
namespace {
void sampleRpcTrackerCounts(const lt::torrent_handle& handle, RpcTrackerAnnounces& announces) {
  if (std::ranges::none_of(announces, [](const auto& entry) { return entry.second.protocol != 0; })) {
    return;
  }
  const auto sdkNow = lt::clock_type::now().time_since_epoch();
  const auto sdkNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(sdkNow).count();
  const auto sdkSeconds = std::chrono::duration_cast<std::chrono::seconds>(sdkNow).count();
  const auto wallMillis = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  if (wallMillis < 0 || sdkNanos < 0) { return; }
  for (auto& [url, observed] : announces) {
    (void)url;
    if (observed.completedNanos <= 0 || observed.completedNanos > sdkNanos) { continue; }
    const auto ageMillis = (sdkNanos - observed.completedNanos) / 1000000;
    if (ageMillis <= wallMillis) { observed.completedSeconds = (wallMillis - ageMillis) / 1000; }
  }
  for (const auto& tracker : handle.trackers()) {
    const auto found = announces.find(tracker.url);
    if (found == announces.end() || !found->second.protocol) { continue; }
    auto& observed = found->second;
    const auto endpoint = std::ranges::find_if(tracker.endpoints, [&](const auto& item) {
      return item.enabled && item.local_endpoint.port() == observed.localPort &&
          item.local_endpoint.address().to_string() == observed.localAddress;
    });
    if (endpoint == tracker.endpoints.end()) { continue; }
    const auto version = observed.protocol == 1 ? lt::protocol_version::V1 : lt::protocol_version::V2;
    const auto& facts = endpoint->info_hashes[version];
    observed.leechers = facts.scrape_incomplete;
    observed.seeders = facts.scrape_complete;
    observed.downloaded = facts.scrape_downloaded;
    if (facts.next_announce != (lt::time_point32::min)()) {
      const auto countdown = static_cast<std::int64_t>(facts.next_announce.time_since_epoch().count()) - sdkSeconds;
      if (countdown >= 0) { observed.nextSeconds = wallMillis / 1000 + countdown; }
    }
  }
}

std::optional<std::int64_t> verifiedWantedPieceBytes(const compat::OriginalLayout& layout,
    std::span<const compat::FilePolicy> policy, std::span<const std::uint8_t> verified) {
  const auto length = layout.pieceLength;
  if (length <= 0 || layout.bytes <= 0 || policy.size() != layout.files.size() ||
      static_cast<std::size_t>((layout.bytes - 1) / length + 1) != verified.size()) {
    return std::nullopt;
  }
  std::int64_t countedThrough = -1;
  std::int64_t result = 0;
  for (std::size_t index = 0; index < layout.files.size(); ++index) {
    const auto& file = layout.files[index];
    if (policy[index].skipped) { continue; }
    // The original piece map can contain an empty file. Its separate
    // last-piece builder includes trailing empty files for multi-piece torrents.
    if (file.bytes == 0 && file.offset == layout.bytes && verified.size() == 1) { continue; }
    const auto first = std::min(file.offset, layout.bytes - 1) / length;
    const auto last = file.bytes == 0 ? first : (file.offset + file.bytes - 1) / length;
    for (auto piece = std::max(countedThrough + 1, first); piece <= last; ++piece) {
      if (verified[static_cast<std::size_t>(piece)]) {
        result += std::min(length, layout.bytes - piece * length);
      }
    }
    countedThrough = std::max(countedThrough, last);
  }
  return result;
}
} // namespace

std::expected<CurrentTorrentDetails,storage::Error> detail::PersistentCall::queryCurrentTorrent(
    const PersistentSession& owner,const storage::ProfileLease& lease,const core::TorrentHash& hash,
    CurrentTorrentFileQuery query){
  try{
    auto& impl=*owner.impl_;
    detail::require(impl.onWorker(),"File details require the owning worker",storage::ErrorCode::Conflict);
    detail::require(!impl.closed&&!impl.poisoned&&!impl.closingAdmission&&!impl.call,"File-details owner is closing or unavailable",storage::ErrorCode::Conflict);
    const auto profile = storage::detail::stateStamp(lease.directoryHandle());
    detail::require(lease.valid() && profile && profile->directory,"File details require a valid held profile",storage::ErrorCode::UnsafePath);
    detail::require(!impl.profileBound||(profile->device==impl.profileDevice&&profile->inode==impl.profileInode),"File details cannot cross owner profiles",storage::ErrorCode::Conflict);
    detail::require(!impl.managedLease||lease.sharesOwnership(*impl.managedLease),"File-details profile ownership changed",storage::ErrorCode::Conflict);
    const auto key = hash.hex();
    const auto found = impl.managed.find(key);
    const bool retained = found != impl.managed.end() && found->second->status.retained;
    const auto* retainedMember = retained ? found->second.get() : nullptr;
    const bool announceHistory = query.storedTrackers &&
        ((retainedMember && retainedMember->mainlineAnnounce) || impl.mainlineHistory.contains(hash));
    auto saved = engine::queryTorrent(lease, hash,
        {query.fileStatistics && !retained, query.rateLimits && !retained, query.restoredCompletion && !retained,
         query.storedTrackers, query.fileNames, query.fileRowsLimit, query.fileMetadata, query.fileWanted && !retained,
         query.metadataFileProgress, query.absoluteFilePaths, announceHistory, impl.network && impl.network->pluginPeers});
    if (!saved) { return std::unexpected(saved.error()); }
    if (!impl.network || !impl.network->webSeeds) { saved->rpcWebSeeds.reset(); }
    if (query.storedTrackers) {
      auto estimate=impl.rpcMainlineScrape(lease,hash,retainedMember);
      if (!estimate) { return std::unexpected(estimate.error()); }
      saved->rpcMainlineScrape=std::move(*estimate);
      impl.applyRpcMainlineAnnounce(lease, hash, retainedMember, *saved);
      const auto scrape = impl.azureusScrapes.find(key);
      const auto ticket = impl.azureusTickets.find(key);
      if (scrape != impl.azureusScrapes.end() && ticket != impl.azureusTickets.end() &&
          ticket->second.scrapeOnly && impl.azureusSources && impl.networkBinding &&
          networkBindingCurrent(*impl.networkBinding)) {
        const auto allowed = impl.azureusSources->check(ticket->second);
        if (allowed && *allowed) {
          if (ticket->second.presence == AzureusPresence::None) {
            saved->rpcAzureusDht = scrape->second;
            saved->rpcAzureusDht->completedSeconds=0; // No announce yet.
          }
          else { saved->azureusPresenceScrape = scrape->second; }
        }
      }
#ifdef BIGLYBTC_LAN_TRACKER
      saved->rpcLanTracker = impl.rpcLanTracker(retainedMember);
#endif
      const auto history=impl.azureusHistory.find(hash);
      if(history!=impl.azureusHistory.end()&&impl.azureusSources&&impl.networkBinding&&
          networkBindingCurrent(*impl.networkBinding)&&!saved->privateTorrent&&!saved->metadataDownload){
        const auto& cached=history->second;
        const bool active=retainedMember&&!retainedMember->manualPaused&&!retainedMember->policyHeld&&
            (retainedMember->status.phase==ManagedPhase::Downloading||retainedMember->status.phase==ManagedPhase::Seeding);
        const auto& generation=cached.generation;
        const bool sameMember=!retainedMember||
            (retainedMember->storage.identity().full==cached.full&&
             retainedMember->storage.mainlineLibraryGeneration()==
                 detail::MainlineLibraryGeneration{generation.creation,generation.added});
        if(sameMember&&impl.azureusSources->permitsHistory(hash,cached.full,generation)){
          auto observation=cached.observation;
          // Cached run data takes precedence over SCRAPE_DATA_KEY counts.
          // Only the queued scrape supplies a deadline while stopped.
          observation.running=false;
          observation.nextSeconds=saved->rpcAzureusDht?saved->rpcAzureusDht->nextSeconds:0;
          if(active&&ticket!=impl.azureusTickets.end()&&!ticket->second.scrapeOnly&&
              !ticket->second.subscriptionSeed&&ticket->second.admission==retainedMember->status.admission){
            const auto allowed=impl.azureusSources->check(ticket->second);
            if(allowed&&*allowed){
              observation.running=true;
              if(ticket->second.live==cached.ticket.lock()){observation.nextSeconds=cached.observation.nextSeconds;}
            }
          }
          saved->rpcAzureusDht=observation;
        }
      }
    }
    if (query.trackerStats && saved->storedTrackers) {
      impl.collectTrackerHistory(lease, hash, saved->stoppedTrackerScrapes);
    }
    if (!retained) {
      if (query.storedTrackers && saved->rpcIncoming.enabled) {
        const auto ready = impl.dormantIncomingReady(lease, hash);
        if (!ready) { return std::unexpected(ready.error()); }
        saved->rpcIncoming.awaitingActivation = *ready;
      }
      if (query.trackerStats) {
        auto stopped = owner.stoppedPublishedTrackerResponse(hash);
        if (!stopped) { return std::unexpected(stopped.error()); }
        if (*stopped && (**stopped).stoppedTrackerScrape) {
          auto& [url, scrape] = *(**stopped).stoppedTrackerScrape;
          saved->stoppedTrackerScrapes.insert_or_assign(std::move(url), scrape);
        }
      }
      return CurrentTorrentDetails{std::move(*saved), 0, {}};
    }
    const auto& live=*found->second;
    detail::require(live.status.admission&&live.token&&live.token->number==live.status.admission&&!live.stop&&!live.removing&&!live.status.failure&&live.status.phase!=ManagedPhase::Stopping&&live.handle.is_valid(),"Current file owner is retiring or failed",storage::ErrorCode::Busy);
    // AllocateOnly has no checking/ready file facade yet in the Source model.
    if(live.allocationIntent){return CurrentTorrentDetails{std::move(*saved),0,{}};}
    const bool hasPeerManager = !live.manualPaused &&
        (live.status.phase == ManagedPhase::Downloading || live.status.phase == ManagedPhase::Seeding);
    if (query.storedTrackers && hasPeerManager && !live.policyHeld) {
      auto& pex = saved->rpcPex;
      pex.running = true;
#ifndef TORRENT_DISABLE_EXTENSIONS
      pex.enabled = !saved->privateTorrent && !(live.handle.flags() & lt::torrent_flags::disable_pex);
#endif
#ifdef BIGLYBTC_PEX_OBSERVATION_SDK
      const auto sample = live.handle.get_biglybtc_pex_observation_v2(20000);
      if (sample.valid) {
        pex.enabled = !saved->privateTorrent && sample.enabled;
        pex.counts = RpcPexCounts{sample.connected, sample.pending, sample.other_connect_candidates, sample.selected};
      }
#endif
    }
    if (query.storedTrackers && hasPeerManager && !live.policyHeld && saved->rpcIncoming.enabled) {
      auto& incoming=saved->rpcIncoming;
      incoming.running=true;
#ifdef BIGLYBTC_BOUNDED_PEER_INFO_SDK
      const auto peers=live.handle.get_biglybtc_bounded_peer_info(1024,1024);
      if (peers.valid) {
        auto lanPolicy=impl.network.value_or(NetworkPolicy{});
        lanPolicy.lanRates=true; // Original incoming counters exclude LAN independently of rate limits.
        const auto lan=makeNetworkPeerClassFilter(lanPolicy);
        if (lan) {
          constexpr auto local=1U<<static_cast<unsigned>(lt::session_handle::local_peer_class_id);
          incoming.tcp=0;
          incoming.utp=0;
          for (const auto& peer:peers.peers) {
            if (peer.web_seed || (peer.flags & (lt::peer_info::local_connection | lt::peer_info::connecting |
                lt::peer_info::handshake | lt::peer_info::i2p_socket)) || peer.ip.address().is_unspecified() ||
                (lan->access(peer.ip.address()) & local)) { continue; }
            if (peer.flags & lt::peer_info::utp_socket) { ++*incoming.utp; }
            else { ++*incoming.tcp; }
          }
        }
      }
#endif
#ifndef TORRENT_DISABLE_EXTENSIONS
      if (live.incomingConnections && !live.incomingConnections->lost.load(std::memory_order_acquire)) {
        incoming.total=live.incomingConnections->total.load(std::memory_order_acquire);
      }
#endif
    }
    // A live response does not require a durable inventory generation.
    if (query.storedTrackers && hasPeerManager && !live.policyHeld && live.rpcAzureusDht &&
        !live.storage.mainlineLibraryGeneration() &&
        impl.azureusSources && impl.networkBinding && networkBindingCurrent(*impl.networkBinding)) {
      const auto ticket=impl.azureusTickets.find(hash.hex());
      if (ticket!=impl.azureusTickets.end() && ticket->second.admission==live.status.admission &&
          ticket->second.live && ticket->second.live==live.rpcAzureusTicket.lock()) {
        const auto allowed=impl.azureusSources->check(ticket->second);
        if (allowed && *allowed) { saved->rpcAzureusDht=live.rpcAzureusDht; }
      }
    }
    if (saved->rpcWebSeeds && hasPeerManager) {
      auto& seeds = *saved->rpcWebSeeds;
      seeds.running = true;
      const auto urlSeeds = live.handle.url_seeds();
      const auto httpSeeds = live.handle.http_seeds();
      seeds.urls.assign(urlSeeds.begin(), urlSeeds.end());
      seeds.urls.insert(seeds.urls.end(), httpSeeds.begin(), httpSeeds.end());
    }
    if (query.storedTrackers && !live.queueBeforeCheck && !live.manualPaused && live.status.phase != ManagedPhase::Paused &&
        !(live.status.phase == ManagedPhase::Queued && !live.status.complete)) {
      saved->trackerHelperActive = true;
#ifndef TORRENT_DISABLE_EXTENSIONS
      if (live.trackerPeerCache && !live.policyHeld) {
        saved->rpcTrackerPeerCache = live.trackerPeerCache->sample(live.trackerCachePeersEnabled);
      }
#endif
      saved->trackerTerminals = live.trackerHealth.rpcTrackerTerminals();
      if (query.trackerStats && saved->trackerTerminals) {
        sampleRpcTrackerCounts(live.handle, *saved->trackerTerminals);
      }
    }
    const auto& layout=live.storage.capturedFileLayout();const auto policy=live.storage.capturedFilePolicy();
    if (!saved->metadataDownload || !query.fileMetadata || query.metadataFileProgress) {
      detail::require(layout.files.size()==policy.size()&&layout.files.size()==saved->entries.size()&&layout.bytes==saved->bytes,"Current file census differs from saved metadata",storage::ErrorCode::Conflict);
      std::size_t pathBytes=0;
      for(std::size_t n=0;n<layout.files.size();++n){const auto& file=layout.files[n];detail::require(file.path.size()<=32*1024*1024-pathBytes,"Current file paths exceed their query bound",storage::ErrorCode::Unsupported);pathBytes+=file.path.size();saved->entries[n]={static_cast<int>(n),file.path,file.bytes,policy[n].priority,policy[n].skipped,file.padding};}
      saved->name = layout.name;
    }
    if (query.rateLimits) {
      saved->rateLimits = TorrentRateLimits{std::max(0, live.handle.download_limit()),
          std::max(0, live.handle.upload_limit())};
    }
    if (query.fileWanted && !saved->metadataDownload) {
      detail::require(!query.fileRowsLimit || policy.size() <= *query.fileRowsLimit,
          "The selected file policy exceeds the RPC row bound", storage::ErrorCode::InvalidFormat);
      auto& wanted = saved->rpcFileWanted.emplace();
      wanted.reserve(policy.size());
      for (std::size_t index = 0; index < policy.size(); ++index) {
        const auto deleted = live.storage.fileDeleted(index);
        if (!deleted) { saved->rpcFileWanted.reset(); break; }
        wanted.push_back(!policy[index].skipped && !*deleted);
      }
    }
    std::optional<SelectedTorrentProgress> selected;
    std::optional<std::int64_t> verifiedWanted;
    const bool readProgress = query.progress && !saved->metadataDownload;
    const bool readFileStatistics = query.fileStatistics && !saved->metadataDownload;
    std::optional<std::int64_t> desiredAvailable;
    if (query.desiredAvailable && !hasPeerManager) { desiredAvailable = 0; }
    if ((readProgress || readFileStatistics || query.verifiedWantedPieces ||
        (query.desiredAvailable && hasPeerManager)) && live.status.checked &&
        live.status.totalPieces > 0 && live.status.totalPieces <= 2000000) {
      auto sample = live.handle.status(lt::torrent_handle::query_pieces);
      std::vector<int> availability;
      if (query.desiredAvailable && hasPeerManager && !sample.is_seeding) {
        live.handle.piece_availability(availability);
        if (availability.empty()) {
          // Completion can release the picker between the two synchronous SDK reads.
          // Use the same settled piece map for any co-requested verified-byte result.
          auto settled = live.handle.status(lt::torrent_handle::query_pieces);
          if (settled.is_seeding) { sample = std::move(settled); }
        }
      }
      if (sample.state != lt::torrent_status::checking_files &&
          sample.state != lt::torrent_status::checking_resume_data &&
          sample.pieces.size() == live.status.totalPieces) {
        std::vector<std::uint8_t> verified(static_cast<std::size_t>(live.status.totalPieces));
        for (int index = 0; index < sample.pieces.size(); ++index) {
          verified[static_cast<std::size_t>(index)] = sample.pieces[lt::piece_index_t{index}] ? 1 : 0;
        }
        if (query.verifiedWantedPieces) { verifiedWanted = verifiedWantedPieceBytes(layout, policy, verified); }
        if (query.desiredAvailable && hasPeerManager) {
          if (sample.is_seeding) { desiredAvailable = 0; }
          else if (availability.size() == verified.size()) {
            std::vector<std::uint8_t> available(verified.size());
            for (std::size_t index = 0; index < available.size(); ++index) {
              available[index] = !verified[index] && availability[index] > 0;
            }
            desiredAvailable = verifiedWantedPieceBytes(layout, policy, available);
          }
        }
        const auto fileProgress = readProgress || readFileStatistics
            ? live.storage.inspectFileProgress(verified) : std::vector<std::int64_t>{};
        if ((readProgress || readFileStatistics) && fileProgress.size() == saved->entries.size()) {
          if (readProgress) { selected = SelectedTorrentProgress{}; }
          if (readFileStatistics) { saved->fileStatistics.emplace().reserve(fileProgress.size()); }
          for (std::size_t index = 0; index < fileProgress.size(); ++index) {
            const auto& file = saved->entries[index];
            if (fileProgress[index] < 0 || fileProgress[index] > file.bytes) {
              selected.reset();
              saved->fileStatistics.reset();
              break;
            }
            if (saved->fileStatistics) {
              const auto deleted = live.storage.fileDeleted(index);
              if (!deleted) { saved->fileStatistics.reset(); }
              else { saved->fileStatistics->push_back({fileProgress[index], !file.skipped && !*deleted, file.priority}); }
            }
            if (selected && !file.skipped) {
              selected->size += file.bytes;
              selected->remaining += file.bytes - fileProgress[index];
            }
          }
        }
      }
    }
    return CurrentTorrentDetails{std::move(*saved), live.status.admission, selected, verifiedWanted, desiredAvailable};
  }catch(const detail::Failure& e){return std::unexpected(e.error);}catch(const std::exception&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Cannot capture current file details"});}
}
std::expected<CurrentTorrentDetails,storage::Error> queryCurrentTorrent(
    const PersistentSession& owner,const storage::ProfileLease& lease,const core::TorrentHash& hash,
    CurrentTorrentFileQuery query){return detail::PersistentCall::queryCurrentTorrent(owner,lease,hash,query);}
