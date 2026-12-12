// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "srp_verifier.hpp"
#include <QByteArray>
#include <QByteArrayView>
#include <chrono>
#include <functional>
#include <map>

namespace biglybtc::pairing {

struct TunnelCredentials {
  QByteArray accessCode;
  SrpCredentials srp;
  bool operator==(const TunnelCredentials&) const = default;
};

struct TunnelReply {
  int status;
  QByteArray body{};
  bool encrypted = false;
  std::function<void()> commit{};
};

// Owned by the authenticated loopback RPC listener. It has no socket or
// authority to invoke a service other than the supplied local dispatcher.
class LocalTunnel final {
public:
  using Time = std::chrono::steady_clock::time_point;
  using Dispatch = std::function<TunnelReply(QByteArrayView)>;

  LocalTunnel();
  ~LocalTunnel();
  void configure(std::optional<TunnelCredentials>);
  TunnelReply request(QByteArrayView method, QByteArrayView target, QByteArrayView body,
      quint16 port, Time now, const Dispatch&);

private:
  struct Entry;
  std::optional<TunnelCredentials> credentials_;
  std::map<QByteArray, std::shared_ptr<Entry>> entries_;
};

} // namespace biglybtc::pairing
