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
    if (guardedLibraryRecovery(host.lease) || !host.pendingTargets.empty() ||
        storage::hasPendingOriginalCompaction(host.lease) || storage::hasPendingTorrentIntake(host.lease)) {
      return error(Code::Conflict, "Resolve the pending profile or torrent work before adding a new torrent");
    }
    take(storage::requireNoPendingSubscriptionAcquisition(host.lease));
    const auto profile = take(storage::readRpcProfileSnapshot(host.lease, originalPluginDirectory));
    if (!profile.nextId || *profile.nextId <= 0 || !profile.issues.empty() || !profile.counterWrongTypes.empty() ||
        !profile.library.inventoryIssues.empty() || profile.library.cacheWarning || !profile.library.cacheIssues.empty()) {
      return error(Code::Conflict, "Current RPC identity inventory and sequence are required");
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
      if (const auto details = engine::queryTorrent(host.lease, hash)) { receipt.name = text(details->name); }
      return receipt;
    }
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    if (!qualifiedSequence || *profile.nextId >= maximum || (!issued.empty() && *issued.rbegin() >= maximum - 1)) {
      return error(Code::Conflict, "The original RPC identity sequence cannot allocate a new torrent");
    }
    if (request.directory.isEmpty()) { return error(Code::InvalidFormat, "Select a download directory"); }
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

    storage::IntakeHistoryOutcome history;
    take(host.publishTarget(hash, [&]() -> std::expected<void, storage::Error> {
      const auto imported = storage::importTorrentWithFileOptions(host.lease, metadata, destination, true, policy,
          nullptr, false, {}, {}, request.sequential, false, false, std::nullopt, std::nullopt, false, std::nullopt,
          core::ExistingVerificationGoal::FullTorrent, core::TorrentAllocationMode::None, storage::TorrentIntakeNetwork::Public,
          &history, host.tagManagerAtOpen ? &*host.tagManagerAtOpen : nullptr);
      if (!imported) { return std::unexpected(imported.error()); }
      if (*imported != hash) { return error(Code::Conflict, "Imported torrent identity changed"); }
      return {};
    }));
    // The saved member must have a stable ID before entering the live engine.
    receipt.warning = tr("Torrent saved stopped. Its RPC ID could not be assigned.");
    try {
      const auto id = storage::allocateRpcIdentity(host.lease, originalPluginDirectory, hash, storage::RpcIdentityMember::Stopped);
      if (id) { receipt.id = *id; receipt.warning.clear(); }
      const auto historyWarning = host.consumeHistoryIntake(std::move(history), {});
      if (receipt.warning.isEmpty()) { receipt.warning = historyWarning; }
      host.noteFreshIntake(hash);
      if (const auto details = engine::queryTorrent(host.lease, hash)) {
        receipt.name = text(details->name);
        host.rememberKnown(hash.hex(), receipt.name, details->bytes);
      }
      if ((request.pauseAfterImport || (!request.stopped && selectedPayload)) && receipt.id) {
        const auto action = request.pauseAfterImport ? core::DownloadAction::Pause : core::DownloadAction::Start;
        const auto applied = host.executePublicLibraryCommand(hash, action);
        if (!applied) {
          host.admissionFailures.insert_or_assign(hash.hex(), applied.error());
          receipt.warning = text(applied.error().message);
        }
      }
      const auto snapshot = host.query({});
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
