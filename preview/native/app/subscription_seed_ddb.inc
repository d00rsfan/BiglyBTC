// SPDX-License-Identifier: GPL-2.0-or-later
namespace {
const std::string& subscriptionSeedReadHandler() {
 // DDBaseHelpers preserves the Azureus transfer type's original class name.
 constexpr auto name=engine::SubscriptionSeedTransferType;
 static const auto handler=QCryptographicHash::hash(
     QByteArrayView(name.data(),static_cast<qsizetype>(name.size())),QCryptographicHash::Sha1).toStdString();
 return handler;
}

std::optional<std::int64_t> currentSubscriptionSeed(const Shared& shared,std::string_view lookup) {
 const auto catalog=shared.subscriptionSeeds.load();
 if(catalog&&Clock::now()<catalog->expires&&catalog->lookupKeys.contains(lookup)) {
  return catalog->creationSeconds;
 }
 return {};
}
}

void Owner::forgetLocalSubscriptionPresence(std::size_t lane,const engine::SubscriptionSeedHash& hash) {
 auto& records=localSubscriptionPresence_[lane];
 const auto at=records.find(hash);
 if (at==records.end()) { return; }
 if (lanes_[lane]&&lanes_[lane]->database) {
  PublicationClock clock;
  static_cast<void>(lanes_[lane]->database->removeLocal(at->second.key,0,clock));
 }
 subscriptionPresenceKeys_[lane].erase(at->second.key);
 records.erase(at);
}

bool Owner::subscriptionPresenceReadPermit(std::size_t lane,std::string_view key,
    biglybtc::core::MoveOnlyFunction<void(bool)> complete,const std::shared_ptr<std::optional<std::int32_t>>& version,
    std::string expectedWire) {
 const auto entry=subscriptionPresenceKeys_[lane].find(key);
 if (entry==subscriptionPresenceKeys_[lane].end()) { return false; }
 const auto hash=entry->second;
 const auto catalog=shared_->subscriptionSeeds.load();
 const auto creation=catalog?catalog->creationSeconds:0;
 const auto lease=shared_->lease;
 const auto policy=lanes_[lane]->policy;
 const auto versions=lanes_[lane]->versions;
 const auto nonce=subscriptionPresenceNonce_;
 auto accepted=std::make_shared<bool>(false);
 auto callback=std::make_shared<biglybtc::core::MoveOnlyFunction<void(bool)>>(std::move(complete));
 const auto end=Clock::now()+std::chrono::seconds(5);
 return gateWithSourceAccess(end,[this,lane,hash,accepted,callback] {
  const auto current=shared_->subscriptionSeeds.load();
  if (!*accepted||!current||Clock::now()>=current->expires
      ||!std::ranges::binary_search(current->publicationHashes,hash)) {
   forgetLocalSubscriptionPresence(lane,hash);
  }
  active_->operation->data.lanes[lane]=true;
  (*callback)(allowed(lane));
 },[lease,policy,versions,hash,creation,accepted,version,nonce,expectedWire=std::move(expectedWire),end]
     (std::stop_token stop,const storage::ProfileSourceAccess& access)->Broker::Result {
  if (stop.stop_requested()||Clock::now()>=end) {
   return std::unexpected(failure(storage::ErrorCode::Cancelled,"Subscription publication read expired"));
  }
  auto permitted=policy->validate();
  if (!permitted) { return std::unexpected(permitted.error()); }
  const auto seed=search::readSavedSubscriptionSeed(*lease,access,{hash.data(),hash.size()},
      search::SubscriptionSeedKey::Publication,search::SubscriptionSeedNetwork::Public,creation);
  *accepted=seed&&bool(*seed)&&(**seed).metainfo.presence.has_value();
  if (*accepted&&version) {
   const auto wire=search::encodeSubscriptionPresence(*(**seed).metainfo.presence,nonce);
   *accepted=wire&&*wire==expectedWire;
  } else if (!*accepted) {
   const auto singleton=search::readSavedSingletonSubscriptionPresence(*lease,access,{hash.data(),hash.size()},
       search::SubscriptionSeedNetwork::Public,version?nonce:0);
   *accepted=singleton&&bool(*singleton)&&(!version||(**singleton).wire==expectedWire);
  }
  if (*accepted&&version) {
   const auto next=versions->next(QDateTime::currentMSecsSinceEpoch());
   if (!next) { return std::unexpected(next.error()); }
   version->emplace(*next);
  }
  return Broker::Data{};
 },[callback]{(*callback)(false);});
}

std::vector<nodes::Contact> Owner::subscriptionDestinations(std::size_t lane,std::string_view key)const {
 auto& network=*lanes_[lane];
 const auto routing=network.actor->routingSnapshot();
 if (!routing || key.size()!=nodes::NodeId{}.size()) { return {}; }
 std::vector<nodes::Contact> contacts;
 for (std::size_t at=0;at<routing->contactCount;++at) {
  const auto& contact=routing->contacts[at].contact;
  const auto peer=peerOf(contact);
  if (contact.id!=network.local.id && (owned_?peer.address.isLoopback():publicAddress(peer))) {
   contacts.push_back(contact);
  }
 }
 std::ranges::sort(contacts,[&](const auto& left,const auto& right) {
  for (std::size_t index=0;index<key.size();++index) {
   const auto part=static_cast<unsigned char>(key[index]);
   const auto a=left.id[index]^part,b=right.id[index]^part;
   if (a!=b) { return a<b; }
  }
  return false;
 });
 if (contacts.size()>20) { contacts.resize(20); }
 return contacts;
}

