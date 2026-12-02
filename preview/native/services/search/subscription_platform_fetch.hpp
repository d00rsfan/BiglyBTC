// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "profile.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

namespace biglybtc::search {
enum class SubscriptionPlatformFetchError { Unavailable, Cancelled, Transport, SourceChanged };

class SubscriptionPlatformFetch final {
public:
  static std::expected<std::unique_ptr<SubscriptionPlatformFetch>,SubscriptionPlatformFetchError> open(
      const storage::ProfileLease&,const std::array<char,10>& shortId,std::stop_token receiver,
      std::chrono::steady_clock::time_point discoveryDeadline,bool anonymous,
      std::optional<std::uint16_t> ownedLoopbackPort={});
  ~SubscriptionPlatformFetch();
  std::expected<std::optional<std::string>,SubscriptionPlatformFetchError> poll(const storage::ProfileLease&);

private:
  struct Impl;
  explicit SubscriptionPlatformFetch(std::unique_ptr<Impl>);
  std::unique_ptr<Impl> impl_;
};
} // namespace biglybtc::search
