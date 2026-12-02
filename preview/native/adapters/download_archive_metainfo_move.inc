// SPDX-License-Identifier: GPL-2.0-or-later

struct MetainfoMoveFile {
  std::string sourceId, digest, stagedId;
};

struct MetainfoRenameIntent {
  std::string stem;
  std::size_t step;
  bool operator==(const MetainfoRenameIntent&) const = default;
};

struct MetainfoMove {
  core::TorrentHash hash;
  fs::path source, target;
  std::string sourceDirectoryId, targetDirectoryId, originalRow;
  MetainfoMoveFile primary;
  std::optional<MetainfoMoveFile> backup;
  std::optional<MetainfoRenameIntent> rename;
};

fs::path archiveMetainfoName(std::string_view stem,unsigned suffix) {
  auto leaf=platform::pathFromUtf8(std::string(stem)+(suffix?"("+std::to_string(suffix)+")":std::string{})+".torrent");
  validateMetainfoLeaf(leaf);
  return leaf;
}

bool hasPendingMetainfoMove(StateHandle root) {
  return take(stateStampAt(root, MetainfoJournal)).has_value() ||
      take(stateStampAt(root, MetainfoJournalTemp)).has_value();
}

std::string encodeMetainfoMove(const MetainfoMove& move) {
  const auto file = [](const MetainfoMoveFile& entry) {
    return "d6:digest" + bytes(entry.digest) + "2:id" + bytes(entry.sourceId) + "6:staged" + bytes(entry.stagedId) + 'e';
  };
  const auto hash = move.hash.bytes();
  return std::string("d") + (move.backup ? "6:backup" + file(*move.backup) : std::string{})
      + "4:hash" + bytes({reinterpret_cast<const char*>(hash.data()), hash.size()})
      + "7:primary" + file(move.primary)
      + (move.rename?"6:renamed4:name"+bytes(move.rename->stem)+"4:stepi"+std::to_string(move.rename->step)+"ee":std::string{})
      + "3:row" + bytes(move.originalRow)
      + "6:source" + bytes(platform::pathToUtf8(move.source)) + "9:sourceDir" + bytes(move.sourceDirectoryId)
      + "6:target" + bytes(platform::pathToUtf8(move.target)) + "9:targetDir" + bytes(move.targetDirectoryId) + 'e';
}

MetainfoMove decodeMetainfoMove(const std::string& encoded) {
  const auto document = core::Document::parse(encoded, compatibleConfigLimits());
  require(document.has_value(), ErrorCode::InvalidFormat, "Invalid archive metainfo move journal");
  const auto& root = document->root();
  const auto hash = core::TorrentHash::parse(value(root, "hash"));
  const auto* primary = root.find("primary");
  require(hash && hash->bytes().size() == 20 && primary, ErrorCode::InvalidFormat, "Missing archive metainfo move identity");
  const auto file = [](const Node& entry) {
    MetainfoMoveFile result{std::string(value(entry, "id")), std::string(value(entry, "digest")), std::string(value(entry, "staged"))};
    require(!result.sourceId.empty() && result.digest.size() == 64 &&
        result.digest.find_first_not_of("0123456789abcdef") == std::string::npos,
        ErrorCode::InvalidFormat, "Invalid archive metainfo move file identity");
    return result;
  };
  MetainfoMove move{*hash, platform::pathFromUtf8(value(root, "source")), platform::pathFromUtf8(value(root, "target")),
      std::string(value(root, "sourceDir")), std::string(value(root, "targetDir")), std::string(value(root, "row")), file(*primary), {},{}};
  if (const auto* backup = root.find("backup")) { move.backup = file(*backup); }
  fileop::pathShape(move.source);
  fileop::pathShape(move.target);
  validateMetainfoLeaf(move.source.filename());
  validateMetainfoLeaf(move.target.filename());
  bool selectedTarget=move.source.filename()==move.target.filename()&&move.source.parent_path()!=move.target.parent_path();
  if (const auto* rename=root.find("rename")) {
    const auto stem=value(*rename,"name");
    const auto* step=rename->find("step");
    require(!stem.empty()&&stem.size()<=255&&step&&step->type==Node::Type::Integer&&step->integer>=0&&
        static_cast<std::uint64_t>(step->integer)<MaximumArchivePostRestoreActions,ErrorCode::InvalidFormat,
        "Invalid metainfo rename scope");
    move.rename=MetainfoRenameIntent{std::string(stem),static_cast<std::size_t>(step->integer)};
    selectedTarget=false;
    for (unsigned suffix=0;suffix<10;++suffix) {
      if (archiveMetainfoName(stem,suffix)==move.target.filename()) { selectedTarget=true;break; }
    }
    selectedTarget=selectedTarget&&move.source.parent_path()==move.target.parent_path()&&move.source.filename()!=move.target.filename();
  }
  const auto row = core::Document::parse(move.originalRow, compatibleConfigLimits());
  require(row && platform::pathFromUtf8(value(row->root(), "torrent")) == move.source &&
      core::TorrentHash::parse(value(row->root(), "torrent_hash")) == hash &&
      selectedTarget &&
      !move.sourceDirectoryId.empty() && !move.targetDirectoryId.empty() && encodeMetainfoMove(move) == encoded,
      ErrorCode::InvalidFormat, "Archive metainfo move journal changed its source or destination");
  return move;
}

