// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "saved_rss_source.hpp"
#include "subscription_seed_values.hpp"

#include <QByteArray>
#include <QUrl>

namespace biglybtc::search {
inline constexpr std::size_t MaximumSubscriptionPlatformReplyBytes=6*1024*1024;

struct I2pSubscriptionPlatformRequest {
  QUrl url;
  QByteArray form;
};

// Send this request only through an anonymous proxy that resolves the host.
I2pSubscriptionPlatformRequest makeI2pSubscriptionPlatformRequest(const std::array<char,10>& shortId);

struct I2pSubscriptionPlatformReply {
  DiscoveredSubscriptionPublication publication;
  std::string definition;
  std::int32_t popularity=-1;
};

std::expected<I2pSubscriptionPlatformReply,SavedRssSourceError> parseI2pSubscriptionPlatformReply(
    const std::array<char,10>& shortId,std::string_view reply);
} // namespace biglybtc::search
