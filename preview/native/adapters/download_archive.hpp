// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "profile.hpp"
#include "biglybtc/download_archive_values.hpp"
#include <functional>
#include <span>
#include <stop_token>
#include <string_view>

namespace biglybtc::storage {

class TagManagerStartupMode;
inline constexpr char DownloadArchiveFile[] = "dlarchive.config";

struct DownloadArchive {
  std::optional<ConfigFile> source;
  std::vector<core::ArchivedDownload> stubs; // Original rows and order, including invalid identities.
};

std::expected<DownloadArchive, Error> readDownloadArchive(const ProfileLease&, std::stop_token = {});
std::string archiveRowRevision(const ConfigFile&, std::size_t);
std::string archiveRestoredTagName(const TagManagerStartupMode&);

enum class DownloadArchiveRestoreStage { JournalSynced, StatePublished, InventoryPublished, CatalogPublished, TagsPublished,
  TagMovesReady, TagMoveCompleted, TagMetainfoPublished, TagMetainfoInventoryPublished, TrackerPublished,
  CategoriesPublished, TagMetainfoRenameCheckpointed };
using DownloadArchiveRestoreObserver = void (*)(DownloadArchiveRestoreStage);

struct ArchiveLifecycleStart {
  bool forceStart;
  bool queued;
};

struct ArchiveTrackerChange {
  std::string before;
  std::string after;
  bool addAnnounceAfterPublish = false;
};

// Runs on the serial profile owner. On interruption the exact intent can be
// resumed under a freshly held lease before any ordinary library writers start.
// A normal owner can request stopped lifecycle replay and admit the returned
// start intent after the transaction publishes both the inventory and tags.
std::expected<void, Error> restoreArchivedDownload(const ProfileLease&, const core::TorrentHash&,
    std::stop_token = {}, DownloadArchiveRestoreObserver = nullptr, const TagManagerStartupMode* = nullptr,
    bool markRestored = false, std::optional<ArchiveLifecycleStart>* = nullptr,
    std::vector<Error>* tagWarnings = nullptr, std::optional<ArchiveTrackerChange>* = nullptr,
    std::vector<core::ArchiveNotification>* = nullptr);
std::expected<void, Error> archiveStoppedDownload(const ProfileLease&, const core::TorrentHash&,
    std::int64_t archivedMillis, std::span<const std::string> manualTags = {}, std::stop_token = {},
    DownloadArchiveRestoreObserver = nullptr);
using ArchivePayloadRecycler = std::function<std::expected<void, Error>(const std::filesystem::path&)>;
std::expected<void, Error> removeArchivedDownload(const ProfileLease&, const core::TorrentHash&,
    std::stop_token = {}, DownloadArchiveRestoreObserver = nullptr, bool deleteMetainfo = false,
    bool deletePayload = false, const ArchivePayloadRecycler& = {}, std::string_view confirmedRow = {});
bool hasPendingArchiveRestore(const ProfileLease&) noexcept;
std::expected<bool, Error> recoverArchiveRestore(const ProfileLease&, const ArchivePayloadRecycler& = {});

} // namespace biglybtc::storage
