// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "registration.hpp"
#include <QNetworkProxy>
#include <QSslConfiguration>
#include <expected>
#include <stop_token>

namespace biglybtc::pairing {

enum class RegistrationError { InvalidRequest, Route, Cancelled, Deadline, Transport, Response };

// No implicit choice of a direct connection. The worker's owner must first
// authorize a route for this profile and supply its installation metadata.
struct RegistrationOptions {
  QNetworkProxy route;
  QString version;
  QString locale;
  std::chrono::milliseconds timeout{30000};
  std::stop_token cancellation{};
  QSslConfiguration tls = QSslConfiguration::defaultConfiguration();
};

// Dedicated worker only. No retries, profile changes or listener creation.
std::expected<RegistrationReply, RegistrationError> sendRegistration(const RegistrationRequest&,
    std::span<const unsigned char, 20> secureId, EVP_PKEY* identity, const RegistrationOptions&);

} // namespace biglybtc::pairing
