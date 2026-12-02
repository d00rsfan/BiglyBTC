// SPDX-License-Identifier: GPL-2.0-or-later
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
namespace {
ui::SubscriptionDiscoveryPresentation discoveryPresentation(ui::SubscriptionDiscoveryKey key,
    bool finished,QString status,const std::vector<search::SubscriptionSavedRow>& rows={}) {
  auto result=std::make_shared<ui::SubscriptionDiscoveryPacket>();
  result->key=key;
  result->finished=finished;
  result->status=std::move(status);
  for (const auto& row:rows) {
    result->rows.push_back({QByteArray::fromStdString(row.selected.shortId),row.name.left(2048),row.subscribed});
  }
  return result;
 }

bool subscriptionTorrentDownloadEnabled(const storage::ProfileLease& lease) {
  const auto settings=storage::ConfigFile::load(lease,"biglybt.config");
  if (!settings) { return settings.error().code==storage::ErrorCode::Missing; }
  const auto* value=settings->document().find("subscriptions.config.dl_subs_enable");
  return settings->recoverySource()==storage::RecoverySource::Primary&&
      (!value||(value->type==core::Node::Type::Integer&&static_cast<std::int32_t>(value->integer)!=0));
}
}
#endif

void SessionBridge::postSubscriptionDiscovery(ui::SubscriptionDiscoveryPresentation result) {
  QMetaObject::invokeMethod(this,[this,result=std::move(result)] {
    if (!profileClosed_&&!closingSession_&&publishedColumnLayoutSession_==result->key.session) {
      emit subscriptionDiscoveryReady(result);
    }
  },Qt::QueuedConnection);
}

bool SessionBridge::findSubscriptions(ui::SubscriptionDiscoveryCommand command) {
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
  const auto requestKey=command.key;
  const auto hex=command.hash.toLatin1();
  if (profileClosed_||closingSession_||busy_||!requestKey.request||requestKey.session!=publishedColumnLayoutSession_
      ||!command.receiver||command.receiver->stop_requested()||(hex.size()!=40&&hex.size()!=64)) { return false; }
  const auto hash=core::TorrentHash::parse(QByteArray::fromHex(hex).toStdString());
  if (!hash||QString::fromStdString(hash->hex()).compare(command.hash,Qt::CaseInsensitive)!=0) { return false; }
  const auto submitted=worker_.submit([this,command=std::move(command),hash=*hash](std::stop_token stop) mutable -> core::WorkResult {
    const auto key=command.key;
    const auto refused=[this,key](QString status) { postSubscriptionDiscovery(discoveryPresentation(key,true,std::move(status))); };
    if (stop.stop_requested()||command.receiver->stop_requested()||!host_||host_->columnLayoutSession!=key.session) { return {}; }
    try {
      auto& host=*host_;
      if (host.subscriptionDiscovery) {
        if (!host.subscriptionDiscovery->command.receiver->stop_requested()) {
          refused(tr("Close the current subscription search before opening another."));
          return {};
        }
        pollSubscriptionDiscovery(true);
      }
      if (!host.rssFetchAllowed()||guardedLibraryRecovery(host.lease)
          ||!storage::requireNoPendingSubscriptionAcquisition(host.lease)) {
        refused(tr("Subscription discovery is unavailable for this profile."));
        return {};
      }
      const auto route=host.route(hash);
      if (route==Host::Route::Public||route==Host::Route::Mixed) {
        if (!host.publicSubscriptionTarget(hash)) {
          refused(tr("The selected torrent has no available Public subscription discovery source."));
          return {};
        }
        const auto request=host.chats->findSubscriptionAssociations(host.lease,hash);
        if (!request) { refused(text(request.error().message));return {}; }
        Host::SubscriptionDiscovery job;
        job.command=std::move(command);
        job.publicTorrent=hash;
        job.publicOwner=host.chats.get();
        job.publicRequest=*request;
        job.deadline=std::chrono::steady_clock::now()+std::chrono::minutes(1);
        host.subscriptionDiscovery=std::move(job);
        postSubscriptionDiscovery(discoveryPresentation(key,false,tr("Looking up subscriptions on the Public network…")));
        return {};
      }
      if (route!=Host::Route::I2p) {
        refused(tr("The selected torrent has no available subscription discovery source."));
        return {};
      }
      if (host.stoppedPrivateSubscriptionTarget(hash)) {
        const auto opened=host.openStoppedSubscriptionDiscovery(hash);
        if (!opened) { refused(text(opened.error().message));return {}; }
        Host::SubscriptionDiscovery job;
        job.command=std::move(command);
        job.privateOwner=host.i2p.get();
        job.stoppedPrivateTorrent=hash;
        job.deadline=std::chrono::steady_clock::now()+std::chrono::minutes(2);
        host.subscriptionDiscovery=std::move(job);
        postSubscriptionDiscovery(discoveryPresentation(key,false,tr("Looking up subscriptions over I2P…")));
        return {};
      }
      if (!host.i2p) {
        refused(tr("The selected torrent has no available subscription discovery source."));
        return {};
      }
      const auto rows=host.i2p->observations();
      const auto selected=std::ranges::find(rows,hash,&OwnedI2pService::TorrentObservation::hash);
      if (selected==rows.end()||!selected->value.current||selected->value.phase!=OwnedI2pService::Phase::Active) {
        refused(tr("The selected torrent has no active private I2P discovery source."));
        return {};
      }
      Host::SubscriptionDiscovery job;
      const auto request=host.i2p->findSubscriptionAssociations(hash);
      if (!request) { refused(text(request.error().message));return {}; }
      job.command=std::move(command);
      job.privateOwner=host.i2p.get();
      job.providerGeneration=selected->value.generation;
      job.torrentAdmission=selected->value.admission;
      job.associationRequest=*request;
      job.deadline=std::chrono::steady_clock::now()+std::chrono::minutes(1);
      host.subscriptionDiscovery=std::move(job);
      postSubscriptionDiscovery(discoveryPresentation(key,false,tr("Looking up subscriptions over I2P…")));
    } catch (...) { refused(tr("The subscription search could not start.")); }
    return {};
  });
  return submitted.has_value();
#else
  (void)command;
  return false;
#endif
}

