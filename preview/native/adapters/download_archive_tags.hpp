// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/file_policy.hpp"
#include "biglybtc/library.hpp"
#include "biglybtc/download_archive_values.hpp"
#include "library_commands.hpp"
#include "profile.hpp"
#include "tag_manager_startup.hpp"
#include <map>
#include <variant>
#include <vector>

namespace biglybtc::storage::detail {

struct ArchivePeerSources {
  std::vector<std::string> enabled;
  bool upgradeVersion = false;
};

struct ArchiveTagOptions {
  std::optional<std::int32_t> uploadRate, downloadRate;
  std::map<std::string, std::int64_t> parameters;
  std::map<std::string, std::string> textAttributes;
  std::optional<std::vector<std::string>> networks;
  std::optional<ArchivePeerSources> peerSources;
  std::optional<bool> ipFilterEnabled;
  std::optional<std::int64_t> lastCompleted;
  std::optional<std::vector<compat::FilePolicy>> filePolicies;
  std::optional<std::string> category; // An empty value selects Uncategorized.
  std::map<std::string,bool> pluginAnnounces;
  bool empty() const {
    return !uploadRate && !downloadRate && parameters.empty() && textAttributes.empty() &&
        !networks && !peerSources && !ipFilterEnabled && !lastCompleted && !filePolicies && !category && pluginAnnounces.empty();
  }
};

struct ArchiveTagMove {
  std::string directory;
  bool metainfo = false;
};

struct ArchiveFileAction {
  std::size_t index;
  std::int32_t priority;
  std::optional<bool> selection; // Empty for a priority-only change.
};

struct ArchiveFilePathAction {
  std::size_t index;
  std::string destination;
};

struct ArchiveMetainfoRename {
  std::string stem;
};

struct ArchiveDataRename {
  std::string name;
};

using ArchivePostRestoreAction = std::variant<ArchiveTagMove, ArchiveFileAction, ArchiveFilePathAction,
    ArchiveMetainfoRename, ArchiveDataRename>;
inline constexpr std::size_t MaximumArchivePostRestoreActions = 4096;

enum class ArchiveTrackerAction { Host, Publish };

struct ArchiveCategoryEdit {
  std::optional<std::string> before;
  std::string after;
};

struct ArchiveTagRestore {
  std::optional<ConfigFile> original;
  std::string after;
  std::optional<ArchiveTagLifecycle> lifecycle;
  ArchiveTagOptions options;
  std::vector<ArchivePostRestoreAction> actions;
  std::vector<ArchiveTrackerAction> tracker;
  std::vector<Error> warnings;
  std::optional<ArchiveCategoryEdit> categories;
  std::vector<core::ArchiveNotification> notifications;
};

std::expected<std::optional<ArchiveTagRestore>, Error> prepareArchiveTagRestore(const ProfileLease&,
    const TagManagerStartupMode&, const core::TorrentHash&, std::span<const std::string> names,
    std::string_view archivedState, const core::Node& archivedDownload,
    std::int64_t addedSeconds, bool markRestored,
    std::optional<ArchiveTagLifecycle>, std::stop_token);

} // namespace biglybtc::storage::detail