bool Owner::subscriptionLookupCurrent(const SubscriptionLookup& job)const {
 return subscriptionLookup_.get()==&job&&!closing_&&!resettingNetwork_&&!shared_->stop
     &&!job.request->cancelled&&job.epoch==networkEpoch_&&lanes_[job.lane]&&lanes_[job.lane]->ready
     &&lanes_[job.lane]->actor;
}

SubscriptionAssociations Owner::collectSubscriptionAssociations(const SubscriptionLookup& job)const {
 SubscriptionAssociations associations;
 const auto snapshot=job.control.snapshot();
 if (!snapshot) { return associations; }
 for (const auto& result:snapshot->results) {
  const auto hint=search::decodeSubscriptionAssociationHint(result.value.bytes);
  if (hint&&std::ranges::none_of(associations,[&](const auto& known) { return known.shortId==hint->shortId; })) {
   associations.push_back(*hint);
  }
 }
 return associations;
}

DiscoveredPublications Owner::collectSubscriptionPublications(const SubscriptionLookup& job)const {
 DiscoveredPublications values;
 const auto snapshot=job.control.snapshot();
 if (!snapshot) { return values; }
 const auto& hint=std::get<search::SubscriptionAssociationHint>(job.request->input);
 const auto append=[&](SubscriptionPublication value) {
  if (std::ranges::find(values,value)==values.end()) { values.push_back(std::move(value)); }
 };
 for (const auto& result:snapshot->results) {
  auto signedDefinition=search::DiscoveredSubscriptionPublication::parse(hint,result.value.bytes);
  if (signedDefinition) { append(std::move(*signedDefinition));continue; }
  auto singleton=search::readSingletonSubscriptionPublication(hint,result.value.bytes);
  if (singleton) { append(std::move(*singleton)); }
 }
 return values;
}

void Owner::finishSubscriptionLookup(const std::shared_ptr<SubscriptionLookup>& job,
    std::expected<SubscriptionLookupResult,storage::Error> result) {
 if (subscriptionLookup_!=job) { return; }
 subscriptionLookup_.reset();
 if (job->epoch==networkEpoch_&&lanes_[job->lane]&&lanes_[job->lane]->actor) {
  auto& actor=*lanes_[job->lane]->actor;
  for (const auto& [node,ticket]:job->tickets) { (void)node;actor.cancel(ticket); }
  if (job->transfer) { actor.cancelTransfer(*job->transfer); }
 }
 std::lock_guard lock(shared_->mutex);
 if (shared_->subscriptionLookupRequest==job->request&&!job->request->cancelled) {
  job->request->result.emplace(std::move(result));
 }
}

void Owner::subscriptionLookupTick() {
 namespace control=services::azureus_control;
 const auto now=Clock::now();
 if (subscriptionLookup_) {
  const auto job=subscriptionLookup_;
  if (!subscriptionLookupCurrent(*job)) {
   finishSubscriptionLookup(job,std::unexpected(failure(storage::ErrorCode::Conflict,"Subscription lookup source changed")));
   return;
  }
  const bool metainfo=std::holds_alternative<search::DiscoveredSubscriptionPublication>(job->request->input);
  if (!metainfo&&(now>=job->request->end||control::lookupTerminal(job->control.state()))) {
   if (std::holds_alternative<core::TorrentHash>(job->request->input)) {
    finishSubscriptionLookup(job,collectSubscriptionAssociations(*job));
   } else {
    finishSubscriptionLookup(job,collectSubscriptionPublications(*job));
   }
   return;
  }
  if (metainfo&&!job->readingMetainfo&&control::lookupTerminal(job->control.state())) {
   collectSubscriptionContributors(*job);
   job->readingMetainfo=true;
   job->needsPump=true;
  }
  if (metainfo&&(now>=job->request->end||(job->readingMetainfo&&!job->transfer&&job->contributors.empty()))) {
   finishSubscriptionLookup(job,std::unexpected(failure(storage::ErrorCode::Missing,"Subscription torrent metadata was unavailable")));
   return;
  }
  pumpSubscriptionLookup(job);
  return;
 }
 std::shared_ptr<SubscriptionLookupRequest> request;
 {
  std::lock_guard lock(shared_->mutex);
  request=shared_->subscriptionLookupRequest;
  if (!request||request->result||request->cancelled) { return; }
  if (now>=request->end) {
   request->result.emplace(std::unexpected(failure(storage::ErrorCode::Busy,"Public subscription lookup could not start before its deadline")));
   return;
  }
 }
 if (closing_||resettingNetwork_) { return; }
 const std::string_view key(reinterpret_cast<const char*>(request->target.data()),request->target.size());
 for (std::size_t index=0;index<2;++index) {
  const auto& lane=lanes_[index];
  if (!lane||!lane->ready||!lane->actor||!lane->policy) { continue; }
  std::vector<control::AdmittedContact> seeds;
  for (const auto& contact:subscriptionDestinations(index,key)) { seeds.push_back({contact,true}); }
  if (seeds.empty()) { continue; }
  auto job=std::make_shared<SubscriptionLookup>();
  job->request=request;
  job->lane=index;
  job->epoch=networkEpoch_;
  control::LookupOptions options;
  options.target=request->target;
  options.localId=lane->local.id;
  if (std::holds_alternative<search::DiscoveredSubscriptionPublication>(request->input)) {
   options.maximumValues=control::LookupController::MaximumDdbValues;
   options.valueBudget=control::LookupValueBudget::DistributedDatabase;
  } else if (std::holds_alternative<core::TorrentHash>(request->input)) {
   options.maximumValues=30;
   options.valueBudget=control::LookupValueBudget::DistributedDatabase;
  } else { options.maximumValues=12; }
  options.timeoutMillis=std::max<std::int64_t>(1,std::chrono::duration_cast<std::chrono::milliseconds>(request->end-now).count());
  options.addressScope=owned_?control::LookupAddressScope::OwnedLoopback:control::LookupAddressScope::PublicValue;
  if (!owned_) { options.maximumContacts=control::LookupController::MaximumContacts; }
  if (!job->control.start(shared_->generation,++lookupId_,options,seeds,monotonic())) { continue; }
  subscriptionLookup_=job;
  pumpSubscriptionLookup(job);
  return;
 }
}