struct MetainfoMoveInventory {
  ProfileFileSnapshot file;
  core::Document document;
  core::SavedDownload row;
  std::string selected;
};

const Node& metainfoInventoryRow(const core::Document& document, const core::SavedDownload& row) {
  return row.legacyKey ? document.root().children.at(row.sourceIndex * 2 + 1)
      : document.find("downloads")->children.at(row.sourceIndex);
}

MetainfoMoveInventory readMetainfoMoveInventory(StateHandle root, const core::TorrentHash& hash) {
  auto file = capture(root, Inventory);
  require(file.bytes.has_value(), ErrorCode::Conflict, "The restored torrent inventory is missing");
  auto document = core::Document::parse(*file.bytes, compatibleConfigLimits());
  require(document.has_value(), ErrorCode::InvalidFormat, "The restored torrent inventory is unreadable");
  const auto library = core::readLibrary(*document);
  require(library && library->issues.empty(), ErrorCode::InvalidFormat, "The restored torrent inventory is incomplete");
  const auto matches = [&](const auto& row) { return row.hash == hash; };
  const auto row = std::ranges::find_if(library->downloads, matches);
  require(row != library->downloads.end() && std::find_if(std::next(row), library->downloads.end(), matches) == library->downloads.end(),
      ErrorCode::Conflict, "The restored metainfo does not identify one saved torrent");
  const auto& node = metainfoInventoryRow(*document, *row);
  auto selected = file.bytes->substr(node.begin, node.end - node.begin);
  return {std::move(file), std::move(*document), *row, std::move(selected)};
}

void validateMetainfoMovePaths(const ProfileLease& lease, const MetainfoMove& move) {
  const auto root = lease.directoryHandle();
  const auto catalog = capture(root, DownloadArchiveFile);
  require(catalog.bytes.has_value(), ErrorCode::Conflict, "The archive catalog is missing during the metainfo move");
  const auto stubs = core::Document::parse(*catalog.bytes, compatibleConfigLimits());
  require(stubs.has_value(), ErrorCode::InvalidFormat, "The archive catalog is unreadable during the metainfo move");
  for (const auto& path : {move.source, move.target}) {
    verifyMetainfoReferences(root, path, *stubs, &move.hash);
  }
}

fs::path metainfoScratch(const MetainfoMove& move, bool backup) {
  return ".BiglyBTC.metainfo-" + move.hash.hex() + '-' + move.primary.digest.substr(0, 16) + (backup ? ".bak" : ".copy");
}

void saveMetainfoMove(StateHandle root, const MetainfoMove& move, std::optional<std::string_view> expected = {}) {
  auto old = capture(root, MetainfoJournal);
  require((!expected && !old.bytes) || (expected && old.bytes == *expected), ErrorCode::Conflict, "Archive metainfo move journal changed");
  publish(root, MetainfoJournal, MetainfoJournalTemp, encodeMetainfoMove(move), std::move(old));
}

