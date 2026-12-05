// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_media_controls.hpp"

#include "ffmpeg_process.hpp"
#include "generic_renderer_profiles.hpp"
#include "library_window.hpp"
#include "media_device_description.hpp"
#include "session_bridge.hpp"
#ifdef BIGLYBTC_EMBEDDED_MEDIA
#include "embedded_media_player.hpp"
#endif

#include <QDialog>
#include <QDialogButtonBox>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QPointer>
#include <QVBoxLayout>

namespace biglybtc::app {
namespace {

std::optional<media::GenericRendererProfile> rendererProfile(ui::MediaRendererEncoding encoding) {
  switch (encoding) {
    case ui::MediaRendererEncoding::Mp4_480p: return media::GenericRendererProfile::H264_480p;
    case ui::MediaRendererEncoding::Mp4_720p: return media::GenericRendererProfile::H264_720p;
    case ui::MediaRendererEncoding::Mp4_1080p: return media::GenericRendererProfile::H264_1080p;
    default: return std::nullopt;
  }
}

QString describeMedia(const QJsonArray& tracks, bool sampled) {
  QString description = sampled ? QObject::tr("Information from verified portions of the file.") : QString{};
  for (const auto& value : tracks) {
    const auto track = value.toObject();
    const auto type = track.value(QStringLiteral("@type")).toString();
    if (type.isEmpty()) { continue; }
    if (!description.isEmpty()) { description += QStringLiteral("\n\n"); }
    description += type;
    // Display media properties, omitting paths and timestamps for the temporary sample.
    const auto append = [&](const char* key, const QString& label, const QString& unit = {}) {
      const auto field = track.value(QString::fromLatin1(key)).toString();
      if (!field.isEmpty()) { description += QStringLiteral("\n%1: %2%3").arg(label, field, unit); }
    };
    append("Format", QObject::tr("Format"));
    append("Format_Profile", QObject::tr("Profile"));
    if (!sampled) { append("Duration", QObject::tr("Duration"), QObject::tr(" s")); }
    append("Width", QObject::tr("Width"), QObject::tr(" pixels"));
    append("Height", QObject::tr("Height"), QObject::tr(" pixels"));
    append("DisplayAspectRatio", QObject::tr("Display aspect ratio"));
    if (!sampled) {
      append("FrameRate", QObject::tr("Frame rate"), QObject::tr(" fps"));
      append("BitRate", QObject::tr("Bit rate"), QObject::tr(" bit/s"));
    }
    append("SamplingRate", QObject::tr("Sample rate"), QObject::tr(" Hz"));
    append("Channels", QObject::tr("Channels"));
    append("BitDepth", QObject::tr("Bit depth"), QObject::tr(" bits"));
    append("Language", QObject::tr("Language"));
  }
  return description;
}

void bindMediaAnalysis(ui::LibraryWindow& window, SessionBridge& bridge, LocalMediaProgram program) {
  window.setMediaAnalysisAvailable(true);
  QObject::connect(&window, &ui::LibraryWindow::mediaAnalysisRequested, &bridge,
      [&window, &bridge, program = std::move(program), active = QPointer<QDialog>{},
          activeTarget = ui::Target{}, activeFile = -1](ui::Target target, int file) mutable {
    if (active && active->isVisible()) {
      if (target == activeTarget && file == activeFile) {
        active->raise();
        active->activateWindow();
        return;
      }
      active->close();
    }
    activeTarget = target;
    activeFile = file;
    const auto request = bridge.analyzeMediaFile(std::move(target), static_cast<std::size_t>(file), program);
    if (!request) {
      window.setMessage(QObject::tr("Could not start media analysis."));
      return;
    }
    active = new QDialog(&window);
    auto* dialog = active.data();
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(QStringLiteral("media-information"));
    dialog->setWindowTitle(QObject::tr("Media Information"));
    dialog->resize(500, 400);
    auto* layout = new QVBoxLayout(dialog);
    auto* report = new QPlainTextEdit(dialog);
    report->setObjectName(QStringLiteral("media-information-report"));
    report->setReadOnly(true);
    report->setPlainText(QObject::tr("Analyzing verified media data…"));
    layout->addWidget(report);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    QObject::connect(dialog, &QDialog::finished, &bridge, [&bridge, request] { bridge.cancelMediaAnalysis(request); });
    QObject::connect(dialog, &QObject::destroyed, &bridge, [&bridge, request] { bridge.cancelMediaAnalysis(request); });
    QObject::connect(&bridge, &SessionBridge::sessionClosed, dialog, &QDialog::close);
    QObject::connect(&bridge, &SessionBridge::sessionClosedWithoutCheckpoint, dialog, &QDialog::close);
    QObject::connect(&bridge, &SessionBridge::mediaAnalysisCancelled, dialog, [dialog, request](quint64 id) {
      if (id == request) { dialog->close(); }
    });
    QObject::connect(&bridge, &SessionBridge::mediaAnalysisReady, dialog,
        [dialog, report, request](quint64 id, const QString& title, const QJsonArray& tracks,
            bool sampled, const QString& failure) {
      if (id != request) { return; }
      if (!title.isEmpty()) { dialog->setWindowTitle(QObject::tr("Media Information — %1").arg(title)); }
      report->setPlainText(failure.isEmpty() ? describeMedia(tracks, sampled) : failure);
    });
    dialog->show();
  });
}

} // namespace

void bindLocalMediaControls(ui::LibraryWindow& window, SessionBridge& bridge,
    std::optional<LocalMediaInterface> network, std::optional<LocalMediaFfmpeg> ffmpeg,
    std::optional<LocalMediaProgram> mediaInfo) {
  if (mediaAnalysisSupported && mediaInfo) { bindMediaAnalysis(window, bridge, *mediaInfo); }
  else { mediaInfo.reset(); }
  std::shared_ptr<media::FfmpegJob> mp4;
  if (network && ffmpeg) {
    mp4 = std::make_shared<media::FfmpegJob>();
    mp4->program = {std::move(ffmpeg->executable), std::move(ffmpeg->sha256)};
    mp4->output = media::FfmpegContainer::Mp4;
    mp4->timeout = media::FfmpegTimeout::Inactivity;
  }
  window.setLocalMediaNetwork(network.has_value(), bool(mp4));
  using Window = ui::LibraryWindow;
#ifdef BIGLYBTC_EMBEDDED_MEDIA
  window.setEmbeddedMediaAvailable(true);
  auto* player = new EmbeddedMediaPlayer(&window);
  QObject::connect(player, &EmbeddedMediaPlayer::playbackStopped, &bridge, &SessionBridge::stopEmbeddedMediaRequest);
  QObject::connect(player, &EmbeddedMediaPlayer::playbackClosed, &bridge, &SessionBridge::stopEmbeddedMedia);
  QObject::connect(&bridge, &SessionBridge::embeddedMediaStopped, player, &EmbeddedMediaPlayer::revoke);
  QObject::connect(player, &EmbeddedMediaPlayer::playbackPrepared, &bridge, [&bridge, player](quint64 request) {
    if (bridge.activateEmbeddedMedia(request)) { player->activate(request); }
    else { player->discard(request); }
  });
  QObject::connect(player, &EmbeddedMediaPlayer::playbackRejected, &window, [owner = QPointer(&bridge), &window](quint64 request) {
    if (owner) { owner->stopEmbeddedMediaRequest(request); }
    window.setMessage(Window::tr("Could not read or decode the selected media file."));
  });
  QObject::connect(&bridge, &SessionBridge::sessionClosed, player, &EmbeddedMediaPlayer::close);
  QObject::connect(&bridge, &SessionBridge::sessionClosedWithoutCheckpoint, player, &EmbeddedMediaPlayer::close);
  QObject::connect(&window, &Window::embeddedMediaRequested, player,
      [owner = QPointer(&bridge), view = QPointer(&window)](ui::Target target, int file) {
    if (!owner || !view) { return; }
    if (!owner->playEmbeddedMedia(std::move(target), static_cast<std::size_t>(file)) && view) {
      view->setMessage(Window::tr("Wait for the current operation before starting playback."));
    }
  });
  QObject::connect(&bridge, &SessionBridge::embeddedMediaReady, player,
      [owner = QPointer(&bridge), view = QPointer(&window), player](const QUrl& source, const QString& title, quint64 request) {
    if (player->start(source, title, request)) { return; }
    if (owner) { owner->stopEmbeddedMediaRequest(request); }
    if (view) { view->setMessage(Window::tr("Could not start the embedded media player.")); }
  });
#endif
  QObject::connect(&bridge, &SessionBridge::mediaRenderersReady, &window, &Window::setMediaRenderers);
  QObject::connect(&bridge, &SessionBridge::mediaPlaybackReady, &window, &Window::setMediaPlayback);
  QObject::connect(&window, &Window::findMediaRenderersRequested, &bridge, &SessionBridge::findLocalMediaRenderers);
  QObject::connect(&window, &Window::stopMediaPlaybackRequested, &bridge, &SessionBridge::stopLocalMediaPlayback);
  QObject::connect(&window, &Window::playMediaOnRendererRequested, &bridge,
      [&window, &bridge, mp4 = std::move(mp4), mediaInfo = std::move(mediaInfo)](
          ui::Target target, int file, QUuid renderer, ui::MediaRendererEncoding encoding) {
    using Encoding = ui::MediaRendererEncoding;
    std::shared_ptr<const media::FfmpegJob> job;
    if (encoding != Encoding::Original) {
      if (!mp4) { return; }
      std::expected<media::FfmpegJob, QString> selected = *mp4;
      if (const auto profile = rendererProfile(encoding)) {
        selected = media::genericRendererJob(mp4->program, *profile);
      } else if (encoding == Encoding::Mpeg2_720p || encoding == Encoding::Mpeg2_1080p) {
        selected = media::mpeg2RendererJob(mp4->program, encoding == Encoding::Mpeg2_720p
            ? media::Mpeg2RendererProfile::Mpeg2_720p : media::Mpeg2RendererProfile::Mpeg2_1080p);
      }
      if (!selected) {
        window.setMessage(selected.error());
        return;
      }
      selected->fragmentMp4 = encoding == Encoding::Mp4Stream;
      job = std::make_shared<media::FfmpegJob>(std::move(*selected));
    }
    const auto analyzer = job && (job->h264Profile || job->mpeg2) ? mediaInfo : std::nullopt;
    bridge.playLocalMediaOnRenderer(std::move(target), static_cast<std::size_t>(file), renderer, std::move(job), analyzer);
  });
  QObject::connect(&bridge, &SessionBridge::localMediaReady, &window, &Window::setLocalMedia);
  QObject::connect(&window, &Window::localMediaRequested, &bridge,
      [owner = QPointer(&bridge), view = QPointer(&window), network = std::move(network)](bool running) {
    if (!owner || !view) { return; }
    const bool accepted = running
        ? owner->startLocalMedia({{}, QStringLiteral("BiglyBTC")}, 0, network.has_value(), network)
        : owner->stopLocalMedia();
    if (!accepted && view) {
      view->setMessage(Window::tr("Wait for the current operation before changing the media server."));
    }
  });
  QObject::connect(&window, &Window::localMediaFileRequested, &bridge,
      [owner = QPointer(&bridge), view = QPointer(&window)](ui::Target target, int file) {
    if (owner && view && !owner->publishLocalMediaFile(std::move(target), static_cast<std::size_t>(file)) && view) {
      view->setMessage(Window::tr("Wait for the current operation before publishing a media file."));
    }
  });
}

} // namespace biglybtc::app
