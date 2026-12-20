// SPDX-License-Identifier: GPL-2.0-or-later
#include "registration.hpp"
#include "pairing_base32.hpp"

#include <QString>
#include <array>
#include <iostream>
#include <memory>
#include <openssl/core_names.h>
#include <openssl/evp.h>

using namespace biglybtc::pairing;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
  const bool emitFixtures = argc == 2 && std::string_view(argv[1]) == "--java-fixtures";
  const auto generate = [](const char* curve) {
    return std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>(
        EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", curve), EVP_PKEY_free);
  };
  auto identity = generate("prime192v2");
  auto other = generate("prime256v1");
  std::array<unsigned char, 20> id{};
  id.fill(33);
  std::array<unsigned char, 49> point{};
  std::size_t size = 0;
  if (!identity || !other || EVP_PKEY_get_octet_string_param(identity.get(), OSSL_PKEY_PARAM_PUB_KEY,
      point.data(), point.size(), &size) != 1 || size != point.size()) { return 1; }
  const RegistrationRequest allocate{Operation::Allocate, {}};
  const RegistrationRequest update{Operation::Update, "OWNED01", 9091};
  const RegistrationRequest disable{Operation::Disable, "OWNED01"};
  for (const auto& input : {allocate, update, disable}) {
    const auto result = signRegistration(input, id, identity.get());
    if (!result) { return 2; }
    const auto signature = detail::parseBase32(QString::fromLatin1(result->signature), 64);
    const auto bytes = detail::parseBase32(QString::fromLatin1(result->request), 1024);
    if (!signature || !bytes) { return 3; }
    QByteArray expected = "d3:reqd5:_azid32:EEQSCIJBEEQSCIJBEEQSCIJBEEQSCIJB";
    if (input.operation != Operation::Allocate) {
      expected += input.operation == Operation::Update ? "8:_enabledi1e" : "8:_enabledi0e";
    }
    expected += "3:_pk79:" + detail::base32(point);
    switch (input.operation) {
      case Operation::Allocate: expected += "2:ac0:2:qri1eee"; break;
      case Operation::Update: expected += "2:ac7:OWNED011:sld4:port4:90918:protocol4:HTTP3:sid7:xmwebuieeee"; break;
      case Operation::Disable: expected += "2:ac7:OWNED011:sleee"; break;
    }
    if (*bytes != expected) { return 4; }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestVerifyInit(context.get(), nullptr, EVP_sha1(), nullptr, identity.get()) != 1 ||
        EVP_DigestVerify(context.get(), detail::octets(*signature).data(), signature->size(),
            detail::octets(result->request).data(), result->request.size()) != 1) { return 5; }
    if (emitFixtures) { std::cout << result->request.constData() << ' ' << result->signature.constData() << '\n'; }
  }
  if (signRegistration(allocate, id, nullptr) || signRegistration(allocate, id, other.get()) ||
      signRegistration({Operation::Update, {}, 80}, id, identity.get()) ||
      signRegistration({Operation::Update, "OWNED01"}, id, identity.get()) ||
      signRegistration({Operation::Disable, "OWNED01", 80}, id, identity.get()) ||
      signRegistration({Operation::Allocate, "A&B"}, id, identity.get())) { return 6; }

  const auto canonical = signRegistration(allocate, id, identity.get());
  for (const auto* format : {"compressed", "hybrid"}) {
    if (EVP_PKEY_set_utf8_string_param(identity.get(), OSSL_PKEY_PARAM_EC_POINT_CONVERSION_FORMAT,
        format) != 1) { return 9; }
    const auto signedRequest = signRegistration(allocate, id, identity.get());
    if (!canonical || !signedRequest || signedRequest->request != canonical->request) { return 10; }
    std::array<char, 32> retained{};
    if (EVP_PKEY_get_utf8_string_param(identity.get(), OSSL_PKEY_PARAM_EC_POINT_CONVERSION_FORMAT,
        retained.data(), retained.size(), &size) != 1 || std::string_view(retained.data()) != format) { return 11; }
  }
  auto mismatch = generate("prime192v2");
  if (!mismatch || EVP_PKEY_set1_encoded_public_key(mismatch.get(), point.data(), point.size()) != 1 ||
      signRegistration(allocate, id, mismatch.get())) { return 12; }
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> publicOnly(EVP_PKEY_new(), EVP_PKEY_free);
  if (!publicOnly || EVP_PKEY_copy_parameters(publicOnly.get(), identity.get()) != 1 ||
      EVP_PKEY_set1_encoded_public_key(publicOnly.get(), point.data(), point.size()) != 1 ||
      signRegistration(allocate, id, publicOnly.get())) { return 13; }

  const auto reply = parseRegistrationReply(Operation::Allocate,
      "d8:max_secsi90e8:min_secsi12e3:repd2:ac7:OWNED01ee");
  if (!reply || reply->accessCode != "OWNED01" || reply->minimum != 12s || reply->maximum != 90s ||
      !parseRegistrationReply(Operation::Update, "d3:repdee") ||
      !parseRegistrationReply(Operation::Disable, "d3:repdee")) { return 7; }
  for (const auto* invalid : {"d3:repdee", "d3:repd2:ac0:ee", "d3:repd2:ac3:A&Bee",
      "d3:repd2:ac1:A2:ac1:Bee", "d5:error1:X3:repd2:ac1:Aee",
      "d8:max_secsi1e8:min_secsi2e3:repd2:ac1:Aee", "d8:min_secsi0e3:repd2:ac1:Aee",
      "d8:max_secsi2147484e3:repd2:ac1:Aee", "d3:repd2:ac1:Ae"}) {
    if (parseRegistrationReply(Operation::Allocate, QByteArrayView(invalid))) { return 8; }
  }
  return 0;
}
