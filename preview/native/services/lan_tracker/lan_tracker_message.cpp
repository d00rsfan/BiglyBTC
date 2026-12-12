// SPDX-License-Identifier: GPL-2.0-or-later
#include "lan_tracker_message.hpp"
#include "biglybtc/bencode.hpp"

#include <QString>
#include <algorithm>
#include <map>

namespace biglybtc::lan {
namespace {
using core::Document;
using core::Node;
constexpr core::Limits PacketLimits{4096, 2048, 128, 8};

std::optional<std::string_view> bytes(const Node& node, std::string_view key, std::size_t limit) {
  const auto* field = node.find(key);
  if (!field || field->type != Node::Type::Bytes || field->bytes.empty() || field->bytes.size() > limit) { return {}; }
  return field->bytes;
}

std::optional<std::int64_t> integer(const Node& node, std::string_view key, std::int64_t limit) {
  const auto* field = node.find(key);
  if (!field || field->type != Node::Type::Integer || field->integer < 0 || field->integer > limit) { return {}; }
  return field->integer;
}

bool identifier(std::string_view value) {
  return !value.empty() && value.size() <= 128 && std::ranges::all_of(value, [](unsigned char c) {
    return c >= 0x21 && c <= 0x7e;
  });
}

std::optional<QHostAddress> address(const Node& node, std::string_view key) {
  const auto text = bytes(node, key, 96);
  if (!text || text->find('\0') != std::string_view::npos) { return {}; }
  QHostAddress result;
  if (!result.setAddress(QString::fromLatin1(text->data(), static_cast<qsizetype>(text->size()))) ||
      result.isMulticast()) { return {}; }
  return result;
}

std::optional<Instance> instance(const Node& node) {
  if (node.type != Node::Type::Dictionary) { return {}; }
  const auto id = bytes(node, "id", 128);
  const auto app = bytes(node, "ai", 128);
  const auto internal = address(node, "iip");
  const auto external = address(node, "eip");
  const auto tcp = integer(node, "tp", 65535);
  const auto udp = integer(node, "dp", 65535);
  const auto other = integer(node, "dp2", 65535);
  if (!id || !identifier(*id) || (node.find("ai") && (!app || !identifier(*app))) ||
      !internal || !external || internal->protocol() != external->protocol() ||
      !tcp || !udp || (node.find("dp2") && !other)) { return {}; }
  if (const auto* properties = node.find("pr"); properties && properties->type != Node::Type::Dictionary) { return {}; }
  return Instance{std::string(*id), app ? std::optional<std::string>(*app) : std::nullopt, *internal, *external,
      static_cast<quint16>(*tcp), static_cast<quint16>(*udp), static_cast<quint16>(other.value_or(*udp))};
}

std::string encoded(std::string_view text) {
  return std::to_string(text.size()) + ':' + std::string(text);
}

std::string encoded(std::int64_t value) {
  return "i" + std::to_string(value) + "e";
}

using Fields = std::map<std::string_view, std::string>;

std::string dictionary(const Fields& fields) {
  std::string out = "d";
  for (const auto& [key, value] : fields) {
    out += encoded(key);
    out += value;
  }
  out += 'e';
  return out;
}

} // namespace

std::optional<Message> decodeMessage(std::string_view datagram) {
  if (datagram.size() > PacketLimits.inputBytes) { return {}; }
  const auto packet = Document::parse(std::string(datagram), PacketLimits);
  if (!packet || packet->root().type != Node::Type::Dictionary) { return {}; }
  const auto& root = packet->root();
  if (integer(root, "ver", 1) != 1) { return {}; }
  const auto type = integer(root, "type", 4);
  const auto* rawOrigin = root.find("orig");
  if (!type || !rawOrigin || (root.find("explicit") && integer(root, "explicit", 1) != 1)) { return {}; }
  auto origin = instance(*rawOrigin);
  if (!origin) { return {}; }
  const auto* body = root.find("body");
  Message result{.kind = MessageKind::Alive, .origin = std::move(*origin),
      .explicitPeer = root.find("explicit") != nullptr, .subject = {}};
  if (*type == 1 || *type == 2) {
    if (body) { return {}; }
    if (*type == 2) { result.kind = MessageKind::Bye; }
    return result;
  }
  if (!body || body->type != Node::Type::Dictionary) { return {}; }
  const auto request = integer(*body, "rid", INT64_MAX);
  const auto seed = integer(*body, "seed", 1);
  if (!request || (body->find("seed") && !seed)) { return {}; }
  result.request = *request;
  if (*type == 3 && integer(*body, "type", 2) == 1 && !seed && !body->find("hash")) {
    result.kind = MessageKind::Search;
  } else if (*type == 3 && integer(*body, "type", 2) == 2 && seed) {
    const auto hash = bytes(*body, "hash", 20);
    if (!hash || hash->size() != 20) { return {}; }
    result.kind = MessageKind::Track;
    result.subject = *hash;
    result.seed = *seed == 1;
  } else if (*type == 4) {
    const auto requester = bytes(*body, "oid", 128);
    if (!requester || !identifier(*requester)) { return {}; }
    result.kind = seed ? MessageKind::TrackReply : MessageKind::SearchReply;
    result.subject = *requester;
    result.seed = seed == 1;
  } else { return {}; }
  return result;
}

std::optional<std::string> encodeMessage(const Message& message) {
  if (!identifier(message.origin.id) ||
      (message.origin.application && !identifier(*message.origin.application)) ||
      message.origin.internal.isNull() || message.origin.external.isNull() ||
      message.origin.internal.isMulticast() || message.origin.external.isMulticast() ||
      message.origin.internal.protocol() != message.origin.external.protocol()) { return {}; }
  const auto internal = message.origin.internal.toString().toStdString();
  const auto external = message.origin.external.toString().toStdString();
  if (internal.size() > 96 || external.size() > 96) { return {}; }
  Fields origin{{"id", encoded(message.origin.id)}, {"iip", encoded(internal)}, {"eip", encoded(external)},
      {"tp", encoded(message.origin.tcp)}, {"dp", encoded(message.origin.udp)},
      {"dp2", encoded(message.origin.nonDataUdp)}};
  if (message.origin.application) { origin.emplace("ai", encoded(*message.origin.application)); }
  Fields packet{{"orig", dictionary(origin)}, {"ver", encoded(1)}};
  if (message.explicitPeer) { packet.emplace("explicit", encoded(1)); }
  const auto kind = message.kind;
  if (kind == MessageKind::Alive || kind == MessageKind::Bye) {
    packet.emplace("type", encoded(kind == MessageKind::Alive ? 1 : 2));
    return dictionary(packet);
  }
  if (message.request < 0) { return {}; }
  Fields body{{"rid", encoded(message.request)}};
  if (kind == MessageKind::Search || kind == MessageKind::Track) {
    packet.emplace("type", encoded(3));
    body.emplace("type", encoded(kind == MessageKind::Search ? 1 : 2));
    if (kind == MessageKind::Track) {
      if (message.subject.size() != 20) { return {}; }
      body.emplace("hash", encoded(message.subject));
      body.emplace("seed", encoded(message.seed));
    }
  } else if (kind == MessageKind::SearchReply || kind == MessageKind::TrackReply) {
    if (!identifier(message.subject)) { return {}; }
    packet.emplace("type", encoded(4));
    body.emplace("oid", encoded(message.subject));
    if (kind == MessageKind::TrackReply) { body.emplace("seed", encoded(message.seed)); }
  } else { return {}; }
  packet.emplace("body", dictionary(body));
  return dictionary(packet);
}

} // namespace biglybtc::lan