void SessionBridge::finishSubscriptionDiscovery(QString status) {
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
  if (!host_||!host_->subscriptionDiscovery) { return; }
  auto& host=*host_;
  auto& job=*host.subscriptionDiscovery;
  job.platformRequest.reset();
  if (host.chats&&job.publicRequest&&(!job.publicTorrent||host.chats.get()==job.publicOwner)) {
    host.chats->cancelSubscriptionLookup(host.lease,job.publicRequest);
  }
  if (host.i2p&&host.i2p.get()==job.privateOwner&&job.associationRequest) {
    const auto generation=host.i2p->observation().generation;
    if (!generation||generation==job.providerGeneration) {
      host.i2p->cancelSubscriptionAssociations(job.associationRequest);
      if (job.bodyRequested) { static_cast<void>(host.i2p->takeDiscoveredSubscriptionPayload(job.associationRequest)); }
    }
  }
  if (job.publicTorrent&&job.bodyRequested&&host.engine) { host.engine->cancelPublicSubscriptionDownload(); }
  job.publicRequest=job.associationRequest=0;
  job.bodyRequested=false;
  job.stage=Host::SubscriptionDiscovery::Stage::Finished;
  job.publication.reset();
  job.hints.clear();
  job.candidates.clear();
  auto receiver=job.command.receiver;
  if (receiver->stop_requested()) { host.subscriptionDiscovery.reset();return; }
  postSubscriptionDiscovery(discoveryPresentation(job.command.key,true,std::move(status),job.rows));
#else
  (void)status;
#endif
}

