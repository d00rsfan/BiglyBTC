// SPDX-License-Identifier: GPL-2.0-or-later
std::expected<RpcTorrentAddReceipt, storage::Error> SessionBridge::addLocalRpcTorrent(
    const RpcTorrentAddRequest& request, const std::string& originalPluginDirectory) {
  using Code = storage::ErrorCode;
  const auto error = [](Code code, const char* message) { return std::unexpected(storage::Error{code, message}); };
  if (!host_ || !host_->normalNetwork || !host_->engine || !host_->engine->managedAvailable() ||
      host_->i2pOptions || host_->fileRecoveryRequired || host_->recoveryDrainStarted || host_->replacementReviewOnly) {
    return error(Code::Unsupported, "A current ordinary Public download owner is required");
  }
  auto& host = *host_;
  try {
    const auto control = take(host.lease.prioritizeControls());
    if (guardedLibraryRecovery(host.lease) || (request.magnet.isEmpty() && !host.canAllocateOrdinaryRpcId()) ||
        storage::hasPendingOriginalCompaction(host.lease) || storage::hasPendingTorrentIntake(host.lease)) {
      return error(Code::Conflict, "Resolve the pending profile or torrent work before adding a new torrent");
    }
    take(storage::requireNoPendingSubscriptionAcquisition(host.lease));
    const auto profile = take(storage::readRpcProfileSnapshot(host.lease, originalPluginDirectory));
    if (!profile.nextId || *profile.nextId <= 0 || !profile.issues.empty() || !profile.counterWrongTypes.empty() ||
        !profile.library.inventoryIssues.empty() || profile.library.cacheWarning || !profile.library.cacheIssues.empty()) {
      return error(Code::Conflict, "Current RPC identity inventory and sequence are required");
    }

    if (!request.magnet.isEmpty()) {
      if (!host.localRpc || request.directory.isEmpty() || request.pauseAfterImport) {
        return error(Code::Unsupported, "Select a save directory without automatic pause for magnets");
      }
      auto& rpc = *host.localRpc;
      auto intent = take(engine::parseMagnetIntent(request.magnet.toStdString(),
          platform::pathFromUtf8(request.directory.toStdString()), request.stopped, host.networkPolicy));
      const auto& hash = intent.hash;
      const auto key = text(hash.hex());
      const auto pending = take(engine::readPendingMagnets(host.lease, host.networkPolicy));
      if (rpc.pendingMagnet_ && pending.size() == 1 && pending.front().hash == hash &&
          pending.front().uri == intent.uri && pending.front().destination == intent.destination &&
          rpc.pendingMagnet_->receipt.hash == key && pending.front().sourceEntry == rpc.pendingMagnet_->source) {
        if (std::ranges::any_of(host.pendingMagnets(), [&](const auto& row) {
              return row.hash == hash && row.phase == engine::MagnetPhase::Retiring;
            })) {
          return error(Code::Conflict, "Wait for magnet cancellation to finish");
        }
        auto duplicate = rpc.pendingMagnet_->receipt;
        duplicate.duplicate = true;
        return duplicate;
      }
      if (rpc.pendingMagnet_ || !host.pendingTargets.empty() || !pending.empty() || host.incompleteRpcImport(hash) ||
          take(storage::SchedulerService::hasSavedOwnership(host.lease, hash))) {
        return error(Code::Conflict, "Resolve pending metadata or saved ownership before adding a magnet");
      }
      for (const auto& row : profile.identities) {
        if (!row.archived && row.hash == hash && !row.metadataDownload && row.id && *row.id > 0 &&
            std::ranges::count(profile.identities, row.id, &storage::PersistedRpcIdentity::id) == 1 &&
            std::ranges::count(profile.identities, row.hash, &storage::PersistedRpcIdentity::hash) == 1) {
          const auto details = take(engine::queryTorrent(host.lease, hash));
          return RpcTorrentAddReceipt{key, text(details.name), *row.id, true, {}};
        }
      }
      auto name = intent.displayName.empty() ? request.friendlyName : text(intent.displayName);
      if (name.isEmpty()) { name = text(engine::pendingMagnetKey(hash)); }
      RpcTorrentAddReceipt receipt{key, QStringLiteral("Magnet download for '%1'").arg(name), {}, false, {}};
      intent.addedMillis = wallMillis();
      engine::PendingRpcIdentity identity{rpc.lastMagnetId_, originalPluginDirectory, receipt.name.toStdString()};
      engine::PendingMagnet saved;
      take(host.publishPending(hash, [&]() -> std::expected<void, storage::Error> {
        auto queued = engine::queuePendingRpcMagnet(host.lease, intent, host.networkPolicy, identity);
        if (!queued) { return std::unexpected(queued.error()); }
        saved = std::move(*queued);
        return {};
      }));
      receipt.id = rpc.lastMagnetId_ = identity.id;
      rpc.revision_ = 0;
      rpc.pendingMagnet_ = LocalRpcService::PendingMagnet{receipt, saved.sourceEntry, *intent.addedMillis / 1000};
      try {
        host.refreshMagnetScheduler();
        const auto started = host.startPending(saved);
        if (!started) {
          host.admissionFailures.insert_or_assign(hash.hex(), started.error());
          receipt.warning = tr("Magnet saved. Metadata resolution could not start.");
        } else { host.admissionFailures.erase(hash.hex()); }
        const auto snapshot = host.query({});
        QMetaObject::invokeMethod(this, [this, snapshot, session = host.columnLayoutSession] {
          if (!profileClosed_ && session == publishedColumnLayoutSession_) { emit snapshotReady(snapshot); }
        }, Qt::QueuedConnection);
      } catch (...) {
        receipt.warning = tr("Magnet saved. Reload to check metadata resolution.");
      }
      if (rpc.pendingMagnet_) { rpc.pendingMagnet_->receipt.warning = receipt.warning; }
      return receipt;
    }

    QTemporaryDir temporary;
    if (!temporary.isValid()) { return error(Code::Io, "Could not prepare temporary torrent metainfo"); }
    QFile source(temporary.filePath(QStringLiteral("intake.torrent")));
    if (!source.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
        source.write(request.metainfo) != request.metainfo.size() || !source.flush()) {
      return error(Code::Io, "Could not save temporary torrent metainfo");
    }
    source.close();
    const auto names = take(storage::readOriginalFilenameContext(host.lease));
    const auto metadata = take(storage::inspectTorrentIntake(platform::pathFromUtf8(source.fileName().toUtf8().toStdString()),
        {}, names.conversions, names.decoderShowAll));
    const auto& hash = metadata.hash();
    RpcTorrentAddReceipt receipt{QString::fromStdString(hash.hex()), text(metadata.layout().name), {}, false, {}};

    const storage::PersistedRpcIdentity* existing = nullptr;
    bool qualifiedSequence = true;
    std::set<std::int64_t> issued;
    for (const auto& row : profile.identities) {
      if (!row.hash || !row.id || row.origin == storage::RpcIdOrigin::Backup || *row.id < 0) {
        qualifiedSequence = false;
      }
      if (row.id && *row.id > 0 && !issued.insert(*row.id).second) { qualifiedSequence = false; }
      if (row.hash == hash) {
        if (existing || row.metadataDownload) { return error(Code::Conflict, "The torrent identity is ambiguous or awaiting metadata"); }
        existing = &row;
      }
    }
    if (existing) {
      if (existing->archived) { return error(Code::Conflict, "Restore the existing archived torrent before adding it"); }
      receipt.duplicate = true;
      if (existing->id && *existing->id > 0 &&
          std::ranges::count(profile.identities, existing->id, &storage::PersistedRpcIdentity::id) == 1) {
        receipt.id = *existing->id;
      } else if (qualifiedSequence) {
        const auto managed = host.engine->managedDownloads();
        if (std::ranges::none_of(managed, [&](const auto& row) { return row.hash == hash && row.retained; })) {
          const auto id = storage::allocateRpcIdentity(host.lease, originalPluginDirectory, hash, storage::RpcIdentityMember::Stopped);
          if (id) { receipt.id = *id; }
        }
      }
      if (!receipt.id) { receipt.warning = tr("The existing torrent's RPC ID is unavailable."); }
      if (host.incompleteRpcImport(hash)) {
        if (!receipt.warning.isEmpty()) { receipt.warning += QStringLiteral(" "); }
        receipt.warning += tr("The original import is incomplete. Review its category and tags before starting.");
      }
      if (const auto details = engine::queryTorrent(host.lease, hash)) { receipt.name = text(details->name); }
      return receipt;
    }
    const auto incoming = core::Document::parse(request.metainfo.toStdString(), storage::compatibleConfigLimits());
    if (!incoming) { return error(Code::InvalidFormat, "Invalid original torrent document"); }
    const auto importedId = storage::readOriginalPluginLongMap(incoming->find("attributes"), "xmwebui", "xmui.dl.id");
    const auto* incomingAttributes = incoming->find("attributes");
    const auto flags = core::originalDownloadFlags(incomingAttributes);
    if (!flags || (*flags & core::OriginalMetadataDownloadFlag)) {
      return error(Code::InvalidFormat, "Complete torrent metainfo cannot request metadata-only mode");
    }
    if (!importedId || *importedId != 0 ||
        (incomingAttributes && incomingAttributes->find("Plugin.xmwebui.xmui.dl.id"))) {
      return error(Code::InvalidFormat, "Torrent metainfo cannot supply a profile RPC ID");
    }
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    if (profile.identities.size() >= 100000 || !qualifiedSequence || *profile.nextId >= maximum || (!issued.empty() && *issued.rbegin() >= maximum - 1)) {
      return error(Code::Conflict, "The original RPC identity sequence cannot allocate a new torrent");
    }
    if (request.directory.isEmpty()) { return error(Code::InvalidFormat, "Select a download directory"); }
    take(storage::readOriginalFilenameContext(host.lease, true));
    // The ID allocator cannot publish over a recovered profile, including
    // an empty backup archive that has no rows in the identity snapshot.
    for (const auto* file : {"biglybt.config", "dlarchive.config"}) {
      const auto saved = storage::ConfigFile::load(host.lease, file);
      if (!saved && saved.error().code == Code::Missing && std::string_view(file) == "dlarchive.config") { continue; }
      if (!saved || saved->recoverySource() != storage::RecoverySource::Primary) {
        return error(Code::Conflict, "Resolve the RPC configuration or archive recovery before adding torrents");
      }
    }
    namespace state = storage::detail;
    if (take(state::stateStampAt(host.lease.directoryHandle(), "active"))) {
      const auto active = take(state::openStateDirectory(host.lease.directoryHandle(), "active"));
      for (const auto& file : {std::string("cache.dat.saving"), std::string("cache.dat.bak.saving"),
                              hash.hex() + ".dat.saving", hash.hex() + ".dat.bak.saving"}) {
        if (take(state::stateStampAt(active.get(), file))) {
          return error(Code::Conflict, "Resolve pending torrent state recovery before adding torrents");
        }
      }
    }
    std::unique_ptr<storage::CategoryStore> categories;
    storage::CategorySnapshot definitions;
    auto checkedMetadata = metadata;
    if (request.category) {
      if (host.categoryStore && host.categoryStore->recoveryRequired()) {
        return error(Code::Conflict, "Resolve category recovery before adding torrents");
      }
      categories = take(storage::CategoryStore::open(host.lease));
      definitions = take(categories->snapshot());
      const auto prepared = core::editSavedCategories(definitions.categories()->source->originalBytes(),
          core::SavedCategoryCreate{*request.category});
      if (!definitions.writable() || !prepared) {
        return error(Code::Conflict, "Cannot prepare the requested torrent category");
      }
      checkedMetadata = metadata.checkingCategory(std::string(prepared->value.source->originalBytes()), *request.category);
    }
    std::vector<core::SavedTagEdit> tagEdits;
    std::unique_ptr<storage::ManualTagStore> newTagStore;
    storage::ManualTagSnapshot tagBasis;
    std::shared_ptr<const core::Document> tagPlan;
    bool needsTagEdit = !request.tags.isEmpty();
    if (!needsTagEdit) {
      const auto view = take(storage::readSavedDownloadTagsView(host.lease));
      needsTagEdit = view.snapshot && std::ranges::any_of(view.snapshot->tags, [&](const auto& tag) {
        return std::ranges::contains(tag.uniqueHashes, hash);
      });
    }
    if (needsTagEdit) {
      if (!host.tagManagerAtOpen || !host.tagManagerAtOpen->enabled() || !host.tagManagerAtOpen->matches(host.lease) ||
          host.manualTagEnded || hash.bytes().size() != 20) {
        return error(Code::Unsupported, "A current manual tag manager and original torrent identity are required");
      }
      if (host.manualTagStore && host.manualTagStore->recoveryRequired()) {
        return error(Code::Conflict, "Resolve manual tag recovery before adding torrents");
      }
      // The identity binder cannot exclude aliases with other full v2 keys.
      if (std::ranges::any_of(profile.library.items, [](const auto& item) {
            return !item.saved.hash || item.saved.hash->bytes().size() != 20;
          })) {
        return error(Code::Unsupported, "Manual tags require unambiguous original download keys");
      }
      // A rejected request must not clear constraint diagnostics, resume paused
      // processing, or invalidate a displayed editor generation.
      newTagStore = take(storage::ManualTagStore::open(host.lease));
      tagBasis = take(newTagStore->snapshot());
      if (host.manualTagStore) {
        const auto current = take(host.manualTagStore->snapshot());
        if (!current.sameSource(tagBasis)) {
          return error(Code::Conflict, "Reload the current manual tag source before adding torrents");
        }
        tagBasis = current;
        newTagStore.reset();
      }
      if (!tagBasis.writable() || !tagBasis.tags() || !tagBasis.tags()->issues.empty() ||
          host.manualTagRevision == std::numeric_limits<quint64>::max()) {
        return error(Code::Conflict, "Reload the current manual tag source before adding torrents");
      }
      auto counter = (newTagStore ? newTagStore : host.manualTagStore)->counter_;
      tagPlan = tagBasis.tags()->source;
      // A fresh download must not inherit a removed owner's tag ages or
      // unrelated memberships. Retire them in the same compare-and-save.
      const auto retired = core::editSavedDownloadTags(tagPlan->originalBytes(), core::SavedTagRetireSubject{hash});
      if (!retired) { return error(Code::Conflict, "Cannot prepare existing tag references for this torrent"); }
      if (retired->changed) {
        tagEdits.emplace_back(core::SavedTagRetireSubject{hash});
        tagPlan = retired->value.source;
      }
      const auto now = QDateTime::currentSecsSinceEpoch();
      const auto displayName = [&](const QString& raw) {
        const auto& locale = host.tagManagerAtOpen->stockTagLocale();
        if (locale && raw.startsWith(u"tag.")) {
          if (const auto stock = core::tags::stockTagName(*locale, raw.toStdU16String())) {
            return QString::fromUtf16(stock->data(), static_cast<qsizetype>(stock->size()));
          }
        }
        return ui::originalTagDisplayName(raw);
      };
      std::set<std::int32_t> plannedIds;
      for (const auto& name : request.tags) {
        // Match both names returned by the desktop RPC and the original
        // profile's locale. Include earlier creates from this same request.
        const auto planned = core::readSavedDownloadTags(tagPlan->originalBytes());
        if (!planned) { return error(Code::Conflict, "Cannot read the prepared tag source"); }
        const auto display = displayName(name);
        const auto listed = ui::originalTagDisplayName(name);
        std::optional<std::int32_t> id;
        for (const auto& row : planned->tags) {
          if (!row.rawName) { continue; }
          const auto raw = text(*row.rawName);
          if (displayName(raw) != display && ui::originalTagDisplayName(raw) != listed) { continue; }
          if (!row.id || row.duplicateId || id) { return error(Code::Conflict, "Ambiguous manual tag name"); }
          id = row.id;
          const auto* type = planned->source->find("3");
          const auto* record = type ? type->find(row.idKey) : nullptr;
          if (!record || !classifyManualTagMembership(*record).addAllowed() ||
              !core::ordinarySavedTagMembershipEffects(*planned, *record)) {
            return error(Code::Unsupported, "The requested tag needs additional assignment actions");
          }
        }
        if (!id) {
          const auto created = core::editSavedDownloadTags(tagPlan->originalBytes(),
              core::SavedTagCreate{name.toStdString(), counter});
          if (!created || !created->createdId) { return error(Code::InvalidFormat, "Cannot create the requested tag"); }
          tagEdits.emplace_back(core::SavedTagCreate{name.toStdString(), {}});
          id = created->createdId;
          counter = created->allocationCounter;
          tagPlan = created->value.source;
        }
        if (!plannedIds.insert(*id).second) { continue; }
        tagEdits.emplace_back(core::SavedTagAddMember{*id, hash, now});
        const auto assigned = core::editSavedDownloadTags(tagPlan->originalBytes(), tagEdits.back());
        if (!assigned) { return error(Code::Conflict, "Cannot prepare the requested tag membership"); }
        tagPlan = assigned->value.source;
      }
    }
    const auto destination = platform::pathFromUtf8(request.directory.toUtf8().toStdString());
    const auto& files = metadata.layout().files;
    const bool selective = !request.wanted.empty() && request.wanted.size() != files.size();
    std::vector<compat::FilePolicy> policy(files.size(), {selective, 0});
    if (selective) {
      for (const auto index : request.wanted) { if (index < policy.size()) { policy[index].skipped = false; } }
    }
    for (const auto index : request.unwanted) { if (index < policy.size()) { policy[index].skipped = true; } }
    for (const auto index : request.high) { if (index < policy.size()) { policy[index].priority = 1; } }
    for (const auto index : request.low) { if (index < policy.size()) { policy[index].priority = -1; } }
    bool selectedPayload = false;
    for (std::size_t index = 0; index < files.size(); ++index) {
      if (files[index].padding) { policy[index] = {true, 0}; }
      selectedPayload |= !policy[index].skipped && files[index].bytes > 0;
    }

    // Keep the pending work visible even when a later step throws after the
    // durable import. A duplicate request will not replay these assignments.
    const auto checkTags = tagPlan ? tr(" Check its tags before starting.") : QString{};
    const auto checkAssignments = (categories ? tr(" Check its category before starting.") : QString{}) + checkTags;
    const auto savedStopped = tr("Torrent saved stopped.");
    // Record the hold before publishing the stopped row. A failed or
    // interrupted import can retry with the same exact hash-bound record.
    take(host.setRpcImportHold(hash, true));
    storage::IntakeHistoryOutcome history;
    const auto published = host.publishTarget(hash, [&]() -> std::expected<void, storage::Error> {
      const auto imported = storage::importTorrentWithFileOptions(host.lease, checkedMetadata, destination, true, policy,
          nullptr, false, {}, {}, request.sequential, false, false, std::nullopt, std::nullopt, false, std::nullopt,
          core::ExistingVerificationGoal::FullTorrent, core::TorrentAllocationMode::None, storage::TorrentIntakeNetwork::Public,
          &history, host.tagManagerAtOpen ? &*host.tagManagerAtOpen : nullptr);
      if (!imported) { return std::unexpected(imported.error()); }
      if (*imported != hash) { return error(Code::Conflict, "Imported torrent identity changed"); }
      return {};
    });
    if (!published) {
      // A rejected destination or file policy can fail before journal creation.
      // Preserve the hold whenever the published inventory is uncertain.
      const auto current = storage::readLibraryView(host.lease);
      if (current && current->inventoryIssues.empty() && !storage::hasPendingTorrentIntake(host.lease) &&
          std::ranges::all_of(current->items, [&](const auto& item) { return item.saved.hash && item.saved.hash != hash; })) {
        take(host.setRpcImportHold(hash, false));
      }
      return std::unexpected(published.error());
    }
    // Retire queued work even if this new owner cannot finish assignment.
    host.discardRetiredTagActions(hash);
    // The saved member must have a stable ID before entering the live engine.
    receipt.warning = tr("Torrent saved stopped. Its RPC ID could not be assigned.") + checkAssignments;
    try {
      // The receipt is bound to the original inventory before RPC ID publication.
      const auto historyWarning = host.consumeHistoryIntake(std::move(history), {});
      const auto id = storage::allocateRpcIdentity(host.lease, originalPluginDirectory, hash, storage::RpcIdentityMember::Stopped);
      const auto priorWarning = historyWarning.isEmpty() ? QString{} : QStringLiteral(" ") + historyWarning;
      if (id) {
        receipt.id = *id;
        receipt.warning = checkAssignments.isEmpty() ? historyWarning : savedStopped + checkAssignments + priorWarning;
      } else { receipt.warning += priorWarning; }
      if (const auto details = engine::queryTorrent(host.lease, hash)) {
        receipt.name = text(details->name);
        host.rememberKnown(hash.hex(), receipt.name, details->bytes);
      }
      bool ready = receipt.id.has_value();
      try {
        if (categories && ready) {
          const auto created = take(categories->create(definitions, *request.category));
          host.invalidateCategoryCaches();
          if (created.createdName) {
            host.noteCategoryCreation({*created.createdName, std::string(definitions.categories()->source->originalBytes()),
                std::string(created.snapshot.categories()->source->originalBytes())});
          }
          const auto target = take(categories->readTarget(created.snapshot, hash));
          take(host.publishTarget(hash, [&]() -> std::expected<void, storage::Error> {
            const auto assigned = categories->assign(created.snapshot, target, request.category);
            if (!assigned) { return std::unexpected(assigned.error()); }
            return {};
          }));
          receipt.warning = tagPlan ? savedStopped + checkTags + priorWarning : historyWarning;
        }
        if (tagPlan && ready) {
          auto holder = std::make_shared<storage::ManualTagSnapshot>();
          auto& tagStore = newTagStore ? *newTagStore : *host.manualTagStore;
          auto saved = take(host.publishTagChange([&]() -> std::expected<storage::ManualTagCommit, storage::Error> {
            const auto access = host.lease.sourceAccess();
            if (!access) { return std::unexpected(access.error()); }
            const auto identity = storage::bindManualTagIdentity(tagStore, host.lease, tagBasis, hash);
            if (!identity || identity->canonicalHash() != hash || !identity->matchesOriginalDownloadKey() ||
                !host.tagManagerAtOpen->matches(host.lease)) {
              return error(Code::Conflict, "Torrent tag owner changed during intake");
            }
            return tagStore.applySequence(tagBasis, tagEdits, {}, tagPlan->originalBytes());
          }));
          if (saved.changed || newTagStore) {
            if (newTagStore) { host.manualTagStore = std::move(newTagStore); }
            host.manualTagsEnabled = true;
            ++host.manualTagRevision;
            const auto diagnostic = host.manualTagFailure;
            host.acceptManualTagSnapshot(std::move(saved.snapshot), holder);
            if (host.constraintPaused) { host.manualTagFailure = diagnostic; }
          }
          if (host.tagSourcePublicationFailure) { ready = false; }
          else { receipt.warning = historyWarning; }
        }
      } catch (const Failure&) {
        ready = false;
        if (newTagStore && newTagStore->recoveryRequired()) {
          host.manualTagStore = std::move(newTagStore);
        }
        if (categories && categories->recoveryRequired()) {
          // Keep an uncertain write blocked until explicit category reload,
          // even when the failed sync left no pending file on disk.
          host.categoryStore = std::move(categories);
          host.invalidateCategoryCaches();
          host.invalidateCategoryRead();
        }
      }
      QStringList schedulerWarnings;
      ensureScheduler();
      if (host.scheduler) {
        // Identity reservation replaced biglybt.config. Refresh the scheduler's
        // baseline before it can apply the newly assigned category or tags.
        const auto refreshed = host.scheduler->reload(host.lease);
        if (refreshed) {
          host.schedulerMemberships.clear();
          host.schedulerTagsLoaded = false;
          host.schedulerTagsAvailable = false;
          host.schedulerLastTick.reset();
        } else { schedulerWarnings.push_back(text(refreshed.error().message)); }
      }
      host.revokeSchedulerForManualCommand(hash, schedulerWarnings);
      const auto ownership = storage::SchedulerService::hasSavedOwnership(host.lease, hash);
      if (!ownership || *ownership) {
        schedulerWarnings.push_back(tr("Could not confirm removal of an earlier scheduler restart permission."));
      }
      if (!schedulerWarnings.isEmpty()) {
        ready = false;
        schedulerWarnings.prepend(tr("Torrent saved stopped. Review scheduler ownership before starting."));
        if (!receipt.warning.isEmpty()) { receipt.warning += QStringLiteral(" "); }
        receipt.warning += schedulerWarnings.join(QStringLiteral(" "));
      }
      if (ready && !host.setRpcImportHold(hash, false)) {
        ready = false;
        receipt.warning = tr("Torrent saved stopped. Review its RPC intake record before starting.") +
            (receipt.warning.isEmpty() ? QString{} : QStringLiteral(" ") + receipt.warning);
      }
      // Constraint intake reloads the tag store and must see initial membership.
      if (ready) { host.noteFreshIntake(hash); }
      if ((request.pauseAfterImport || (!request.stopped && selectedPayload)) && ready) {
        const auto action = request.pauseAfterImport ? core::DownloadAction::Pause : core::DownloadAction::Start;
        const auto applied = host.executePublicLibraryCommand(hash, action);
        if (!applied) {
          host.admissionFailures.insert_or_assign(hash.hex(), applied.error());
          receipt.warning = text(applied.error().message);
        }
      }
      const auto snapshot = host.query({});
      if (tagPlan) { publishManualTags(); }
      const auto session = host.columnLayoutSession;
      QMetaObject::invokeMethod(this, [this, snapshot, session, message = receipt.warning] {
        if (profileClosed_ || session != publishedColumnLayoutSession_) { return; }
        const QPointer<SessionBridge> alive(this);
        emit snapshotReady(snapshot);
        if (alive && !message.isEmpty()) { emit messageReady(message); }
      }, Qt::QueuedConnection);
    } catch (...) { qWarning("Could not finish RPC reporting after saving torrent metainfo"); }
    return receipt;
  } catch (const Failure& cause) { return std::unexpected(cause.error); }
}