void Owner::pumpSubscriptionLookup(const std::shared_ptr<SubscriptionLookup>& job) {
 namespace control=services::azureus_control;
 if (job->gated||!job->needsPump||!subscriptionLookupCurrent(*job)) { return; }
 job->gated=true;
 const auto end=std::min(job->request->end,Clock::now()+std::chrono::seconds(5));
 const auto failed=[this,job] {
  job->gated=false;
  finishSubscriptionLookup(job,std::unexpected(failure(storage::ErrorCode::Conflict,"Public subscription lookup lost its source")));
 };
 if (!gateWithSourceAccess(end,[this,job,failed] {
  job->gated=false;
  if (!subscriptionLookupCurrent(*job)) { return; }
  job->needsPump=false;
  active_->operation->data.lanes[job->lane]=true;
  if (!allowed(job->lane)) { failed();return; }
  if (job->readingMetainfo) {
   readSubscriptionMetainfo(job);
   return;
  }
  auto& actor=*lanes_[job->lane]->actor;
  const auto intents=job->control.takeIntents(monotonic());
  if (!intents) { failed();return; }
  for (const auto& intent:*intents) {
   if (job->request->cancelled) { return; }
   const auto peer=peerOf(intent.contact);
   if (!actor.attachKnownPeer(peer,intent.contact.protocol,job->request->end)) {
    static_cast<void>(job->control.finish(intent.node,control::LookupNodeState::Rejected,monotonic()));
    job->needsPump=true;
    continue;
   }
   const auto time=std::min(std::chrono::milliseconds(15000),
       std::chrono::duration_cast<std::chrono::milliseconds>(job->request->end-Clock::now()));
   auto sent=actor.findValue(peer,intent.contact.protocol,intent.target,intent.flags,intent.maximumValues,this,
       [this,job,node=intent.node](auto reply){receiveSubscriptionLookup(job,node,std::move(reply));},time);
   if (sent) {
    job->tickets.emplace(intent.node,*sent);
    if (!job->control.sent(intent.node,sent->value,monotonic())) { failed();return; }
   } else {
    static_cast<void>(job->control.finish(intent.node,control::LookupNodeState::Failed,monotonic()));
    job->needsPump=true;
   }
  }
  if (const auto cancels=job->control.cancellationIntents()) {
   for (const auto& cancel:*cancels) {
    const auto at=job->tickets.find(cancel.node);
    if (at!=job->tickets.end()) { actor.cancel(at->second); }
   }
  }
 },[policy=lanes_[job->lane]->policy,request=job->request](std::stop_token stop,
      const storage::ProfileSourceAccess&)->Broker::Result {
  if (stop.stop_requested()||request->cancelled) {
   return std::unexpected(failure(storage::ErrorCode::Cancelled,"Public subscription lookup was cancelled"));
  }
  if (auto permitted=policy->validate();!permitted) { return std::unexpected(permitted.error()); }
  return Broker::Data{};
 },failed)) { job->gated=false; }
}

void Owner::collectSubscriptionContributors(SubscriptionLookup& job) const {
 const auto snapshot=job.control.snapshot();
 if (!snapshot) { return; }
 const auto& lane=*lanes_[job.lane];
 for (const auto& value:snapshot->results) {
  const auto& contributor=value.value.originator;
  if (contributor.id==lane.local.id) { continue; }
  const auto peer=peerOf(contributor);
  if (peer.address.protocol()!=lane.actor->endpoint().address.protocol()
      ||!(owned_?peer.address.isLoopback():publicAddress(peer))) { continue; }
  if (std::ranges::find(job.contributors,contributor.address,&nodes::Contact::address)==job.contributors.end()) {
   job.contributors.push_back(contributor);
  }
  if (job.peers.size()<engine::MaximumAzureusPeerHints) {
   const auto advertised=engine::decodeAzureusPeer(value.value.bytes,value.value.flags,endpoint(peer),owned_);
   if (advertised&&std::ranges::find(job.peers,advertised->tcp,&engine::AzureusPeer::tcp)==job.peers.end()) {
    job.peers.push_back(*advertised);
   }
  }
 }
}

void Owner::readSubscriptionMetainfo(const std::shared_ptr<SubscriptionLookup>& job) {
 if (job->transfer||job->contributors.empty()) { return; }
 const auto contributor=job->contributors.front();
 job->contributors.pop_front();
 auto& actor=*lanes_[job->lane]->actor;
 const auto peer=peerOf(contributor);
 const auto end=std::min(job->request->end,Clock::now()+std::chrono::seconds(10));
 if (actor.attachKnownPeer(peer,contributor.protocol,end)) {
  const auto& target=job->request->target;
  const std::string key(reinterpret_cast<const char*>(target.data()),target.size());
  const auto ticket=actor.readTransfer(peer,contributor.protocol,subscriptionSeedReadHandler(),key,this,
      [this,job,peer](udp::TransferOutcome completed) {
   if (!subscriptionLookupCurrent(*job)||Clock::now()>=job->request->end) { return; }
   job->transfer.reset();
   if (completed) {
    const auto& publication=std::get<search::DiscoveredSubscriptionPublication>(job->request->input);
    auto metainfo=publication.openMetainfo(*completed);
    if (metainfo) {
     finishSubscriptionLookup(job,SubscriptionMetainfo{std::move(*metainfo),endpoint(peer),std::move(job->peers)});
     return;
    }
   }
   job->needsPump=true;
  },end,[this,job]()->std::optional<std::uint64_t> {
   if (subscriptionLookupCurrent(*job)&&Clock::now()<job->request->end) { return job->epoch; }
   return {};
  });
  if (ticket) {
   job->transfer=*ticket;
   return;
  }
 }
 job->needsPump=true;
}

