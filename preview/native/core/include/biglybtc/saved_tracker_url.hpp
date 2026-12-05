// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>

namespace biglybtc::core {

inline std::optional<std::string> savedTrackerUrl(std::string_view bytes, bool repair,
    bool (*validIpv6)(std::string_view)) {
  std::string url(bytes);
  if (repair) { std::erase(url, ' '); }
  if (url.empty() || std::ranges::any_of(url, [](unsigned char c) { return c < 32 || c == 127; })) {
    return std::nullopt;
  }
  auto schemeEnd = url.find(':');
  auto scheme = url.substr(0, schemeEnd);
  std::ranges::transform(scheme, scheme.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  constexpr std::array<std::string_view, 18> schemes{
      "http", "https", "udp", "dht", "ftp", "file", "jar", "jrt", "magnet", "maggot",
      "i2p", "tor", "ws", "wss", "tcp", "vuze", "biglybt", "trackerlist"};
  if (schemeEnd == url.npos || std::ranges::find(schemes, scheme) == schemes.end()) {
    if (!repair) { return std::nullopt; }
    if (url.starts_with("utp://")) { url.replace(0, 3, "udp"); }
    else if (!url.contains("://")) { url.insert(0, url.starts_with('/') ? "http:/" : "http://"); }
    else { return std::nullopt; }
    schemeEnd = url.find(':');
  }
  auto authority = std::string_view(url).substr(schemeEnd + 1);
  if (!authority.starts_with("//")) { return url; }
  authority.remove_prefix(2);
  authority = authority.substr(0, authority.find_first_of("/?#"));
  if (const auto userEnd = authority.rfind('@'); userEnd != authority.npos) { authority.remove_prefix(userEnd + 1); }
  auto hostEnd = authority.find(':');
  if (authority.starts_with('[')) {
    const auto bracket = authority.find(']');
    if (bracket == authority.npos || (bracket + 1 < authority.size() && authority[bracket + 1] != ':')) {
      return std::nullopt;
    }
    if (!validIpv6(authority.substr(1, bracket - 1))) { return std::nullopt; }
    hostEnd = bracket + 1;
  }
  if (hostEnd < authority.size()) {
    const auto port = authority.substr(hostEnd + 1);
    if (!port.empty()) {
      int value = 0;
      const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), value);
      if (error != std::errc{} || end != port.data() + port.size() || value < -1) { return std::nullopt; }
    }
  }
  return url;
}

} // namespace biglybtc::core
