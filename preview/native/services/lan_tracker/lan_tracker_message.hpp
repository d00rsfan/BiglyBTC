// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QHostAddress>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace biglybtc::lan {

enum class MessageKind { Alive, Bye, Search, Track, SearchReply, TrackReply };

struct Instance {
  std::string id;
  std::optional<std::string> application;
  QHostAddress internal, external;
  quint16 tcp = 0, udp = 0, nonDataUdp = 0;
  bool operator==(const Instance&) const = default;
};

struct Message {
  MessageKind kind;
  Instance origin;
  bool explicitPeer = false;
  std::int64_t request = 0;
  std::string subject;
  bool seed = false;
  bool operator==(const Message&) const = default;
};

// Wire values only. The receiving transport must separately validate the
// datagram source and matching pending request before acting on a packet.
std::optional<Message> decodeMessage(std::string_view datagram);
std::optional<std::string> encodeMessage(const Message&);

} // namespace biglybtc::lan
