// SPDX-License-Identifier: GPL-2.0-or-later
#include "srp_verifier.hpp"

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <algorithm>
#include <memory>
#include <utility>

namespace biglybtc::pairing {
namespace {
constexpr std::string_view IdentityPrefix = "vuze:";
constexpr int GroupBytes = 384;
using Integer = std::unique_ptr<BIGNUM, decltype(&BN_clear_free)>;
using Context = std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)>;
using Hash = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

struct Digest : std::array<unsigned char, 32> {
  ~Digest() { OPENSSL_cleanse(data(), size()); }
};

bool finishHash(const Hash& hash, Digest& output) {
  unsigned int written = 0;
  return EVP_DigestFinal_ex(hash.get(), output.data(), &written) == 1 && written == output.size();
}

Integer positiveInteger(std::span<const unsigned char> encoded) {
  Integer result(nullptr, BN_clear_free);
  if (encoded.empty() || encoded.size() > GroupBytes + 1 || (encoded.front() & 0x80)) { return result; }
  if (encoded.front() == 0) {
    if (encoded.size() < 2 || !(encoded[1] & 0x80)) { return result; }
    encoded = encoded.subspan(1);
  }
  result.reset(BN_bin2bn(encoded.data(), static_cast<int>(encoded.size()), nullptr));
  return result;
}

bool validGroupValue(const Integer& modulus, const Integer& number) {
  return modulus && number && BN_cmp(number.get(), BN_value_one()) > 0 &&
      BN_cmp(number.get(), modulus.get()) < 0;
}

std::vector<unsigned char> javaPositiveBytes(const BIGNUM& number) {
  const auto length = BN_num_bytes(&number);
  const auto sign = BN_num_bits(&number) % 8 == 0 ? 1 : 0;
  std::vector<unsigned char> encoded(static_cast<std::size_t>(length + sign));
  if (BN_bn2bin(&number, encoded.data() + sign) != length) { return {}; }
  return encoded;
}

Integer paddedHash(const BIGNUM& first, const BIGNUM& second) {
  std::array<unsigned char, GroupBytes * 2> bytes{};
  Digest digest{};
  unsigned int size = 0;
  if (BN_bn2binpad(&first, bytes.data(), GroupBytes) != GroupBytes ||
      BN_bn2binpad(&second, bytes.data() + GroupBytes, GroupBytes) != GroupBytes ||
      EVP_Digest(bytes.data(), bytes.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1 ||
      size != digest.size()) { return Integer(nullptr, BN_clear_free); }
  return Integer(BN_bin2bn(digest.data(), static_cast<int>(digest.size()), nullptr), BN_clear_free);
}
} // namespace

std::optional<std::vector<unsigned char>> deriveSrpVerifier(
    const SrpSalt& salt, std::string_view passwordUtf8) {
  if (passwordUtf8.empty()) { return {}; }
  const Hash hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  Digest identityDigest{}, exponentDigest{};
  if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1 ||
      EVP_DigestUpdate(hash.get(), IdentityPrefix.data(), IdentityPrefix.size()) != 1 ||
      EVP_DigestUpdate(hash.get(), passwordUtf8.data(), passwordUtf8.size()) != 1 ||
      !finishHash(hash, identityDigest) ||
      EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1 ||
      EVP_DigestUpdate(hash.get(), salt.data(), salt.size()) != 1 ||
      EVP_DigestUpdate(hash.get(), identityDigest.data(), identityDigest.size()) != 1 ||
      !finishHash(hash, exponentDigest)) { return {}; }

  const Context context(BN_CTX_secure_new(), BN_CTX_free);
  const Integer modulus(BN_get_rfc3526_prime_3072(nullptr), BN_clear_free);
  const Integer generator(BN_new(), BN_clear_free);
  const Integer exponent(BN_bin2bn(exponentDigest.data(), static_cast<int>(exponentDigest.size()), nullptr),
      BN_clear_free);
  const Integer verifier(BN_new(), BN_clear_free);
  if (!context || !modulus || !generator || !exponent || !verifier || BN_is_zero(exponent.get()) ||
      BN_set_word(generator.get(), 5) != 1 ||
      BN_mod_exp_mont_consttime(verifier.get(), generator.get(), exponent.get(), modulus.get(),
          context.get(), nullptr) != 1) { return {}; }
  auto encoded = javaPositiveBytes(*verifier);
  if (encoded.empty()) { return {}; }
  return encoded;
}

