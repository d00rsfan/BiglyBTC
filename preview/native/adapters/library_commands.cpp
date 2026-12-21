#include "library_commands.hpp"
#include "library_controller_stop.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace biglybtc::storage {
namespace {
using Action = core::DownloadAction;
using State = core::StartupState;
using Node = core::Node;
using Snapshot = core::LibrarySnapshot;
std::unexpected<Error> failure(ErrorCode code, const char* message) { return std::unexpected(Error{code,message}); }
std::string bytes(std::string_view value) { return std::to_string(value.size()) + ":" + std::string(value); }
std::string integer(std::int64_t value) { return "i" + std::to_string(value) + "e"; }
std::string hashBytes(const core::TorrentHash& hash) {
  const auto value = hash.bytes(); return {reinterpret_cast<const char*>(value.data()),value.size()};
}
std::string raw(const core::Document& document, const Node& node) {
  return document.originalBytes().substr(node.begin,node.end-node.begin);
}
bool samePause(const std::optional<core::SavedPause>& a, const std::optional<core::SavedPause>& b) {
  return a.has_value() == b.has_value() && (!a || (a->hash == b->hash && a->forceStart == b->forceStart && a->owner == b->owner));
}
bool moveAction(Action action) {
  return action == Action::MoveTop || action == Action::MoveUp || action == Action::MoveDown || action == Action::MoveBottom;
}
std::expected<Snapshot,Error> inventory(const core::Document& document) {
  auto result = core::readLibrary(document);
  if (!result) { return failure(ErrorCode::InvalidFormat,"Invalid saved-download inventory"); }
  for (const auto& issue : result->issues) {
    if (issue.pauseEntry || !result->legacyMap) { return failure(ErrorCode::InvalidFormat,"Malformed saved download or pause entry"); }
    // Legacy roots also contain metadata. Leave opaque metadata untouched, but
    // never skip a malformed entry that advertises any download identity/path.
    const auto& node = document.root().children.at(issue.sourceIndex*2+1);
    const auto key = document.root().children.at(issue.sourceIndex*2).bytes;
    if (key != "pause_data" && (node.find("torrent") || node.find("torrent_hash")
        || node.find("save_dir") || node.find("path"))) {
      return failure(ErrorCode::InvalidFormat,"Malformed legacy saved download");
    }
  }
  std::unordered_set<std::string> hashes;
  for (const auto& item : result->downloads) {
    if (item.hash && !hashes.insert(item.hash->hex()).second) { return failure(ErrorCode::Conflict,"Duplicate saved-download identity"); }
  }
  hashes.clear();
  for (const auto& item : result->paused) {
    if (!hashes.insert(item.hash.hex()).second) { return failure(ErrorCode::Conflict,"Duplicate saved-pause identity"); }
  }
  return std::move(*result);
}
const Node& downloadNode(const core::Document& document, const core::SavedDownload& download, bool legacy) {
  return legacy ? document.root().children.at(download.sourceIndex*2+1)
      : document.find("downloads")->children.at(download.sourceIndex);
}
std::optional<core::SavedPause> pauseFor(const Snapshot& inventory, const core::TorrentHash& hash) {
  const auto found = std::find_if(inventory.paused.begin(),inventory.paused.end(),[&](const auto& pause) { return pause.hash == hash; });
  return found == inventory.paused.end() ? std::optional<core::SavedPause>{} : *found;
}
std::expected<void,Error> replace(core::Document& document, std::string_view key, std::string value) {
  if (!document.replaceValue(key,std::move(value))) { return failure(ErrorCode::InvalidFormat,"Saved command exceeds structured-edit limits"); }
  return {};
}
std::string encodedPause(const core::SavedPause& pause) {
  return "d4:hash" + bytes(hashBytes(pause.hash)) + "5:force" + integer(pause.forceStart ? 1 : 0)
      + "5:owner" + integer(pause.owner) + "e";
}
std::string pauseDataAfter(const core::Document& document, const core::TorrentHash& hash,
    const std::optional<core::SavedPause>& replacement) {
  std::string encoded = "l";
  const auto key = hashBytes(hash);
  if (const auto* pauses = document.find("pause_data")) {
    for (const auto& pause : pauses->children) {
      const auto* existing = pause.type == Node::Type::Bytes ? &pause : pause.find("hash");
      if (existing->bytes != key) { encoded += raw(document, pause); }
    }
  }
  if (replacement) {
    encoded += encodedPause(*replacement);
  }
  return encoded + 'e';
}

std::expected<void,Error> editDownloadRow(core::Document& row, const core::SavedDownload& before,
    const core::SavedDownload& after) {
  if (before.originalState != after.originalState || before.startup != after.startup) {
    if (auto changed = replace(row,"state",integer(after.originalState)); !changed) { return std::unexpected(changed.error()); }
    if (row.find("stopped")) {
      if (auto changed = replace(row,"stopped",integer(after.startup == State::Stopped ? 1 : 0)); !changed) { return std::unexpected(changed.error()); }
    }
  }
  if (before.restoredError && !after.restoredError) {
    for (const auto* key : {"errorType", "errorDetails", "errorFlags"}) {
      if (row.find(key) && !row.eraseValue(key)) {
        return failure(ErrorCode::InvalidFormat, "Cannot clear the saved download error");
      }
    }
  }
  if (before.forceStart != after.forceStart) {
    if (auto changed = replace(row,"forceStart",integer(after.forceStart ? 1 : 0)); !changed) { return std::unexpected(changed.error()); }
    if (row.find("startStopLocked")) {
      if (auto changed = replace(row,"startStopLocked",integer(after.forceStart ? 1 : 0)); !changed) { return std::unexpected(changed.error()); }
    }
  }
  if (before.position != after.position) {
    if (!after.position) { return failure(ErrorCode::InvalidFormat,"Missing command position"); }
    if (auto changed = replace(row,"position",integer(*after.position)); !changed) { return std::unexpected(changed.error()); }
  }
  return {};
}
std::expected<std::string,Error> editDownload(const core::Document& original, const core::SavedDownload& before,
    const core::SavedDownload& after, bool legacy) {
  auto row = core::Document::parse(raw(original,downloadNode(original,before,legacy)),compatibleConfigLimits());
  if (!row) { return failure(ErrorCode::InvalidFormat,"Invalid saved-download edit source"); }
  if (auto changed = editDownloadRow(*row, before, after); !changed) { return std::unexpected(changed.error()); }
  return row->serialize();
}
void state(core::SavedDownload& value, State next) { value.startup = next; value.originalState = static_cast<std::int64_t>(next); }
void force(core::SavedDownload& value) {
  // Controller changes the state only when force_start actually changes.
  if (!value.forceStart) {
    value.forceStart = true;
    if (value.startup == State::Stopped || value.startup == State::Queued) { state(value,State::Waiting); }
  }
}
std::expected<void,Error> reorder(const Snapshot& saved, std::span<const core::TorrentHash> targets,
    Action action, std::span<const LibraryCompletionPool> completionPools, LibraryCommandResult& result,
    std::unordered_map<std::size_t,std::int64_t>& edits, std::vector<LibraryPositionChange>* finalOrder) {
  if (completionPools.size() != saved.downloads.size() || completionPools.empty()) {
    return failure(ErrorCode::Unsupported,"Moves require qualified completion pools for every saved download");
  }
  using Group = std::vector<const core::SavedDownload*>;
  std::array<Group,2> groups;
  std::unordered_map<std::string,std::size_t> completion;
  for (const auto& item : completionPools) {
    const std::size_t group = item.complete ? 1 : 0;
    if (!completion.emplace(item.hash.hex(),group).second) {
      return failure(ErrorCode::Conflict,"Duplicate completion-pool identity");
    }
    groups[group].push_back(nullptr);
  }
  struct Selection {
    const core::SavedDownload* row;
    std::size_t group;
  };
  std::unordered_map<std::string,Selection> available;
  for (const auto& item : saved.downloads) {
    if (!item.hash) {
      return failure(ErrorCode::Unsupported,"Incomplete saved-download completion classification");
    }
    const auto key = item.hash->hex();
    const auto group = completion.find(key);
    if (group == completion.end()) {
      return failure(ErrorCode::Unsupported,"Incomplete saved-download completion classification");
    }
    auto& order = groups[group->second];
    if (!item.position || *item.position < 1 || static_cast<std::uint64_t>(*item.position) > order.size() ||
        order[*item.position - 1]) {
      return failure(ErrorCode::Unsupported,"Saved positions require startup normalization before moving");
    }
    order[*item.position - 1] = &item;
    available.emplace(key,Selection{&item,group->second});
  }
  std::unordered_set<const core::SavedDownload*> seen;
  std::vector<Selection> selected;
  for (const auto& hash : targets) {
    const auto row = available.find(hash.hex());
    if (row == available.end() || !seen.insert(row->second.row).second) {
      return failure(ErrorCode::Conflict,"Saved queue selection is stale or duplicated");
    }
    selected.push_back(row->second);
  }
  if (action == Action::MoveUp || action == Action::MoveDown) {
    std::ranges::stable_sort(selected, [action](const Selection& a, const Selection& b) {
      return action == Action::MoveUp ? a.row->position < b.row->position : b.row->position < a.row->position;
    });
  } else if (action == Action::MoveBottom) {
    std::ranges::reverse(selected);
  }
  std::array<std::ptrdiff_t,2> bottom{
      std::ssize(groups[0])-1, std::ssize(groups[1])-1};
  std::ptrdiff_t top = 0;
  for (const auto& row : selected) {
    auto& order = groups[row.group];
    const auto current = std::ranges::find(order,row.row) - order.begin();
    auto next = current;
    switch (action) {
      case Action::MoveTop: next = top++; break;
      case Action::MoveBottom: next = bottom[row.group]--; break;
      case Action::MoveUp: --next; break;
      case Action::MoveDown: ++next; break;
      default: return failure(ErrorCode::Unsupported,"Unknown saved queue move");
    }
    if (next < 0 || next >= std::ssize(order) || next == current) { continue; }
    if (next < current) { std::rotate(order.begin()+next,order.begin()+current,order.begin()+current+1); }
    else { std::rotate(order.begin()+current,order.begin()+current+1,order.begin()+next+1); }
  }
  for (const auto& order : groups) {
    std::int64_t position = 0;
    for (const auto* row : order) {
      ++position;
      if (position != *row->position) { edits.emplace(row->sourceIndex,position); }
      if (finalOrder) { finalOrder->push_back({*row->hash,*row->position,position}); }
    }
  }
  for (const auto& row : saved.downloads) {
    const auto next = edits.find(row.sourceIndex);
    if (next == edits.end()) { continue; }
    if (row.hash == result.before.hash) { result.after.position = next->second; }
    result.positions.push_back({*row.hash,*row.position,next->second});
  }
  return {};
}
} // namespace

