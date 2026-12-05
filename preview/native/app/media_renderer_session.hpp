// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "media_content_server.hpp"
#include "media_renderer_discovery.hpp"
#include "media_renderer_presentation.hpp"
#include "media_renderer_transport.hpp"
#include "torrent_media_info.hpp"
#include "torrent_transcode.hpp"

namespace biglybtc::app {

class MediaRendererSession final {
public:
  MediaRendererSession(media::MediaContentServer& server, std::weak_ptr<engine::PersistentSession> engine)
      : server_(server), engine_(std::move(engine)) {}
  ~MediaRendererSession();
  bool find();
  std::optional<ui::MediaRenderers> takeCatalogue();
  std::expected<void, QString> play(const QUuid&, const media::MediaContentRoutes::Selection&,
      const media::FfmpegJob* conversion = nullptr, const media::MediaProgram* analyzer = nullptr);
  void retainPublication(const media::MediaContentRoutes::Selection&);
  bool stop();
  std::optional<ui::MediaPlaybackState> takeState();
  const QString& failure() const { return failure_; }

private:
  struct Analysis {
    media::FfmpegJob job;
    std::optional<media::TorrentMediaInfo::Result> result;
    std::unique_ptr<media::TorrentMediaInfo> process;
  };

  struct Playback {
    media::MediaContentRoutes::Selection file;
    std::unique_ptr<media::MediaRendererTransport> transport;
    bool temporary = false;
    std::shared_ptr<media::TorrentTranscode> conversion;
    QByteArray url;
    bool cancelling = false;
    bool progressive = false;
    QHostAddress rendererPeer{};
    std::unique_ptr<Analysis> analysis{};
    std::unique_ptr<media::MediaContentServer> rangeListener{};
  };

  std::expected<void, QString> startConversion(const media::FfmpegJob&);
  ui::MediaPlaybackState fail(QString);
  bool startRenderer(media::MediaRendererResource);
  QByteArray currentResource() const;
  void retire();
  media::MediaContentServer& server_;
  std::weak_ptr<engine::PersistentSession> engine_;
  media::MediaRendererDiscovery discovery_;
  std::optional<std::chrono::steady_clock::time_point> expires_;
  ui::MediaRenderers catalogue_;
  std::uint64_t namesRevision_ = 0;
  bool scanning_ = false;
  std::optional<Playback> playback_;
  ui::MediaPlaybackState state_ = ui::MediaPlaybackState::Idle;
  QString failure_;
};

} // namespace biglybtc::app
