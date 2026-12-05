// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_renderer_session.hpp"
#include "generic_renderer_profiles.hpp"

#include <QCryptographicHash>
#include <QScopeGuard>
#include <algorithm>
#include <thread>

namespace biglybtc::app {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using State = media::MediaRendererTransport::State;

bool ending(State state) {
  return state == State::Stopping || state == State::Completing;
}

QString conversionFailure(const media::TorrentTranscode& conversion) {
  const auto detail = conversion.diagnostics().section(u'\n', 0, 0).left(512);
  if (!detail.isEmpty()) { return detail; }
  if (conversion.state() == media::FfmpegJobState::TimedOut) {
    return QObject::tr("Conversion timed out while preparing media for playback.");
  }
  return QObject::tr("Could not convert the selected media for playback.");
}
} // namespace

MediaRendererSession::~MediaRendererSession() {
  discovery_.cancel();
  if (playback_) {
    try {
      stop();
      const auto deadline = Clock::now() + 600ms;
      while (ending(playback_->transport->state()) && Clock::now() < deadline) {
        server_.poll();
        std::this_thread::sleep_for(5ms);
      }
      retire();
    } catch (...) {
      server_.clearRendererType();
      playback_.reset();
    }
  }
}

bool MediaRendererSession::find() {
  const auto& endpoint = server_.lanEndpoint();
  if (scanning_ || !endpoint || !discovery_.startLan(*endpoint, 2500ms)) { return false; }
  expires_.reset();
  scanning_ = true;
  return true;
}

std::optional<ui::MediaRenderers> MediaRendererSession::takeCatalogue() {
  if (expires_ && Clock::now() >= *expires_) {
    expires_.reset();
    catalogue_.clear();
    discovery_.cancel();
    return catalogue_;
  }
  const bool finishedScan = scanning_ && !discovery_.active();
  if (!finishedScan && !expires_) { return std::nullopt; }
  const auto revision = server_.clientNetworkNameRevision();
  if (!finishedScan && namesRevision_ == revision) { return std::nullopt; }
  namesRevision_ = revision;

  ui::MediaRenderers devices;
  for (const auto& device : discovery_.devices()) {
    const auto networkName = server_.clientNetworkName(QHostAddress(device.avTransport.host()));
    const auto name = networkName && !networkName->isEmpty() && device.name.compare(*networkName, Qt::CaseInsensitive) != 0
        ? QObject::tr("%1 (%2)").arg(device.name, *networkName) : device.name;
    devices.insert(device.id, name);
  }
  if (finishedScan) {
    scanning_ = false;
    if (!devices.isEmpty()) { expires_ = Clock::now() + 60s; }
  } else if (devices == catalogue_) {
    return std::nullopt;
  }
  catalogue_ = std::move(devices);
  return catalogue_;
}

