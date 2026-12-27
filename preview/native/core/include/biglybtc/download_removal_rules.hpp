// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/bencode.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace biglybtc::core {

enum class UnauthorisedRemoval { Keep, KeepData, DeleteData, RecycleData };
UnauthorisedRemoval unauthorisedTrackerRemoval(const Document&,bool persistent,bool complete,
    std::string_view loweredTrackerMessage) noexcept;

// A Java preference alone cannot authorize unattended deletion in BiglyBTC.
UnauthorisedRemoval nativeTrackerRemoval(const Document&,bool complete,
    std::string_view loweredTrackerMessage) noexcept;

inline constexpr std::chrono::seconds DownloadRemovalRulesStartupDelay{60};

bool missingLowNoiseRemovalEnabled(const Document&) noexcept;

// DiskManagerUtil initializes file progress to zero and loads the first saved
// value for a one-file download. Unknown attributes cannot authorize removal.
std::optional<std::int64_t> readLowNoiseRemovalDownloaded(const Node* attributes) noexcept;

}
