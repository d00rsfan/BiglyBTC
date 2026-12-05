// SPDX-License-Identifier: GPL-2.0-or-later
#include "embedded_media_player.hpp"

#include <mpv/client.h>
#include <mpv/render.h>

#include <QComboBox>
#include <QEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLibrary>
#include <QPainter>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

namespace biglybtc::app {
namespace {

constexpr int seekSteps = 10000;
constexpr quint64 subtitleAdd = 1;

enum Property : quint64 { Position = 1, Duration, Pause, Buffering, Tracks };

QString timestamp(double seconds) {
  const auto whole = static_cast<qint64>(std::clamp(seconds, 0., 999999999.));
  return QStringLiteral("%1:%2:%3").arg(whole / 3600).arg(whole / 60 % 60, 2, 10, u'0')
      .arg(whole % 60, 2, 10, u'0');
}

const mpv_node* field(const mpv_node& node, const char* key, mpv_format format) {
  if (node.format != MPV_FORMAT_NODE_MAP) { return nullptr; }
  const auto& entries = *node.u.list;
  for (int i = 0; i < entries.num; ++i) {
    if (std::strcmp(entries.keys[i], key) == 0 && entries.values[i].format == format) {
      return &entries.values[i];
    }
  }
  return nullptr;
}

} // namespace

class EmbeddedMediaPlayer::Video final : public QWidget {
public:
  using QWidget::QWidget;
  QImage frame;

protected:
  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    if (!frame.isNull()) { painter.drawImage(rect(), frame); }
  }
};

struct EmbeddedMediaPlayer::Decoder {
  QLibrary library{QStringLiteral(BIGLYBTC_MPV_LIBRARY)};
#define BIGLYBTC_MPV_SYMBOLS(F) \
  F(mpv_client_api_version) F(mpv_create) F(mpv_initialize) F(mpv_terminate_destroy) \
  F(mpv_set_option_string) F(mpv_command_async) F(mpv_set_property_async) F(mpv_observe_property) \
  F(mpv_wait_event) F(mpv_render_context_create) F(mpv_render_context_free) \
  F(mpv_render_context_set_update_callback) F(mpv_render_context_update) F(mpv_render_context_render)
#define DECLARE_MPV_SYMBOL(function) decltype(&::function) function = nullptr;
  BIGLYBTC_MPV_SYMBOLS(DECLARE_MPV_SYMBOL)
#undef DECLARE_MPV_SYMBOL

  mpv_handle* player = nullptr;
  mpv_render_context* renderer = nullptr;
  std::atomic_bool framePending{false};

  ~Decoder() {
    if (renderer) {
      mpv_render_context_set_update_callback(renderer, nullptr, nullptr);
      mpv_render_context_free(renderer);
    }
    if (player) { mpv_terminate_destroy(player); }
    library.unload();
  }