MetainfoMove loadMetainfoMove(StateHandle root, const core::TorrentHash& hash, const fs::path& directory,
    const std::optional<MetainfoRenameIntent>& rename={}) {
  auto current = capture(root, MetainfoJournal);
  auto pending = capture(root, MetainfoJournalTemp);
  require(current.bytes || pending.bytes, ErrorCode::Conflict, "The metainfo move has no journal");
  const auto& encoded = pending.bytes ? *pending.bytes : *current.bytes;
  auto move = decodeMetainfoMove(encoded);
  require(move.hash == hash&&move.rename==rename&&(rename||move.target.parent_path()==directory),ErrorCode::Conflict,
      "The metainfo move does not belong to the current restore step");
  if (pending.bytes) {
    auto previous = move;
    unsigned changes = 0;
    const auto reverseCopy = [&](MetainfoMoveFile& staged, const MetainfoMoveFile* prior) {
      if (prior && prior->stagedId == staged.stagedId) { return; }
      if (staged.stagedId.empty()) { return; }
      require(prior && prior->stagedId.empty(), ErrorCode::Conflict, "The metainfo move changed its copy identity");
      staged.stagedId.clear();
      ++changes;
    };
    const auto old = current.bytes ? std::optional{decodeMetainfoMove(*current.bytes)} : std::nullopt;
    reverseCopy(previous.primary, old ? &old->primary : nullptr);
    if (previous.backup) { reverseCopy(*previous.backup, old && old->backup ? &*old->backup : nullptr); }
    require(!current.bytes || (changes <= 1 && encodeMetainfoMove(previous) == *current.bytes),
        ErrorCode::Conflict, "The staged archive metainfo journal changed");
    pending.releaseWitness();
    publish(root, MetainfoJournal, MetainfoJournalTemp, encoded, std::move(current));
  }
  return move;
}

void verifyMetainfoMoveFile(const ProfileFileSnapshot& snapshot, std::string_view id, std::string_view expectedDigest) {
  require(snapshot.stamp && stampId(*snapshot.stamp) == id && digest(snapshot.bytes) == expectedDigest,
      ErrorCode::Conflict, "The source, destination, or saved metainfo copy changed");
}

void retireMetainfoMoveJournal(StateHandle root,const MetainfoMove& move) {
  auto completed=capture(root,MetainfoJournal);
  require(completed.stamp&&completed.bytes==encodeMetainfoMove(move),ErrorCode::Conflict,"The metainfo move journal changed");
  completed.releaseWitness();
  take(retireStateFile(root,MetainfoJournal,*completed.stamp));
  take(syncStateDirectory(root));
}

std::optional<MetainfoRenameIntent> pendingMetainfoRename(StateHandle root,const TagMoveJournal& moves,std::size_t index) {
  const auto* action=std::get_if<ArchiveMetainfoRename>(&moves.steps.at(index));
  if (!action||!hasPendingMetainfoMove(root)) { return {}; }
  const auto pending=capture(root,MetainfoJournalTemp);
  const auto current=pending.bytes?ProfileFileSnapshot{}:capture(root,MetainfoJournal);
  const auto& encoded=pending.bytes?pending.bytes:current.bytes;
  if (!encoded) { return {}; }
  const auto move=decodeMetainfoMove(*encoded);
  const MetainfoRenameIntent expected{action->stem,index};
  return move.hash==moves.hash&&move.rename==expected?std::optional{expected}:std::nullopt;
}

void verifyMetainfoRename(const ProfileLease& lease,const MetainfoMove& move) {
  validateMetainfoMovePaths(lease,move);
  const auto root=lease.directoryHandle();
  const auto inventory=readMetainfoMoveInventory(root,move.hash);
  auto row=core::Document::parse(move.originalRow,compatibleConfigLimits());
  require(row&&row->replaceValue("torrent",bytes(platform::pathToUtf8(move.target)))&&row->serialize()==inventory.selected,
      ErrorCode::Conflict,"The renamed torrent inventory was not committed");
  const auto path=move.source.parent_path();
  const auto directory=fileop::directory(path);
  const auto stamp=take(stateStamp(directory.get()));
  require(stamp.owned&&stampId(stamp)==move.sourceDirectoryId&&stampId(stamp)==move.targetDirectoryId,ErrorCode::Conflict,
      "The renamed metainfo directory was replaced");
  const auto verify=[&](const MetainfoMoveFile& file,const fs::path& oldName,const fs::path& newName) {
    const auto target=capture(directory.get(),newName);
    verifyMetainfoMoveFile(target,file.stagedId.empty()?file.sourceId:file.stagedId,file.digest);
    const auto previous=take(stateStampAt(directory.get(),oldName));
    require(!previous||fileop::isOwnedPayloadAlias(path/oldName,previous,path/newName,target.stamp),ErrorCode::Conflict,
        "The previous metainfo name was occupied again");
  };
  verify(move.primary,move.source.filename(),move.target.filename());
  if (move.backup) { verify(*move.backup,metainfoBackup(move.source.filename()),metainfoBackup(move.target.filename())); }
}

