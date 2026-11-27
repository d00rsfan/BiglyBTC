// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "profile.hpp"
#include "state_file_io.hpp"
#include "biglybtc/library.hpp"
#include <vector>
#include <stop_token>

namespace biglybtc::storage::detail {
struct DownloadArchiveRestoreSource;
inline constexpr std::size_t MaximumArchivePayloadDirectories = 4096;

struct ArchivedPayloadEntry {
  std::filesystem::path path;
  StateStamp stamp;
};
struct ArchivePayloadSelection {
  std::filesystem::path root;
  std::vector<ArchivedPayloadEntry> files;
  std::vector<ArchivedPayloadEntry> directories{};
  std::vector<ArchivedPayloadEntry> ignored{};
};
std::expected<ArchivePayloadSelection,Error> selectArchivePayload(
    const ProfileLease&,const DownloadArchiveRestoreSource&,std::stop_token={});
std::expected<void,Error> verifyArchivePayloadReferences(
    const ProfileLease&,const core::TorrentHash&,ArchivePayloadSelection&,std::stop_token={});
std::optional<StateStamp> inspectIgnoredArchivePayloadFile(const std::filesystem::path&);
std::optional<StateStamp> inspectArchivePayloadDirectory(const std::filesystem::path&);
std::optional<StateStamp> wholeArchivePayloadDirectory(const ArchivePayloadSelection&);
void removeEmptyArchivePayloadDirectories(ArchivePayloadSelection&);
}