void Owner::receiveSubscriptionLookup(const std::shared_ptr<SubscriptionLookup>& job,std::uint64_t node,
    udp::FindValueOutcome outcome) {
 namespace control=services::azureus_control;
 if (!subscriptionLookupCurrent(*job)||!job->tickets.contains(node)) { return; }
 const auto* reply=outcome?std::get_if<udp::lookup::ReplyBody>(&outcome->body()):nullptr;
 if (!reply) {
  static_cast<void>(job->control.finish(node,control::LookupNodeState::Failed,monotonic()));
 } else if (const auto* found=std::get_if<udp::lookup::FoundValues>(&reply->result)) {
  static_cast<void>(job->control.values(node,found->values,reply->continuation,found->diversification,monotonic()));
 } else if (const auto* found=std::get_if<udp::lookup::FoundContacts>(&reply->result)) {
  std::vector<control::AdmittedContact> contacts;
  for (const auto& contact:found->contacts) {
   const auto peer=peerOf(contact);
   if (owned_?peer.address.isLoopback():publicAddress(peer)) { contacts.push_back({contact,true}); }
  }
  static_cast<void>(job->control.contacts(node,contacts,reply->continuation,monotonic()));
 } else { static_cast<void>(job->control.finish(node,control::LookupNodeState::Failed,monotonic())); }
 if (!reply||!reply->continuation) { job->tickets.erase(node); }
 job->needsPump=true;
}

bool Owner::subscriptionRelayPermit(std::size_t lane,std::uint64_t epoch,
    const std::shared_ptr<const SubscriptionRelayRequest>& request,biglybtc::core::MoveOnlyFunction<void()> effect,
    const std::shared_ptr<std::optional<std::int32_t>>& version) {
 if (closing_||resettingNetwork_||epoch!=networkEpoch_||Clock::now()>=request->end||
     !lanes_[lane]||!lanes_[lane]->ready||!lanes_[lane]->actor) { return false; }
 const auto end=std::min(request->end,Clock::now()+std::chrono::seconds(5));
 auto approved=std::make_shared<bool>(false);
 return gateWithSourceAccess(end,[this,lane,approved,effect=std::move(effect)]() mutable {
  if (!*approved||!lanes_[lane]||!lanes_[lane]->ready||!lanes_[lane]->actor) { return; }
  active_->operation->data.lanes[lane]=true;
  if (allowed(lane)) { effect(); }
 },[policy=lanes_[lane]->policy,versions=lanes_[lane]->versions,version,approved,end](std::stop_token stop,
     const storage::ProfileSourceAccess&)->Broker::Result {
  if (stop.stop_requested()||Clock::now()>=end) {
   return std::unexpected(failure(storage::ErrorCode::Cancelled,"Subscription relay expired"));
  }
  const auto permitted=policy->validate();
  if (!permitted) { return std::unexpected(permitted.error()); }
  if (version) {
   const auto next=versions->next(QDateTime::currentMSecsSinceEpoch());
   if (!next) { return std::unexpected(next.error()); }
   version->emplace(*next);
  }
  *approved=true;
  return Broker::Data{};
 });
}

void Owner::subscriptionRelayTick() {
 const auto now=Clock::now();
 std::optional<std::size_t> ready;
 if (!closing_&&!resettingNetwork_) {
  for (std::size_t index=0;index<2;++index) {
   const auto& lane=lanes_[index];
   if (lane&&lane->ready&&lane->actor&&lane->versions&&lane->policy) { ready=index;break; }
  }
 }
 shared_->subscriptionRelayReady.store(ready.has_value());
 std::shared_ptr<const SubscriptionRelayRequest> request;
 {
  std::lock_guard lock(shared_->mutex);
  std::erase_if(shared_->subscriptionRelays,[&](const auto& candidate){return candidate->end<=now;});
  if (!ready||now<subscriptionRelayAfter_||shared_->subscriptionRelays.empty()) { return; }
  request=shared_->subscriptionRelays.front();
 }
 const auto lane=*ready;
 const auto epoch=networkEpoch_;
 const auto version=std::make_shared<std::optional<std::int32_t>>();
 if (!subscriptionRelayPermit(lane,epoch,request,[this,lane,epoch,request,version] {
  if (!*version) { return; }
  auto& selected=*lanes_[lane];
  const auto contacts=subscriptionDestinations(lane,request->key);
  constexpr std::uint8_t anonymous=0x10,bridged=0x40;
  const auto value=std::make_shared<const services::azureus_values::Value>(services::azureus_values::Value{
      **version,QDateTime::currentMSecsSinceEpoch(),request->value,selected.local,anonymous|bridged,0,-1});
  for (const auto& contact:contacts) {
   const auto peer=peerOf(contact);
   const auto protocol=contact.protocol;
   static_cast<void>(selected.actor->requestStoreToken(peer,protocol,this,[this,lane,epoch,request,value,peer,protocol](auto response) {
    if (!response) { return; }
    const auto* decoded=std::get_if<udp::find::Decoded>(&*response);
    const auto* token=decoded?std::get_if<udp::find::ReplyBody>(&decoded->body()):nullptr;
    if (!token) { return; }
    subscriptionRelayPermit(lane,epoch,request,[this,lane,request,value,peer,protocol,nonce=token->randomId] {
     udp::StoreRequest store;
     store.randomId=nonce;
     store.keys={request->key};
     store.valueSets={{*value}};
     static_cast<void>(lanes_[lane]->actor->store(peer,protocol,std::move(store),this,[](auto){},std::chrono::seconds(10)));
    });
   },std::chrono::seconds(8)));
  }
 },version)) { return; }
 subscriptionRelayAfter_=now+std::chrono::seconds(1);
 std::lock_guard lock(shared_->mutex);
 if (!shared_->subscriptionRelays.empty()&&shared_->subscriptionRelays.front()==request) { shared_->subscriptionRelays.pop_front(); }
}