void detail::ArchiveTagLifecycle::apply(core::tags::assignment::Effect effect) noexcept {
  using Effect = core::tags::assignment::Effect;
  const auto startForced = [&] {
    if (!forceStart && (startup == State::Stopped || startup == State::Queued)) { startup = State::Waiting; }
    forceStart = true;
  };
  switch (effect) {
    case Effect::Queue:
      if (std::exchange(pausedForceStart, std::nullopt).value_or(false)) { startForced(); }
      else { startup = State::Queued; }
      break;
    case Effect::Resume:
      if (const auto paused = std::exchange(pausedForceStart, std::nullopt); paused && startup == State::Stopped) {
        if (*paused) { startForced(); }
        else { startup = State::Queued; }
      }
      break;
    case Effect::Stop:
    case Effect::QueueAfterStop:
      if (startup != State::Stopped) { forceStart = false; }
      startup = effect == Effect::Stop ? State::Stopped : State::Queued;
      break;
    case Effect::Pause:
      if (startup != State::Stopped && !pausedForceStart) {
        pausedForceStart = forceStart;
        startup = State::Stopped;
        forceStart = false;
      }
      break;
    case Effect::ForceStart:
      pausedForceStart.reset();
      startForced();
      break;
    case Effect::CancelForceStart:
      forceStart = false;
      break;
    case Effect::CheckMaximum:
      // The archive membership policy excludes maximum tag counts and their actions.
      break;
  }
}

