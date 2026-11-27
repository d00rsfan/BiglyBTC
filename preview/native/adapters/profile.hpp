#pragma once

#include "biglybtc/bencode.hpp"
#include "encoded_document.hpp"
#include "profile_lock.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <memory>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <stop_token>
#include <limits>
#include <utility>
#include <stdexcept>
#include <string>
#include <string_view>

namespace biglybtc::storage {

enum class ErrorCode { Busy, UnsafePath, Io, InvalidFormat, Conflict, Missing, Unsupported, Cancelled };
struct Error {
  ErrorCode code;
  std::string message;
};

// One cooperative source lineage, minted only by an actual native lock acquisition.
// No filesystem access occurs while reading its revision. Hostile external
// pathname replacement still requires the existing held-FD/CAS checks.
struct ParsedConfigCache;
struct RuntimeTagPriorityUpdates;
struct LibrarySubjectIndex;
struct LibrarySubjectIndexStatistics {std::uint64_t validations=0,hits=0;std::size_t subjects=0;};
struct ConfigReadCacheStatistics {
  std::uint64_t loads=0,hits=0,parses=0,evictions=0;
  std::size_t entries=0,retainedBytes=0;
};
struct ProfileSourceState final {
  std::recursive_mutex mutex;
  std::mutex priorityMutex;std::condition_variable_any priorityChanged;std::atomic<unsigned> controls{0};
  unsigned depth=0; // Protected by mutex; nested accesses are same-thread only.
  std::atomic<std::uint64_t> revision{1};
  std::shared_ptr<ParsedConfigCache> parsedConfigs;
  std::shared_ptr<LibrarySubjectIndex> librarySubjects;
  std::shared_ptr<const RuntimeTagPriorityUpdates> tagPriority;
};
// A user control takes precedence over the next background DHT permission
// scan. Existing permits still complete and release on their owning thread.
class ProfileControlPriority final {
 std::shared_ptr<ProfileSourceState> state_;
 friend class ProfileLease;
 explicit ProfileControlPriority(std::shared_ptr<ProfileSourceState> state):state_(std::move(state)){std::lock_guard lock(state_->priorityMutex);++state_->controls;}
 void release(){if(state_){{std::lock_guard lock(state_->priorityMutex);--state_->controls;}state_->priorityChanged.notify_all();state_.reset();}}
public:
 ProfileControlPriority(ProfileControlPriority&& other)noexcept:state_(std::move(other.state_)){}
 ProfileControlPriority& operator=(ProfileControlPriority&& other)noexcept{if(this!=&other){release();state_=std::move(other.state_);}return *this;}
 ~ProfileControlPriority(){release();}ProfileControlPriority(const ProfileControlPriority&)=delete;
};
class ProfileSourceAccess final {
public:
  ProfileSourceAccess(ProfileSourceAccess&& other)noexcept
      :state_(std::move(other.state_)),lock_(std::move(other.lock_)),writing_(other.writing_){}
  ProfileSourceAccess& operator=(ProfileSourceAccess&& other)noexcept{
    if(this!=&other){if(lock_.owns_lock()){--state_->depth;}lock_=std::move(other.lock_);state_=std::move(other.state_);writing_=other.writing_;}return *this;
  }
  ~ProfileSourceAccess(){if(lock_.owns_lock()){--state_->depth;}}
  ProfileSourceAccess(const ProfileSourceAccess&)=delete;
  std::uint64_t revision()const noexcept{return state_->revision.load();}
  bool observationsAllowed()const noexcept{return lock_.owns_lock()&&state_->depth==1;}
  // Existing diagnostic/fault observers are reentrant user code. Never invoke
  // them under this gate; reacquisition starts a new cooperative write epoch.
  template<class F> void outside(F&& callback){
    if(!observationsAllowed()){throw std::logic_error("Nested source access cannot invoke observers");}
    --state_->depth;lock_.unlock();
    const auto reacquire=[&]{lock_.lock();++state_->depth;if(writing_){advance();}};
    try{std::forward<F>(callback)();}catch(...){reacquire();throw;}
    reacquire();
    if(!observationsAllowed()){throw std::logic_error("Observer retained another source access");}
  }
private:
  friend class ProfileLease;
  ProfileSourceAccess(std::shared_ptr<ProfileSourceState> state,std::unique_lock<std::recursive_mutex> lock,bool writing)
      :state_(std::move(state)),lock_(std::move(lock)),writing_(writing){++state_->depth;if(writing_){advance();}}
  void advance()noexcept{auto value=state_->revision.load();if(value!=std::numeric_limits<std::uint64_t>::max()){state_->revision.store(value+1);}}
  std::shared_ptr<ProfileSourceState> state_;
  std::unique_lock<std::recursive_mutex> lock_;
  bool writing_;
};
class ProfileLease final {
public:
  static std::expected<ProfileLease, Error> acquire(const std::filesystem::path& profile);
  ProfileLease(const ProfileLease&) = delete;
  ProfileLease& operator=(const ProfileLease&) = delete;
  ProfileLease(ProfileLease&& other) noexcept;
  ProfileLease& operator=(ProfileLease&& other) noexcept;
  ~ProfileLease();
  // Retain this actual OS profile lock, without reacquiring
  // the profile or borrowing the caller's object lifetime. Closing either token
  // leaves Java/native exclusion in place until the last alias is destroyed.
  std::expected<std::shared_ptr<const ProfileLease>, Error> retain() const;
  // Provenance of aliases of the SAME successfully acquired OS lock. This
  // does not replace the caller's current profile/path/network validation.
  bool sharesOwnership(const ProfileLease& other) const noexcept {
    return valid() && other.valid() && ownership_ && ownership_ == other.ownership_;
  }
  bool authorizesObservation(const ProfileSourceAccess& access) const noexcept {
    return valid() && ownership_ && ownership_ == access.state_ && access.observationsAllowed();
  }
  bool authorizesMutation(const ProfileSourceAccess& access) const noexcept {
    return authorizesObservation(access) && access.writing_;
  }
  // Lock order: source gate, then an adapter's own writer mutex. Network code
  // consumes an I/O-worker-held permit and must never acquire this gate.
  std::expected<ProfileSourceAccess,Error> sourceAccess(bool writing=false,std::stop_token stop={},bool background=false)const {
    if(!valid()){return std::unexpected(Error{ErrorCode::UnsafePath,"Held profile lease required"});}
    if(!ownership_){return std::unexpected(Error{ErrorCode::Conflict,"Profile source ownership is released"});}
    std::unique_lock<std::recursive_mutex> lock(ownership_->mutex,std::defer_lock);
    if(background){for(;;){
      {std::unique_lock waiting(ownership_->priorityMutex);if(!ownership_->priorityChanged.wait(waiting,stop,[&]{return ownership_->controls.load()==0;})){return std::unexpected(Error{ErrorCode::Cancelled,"Background profile access cancelled"});}}
      lock.lock();if(!ownership_->controls.load()){break;}lock.unlock();
    }}else{lock.lock();}
    auto result=ProfileSourceAccess(ownership_,std::move(lock),writing);
    if(result.revision()==std::numeric_limits<std::uint64_t>::max()){return std::unexpected(Error{ErrorCode::Conflict,"Profile source revision exhausted"});}
    return result;
  }
  std::expected<ProfileControlPriority,Error> prioritizeControls()const{if(!valid()||!ownership_){return std::unexpected(Error{ErrorCode::Conflict,"Held profile lease required for control priority"});}return ProfileControlPriority(ownership_);}
  std::uint64_t sourceRevision()const noexcept{return ownership_?ownership_->revision.load():0;}
  ConfigReadCacheStatistics configReadCacheStatistics() const;
  // Decode only: callers retain fresh readFile/identity/CAS obligations. No
  // pathname or publication authority comes from an immutable cached tree.
  std::expected<EncodedDocument,CodecError> decodeMetadataSnapshot(
      std::string_view key,std::string input,core::Limits limits) const;
  // Validation of an immutable, freshly loaded inventory tree only. Callers
  // still load/check the actual file and retain every source/CAS obligation.
  std::expected<void,Error> validateLibrarySubject(const core::Document&,std::string_view hashHex)const;
  LibrarySubjectIndexStatistics librarySubjectIndexStatistics()const;
  auto directoryHandle() const noexcept { return lock_.directoryHandle(); }
  bool valid() const { return lock_.valid(); }
private:
  friend class ConfigFile;
  friend class ManualTagStore;
  friend class SavedTagQueueReader;
  ProfileLease(platform::ProfileLock lock, std::shared_ptr<ProfileSourceState> ownership)
      : lock_(std::move(lock)), ownership_(std::move(ownership)) {}
  platform::ProfileLock lock_;
  std::shared_ptr<ProfileSourceState> ownership_;
};

// Read-only fixed-marker refusal for cooperating mutation entrypoints. Call
// again inside the actual mutation boundary; success grants no mutation rights.
std::expected<void, Error> requireNoPendingSubscriptionAcquisition(const ProfileLease&);

enum class RecoverySource { Primary, Backup, Saving };
enum class SaveStage { TemporarySynced, BackupRenamed, PrimaryRenamed };

constexpr core::Limits compatibleConfigLimits() {
  return {.inputBytes = 192 * 1024 * 1024, .stringBytes = 192 * 1024 * 1024,
      .nodes = 2000000, .depth = 128};
}

class ConfigFile final {
public:
  static std::expected<ConfigFile, Error> load(const ProfileLease& lease,
      std::string filename, core::Limits limits = compatibleConfigLimits());
  // Generic downloads.config writes refuse any pending subscription-acquisition
  // marker/candidate. The acquisition owner publishes its frozen plan privately.
  // First publication only: all three fixed candidate pathnames must be absent.
  // Existing regular/symlink/directory/other entries are Conflict, never followed,
  // opened, repaired or removed. Validate/allocate the full returned Primary
  // snapshot before creating .saving, then exclusively write/fsync owned data.
  // Observer order is TemporarySynced, PrimaryRenamed (no BackupRenamed).
  // Hold the actual created fd and compare its identity/metadata with .saving
  // before the no-replace rename; a new primary can never be overwritten.
  // New mode is0600, no backup is invented; returned object supports normal save.
  // No cancellation inside this synchronous transaction. Errors may retain an
  // owned .saving or report an already published Primary after sync failure.
  // Path checks/rename are not a transaction against noncooperating swaps.
  static std::expected<ConfigFile, Error> createMissing(const ProfileLease& lease,
      std::string filename, std::string_view encoded,
      core::Limits limits = compatibleConfigLimits(), void (*observer)(SaveStage) = nullptr);
  core::Document& document() { return document_; }
  const core::Document& document() const { return document_; }
  RecoverySource recoverySource() const { return source_; }
  // The optional observer is for deterministic crash/fault tests and diagnostics.
  // Inventory publication rechecks the acquisition marker after observer yields;
  // a late marker leaves any already-written owned recovery candidates intact.
  std::expected<void, Error> save(const ProfileLease& lease,
      void (*observer)(SaveStage) = nullptr);
  // Validate a complete replacement before the dependent state fence. Check
  // the original bytes again and use the ordinary durable file transaction.
  std::expected<void, Error> saveReplacement(const ProfileLease&, std::string bytes,
      const std::function<std::expected<void, Error>()>& publishStates);
private:
  std::expected<void, Error> saveImpl(const ProfileLease&, void (*observer)(SaveStage),
      std::optional<core::Document> replacement);
  void recordSuccessfulSave(const ProfileLease&, core::Document document, bool rememberReplacement);
  ConfigFile(std::string name, core::Document document, RecoverySource source,
      std::optional<std::string> damagedPrimary, bool primaryMissing,
      std::uint64_t device, std::uint64_t inode, core::Limits limits)
      : filename_(std::move(name)), document_(std::move(document)), source_(source),
        damagedPrimary_(std::move(damagedPrimary)), primaryMissing_(primaryMissing),
        device_(device), inode_(inode), limits_(limits) {}
  std::string filename_;
  core::Document document_;
  RecoverySource source_;
  std::optional<std::string> damagedPrimary_;
  bool primaryMissing_;
  std::uint64_t device_;
  std::uint64_t inode_;
  core::Limits limits_;
};

} // namespace biglybtc::storage
