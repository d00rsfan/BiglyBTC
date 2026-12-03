// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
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
// Pure fixed recipe inputs; this value grants no source/write/target authority.
struct FixedSubscriptionDownloadPreparation {
  std::string rawShortId;
  bool newAssociation=false;
  search::detail::SubscriptionRawScrapeCounts rawCounts;
  std::optional<search::detail::SubscriptionDownloadNetwork> network;
  std::optional<SubscriptionCategoryPreparation> category;
};
} // namespace biglybtc::storage
