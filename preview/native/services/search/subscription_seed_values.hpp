// SPDX-License-Identifier: GPL-2.0-or-later
// Source: BiglyBT cb8c6cb9, SubscriptionBodyImpl and DDBaseTTTorrent.
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace biglybtc::core { struct Node; class TorrentHash; }

namespace biglybtc::search {
enum class SubscriptionSeedError { Ineligible, Malformed, Signature, Limit, Crypto };

struct SignedSubscriptionPresence {
  std::string applicationKey;
  std::string signature;
  std::array<char,20> publicationHash{};
  std::uint32_t version=0;
  std::uint32_t signedSize=0;
  std::array<char,20> dhtKey{};
};

struct I2pSubscriptionUpgrade {
  std::array<char,20> previous{};
  std::string publicKey;
  SignedSubscriptionPresence presence;
  std::string metainfo;
};

// Unsigned discovery hint. Only a verified publication and payload can
// authorize a downloaded subscription version.
struct SubscriptionAssociationHint {
  std::array<char,10> shortId{};
  std::uint32_t version=0;
  std::uint8_t fixedRandom=0;
  bool operator==(const SubscriptionAssociationHint&) const = default;
};

struct SubscriptionAssociationKey {
  std::string application;
  std::array<char,20> dht;
};
struct SingletonSubscriptionPublication {
  std::string url;
  std::string name;
  std::int32_t checkIntervalMinutes=-1;
  bool anonymous=false;
  std::array<char,10> shortId{};
  bool operator==(const SingletonSubscriptionPublication&) const = default;
};
std::expected<SingletonSubscriptionPublication,SubscriptionSeedError> readSingletonSubscriptionPublication(
    const SubscriptionAssociationHint&,std::string_view wire);
std::expected<std::string,SubscriptionSeedError> encodeSingletonSubscriptionPublication(
    const SingletonSubscriptionPublication&,std::int64_t publicationNonce);
bool canDecodeSubscriptionPresence(std::string_view wire);
struct SignedSingletonSubscription {
  std::array<char,10> shortId;
  std::string definition;
  std::string privateKey;
};
std::expected<SignedSingletonSubscription,SubscriptionSeedError> signSingletonSubscription(
    const SingletonSubscriptionPublication&,std::string_view engineJson);
std::expected<std::string,SubscriptionSeedError> verifySingletonSubscription(
    const std::array<char,10>& shortId,std::string_view definition,std::string_view privateKey,bool anonymous);
std::expected<std::array<char,20>,SubscriptionSeedError> subscriptionPublicationDhtKey(const SubscriptionAssociationHint&);
// A publication from an untrusted directory. It only constrains metainfo
// retrieval. Authenticity is established after verifying the entire body.
class DiscoveredSubscriptionPublication final {
public:
  static std::expected<DiscoveredSubscriptionPublication,SubscriptionSeedError> parse(
      const SubscriptionAssociationHint&,std::string_view wire);
  static std::expected<DiscoveredSubscriptionPublication,SubscriptionSeedError> verifyDefinition(
      const std::array<char,10>& shortId,std::string_view definition,bool anonymous);
  const std::array<char,20>& hash() const noexcept { return presence_.publicationHash; }
  std::uint32_t signedSize() const noexcept { return presence_.signedSize; }
  SubscriptionAssociationHint associationIdentity() const noexcept { return {shortId_,presence_.version,0}; }
  std::expected<std::string,SubscriptionSeedError> encodePublication() const;
  bool matchesAssociation(const SubscriptionAssociationHint&) const noexcept;
  std::expected<std::array<char,20>,SubscriptionSeedError> torrentLookupKey() const;
  std::expected<std::string,SubscriptionSeedError> validateMetainfo(std::string) const;
  std::expected<std::string,SubscriptionSeedError> openMetainfo(std::string_view wire) const;
  std::expected<std::string,SubscriptionSeedError> verifyPayload(std::string_view payload,bool anonymous) const;
  bool operator==(const DiscoveredSubscriptionPublication&) const noexcept;
private:
  explicit DiscoveredSubscriptionPublication(std::array<char,10> shortId,SignedSubscriptionPresence presence);
  std::array<char,10> shortId_;
  SignedSubscriptionPresence presence_;
};
std::expected<SubscriptionAssociationKey,SubscriptionSeedError> subscriptionAssociationKey(const core::TorrentHash&);
std::expected<std::array<char,20>,SubscriptionSeedError> subscriptionAssociationDhtKey(const core::TorrentHash&);
std::expected<std::array<char,14>,SubscriptionSeedError> encodeSubscriptionAssociationHint(const SubscriptionAssociationHint&) noexcept;
std::expected<SubscriptionAssociationHint,SubscriptionSeedError> decodeSubscriptionAssociationHint(std::string_view) noexcept;
// Relay only recognised subscription records from a matching mixed-I2P replica.
std::expected<std::array<char,20>,SubscriptionSeedError> subscriptionBridgeDhtKey(
    std::string_view applicationKey,std::string_view wire);

struct SubscriptionSeed {
  std::string fileName, metainfo;
  std::array<char,20> publicationHash{}, lookupKey{};
  bool anonymous=false;
  std::optional<SignedSubscriptionPresence> presence;
};

// The persisted row and body must agree before this can provide metadata for
// a seed. The returned hash is the SHA-1 of signed details, as on Java's wire.
std::expected<SubscriptionSeed,SubscriptionSeedError> makeSubscriptionSeed(
    const core::Node& storedSubscription,std::string vuzeBytes,std::int64_t creationSeconds);
std::expected<std::string,SubscriptionSeedError> subscriptionSeedDdbResponse(const SubscriptionSeed&);
std::expected<std::string,SubscriptionSeedError> openSubscriptionSeedDdbResponse(
    std::string_view wire,const SignedSubscriptionPresence& expected);
std::expected<std::string,SubscriptionSeedError> validateSubscriptionSeedMetainfo(
    std::string metainfo,const SignedSubscriptionPresence& expected);
std::expected<std::string,SubscriptionSeedError> encodeSubscriptionPresence(const SignedSubscriptionPresence&,
    std::int64_t publicationNonce);
std::expected<SignedSubscriptionPresence,SubscriptionSeedError> verifySubscriptionPresence(
    std::string_view wire,std::string_view expectedPublicKey,std::uint32_t expectedVersion);
// Recheck the downloaded Vuze file under the pinned key and route before
// passing it to a registry transaction.
std::expected<void,SubscriptionSeedError> validateSubscriptionSeedPayload(std::string_view,
    const SignedSubscriptionPresence&,std::string_view expectedPublicKey,bool anonymous);
// An association supplies an ID and version, while the full public key is
// carried by the downloaded body. Return that key only after checking the
// routing hint, publication signature and body signature together.
std::expected<std::string,SubscriptionSeedError> verifyDiscoveredSubscriptionPayload(std::string_view payload,
    const SubscriptionAssociationHint&,std::string_view publication,bool anonymous);
} // namespace biglybtc::search
