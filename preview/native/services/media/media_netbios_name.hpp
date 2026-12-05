// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "media_lan_endpoint.hpp"

#include <QString>
#include <QTimer>
#include <QUdpSocket>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>

namespace biglybtc::media {

QByteArray makeNetbiosNameQuery(std::uint16_t transaction);
std::optional<QString> decodeNetbiosName(QByteArrayView response, std::uint16_t transaction);

// Query one observed peer at a time on an explicitly selected local interface.
// An empty cached string records a negative response or timeout.
class MediaNetbiosName final : public QObject {
public:
  static constexpr std::uint16_t nameServicePort = 137;
  explicit MediaNetbiosName(MediaLanEndpoint endpoint, QObject* parent = nullptr);
  bool observeMediaClient(const QHostAddress& peer, QByteArrayView userAgent, std::uint16_t port = nameServicePort);
  bool request(const QHostAddress& peer, std::uint16_t port, std::chrono::milliseconds timeout);
  std::optional<QString> name(const QHostAddress& peer, std::uint16_t port = nameServicePort) const;
  std::uint64_t revision();
  void clear();

private:
  using Clock = std::chrono::steady_clock;
  using Peer = std::pair<quint32, std::uint16_t>;
  struct Query {
    Peer peer;
    std::chrono::milliseconds timeout;
  };
  struct Entry {
    QString name;
    Clock::time_point expires;
  };

  void startNext();
  void accept();
  void settle(QString);
  void remember(Peer, QString);

  const MediaLanEndpoint endpoint_;
  QUdpSocket socket_;
  QTimer timer_;
  std::optional<Peer> active_;
  std::deque<Query> pending_;
  std::uint16_t transaction_ = 0;
  std::uint64_t revision_ = 0;
  std::map<Peer, Entry> results_;
};

} // namespace biglybtc::media