std::optional<SrpCredentials> createSrpCredentials(std::string_view passwordUtf8) {
  SrpSalt salt{};
  if (passwordUtf8.empty() || RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1) { return {}; }
  auto verifier = deriveSrpVerifier(salt, passwordUtf8);
  if (!verifier) { return {}; }
  return SrpCredentials{salt, std::move(*verifier)};
}

bool validSrpVerifier(std::span<const unsigned char> encoded) {
  const Integer modulus(BN_get_rfc3526_prime_3072(nullptr), BN_clear_free);
  return validGroupValue(modulus, positiveInteger(encoded));
}

struct SrpServerSession::State {
  Context context{BN_CTX_secure_new(), BN_CTX_free};
  Integer modulus{BN_get_rfc3526_prime_3072(nullptr), BN_clear_free};
  Integer verifier{nullptr, BN_clear_free};
  Integer exponent{BN_secure_new(), BN_clear_free};
  Integer publicNumber{BN_new(), BN_clear_free};
  std::vector<unsigned char> publicBytes;
};

SrpServerSession::SrpServerSession(std::unique_ptr<State> state) : state_(std::move(state)) {}
SrpServerSession::~SrpServerSession() = default;

std::unique_ptr<SrpServerSession> SrpServerSession::start(std::span<const unsigned char> verifier) {
  auto state = std::make_unique<State>();
  state->verifier = positiveInteger(verifier);
  if (!state->context || !state->exponent || !state->publicNumber ||
      !validGroupValue(state->modulus, state->verifier)) { return {}; }

  const Integer generator(BN_new(), BN_clear_free);
  const Integer term(BN_new(), BN_clear_free);
  const Integer power(BN_new(), BN_clear_free);
  if (!generator || !term || !power || BN_set_word(generator.get(), 5) != 1) { return {}; }
  const auto multiplier = paddedHash(*state->modulus, *generator);
  if (!multiplier || BN_priv_rand_range(state->exponent.get(), state->modulus.get()) != 1 ||
      BN_num_bits(state->exponent.get()) < 256 ||
      BN_mod_exp_mont_consttime(power.get(), generator.get(), state->exponent.get(),
          state->modulus.get(), state->context.get(), nullptr) != 1 ||
      BN_mod_mul(term.get(), multiplier.get(), state->verifier.get(),
          state->modulus.get(), state->context.get()) != 1 ||
      BN_mod_add(state->publicNumber.get(), power.get(), term.get(),
          state->modulus.get(), state->context.get()) != 1 ||
      !validGroupValue(state->modulus, state->publicNumber)) { return {}; }
  state->publicBytes = javaPositiveBytes(*state->publicNumber);
  if (state->publicBytes.empty()) { return {}; }
  return std::unique_ptr<SrpServerSession>(new SrpServerSession(std::move(state)));
}

std::span<const unsigned char> SrpServerSession::publicValue() const {
  return state_ ? std::span<const unsigned char>(state_->publicBytes) : std::span<const unsigned char>{};
}

std::optional<LegacyPairingKey> SrpServerSession::finish(std::span<const unsigned char> clientValue) {
  auto state = std::move(state_);
  if (!state) { return {}; }
  const auto publicClient = positiveInteger(clientValue);
  if (!validGroupValue(state->modulus, publicClient)) { return {}; }
  const auto scrambling = paddedHash(*publicClient, *state->publicNumber);
  const Integer base(BN_secure_new(), BN_clear_free);
  const Integer encodedSecret(BN_secure_new(), BN_clear_free);
  if (!scrambling || BN_is_zero(scrambling.get()) || !base || !encodedSecret ||
      BN_mod_exp_mont_consttime(base.get(), state->verifier.get(), scrambling.get(),
          state->modulus.get(), state->context.get(), nullptr) != 1 ||
      BN_mod_mul(base.get(), base.get(), publicClient.get(), state->modulus.get(), state->context.get()) != 1 ||
      BN_mod_exp_mont_consttime(encodedSecret.get(), base.get(), state->exponent.get(),
          state->modulus.get(), state->context.get(), nullptr) != 1) { return {}; }
  auto secret = javaPositiveBytes(*encodedSecret);
  std::optional<LegacyPairingKey> key;
  if (secret.size() >= std::tuple_size_v<LegacyPairingKey>) {
    key.emplace();
    std::copy_n(secret.begin(), key->size(), key->begin());
  }
  if (!secret.empty()) { OPENSSL_cleanse(secret.data(), secret.size()); }
  return key;
}

} // namespace biglybtc::pairing