void SessionBridge::pollSubscriptionDiscovery(bool profileReady) {
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
  if (!host_||!host_->subscriptionDiscovery) { return; }
  auto& host=*host_;
  auto& job=*host.subscriptionDiscovery;
  using Stage=Host::SubscriptionDiscovery::Stage;
  try {
    if (job.command.receiver->stop_requested()) { finishSubscriptionDiscovery(tr("Cancelled"));return; }
    if (job.stage==Stage::Finished) { return; }
    if (!profileReady||!host.rssFetchAllowed()) {
      finishSubscriptionDiscovery(tr("The torrent's subscription discovery source changed."));
      return;
    }
    const bool anonymous=!job.publicTorrent;
    const bool current=job.stoppedPrivateTorrent ? host.i2p&&host.i2p.get()==job.privateOwner&&
        host.stoppedPrivateSubscriptionTarget(*job.stoppedPrivateTorrent)&&
        (!job.providerGeneration||job.providerGeneration==host.i2p->observation().generation) :
        anonymous ? host.i2p&&host.i2p.get()==job.privateOwner&&
        std::ranges::any_of(host.i2p->observations(),[&](const auto& row) {
          return row.value.current&&row.value.phase==OwnedI2pService::Phase::Active&&
              row.value.admission==job.torrentAdmission&&row.value.generation==job.providerGeneration;
        }) : host.chats.get()==job.publicOwner&&host.publicSubscriptionTarget(*job.publicTorrent);
    if (!current) {
      finishSubscriptionDiscovery(tr("The torrent's subscription discovery source changed."));
      return;
    }
    if (std::chrono::steady_clock::now()>=job.deadline) {
      finishSubscriptionDiscovery(job.rows.empty()?tr("The subscription search timed out."):tr("The search timed out. Verified subscriptions are listed."));
      return;
    }
    const auto showSaved=[&](const std::array<char,10>& shortId) {
      const auto catalog=ensureSubscriptions().catalog(host.lease,job.command.key.session);
      if (!catalog) {
        finishSubscriptionDiscovery(subscription_bridge_detail::failure(catalog.error()));
        return false;
      }
      const std::string_view sid(shortId.data(),shortId.size());
      const auto row=std::ranges::find_if(*catalog,[&](const auto& current) {
        return current.anonymous==anonymous&&current.selected.shortId==sid;
      });
      if (row!=catalog->end()) { job.rows.push_back(*row); }
      postSubscriptionDiscovery(discoveryPresentation(job.command.key,false,tr("Retrieving subscription definitions…"),job.rows));
      return true;
    };
    if (job.stage==Stage::Associations) {
      if (job.stoppedPrivateTorrent&&!job.associationRequest) {
        const auto owner=host.i2p->observation();
        if (owner.phase==OwnedI2pService::Phase::Prepared||owner.phase==OwnedI2pService::Phase::Starting) { return; }
        const auto request=host.i2p->findStoppedSubscriptionAssociations(*job.stoppedPrivateTorrent);
        if (!request) { finishSubscriptionDiscovery(text(request.error().message));return; }
        job.associationRequest=*request;
        job.providerGeneration=owner.generation;
      }
      auto found=anonymous ? host.i2p->takeSubscriptionAssociations(job.associationRequest) :
          host.chats->takeSubscriptionAssociations(host.lease,job.publicRequest);
      if (!found) { finishSubscriptionDiscovery(text(found.error().message));return; }
      if (!*found) { return; }
      if (!anonymous) { job.publicRequest=0; }
      const auto saved=ensureSubscriptions().catalog(host.lease,job.command.key.session);
      if (!saved) { finishSubscriptionDiscovery(subscription_bridge_detail::failure(saved.error()));return; }
      for (const auto& hint:**found) {
        const std::string sid(hint.shortId.data(),hint.shortId.size());
        const auto known=std::ranges::find_if(*saved,[&](const auto& row) {
          return row.anonymous==anonymous&&row.selected.shortId==sid&&(!row.issue||*row.issue==search::SubscriptionValueError::Unsupported);
        });
        if (known==saved->end()) { job.hints.push_back(hint); }
        else { job.rows.push_back(*known); }
      }
      job.stage=Stage::Platform;
      if (!job.hints.empty()) {
        postSubscriptionDiscovery(discoveryPresentation(job.command.key,false,tr("Retrieving subscription definitions…"),job.rows));
      }
    }
    if (job.stage==Stage::Platform) {
      if (!anonymous&&ownedLoopbackChatTransport_) { job.platformUnavailable=true; }
      if (!job.hints.empty()&&!job.platformUnavailable) {
        const auto shortId=job.hints.front().shortId;
        using FetchError=search::SubscriptionPlatformFetchError;
        if (!job.platformRequest) {
          auto request=search::SubscriptionPlatformFetch::open(host.lease,shortId,
              job.command.receiver->get_token(),job.deadline,anonymous);
          if (request) { job.platformRequest=std::move(*request);return; }
          if (request.error()==FetchError::Cancelled) { finishSubscriptionDiscovery(tr("Cancelled"));return; }
          job.platformUnavailable=request.error()==FetchError::Unavailable;
        } else {
          auto result=job.platformRequest->poll(host.lease);
          if (result&&!*result) { return; }
          job.platformRequest.reset();
          if (!result&&result.error()==FetchError::Cancelled) { finishSubscriptionDiscovery(tr("Cancelled"));return; }
          // A failed request falls back for this ID. Later IDs still try the platform.
          if (result) {
            if (job.command.receiver->stop_requested()) { finishSubscriptionDiscovery(tr("Cancelled"));return; }
            const auto saved=search::installPlatformSubscription(host.lease,shortId,**result,anonymous);
            if (saved) {
              job.hints.pop_front();
              static_cast<void>(showSaved(shortId));
              return;
            }
            if (saved.error()!=search::SavedRssSourceError::Malformed&&saved.error()!=search::SavedRssSourceError::Unsupported&&
                saved.error()!=search::SavedRssSourceError::Limit) {
              finishSubscriptionDiscovery(tr("The subscription could not be saved safely."));
              return;
            }
          }
        }
      }
      job.stage=Stage::Publication;
    }
    if (job.stage==Stage::Publication) {
      if (!host.chats&&(job.publicRequest||!job.hints.empty())) {
        if (job.publicRequest) { job.publicRequest=0; }
        else { job.hints.pop_front(); }
        job.publicUnavailable=true;
        job.stage=Stage::Platform;
        return;
      }
      if (job.publicRequest) {
        auto found=host.chats->takeSubscriptionPublications(host.lease,job.publicRequest);
        if (found&&!*found) { return; }
        job.publicRequest=0;
        if (found) {
          for (auto& publication:**found) {
            if (const auto* singleton=std::get_if<search::SingletonSubscriptionPublication>(&publication)) {
              if (singleton->anonymous!=anonymous) { continue; }
              if (job.command.receiver->stop_requested()) { finishSubscriptionDiscovery(tr("Cancelled"));return; }
              const auto saved=search::installSingletonSubscription(host.lease,*singleton);
              if (saved) {
                job.candidates.clear();
                job.stage=Stage::Platform;
                static_cast<void>(showSaved(singleton->shortId));
                return;
              }
              if (saved.error()!=search::SavedRssSourceError::Malformed&&saved.error()!=search::SavedRssSourceError::Unsupported) {
                finishSubscriptionDiscovery(tr("The subscription could not be saved safely."));
                return;
              }
            } else {
              job.candidates.push_back(std::move(std::get<search::DiscoveredSubscriptionPublication>(publication)));
            }
          }
        }
        if (job.candidates.empty()) {
          job.unresolved=true;
          job.stage=Stage::Platform;
          return;
        }
        job.stage=Stage::Metainfo;
      } else if (!job.hints.empty()) {
        const auto found=host.chats->findSubscriptionPublication(host.lease,job.hints.front());
        if (!found&&found.error().code==storage::ErrorCode::Busy) { return; }
        job.hints.pop_front();
        if (found) { job.publicRequest=*found; }
        else {
          job.unresolved=true;
          job.stage=Stage::Platform;
        }
        return;
      } else {
        QString status;
        if (job.rows.empty()) {
          if (job.publicUnavailable) { status=tr("Public DHT is unavailable to check for new subscriptions."); }
          else { status=job.unresolved?tr("No subscriptions could be verified."):tr("No subscriptions found."); }
        } else if (std::ranges::all_of(job.rows,&search::SubscriptionSavedRow::subscribed)) {
          status=tr("All matching subscriptions are already subscribed.");
        } else { status=tr("Select a subscription to subscribe."); }
        finishSubscriptionDiscovery(std::move(status));
        return;
      }
    }
    if (job.stage==Stage::Metainfo) {
      if (!host.chats||!subscriptionTorrentDownloadEnabled(host.lease)) {
        if (host.chats&&job.publicRequest) { host.chats->cancelSubscriptionLookup(host.lease,job.publicRequest); }
        job.publicRequest=0;
        job.publicUnavailable=!host.chats;
        job.unresolved=true;
        job.publication.reset();
        job.candidates.clear();
        job.stage=Stage::Platform;
        return;
      }
      if (job.publicRequest) {
        auto result=host.chats->takeSubscriptionMetainfo(host.lease,job.publicRequest);
        if (result&&!*result) { return; }
        job.publicRequest=0;
        if (result) {
          auto& verified=**result;
          const bool started=anonymous ?
              bool(host.i2p->downloadDiscoveredSubscription(job.associationRequest,*job.publication,std::move(verified.bytes))) :
              host.engine&&bool(host.engine->downloadPublicSubscription(host.lease,*job.publication,std::move(verified.bytes),
                  verified.contributor,job.command.receiver->get_token(),job.deadline,verified.peers));
          if (started) {
            job.bodyRequested=true;
            job.stage=Stage::Body;
            return;
          }
        }
        job.unresolved=true;
        job.publication.reset();
      }
      while (!job.candidates.empty()) {
        job.publication=std::move(job.candidates.front());
        job.candidates.pop_front();
        if (const auto requested=host.chats->findSubscriptionMetainfo(host.lease,*job.publication)) {
          job.publicRequest=*requested;
          return;
        }
        job.unresolved=true;
      }
      job.publication.reset();
      job.stage=Stage::Platform;
      return;
    }
    if (job.stage==Stage::Body) {
      if (!subscriptionTorrentDownloadEnabled(host.lease)||(!anonymous&&!host.engine)) {
        finishSubscriptionDiscovery(tr("Subscription downloads are unavailable."));
        return;
      }
      auto result=anonymous?host.i2p->takeDiscoveredSubscriptionPayload(job.associationRequest):
          host.engine->takePublicSubscriptionPayload();
      if (!result) { return; }
      job.bodyRequested=false;
      if (*result) {
        if (job.command.receiver->stop_requested()) { finishSubscriptionDiscovery(tr("Cancelled"));return; }
        auto saved=search::installDiscoveredSubscription(host.lease,*job.publication,std::move(**result),anonymous);
        if (!saved) { finishSubscriptionDiscovery(tr("The subscription could not be saved safely."));return; }
        if (!showSaved(job.publication->associationIdentity().shortId)) { return; }
        job.candidates.clear();
      } else { job.unresolved=true; }
      job.publication.reset();
      job.stage=Stage::Metainfo;
    }
  } catch (...) {
    finishSubscriptionDiscovery(tr("Subscription discovery could not continue."));
  }
#else
  (void)profileReady;
#endif
}

