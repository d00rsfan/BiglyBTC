// SPDX-License-Identifier: GPL-2.0-or-later
#include "../platform/utf8_path.hpp"
#include "subscription_acquisition.hpp"
#include "subscription_association_values.hpp"
#include "existing_subscription_target.hpp"
#include "magnet_intake.hpp"
#include "category_store.hpp"
#include "manual_tag_store.hpp"
#include "subscription_values.hpp"
#include "saved_search_profile.hpp"
#include "original_filename_policy.hpp"
#include "biglybtc/saved_download_tags.hpp"
#include "biglybtc/tag_assignment_actions.hpp"
#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QScopedValueRollback>
#include <QTemporaryDir>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <thread>

namespace biglybtc::app {
namespace {
#include "subscription_acquisition_values.inc"
#include "subscription_acquisition_io.inc"
// Closed fault seam in the separately compiled fixture Host. It cannot
// construct a source/plan or alter production admission. Production has no env
// lookup and always passes a null storage observer.
void crashCheckpoint(std::string_view stage){
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
  const char* wanted=std::getenv("BIGLYBTC_SUBSCRIPTION_ACQUISITION_CRASH_AT");if(wanted&&stage==wanted){std::_Exit(86);}
  const char* failed=std::getenv("BIGLYBTC_SUBSCRIPTION_ACQUISITION_FAIL_AT");
  require(!failed||stage!=failed,storage::ErrorCode::Io,"Injected subscription publication failure");
#else
  (void)stage;
#endif
}

void finishCategoryDefinition(storage::ProfileLease& lease,const core::Node& files,
    std::optional<std::string_view> desired){
  const auto root=lease.directoryHandle();
  require(!storage::hasPendingCategoryDeletion(lease),storage::ErrorCode::Conflict,
      "Category removal requires review before completing the subscription");
  if(!desired){
    require(frozenFilesCurrent(root,&files),storage::ErrorCode::Conflict,
        "Subscription category definitions changed before completion");
    return;
  }

  constexpr std::size_t limit=4*1024*1024;
  const auto read=[&](const char* name){return readFile(root,name,limit);};
  const auto unchanged=[&](const FileValue& file){return matchesFrozenFile(file,*files.find(file.name));};
  const auto companionsCurrent=[&]{
    return unchanged(read("categories.config.bak"))&&unchanged(read("categories.config.saving"));
  };
  require(desired->size()<=limit&&companionsCurrent(),storage::ErrorCode::Conflict,
      "Subscription category definition or recovery files changed");
  auto primary=read("categories.config");
  auto stage=read("categories.config.new");
  if(primary.present&&primary.bytes==*desired){
    require(!stage.present,storage::ErrorCode::Conflict,"Unexpected stage after subscription category publication");
    return;
  }
  require(unchanged(primary)&&(!stage.present||stage.bytes==*desired),storage::ErrorCode::Conflict,
      "Subscription category definition is outside its owned publication states");
  const auto mode=primary.present?state::stateWriteMode(*primary.witness.stamp):0600U;
  if(!stage.present){
    const auto identity=[&]{
      const auto created=take(state::stageStateFile(root,stage.name,*desired,mode));
      return take(state::stateStamp(created.get()));
    }();
    stage=read("categories.config.new");
    require(stage.present&&state::sameStateIdentity(identity,*stage.witness.stamp),
        storage::ErrorCode::Conflict,"Subscription category stage identity changed");
  }
  {
#ifdef _WIN32
    const auto held=take(state::openWritableStateFile(root,stage.name,false));
#else
    const auto held=take(state::openStateFile(root,stage.name));
#endif
    const auto identity=take(state::stateStamp(held.get()));
    require(stage.bytes==*desired&&state::sameStateSnapshot(identity,*stage.witness.stamp),storage::ErrorCode::Conflict,
        "Subscription category stage differs from the owned definition");
#ifndef _WIN32
    require(state::stateWriteMode(identity)==mode,storage::ErrorCode::Conflict,
        "Subscription category stage permissions changed");
#endif
    take(state::syncStateFile(held.get()));
  }
  synchronize(root);
  crashCheckpoint("CategoryDefinitionStaged");
  require(named(root,primary)&&companionsCurrent(),storage::ErrorCode::Conflict,
      "Subscription category preimages changed before publication");
  const auto* previous=primary.present?&*primary.witness.stamp:nullptr;
#ifdef _WIN32
  primary.witness.releaseWitness();
#endif
  publishOwned(root,stage,primary.name,previous);
  synchronize(root);
  const auto published=read("categories.config");
  require(published.present&&published.bytes==*desired&&state::sameStateIdentity(*stage.witness.stamp,*published.witness.stamp)
      &&!read("categories.config.new").present&&companionsCurrent(),storage::ErrorCode::Conflict,
      "Subscription category postimage was not verified");
  crashCheckpoint("CategoryDefinitionPublished");
}

constexpr std::size_t TagFileBytes=4*1024*1024;

bool subscriptionTagBackupMatches(const FileValue& backup,const core::Node& original){
  if(!backup.present||backup.bytes!=field(original,"bytes")){return false;}
  const auto withoutChangeTime=[](std::string_view value){
    const auto last=value.rfind(':');
    if(last==std::string_view::npos||last==0){return std::string_view{};}
    const auto before=value.rfind(':',last-1);
    return before==std::string_view::npos?std::string_view{}:value.substr(0,before);
  };
  // Renaming may change ctime. The identity, mode, mtime and bytes must still
  // identify the actual previous primary, even if the old backup matched its bytes.
  const auto actual=stamp(*backup.witness.stamp),saved=field(original,"stamp");
  return withoutChangeTime(actual)==withoutChangeTime(saved);
}

bool subscriptionTagPublished(StateHandle root,const core::Node& files,std::string_view desired){
  const auto primary=readFile(root,"tag.config",TagFileBytes);
  return primary.present&&primary.bytes==desired
      &&subscriptionTagBackupMatches(readFile(root,"tag.config.bak",TagFileBytes),*files.find("tag.config"))
      &&!readFile(root,"tag.config.saving",TagFileBytes).present;
}

void finishSubscriptionTag(StateHandle root,const core::Node& files,std::string_view desired){
  require(desired.size()<=TagFileBytes,storage::ErrorCode::InvalidFormat,"Subscription tag postimage exceeds its bound");
  if(subscriptionTagPublished(root,files,desired)){synchronize(root);return;}
  const auto& original=*files.find("tag.config");
  auto primary=readFile(root,"tag.config",TagFileBytes);
  auto backup=readFile(root,"tag.config.bak",TagFileBytes);
  auto saving=readFile(root,"tag.config.saving",TagFileBytes);
  if(primary.present){
    require(matchesFrozenFile(primary,original)&&matchesFrozenFile(backup,*files.find("tag.config.bak"))
        &&(!saving.present||saving.bytes==desired),storage::ErrorCode::Conflict,
        "Subscription tag family is outside its owned publication states");
    const auto mode=state::stateWriteMode(*primary.witness.stamp);
    if(!saving.present){
      const auto identity=[&]{
        const auto created=take(state::stageStateFile(root,saving.name,desired,mode));
        return take(state::stateStamp(created.get()));
      }();
      saving=readFile(root,saving.name,TagFileBytes);
      require(saving.present&&saving.bytes==desired&&state::sameStateIdentity(identity,*saving.witness.stamp),
          storage::ErrorCode::Conflict,"Subscription tag stage changed");
    }
#ifndef _WIN32
    require((state::stateWriteMode(*saving.witness.stamp)&~mode)==0,storage::ErrorCode::Conflict,
        "Subscription tag stage permissions widened");
#endif
    {
#ifdef _WIN32
      const auto held=take(state::openWritableStateFile(root,saving.name,false));
#else
      const auto held=take(state::openStateFile(root,saving.name));
#endif
      require(state::sameStateSnapshot(take(state::stateStamp(held.get())),*saving.witness.stamp),
          storage::ErrorCode::Conflict,"Subscription tag stage changed before sync");
      take(state::syncStateFile(held.get()));
    }
    synchronize(root);
    crashCheckpoint("TagMembershipStaged");
    require(named(root,backup)&&named(root,saving),storage::ErrorCode::Conflict,"Subscription tag names changed");
    const auto* previous=backup.present?&*backup.witness.stamp:nullptr;
#ifdef _WIN32
    backup.witness.releaseWitness();
#endif
    publishOwned(root,primary,backup.name,previous);
    synchronize(root);
    crashCheckpoint("TagMembershipBackupPublished");
#ifdef _WIN32
    primary.witness.releaseWitness();
#endif
    backup=readFile(root,backup.name,TagFileBytes);
  }
  require(subscriptionTagBackupMatches(backup,original)&&saving.present&&saving.bytes==desired&&named(root,backup),
      storage::ErrorCode::Conflict,"Subscription tag backup or stage is outside its owned publication states");
#ifndef _WIN32
  require((state::stateWriteMode(*saving.witness.stamp)&~state::stateWriteMode(*backup.witness.stamp))==0,
      storage::ErrorCode::Conflict,"Subscription tag recovery stage permissions widened");
#endif
  publishOwned(root,saving,primary.name);
  synchronize(root);
  require(subscriptionTagPublished(root,files,desired),storage::ErrorCode::Conflict,
      "Subscription tag postimage was not verified");
  crashCheckpoint("TagMembershipPublished");
}
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
void crashIntakeStage(storage::TorrentIntakeStage stage){switch(stage){case storage::TorrentIntakeStage::JournalSynced:crashCheckpoint("JournalSynced");break;case storage::TorrentIntakeStage::StatePublished:crashCheckpoint("StatePublished");break;case storage::TorrentIntakeStage::ArchivePublished:crashCheckpoint("ArchivePublished");break;case storage::TorrentIntakeStage::InventoryPublished:crashCheckpoint("InventoryPublished");break;}}
#endif
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
void downloadStateStage(storage::SubscriptionDownloadStateStage stage){if(stage==storage::SubscriptionDownloadStateStage::SavingSynced){crashCheckpoint("DownloadStateSavingSynced");}}
#endif
using DownloadStateObserver=void(*)(storage::SubscriptionDownloadStateStage);
DownloadStateObserver downloadStateObserver()noexcept{
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
  const char* wanted=std::getenv("BIGLYBTC_SUBSCRIPTION_ACQUISITION_CRASH_AT");if(wanted&&std::string_view(wanted)=="DownloadStateSavingSynced"){return downloadStateStage;}
#endif
  return nullptr;
}
void automaticCancelAt(std::stop_source& receiver,std::string_view stage){
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
  const char* wanted=std::getenv("BIGLYBTC_SUBSCRIPTION_ACQUISITION_CANCEL_AT");if(wanted&&stage==wanted&&stage=="AutomaticQueuedPublished"){receiver.request_stop();}
#else
  (void)receiver;(void)stage;
#endif
}
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
void subscriptionAdmissionStage(storage::SubscriptionDownloadStateStage stage){
  if(stage==storage::SubscriptionDownloadStateStage::SavingSynced){
    crashCheckpoint("AutomaticQueueSavingSynced");crashCheckpoint("TagAdmissionSavingSynced");
  }
}
#endif
DownloadStateObserver admissionObserver()noexcept{
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
  const char* wanted=std::getenv("BIGLYBTC_SUBSCRIPTION_ACQUISITION_CRASH_AT");
  if(wanted&&(std::string_view(wanted)=="AutomaticQueueSavingSynced"||std::string_view(wanted)=="TagAdmissionSavingSynced")){return subscriptionAdmissionStage;}
#endif
  return nullptr;
}
std::int64_t nowMillis(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
std::string resultsName(const search::SavedSubscriptionResultSelector& selected){return hex(selected.subscription.shortId)+".results";}
bool sameValues(const AssociationReadValues& a,const AssociationReadValues& b){
  return a.association==b.association&&a.results==b.results&&a.finalConfiguration==b.finalConfiguration;
}
}
struct SavedSubscriptionAcquisition::Impl {
  enum class TagPublication {None,Required,Pending,Refreshed};
  using TagMembershipEdit=storage::ManualTagStore::SubscriptionMembership;
  std::shared_ptr<const storage::ProfileLease> lease;
  std::filesystem::path profile,destination;
  std::uint64_t session=0;
  std::thread::id worker=std::this_thread::get_id();
  search::SavedSubscriptionResultSelector selected;
  std::optional<search::SavedSubscriptionResultSnapshot> source;
  std::unique_ptr<search::SubscriptionMetainfoFetch> fetch;
  std::shared_ptr<std::stop_source> stopped=std::make_shared<std::stop_source>();
  std::optional<std::stop_callback<std::function<void()>>> receiver;
  std::optional<storage::PreparedStoppedSubscriptionIntake> plan;
  std::optional<storage::ExistingStoppedSubscriptionTarget> existing;
  std::optional<storage::TorrentIntakeMetadata> metadata;
  std::string preparedSource;bool newAssociation=false;
  std::optional<Intent> intent;
  std::string ownerBytes,tempDirectory,tempScope,tempHash;
  std::optional<core::TorrentHash> hash;
  Outcome result;RuntimeTargetCheck runtimeTargetCheck;
  bool ready=false,terminal=false,closed=false,automatic=false;
  bool withinOwnerBarrier=false;
  TagPublication tagPublication=TagPublication::None;
  std::optional<bool> tagManagerEnabled;

