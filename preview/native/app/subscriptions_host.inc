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
