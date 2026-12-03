// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "biglybtc/library.hpp"
#include "subscription_download_values.hpp"
#include <string>
#include <string_view>
namespace biglybtc::storage {
inline constexpr std::string_view AutomaticI2pSubscriptionSchema="BiglyBTC.StoppedI2pSubscriptionIntake.V2";
// Trusted private-coordinator crash seam only; production passes null.
enum class SubscriptionDownloadStateStage { SavingSynced };
struct SubscriptionCategoryPreparation {
  std::string name;
  std::string definitions;
  bool operator==(const SubscriptionCategoryPreparation&) const = default;
};
struct SubscriptionTagActions {
  std::uint32_t enabled;
  bool pauseFresh;
  bool operator==(const SubscriptionTagActions&) const = default;
};
struct SubscriptionAdmission {
  core::StartupState startup=core::StartupState::Stopped;
  bool force=false,paused=false;
};
struct SubscriptionInventoryChange {
  std::string_view before,after;
  std::optional<std::string_view> backup;
};
// Pure fixed recipe inputs; this value grants no source/write/target authority.
struct FixedSubscriptionDownloadPreparation {
  std::string rawShortId;
  bool newAssociation=false;
  search::detail::SubscriptionRawScrapeCounts rawCounts;
  std::optional<search::detail::SubscriptionDownloadNetwork> network;
  std::optional<SubscriptionCategoryPreparation> category;
  std::optional<SubscriptionTagActions> tagActions={};
  // Absent in older automatic recipes, which replay their original decision.
  std::optional<bool> stoppedForPreparation={};
  std::optional<bool> manualAutoPause={};
};
} // namespace biglybtc::storage
