// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "subscription_seed_values.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace biglybtc::services::i2p::provider {

// A signed subscription identifies one small v1 torrent. The owning I2P
// transport supplies the peer identity, bytes, deadline and cancellation.
class SubscriptionPeerMetadata final {
public:
  SubscriptionPeerMetadata(search::SignedSubscriptionPresence,std::array<char,20> peerId);

  bool feed(std::string_view bytes);
  std::string takeOutgoing() noexcept;
  std::optional<std::string> takeMetainfo() noexcept;
  bool finished()const noexcept;

private:
  enum class Phase { Handshake, Extensions, Piece, Complete, Failed };

  bool acceptHandshake(std::string_view);
  bool acceptFrame(std::string_view);
  bool acceptExtensions(std::string_view);
  bool acceptPiece(std::string_view);
  bool fail();

  search::SignedSubscriptionPresence presence_;
  std::array<char,20> peerId_;
  std::string outgoing_;
  std::string pending_;
  std::optional<std::string> metainfo_;
  std::size_t metadataSize_=0;
  std::size_t frames_=0;
  Phase phase_=Phase::Handshake;
};

} // namespace biglybtc::services::i2p::provider