bool SessionBridge::subscribeToDiscovery(ui::SubscriptionDiscoveryKey key,QByteArray sid) {
#ifdef BIGLYBTC_HOST_GENERAL_CHATS
  if (profileClosed_||closingSession_||busy_||key.session!=publishedColumnLayoutSession_||!key.request||sid.size()!=10) { return false; }
  return worker_.submit([this,key,sid=std::move(sid)](std::stop_token stop)->core::WorkResult {
    if (stop.stop_requested()||!host_||host_->columnLayoutSession!=key.session||!host_->subscriptionDiscovery) { return {}; }
    auto& host=*host_;
    auto& job=*host.subscriptionDiscovery;
    if (job.command.key!=key||job.command.receiver->stop_requested()||job.stage!=Host::SubscriptionDiscovery::Stage::Finished) { return {}; }
    const auto selected=std::ranges::find_if(job.rows,[&](const auto& row){return row.selected.shortId==sid.toStdString();});
    QString status=tr("The subscription changed before it could be saved.");
    if (selected!=job.rows.end()&&host.rssFetchAllowed()&&!guardedLibraryRecovery(host.lease)
        &&(!job.publicTorrent||host.publicSubscriptionTarget(*job.publicTorrent))
        &&(!job.stoppedPrivateTorrent||host.stoppedPrivateSubscriptionTarget(*job.stoppedPrivateTorrent))
        &&search::subscribeDiscoveredSubscription(host.lease,selected->selected,!job.publicTorrent)) {
      selected->subscribed=true;
      host.nextI2pSubscriptionSeedScan={};
      status=tr("Subscribed.");
      QMetaObject::invokeMethod(this,[this,key] {
        if (!profileClosed_&&!closingSession_&&publishedColumnLayoutSession_==key.session) { emit subscriptionHistoryChanged(key.session); }
      },Qt::QueuedConnection);
    }
    postSubscriptionDiscovery(discoveryPresentation(key,true,std::move(status),job.rows));
    return {};
  }).has_value();
#else
  (void)key;(void)sid;
  return false;
#endif
}