void retireCompletedMetainfoRename(const ProfileLease& lease,const TagMoveJournal& moves,
    DownloadArchiveRestoreObserver observer=nullptr) {
  const auto root=lease.directoryHandle();
  if (moves.next==0) { return; }
  const auto rename=pendingMetainfoRename(root,moves,moves.next-1);
  if (!rename) { return; }
  const auto move=loadMetainfoMove(root,moves.hash,{},rename);
  verifyMetainfoRename(lease,move);
  if (observer) { observer(DownloadArchiveRestoreStage::TagMetainfoRenameCheckpointed); }
  retireMetainfoMoveJournal(root,move);
}

void publishMovedMetainfo(StateHandle root, StateHandle from, StateHandle to, MetainfoMove& move,
    MetainfoMoveFile& file, const fs::path& original, const fs::path& leaf, bool backup) {
  const auto scratch = metainfoScratch(move, backup);
  auto destination = capture(to, leaf);
  if (destination.stamp) {
    verifyMetainfoMoveFile(destination, file.stagedId.empty() ? file.sourceId : file.stagedId, file.digest);
    require(!take(stateStampAt(to, scratch)), ErrorCode::Conflict, "Unexpected extra metainfo copy");
    auto source=move.rename?capture(from,original):ProfileFileSnapshot{};
    if (fileop::isOwnedPayloadAlias(move.source.parent_path()/original,source.stamp,
        move.target.parent_path()/leaf,destination.stamp)) {
      verifyMetainfoMoveFile(source,file.sourceId,file.digest);
      source.releaseWitness();
      destination.releaseWitness();
      if (file.stagedId.empty()) {
        const auto before=encodeMetainfoMove(move);
        file.stagedId=file.sourceId;
        saveMetainfoMove(root,move,before);
      }
      fileop::renamePayload(from,original,*source.stamp,to,scratch);
    } else { return; }
  }
  if (!take(stateStampAt(to,scratch))) {
    auto source=capture(from,original);
    verifyMetainfoMoveFile(source,file.sourceId,file.digest);
    source.releaseWitness();
    require(file.stagedId.empty(),ErrorCode::Conflict,"Recorded metainfo scratch is missing");
    require(!take(stateStampAt(to, scratch)), ErrorCode::Conflict, "Unrecorded archive metainfo copy requires review");
    if (source.stamp->device == take(stateStamp(to)).device) {
      auto renamed = moveStateFileNoReplace(from, original, to, leaf, *source.stamp);
      if (renamed) {
        take(syncStateDirectory(to));
        take(syncStateDirectory(from));
        return;
      }
      verifyMetainfoMoveFile(capture(from, original), file.sourceId, file.digest);
      require(!take(stateStampAt(to, leaf)), renamed.error().code, "The archive metainfo destination changed");
    }
    const auto before = encodeMetainfoMove(move);
    const auto staged = take(stageStateFile(to, scratch, *source.bytes, stateWriteMode(*source.stamp)));
    take(syncStateFile(staged.get()));
    file.stagedId = stampId(take(stateStamp(staged.get())));
    take(syncStateDirectory(to));
    saveMetainfoMove(root, move, before);
  }
  auto staged = capture(to, scratch);
  require(!file.stagedId.empty(),ErrorCode::Conflict,"Unrecorded archive metainfo copy requires review");
  verifyMetainfoMoveFile(staged, file.stagedId, file.digest);
  staged.releaseWitness();
  take(publishStateFile(to, scratch, leaf, InvalidStateHandle, false, &*staged.stamp));
  take(syncStateDirectory(to));
}