bool Owner::storeSubscriptionPresence(std::size_t lane,std::string key,const services::azureus_values::Value& value) {
 const auto contacts=subscriptionDestinations(lane,key);
 if (contacts.empty()) { return false; }
 auto& network=*lanes_[lane];
 const auto published=std::make_shared<const services::azureus_values::Value>(value);
 const auto epoch=networkEpoch_;
 bool requested=false;
 for (const auto& contact:contacts) {
  const auto peer=peerOf(contact);
  const auto protocol=contact.protocol;
  const auto queued=network.actor->requestStoreToken(peer,protocol,this,
      [this,lane,epoch,key,peer,protocol,published](auto response) {
   if (closing_||epoch!=networkEpoch_||!response||!lanes_[lane]
       ||!subscriptionPresenceKeys_[lane].contains(key)) { return; }
   const auto* payload=std::get_if<udp::find::Decoded>(&*response);
   const auto* token=payload?std::get_if<udp::find::ReplyBody>(&payload->body()):nullptr;
   if (!token) { return; }
   const auto nonce=token->randomId;
   static_cast<void>(subscriptionPresenceReadPermit(lane,key,[this,lane,epoch,key,peer,protocol,nonce,published](bool permitted) {
    if (!permitted||closing_||epoch!=networkEpoch_||!lanes_[lane]
        ||!subscriptionPresenceKeys_[lane].contains(key)) { return; }
    udp::StoreRequest request;
    request.randomId=nonce;
    request.keys={key};
    request.valueSets={{*published}};
    static_cast<void>(lanes_[lane]->actor->store(peer,protocol,std::move(request),this,[](auto){},std::chrono::seconds(15)));
   }));
  },std::chrono::seconds(15));
  requested|=queued.has_value();
 }
 return requested;
}

void Owner::lookupSubscriptionPresence(std::size_t lane,std::shared_ptr<SubscriptionPresenceProbe> probe) {
 nodes::NodeId key{};
 std::ranges::copy(probe->key,key.begin());
 const auto epoch=networkEpoch_;
 auto& actor=*lanes_[lane]->actor;
 for (const auto& contact:subscriptionDestinations(lane,probe->key)) {
  const auto sent=actor.findValue(peerOf(contact),contact.protocol,key,0,24,this,[this,lane,epoch,probe](auto response) {
   if (closing_||resettingNetwork_||epoch!=networkEpoch_||!lanes_[lane]||
       !subscriptionPresenceKeys_[lane].contains(probe->key)) { return; }
   const auto* reply=response?std::get_if<udp::lookup::ReplyBody>(&response->body()):nullptr;
   const auto* values=reply?std::get_if<udp::lookup::FoundValues>(&reply->result):nullptr;
   if (values) {
    probe->diversified|=values->diversification!=1;
    for (const auto& value:values->values) {
     if (probe->hits.size()>=10||probe->diversified) { break; }
     const bool matches=probe->publicKey.empty()?search::canDecodeSubscriptionPresence(value.bytes):
         bool(search::verifySubscriptionPresence(value.bytes,probe->publicKey,probe->version));
     if (matches) { probe->hits.emplace(value.originator.id,value.bytes); }
    }
   }
   if ((!reply||!reply->continuation)&&--probe->pending==0) { publishSubscriptionPresence(lane,probe); }
  },std::chrono::seconds(8));
  if (sent) { ++probe->pending; }
 }
 if (!probe->pending) { publishSubscriptionPresence(lane,std::move(probe)); }
}

void Owner::publishSubscriptionPresence(std::size_t lane,std::shared_ptr<SubscriptionPresenceProbe> probe) {
 const auto indexed=subscriptionPresenceKeys_[lane].find(probe->key);
 if (indexed==subscriptionPresenceKeys_[lane].end()) { return; }
 auto record=localSubscriptionPresence_[lane].find(indexed->second);
 if (record==localSubscriptionPresence_[lane].end()) { return; }
 if (probe->diversified||probe->hits.size()>=10) {
  record->second.refreshAfter=Clock::now()+std::chrono::minutes(10);
  return;
 }
 auto version=std::make_shared<std::optional<std::int32_t>>();
 static_cast<void>(subscriptionPresenceReadPermit(lane,probe->key,[this,lane,probe,version](bool permitted) {
  if (!permitted||!*version||!lanes_[lane]||!lanes_[lane]->database) { return; }
  const auto indexed=subscriptionPresenceKeys_[lane].find(probe->key);
  if (indexed==subscriptionPresenceKeys_[lane].end()) { return; }
  auto record=localSubscriptionPresence_[lane].find(indexed->second);
  if (record==localSubscriptionPresence_[lane].end()) { return; }
  using Flags=services::azureus_db_runtime::LocalPublicationFlags;
  const auto flags=probe->hits.size()<3?Flags::Precious:Flags::Normal;
  auto& network=*lanes_[lane];
  PublicationClock clock;
  const auto local=network.database->putLocal(probe->key,probe->value,**version,clock,flags);
  if (!local) { return; }
  if (storeSubscriptionPresence(lane,probe->key,{local->version(),local->creationTime(),probe->value,
      network.local,local->flags(),local->lifeTimeHours(),local->replicationControl()})) {
   record->second.refreshAfter=Clock::now()+std::chrono::minutes(10);
  }
 },version,probe->value));
}

