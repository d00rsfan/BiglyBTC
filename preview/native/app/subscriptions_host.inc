// Existing serialized Host owns the service and its joined concrete fetch.
  std::unique_ptr<search::SavedSubscriptionService> subscriptions;
  bool subscriptionsNormal=false;
  std::optional<ui::SubscriptionCommand> subscriptionCommand;
  std::shared_ptr<std::atomic_bool> subscriptionCommitted;
  quint64 subscriptionCatalogGeneration=0,subscriptionLastRequest=0;
  std::unique_ptr<SavedSubscriptionAcquisition> subscriptionAcquisition;
  std::optional<ui::SubscriptionCommand> acquisitionCommand;
  std::shared_ptr<std::atomic_bool> acquisitionCommitted;
  // Hints are values, never source authority. Sole worker FIFO; no idle retry.
  std::deque<search::SavedSubscriptionResultSelector> automaticCandidates;
  std::set<std::string> automaticCandidateKeys;
  std::optional<search::SavedSubscriptionResultSelector> automaticCandidate;
  std::shared_ptr<std::stop_source> automaticReceiver;
  struct SubscriptionDiscovery {
    enum class Stage { Associations,Platform,Publication,Metainfo,Body,Finished };
    ui::SubscriptionDiscoveryCommand command;
    std::chrono::steady_clock::time_point deadline;
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
    GeneralChats* publicOwner=nullptr;
#endif
    std::optional<core::TorrentHash> publicTorrent,stoppedPrivateTorrent;
    OwnedI2pService* privateOwner=nullptr;
    std::uint64_t providerGeneration=0,torrentAdmission=0,associationRequest=0,publicRequest=0;
    Stage stage=Stage::Associations;
    bool bodyRequested=false,unresolved=false,platformUnavailable=false,publicUnavailable=false;
    std::unique_ptr<search::SubscriptionPlatformFetch> platformRequest;
    std::deque<search::SubscriptionAssociationHint> hints;
    std::deque<search::DiscoveredSubscriptionPublication> candidates;
    std::optional<search::DiscoveredSubscriptionPublication> publication;
    std::vector<search::SubscriptionSavedRow> rows;
  };
  std::optional<SubscriptionDiscovery> subscriptionDiscovery;
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
  bool savedSubscriptionTarget(const core::TorrentHash& hash,bool stoppedOnly=false) const {
    if (!currentHashes.contains(hash.hex())||pendingTargets.contains(hash.hex())) { return false; }
    const auto saved=storage::ConfigFile::load(lease,"downloads.config");
    if (!saved||saved->recoverySource()!=storage::RecoverySource::Primary) { return false; }
    const auto original=core::readLibrary(saved->document());
    if (!original||!original->issues.empty()) { return false; }
    const auto matching=[&](const auto& row) { return row.hash==hash; };
    const auto selected=std::ranges::find_if(original->downloads,matching);
    if (selected==original->downloads.end()||!selected->persistent||
        std::find_if(std::next(selected),original->downloads.end(),matching)!=original->downloads.end()) { return false; }
    return !stoppedOnly||selected->startup==core::StartupState::Stopped||
        std::ranges::any_of(original->paused,[&](const auto& row) { return row.hash==hash; });
  }
  bool publicSubscriptionTarget(const core::TorrentHash& hash) const {
    if (privateOnly()||!chats||!savedSubscriptionTarget(hash)) { return false; }
    const auto current=route(hash);
    return current==Route::Public||current==Route::Mixed;
  }
  bool stoppedPrivateSubscriptionTarget(const core::TorrentHash& hash) const {
    return i2pOptions&&route(hash)==Route::I2p&&savedSubscriptionTarget(hash,true)&&
        (!i2p||!std::ranges::any_of(i2p->observations(),[&](const auto& torrent) {
          return torrent.hash==hash&&torrent.value.current;
        }));
  }
  std::expected<void,storage::Error> openStoppedSubscriptionDiscovery(const core::TorrentHash& hash) {
    if (i2p) { return {}; }
    if (!i2pOptions||!tagManagerAtOpen) {
      return std::unexpected(storage::Error{storage::ErrorCode::Unsupported,"The original I2P session is unavailable"});
    }
    if (const auto& failure=bootstrapFailure(false);failure) { return std::unexpected(*failure); }
    const auto config=storage::ConfigFile::load(lease,"biglybt.config");
    if (!config) { return std::unexpected(config.error()); }
    auto options=readSavedI2pOptions(config->document(),*i2pOptions);
    if (!options) { return std::unexpected(options.error()); }
    ensureCommonTagRates();
    options->externalQueue=coexistence()||(privateOnly()&&commonTagRates);
    auto owner=OwnedI2pService::startStoppedSubscriptionDiscovery(lease,hash,std::move(*options),&*tagManagerAtOpen);
    if (!owner) { return std::unexpected(owner.error()); }
    i2p=std::move(*owner);
    i2pJoined=false;
    coexistQueue.privateOwnerChanged();
    return {};
  }
#endif
