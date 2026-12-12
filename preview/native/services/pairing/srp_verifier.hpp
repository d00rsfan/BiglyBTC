// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace biglybtc::pairing {

using SrpSalt = std::array<unsigned char, 16>;

struct SrpCredentials {
  SrpSalt salt;
  // Original Java BigInteger.toByteArray encoding, including a sign byte
  // for positive values whose first magnitude byte has its high bit set.
  std::vector<unsigned char> verifier;
  bool operator==(const SrpCredentials&) const = default;
};

std::optional<SrpCredentials> createSrpCredentials(std::string_view passwordUtf8);
std::optional<std::vector<unsigned char>> deriveSrpVerifier(
    const SrpSalt&, std::string_view passwordUtf8);
bool validSrpVerifier(std::span<const unsigned char> encoded);

using LegacyPairingKey = std::array<unsigned char, 16>;

class SrpServerSession final {
public:
  static std::unique_ptr<SrpServerSession> start(std::span<const unsigned char> verifier);
  ~SrpServerSession();

  std::span<const unsigned char> publicValue() const;
  // Consumes the private challenge. The caller must authenticate the request
  // that uses the derived key before it grants access to a paired service.
  std::optional<LegacyPairingKey> finish(std::span<const unsigned char> clientValue);

private:
  struct State;
  explicit SrpServerSession(std::unique_ptr<State>);
  std::unique_ptr<State> state_;
};

} // namespace biglybtc::pairing