  bool open(const QUrl& source, int volume) {
    if (!library.load()) { return false; }
#define RESOLVE_MPV_SYMBOL(function) \
    function = reinterpret_cast<decltype(function)>(library.resolve(#function)); \
    if (!function) { return false; }
    BIGLYBTC_MPV_SYMBOLS(RESOLVE_MPV_SYMBOL)
#undef RESOLVE_MPV_SYMBOL
#undef BIGLYBTC_MPV_SYMBOLS
    constexpr auto minimum = MPV_MAKE_VERSION(2, 5);
    static_assert(MPV_CLIENT_API_VERSION >> 16 == minimum >> 16 && MPV_CLIENT_API_VERSION >= minimum);
    const auto version = mpv_client_api_version();
    if (version >> 16 != minimum >> 16 || version < minimum) { return false; }
    player = mpv_create();
    if (!player) { return false; }
    const auto initialVolume = QByteArray::number(volume);
    const std::pair<const char*, const char*> options[] = {
        {"config", "no"}, {"terminal", "no"}, {"load-scripts", "no"}, {"ytdl", "no"},
        {"access-references", "no"}, {"autoload-files", "no"}, {"stream-lavf-o", "http_proxy="},
        {"vo", "libmpv"}, {"idle", "yes"}, {"pause", "yes"}, {"volume", initialVolume.constData()},
        {"network-timeout", "125"}, {"cache-pause-initial", "yes"}, {"osd-on-seek", "no"}};
    for (const auto& [key, value] : options) {
      if (mpv_set_option_string(player, key, value) < 0) { return false; }
    }
    if (mpv_initialize(player) < 0) { return false; }

    char api[] = MPV_RENDER_API_TYPE_SW;
    mpv_render_param params[] = {{MPV_RENDER_PARAM_API_TYPE, api}, {MPV_RENDER_PARAM_INVALID, nullptr}};
    if (mpv_render_context_create(&renderer, player, params) < 0) { return false; }
    mpv_render_context_set_update_callback(renderer, [](void* context) {
      static_cast<Decoder*>(context)->framePending.store(true, std::memory_order_relaxed);
    }, this);
    const auto url = source.toEncoded();
    const char* command[] = {"loadfile", url.constData(), nullptr};
    return mpv_command_async(player, 0, command) >= 0;
  }

  void beginPlayback(double volume) {
    mpv_observe_property(player, Position, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(player, Duration, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(player, Pause, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(player, Buffering, "paused-for-cache", MPV_FORMAT_FLAG);
    mpv_observe_property(player, Tracks, "track-list", MPV_FORMAT_NODE);
    mpv_set_property_async(player, 0, "volume", MPV_FORMAT_DOUBLE, &volume);
    int paused = 0;
    mpv_set_property_async(player, 0, "pause", MPV_FORMAT_FLAG, &paused);
  }

  bool draw(QSize dimensions, QImage& frame) {
    const QSize maximum(1280, 720);
    if (dimensions.width() > maximum.width() || dimensions.height() > maximum.height()) {
      dimensions.scale(maximum, Qt::KeepAspectRatio);
    }
    if (dimensions.isEmpty()) { return false; }
    const bool resized = !frame.isNull() && frame.size() != dimensions;
    if (framePending.exchange(false, std::memory_order_relaxed)) {
      if (!(mpv_render_context_update(renderer) & MPV_RENDER_UPDATE_FRAME) && !resized) { return false; }
    } else if (!resized) {
      return false;
    }
    if (frame.size() != dimensions) { frame = QImage(dimensions, QImage::Format_RGB32); }
    if (frame.isNull()) { return false; }
    int size[] = {dimensions.width(), dimensions.height()};
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
    char pixelFormat[] = "bgr0";
#else
    char pixelFormat[] = "0rgb";
#endif
    auto stride = static_cast<std::size_t>(frame.bytesPerLine());
    int blockUntilFrameTime = 0;
    mpv_render_param params[] = {{MPV_RENDER_PARAM_SW_SIZE, size}, {MPV_RENDER_PARAM_SW_FORMAT, pixelFormat},
        {MPV_RENDER_PARAM_SW_STRIDE, &stride}, {MPV_RENDER_PARAM_SW_POINTER, frame.bits()},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockUntilFrameTime}, {MPV_RENDER_PARAM_INVALID, nullptr}};
    return mpv_render_context_render(renderer, params) >= 0;
  }
};

EmbeddedMediaPlayer::EmbeddedMediaPlayer(QWidget* parent)
    : QDialog(parent), timer_(new QTimer(this)), video_(new Video(this)), status_(new QLabel(this)),
      time_(new QLabel(this)), pause_(new QPushButton(this)), fullscreen_(new QPushButton(tr("Full Screen"), this)),
      position_(new QSlider(Qt::Horizontal, this)),
      volume_(new QSlider(Qt::Horizontal, this)), subtitles_(new QComboBox(this)),
      addSubtitles_(new QPushButton(tr("Open Subtitle File…"), this)) {
  setObjectName(QStringLiteral("embedded-media-player"));
  resize(800, 490);
  video_->setMinimumSize(320, 180);
  video_->setObjectName(QStringLiteral("embedded-video"));
  status_->setObjectName(QStringLiteral("embedded-playback-status"));
  status_->setTextFormat(Qt::PlainText);
  time_->setObjectName(QStringLiteral("embedded-playback-time"));
  pause_->setObjectName(QStringLiteral("embedded-play-pause"));
  position_->setObjectName(QStringLiteral("embedded-seek"));
  position_->setAccessibleName(tr("Playback position"));
  position_->setRange(0, seekSteps);
  volume_->setAccessibleName(tr("Volume"));
  volume_->setRange(0, 100);
  volume_->setValue(100);
  volume_->setMaximumWidth(115);
  subtitles_->setAccessibleName(tr("Subtitles"));
  subtitles_->setObjectName(QStringLiteral("embedded-subtitle-tracks"));
  addSubtitles_->setObjectName(QStringLiteral("embedded-add-subtitle"));
  subtitles_->addItem(tr("Subtitles Off"), 0);
  auto* transport = new QHBoxLayout;
  transport->addWidget(pause_);
  transport->addWidget(position_, 1);
  transport->addWidget(time_);
  transport->addWidget(fullscreen_);
  auto* tracks = new QHBoxLayout;
  tracks->addWidget(new QLabel(tr("Volume"), this));
  tracks->addWidget(volume_);
  tracks->addStretch(1);
  tracks->addWidget(subtitles_);
  tracks->addWidget(addSubtitles_);
  auto* layout = new QVBoxLayout(this);
  layout->addWidget(video_, 1);
  layout->addWidget(status_);
  layout->addLayout(transport);
  layout->addLayout(tracks);
  timer_->setInterval(16);
  connect(timer_, &QTimer::timeout, this, &EmbeddedMediaPlayer::poll);
  connect(pause_, &QPushButton::clicked, this, [this] {
    int value = !paused_;
    if (decoder_) { decoder_->mpv_set_property_async(decoder_->player, 0, "pause", MPV_FORMAT_FLAG, &value); }
  });
  fullscreen_->setShortcut(Qt::Key_F11);
  connect(fullscreen_, &QPushButton::clicked, this, [this] {
    if (isFullScreen()) { showNormal(); }
    else { showFullScreen(); }
  });
  connect(position_, &QSlider::sliderReleased, this, &EmbeddedMediaPlayer::seek);
  connect(position_, &QSlider::valueChanged, this, [this] {
    if (!position_->isSliderDown()) { seek(); }
  });
  connect(volume_, &QSlider::valueChanged, this, [this](double value) {
    if (decoder_) { decoder_->mpv_set_property_async(decoder_->player, 0, "volume", MPV_FORMAT_DOUBLE, &value); }
  });
  connect(subtitles_, &QComboBox::activated, this, [this](int index) {
    auto id = subtitles_->itemData(index).toLongLong();
    if (!decoder_) { return; }
    if (id) {
      decoder_->mpv_set_property_async(decoder_->player, 0, "sid", MPV_FORMAT_INT64, &id);
    } else {
      const char* disabled = "no";
      decoder_->mpv_set_property_async(decoder_->player, 0, "sid", MPV_FORMAT_STRING, &disabled);
    }
  });
  connect(addSubtitles_, &QPushButton::clicked, this, &EmbeddedMediaPlayer::openSubtitles);
  updateControls();
}

EmbeddedMediaPlayer::~EmbeddedMediaPlayer() {
  if (decoder_ || candidate_) { emit playbackClosed(); }
}

void EmbeddedMediaPlayer::changeEvent(QEvent* event) {
  QDialog::changeEvent(event);
  if (event->type() == QEvent::WindowStateChange) {
    fullscreen_->setText(isFullScreen() ? tr("Exit Full Screen") : tr("Full Screen"));
    fullscreen_->setEnabled(loaded_ || isFullScreen());
  }
}

bool EmbeddedMediaPlayer::start(const QUrl& source, const QString& title, quint64 request) {
  if (source.scheme() != u"http" || source.host() != u"127.0.0.1" || source.port() <= 0) {
    return false;
  }
  auto decoder = std::make_unique<Decoder>();
  if (!decoder->open(source, volume_->value())) { return false; }
  candidate_ = std::move(decoder);
  candidateRequest_ = request;
  candidateTitle_ = title;
  candidateFrame_ = {};
  if (!decoder_) {
    setWindowTitle(title);
    video_->frame = {};
    video_->update();
    status_->setText(tr("Opening media…"));
    show();
  }
  timer_->start();
  return true;
}

void EmbeddedMediaPlayer::activate(quint64 request) {
  if (!candidate_ || candidateRequest_ != request) { return; }
  if (auto picker = std::exchange(subtitlePicker_, {})) { picker->close(); }
  decoder_ = std::move(candidate_);
  activeRequest_ = request;
  candidateRequest_ = 0;
  setWindowTitle(std::exchange(candidateTitle_, {}));
  video_->frame = std::exchange(candidateFrame_, {});
  video_->update();
  subtitles_->clear();
  subtitles_->addItem(tr("Subtitles Off"), 0);
  paused_ = false;
  buffering_ = false;
  elapsed_ = 0;
  duration_ = 0;
  loaded_ = true;
  status_->clear();
  decoder_->beginPlayback(volume_->value());
  updateControls();
  timer_->start();
  show();
  raise();
  activateWindow();
}

void EmbeddedMediaPlayer::discard(quint64 request) {
  if (!candidate_ || candidateRequest_ != request) { return; }
  candidate_.reset();
  candidateRequest_ = 0;
  candidateTitle_.clear();
  candidateFrame_ = {};
  if (!decoder_) {
    timer_->stop();
    status_->setText(tr("Playback failed"));
  }
}

void EmbeddedMediaPlayer::revoke(quint64 request) {
  if (candidate_ && candidateRequest_ == request) {
    discard(request);
    if (!decoder_) { status_->setText(tr("Playback stopped")); }
  }
  if (decoder_ && activeRequest_ == request) {
    stopActive();
    status_->setText(tr("Playback stopped"));
  }
}

void EmbeddedMediaPlayer::done(int result) {
  emit playbackClosed();
  if (candidate_) { discard(candidateRequest_); }
  stopActive();
  setWindowState(windowState() & ~Qt::WindowFullScreen);
  QDialog::done(result);
}

void EmbeddedMediaPlayer::stopActive() {
  if (!decoder_) { return; }
  if (auto picker = std::exchange(subtitlePicker_, {})) { picker->close(); }
  if (!candidate_) { timer_->stop(); }
  emit playbackStopped(std::exchange(activeRequest_, 0));
  decoder_.reset();
  loaded_ = false;
  updateControls();
}

void EmbeddedMediaPlayer::seek() {
  if (!decoder_ || !loaded_ || duration_ <= 0) { return; }
  double target = duration_ * position_->value() / seekSteps;
  decoder_->mpv_set_property_async(decoder_->player, 0, "time-pos", MPV_FORMAT_DOUBLE, &target);
}

void EmbeddedMediaPlayer::openSubtitles() {
  if (!decoder_ || subtitlePicker_) { return; }
  auto* picker = new QFileDialog(this, tr("Open Subtitle File"), {}, tr("Subtitle files (*.srt *.ass *.ssa *.vtt)"));
  subtitlePicker_ = picker;
  picker->setAttribute(Qt::WA_DeleteOnClose);
  picker->setFileMode(QFileDialog::ExistingFile);
  connect(picker, &QFileDialog::fileSelected, this, [this, picker](const QString& file) {
    if (!decoder_ || subtitlePicker_ != picker || file.isEmpty()) { return; }
    const auto path = file.toUtf8();
    const char* command[] = {"sub-add", path.constData(), "select", nullptr};
    decoder_->mpv_command_async(decoder_->player, subtitleAdd, command);
  });
  picker->open();
}

void EmbeddedMediaPlayer::updateControls() {
  pause_->setEnabled(loaded_);
  fullscreen_->setEnabled(loaded_ || isFullScreen());
  pause_->setText(paused_ ? tr("Play") : tr("Pause"));
  position_->setEnabled(loaded_ && duration_ > 0);
  volume_->setEnabled(loaded_);
  subtitles_->setEnabled(loaded_ && subtitles_->count() > 1);
  addSubtitles_->setEnabled(loaded_);
  if (!position_->isSliderDown()) {
    const QSignalBlocker blocker(position_);
    const auto fraction = duration_ > 0 ? std::clamp(elapsed_ / duration_, 0., 1.) : 0.;
    position_->setValue(static_cast<int>(fraction * seekSteps));
  }
  time_->setText(tr("%1 / %2").arg(timestamp(elapsed_), timestamp(duration_)));
}

void EmbeddedMediaPlayer::poll() {
  pollCandidate();
  if (!decoder_) { return; }
  // Bound event work per GUI tick while preserving ordered player state changes.
  for (int i = 0; i < 64; ++i) {
    const auto& event = *decoder_->mpv_wait_event(decoder_->player, 0);
    if (event.event_id == MPV_EVENT_NONE) { break; }
    if (event.event_id == MPV_EVENT_FILE_LOADED) {
      loaded_ = true;
      if (!buffering_) { status_->clear(); }
    } else if (event.event_id == MPV_EVENT_END_FILE || event.event_id == MPV_EVENT_SHUTDOWN) {
      const bool finished = event.event_id == MPV_EVENT_END_FILE &&
          static_cast<const mpv_event_end_file*>(event.data)->reason == MPV_END_FILE_REASON_EOF;
      status_->setText(finished ? tr("Playback finished") : tr("Playback failed"));
      stopActive();
      return;
    } else if (event.event_id == MPV_EVENT_COMMAND_REPLY && event.error < 0) {
      if (event.reply_userdata == subtitleAdd) {
        status_->setText(tr("Could not open the subtitle file"));
      } else {
        status_->setText(tr("Playback failed"));
        stopActive();
        return;
      }
    } else if (event.event_id == MPV_EVENT_PROPERTY_CHANGE) {
      const auto& property = *static_cast<const mpv_event_property*>(event.data);
      if (property.format == MPV_FORMAT_DOUBLE) {
        const auto seconds = *static_cast<const double*>(property.data);
        if (std::isfinite(seconds) && event.reply_userdata == Position) { elapsed_ = seconds; }
        if (std::isfinite(seconds) && event.reply_userdata == Duration) { duration_ = seconds; }
      } else if (property.format == MPV_FORMAT_FLAG) {
        const auto enabled = *static_cast<const int*>(property.data) != 0;
        if (event.reply_userdata == Pause) { paused_ = enabled; }
        if (event.reply_userdata == Buffering) {
          buffering_ = enabled;
          if (buffering_) { status_->setText(tr("Buffering…")); }
          else if (loaded_) { status_->clear(); }
        }
      } else if (property.format == MPV_FORMAT_NODE && event.reply_userdata == Tracks) {
        const auto& node = *static_cast<const mpv_node*>(property.data);
        const QSignalBlocker blocker(subtitles_);
        subtitles_->clear();
        subtitles_->addItem(tr("Subtitles Off"), 0);
        if (node.format != MPV_FORMAT_NODE_ARRAY) { continue; }
        const auto& tracks = *node.u.list;
        for (int track = 0; track < tracks.num; ++track) {
          const auto& item = tracks.values[track];
          const auto* type = field(item, "type", MPV_FORMAT_STRING);
          const auto* id = field(item, "id", MPV_FORMAT_INT64);
          if (!type || !id || std::strcmp(type->u.string, "sub") != 0) { continue; }
          const auto* title = field(item, "title", MPV_FORMAT_STRING);
          const auto* language = field(item, "lang", MPV_FORMAT_STRING);
          const auto label = title ? QString::fromUtf8(title->u.string) :
              language ? QString::fromUtf8(language->u.string) : tr("Subtitle %1").arg(id->u.int64);
          subtitles_->addItem(label, static_cast<qlonglong>(id->u.int64));
          const auto* selected = field(item, "selected", MPV_FORMAT_FLAG);
          if (selected && selected->u.flag) { subtitles_->setCurrentIndex(subtitles_->count() - 1); }
        }
      }
    }
  }
  if (decoder_->draw(video_->size(), video_->frame)) { video_->update(); }
  updateControls();
}

void EmbeddedMediaPlayer::pollCandidate() {
  if (!candidate_) { return; }
  for (int i = 0; i < 64; ++i) {
    const auto& event = *candidate_->mpv_wait_event(candidate_->player, 0);
    if (event.event_id == MPV_EVENT_NONE) { break; }
    if (event.event_id == MPV_EVENT_PLAYBACK_RESTART) {
      const auto request = candidateRequest_;
      if (request) { emit playbackPrepared(request); }
      else { activate(request); }
      return;
    }
    if (event.event_id == MPV_EVENT_END_FILE || event.event_id == MPV_EVENT_SHUTDOWN ||
        (event.event_id == MPV_EVENT_COMMAND_REPLY && event.error < 0)) {
      const auto request = candidateRequest_;
      discard(request);
      emit playbackRejected(request);
      return;
    }
  }
  candidate_->draw(video_->size(), candidateFrame_);
}

} // namespace biglybtc::app