void Owner::subscriptionPresenceTick() {
 const auto now=Clock::now();
 if (now<subscriptionPresenceNext_ || subscriptionPresencePending_) { return; }
 subscriptionPresenceNext_=now+std::chrono::seconds(1);
 const auto catalog=shared_->subscriptionSeeds.load();
 const bool current=catalog&&now<catalog->expires;
 for (std::size_t scan=0;scan<localSubscriptionPresence_.size();++scan) {
  const auto index=(subscriptionPresenceLane_+scan)%localSubscriptionPresence_.size();
  auto& records=localSubscriptionPresence_[index];
  auto& lane=lanes_[index];
  if (!lane || !lane->ready || !lane->actor || !lane->database) { continue; }
  for (auto entry=records.begin();entry!=records.end();) {
   if (current&&std::ranges::binary_search(catalog->publicationHashes,entry->first)) { ++entry;continue; }
   const auto hash=(entry++)->first;
   forgetLocalSubscriptionPresence(index,hash);
  }
  if (!current||catalog->publicationHashes.empty()) { continue; }
  auto& cursor=subscriptionPresenceCursor_[index];
  const auto count=catalog->publicationHashes.size();
  for (std::size_t probes=0;probes<count;++probes) {
   const auto hash=catalog->publicationHashes[cursor++%count];
   auto prior=records.find(hash);
   if (prior!=records.end()&&now<prior->second.refreshAfter) { continue; }
   const auto lease=shared_->lease;
   const auto policy=lane->policy;
   const auto creation=catalog->creationSeconds;
   const auto nonce=subscriptionPresenceNonce_;
   const auto end=now+std::chrono::seconds(5);
   auto prepared=std::make_shared<std::optional<SubscriptionPresenceProbe>>();
   const bool accepted=gateWithSourceAccess(end,[this,index,hash,prepared] {
    subscriptionPresencePending_=false;
    const auto selected=shared_->subscriptionSeeds.load();
    if (!*prepared || !selected || Clock::now()>=selected->expires
        || !std::ranges::binary_search(selected->publicationHashes,hash) || !lanes_[index]) {
     forgetLocalSubscriptionPresence(index,hash);
     return;
    }
    active_->operation->data.lanes[index]=true;
    if (!allowed(index)) { return; }
    auto& records=localSubscriptionPresence_[index];
    auto& keys=subscriptionPresenceKeys_[index];
    const auto& record=**prepared;
    const auto [entry,added]=records.try_emplace(hash,LocalSubscriptionPresence{record.key,{}});
    bool indexedNew=false;
    const auto discardUnpublished=qScopeGuard([&] {
     if (added && entry->second.refreshAfter==Clock::time_point{}) {
      if (indexedNew) { keys.erase(record.key); }
      records.erase(entry);
     }
    });
    if (entry->second.key!=record.key) { return; }
    const auto [indexed,fresh]=keys.try_emplace(record.key,hash);
    indexedNew=fresh;
    if (!fresh && indexed->second!=hash) { return; }
    entry->second.refreshAfter=Clock::now()+std::chrono::seconds(15);
    lookupSubscriptionPresence(index,std::make_shared<SubscriptionPresenceProbe>(std::move(**prepared)));
   },[lease,policy,creation,nonce,hash,end,prepared](std::stop_token stop,
       const storage::ProfileSourceAccess& access)->Broker::Result {
    if (stop.stop_requested() || Clock::now()>=end) {
     return std::unexpected(failure(storage::ErrorCode::Cancelled,"Subscription publication expired"));
    }
    auto permitted=policy->validate();
    if (!permitted) { return std::unexpected(permitted.error()); }
    const auto seed=search::readSavedSubscriptionSeed(*lease,access,{hash.data(),hash.size()},
        search::SubscriptionSeedKey::Publication,search::SubscriptionSeedNetwork::Public,creation);
    SubscriptionPresenceProbe probe;
    if (seed&&*seed&&(**seed).metainfo.presence) {
     const auto& presence=*(**seed).metainfo.presence;
     auto wire=search::encodeSubscriptionPresence(presence,nonce);
     if (!wire) { return Broker::Data{}; }
     probe.key.assign(presence.dhtKey.data(),presence.dhtKey.size());
     probe.value=std::move(*wire);
     probe.publicKey=(**seed).publicKey;
     probe.version=presence.version;
    } else {
     auto singleton=search::readSavedSingletonSubscriptionPresence(*lease,access,{hash.data(),hash.size()},
         search::SubscriptionSeedNetwork::Public,nonce);
     if (!singleton||!*singleton) { return Broker::Data{}; }
     probe.key.assign((**singleton).dhtKey.data(),(**singleton).dhtKey.size());
     probe.value=std::move((**singleton).wire);
    }
    prepared->emplace(std::move(probe));
    return Broker::Data{};
   },[this]{subscriptionPresencePending_=false;});
   if (accepted) {
    subscriptionPresencePending_=true;
    subscriptionPresenceLane_=(index+1)%localSubscriptionPresence_.size();
   }
   return;
  }
 }
}