void finishMetainfoMove(const ProfileLease& lease, MetainfoMove move, DownloadArchiveRestoreObserver observer) {
  const auto root = lease.directoryHandle();
  auto from = fileop::directory(move.source.parent_path());
  auto to = fileop::directory(move.target.parent_path());
  const auto fromStamp = take(stateStamp(from.get()));
  const auto toStamp = take(stateStamp(to.get()));
  require(fromStamp.owned && toStamp.owned && stampId(fromStamp) == move.sourceDirectoryId &&
      stampId(toStamp) == move.targetDirectoryId && sameStateIdentity(fromStamp,toStamp)==move.rename.has_value(),ErrorCode::Conflict,
      "An archive metainfo move directory changed");

  validateMetainfoMovePaths(lease, move);
  auto inventory = readMetainfoMoveInventory(root, move.hash);
  auto row = core::Document::parse(move.originalRow, compatibleConfigLimits());
  require(row && row->replaceValue("torrent", bytes(platform::pathToUtf8(move.target))), ErrorCode::InvalidFormat,
      "Cannot update the restored metainfo path");
  const auto after = row->serialize();
  require(inventory.selected == move.originalRow || inventory.selected == after, ErrorCode::Conflict,
      "The restored torrent row changed during the metainfo move");

  const auto original=move.source.filename();
  const auto leaf=move.target.filename();
  const auto originalBackup=metainfoBackup(original);
  const auto backup=metainfoBackup(leaf);
  publishMovedMetainfo(root,from.get(),to.get(),move,move.primary,original,leaf,false);
  if (move.backup) { publishMovedMetainfo(root,from.get(),to.get(),move,*move.backup,originalBackup,backup,true); }
  take(syncStateDirectory(from.get()));
  take(syncStateDirectory(to.get()));
  if (observer) { observer(DownloadArchiveRestoreStage::TagMetainfoPublished); }
  if (inventory.selected != after) {
    if (inventory.row.legacyKey) {
      require(inventory.document.replaceValue(*inventory.row.legacyKey, after).has_value(), ErrorCode::InvalidFormat,
          "Cannot update the legacy restored metainfo path");
    } else {
      const auto& node = metainfoInventoryRow(inventory.document, inventory.row);
      const auto& list = *inventory.document.find("downloads");
      auto updated = inventory.file.bytes->substr(list.begin, list.end - list.begin);
      updated.replace(node.begin - list.begin, node.end - node.begin, after);
      require(inventory.document.replaceValue("downloads", std::move(updated)).has_value(), ErrorCode::InvalidFormat,
          "Cannot save the restored metainfo path");
    }
  }
  publish(root,Inventory,InventoryTemp,inventory.document.serialize(),std::move(inventory.file));
  if (observer) { observer(DownloadArchiveRestoreStage::TagMetainfoInventoryPublished); }

  const auto retire=[&](const MetainfoMoveFile& file,const fs::path& oldName,const fs::path& newName) {
    const auto target=capture(to.get(),newName);
    verifyMetainfoMoveFile(target,file.stagedId.empty()?file.sourceId:file.stagedId,file.digest);
    auto source=capture(from.get(),oldName);
    if (source.stamp&&!fileop::isOwnedPayloadAlias(move.source.parent_path()/oldName,source.stamp,
        move.target.parent_path()/newName,target.stamp)) {
      require(!file.stagedId.empty(), ErrorCode::Conflict, "The original metainfo was replaced after rename");
      verifyMetainfoMoveFile(source,file.sourceId,file.digest);
      source.releaseWitness();
      take(retireStateFile(from.get(),oldName,*source.stamp));
    }
  };
  retire(move.primary,original,leaf);
  if (move.backup) { retire(*move.backup,originalBackup,backup); }
  take(syncStateDirectory(from.get()));
  if (move.rename) { return; }
  retireMetainfoMoveJournal(root,move);
}