std::expected<void, QString> MediaRendererSession::play(const QUuid& id,
    const media::MediaContentRoutes::Selection& file, const media::FfmpegJob* conversion,
    const media::MediaProgram* analyzer) {
  const auto& endpoint = server_.lanEndpoint();
  if (playback_ || scanning_ || !expires_ || Clock::now() >= *expires_ || !endpoint) {
    return std::unexpected(QObject::tr("The selected renderer or playback is unavailable."));
  }
  const auto& devices = discovery_.devices();
  const auto found = std::ranges::find(devices, id, &media::MediaRendererDevice::id);
  if (found == devices.end()) { return std::unexpected(QObject::tr("The selected renderer is unavailable.")); }
  failure_.clear();
  auto transport = std::make_unique<media::MediaRendererTransport>(*found, *endpoint);
  const QHostAddress rendererPeer(found->avTransport.host());
  if (conversion) {
    const auto classification = found->rendererClass.isEmpty() ? server_.clientRendererClass(rendererPeer) : found->rendererClass;
    auto deviceJob = media::rendererJobForDevice(*conversion, classification);
    if (!deviceJob) { return std::unexpected(deviceJob.error()); }
    const auto& job = *deviceJob ? **deviceJob : *conversion;
    playback_.emplace(Playback{file, std::move(transport), false, {}, {}, false, job.fragmentMp4, rendererPeer});
    auto rollback = qScopeGuard([&] { playback_.reset(); });
    if (analyzer) {
      auto pending = std::make_unique<Analysis>();
      pending->job = job;
      pending->process = std::make_unique<media::TorrentMediaInfo>(engine_, file, std::stop_token{},
          [analysis = pending.get()](media::TorrentMediaInfo::Result result) { analysis->result = std::move(result); });
      if (auto started = pending->process->start(*analyzer); !started) { return started; }
      playback_->analysis = std::move(pending);
    } else if (auto started = startConversion(job); !started) {
      return started;
    }
    state_ = ui::MediaPlaybackState::Preparing;
    rollback.dismiss();
    return {};
  }
  const bool temporary = server_.publishedUrl(file).isEmpty();
  if (temporary && !server_.publish(file)) {
    return std::unexpected(QObject::tr("Could not publish the selected media file."));
  }
  auto rollback = qScopeGuard([&] { if (temporary) { server_.withdraw(file); } });
  auto resource = server_.rendererResource(file);
  if (!resource) { return std::unexpected(QObject::tr("The selected file is unavailable for renderer playback.")); }
  playback_.emplace(Playback{file, std::move(transport), temporary, {}, {}, false, false, rendererPeer});
  if (!startRenderer(std::move(*resource))) {
    playback_.reset();
    return std::unexpected(QObject::tr("Could not start renderer playback."));
  }
  rollback.dismiss();
  state_ = ui::MediaPlaybackState::Starting;
  return {};
}

std::expected<void, QString> MediaRendererSession::startConversion(const media::FfmpegJob& job) {
  auto conversion = std::make_shared<media::TorrentTranscode>(engine_, playback_->file);
  std::unique_ptr<media::MediaContentServer> source;
  std::optional<media::FfmpegRangeSource> range;
  if (job.input == media::FfmpegContainer::Mp4) {
    const auto password = QUuid::createUuid().toByteArray(QUuid::Id128);
    const auto user = media::FfmpegRangeSource::user.toByteArray();
    source = std::make_unique<media::MediaContentServer>(engine_,
        media::MediaBasicCredentials{user, QCryptographicHash::hash(password, QCryptographicHash::Sha1)});
    media::MediaContentServer::Limits limits;
    limits.sourceTimeout = std::clamp(job.deadline, 100ms, 300000ms);
    limits.writeTimeout = limits.sourceTimeout;
    limits.chunkBytes = media::TorrentHttpBody::maximumChunkBytes;
    if (!source->publish(playback_->file) || !source->start(0, limits)) {
      return std::unexpected(QObject::tr("Could not open the private MP4 range source."));
    }
    range.emplace(media::FfmpegRangeSource{QUrl::fromEncoded(source->publishedUrl(playback_->file)), password});
  }
  if (auto started = conversion->start(job, range ? &*range : nullptr); !started) { return started; }
  playback_->rangeListener = std::move(source);
  playback_->conversion = std::move(conversion);
  return {};
}

ui::MediaPlaybackState MediaRendererSession::fail(QString reason) {
  failure_ = std::move(reason);
  retire();
  state_ = ui::MediaPlaybackState::Failed;
  return state_;
}

bool MediaRendererSession::startRenderer(media::MediaRendererResource resource) {
  playback_->url = resource.url;
  const auto url = QUrl::fromEncoded(resource.url);
  return playback_->transport->playNegotiated(url, std::move(resource.didl), std::move(resource.types),
      [this, current = resource.url] { return playback_ && currentResource() == current; }, 5s,
      [this, path = url.path(QUrl::FullyEncoded).toLatin1()](QStringView type) {
        return playback_ && server_.selectRendererType(playback_->rendererPeer, std::string_view(path), type);
      });
}

QByteArray MediaRendererSession::currentResource() const {
  return playback_->conversion ? server_.transcodedUrl(playback_->conversion) : server_.publishedUrl(playback_->file);
}