  void guard(const storage::ProfileLease& caller,std::uint64_t current)const {
    require(!closed&&lease&&worker==std::this_thread::get_id()&&session==current&&current&&lease->sharesOwnership(caller),storage::ErrorCode::Conflict,"Acquisition worker, session or held profile changed");
    profileCurrent(caller,profile);
  }
  void closeFetch(){if(fetch){fetch->requestCancel();fetch->close();fetch.reset();}}
  void cleanupTemp(){if(!tempDirectory.empty()){Intent temporary;temporary.tempDirectory=tempDirectory;temporary.tempScope=tempScope;temporary.tempHash=tempHash;cleanupTemporary(temporary);tempDirectory.clear();}}
  bool validSourceBoundary(const storage::ProfileSourceAccess& access)const{
    return access.observationsAllowed()||withinOwnerBarrier;
  }
  void persisted(storage::ProfileLease& caller){const auto next=encodeIntent(*intent);{auto access=take(caller.sourceAccess(true));require(validSourceBoundary(access),storage::ErrorCode::Conflict,"Nested acquisition source write");publishIntent(caller.directoryHandle(),ownerBytes,*intent);}ownerBytes=next;}
  const core::TorrentHash& target()const {return plan?plan->images().hash:existing->images().hash;}
  const storage::OriginalTorrentIdentity& targetIdentity()const {return plan?plan->images().identity:existing->images().identity;}
  bool localAssociation()const {return plan?plan->images().localAssociation:existing->images().localAssociation;}
  std::optional<ResolvedSubscriptionTag> validateValues(const core::Node& frozen)const {
    require((plan||existing)&&intent,storage::ErrorCode::Conflict,"Acquisition plan is absent");
    require(field(frozen,"schema")=="BiglyBTC.Subscription.Acquisition.Source.V1"&&field(frozen,"profile")==platform::pathToUtf8(profile),storage::ErrorCode::Conflict,"Acquisition profile binding changed");
    require(selectedBytes(selected)==intent->selection,storage::ErrorCode::Conflict,"Acquisition result identity changed");
    std::optional<ResolvedSubscriptionTag> tag;
    if(intent->mode!=IntentMode::LegacyFresh){
      require(intentTarget(*intent)==target()&&intent->stateBaseSha256==digest(plan?plan->images().afterState:existing->images().state),
          storage::ErrorCode::Conflict,"Fixed preparation does not match its storage base");
      auto rows=search::parseSubscriptionResults(field(frozen,"results"));require(rows.has_value(),storage::ErrorCode::InvalidFormat,"Frozen subscription results malformed");const auto row=std::ranges::find(rows->rows,selected.resultKey,&search::SubscriptionResultValue::key);require(row!=rows->rows.end()&&!row->read&&!row->deleted,storage::ErrorCode::Conflict,"Frozen selected result is not unread/live");
      auto raw=search::SavedSubscriptionResultSnapshot::frozenRawScrapeCounts(row->json);require(raw.has_value(),storage::ErrorCode::InvalidFormat,"Frozen saved raw scrape counts malformed");
      const auto* preparation=plan?plan->fixedPreparation():existing->fixedPreparation();
      require(preparation,storage::ErrorCode::Conflict,"Storage recipe has no fixed preparation");
      const bool currentAdmissionPolicy=preparation->manualAutoPause.has_value()||preparation->stoppedForPreparation.has_value();
      auto [fixed,resolvedTag]=frozenPreparation(frozen,selected,target(),
          automaticMode(intent->mode)?search::SubscriptionIndexPurpose::AutomaticAcquisition:search::SubscriptionIndexPurpose::Manual,
          std::move(*raw),currentAdmissionPolicy,plan.has_value()&&currentAdmissionPolicy);
      require(!resolvedTag||!resolvedTag->alreadyMember||existing||currentAdmissionPolicy,
          storage::ErrorCode::Conflict,"Legacy acquisition cannot replace a saved tag member");
      if(resolvedTag&&(!resolvedTag->alreadyMember||plan)&&!intent->stopped&&!intent->done){
        const auto seconds=intent->when?*intent->when/1000:1;
        take(storage::ManualTagStore::planSubscriptionMembership(
            resolvedTag->before,{resolvedTag->id,target(),seconds},
            resolvedTag->alreadyMember?TagMembershipEdit::ReplaceStale:TagMembershipEdit::Assign));
      }
      require(preparation->rawShortId==fixed.rawShortId&&preparation->newAssociation==fixed.newAssociation&&
          intent->newAssociation==fixed.newAssociation&&preparation->rawCounts.seeds==fixed.rawCounts.seeds&&
          preparation->rawCounts.peers==fixed.rawCounts.peers&&preparation->network==fixed.network&&
          preparation->category==fixed.category&&preparation->tagActions==fixed.tagActions&&
          preparation->manualAutoPause==fixed.manualAutoPause&&preparation->stoppedForPreparation==fixed.stoppedForPreparation,
          storage::ErrorCode::Conflict,"Storage recipe differs from the frozen subscription result and policy");
      tag=std::move(resolvedTag);
    }
    if(automaticMode(intent->mode)){
      const auto* roots=frozen.find("roots");const auto* settings=roots?roots->find("biglybt.config"):nullptr;require(settings&&settings->type==core::Node::Type::Dictionary,storage::ErrorCode::Conflict,"Automatic frozen settings witness missing");
      auto actual=search::detail::readSubscriptionAutomaticPolicy(document(field(*settings,"bytes")),platform::pathToUtf8(profile));const auto* policy=plan?plan->automaticPolicy():existing->automaticPolicy();require(actual&&policy&&*actual==*policy,storage::ErrorCode::Conflict,"Automatic storage policy differs from the actual frozen source");
    }
    if(intent->values){
      require(intent->when.has_value(),storage::ErrorCode::InvalidFormat,"Acquisition time missing");
      const auto purpose=automaticMode(intent->mode)?search::SubscriptionIndexPurpose::AutomaticAcquisition:
          search::SubscriptionIndexPurpose::Manual;
      const auto projected=[&](bool localOnly){
        return associationRead(field(frozen,"configuration"),field(frozen,"results"),
            selected,target(),*intent->when,localOnly,purpose);
      };
      const bool localOnly=localAssociation();
      // Existing journals may already hold the exact older postimage. The
      // publisher independently requires public metainfo even for those rows.
      require(sameValues(*intent->values,projected(localOnly))
          ||(localOnly&&sameValues(*intent->values,projected(false))),
          storage::ErrorCode::Conflict,"Acquisition subscription postimages do not match the owned attempt");
    }
    return tag;
  }
  core::SavedTagAddMember tagEdit(const ResolvedSubscriptionTag& tag)const{
    require(intent&&intent->when&&*intent->when>=0,storage::ErrorCode::InvalidFormat,
        "Subscription tag membership time is missing");
    return {tag.id,target(),*intent->when/1000};
  }
  // Called only after storage independently proves all three exact postimages.
  Outcome settleLegacy(storage::ProfileLease& caller,bool allowNewValues) {
    require(plan&&intent&&take(plan->inspect(caller,ownerBytes))==storage::PreparedStoppedSubscriptionIntake::State::Committed,storage::ErrorCode::Conflict,"Stopped intake completion is not proven");
    result.imported=true;result.hash=plan->images().hash;hash=result.hash;
    auto frozen=document(intent->source);validateValues(frozen.root());
    auto child=sourceDirectory(caller,frozen.root());
    const auto name=resultsName(selected);
    const auto beforeConfig=field(frozen.root(),"configuration"),beforeResults=field(frozen.root(),"results");
    const auto configBackup=optionalField(frozen.root(),"configuration_backup"),resultsBackup=optionalField(frozen.root(),"results_backup");
    bool current=false;
    {auto access=take(caller.sourceAccess());require(access.observationsAllowed(),storage::ErrorCode::Conflict,"Nested acquisition source observation");current=staticBindings(caller.directoryHandle(),child.get(),frozen.root());}
    const bool stopBeforeValues=!intent->done&&(stopped->stop_requested()||!current||!allowNewValues);
    if(!intent->values&&!intent->stopped&&!stopBeforeValues){
      // Initial A/R/F construction requires the unchanged actual before pair.
      {auto access=take(caller.sourceAccess());require(access.observationsAllowed(),storage::ErrorCode::Conflict,"Nested acquisition source observation");knownFamily(caller.directoryHandle(),"subscriptions.config",{beforeConfig},configBackup);knownFamily(child.get(),name,{beforeResults},resultsBackup);require(readFile(caller.directoryHandle(),"subscriptions.config").bytes==beforeConfig&&readFile(child.get(),name).bytes==beforeResults,storage::ErrorCode::Conflict,"Subscription changed before association preparation");}
      intent->when=nowMillis();intent->values=associationRead(beforeConfig,beforeResults,selected,
          plan->images().hash,*intent->when,localAssociation());persisted(caller);
    }
    {
      auto access=take(caller.sourceAccess(true));require(access.observationsAllowed(),storage::ErrorCode::Conflict,"Nested acquisition source publication");if(runtimeTargetCheck){take(runtimeTargetCheck(targetIdentity()));}
      const auto progress=logicalProgress(caller.directoryHandle(),child.get(),name,beforeConfig,configBackup,beforeResults,resultsBackup,intent->values,intent->stopped,intent->done);
      const auto persistHere=[&]{publishIntent(caller.directoryHandle(),ownerBytes,*intent);ownerBytes=encodeIntent(*intent);};
      const auto revoked=[&]{return stopped->stop_requested()||!staticBindings(caller.directoryHandle(),child.get(),frozen.root());};
      const auto rollback=[&]{
        // Persist the refusal BEFORE rolling back any owned subscription value.
        // A crash during rollback must never forward this attempt later.
        intent->stopped=true;persistHere();
        writeValue(caller.directoryHandle(),"subscriptions.config",beforeConfig);writeValue(child.get(),name,beforeResults);
        require(readFile(caller.directoryHandle(),"subscriptions.config").bytes==beforeConfig&&readFile(child.get(),name).bytes==beforeResults,storage::ErrorCode::Conflict,"Acquisition rollback is incomplete");
      };
      if(intent->done){require(intent->values&&readFile(caller.directoryHandle(),"subscriptions.config").bytes==intent->values->finalConfiguration&&readFile(child.get(),name).bytes==intent->values->results,storage::ErrorCode::Conflict,"Completed acquisition values were externally changed");}
      else if(intent->stopped||stopBeforeValues||revoked()){rollback();}
      else{
        require(intent->values.has_value(),storage::ErrorCode::Conflict,"Acquisition postimages absent");
        if(progress==0){writeValue(caller.directoryHandle(),"subscriptions.config",intent->values->association);crashCheckpoint("AssociationPublished");}
        if(revoked()){rollback();}else{
          if(progress<=1){writeValue(child.get(),name,intent->values->results);crashCheckpoint("ReadPublished");}
          if(revoked()){rollback();}else{
            if(progress<=2){writeValue(caller.directoryHandle(),"subscriptions.config",intent->values->finalConfiguration);crashCheckpoint("FinalPublished");}
            if(revoked()){rollback();}else{
              require(readFile(caller.directoryHandle(),"subscriptions.config").bytes==intent->values->finalConfiguration&&readFile(child.get(),name).bytes==intent->values->results,storage::ErrorCode::Conflict,"Acquisition final postimages changed");
              intent->done=true;persistHere();crashCheckpoint("Done"); // Durable linearization point.
            }
          }
        }
      }
      result.associated=intent->done;result.read=intent->done;result.cancelled=intent->stopped&&stopped->stop_requested();
      if(intent->stopped){result.warning=QStringLiteral("Torrent saved stopped; the subscription result remains unread.");}
      // Final proof, Done publication and acknowledgement share ONE gate. A
      // different genuine writer cannot intervene before this result is sealed.
      cleanupTemporary(*intent);tempDirectory.clear();removeIntent(caller.directoryHandle(),ownerBytes);
    }
    intent.reset();ownerBytes.clear();result.needsReview=false;terminal=true;ready=false;return result;
  }
  void storageCurrent(storage::ProfileLease& caller){
    require(intent.has_value(),storage::ErrorCode::Conflict,"Acquisition owner missing");
    if(plan){(void)take(plan->inspectAssociationState(caller,ownerBytes));}
    else{require(existing.has_value(),storage::ErrorCode::Conflict,"Existing target witness missing");(void)take(existing->inspectState(caller,session,ownerBytes));}
  }
  void automaticArtifacts(storage::ProfileLease& caller,bool sourceCurrent){
    if(!intent||!automaticMode(intent->mode)){return;}
    if(intent->done){auto access=take(caller.sourceAccess());require(validSourceBoundary(access),storage::ErrorCode::Conflict,"Nested completed artifact observation");require(plan?take(plan->automaticArtifactPresent(caller,ownerBytes)):take(existing->automaticArtifactPresent(caller,session,ownerBytes)),storage::ErrorCode::Conflict,"Done automatic artifact changed");return;}
    if(intent->stopped||stopped->stop_requested()||!sourceCurrent){return;}
    auto frozen=document(intent->source);auto child=sourceDirectory(caller,frozen.root());
    auto access=take(caller.sourceAccess(true));require(validSourceBoundary(access),storage::ErrorCode::Conflict,"Nested automatic artifact publication");if(!staticBindings(caller.directoryHandle(),child.get(),frozen.root())){return;}
    if(plan){take(plan->prepareAutomaticArtifacts(caller,ownerBytes));intent->plan=plan->frozenJournal();}
    else{take(existing->prepareAutomaticArtifacts(caller,session,ownerBytes));intent->plan=existing->frozenRecipe();}
    if(encodeIntent(*intent)!=ownerBytes){crashCheckpoint("AutomaticArtifactStaged");publishIntent(caller.directoryHandle(),ownerBytes,*intent);ownerBytes=encodeIntent(*intent);}crashCheckpoint("AutomaticArtifactRecorded");
    // The new inode is now part of the durable exact owner recipe. No body-only
    // inference may publish/delete it, including after rename-before-progress.
    if(plan){take(plan->publishAutomaticArtifact(caller,ownerBytes));}else{take(existing->publishAutomaticArtifact(caller,session,ownerBytes));}crashCheckpoint("AutomaticArtifactPublished");
  }
  Outcome settle(storage::ProfileLease& caller,bool sourceCurrent,bool publishingTag=false){
    if(intent&&intent->mode==IntentMode::LegacyFresh){return settleLegacy(caller,sourceCurrent);}
    automaticArtifacts(caller,sourceCurrent);storageCurrent(caller);result.hash=target();hash=result.hash;result.imported=plan.has_value();
    require(intent.has_value(),storage::ErrorCode::Conflict,"V2 owner absent");auto frozen=document(intent->source);const auto tag=validateValues(frozen.root());auto child=sourceDirectory(caller,frozen.root());
    const auto active = take(state::openStateDirectory(caller.directoryHandle(), "active"));
    const auto directory = take(state::stateStamp(active.get()));
    const auto activeName = take(state::stateStampAt(caller.directoryHandle(), "active"));
    require(directory.owned && activeName && state::sameStateDirectory(directory, *activeName),
        storage::ErrorCode::Conflict, "V2 active directory changed");
    const auto configBefore=field(frozen.root(),"configuration"),resultsBefore=field(frozen.root(),"results"),name=resultsName(selected),stateName=target().hex()+".dat";
    const auto configBackup=optionalField(frozen.root(),"configuration_backup"),resultsBackup=optionalField(frozen.root(),"results_backup");
    const bool oldTarget=existing.has_value();const auto stateBase=plan?plan->images().afterState:existing->images().state;const auto prepared=plan?plan->images().afterState:existing->images().statePrepared;const auto associated=plan?plan->images().afterAssociationState:existing->images().stateAfterAssociation;const auto backup=plan?std::optional<std::string_view>{}:existing->images().stateBackup;
    const auto inventoryChange=plan?plan->inventoryChange():existing->inventoryChange();
    if(!intent->values){
      // Only source membership is sealed before intake/cache. Freeze w and the
      // read/retention values once at the actual association commit boundary.
      {auto access=take(caller.sourceAccess());require(validSourceBoundary(access),storage::ErrorCode::Conflict,"Nested V2 preparation observation");
        require(contents(readFile(caller.directoryHandle(),"subscriptions.config"))==std::optional{configBefore}&&contents(readFile(caller.directoryHandle(),"subscriptions.config.bak"))==configBackup&&!readFile(caller.directoryHandle(),"subscriptions.config.saving").present&&contents(readFile(child.get(),name))==std::optional{resultsBefore}&&contents(readFile(child.get(),name+".bak"))==resultsBackup&&!readFile(child.get(),name+".saving").present,storage::ErrorCode::Conflict,"Subscription changed before first V2 association write");
        const auto primary=readFile(active.get(),stateName,16*1024*1024),staged=readFile(active.get(),stateName+".saving",16*1024*1024),oldBackup=readFile(active.get(),stateName+".bak",16*1024*1024);require(primary.present&&(primary.bytes==stateBase||(oldTarget&&primary.bytes==prepared))&&(!staged.present||(oldTarget&&staged.bytes==prepared))&&contents(oldBackup)==(backup?std::optional<std::string>{std::string(*backup)}:std::nullopt),storage::ErrorCode::Conflict,"V2 callback state appeared before its association plan");}
      intent->when=nowMillis();intent->values=associationRead(configBefore,resultsBefore,selected,
          target(),*intent->when,localAssociation(),automaticMode(intent->mode)
              ?search::SubscriptionIndexPurpose::AutomaticAcquisition:search::SubscriptionIndexPurpose::Manual);
      require(intent->values->newAssociation==intent->newAssociation,storage::ErrorCode::Conflict,
          "Association membership changed");persisted(caller);
    }
    {
      auto access=take(caller.sourceAccess(true));require(validSourceBoundary(access),storage::ErrorCode::Conflict,"Nested V2 acquisition write");if(runtimeTargetCheck&&!publishingTag){take(runtimeTargetCheck(targetIdentity()));}storageCurrent(caller);
      const auto progress=logicalCallbackProgress(caller.directoryHandle(),child.get(),active.get(),name,stateName,configBefore,configBackup,resultsBefore,resultsBackup,stateBase,prepared,associated,backup,*intent->values,oldTarget,intent->stopped,intent->done,inventoryChange);
      const auto persistHere=[&]{publishIntent(caller.directoryHandle(),ownerBytes,*intent);ownerBytes=encodeIntent(*intent);};
      const auto revoked=[&]{if(runtimeTargetCheck){take(runtimeTargetCheck(targetIdentity()));}return stopped->stop_requested()||!sourceCurrent||!staticBindings(caller.directoryHandle(),child.get(),frozen.root());};
      const auto artifactCurrent=[&]{if(automaticMode(intent->mode)){require(plan?take(plan->automaticArtifactPresent(caller,ownerBytes)):take(existing->automaticArtifactPresent(caller,session,ownerBytes)),storage::ErrorCode::Conflict,"Automatic named artifact changed before durable completion");}};
      const auto publishAdmission=[&](bool forward,DownloadStateObserver observer=nullptr){
        if(plan){take(plan->publishAdmissionState(caller,ownerBytes,forward,observer));}
        else{take(existing->publishAdmissionState(caller,session,ownerBytes,forward,observer));}
      };
      const auto rollback=[&]{intent->stopped=true;persistHere();if(automaticMode(intent->mode)){crashCheckpoint("AutomaticCancellationRecorded");}if(inventoryChange){publishAdmission(false);}writeValue(caller.directoryHandle(),"subscriptions.config",configBefore);writeValue(child.get(),name,resultsBefore);if(plan){take(plan->rollbackAssociationState(caller,ownerBytes));}else{take(existing->rollbackState(caller,session,ownerBytes));}storageCurrent(caller);require(logicalCallbackProgress(caller.directoryHandle(),child.get(),active.get(),name,stateName,configBefore,configBackup,resultsBefore,resultsBackup,stateBase,prepared,associated,backup,*intent->values,oldTarget,true,false,inventoryChange)==0&&readFile(caller.directoryHandle(),"subscriptions.config").bytes==configBefore&&readFile(child.get(),name).bytes==resultsBefore&&readFile(active.get(),stateName,16*1024*1024).bytes==stateBase,storage::ErrorCode::Conflict,"V2 rollback remains incomplete");if(automaticMode(intent->mode)){if(plan){take(plan->rollbackAutomaticArtifact(caller,ownerBytes));}else{take(existing->rollbackAutomaticArtifact(caller,session,ownerBytes));}}};
      const auto actions=callbackActions(oldTarget,inventoryChange.has_value());
      if(!intent->done){
        if(intent->stopped||revoked()){rollback();}
        else{
          for(unsigned n=progress;n<actions.size();++n){
            if(revoked()){rollback();break;}
            artifactCurrent();switch(actions[n]){
              case CallbackAction::PrepareCache:take(existing->publishPreparedState(caller,session,ownerBytes));crashCheckpoint("ExistingCachePublished");break;
              case CallbackAction::Association:writeValue(caller.directoryHandle(),"subscriptions.config",intent->values->association);crashCheckpoint("AssociationPublished");break;
              case CallbackAction::DownloadState:if(plan){take(plan->publishAssociationState(caller,ownerBytes,downloadStateObserver()));}else{take(existing->publishAssociationState(caller,session,ownerBytes,downloadStateObserver()));}crashCheckpoint("DownloadStatePublished");break;
              case CallbackAction::Read:writeValue(child.get(),name,intent->values->results);crashCheckpoint("ReadPublished");break;
              case CallbackAction::Admission:
                publishAdmission(true,admissionObserver());
                if(automaticMode(intent->mode)){
                  automaticCancelAt(*stopped,"AutomaticQueuedPublished");crashCheckpoint("AutomaticQueuedPublished");
                }
                crashCheckpoint("TagAdmissionPublished");
                break;
              case CallbackAction::Final:writeValue(caller.directoryHandle(),"subscriptions.config",intent->values->finalConfiguration);crashCheckpoint("FinalPublished");break;
            }
            storageCurrent(caller);
          }
          if(!intent->stopped){if(revoked()){rollback();}else{artifactCurrent();require(logicalCallbackProgress(caller.directoryHandle(),child.get(),active.get(),name,stateName,configBefore,configBackup,resultsBefore,resultsBackup,stateBase,prepared,associated,backup,*intent->values,oldTarget,false,true,inventoryChange)==actions.size(),storage::ErrorCode::Conflict,"V2 final postimages changed");intent->done=true;persistHere();crashCheckpoint("Done");}}
        }
      }else{artifactCurrent();require(progress==actions.size(),storage::ErrorCode::Conflict,"V2 Done lacks its final postimages");}
      const bool dropStale=intent->stopped&&tag&&tag->alreadyMember&&plan;
      if(dropStale||(intent->done&&tag&&(!tag->alreadyMember||plan))){
        if(!publishingTag&&tagPublication!=TagPublication::Refreshed){tagPublication=TagPublication::Pending;return result;}
        const auto edit=tagEdit(*tag);
        const auto operation=dropStale?TagMembershipEdit::DropStale
            :tag->alreadyMember?TagMembershipEdit::ReplaceStale:TagMembershipEdit::Assign;
        const auto expected=take(storage::ManualTagStore::planSubscriptionMembership(tag->before,edit,operation));
        const auto& files=*frozen.find("tag_files");
        if(publishingTag){
          finishSubscriptionTag(caller.directoryHandle(),files,expected.source->originalBytes());
          storage::ManualTagStore::acceptSubscriptionMembership(caller,tag->before,edit,expected,operation);
          return result;
        }
        require(subscriptionTagPublished(caller.directoryHandle(),files,expected.source->originalBytes()),
            storage::ErrorCode::Conflict,"Subscription tag changed after its owner refreshed");
        result.tagMembership.emplace(TagMembership{tag->before.source,expected.source});
      }
      require(!publishingTag,storage::ErrorCode::Conflict,"Subscription tag assignment is absent");
      if(const auto* categoryFiles=frozen.find("category_files");intent->done&&categoryFiles){
        // Definition creation is irrevocable only after Done. Until the
        // owner retires, recovery completes it before engines can admit the
        // already associated torrent or other writers can use the profile.
        const auto created=plan?plan->createdCategoryDefinitions():existing->createdCategoryDefinitions();
        finishCategoryDefinition(caller,*categoryFiles,created);
        result.categoryPrepared=true;
        if(created){
          const auto& category=*(plan?plan->fixedPreparation():existing->fixedPreparation())->category;
          result.categoryCreation.emplace(CategoryCreation{category.name,category.definitions,std::string(*created)});
        }
      }
      const auto admission=plan?plan->admission():existing->admission();
      result.automatic=automaticMode(intent->mode);
      result.start=intent->done&&!admission.paused&&admission.startup!=core::StartupState::Stopped;
      result.queued=result.start&&admission.startup==core::StartupState::Queued;
      result.forceStart=result.start&&admission.force;result.paused=intent->done&&admission.paused;
      result.associated=intent->done;result.read=intent->done;result.alreadyPresent=oldTarget&&intent->done;result.cancelled=intent->stopped&&stopped->stop_requested();
      if(intent->stopped){result.warning=plan?QStringLiteral("Torrent saved stopped; the subscription result remains unread."):QStringLiteral("The existing torrent and subscription result were left unchanged.");}
      cleanupTemporary(*intent);tempDirectory.clear();intent->tempRetired=true;persistHere();crashCheckpoint("TemporaryRetired");removeIntent(caller.directoryHandle(),ownerBytes);
    }
    intent.reset();ownerBytes.clear();result.needsReview=false;terminal=true;ready=false;return result;
  }

