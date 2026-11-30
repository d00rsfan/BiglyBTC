// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../platform/utf8_path.hpp"
#include "state_directory_listing.hpp"
#include "saved_sharing_service.hpp"
#include "sharing_internal.hpp"
#include "owned_tracker_endpoint.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <map>
#include <memory>
#include <set>
#include <limits>
#include "../../platform/system_entropy.hpp"
#include <thread>
namespace biglybtc::sharing {
namespace {
bool within(const std::filesystem::path& path,const std::filesystem::path& base){const auto relative=path.lexically_relative(base);return !relative.empty()&&*relative.begin()!="..";}
#include "sharing_transaction.inc"
std::atomic<std::uint64_t> requests{1};
void requireScopedSource(const std::filesystem::path& profile, const std::filesystem::path& source, core::SavedShareKind kind) {
  using namespace detail;
  require(!(kind == core::SavedShareKind::Directory && within(profile, source)) &&
      !within(source, profile/"shares"), Code::UnsafePath, "Sharing source overlaps its profile/cache publication tree");
  const auto leaf = platform::pathToUtf8(source.filename());
  require(source.parent_path() != profile ||
      !(leaf.starts_with("sharing.config") || leaf.starts_with("biglybt.config") || leaf.starts_with(IntentName)),
      Code::UnsafePath, "Sharing source is an owned configuration/transaction file");
}
struct ContentsMember {
  std::filesystem::path source;
  std::string parent;
  core::SavedShareKind kind;
};

void collectContents(detail::StateHandle directory, const std::filesystem::path& path, std::string_view root,
    bool recursive, std::size_t depth, std::size_t& visited, const std::set<std::string_view>& known,
    std::vector<ContentsMember>& additions, std::stop_token stop) {
  using namespace detail;
  require(depth <= engine::CreateMaximumDepth, Code::Unsupported, "Shared directory depth exceeded");
  constexpr auto limit = engine::CreateMaximumFiles + engine::CreateMaximumDirectories;
  for (const auto& name : take(io::listStateDirectoryNames(directory, limit + 2, stop))) {
    if (name == "." || name == "..") { continue; }
    require(!stop.stop_requested(), Code::Cancelled, "Sharing rescan cancelled");
    require(++visited <= limit, Code::Unsupported, "Shared directory scan limit exceeded");
    auto stamp = io::stateStampAt(directory, name);
    if (!stamp && stamp.error().code == Code::UnsafePath) { continue; }
    const auto item = take(std::move(stamp));
    if (!item || !item->owned) { continue; }
    const auto source = path/name;
    if (item->directory && recursive) {
      auto child = take(io::openDirectoryAt(directory, name));
      require(sameDirectory(*item, take(io::stateStamp(child.get()))), Code::Conflict, "Shared directory changed during scanning");
      collectContents(child.get(), source, root, true, depth + 1, visited, known, additions, stop);
    } else if ((item->regular || item->directory) && !known.contains(platform::pathToUtf8(source))) {
      additions.push_back({source, std::string(root), item->directory ? core::SavedShareKind::Directory : core::SavedShareKind::File});
    }
  }
}
std::size_t cacheEntries(detail::StateHandle directory) {
  using namespace detail;
  const auto names = io::listStateDirectoryNames(directory, 1002);
  if (!names && names.error().code == Code::Unsupported) { return 1000; }
  const auto entries = take(std::move(names));
  return std::ranges::count_if(entries, [](const auto& name) { return name != "." && name != ".."; });
}
std::optional<detail::Cache> existingCache(const storage::ProfileLease& lease, std::string_view name) {
  using namespace detail;
  try {
    return cache(lease, name);
  } catch (const Failure& failure) {
    if (failure.error.code != Code::Missing) { throw; }
    return std::nullopt;
  }
}
bool cacheMissing(const storage::ProfileLease& lease, std::string_view name) { return !existingCache(lease, name); }
std::optional<std::chrono::seconds> rescanPeriod(const storage::ProfileLease& lease) {
  using namespace detail;
  auto config = storage::ConfigFile::load(lease, "biglybt.config");
  if (!config) {
    if (config.error().code != Code::Missing) { throw Failure{config.error()}; }
    return std::nullopt;
  }
  if (config->recoverySource() != storage::RecoverySource::Primary) { return std::nullopt; }
  const auto& document = config->document();
  const auto* enabled = document.find("Sharing Rescan Enable");
  if (!enabled || enabled->type != core::Node::Type::Integer || enabled->integer != 1) { return std::nullopt; }
  const auto* period = document.find("Sharing Rescan Period");
  return std::chrono::seconds{period && period->type == core::Node::Type::Integer
      ? std::clamp<std::int64_t>(period->integer, 1, std::numeric_limits<std::int32_t>::max()) : 60};
}
core::SavedShareKind kind(unsigned value){return value==1?core::SavedShareKind::File:core::SavedShareKind::Directory;}
}
struct SavedSharingService::Impl {
 std::shared_ptr<const storage::ProfileLease> lease;std::filesystem::path profile;std::uint64_t session=0,generation=0;SharingMode mode=SharingMode::ReadOnlyPreview;std::thread::id worker;bool closed=false;std::stop_source lifetime;std::string catalogBytes;std::vector<std::weak_ptr<SavedShareHandle::Impl>> issued;
 struct Plan {ShareCreateReview review;tracker::OwnedTrackerEndpoint endpoint;detail::Payload payload;detail::SharePolicy policy;std::string catalog;std::optional<SavedShareSelector> replacement;bool changed;std::string contentsParent;std::stop_token receiver;std::stop_source cancel;};std::optional<Plan> plan;
 std::optional<std::chrono::seconds> scanInterval;
 std::optional<detail::StateStamp> scanSettings;
 bool scanSettingsObserved=false;
 std::chrono::steady_clock::time_point nextScan{},nextScanSettingsCheck{};
 std::vector<SavedShareSelector> pendingScan;
 std::vector<ContentsMember> pendingChildren;
 void check(const storage::ProfileLease& caller,std::uint64_t sid,bool normal=false)const{using namespace detail;require(!closed&&lease&&worker==std::this_thread::get_id()&&sid==session&&caller.sharesOwnership(*lease),Code::Conflict,"Sharing service belongs to another worker/session/profile");require(!normal||mode==SharingMode::Normal,Code::Unsupported,"Preview cannot mutate sharing state");actualProfile(caller,profile);}
 std::uint64_t catalogToken(const detail::CatalogRead& read,bool pending){std::string bytes=read.values.source->source->originalBytes()+std::to_string(read.sourceKind?static_cast<int>(*read.sourceKind):-1)+(pending?"pending":"");if(!generation||catalogBytes!=bytes){catalogBytes=std::move(bytes);++generation;}return generation;}
};
SavedSharingService::SavedSharingService(std::shared_ptr<Impl> value)noexcept:impl_(std::move(value)){}
SavedSharingService::~SavedSharingService(){static_cast<void>(close());}
std::expected<std::unique_ptr<SavedSharingService>,storage::Error> SavedSharingService::open(const storage::ProfileLease& lease,const std::filesystem::path& path,std::uint64_t session,SharingMode mode){try{using namespace detail;require(session!=0,Code::Unsupported,"Sharing session must be actual");actualProfile(lease,path);auto data=std::make_shared<Impl>();data->lease=take(lease.retain());data->profile=path;data->session=session;data->mode=mode;data->worker=std::this_thread::get_id();return std::unique_ptr<SavedSharingService>(new SavedSharingService(std::move(data)));}catch(const detail::Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Sharing service memory limit"});}}
std::expected<ShareCatalog,storage::Error> SavedSharingService::catalog(const storage::ProfileLease& lease,std::uint64_t sid) try {
  using namespace detail;
  auto state=impl_;
  state->check(lease,sid);
  auto access=take(lease.sourceAccess());
  require(access.observationsAllowed(),Code::Conflict,"Nested sharing catalog observation");
  auto read=loadCatalog(lease);
  ShareCatalog result;
  result.source=read.values.source;
  result.sourceKind=read.sourceKind;
  result.needsRecovery=read.needsRecovery||intentPresent(lease);
  result.generation=state->catalogToken(read,result.needsRecovery);
  if(result.needsRecovery){result.warning="Sharing needs explicit recovery before changes";}
  std::optional<SharePolicy> currentPolicy;
  std::optional<storage::Error> policyError;
  for(const auto& row:read.values.rows){
    bool available=row.available&&!result.needsRecovery;
    auto refusal=row.refusal.empty()&&result.needsRecovery?result.warning:row.refusal;
    if(!row.available&&row.removable&&!result.needsRecovery&&state->mode==SharingMode::Normal){
      try{
        if(policyError){throw Failure{*policyError};}
        if(!currentPolicy){
          try{currentPolicy=policy(lease);}catch(const Failure& error){policyError=error.error;throw;}
        }
        const auto current=payload(platform::pathFromUtf8(row.selected.file),*row.kind,*currentPolicy,state->lifetime.get_token());
        available=matchesSavedShareFingerprint(read.values,row,current);
        if(available){refusal.clear();}
      }catch(const Failure& error){refusal=error.error.message;}
    }
    result.rows.push_back({row.selected,available,std::move(refusal),row.removable&&!result.needsRecovery});
  }
  return result;
}catch(const detail::Failure& error){return std::unexpected(error.error);}
catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Sharing catalog memory limit"});}
std::expected<ShareCreateReview,storage::Error> SavedSharingService::prepareCreatePersistent(
    const storage::ProfileLease& lease, std::uint64_t sid, const std::filesystem::path& source,
    core::SavedShareKind kind, const tracker::OwnedTrackerEndpoint& endpoint, std::stop_token receiver) {
  return prepareCreation(lease, sid, source, kind, endpoint, receiver, std::nullopt);
}

std::expected<ShareCreateReview,storage::Error> SavedSharingService::prepareCreation(
    const storage::ProfileLease& lease, std::uint64_t sid, const std::filesystem::path& source,
    core::SavedShareKind kind, const tracker::OwnedTrackerEndpoint& endpoint, std::stop_token receiver,
    const std::optional<SavedShareSelector>& replacement, bool changed, std::string_view contentsParent) try {
  using namespace detail;
  auto state = impl_;
  state->check(lease, sid, true);
  requireScopedSource(state->profile, source, kind);
  require(!receiver.stop_requested() && !state->lifetime.stop_requested(), Code::Cancelled, "Share creation cancelled");
  auto retained = take(endpoint.retainedCopy(lease, sid));
  SharePolicy selected;
  std::string catalog;
  std::optional<std::string> savedFingerprint;
  {
    auto access = take(lease.sourceAccess());
    require(access.observationsAllowed() && !intentPresent(lease), Code::Conflict, "Sharing recovery is pending");
    const auto read = loadCatalog(lease);
    require(!read.needsRecovery, Code::Conflict, "Sharing catalog needs recovery");
    const auto file = platform::pathToUtf8(source);
    const auto row = std::ranges::find_if(read.values.rows, [&](const auto& item) { return item.selected.file == file; });
    if (replacement) {
      require(row != read.values.rows.end() && row->selected == *replacement && row->removable &&
          row->kind == kind && read.values.source->records[row->selected.sourceIndex].persistent == false &&
          (changed || cacheMissing(lease, row->selected.cacheFile)), Code::Conflict, "Selected share no longer needs a cache update");
      savedFingerprint = read.values.source->records[row->selected.sourceIndex].fingerprint;
    } else {
      require(row == read.values.rows.end(), Code::Conflict, "This source is already shared");
      if (!contentsParent.empty()) {
        const auto parent = std::ranges::find_if(read.values.rows, [&](const auto& item) { return item.selected.file == contentsParent; });
        require(parent != read.values.rows.end() && parent->scannableContents, Code::Conflict,
            "The directory-contents share changed since scanning");
        const auto root = platform::pathFromUtf8(contentsParent);
        const auto relative = source.lexically_relative(root);
        const auto recursive = read.values.source->records[parent->selected.sourceIndex].recursive.value();
        require(!relative.empty() && *relative.begin() != "." && *relative.begin() != ".." &&
            (recursive ? kind == core::SavedShareKind::File : relative == relative.filename()),
            Code::Conflict, "The child is outside the saved directory-contents shape");
      }
    }
    selected = policy(lease);
    catalog = read.values.source->source->originalBytes();
    require(selected.announce == endpoint.description().announceUrl, Code::Conflict, "Sharing policy does not match actual owned HTTP endpoint");
  }
  auto observed = payload(source, kind, selected, receiver);
  require(!replacement || (savedFingerprint != observed.fingerprint) == changed, Code::Conflict,
      "The share fingerprint differs from the selected cache update");
  take(endpoint.current(lease, sid));
  {
    auto access = take(lease.sourceAccess());
    const auto current = loadCatalog(lease);
    require(!current.needsRecovery && current.values.source->source->originalBytes() == catalog &&
        policy(lease) == selected, Code::Conflict, "Sharing sources changed during preparation");
  }
  state->check(lease, sid, true);
  cancel();
  const auto request = requests.fetch_add(1);
  require(request != 0, Code::Unsupported, "Sharing request counter exhausted");
  ShareCreateReview review{{sid, request}, source, kind, selected.announce};
  state->plan.emplace(Impl::Plan{review, std::move(retained), std::move(observed), std::move(selected),
      std::move(catalog), replacement, changed, std::string(contentsParent), receiver, {}});
  return review;
} catch (const detail::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::bad_alloc&) {
  return std::unexpected(storage::Error{storage::ErrorCode::Io, "Sharing plan memory limit"});
}

std::expected<std::optional<ShareMutationOutcome>,storage::Error> SavedSharingService::repairMissingShare(
    storage::ProfileLease& lease, std::uint64_t sid, const SavedShareSelector& selector,
    std::uint64_t generation, const tracker::OwnedTrackerEndpoint& endpoint, std::stop_token stop) try {
  using namespace detail;
  auto state = impl_;
  state->check(lease, sid, true);
  core::SavedShareKind kind;
  {
    auto access = take(lease.sourceAccess());
    require(access.observationsAllowed() && !intentPresent(lease), Code::Conflict, "Sharing recovery is pending");
    const auto read = loadCatalog(lease);
    require(!read.needsRecovery && state->catalogToken(read, false) == generation, Code::Conflict, "Displayed sharing catalog is stale");
    const auto row = std::ranges::find(read.values.rows, selector, &SharingValueRow::selected);
    require(row != read.values.rows.end() && row->removable, Code::Unsupported, "Selected saved share is unavailable");
    if (row->available || !cacheMissing(lease, selector.cacheFile)) { return std::nullopt; }
    require(!state->plan, Code::Conflict, "A reviewed share creation is still pending");
    kind = *row->kind;
  }
  const auto review = take(prepareCreation(lease, sid, platform::pathFromUtf8(selector.file), kind,
      endpoint, stop, selector));
  return take(confirmCreate(lease, sid, review.key, {}, stop));
} catch (const detail::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::bad_alloc&) {
  return std::unexpected(storage::Error{storage::ErrorCode::Io, "Sharing repair memory limit"});
}

std::expected<std::optional<ShareMutationOutcome>,storage::Error> SavedSharingService::pollRescan(
    storage::ProfileLease& lease, std::uint64_t sid, const tracker::OwnedTrackerEndpoint& endpoint,
    std::chrono::steady_clock::time_point now, std::stop_token stop) try {
  using namespace detail;
  auto state = impl_;
  state->check(lease, sid, true);
  if (state->plan || stop.stop_requested()) { return std::nullopt; }
  const bool inspectSettings = now >= state->nextScanSettingsCheck;
  if (inspectSettings) {
    state->nextScanSettingsCheck = now + std::chrono::seconds(1);
    const auto access = take(lease.sourceAccess());
    const auto root = lease.directoryHandle();
    if (!access.observationsAllowed() || take(io::stateStampAt(root, "biglybt.config.saving"))) { return std::nullopt; }
    const auto current = take(io::stateStampAt(root, "biglybt.config"));
    const bool same = !current ? !state->scanSettings : state->scanSettings && sameFile(*current, *state->scanSettings);
    if (!state->scanSettingsObserved || !same) {
      const auto interval = rescanPeriod(lease);
      state->scanSettings = current;
      state->scanSettingsObserved = true;
      if (interval != state->scanInterval) {
        state->scanInterval = interval;
        state->pendingScan.clear();
        state->pendingChildren.clear();
        if (interval) { state->nextScan = now + *interval; }
      }
    }
  }
  if (!state->scanInterval) { return std::nullopt; }
  const bool startScan = state->pendingScan.empty() && state->pendingChildren.empty() && now >= state->nextScan;
  if (inspectSettings || startScan || !state->pendingScan.empty() || !state->pendingChildren.empty()) {
    auto access = take(lease.sourceAccess());
    if (!access.observationsAllowed() || intentPresent(lease)) { return std::nullopt; }
    const auto read = loadCatalog(lease);
    if (read.needsRecovery) { return std::nullopt; }
    if (const auto pending = pendingShareSeed(read.values)) {
      return ShareMutationOutcome{ShareMutationTruth::Committed, pending, "Saved share awaits verification and seeding"};
    }
    if (startScan) {
      state->nextScan = now + *state->scanInterval;
      for (const auto& row : read.values.rows) {
        if (row.scannableContents || (row.removable && !row.available)) { state->pendingScan.push_back(row.selected); }
      }
    }
  }
  if (!state->pendingChildren.empty()) {
    auto child = std::move(state->pendingChildren.back());
    state->pendingChildren.pop_back();
    const auto review = take(prepareCreation(lease, sid, child.source, child.kind, endpoint, stop, {}, false, child.parent));
    return take(confirmCreation(lease, sid, review.key, true, {}, stop));
  }
  if (state->pendingScan.empty()) { return std::nullopt; }
  auto selected = std::move(state->pendingScan.back());
  state->pendingScan.pop_back();
  return rescanShare(lease, sid, selected, endpoint, stop);
} catch (const detail::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::bad_alloc&) {
  return std::unexpected(storage::Error{storage::ErrorCode::Io, "Sharing rescan memory limit"});
}

std::expected<void, storage::Error> SavedSharingService::acknowledgeRescanSeed(
    const storage::ProfileLease& lease, std::uint64_t sid, const SavedShareSelector& selected) try {
  using namespace detail;
  impl_->check(lease, sid, true);
  const auto access = take(lease.sourceAccess(true));
  require(!intentPresent(lease), Code::Conflict, "Sharing recovery is pending");
  const auto read = loadCatalog(lease);
  require(!read.needsRecovery, Code::Conflict, "Sharing catalog needs recovery");
  const auto pending = pendingShareSeed(read.values);
  if (!pending) { return {}; }
  require(pending->file == selected.file && pending->cacheFile == selected.cacheFile,
      Code::Conflict, "A different regenerated share is awaiting publication");
  auto config = take(storage::ConfigFile::load(lease, "sharing.config", ConfigLimits));
  require(config.recoverySource() == storage::RecoverySource::Primary &&
      config.document().originalBytes() == read.values.source->source->originalBytes(),
      Code::Conflict, "Pending share publication changed");
  const auto erased = config.document().eraseValue(PendingShareSeed);
  require(erased && *erased, Code::Conflict, "Pending share publication changed");
  return config.save(lease);
} catch (const detail::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::bad_alloc&) {
  return std::unexpected(storage::Error{storage::ErrorCode::Io, "Cannot acknowledge regenerated share publication"});
}

std::expected<std::optional<ShareMutationOutcome>,storage::Error> SavedSharingService::rescanShare(
    storage::ProfileLease& lease, std::uint64_t sid, const SavedShareSelector& selector,
    const tracker::OwnedTrackerEndpoint& endpoint, std::stop_token stop) try {
  using namespace detail;
  auto state = impl_;
  state->check(lease, sid, true);
  auto access = std::optional{take(lease.sourceAccess())};
  require(access->observationsAllowed() && !intentPresent(lease), Code::Conflict, "Sharing recovery is pending");
  const auto read = loadCatalog(lease);
  require(!read.needsRecovery, Code::Conflict, "Sharing catalog needs recovery");
  const auto row = std::ranges::find(read.values.rows, selector, &SharingValueRow::selected);
  if (state->plan || row == read.values.rows.end()) { return std::nullopt; }
  const auto source = platform::pathFromUtf8(selector.file);
  if (row->scannableContents) {
    requireScopedSource(state->profile, source, core::SavedShareKind::Directory);
    std::set<std::string_view> known;
    for (const auto& existing : read.values.rows) { known.insert(existing.selected.file); }
    const auto recursive = read.values.source->records[selector.sourceIndex].recursive.value();
    access.reset();
    auto root = absoluteDirectory(source);
    std::size_t visited = 0;
    std::vector<ContentsMember> additions;
    collectContents(root.get(), source, selector.file, recursive, 0, visited, known, additions, stop);
    state->pendingChildren = std::move(additions);
    return std::nullopt;
  }
  if (!row->removable || row->available) { return std::nullopt; }
  requireScopedSource(state->profile, source, *row->kind);
  const auto currentPolicy = policy(lease);
  const bool missing = cacheMissing(lease, selector.cacheFile);
  access.reset();
  const auto observed = payload(source, *row->kind, currentPolicy, stop);
  const bool changed = !matchesSavedShareFingerprint(read.values, *row, observed);
  if (!changed && !missing) { return std::nullopt; }
  const auto review = take(prepareCreation(lease, sid, source, *row->kind, endpoint, stop, selector, changed));
  return take(confirmCreation(lease, sid, review.key, true, {}, stop));
} catch (const detail::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::bad_alloc&) {
  return std::unexpected(storage::Error{storage::ErrorCode::Io, "Sharing rescan memory limit"});
}

std::expected<ShareMutationOutcome, storage::Error> SavedSharingService::confirmCreate(
    storage::ProfileLease& lease, std::uint64_t sid, ShareCreateKey key,
    engine::CreateProgressCallback progress, std::stop_token dispatch) {
  return confirmCreation(lease, sid, key, false, std::move(progress), dispatch);
}

std::expected<ShareMutationOutcome,storage::Error> SavedSharingService::confirmCreation(storage::ProfileLease& lease,std::uint64_t sid,ShareCreateKey key,bool queueSeed,engine::CreateProgressCallback progress,std::stop_token dispatch){auto state=impl_;bool began=false;try{
 using namespace detail;state->check(lease,sid,true);require(state->plan&&state->plan->review.key==key,Code::Conflict,"No matching owned share creation plan");auto plan=std::move(*state->plan);state->plan.reset();std::stop_source combined;const auto stop=[&]{combined.request_stop();};std::stop_callback requestStop(plan.receiver,stop),dispatchStop(dispatch,stop),ownerStop(state->lifetime.get_token(),stop),cancelStop(plan.cancel.get_token(),stop);require(!combined.stop_requested(),Code::Cancelled,"Share creation cancelled before effects");take(plan.endpoint.current(lease,sid));require(samePayload(plan.payload,payload(plan.review.source,plan.review.kind,plan.policy,combined.get_token())),Code::Conflict,"Share source changed since review");Intent intent;
 intent.op = "create";
 if (plan.replacement) { intent.op = plan.changed ? "regenerate" : "refresh"; }
 if (!plan.contentsParent.empty()) { intent.op = "add-child"; }
 intent.contentsParent = plan.contentsParent;
 intent.autoSeed = queueSeed;
 intent.source=platform::pathToUtf8(plan.review.source);intent.kind=plan.review.kind==core::SavedShareKind::File?1:2;intent.fingerprint=plan.payload.fingerprint;intent.policy=encodedPolicy(plan.policy);intent.request=key.request;std::string owner;std::optional<ShareMutationOutcome> success;
 {auto gate=take(lease.sourceAccess(true));require(!intentPresent(lease),Code::Conflict,"Sharing recovery is pending");auto current=loadCatalog(lease);require(!current.needsRecovery&&current.values.source->source->originalBytes()==plan.catalog&&policy(lease)==plan.policy,Code::Conflict,"Sharing sources changed since review");
  if (plan.changed) {
    requireCacheOutsideSharedPayload(current.values, state->profile, plan.replacement->cacheFile);
    if (const auto previous = existingCache(lease, plan.replacement->cacheFile)) {
      intent.previousCache = {previous->directoryIdentity.device, previous->directoryIdentity.inode,
          previous->file.identity.device, previous->file.identity.inode, sha256(previous->file.bytes)};
    }
  } else if (plan.replacement) {
    require(cacheMissing(lease, plan.replacement->cacheFile), Code::Conflict, "The original share cache returned since review");
  }
  auto before=family(lease);intent.beforePresent=before.primary.present;intent.before=before.primary.bytes;intent.backupPresent=before.backup.present;intent.backup=before.backup.bytes;owner=encodeIntent(intent);began=true;persistIntent(lease,{},owner);auto shares=directoryAt(lease.directoryHandle(),"shares",true);const auto sharesStamp=take(io::stateStamp(shares.get()));intent.sharesDev=sharesStamp.device;intent.sharesIno=sharesStamp.inode;
  auto stage=take(io::createStateDirectory(shares.get(), StageName));const auto stageStamp=take(io::stateStamp(stage.get()));
  intent.stageDev=stageStamp.device;intent.stageIno=stageStamp.inode;intent.phase=1;const auto refined=encodeIntent(intent);persistIntent(lease,owner,refined);owner=refined;}
 engine::CreateOptions options;options.source=plan.review.source;options.output=state->profile/"shares"/StageName/"created.torrent";options.trackerTiers={{plan.policy.announce}};options.comment=plan.policy.comment;options.extraHashes=plan.policy.extraHashes;options.dhtBackup=plan.policy.dhtBackup;options.filenameConversions=plan.policy.conversions;auto created=engine::createTorrent(options,std::move(progress),combined.get_token());if(!created){auto gate=take(lease.sourceAccess(true));auto store=::biglybtc::sharing::store(lease,intent,false);retireStage(store,intent);clearIntent(lease,owner);began=false;throw Failure{{created.error().code==engine::CreateErrorCode::Cancelled?Code::Cancelled:Code::Io,created.error().message}};}
 state->check(lease,sid,true);take(plan.endpoint.current(lease,sid));require(samePayload(plan.payload,payload(plan.review.source,plan.review.kind,plan.policy)),Code::Conflict,"Share source changed while hashing");
 {auto gate=take(lease.sourceAccess(true));require(!combined.stop_requested(),Code::Cancelled,"Share creation cancelled before durable row acceptance");auto current=loadCatalog(lease);require(!current.needsRecovery&&current.values.source->source->originalBytes()==plan.catalog&&policy(lease)==plan.policy,Code::Conflict,"Sharing sources changed while hashing");auto store=::biglybtc::sharing::store(lease,intent,false);
  auto staged=named(store.stage.get(),"created.torrent",32*1024*1024);require(staged.present,Code::Conflict,"Created share torrent missing");intent.data=staged.bytes;intent.fileDev=staged.identity.device;intent.fileIno=staged.identity.inode;
  for(unsigned part=1;part<=1000&&intent.cache.empty();++part){const auto name="cache"+std::to_string(part);auto directory=directoryAt(store.shares.get(),name,true);if(cacheEntries(directory.get())>=1000){continue;}std::uint64_t random=0;require(platform::fillSystemEntropy(&random, sizeof(random)),Code::Io,"Cannot allocate share cache name");random&=0x7fffffffffffffffULL;const auto leaf=std::to_string(random)+".torrent";if((!plan.replacement||plan.replacement->cacheFile!=name+"/"+leaf)&&!named(directory.get(),leaf,32*1024*1024).present){const auto stamp=take(io::stateStamp(directory.get()));intent.cache=name+"/"+leaf;intent.cacheDev=stamp.device;intent.cacheIno=stamp.inode;}}
  require(!intent.cache.empty(),Code::Conflict,"No safe share cache slot");
  std::expected<std::string, ShareValueError> after;
  if (plan.replacement) {
    after = refreshNonPersistentShare(current.values, *plan.replacement, intent.cache, intent.fingerprint);
  } else if (!plan.contentsParent.empty()) {
    after = appendDirectoryContentsShare(current.values, plan.contentsParent, plan.review.kind, intent.source, intent.cache, intent.fingerprint);
  } else {
    after = appendPersistentShare(current.values, plan.review.kind, intent.source, intent.cache, intent.fingerprint);
  }
  require(bool(after),Code::Conflict,"Cannot preserve the sharing catalog while saving the row");
  intent.after = queueSeed ? withPendingShareSeed(std::move(*after), intent.source, intent.cache) : std::move(*after);
  intent.phase=2;auto finalValues=readSharingValues(intent.after);require(bool(finalValues),Code::Conflict,"Invalid planned sharing result");const auto finalRow=std::find_if(finalValues->rows.begin(),finalValues->rows.end(),[&](const auto& row){return row.selected.file==intent.source&&row.selected.cacheFile==intent.cache;});require(finalRow!=finalValues->rows.end(),Code::Conflict,"Planned share row missing");
  auto message = "Persistent share created; publish separately to verify and seed";
  if (plan.replacement) { message = plan.changed ? "Changed share torrent regenerated" : "Missing share torrent rebuilt"; }
  if (!plan.contentsParent.empty()) { message = "Directory-contents share added a new child"; }
  success.emplace(ShareMutationOutcome{ShareMutationTruth::Committed, finalRow->selected, message});const auto ready=encodeIntent(intent);persistIntent(lease,owner,ready);owner=ready;if(created->publication!=engine::CreatePublication::Durable){return ShareMutationOutcome{ShareMutationTruth::Uncertain,std::nullopt,"Created torrent needs explicit sharing recovery after publication warning"};}
  store.stage = {};
  auto readyStore=::biglybtc::sharing::store(lease,intent,false);
  moveStaged(readyStore, intent);
  publishConfig(lease,intent);auto finalStore=::biglybtc::sharing::store(lease,intent,false);ownedFile(finalStore.target,intent);retireStage(finalStore,intent);retirePreviousCache(lease,state->profile,intent);clearIntent(lease,owner);
 }began=false;return std::move(*success);
 }catch(const detail::Failure& e){if(began){return ShareMutationOutcome{ShareMutationTruth::Uncertain,std::nullopt,"Sharing operation needs explicit recovery: "+e.error.message};}return std::unexpected(e.error);}catch(const std::bad_alloc&){if(began){return ShareMutationOutcome{ShareMutationTruth::Uncertain,std::nullopt,"Sharing operation needs recovery after memory failure"};}return std::unexpected(storage::Error{storage::ErrorCode::Io,"Sharing memory limit"});}}
std::expected<SavedShareHandle,storage::Error> SavedSharingService::retainShare(const storage::ProfileLease& lease,std::uint64_t sid,const SavedShareSelector& selector,std::uint64_t generation){try{using namespace detail;auto state=impl_;state->check(lease,sid,true);{auto gate=take(lease.sourceAccess());require(!intentPresent(lease),Code::Conflict,"Sharing recovery pending");auto read=loadCatalog(lease);require(!read.needsRecovery&&state->catalogToken(read,false)==generation,Code::Conflict,"Displayed sharing catalog is stale");}auto handle=take(SavedShareHandle::read(lease,state->profile,sid,selector,generation,state->lifetime.get_token()));std::erase_if(state->issued,[](const auto& weak){return weak.expired();});std::size_t retained=handle.retainedBytes();for(const auto& weak:state->issued){if(auto active=weak.lock()){retained+=SavedShareHandle(std::move(active)).retainedBytes();}}require(state->issued.size()<64&&retained<=128*1024*1024,Code::Unsupported,"Live sharing source limit reached");state->issued.push_back(handle.impl_);return handle;}catch(const detail::Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Sharing source memory limit"});}}
std::expected<ShareMutationOutcome,storage::Error> SavedSharingService::remove(storage::ProfileLease& lease,std::uint64_t sid,const SavedShareSelector& selected,std::uint64_t generation,std::stop_token stop){bool began=false;try{using namespace detail;auto state=impl_;state->check(lease,sid,true);require(!stop.stop_requested(),Code::Cancelled,"Share removal cancelled before effects");auto gate=take(lease.sourceAccess(true));require(!intentPresent(lease),Code::Conflict,"Sharing recovery pending");auto read=loadCatalog(lease);require(!read.needsRecovery&&state->catalogToken(read,false)==generation,Code::Conflict,"Sharing catalog changed or needs recovery");const auto selectedRow=std::find_if(read.values.rows.begin(),read.values.rows.end(),[&](const auto& row){return row.selected==selected;});require(selectedRow!=read.values.rows.end()&&selectedRow->removable,Code::Unsupported,"Selected row is not removable in the supported sharing domain");auto after=eraseShare(read.values,selected);require(bool(after),Code::Conflict,"Selected sharing row changed");requireCacheOutsideSharedPayload(read.values, state->profile, selected.cacheFile);auto f=family(lease);auto cached=cache(lease,selected.cacheFile);Intent intent;intent.op="remove";intent.phase=2;intent.source=selected.file;intent.kind=*selectedRow->kind==core::SavedShareKind::File?1:2;intent.cache=selected.cacheFile;intent.data=cached.file.bytes;intent.fileDev=cached.file.identity.device;intent.fileIno=cached.file.identity.inode;intent.sharesDev=cached.sharesIdentity.device;intent.sharesIno=cached.sharesIdentity.inode;intent.cacheDev=cached.directoryIdentity.device;intent.cacheIno=cached.directoryIdentity.inode;intent.beforePresent=f.primary.present;intent.before=f.primary.bytes;intent.backupPresent=f.backup.present;intent.backup=f.backup.bytes;intent.after=std::move(*after);intent.fingerprint=read.values.source->records[selected.sourceIndex].fingerprint.value();intent.request=requests.fetch_add(1);intent.policy="";const auto owner=encodeIntent(intent);ShareMutationOutcome success{ShareMutationTruth::Committed,std::nullopt,"Share removed; payload and library files retained"};began=true;persistIntent(lease,{},owner);publishConfig(lease,intent);auto s=store(lease,intent,true);ownedFile(s.target,intent);removeFile(s.directory.get(), s.target);clearIntent(lease,owner);began=false;return success;}catch(const detail::Failure& e){if(began){return ShareMutationOutcome{ShareMutationTruth::Uncertain,std::nullopt,"Share removal needs recovery: "+e.error.message};}return std::unexpected(e.error);}catch(const std::bad_alloc&){if(began){return ShareMutationOutcome{ShareMutationTruth::Uncertain,std::nullopt,"Share removal needs recovery after memory failure"};}return std::unexpected(storage::Error{storage::ErrorCode::Io,"Share removal memory limit"});}}
std::expected<void,storage::Error> SavedSharingService::recover(storage::ProfileLease& lease,std::uint64_t sid){try{using namespace detail;auto state=impl_;state->check(lease,sid,true);auto gate=take(lease.sourceAccess(true));auto primary=named(lease.directoryHandle(),IntentName,IntentLimit),saving=named(lease.directoryHandle(),std::string(IntentName)+".saving",IntentLimit);require(!named(lease.directoryHandle(),std::string(IntentName)+".bak",IntentLimit).present,Code::Conflict,"Unknown sharing intent backup");if(!primary.present&&!saving.present){require(!loadCatalog(lease).needsRecovery,Code::Conflict,"Unowned sharing configuration candidates require explicit review");return {};}
 std::string owner=saving.present?saving.bytes:primary.bytes;auto intent=parseIntent(owner);if(saving.present){if(primary.present){const auto previous=parseIntent(primary.bytes);require(previous.op==intent.op&&previous.request==intent.request&&previous.source==intent.source&&previous.before==intent.before&&previous.backup==intent.backup&&previous.previousCache==intent.previousCache&&previous.contentsParent==intent.contentsParent&&previous.phase<=intent.phase&&intent.phase<=previous.phase+1,Code::Conflict,"Sharing intent candidates are unrelated");}publishFile(lease.directoryHandle(), saving, IntentName, primary.present ? &primary.identity : nullptr);}
 if(intent.phase<2){require(configStage(family(lease),intent)==0,Code::Conflict,"Unexpected config effects in hashing share state");if (!intent.stageIno) {
  if (take(io::stateStampAt(lease.directoryHandle(), "shares"))) {
    auto shares = directoryAt(lease.directoryHandle(), "shares");
    require(!take(io::stateStampAt(shares.get(), StageName)), Code::Conflict,
        "Unrefined sharing staging directory requires review");
  }
 }if(intent.stageIno){auto s=store(lease,intent,true);require(!s.staged.present,Code::Conflict,"Unsealed completed creation requires review; its file is not cleanup authority");retireStage(s,intent);}clearIntent(lease,owner);return {};}
 const auto config=configStage(family(lease),intent);auto s=store(lease,intent,intent.op=="remove"||config==3);
 if(writesTorrent(intent)){
  if(config!=3){auto selectedPolicy=policy(lease);require(encodedPolicy(selectedPolicy)==intent.policy,Code::Conflict,"Sharing policy changed before committed creation");const auto observed=payload(platform::pathFromUtf8(intent.source),kind(intent.kind),selectedPolicy);require(observed.fingerprint==intent.fingerprint,Code::Conflict,"Shared source changed before recovery");}
  if(s.target.present){ownedFile(s.target,intent);require(!s.staged.present,Code::Conflict,"Duplicate owned share cache paths");}else{require(config!=3&&s.stage.get()!=InvalidStateHandle,Code::Conflict,"Committed sharing cache disappeared");ownedFile(s.staged,intent);moveStaged(s, intent);}
  s.stage = {};
  publishConfig(lease,intent);auto final=store(lease,intent,true);ownedFile(final.target,intent);retireStage(final,intent);retirePreviousCache(lease,state->profile,intent);
 }else{require(!s.staged.present,Code::Conflict,"Removal has a foreign creation staging file");if(s.target.present){ownedFile(s.target,intent);}else{require(config==3,Code::Conflict,"Share cache disappeared before row removal");}publishConfig(lease,intent);if(s.target.present){removeFile(s.directory.get(), s.target);}}
 clearIntent(lease,owner);state->catalogBytes.clear();return {};
 }catch(const detail::Failure& e){return std::unexpected(e.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Sharing recovery memory limit"});}}
void SavedSharingService::cancel()noexcept{if(impl_&&impl_->plan){impl_->plan->cancel.request_stop();impl_->plan.reset();}}
std::expected<void,storage::Error> SavedSharingService::close(){if(!impl_||impl_->closed){return {};}impl_->closed=true;impl_->lifetime.request_stop();cancel();for(auto& weak:impl_->issued){if(auto active=weak.lock()){SavedShareHandle(std::move(active)).revoke();}}impl_->issued.clear();impl_->lease.reset();return {};}
} // namespace biglybtc::sharing