bool Owner::associationCurrent(const AssociationLookup& job)const {
 const auto catalog=shared_->subscriptionSeeds.load();
 const auto now=Clock::now();
 return !closing_&&!resettingNetwork_&&job.epoch==networkEpoch_&&now<job.end&&catalog&&now<catalog->expires
     &&catalog->creationSeconds==job.creationSeconds&&std::ranges::binary_search(catalog->publicationHashes,job.source)
     &&lanes_[job.lane]&&lanes_[job.lane]->ready&&lanes_[job.lane]->actor;
}

void Owner::associationPermit(const std::shared_ptr<AssociationLookup>& job,core::MoveOnlyFunction<void()> effect,
    const std::shared_ptr<std::optional<std::int32_t>>& version) {
 if (!associationCurrent(*job)) { return; }
 const auto& lane=*lanes_[job->lane];
 const auto lease=shared_->lease;
 const auto end=std::min(job->end,Clock::now()+std::chrono::seconds(5));
 auto accepted=std::make_shared<bool>(false);
 static_cast<void>(gateWithSourceAccess(end,[this,job,accepted,effect=std::move(effect)]() mutable {
  if (!*accepted||!associationCurrent(*job)) { return; }
  active_->operation->data.lanes[job->lane]=true;
  if (allowed(job->lane)) { effect(); }
 },[lease,policy=lane.policy,versions=lane.versions,job,end,accepted,version](std::stop_token stop,
     const storage::ProfileSourceAccess& access)->Broker::Result {
  if (stop.stop_requested()||Clock::now()>=end) {
   return std::unexpected(failure(storage::ErrorCode::Cancelled,"Subscription association expired"));
  }
  auto permitted=policy->validate();
  if (!permitted) { return std::unexpected(permitted.error()); }
  const auto records=search::savedSubscriptionAssociationPublications(*lease,access,
      {job->source.data(),job->source.size()},search::SubscriptionSeedNetwork::Public,job->creationSeconds);
  if (!records||std::ranges::find(*records,job->record)==records->end()) { return Broker::Data{}; }
  if (version) {
   auto reserved=versions->next(QDateTime::currentMSecsSinceEpoch());
   if (!reserved) { return std::unexpected(reserved.error()); }
   version->emplace(*reserved);
  }
  *accepted=true;
  return Broker::Data{};
 }));
}

void Owner::publishSubscriptionAssociation(std::shared_ptr<AssociationLookup> job) {
 if (job->diversified||job->hits.size()>=10) { return; }
 auto version=std::make_shared<std::optional<std::int32_t>>();
 associationPermit(job,[this,job,version] {
  if (!*version) { return; }
  auto& network=*lanes_[job->lane];
  constexpr std::uint8_t anonymous=0x10,precious=0x20;
  const auto flags=static_cast<std::uint8_t>(anonymous|(job->hits.size()<3?precious:0));
  const std::string key(job->record.dhtKey.data(),job->record.dhtKey.size());
  const auto value=std::make_shared<const services::azureus_values::Value>(services::azureus_values::Value{
      **version,QDateTime::currentMSecsSinceEpoch(),{job->record.value.data(),job->record.value.size()},network.local,flags,0,-1});
  for (const auto& contact:job->destinations) {
   const auto peer=peerOf(contact);
   const auto protocol=contact.protocol;
   static_cast<void>(network.actor->requestStoreToken(peer,protocol,this,[this,job,key,value,peer,protocol](auto response) {
    if (!response||!associationCurrent(*job)) { return; }
    const auto* payload=std::get_if<udp::find::Decoded>(&*response);
    const auto* token=payload?std::get_if<udp::find::ReplyBody>(&payload->body()):nullptr;
    if (!token) { return; }
    associationPermit(job,[this,job,key,value,peer,protocol,nonce=token->randomId] {
     udp::StoreRequest request;
     request.randomId=nonce;
     request.keys={key};
     request.valueSets={{*value}};
     static_cast<void>(lanes_[job->lane]->actor->store(peer,protocol,std::move(request),this,[](auto){},std::chrono::seconds(10)));
    });
   },std::chrono::seconds(8)));
  }
 },version);
}

void Owner::lookupSubscriptionAssociation(std::shared_ptr<AssociationLookup> job) {
 const std::string_view key(job->record.dhtKey.data(),job->record.dhtKey.size());
 job->destinations=subscriptionDestinations(job->lane,key);
 nodes::NodeId id{};
 std::ranges::copy(key,id.begin());
 associationLookup_=job;
 auto& actor=*lanes_[job->lane]->actor;
 for (const auto& contact:job->destinations) {
  const auto queued=actor.findValue(peerOf(contact),contact.protocol,id,0,30,this,[this,job](auto response) {
   if (associationLookup_!=job||!associationCurrent(*job)) { return; }
   if (response) {
    const auto* reply=std::get_if<udp::lookup::ReplyBody>(&response->body());
    const auto* values=reply?std::get_if<udp::lookup::FoundValues>(&reply->result):nullptr;
    if (values) {
     job->diversified=job->diversified||values->diversification!=1;
     const std::string_view sid(job->record.value.data()+4,10);
     for (const auto& value:values->values) {
      if (job->hits.size()>=10) { break; }
      if (value.bytes.size()==job->record.value.size()&&std::string_view(value.bytes).substr(4)==sid) {
       job->hits.emplace(value.originator.id,value.bytes);
      }
     }
    }
    if (reply&&reply->continuation) { return; }
   }
   if (--job->pending==0) {
    associationLookup_.reset();
    publishSubscriptionAssociation(job);
   }
  },std::chrono::seconds(8));
  if (queued) { ++job->pending; }
 }
 if (!job->pending) { associationLookup_.reset(); }
}

