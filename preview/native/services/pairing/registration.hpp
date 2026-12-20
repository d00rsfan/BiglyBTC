// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <chrono>
#include <optional>
#include <openssl/types.h>
#include <span>

namespace biglybtc::pairing {

enum class Operation { Allocate, Update, Disable };

struct RegistrationRequest {
  Operation operation;
  QByteArray accessCode;
  quint16 httpPort = 0;
};

struct SignedRegistration {
  QByteArray request;
  QByteArray signature;
};

// The caller owns the profile identity and any transport. No unsigned fallback.
std::optional<SignedRegistration> signRegistration(const RegistrationRequest&,
    std::span<const unsigned char, 20> secureId, EVP_PKEY* identity);

struct RegistrationReply {
  QByteArray accessCode;
  std::optional<std::chrono::seconds> minimum, maximum;
};

std::optional<RegistrationReply> parseRegistrationReply(Operation, QByteArrayView);

} // namespace biglybtc::pairing
