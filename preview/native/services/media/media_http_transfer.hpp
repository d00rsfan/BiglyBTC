// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "torrent_http_body.hpp"

#include <QElapsedTimer>
#include <QPointer>
#include <QTcpSocket>
#include <QTimer>
#include <functional>

namespace biglybtc::media {

// Sends a single selected response on an already-connected socket. The HTTP
// request and resource selection belong to the caller; the socket is borrowed.
class MediaHttpTransfer final : public QObject {
public:
  enum class State { Idle, Sending, Sent, Disconnected, TimedOut, Failed };
  using Activity = std::function<void(State)>;

  explicit MediaHttpTransfer(QObject* parent = nullptr);
  ~MediaHttpTransfer() override;
  static constexpr std::uint32_t defaultChunkBytes = 64 * 1024;
  bool start(QTcpSocket&, std::unique_ptr<TorrentHttpBody>, std::chrono::milliseconds writeTimeout,
      std::chrono::milliseconds sourceTimeout = {}, std::uint32_t chunkBytes = defaultChunkBytes,
      Activity = {});
  State state() const { return state_; }

private:
  void pump();
  void terminate(State);

  QPointer<QTcpSocket> socket_;
  std::unique_ptr<TorrentHttpBody> body_;
  QTimer timer_;
  QElapsedTimer lastWrite_;
  std::chrono::milliseconds writeTimeout_{};
  std::chrono::milliseconds sourceTimeout_{};
  std::uint32_t chunkBytes_ = defaultChunkBytes;
  Activity activity_;
  State state_ = State::Idle;
  bool headerSent_ = false;
  bool bodyExhausted_ = false;
};

} // namespace biglybtc::media
