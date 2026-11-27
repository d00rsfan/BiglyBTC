// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_peer_metadata.hpp"

#include <biglybtc/bencode.hpp>

#include <cstdint>
#include <utility>

namespace biglybtc::services::i2p::provider {
namespace {
constexpr std::string_view Protocol="BitTorrent protocol";
constexpr std::size_t HandshakeSize=68;
constexpr std::string_view MetainfoPrefix="d8:announce4:dht:4:info";
constexpr std::size_t MaximumMetainfo=4096;
constexpr std::size_t MaximumInfo=MaximumMetainfo-MetainfoPrefix.size()-1;
constexpr std::size_t MaximumPacket=8192;
constexpr std::size_t MaximumFrames=64;
constexpr std::size_t MaximumBuffered=MaximumPacket*2;
constexpr unsigned char ExtendedMessage=20;
constexpr unsigned char LocalMetadata=1;

std::uint32_t length(std::string_view wire) {
  std::uint32_t value=0;
  for (const unsigned char octet:wire.substr(0,4)) { value=(value<<8)|octet; }
  return value;
}

void appendMessage(std::string& outgoing,unsigned char extension,std::string_view body) {
  const auto size=static_cast<std::uint32_t>(body.size()+2);
  for (const auto shift:{24,16,8,0}) { outgoing+=static_cast<char>((size>>shift)&0xff); }
  outgoing+=static_cast<char>(ExtendedMessage);
  outgoing+=static_cast<char>(extension);
  outgoing+=body;
}

std::optional<std::int64_t> integer(const core::Node* value) {
  if (!value||value->type!=core::Node::Type::Integer) { return {}; }
  return value->integer;
}
} // namespace

SubscriptionPeerMetadata::SubscriptionPeerMetadata(
    search::SignedSubscriptionPresence presence,std::array<char,20> peerId)
    : presence_(std::move(presence)),peerId_(peerId) {
  outgoing_.push_back(static_cast<char>(Protocol.size()));
  outgoing_+=Protocol;
  outgoing_.append(8,'\0');
  outgoing_[25]=0x10;
  outgoing_.append(presence_.publicationHash.data(),presence_.publicationHash.size());
  outgoing_.append(peerId_.data(),peerId_.size());
}

bool SubscriptionPeerMetadata::acceptHandshake(std::string_view bytes) {
  const std::string_view hash(presence_.publicationHash.data(),presence_.publicationHash.size());
  if (static_cast<unsigned char>(bytes.front())!=Protocol.size()||bytes.substr(1,Protocol.size())!=Protocol
      ||(bytes[25]&0x10)==0||bytes.substr(28,20)!=hash||bytes.substr(48,20)==std::string_view(peerId_.data(),peerId_.size())) {
    return false;
  }
  appendMessage(outgoing_,0,"d1:md11:ut_metadatai1eee");
  phase_=Phase::Extensions;
  return true;
}

bool SubscriptionPeerMetadata::acceptExtensions(std::string_view body) {
  const auto document=core::Document::parse(std::string(body),{4096,1024,128,8});
  const auto* mapping=document?document->find("m"):nullptr;
  const auto extension=integer(mapping?mapping->find("ut_metadata"):nullptr);
  const auto size=integer(document?document->find("metadata_size"):nullptr);
  if (!extension||*extension<1||*extension>255||!size||*size<1||*size>static_cast<std::int64_t>(MaximumInfo)) {
    return false;
  }
  metadataSize_=static_cast<std::size_t>(*size);
  appendMessage(outgoing_,static_cast<unsigned char>(*extension),"d8:msg_typei0e5:piecei0ee");
  phase_=Phase::Piece;
  return true;
}

bool SubscriptionPeerMetadata::acceptPiece(std::string_view body) {
  // A subscription's bounded metainfo always fits in the first BEP 9 piece.
  if (body.size()<=metadataSize_) { return false; }
  const auto header=core::Document::parse(std::string(body.substr(0,body.size()-metadataSize_)),{1024,256,24,4});
  if (!header||integer(header->find("msg_type"))!=1||integer(header->find("piece"))!=0
      ||integer(header->find("total_size"))!=static_cast<std::int64_t>(metadataSize_)) { return false; }
  std::string metainfo(MetainfoPrefix);
  metainfo+=body.substr(body.size()-metadataSize_);
  metainfo+='e';
  auto verified=search::validateSubscriptionSeedMetainfo(std::move(metainfo),presence_);
  if (!verified) { return false; }
  metainfo_=std::move(*verified);
  phase_=Phase::Complete;
  return true;
}

bool SubscriptionPeerMetadata::acceptFrame(std::string_view frame) {
  if (frame.empty()||static_cast<unsigned char>(frame.front())!=ExtendedMessage) { return true; }
  if (frame.size()<3) { return false; }
  const auto extension=static_cast<unsigned char>(frame[1]);
  if (phase_==Phase::Extensions&&extension==0) { return acceptExtensions(frame.substr(2)); }
  if (phase_==Phase::Piece&&extension==LocalMetadata) { return acceptPiece(frame.substr(2)); }
  return true;
}

bool SubscriptionPeerMetadata::feed(std::string_view bytes) {
  if (phase_==Phase::Failed) { return false; }
  if (phase_==Phase::Complete) { return true; }
  if (bytes.size()>MaximumBuffered-pending_.size()) { return fail(); }
  pending_+=bytes;
  if (phase_==Phase::Handshake) {
    if (pending_.size()<HandshakeSize) { return true; }
    if (!acceptHandshake(pending_)) { return fail(); }
    pending_.erase(0,HandshakeSize);
  }
  while (pending_.size()>=4&&phase_!=Phase::Complete) {
    const auto size=length(pending_);
    if (size>MaximumPacket-4) { return fail(); }
    if (pending_.size()<size+4) { break; }
    if (++frames_>MaximumFrames||!acceptFrame(std::string_view(pending_).substr(4,size))) { return fail(); }
    pending_.erase(0,size+4);
  }
  return true;
}

bool SubscriptionPeerMetadata::fail() {
  phase_=Phase::Failed;
  pending_.clear();
  outgoing_.clear();
  return false;
}

std::string SubscriptionPeerMetadata::takeOutgoing() noexcept { return std::exchange(outgoing_,{}); }

std::optional<std::string> SubscriptionPeerMetadata::takeMetainfo() noexcept {
  return std::exchange(metainfo_,{});
}

bool SubscriptionPeerMetadata::finished()const noexcept {
  return phase_==Phase::Complete||phase_==Phase::Failed;
}

} // namespace biglybtc::services::i2p::provider