bool MediaRendererSession::stop() {
  if (!playback_) { return false; }
  if (playback_->analysis) {
    playback_->cancelling = true;
    return true;
  }
  if (playback_->conversion && playback_->url.isEmpty()) {
    playback_->cancelling = true;
    playback_->rangeListener.reset();
    playback_->conversion->cancel();
    return true;
  }
  auto& transport = *playback_->transport;
  const bool accepted = transport.state() == State::Playing ? transport.stop(2s)
      : ending(transport.state()) || transport.cancel();
  if (accepted && playback_->conversion) {
    playback_->cancelling = true;
    playback_->rangeListener.reset();
    playback_->conversion->cancel();
  }
  return accepted;
}

void MediaRendererSession::retainPublication(const media::MediaContentRoutes::Selection& file) {
  if (playback_ && playback_->file.hash == file.hash && playback_->file.file == file.file &&
      playback_->file.engine == file.engine && playback_->file.admission == file.admission) {
    playback_->temporary = false;
  }
}

std::optional<ui::MediaPlaybackState> MediaRendererSession::takeState() {
  using View = ui::MediaPlaybackState;
  if (!playback_) { return std::nullopt; }
  if (playback_->analysis) {
    if (playback_->cancelling) {
      retire();
      state_ = View::Stopped;
      return state_;
    }
    auto& analysis = *playback_->analysis;
    if (!analysis.process->poll()) { return std::nullopt; }
    if (!analysis.result) { return fail(QObject::tr("The media analysis ended without a report.")); }
    if (!*analysis.result) { return fail(analysis.result->error()); }
    const auto& report = **analysis.result;
    if (auto applied = media::applyRendererMediaInfo(analysis.job, report.tracks, report.sampled); !applied) {
      return fail(applied.error());
    }
    if (auto started = startConversion(analysis.job); !started) { return fail(started.error()); }
    playback_->analysis.reset();
    return std::nullopt;
  }
  if (playback_->conversion) {
    using Conversion = media::FfmpegJobState;
    if (auto& source = playback_->rangeListener) {
      source->poll();
      const auto activity = source->takeTransferActivity();
      playback_->conversion->rangeActivity(activity.sentPayload, activity.failed);
    }
    const auto current = playback_->conversion->state();
    const bool running = current == Conversion::Running;
    const bool pending = current == Conversion::Starting || current == Conversion::Stopping;
    if (!running && !pending) { playback_->rangeListener.reset(); }
    if (playback_->url.isEmpty()) {
      const bool publishing = playback_->progressive && running;
      if (pending || (running && !publishing)) { return std::nullopt; }
      if (playback_->cancelling || current == Conversion::Cancelled) {
        retire();
        state_ = View::Stopped;
        return state_;
      }
      auto resource = current == Conversion::Produced || publishing
          ? server_.publishTranscode(playback_->file, playback_->conversion) : std::nullopt;
      if (publishing && !resource) { return std::nullopt; }
      if (!resource || !startRenderer(std::move(*resource))) {
        return fail(conversionFailure(*playback_->conversion));
      }
    } else if (!playback_->cancelling) {
      if (current == Conversion::Stopping) { return std::nullopt; }
      if (current == Conversion::Failed || current == Conversion::TimedOut) {
        failure_ = conversionFailure(*playback_->conversion);
      }
    }
  }
  auto& transport = *playback_->transport;
  if (transport.state() == State::Playing && currentResource().isEmpty()) { transport.stop(2s); }
  auto next = View::Starting;
  switch (transport.state()) {
    case State::Playing: next = View::Playing; break;
    case State::Stopping:
    case State::Completing: next = View::Stopping; break;
    case State::Failed: next = View::Failed; retire(); break;
    case State::Stopped:
    case State::Cancelled: next = failure_.isEmpty() ? View::Stopped : View::Failed; retire(); break;
    default: break;
  }
  if (next == state_) { return std::nullopt; }
  state_ = next;
  return next;
}

void MediaRendererSession::retire() {
  server_.clearRendererType();
  if (playback_->conversion) { server_.withdrawTranscode(playback_->conversion); }
  else if (playback_->temporary) { server_.withdraw(playback_->file); }
  playback_.reset();
}

} // namespace biglybtc::app