void Owner::subscriptionAssociationTick() {
 const auto now=Clock::now();
 if (associationLookup_&&!associationCurrent(*associationLookup_)) { associationLookup_.reset(); }
 if (now<associationNext_||associationPreparing_||associationLookup_) { return; }
 associationNext_=now+std::chrono::seconds(1);
 const auto catalog=shared_->subscriptionSeeds.load();
 const bool current=catalog&&now<catalog->expires;
 for (std::size_t scan=0;scan<associationPositions_.size();++scan) {
  const auto lane=(associationLane_+scan)%associationPositions_.size();
  auto& positions=associationPositions_[lane];
  std::erase_if(positions,[&](const auto& item) {
   return !current||!std::ranges::binary_search(catalog->publicationHashes,item.first);
  });
  if (!current||catalog->publicationHashes.empty()||!lanes_[lane]||!lanes_[lane]->ready||!lanes_[lane]->actor) { continue; }
  const auto count=catalog->publicationHashes.size();
  for (std::size_t at=0;at<count;++at) {
   const auto hash=catalog->publicationHashes[associationCursors_[lane]++%count];
   auto& position=positions[hash];
   if (now<position.retry) { continue; }
   auto job=std::make_shared<AssociationLookup>();
   job->source=hash;job->lane=lane;job->epoch=networkEpoch_;job->end=now+std::chrono::seconds(30);
   job->creationSeconds=catalog->creationSeconds;
   auto selected=std::make_shared<std::optional<search::SavedSubscriptionAssociationPublication>>();
   const auto lease=shared_->lease;
   const auto policy=lanes_[lane]->policy;
   const bool queued=gateWithSourceAccess(now+std::chrono::seconds(5),[this,job,selected] {
    associationPreparing_=false;
    if (!associationCurrent(*job)) { return; }
    auto& position=associationPositions_[job->lane][job->source];
    if (!*selected) {
     position={0,Clock::now()+(position.next?std::chrono::minutes(10):std::chrono::seconds(30))};
     return;
    }
    active_->operation->data.lanes[job->lane]=true;
    if (allowed(job->lane)) {
     job->record=**selected;
     lookupSubscriptionAssociation(job);
     if (associationLookup_==job) { ++position.next; }
    }
   },[lease,policy,hash,offset=position.next,creation=catalog->creationSeconds,selected](std::stop_token stop,
       const storage::ProfileSourceAccess& access)->Broker::Result {
    if (stop.stop_requested()) { return std::unexpected(failure(storage::ErrorCode::Cancelled,"Subscription association cancelled")); }
    auto permitted=policy->validate();
    if (!permitted) { return std::unexpected(permitted.error()); }
    const auto records=search::savedSubscriptionAssociationPublications(*lease,access,{hash.data(),hash.size()},
        search::SubscriptionSeedNetwork::Public,creation);
    if (records&&offset<records->size()) { selected->emplace(records->at(offset)); }
    return Broker::Data{};
   },[this]{associationPreparing_=false;});
   if (queued) {
    associationPreparing_=true;
    associationLane_=(lane+1)%associationPositions_.size();
   }
   return;
  }
 }
}

void Owner::registerSubscriptionSeedRead(std::size_t lane) {
 static_cast<void>(lanes_[lane]->actor->registerTransferHandler(subscriptionSeedReadHandler(),false,this,
     [this,lane](auto request){receiveSubscriptionSeedRead(lane,std::move(request));},
     [this,lane]()->std::optional<std::uint64_t>{
       if(!closing_&&allowed(lane)) { return networkEpoch_; }
       return {};
     },udp::TransferMode::Read));
}

void Owner::receiveSubscriptionSeedRead(std::size_t lane,std::shared_ptr<const udp::TransferRequest> request) {
 if(closing_||!request||!lanes_[lane]||!lanes_[lane]->ready||request->sourceRevision!=networkEpoch_
     ||request->request.size()!=20) { return; }
 const auto creation=currentSubscriptionSeed(*shared_,request->request);
 if(!creation) { return; }
 const auto end=std::min(request->deadline,Clock::now()+std::chrono::seconds(5));
 const auto policy=lanes_[lane]->policy;
 const auto lease=shared_->lease;
 auto reply=std::make_shared<std::optional<std::string>>();
 gateWithSourceAccess(end,[this,lane,request,reply,creation]{
  if(!*reply||request->sourceRevision!=networkEpoch_
      ||currentSubscriptionSeed(*shared_,request->request)!=creation) { return; }
  active_->operation->data.lanes[lane]=true;
  if(allowed(lane)) { static_cast<void>(lanes_[lane]->actor->answerTransfer(request->receipt,std::move(**reply))); }
 },[policy,lease,request,reply,end,creation=*creation](std::stop_token stop,
     const storage::ProfileSourceAccess& access)->Broker::Result {
  if(stop.stop_requested()||Clock::now()>=end) {
   return std::unexpected(failure(storage::ErrorCode::Cancelled,"Subscription read expired"));
  }
  auto permitted=policy->validate();
  if(!permitted) { return std::unexpected(permitted.error()); }
  const auto seed=search::readSavedSubscriptionSeed(*lease,access,request->request,search::SubscriptionSeedKey::DdbLookup,
      search::SubscriptionSeedNetwork::Public,creation);
  if(seed&&*seed) {
   auto encoded=search::subscriptionSeedDdbResponse((**seed).metainfo);
   if(encoded) { reply->emplace(std::move(*encoded)); }
  }
  return Broker::Data{};
 });
}