std::optional<Error> runMetainfoMove(const ProfileLease& lease,const core::TorrentHash& hash,const fs::path& selectedDirectory,
    DownloadArchiveRestoreObserver observer,std::optional<MetainfoRenameIntent> rename={}) {
  const auto root = lease.directoryHandle();
  if (hasPendingMetainfoMove(root)) {
    finishMetainfoMove(lease,loadMetainfoMove(root,hash,selectedDirectory,rename),observer);
    return {};
  }
  auto inventory = readMetainfoMoveInventory(root, hash);
  const auto source = platform::pathFromUtf8(inventory.row.torrentFile);
  fileop::pathShape(source);
  validateMetainfoLeaf(source.filename());
  const auto directory=rename?source.parent_path():selectedDirectory;
  auto target=directory/source.filename();
  if (!rename&&sameMetainfoPath(source,target)) { return {}; }
  auto from = fileop::directory(source.parent_path(), false, true);
  if (from.get() == InvalidStateHandle) { return {}; }
  auto primary = capture(from.get(), source.filename());
  if (!primary.stamp) { return {}; }
  if (rename) {
    bool available=false;
    for (unsigned suffix=0;suffix<10;++suffix) {
      target=directory/archiveMetainfoName(rename->stem,suffix);
      const auto occupied=take(stateStampAt(from.get(),target.filename()));
      if (!occupied||fileop::isOwnedPayloadAlias(source,primary.stamp,target,occupied)) { available=true;break; }
    }
    require(available,ErrorCode::Conflict,"No available original torrent filename");
  }

  const auto active = openDirectory(root, "active");
  const auto saved = capture(active.get(), hash.hex() + ".dat");
  require(saved.bytes.has_value(), ErrorCode::Conflict, "The original state for the metainfo is missing");
  const auto state = EncodedDocument::parse(*saved.bytes, compatibleConfigLimits());
  require(state.has_value(), ErrorCode::InvalidFormat, "The original state for the metainfo is unreadable");
  const auto identity = take(digestOriginalTorrentIdentity(state->document()));
  take(validateOriginalTorrentKey(identity, hash));
  const auto file = [&](const ProfileFileSnapshot& snapshot) {
    const auto metadata = EncodedDocument::parse(*snapshot.bytes, compatibleConfigLimits());
    require(metadata.has_value(), ErrorCode::InvalidFormat, "Saved metainfo is unreadable");
    const auto original = take(digestOriginalTorrentIdentity(metadata->document()));
    require(original.full == identity.full && original.selected == identity.selected && validateOriginalTorrentKey(original, hash),
        ErrorCode::Conflict, "The saved metainfo belongs to another torrent");
    return MetainfoMoveFile{stampId(*snapshot.stamp), digest(snapshot.bytes), {}};
  };
  const auto fromStamp = take(stateStamp(from.get()));
  require(fromStamp.owned, ErrorCode::UnsafePath, "The original metainfo directory is unowned");
  MetainfoMove move{hash,source,target,stampId(fromStamp),{},inventory.selected,file(primary),{},rename};
  validateMetainfoMovePaths(lease, move);
  auto to = fileop::directory(directory, true);
  const auto toStamp = take(stateStamp(to.get()));
  const auto existing=take(stateStampAt(to.get(),target.filename()));
  require(toStamp.owned&&sameStateIdentity(fromStamp,toStamp)==rename.has_value()&&
      (!existing||fileop::isOwnedPayloadAlias(source,primary.stamp,target,existing)),
      ErrorCode::Conflict, "The archive metainfo destination is occupied or unsafe");
  move.targetDirectoryId = stampId(toStamp);
  std::optional<Error> warning;
  try {
    const auto backup = capture(from.get(), metainfoBackup(source.filename()));
    if (backup.stamp) {
      const auto current=take(stateStampAt(to.get(),metainfoBackup(target.filename())));
      require(!current||fileop::isOwnedPayloadAlias(metainfoBackup(source),backup.stamp,metainfoBackup(target),current),ErrorCode::Conflict,
          "The metainfo backup destination is occupied");
      move.backup = file(backup);
    }
  } catch (const Error& error) { warning = error; }
  primary.releaseWitness();
  inventory.file.releaseWitness();
  saveMetainfoMove(root, move);
  finishMetainfoMove(lease, std::move(move), observer);
  return warning;
}
