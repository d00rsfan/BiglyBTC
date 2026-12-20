// SPDX-License-Identifier: GPL-2.0-or-later
#include "registration.hpp"
#include "pairing_base32.hpp"
#include "biglybtc/bencode.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>

namespace biglybtc::pairing {
namespace {
bool validCode(QByteArrayView code) {
  return code.size() <= 32 && std::ranges::all_of(code, [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
  });
}

QByteArray field(const QByteArray& bytes) {
  return QByteArray::number(bytes.size()) + ':' + bytes;
}
} // namespace

std::optional<SignedRegistration> signRegistration(const RegistrationRequest& input,
    std::span<const unsigned char, 20> secureId, EVP_PKEY* identity) {
  const bool allocate = input.operation == Operation::Allocate;
  const bool publish = input.operation == Operation::Update;
  if ((!allocate && !publish && input.operation != Operation::Disable) ||
      !validCode(input.accessCode) || (!allocate && input.accessCode.isEmpty()) ||
      publish != (input.httpPort != 0) || !identity || !EVP_PKEY_is_a(identity, "EC")) { return {}; }

  // PairingManagerImpl.sendRequest signs the ASCII Base32 text, including
  // the profile's public point inside the canonical bencoded dictionary.
  std::array<char, 64> group{};
  // Always encode the uncompressed SEC1 point, regardless of the profile
  // key's export settings. Do not change the caller's key.
  std::array<unsigned char, 49> point{4};
  const auto coordinate = [&](const char* name, unsigned char* output) {
    BIGNUM* raw = nullptr;
    if (EVP_PKEY_get_bn_param(identity, name, &raw) != 1) { return false; }
    std::unique_ptr<BIGNUM, decltype(&BN_free)> number(raw, BN_free);
    return BN_bn2binpad(number.get(), output, 24) == 24;
  };
  std::size_t length = 0;
  if (EVP_PKEY_get_group_name(identity, group.data(), group.size(), &length) != 1 ||
      std::string_view(group.data(), length) != "prime192v2" ||
      !coordinate(OSSL_PKEY_PARAM_EC_PUB_X, point.data() + 1) ||
      !coordinate(OSSL_PKEY_PARAM_EC_PUB_Y, point.data() + 25)) { return {}; }

  std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> check(
      EVP_PKEY_CTX_new_from_pkey(nullptr, identity, nullptr), EVP_PKEY_CTX_free);
  if (!check || EVP_PKEY_pairwise_check(check.get()) != 1) { return {}; }

  QByteArray bytes = "d3:reqd5:_azid" + field(detail::base32(secureId));
  if (!allocate) { bytes += publish ? "8:_enabledi1e" : "8:_enabledi0e"; }
  bytes += "3:_pk" + field(detail::base32(point)) + "2:ac" + field(input.accessCode);
  if (allocate) {
    bytes += "2:qri1e";
  } else {
    bytes += "1:sl";
    if (publish) {
      bytes += "d4:port" + field(QByteArray::number(input.httpPort)) + "8:protocol4:HTTP3:sid7:xmwebuie";
    }
    bytes += 'e';
  }
  bytes += "ee";
  auto request = detail::base32(detail::octets(bytes));
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  std::array<unsigned char, 64> signature{};
  length = signature.size();
  if (!context || EVP_DigestSignInit(context.get(), nullptr, EVP_sha1(), nullptr, identity) != 1 ||
      EVP_DigestSign(context.get(), signature.data(), &length,
          detail::octets(request).data(), request.size()) != 1 || !length || length > signature.size()) { return {}; }
  return SignedRegistration{std::move(request), detail::base32(std::span(signature).first(length))};
}

std::optional<RegistrationReply> parseRegistrationReply(Operation operation, QByteArrayView bytes) {
  if (bytes.empty() || bytes.size() > 1024 * 1024) { return {}; }
  const auto reply = core::Document::parse(bytes.toByteArray().toStdString(), {1024 * 1024, 1024 * 1024, 4096, 16});
  if (!reply || reply->find("error")) { return {}; }
  const auto* payload = reply->find("rep");
  if (!payload || payload->type != core::Node::Type::Dictionary) { return {}; }
  RegistrationReply result;
  if (operation == Operation::Allocate) {
    const auto* code = payload->find("ac");
    if (!code || code->type != core::Node::Type::Bytes || code->bytes.empty() || code->bytes.size() > 32) { return {}; }
    result.accessCode = QByteArray(code->bytes.data(), code->bytes.size());
    if (!validCode(result.accessCode)) { return {}; }
  } else if (operation != Operation::Update && operation != Operation::Disable) { return {}; }
  const auto interval = [&](std::string_view key, std::optional<std::chrono::seconds>& out) {
    const auto* value = reply->find(key);
    if (!value) { return true; }
    if (value->type != core::Node::Type::Integer || value->integer <= 0 ||
        value->integer > std::numeric_limits<int>::max() / 1000) { return false; }
    out = std::chrono::seconds(value->integer);
    return true;
  };
  if (!interval("min_secs", result.minimum) || !interval("max_secs", result.maximum) ||
      (result.minimum && result.maximum && *result.minimum > *result.maximum)) { return {}; }
  return result;
}
} // namespace biglybtc::pairing
