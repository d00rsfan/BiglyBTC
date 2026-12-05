#pragma once

#include "biglybtc/library.hpp"
#include "encoded_document.hpp"
#include "profile.hpp"
#include "state_file_io.hpp"

namespace biglybtc::storage {

bool validSavedTrackerIpv6(std::string_view host);

struct CachedTrackerFields {
  bool groupList = false;
  bool primary = false;
  bool unavailable = false;
};

enum class StateSaveStage { TemporarySynced, BackupSynced, PrimaryRenamed };

class TorrentStateFile final {
public:
  TorrentStateFile(TorrentStateFile&&) noexcept = default;
  TorrentStateFile& operator=(TorrentStateFile&&) noexcept = default;
  TorrentStateFile(const TorrentStateFile&) = delete;
  TorrentStateFile& operator=(const TorrentStateFile&) = delete;
  const core::Document& document() const { return document_.document(); }
  const core::TorrentHash& hash() const { return hash_; }
  bool recoveredBackup() const { return backup_; }
  bool prepared() const { return prepared_; }
  const std::optional<std::string>& persistedBytes() const noexcept { return original_; }
  std::expected<std::string,Error> encodeBackupResume(std::string resume,std::string attributes) const;
  std::expected<void, Error> replaceSection(std::string_view key, std::string encoded);
private:
  friend class CheckpointBatch;
  friend class TorrentStateStore;
  TorrentStateFile(core::TorrentHash hash, EncodedDocument document,
      std::optional<std::string> original, bool backup, std::uint64_t device, std::uint64_t inode)
      : hash_(std::move(hash)), document_(std::move(document)), original_(std::move(original)),
        backup_(backup), device_(device), inode_(inode) {}
  core::TorrentHash hash_;
  EncodedDocument document_;
  std::optional<std::string> original_;
  bool backup_;
  bool prepared_ = false;
  bool attributesOnly_ = false;
  std::optional<std::string> attributeCache_;
  std::uint64_t device_;
  std::uint64_t inode_;
};

class TorrentStateStore final {
public:
  static std::expected<TorrentStateStore, Error> open(const ProfileLease& lease);
  TorrentStateStore(TorrentStateStore&& other) noexcept;
  TorrentStateStore& operator=(TorrentStateStore&& other) noexcept;
  TorrentStateStore(const TorrentStateStore&) = delete;
  TorrentStateStore& operator=(const TorrentStateStore&) = delete;
  ~TorrentStateStore();
  std::expected<TorrentStateFile, Error> load(const ProfileLease& lease, const core::TorrentHash& hash) const;
  // Read-only authoritative cached-attribute projection. Saving this snapshot
  // changes only attributes, retaining primary resume/info bytes. No payload IO.
  std::expected<TorrentStateFile, Error> loadAttributes(const ProfileLease&, const core::TorrentHash&) const;
  // Read-only Java cache precedence. The last entry owns each cached section.
  std::expected<core::Document, Error> readCachedView(const ProfileLease&, const TorrentStateFile&,
      CachedTrackerFields* trackerFields = nullptr) const;
  std::expected<void, Error> saveAttributes(const ProfileLease&, TorrentStateFile&, std::string encodedAttributes) const;
  // Internal prepared-owner refresh after a durable category-only edit. Reads
  // actual disk/cache, advances CAS bytes, keeps buffered native sections.
  // No caller document, preparation, write, callback, payload or source grant.
  std::expected<std::string, Error> rebaseCategory(const ProfileLease&, TorrentStateFile&) const;
  std::expected<std::string, Error> rebaseSwarmTags(const ProfileLease&, TorrentStateFile&) const;
  // Stage metadata edits without invalidating the primary piece map. This does
  // NOT permit payload I/O: the caller must save its conservative resume map
  // successfully before opening a writable transfer path.
  std::expected<TorrentStateFile, Error> stageUpdate(const ProfileLease&, const core::TorrentHash&) const;
  // Hydrate/remove this entry from the global cache, then durably mark all its
  // pieces for recheck before permitting payload allocation/writes.
  std::expected<TorrentStateFile, Error> beginUpdate(const ProfileLease& lease, const core::TorrentHash& hash) const;
  std::expected<void, Error> save(const ProfileLease& lease, TorrentStateFile& state,
      void (*observer)(StateSaveStage) = nullptr, std::string_view reason = "state-save") const;
private:
  friend class CheckpointBatch;
  std::expected<std::string,Error> rebaseSelectedAttribute(
      const ProfileLease&,TorrentStateFile&,std::string_view field) const;
  TorrentStateStore(detail::StateDescriptor active, std::uint64_t device, std::uint64_t inode,
      std::uint64_t activeDevice, std::uint64_t activeInode)
      : active_(std::move(active)), device_(device), inode_(inode), activeDevice_(activeDevice), activeInode_(activeInode) {}
  std::expected<void, Error> validate(const ProfileLease& lease) const;
  std::expected<void, Error> saveInternal(const ProfileLease& lease, TorrentStateFile& state,
      void (*observer)(StateSaveStage), ProfileSourceAccess* access=nullptr, std::string_view reason="state-save") const;
  std::expected<void, Error> removeCachedEntry(const ProfileLease& lease, TorrentStateFile& state) const;
  detail::StateDescriptor active_;
  std::uint64_t device_;
  std::uint64_t inode_;
  std::uint64_t activeDevice_;
  std::uint64_t activeInode_;
};

} // namespace biglybtc::storage