  Outcome completeTagPublication(storage::ProfileLease& caller,const TagPublisher& publisher){
    require(tagPublication==TagPublication::Pending&&intent&&(intent->done||intent->stopped),
        storage::ErrorCode::Conflict,"Subscription tag has no resolved owner");
    // A private source refresh holds its own controller lock. Check the target
    // before entering it, and limit its callback to the profile and sealed owner.
    if(runtimeTargetCheck){take(runtimeTargetCheck(targetIdentity()));}
    const TagWrite write=[&]()->std::expected<void,storage::Error>{try{
      (void)settle(caller,true,true);
      return {};
    }catch(const AcquisitionFailure& error){return std::unexpected(error.error);}
    catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Subscription tag allocation failed"});}};
    take(publisher?publisher(write):write());
    tagPublication=TagPublication::Refreshed;
    return settle(caller,true);
  }
};

SavedSubscriptionAcquisition::SavedSubscriptionAcquisition(std::unique_ptr<Impl> value):impl_(std::move(value)){}
SavedSubscriptionAcquisition::~SavedSubscriptionAcquisition(){if(impl_){try{(void)close();}catch(...){}}}
std::expected<std::unique_ptr<SavedSubscriptionAcquisition>,storage::Error> SavedSubscriptionAcquisition::begin(
    const storage::ProfileLease& caller,std::filesystem::path profile,std::uint64_t session,
    search::SavedSubscriptionResultSelector selected,std::filesystem::path destination,std::stop_token receiver,
    bool requireI2p,bool allowMixedDefaults,std::optional<bool> tagManagerEnabled,std::optional<bool> activeIgnoreTemporaryIPv6,Factory factory,RuntimeTargetCheck target){
  return beginImpl(caller,std::move(profile),session,std::move(selected),std::move(destination),
      receiver,std::move(factory),std::move(target),false,requireI2p,allowMixedDefaults,tagManagerEnabled,activeIgnoreTemporaryIPv6);
}
std::expected<std::unique_ptr<SavedSubscriptionAcquisition>,storage::Error> SavedSubscriptionAcquisition::beginAutomatic(
    const storage::ProfileLease& caller,std::filesystem::path profile,std::uint64_t session,
    search::SavedSubscriptionResultSelector selected,std::stop_token receiver,bool requireI2p,bool allowMixedDefaults,
    std::optional<bool> tagManagerEnabled,std::optional<bool> activeIgnoreTemporaryIPv6,Factory factory,RuntimeTargetCheck target){
  return beginImpl(caller,std::move(profile),session,std::move(selected),{},receiver,
      std::move(factory),std::move(target),true,requireI2p,allowMixedDefaults,tagManagerEnabled,activeIgnoreTemporaryIPv6);
}
std::expected<std::unique_ptr<SavedSubscriptionAcquisition>,storage::Error> SavedSubscriptionAcquisition::beginImpl(
    const storage::ProfileLease& caller,std::filesystem::path profile,std::uint64_t session,
    search::SavedSubscriptionResultSelector selected,std::filesystem::path destination,std::stop_token receiver,
    Factory factory,RuntimeTargetCheck runtimeTargetCheck,bool automatic,bool requireI2p,bool allowMixedDefaults,
    std::optional<bool> tagManagerEnabled,std::optional<bool> activeIgnoreTemporaryIPv6){try{
  require(bool(runtimeTargetCheck),storage::ErrorCode::Unsupported,"Actual Host target admission is required");
  require(session!=0&&!receiver.stop_requested(),storage::ErrorCode::Cancelled,"Acquisition was cancelled");profileCurrent(caller,profile);take(storage::requireNoPendingSubscriptionAcquisition(caller));
  std::error_code error;if(!automatic){require(destination.is_absolute()&&std::filesystem::canonical(destination,error)==destination&&!error,storage::ErrorCode::UnsafePath,"Choose an existing canonical save directory");auto ownedDestination=checkedDirectory(destination);(void)ownedDestination;}
  auto source=automatic?search::SavedSubscriptionResultSnapshot::readAutomatic(caller,profile,session,selected):search::SavedSubscriptionResultSnapshot::read(caller,profile,session,selected);require(bool(source),storage::ErrorCode::Unsupported,"Saved subscription result is not supported for acquisition");
  require(!requireI2p||source->description().i2pProxy.has_value(),storage::ErrorCode::Unsupported,
      "This subscription session requires an I2P result route");
  auto value=std::make_unique<Impl>();value->lease=take(caller.retain());value->profile=std::move(profile);value->destination=std::move(destination);value->session=session;value->selected=std::move(selected);value->runtimeTargetCheck=std::move(runtimeTargetCheck);value->source.emplace(std::move(*source));value->automatic=automatic;value->result.automatic=automatic;
  const auto token=value->stopped->get_token();
  if(factory){
    value->fetch=factory(caller,value->profile,session,value->selected,token);
  }else{
    const auto open=automatic?search::SubscriptionMetainfoFetch::openAutomaticOneShot
        :search::SubscriptionMetainfoFetch::openOneShot;
    auto fetch=open(caller,value->profile,session,value->selected.subscription,value->selected.resultKey,
        token,allowMixedDefaults,activeIgnoreTemporaryIPv6);
    require(bool(fetch),storage::ErrorCode::Unsupported,"Metainfo fetch could not be opened");
    value->fetch=std::move(*fetch);
  }
  value->tagManagerEnabled=tagManagerEnabled;
  require(bool(value->fetch),storage::ErrorCode::Conflict,"Metainfo factory returned no actual owner");const auto observation=value->fetch->observation();
  const auto matches=automatic?&search::SubscriptionMetainfoFetch::matchesAutomaticSubscriptionResultSource
      :&search::SubscriptionMetainfoFetch::matchesSubscriptionResultSource;
  require(((*value->fetch).*matches)(caller,value->profile,session,value->selected.subscription,
          value->selected.resultKey,token,allowMixedDefaults)
      &&observation.phase==search::RssFetchPhase::BeforeDNS&&!observation.gets&&!observation.resolverSubmissions
      &&!observation.failure&&value->source->current(caller,session).has_value(),
      storage::ErrorCode::Conflict,"Metainfo owner does not match this saved result and receiver");
  std::weak_ptr<std::stop_source> weak=value->stopped;value->receiver.emplace(receiver,[weak]{if(auto live=weak.lock()){live->request_stop();}});
  return std::unique_ptr<SavedSubscriptionAcquisition>(new SavedSubscriptionAcquisition(std::move(value)));
}catch(const AcquisitionFailure& error){return std::unexpected(error.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Acquisition allocation failed"});}}
std::expected<std::optional<SavedSubscriptionAcquisition::Outcome>,storage::Error> SavedSubscriptionAcquisition::poll(storage::ProfileLease& caller,std::uint64_t session){try{
  impl_->guard(caller,session);if(impl_->terminal){return std::optional{impl_->result};}if(impl_->ready){return std::optional<Outcome>{};}
  if(impl_->stopped->stop_requested()){impl_->closeFetch();impl_->cleanupTemp();impl_->result.cancelled=true;impl_->terminal=true;return std::optional{impl_->result};}
  require(impl_->source&&impl_->source->current(caller,session).has_value(),storage::ErrorCode::Conflict,"Saved result changed while acquiring metainfo");
  auto response=impl_->fetch->poll(caller,session);if(!response){impl_->closeFetch();return std::unexpected(storage::Error{response.error()==search::RssFetchError::Cancelled?storage::ErrorCode::Cancelled:storage::ErrorCode::Io,"Metainfo fetch failed"});}if(!*response){return std::optional<Outcome>{};}
  const auto observation=impl_->fetch->observation();require(observation.joined&&(*response)->session==session&&(*response)->nonce==observation.nonce,storage::ErrorCode::Conflict,"Metainfo completion identity changed");impl_->closeFetch();
  require(!impl_->stopped->stop_requested()&&impl_->source->current(caller,session).has_value(),storage::ErrorCode::Cancelled,"Acquisition cancelled before metadata inspection");
  QTemporaryDir temporary(QString::fromUtf8(platform::pathToUtf8(tempBase() / "biglybtc-sub-acq-XXXXXX")));
  require(temporary.isValid(), storage::ErrorCode::Io, "Private acquisition directory could not be created");
  std::error_code error;
  const auto path = std::filesystem::canonical(platform::pathFromUtf8(temporary.path().toStdString()), error);
  require(!error, storage::ErrorCode::UnsafePath, "Private acquisition directory cannot be resolved");
  auto directory = checkedDirectory(path);
  const auto identity = take(state::stateStamp(directory.get()));
  const auto& bytes = (*response)->bytes;
  std::string metainfo(bytes.constData(), static_cast<std::size_t>(bytes.size()));
  impl_->tempDirectory = platform::pathToUtf8(path);
  impl_->tempScope = scope(identity);
  impl_->tempHash = digest(metainfo);
  temporary.setAutoRemove(false);
  writeNew(directory.get(), "metadata.torrent", metainfo);
  synchronize(directory.get());
  auto context = take(storage::readOriginalFilenameContext(caller));
  auto metadata = take(storage::inspectTorrentIntake(path / "metadata.torrent", impl_->stopped->get_token(),
      context.conversions, context.decoderShowAll));
  if(const auto& expected=impl_->source->description().result.expectedV1Hash){
    const auto& identity=metadata.identity();
    require(identity.full.v1&&*identity.full.v1==*expected,
        storage::ErrorCode::Conflict,"Fetched metainfo does not match the saved result hash");
  }
  take(impl_->runtimeTargetCheck(metadata.identity()));
  auto frozen=impl_->source->freezeAcquisitionSource(caller,session,impl_->tagManagerEnabled);
  if(!frozen&&frozen.error()==search::SavedRssSourceError::Unsupported){
    throw AcquisitionFailure{{storage::ErrorCode::Unsupported,"This subscription tag type is unsupported"}};
  }
  require(bool(frozen),storage::ErrorCode::Conflict,"Source changed before fixed preparation");impl_->preparedSource=std::move(*frozen);auto before=document(impl_->preparedSource);
  auto [fixed,tag]=frozenPreparation(before.root(),impl_->selected,metadata.hash(),
      impl_->automatic?search::SubscriptionIndexPurpose::AutomaticAcquisition:search::SubscriptionIndexPurpose::Manual,
      impl_->source->description().result.rawScrapeCounts,true);
  const bool privateNetwork=fixed.network==search::detail::SubscriptionDownloadNetwork::I2p;
  require(privateNetwork==impl_->source->description().i2pProxy.has_value(),storage::ErrorCode::Conflict,
      "Subscription torrent network differs from the held metadata route");
  impl_->newAssociation=fixed.newAssociation;
  const auto prepareFresh=[&](const storage::FixedSubscriptionDownloadPreparation& preparation){
    if(impl_->automatic){
      return storage::PreparedStoppedSubscriptionIntake::prepareAutomatic(
          caller,metadata,preparation,impl_->stopped->get_token());
    }
    return storage::PreparedStoppedSubscriptionIntake::prepare(caller,metadata,impl_->destination,
        impl_->source->description().result.initialScrapeCache,impl_->stopped->get_token(),preparation);
  };
  auto fresh=prepareFresh(fixed);
  const bool replaceSavedMember=fresh&&tag&&tag->alreadyMember;
  if(replaceSavedMember){
    // A fresh plan proves the saved hash has no live download. Java only
    // resolves tag entries for existing downloads, so this is a new assignment.
    auto replacement=frozenPreparation(before.root(),impl_->selected,metadata.hash(),
        impl_->automatic?search::SubscriptionIndexPurpose::AutomaticAcquisition:search::SubscriptionIndexPurpose::Manual,
        impl_->source->description().result.rawScrapeCounts,true,true);
    if(replacement.download.tagActions!=fixed.tagActions){
      fresh=prepareFresh(replacement.download);
      if(!fresh){throw AcquisitionFailure{fresh.error()};}
    }
  }
  if(tag&&(!tag->alreadyMember||replaceSavedMember)){
    // Verify the typed edit before stopped intake or history publication.
    take(storage::ManualTagStore::planSubscriptionMembership(
        tag->before,{tag->id,metadata.hash(),1},
        replaceSavedMember?Impl::TagMembershipEdit::ReplaceStale:Impl::TagMembershipEdit::Assign));
    impl_->tagPublication=Impl::TagPublication::Required;
  }
  if(fresh){
    impl_->plan.emplace(std::move(*fresh));
  }else{
    auto target=impl_->automatic
        ?storage::ExistingStoppedSubscriptionTarget::captureAutomatic(caller,metadata,session,impl_->stopped->get_token(),fixed.network)
        :storage::ExistingStoppedSubscriptionTarget::capture(caller,metadata,impl_->destination,session,impl_->stopped->get_token(),fixed.network);
    if(!target){if(target.error().code==storage::ErrorCode::Missing){throw AcquisitionFailure{fresh.error()};}throw AcquisitionFailure{target.error()};}
    if(impl_->automatic){take(target->prepareAutomatic(std::move(fixed)));}else{take(target->prepare(std::move(fixed)));}
    impl_->existing.emplace(std::move(*target));
  }
  if(impl_->automatic){impl_->destination=impl_->plan?platform::pathFromUtf8(impl_->plan->automaticGeometry()->destinationDirectory):impl_->existing->images().destination;const auto* storagePolicy=impl_->plan?impl_->plan->automaticPolicy():impl_->existing->automaticPolicy();require(storagePolicy&&impl_->source->automaticPolicy()&&*storagePolicy==*impl_->source->automaticPolicy(),storage::ErrorCode::Conflict,"Automatic policy changed before private plan");}
  impl_->metadata.emplace(std::move(metadata));impl_->hash=impl_->target();
  require(impl_->source->current(caller,session).has_value()&&!impl_->stopped->stop_requested(),storage::ErrorCode::Cancelled,"Acquisition cancelled before intake preparation");impl_->ready=true;return std::optional<Outcome>{};
}catch(const AcquisitionFailure& error){impl_->closeFetch();impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(error.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Acquisition allocation failed"});}}
bool SavedSubscriptionAcquisition::readyForIntake()const noexcept{return impl_&&!impl_->closed&&impl_->ready&&!impl_->terminal;}
bool SavedSubscriptionAcquisition::requiresTagPublication()const noexcept{return impl_->tagPublication==Impl::TagPublication::Required;}
bool SavedSubscriptionAcquisition::tagPublicationPending()const noexcept{return impl_->tagPublication==Impl::TagPublication::Pending;}
const SavedSubscriptionAcquisition::Outcome& SavedSubscriptionAcquisition::outcome()const noexcept{return impl_->result;}
const core::TorrentHash& SavedSubscriptionAcquisition::intakeHash()const noexcept{return *impl_->hash;}
const storage::OriginalTorrentIdentity& SavedSubscriptionAcquisition::intakeIdentity()const noexcept{return impl_->targetIdentity();}
std::expected<void,storage::Error> SavedSubscriptionAcquisition::verifySourceBeforeIntake(
    const storage::ProfileLease& caller,std::uint64_t session)const{try{
  impl_->guard(caller,session);
  require(impl_->source.has_value(),storage::ErrorCode::Conflict,"Acquisition source is absent");
  auto source=impl_->source->freezeAcquisitionSource(caller,session,impl_->tagManagerEnabled);
  require(source&&*source==impl_->preparedSource,storage::ErrorCode::Conflict,"Acquisition source changed before intake");
  return {};
}catch(const AcquisitionFailure& error){return std::unexpected(error.error);}
catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Acquisition source observation failed"});}}
std::expected<void,storage::Error> SavedSubscriptionAcquisition::saveIntake(storage::ProfileLease& caller,std::uint64_t session,storage::IntakeHistoryOutcome* history,bool withOwnerBarrier){try{
  impl_->guard(caller,session);require(impl_->ready&&(impl_->plan||impl_->existing)&&impl_->source&&impl_->metadata&&!impl_->intent,storage::ErrorCode::Conflict,"Acquisition is not ready for stopped intake");require(!impl_->stopped->stop_requested(),storage::ErrorCode::Cancelled,"Acquisition cancelled before intake");
  take(impl_->runtimeTargetCheck(impl_->targetIdentity()));
  if(!withOwnerBarrier){take(verifySourceBeforeIntake(caller,session));}
  const QScopedValueRollback boundary(impl_->withinOwnerBarrier,withOwnerBarrier);
  Intent intent;intent.source=impl_->preparedSource;intent.selection=selectedBytes(impl_->selected);intent.mode=impl_->automatic?(impl_->plan?IntentMode::AutomaticFresh:IntentMode::AutomaticExisting):(impl_->plan?IntentMode::Fresh:IntentMode::Existing);intent.plan=impl_->plan?impl_->plan->frozenJournal():impl_->existing->frozenRecipe();intent.destination=platform::pathToUtf8(impl_->destination);intent.ownerSession=std::to_string(session);const auto key=impl_->target().bytes();intent.targetHash.assign(reinterpret_cast<const char*>(key.data()),key.size());intent.filenameConversions=impl_->metadata->filenameConversions();intent.decoderShowAll=impl_->metadata->decoderShowAll();intent.newAssociation=impl_->newAssociation;intent.stateBaseSha256=digest(impl_->plan?impl_->plan->images().afterState:impl_->existing->images().state);intent.nonce=std::to_string(QRandomGenerator::system()->generate64());intent.tempDirectory=impl_->tempDirectory;intent.tempScope=impl_->tempScope;intent.tempHash=impl_->tempHash;impl_->intent=std::move(intent);
  {auto frozen=document(impl_->intent->source);impl_->validateValues(frozen.root());}
  // The owner marker is published only here, inside Host::publishTarget.
  if(impl_->existing){
    auto frozen=document(impl_->intent->source);auto child=sourceDirectory(caller,frozen.root());auto access=take(caller.sourceAccess(true));require(impl_->validSourceBoundary(access)&&staticBindings(caller.directoryHandle(),child.get(),frozen.root()),storage::ErrorCode::Conflict,"Source changed at existing target publication");take(impl_->runtimeTargetCheck(impl_->targetIdentity()));take(impl_->existing->current(caller,session));require(contents(readFile(caller.directoryHandle(),"subscriptions.config"))==optionalField(frozen.root(),"configuration")&&contents(readFile(child.get(),resultsName(impl_->selected)))==optionalField(frozen.root(),"results"),storage::ErrorCode::Conflict,"Existing result changed before effects");publishIntent(caller.directoryHandle(),{},*impl_->intent);impl_->ownerBytes=encodeIntent(*impl_->intent);impl_->result.needsReview=true;take(impl_->existing->publishPreparedState(caller,session,impl_->ownerBytes));crashCheckpoint("ExistingCachePublished");return {};
  }
  std::expected<core::TorrentHash,storage::Error> committed=std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Stopped intake has not committed"});
  {auto frozen=document(impl_->intent->source);auto child=sourceDirectory(caller,frozen.root());auto access=take(caller.sourceAccess(true));require(impl_->validSourceBoundary(access)&&staticBindings(caller.directoryHandle(),child.get(),frozen.root()),storage::ErrorCode::Conflict,"Source changed at stopped intake publication");require(contents(readFile(caller.directoryHandle(),"subscriptions.config"))==optionalField(frozen.root(),"configuration")&&contents(readFile(child.get(),resultsName(impl_->selected)))==optionalField(frozen.root(),"results"),storage::ErrorCode::Conflict,"Acquisition result changed before intake");take(impl_->runtimeTargetCheck(impl_->targetIdentity()));publishIntent(caller.directoryHandle(),{},*impl_->intent);impl_->ownerBytes=encodeIntent(*impl_->intent);impl_->result.needsReview=true;
    // No observer/network/parser/UI runs under this gate. The private raw-FD
    // publisher consumes exactly the storage-built plan frozen above.
    crashCheckpoint("BeforeIntake");
#if defined(BIGLYBTC_RSS_FETCH_TEST_FIXTURE)
    if(const char* fault=std::getenv("BIGLYBTC_SUBSCRIPTION_ACQUISITION_CRASH_AT");fault&&(std::string_view(fault)=="JournalSynced"||std::string_view(fault)=="StatePublished"||std::string_view(fault)=="ArchivePublished"||std::string_view(fault)=="InventoryPublished")){committed=impl_->plan->commit(caller,impl_->ownerBytes,impl_->stopped->get_token(),crashIntakeStage,nullptr);}else
#endif
    {committed=impl_->plan->commit(caller,impl_->ownerBytes,impl_->stopped->get_token(),nullptr,history);}
  }
  if(!committed){
    const auto state=take(impl_->plan->inspect(caller,impl_->ownerBytes));if(state==storage::PreparedStoppedSubscriptionIntake::State::Committed){impl_->result.imported=true;impl_->result.hash=impl_->plan->images().hash;}
    if(state==storage::PreparedStoppedSubscriptionIntake::State::Before){cleanupTemporary(*impl_->intent);impl_->tempDirectory.clear();auto access=take(caller.sourceAccess(true));require(impl_->validSourceBoundary(access),storage::ErrorCode::Conflict,"Nested acquisition abort");removeIntent(caller.directoryHandle(),impl_->ownerBytes);impl_->intent.reset();impl_->ownerBytes.clear();impl_->result.needsReview=false;}
    return std::unexpected(committed.error());
  }
  require(take(impl_->plan->inspect(caller,impl_->ownerBytes))==storage::PreparedStoppedSubscriptionIntake::State::Committed,storage::ErrorCode::Conflict,"Stopped intake postimages are incomplete");impl_->result.imported=true;impl_->result.hash=*committed;impl_->hash=*committed;return {};
}catch(const AcquisitionFailure& error){impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(error.error);}catch(const std::bad_alloc&){impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(storage::Error{storage::ErrorCode::Io,"Acquisition intent allocation failed"});}}
std::expected<SavedSubscriptionAcquisition::Outcome,storage::Error> SavedSubscriptionAcquisition::finishSubscription(
    storage::ProfileLease& caller,std::uint64_t session,bool withOwnerBarrier){try{
  impl_->guard(caller,session);
  take(impl_->runtimeTargetCheck(impl_->targetIdentity()));
  require(impl_->intent.has_value(),storage::ErrorCode::Conflict,"Acquisition intake has no owned intent");
  const QScopedValueRollback boundary(impl_->withinOwnerBarrier,withOwnerBarrier);
  // Publication under the barrier rechecks the frozen source through raw file witnesses
  // while both the provider and the profile source gate are held.
  const bool current=withOwnerBarrier||(impl_->source&&impl_->source->current(caller,session).has_value());
  return impl_->settle(caller,current);
}catch(const AcquisitionFailure& error){impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(error.error);}
catch(const std::bad_alloc&){impl_->result.needsReview=true;return std::unexpected(storage::Error{storage::ErrorCode::Io,"Acquisition completion allocation failed"});}}
std::expected<SavedSubscriptionAcquisition::Outcome,storage::Error> SavedSubscriptionAcquisition::finishTagPublication(
    storage::ProfileLease& caller,std::uint64_t session,const TagPublisher& publisher){try{
  impl_->guard(caller,session);
  require(bool(publisher),storage::ErrorCode::Conflict,"Subscription tag requires the live profile publisher");
  return impl_->completeTagPublication(caller,publisher);
}catch(const AcquisitionFailure& error){impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(error.error);}
catch(const std::bad_alloc&){impl_->result.needsReview=true;return std::unexpected(storage::Error{storage::ErrorCode::Io,"Subscription tag completion allocation failed"});}}
std::expected<void,storage::Error> SavedSubscriptionAcquisition::abort(storage::ProfileLease& caller,std::uint64_t session){try{
  impl_->guard(caller,session);cancel();impl_->closeFetch();
  if(impl_->terminal){return {};}
  if(!impl_->intent){impl_->cleanupTemp();impl_->result.cancelled=true;impl_->ready=false;impl_->terminal=true;return {};}
  if(impl_->plan){const bool committed=impl_->plan->inspectAssociationState(caller,impl_->ownerBytes).has_value();const auto phase=committed?storage::PreparedStoppedSubscriptionIntake::State::Committed:take(impl_->plan->inspect(caller,impl_->ownerBytes));
    if(phase==storage::PreparedStoppedSubscriptionIntake::State::Before){cleanupTemporary(*impl_->intent);auto access=take(caller.sourceAccess(true));removeIntent(caller.directoryHandle(),impl_->ownerBytes);impl_->intent.reset();impl_->ownerBytes.clear();impl_->result.cancelled=true;impl_->result.needsReview=false;impl_->terminal=true;impl_->ready=false;return {};}
    if(phase==storage::PreparedStoppedSubscriptionIntake::State::Pending){take(impl_->plan->commit(caller,impl_->ownerBytes));}
  }
  (void)impl_->settle(caller,false);return {};
}catch(const AcquisitionFailure& error){impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(error.error);}catch(...){impl_->result.needsReview=!impl_->ownerBytes.empty();return std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Cancelled acquisition requires owned recovery"});}}
void SavedSubscriptionAcquisition::cancel()noexcept{if(impl_){impl_->stopped->request_stop();}}
std::expected<void,storage::Error> SavedSubscriptionAcquisition::close(){
  if(!impl_||impl_->closed){return {};}
  if(impl_->worker!=std::this_thread::get_id()){return std::unexpected(storage::Error{storage::ErrorCode::Conflict,"Acquisition close requires its creator worker"});}
  cancel();impl_->closeFetch();std::optional<storage::Error> failure;
  try{if(impl_->ownerBytes.empty()){impl_->cleanupTemp();}else{failure=storage::Error{storage::ErrorCode::Conflict,"Owned acquisition remains pending review or recovery"};}}
  catch(const AcquisitionFailure& error){failure=error.error;}
  catch(const std::bad_alloc&){failure=storage::Error{storage::ErrorCode::Io,"Acquisition close allocation failed"};}
  // Closing always releases retained source/OFD aliases, even while this closed
  // wrapper remains alive. Unknown owned temporary data and intents are kept.
  impl_->source.reset();impl_->plan.reset();impl_->existing.reset();impl_->metadata.reset();impl_->receiver.reset();impl_->lease.reset();impl_->runtimeTargetCheck={};impl_->closed=true;impl_->result.needsReview=!impl_->ownerBytes.empty();
  if(failure){return std::unexpected(std::move(*failure));}return {};
}
std::expected<std::optional<SavedSubscriptionAcquisition::Outcome>,storage::Error> SavedSubscriptionAcquisition::recoverBeforeHost(storage::ProfileLease& caller,const std::filesystem::path& profile){return recoverImpl(caller,profile,{},{});}
std::expected<std::optional<SavedSubscriptionAcquisition::Outcome>,storage::Error> SavedSubscriptionAcquisition::recover(
    storage::ProfileLease& caller,const std::filesystem::path& profile,RuntimeTargetCheck runtimeTargetCheck,const TagPublisher& publisher){
  if(!runtimeTargetCheck||!publisher){return std::unexpected(storage::Error{storage::ErrorCode::Unsupported,"Actual Host target admission and tag publication are required for recovery"});}
  return recoverImpl(caller,profile,std::move(runtimeTargetCheck),publisher);
}
std::expected<std::optional<SavedSubscriptionAcquisition::Outcome>,storage::Error> SavedSubscriptionAcquisition::recoverImpl(
    storage::ProfileLease& caller,const std::filesystem::path& profile,RuntimeTargetCheck runtimeTargetCheck,const TagPublisher& publisher){try{
  profileCurrent(caller,profile);auto primary=readFile(caller.directoryHandle(),std::string(OwnerName)),saving=readFile(caller.directoryHandle(),std::string(OwnerName)+".saving"),backup=readFile(caller.directoryHandle(),std::string(OwnerName)+".bak");require(!backup.present,storage::ErrorCode::Conflict,"Unknown acquisition backup requires review");if(!primary.present&&!saving.present){return std::optional<Outcome>{};}
  std::optional<Intent> previous;if(primary.present){previous=parseIntent(primary.bytes);}auto intent=saving.present?parseIntent(saving.bytes):*previous;if(previous&&saving.present){require(extends(*previous,intent),storage::ErrorCode::Conflict,"Acquisition saving is not a monotone owned state");}
  auto value=std::make_unique<Impl>();value->profile=profile;value->runtimeTargetCheck=runtimeTargetCheck;value->selected=selectedFrom(intent.selection);value->intent=std::move(intent);value->ownerBytes=encodeIntent(*value->intent);
  value->automatic=automaticMode(value->intent->mode);value->result.automatic=value->automatic;
  const auto checkTarget=[&](const storage::OriginalTorrentIdentity& identity){
    if(runtimeTargetCheck){take(runtimeTargetCheck(identity));return;}
    require(!take(engine::hasSavedPendingMagnetIdentity(caller,identity)),storage::ErrorCode::Conflict,
        "The subscription recovery target has a saved pending magnet");
  };
  if(existingMode(value->intent->mode)){
    value->session=attemptSession(*value->intent);const auto hash=intentTarget(*value->intent);
    const auto archive=profile/"torrents"/(hash.hex()+".torrent");auto metadata=take(storage::inspectTorrentIntake(archive,{},value->intent->filenameConversions,value->intent->decoderShowAll));
    checkTarget(metadata.identity());
    value->existing.emplace(take(storage::ExistingStoppedSubscriptionTarget::restore(caller,metadata,platform::pathFromUtf8(value->intent->destination),value->session,value->intent->plan,value->ownerBytes)));value->metadata.emplace(std::move(metadata));
  }else{value->plan.emplace(take(storage::PreparedStoppedSubscriptionIntake::restore(caller,value->intent->plan)));checkTarget(value->targetIdentity());}
  auto frozen=document(value->intent->source);value->validateValues(frozen.root());auto child=sourceDirectory(caller,frozen.root());(void)child;
  if (saving.present) {
    auto access = take(caller.sourceAccess(true));
    require(access.observationsAllowed() && named(caller.directoryHandle(), primary),
        storage::ErrorCode::Conflict, "Acquisition owner changed during recovery");
    const auto previous = primary.present ? &*primary.witness.stamp : nullptr;
#ifdef _WIN32
    primary.witness.releaseWitness();
#endif
    publishOwned(caller.directoryHandle(), saving, std::string(OwnerName), previous);
    synchronize(caller.directoryHandle());
  }
#ifdef _WIN32
  primary.witness.releaseWitness();
  saving.witness.releaseWitness();
#endif
  value->ownerBytes=encodeIntent(*value->intent);
  if(value->plan){
    const bool callbackComplete=value->intent->mode!=IntentMode::LegacyFresh&&value->plan->inspectAssociationState(caller,value->ownerBytes).has_value();
    const auto state=callbackComplete?storage::PreparedStoppedSubscriptionIntake::State::Committed:take(value->plan->inspect(caller,value->ownerBytes));
    if(state==storage::PreparedStoppedSubscriptionIntake::State::Before){require(!value->intent->done&&(value->intent->mode!=IntentMode::LegacyFresh||!value->intent->values),storage::ErrorCode::Conflict,"Unimported acquisition has committed subscription values");cleanupTemporary(*value->intent);auto access=take(caller.sourceAccess(true));require(access.observationsAllowed(),storage::ErrorCode::Conflict,"Nested acquisition abort");removeIntent(caller.directoryHandle(),value->ownerBytes);Outcome outcome;outcome.cancelled=true;return std::optional{outcome};}
    if(state==storage::PreparedStoppedSubscriptionIntake::State::Pending){take(value->plan->commit(caller,value->ownerBytes));}
  }
  // No receiver, source policy grant, or history receipt is reconstructed.
  // Exact frozen source/preimages decide only this already-owned attempt.
  auto outcome=value->settle(caller,true);
  if(value->tagPublication==Impl::TagPublication::Pending){outcome=value->completeTagPublication(caller,publisher);}
  return std::optional{std::move(outcome)};
}catch(const AcquisitionFailure& error){return std::unexpected(error.error);}catch(const std::bad_alloc&){return std::unexpected(storage::Error{storage::ErrorCode::Io,"Acquisition recovery allocation failed"});}}
} // namespace biglybtc::app
