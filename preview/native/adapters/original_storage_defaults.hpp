#pragma once

#include "profile.hpp"
#include "original_file_io.hpp"
#include "biglybtc/library.hpp"
#include "biglybtc/file_policy.hpp"
#include "biglybtc/torrent_layout.hpp"

namespace biglybtc::storage {

// Copies only the interpreted save root. The original inventory remains intact.
// Existing components are inspected without following symbolic links; no mkdir.
std::expected<core::SavedDownload, Error> resolveOriginalSaveRoot(
    const core::SavedDownload&, const compat::OriginalLayout&);
// Recovery uses the captured, authenticated root rather than new existence
// observations after relocation. It must be an original source-defined choice.
std::expected<core::SavedDownload, Error> restoreOriginalSaveRoot(
    const core::SavedDownload&, const compat::OriginalLayout&,
    const std::filesystem::path& approvedRoot);

struct OriginalStorageMarker {
  std::size_t index = 0;
  std::string leaf;
  std::uint64_t device = 0, inode = 0, bytes = 0;
  std::int64_t modifiedSeconds = 0, modifiedNanoseconds = 0;
  std::int64_t changedSeconds = 0, changedNanoseconds = 0;
  bool operator==(const OriginalStorageMarker&) const = default;
};
struct ResolvedOriginalStorageTypes {
  std::vector<OriginalStorageKind> requested, actual;
  std::vector<OriginalStorageMarker> markers;
  bool synthesized = false;
  // Set only when original getStorageTypes would capture the global threshold.
  std::optional<std::int64_t> reorderMinimumMiB;
  bool unsupportedConversion = false;
  bool operator==(const ResolvedOriginalStorageTypes&) const = default;
};

struct OriginalFilePolicies {
  // Strict saved projection is retained independently for source comparisons.
  std::vector<compat::FilePolicy> projected,restored;
};
// Original C/X constructors start skipped. All-normal saved lists retain those
// defaults;any nonnormal saved value replaces the complete constructor policy.
std::expected<OriginalFilePolicies,Error> readOriginalFilePolicies(
    const core::Node& saved,std::span<const OriginalStorageKind> requested);

// Mirrors Java completion before it has a DiskManager. A missing DND summary
// is reconstructed from restored skip flags and saved per-file counters.
std::optional<bool> restoredOriginalCompletion(const compat::OriginalLayout&,
    std::span<const compat::FilePolicy>,const core::Node& attributes,std::optional<std::int64_t> savedCompleted) noexcept;

// Read the requested Java storage policy without inspecting payload controls.
std::expected<ResolvedOriginalStorageTypes, Error> readRequestedOriginalStorageTypes(
    const ProfileLease&, const compat::OriginalLayout&, const core::Node& attributes);

// Explicit types bypass global defaults. Missing/empty types use the held
// biglybt.config and source defaults. Fixed control leaves identify physical
// C/R data independently of the desired policy; they are never treated as L.
std::expected<ResolvedOriginalStorageTypes, Error> resolveOriginalStorageTypes(
    const ProfileLease&, const core::TorrentHash&, const compat::OriginalLayout&,
    const core::Node& attributes);
std::expected<void, Error> applyOriginalStorageDefaults(core::Document& attributes,
    const ResolvedOriginalStorageTypes&, bool physicalKinds = false);

} // namespace biglybtc::storage
