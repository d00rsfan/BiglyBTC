// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "saved_rss_source.hpp"
#include "subscription_seed_values.hpp"

#include <QByteArray>
#include <QUrl>

namespace biglybtc::search {
inline constexpr std::size_t MaximumSubscriptionPlatformReplyBytes=6*1024*1024;

struct SubscriptionPlatformRequest {
  QUrl url;
  QByteArray form;
};

// Anonymous lookups require the selected proxy to resolve the platform host.
SubscriptionPlatformRequest makeSubscriptionPlatformRequest(const std::array<char,10>& shortId);

struct SubscriptionPlatformReply {
  DiscoveredSubscriptionPublication publication;
  std::string definition;
  std::int32_t popularity=-1;
};

std::expected<SubscriptionPlatformReply,SavedRssSourceError> parseSubscriptionPlatformReply(
    const std::array<char,10>& shortId,std::string_view reply,bool anonymous);
} // namespace biglybtc::search