std::expected<void, Error> detail::writeArchiveTagLifecycle(core::Document& row,
    const core::SavedDownload& before, const ArchiveTagLifecycle& lifecycle) {
  if (before.startup != State::Stopped) { return failure(ErrorCode::Conflict, "Archive lifecycle requires a stopped download"); }
  auto after = before;
  if (after.startup != lifecycle.startup) { state(after, lifecycle.startup); }
  after.forceStart = lifecycle.forceStart;
  return editDownloadRow(row, before, after);
}

std::expected<void, Error> detail::writeArchiveTagPause(core::Document& document, const core::TorrentHash& hash,
    bool forceOnResume) {
  return replace(document, "pause_data", pauseDataAfter(document, hash, core::SavedPause{hash, forceOnResume, 1}));
}

struct ControllerStopRequest {LibraryControllerStopTarget target;LibraryControllerState observed;};
static std::expected<LibraryCommandResult,Error> applyLibraryCommandImpl(const ProfileLease& lease,
    const core::TorrentHash& hash, Action action, std::span<const LibraryCompletionPool> pools, bool clearForceOnly,std::optional<ControllerStopRequest> controllerStop={},bool controllerQueue=false,
    std::span<const core::TorrentHash> queueTargets={}, std::vector<LibraryPositionChange>* finalOrder=nullptr,
    bool* saveAttempted=nullptr, const QueuePositionSourceCheck& sourceCheck={}, bool requirePrimary=false) {
  bool saving = false;
  try {
    auto allowed=requireNoPendingSubscriptionAcquisition(lease);if(!allowed){return std::unexpected(allowed.error());}
    if (static_cast<unsigned>(action) > static_cast<unsigned>(Action::CancelForceStart)) {
      return failure(ErrorCode::Unsupported,"Unknown saved-download action");
    }
    auto file = ConfigFile::load(lease,"downloads.config");
    if (!file) { return std::unexpected(file.error()); }
    if (requirePrimary && file->recoverySource() != RecoverySource::Primary) {
      return failure(ErrorCode::Conflict,"Review the primary inventory before changing a timed pause");
    }
    if (file->recoverySource() == RecoverySource::Saving) { return failure(ErrorCode::Conflict,"Resolve the existing recovery file before a library command"); }
    auto saved = inventory(file->document());
    if (!saved) { return std::unexpected(saved.error()); }
    if (sourceCheck) {
      const auto verified=sourceCheck(file->document(),*saved);
      if (!verified) { return std::unexpected(verified.error()); }
    }
    const auto found = std::find_if(saved->downloads.begin(),saved->downloads.end(),[&](const auto& item) { return item.hash && *item.hash == hash; });
    if (found == saved->downloads.end()) { return failure(ErrorCode::Conflict,"Saved-download target is stale or unavailable"); }
    LibraryCommandResult result{action,*found,*found,pauseFor(*saved,hash),pauseFor(*saved,hash),{},false,file->recoverySource()};
    std::unordered_map<std::size_t,std::int64_t> positions;
    const auto beforeState = result.before.startup;
    if(controllerStop){
      const auto target=controllerStop->target;
      if(target!=LibraryControllerStopTarget::Stopped&&target!=LibraryControllerStopTarget::Queued){return failure(ErrorCode::Unsupported,"Unknown controller stop target");}
      result.action=target==LibraryControllerStopTarget::Queued?Action::Queue:Action::Stop;
      if(controllerStop->observed.state!=65){
        state(result.after,target==LibraryControllerStopTarget::Queued?State::Queued:State::Stopped);
        const bool early=(controllerStop->observed.state==70||controllerStop->observed.state==100)&&!controllerStop->observed.diskManagerPresent;
        if(!early){result.after.forceStart=false;}
      }
      // Direct stopIt does not edit GlobalManager's paused-download registry.
    }else if (clearForceOnly || action == Action::CancelForceStart) { result.after.forceStart = false; }
    else if (moveAction(action)) {
      const auto targets = queueTargets.empty() ? std::span{&hash,1} : queueTargets;
      if (auto moved = reorder(*saved,targets,action,pools,result,positions,finalOrder); !moved) {
        return std::unexpected(moved.error());
      }
    } else if (action == Action::Pause) {
      if (!result.pauseBefore) {
        result.pauseAfter = core::SavedPause{hash,result.before.forceStart,1};
        if (beforeState != State::Stopped) { state(result.after,State::Stopped); result.after.forceStart = false; }
      }
    } else if (action == Action::Resume) {
      if (result.pauseBefore) {
        result.pauseAfter.reset();
        if (beforeState == State::Stopped) {
          if (result.pauseBefore->forceStart) { force(result.after); }
          else { state(result.after,State::Queued); }
        }
      }
    } else if (action == Action::Start || action == Action::Queue) {
      if (beforeState == State::Stopped || (controllerQueue&&action==Action::Queue)) {
        result.pauseAfter.reset();
        if (result.pauseBefore && result.pauseBefore->forceStart) { force(result.after); }
        else { state(result.after,action == Action::Start ? State::Waiting : State::Queued); }
      }
    } else if (action == Action::Stop) {
      result.pauseAfter.reset();
      // ManagerUtils.asyncStop dispatches stopPausedDownload instead of stopIt
      // when paused; do not invent an additional controller transition.
      if (!result.pauseBefore && beforeState != State::Stopped) { state(result.after,State::Stopped); result.after.forceStart = false; }
    } else if (action == Action::ForceStart) {
      result.pauseAfter.reset(); force(result.after);
    }
    if (result.before.restoredError &&
        ((action == Action::Stop && !result.pauseBefore && !controllerStop) ||
          (beforeState == State::Stopped && result.after.startup != State::Stopped))) {
      result.after.restoredError = false;
      result.after.restoredErrorDetails.reset();
    }
    const bool rowChanged = result.before.originalState != result.after.originalState
        || result.before.startup != result.after.startup || result.before.forceStart != result.after.forceStart
        || result.before.position != result.after.position || result.before.restoredError != result.after.restoredError;
    const bool pauseChanged = !samePause(result.pauseBefore,result.pauseAfter);
    result.changed = rowChanged || pauseChanged || !positions.empty();
    if (!result.changed) { return result; }
    // Build every replacement from pristine source slices before changing the
    // root tree. All unselected rows, values, key order and opaque tails survive.
    std::unordered_map<std::size_t,std::string> rows;
    for (const auto& item : saved->downloads) {
      auto after = item;
      if (item.hash && *item.hash == hash) { after = result.after; }
      if (const auto pos = positions.find(item.sourceIndex); pos != positions.end()) { after.position = pos->second; }
      if (!(item.hash && *item.hash == hash && rowChanged) && !positions.contains(item.sourceIndex)) { continue; }
      auto encoded = editDownload(file->document(),item,after,saved->legacyMap);
      if (!encoded) { return std::unexpected(encoded.error()); }
      rows.emplace(item.sourceIndex,std::move(*encoded));
    }
    std::vector<std::pair<std::string,std::string>> replacements;
    if (saved->legacyMap) {
      for (const auto& item : saved->downloads) {
        if (const auto row = rows.find(item.sourceIndex); row != rows.end()) { replacements.emplace_back(*item.legacyKey,row->second); }
      }
    } else if (!rows.empty()) {
      std::string encoded = "l"; const auto& entries = file->document().find("downloads")->children;
      for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto row = rows.find(i); encoded += row == rows.end() ? raw(file->document(),entries[i]) : row->second;
      }
      encoded += 'e'; replacements.emplace_back("downloads",std::move(encoded));
    }
    if (pauseChanged) {
      replacements.emplace_back("pause_data", pauseDataAfter(file->document(), hash, result.pauseAfter));
    }
    for (auto& [key,value] : replacements) {
      if (auto changed = replace(file->document(),key,std::move(value)); !changed) { return std::unexpected(changed.error()); }
    }
    auto parsed = core::Document::parse(file->document().serialize(),compatibleConfigLimits());
    if (!parsed) { return failure(ErrorCode::InvalidFormat,"Invalid edited saved-download document"); }
    auto checked = inventory(*parsed);
    if (!checked || checked->downloads.size() != saved->downloads.size()) { return failure(ErrorCode::InvalidFormat,"Edited saved-download inventory failed validation"); }
    const auto target = std::find_if(checked->downloads.begin(),checked->downloads.end(),[&](const auto& item) { return item.hash && *item.hash == hash; });
    if (target == checked->downloads.end() || target->originalState != result.after.originalState
        || target->startup != result.after.startup || target->forceStart != result.after.forceStart || target->position != result.after.position
        || target->restoredError != result.after.restoredError
        || !samePause(pauseFor(*checked,hash),result.pauseAfter)) {
      return failure(ErrorCode::InvalidFormat,"Edited saved-download intent failed validation");
    }
    if (!result.positions.empty()) {
      std::unordered_map<std::string,std::optional<std::int64_t>> confirmed;
      for (const auto& item : checked->downloads) { if (item.hash) { confirmed.emplace(item.hash->hex(),item.position); } }
      for (const auto& change : result.positions) {
        const auto item = confirmed.find(change.hash.hex());
        if (item == confirmed.end() || item->second != change.after) { return failure(ErrorCode::InvalidFormat,"Edited saved positions failed validation"); }
      }
    }
    // Stage the whole returned intent before publication; success performs only
    // moves afterward. ConfigFile retains its actual CAS/recovery/error policy.
    std::expected<LibraryCommandResult,Error> prepared(std::move(result));
    allowed=requireNoPendingSubscriptionAcquisition(lease);if(!allowed){return std::unexpected(allowed.error());}
    saving = true;
    if (saveAttempted) { *saveAttempted = true; }
    auto committed = file->save(lease);
    if (!committed) { return std::unexpected(committed.error()); }
    return prepared;
  } catch (const std::bad_alloc&) {
    return failure(ErrorCode::Io,saving ? "Library command allocation failed; configuration may have changed"
        : "Insufficient memory preparing saved-library command");
  }
}
std::expected<LibraryCommandResult,Error> applyLibraryCommand(const ProfileLease& lease,
    const core::TorrentHash& hash, Action action, std::span<const LibraryCompletionPool> pools,
    const std::optional<core::SavedPause>* expectedPause) {
  if (!expectedPause) { return applyLibraryCommandImpl(lease,hash,action,pools,false); }
  return applyLibraryCommandImpl(lease,hash,action,pools,false,{},false,{},nullptr,nullptr,
      [&](const core::Document& document, const core::LibrarySnapshot& saved) -> std::expected<void,Error> {
        const auto row = std::ranges::find_if(saved.downloads, [&](const auto& item) { return item.hash == hash; });
        if (row == saved.downloads.end() || !row->persistent || row->restoredError ||
            (action == Action::Resume && (row->startup != State::Stopped || row->originalState != 70))) {
          return failure(ErrorCode::Conflict,"Saved state changed. Review the torrent before resuming.");
        }
        if (action == Action::Resume) {
          const auto* pauses = document.find("pause_data");
          if (!*expectedPause || !pauses) { return failure(ErrorCode::Conflict,"Timed pause no longer exists"); }
          const auto expected = encodedPause(**expectedPause);
          if (std::ranges::none_of(pauses->children, [&](const auto& entry) { return raw(document, entry) == expected; })) {
            return failure(ErrorCode::Conflict,"The timed pause was replaced");
          }
        }
        if (!samePause(pauseFor(saved,hash), *expectedPause)) {
          return failure(ErrorCode::Conflict,"Saved pause changed. Review the torrent before resuming.");
        }
        return {};
      }, /*requirePrimary=*/true);
}
std::expected<LibraryQueueMove,Error> moveLibraryQueue(const ProfileLease& lease,
    std::span<const core::TorrentHash> targets, Action action, std::span<const LibraryCompletionPool> pools,
    bool* saveAttempted, const QueuePositionSourceCheck& sourceCheck) {
  if (saveAttempted) { *saveAttempted = false; }
  if (targets.empty() || !moveAction(action)) {
    return failure(ErrorCode::Unsupported,"A saved queue move requires at least one selected download");
  }
  LibraryQueueMove result{};
  result.order.reserve(pools.size());
  const auto moved = applyLibraryCommandImpl(lease,targets.front(),action,pools,false,{},false,targets,
      &result.order,saveAttempted,sourceCheck);
  if (!moved) { return std::unexpected(moved.error()); }
  result.changed = moved->changed;
  return result;
}
std::expected<LibraryCommandResult,Error> applyLibraryControllerQueue(const ProfileLease& lease,const core::TorrentHash& hash){
  return applyLibraryCommandImpl(lease,hash,Action::Queue,{},false,{},true);
}
std::expected<LibraryCommandResult,Error> applyLibraryControllerStop(const ProfileLease& lease,
    const core::TorrentHash& hash,LibraryControllerStopTarget target,LibraryControllerState observed){
  return applyLibraryCommandImpl(lease,hash,Action::Stop,{},false,ControllerStopRequest{target,observed});
}
std::expected<LibraryCommandResult,Error> clearLibraryForceStart(const ProfileLease& lease,
    const core::TorrentHash& hash) {
  return applyLibraryCommandImpl(lease,hash,Action::ForceStart,{},true);
}

} // namespace biglybtc::storage
