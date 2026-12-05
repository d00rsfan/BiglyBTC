// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDialog>
#include <QImage>
#include <QPointer>
#include <memory>

class QComboBox;
class QFileDialog;
class QLabel;
class QPushButton;
class QSlider;
class QTimer;
class QUrl;

namespace biglybtc::app {

class EmbeddedMediaPlayer final : public QDialog {
  Q_OBJECT

public:
  explicit EmbeddedMediaPlayer(QWidget* parent = nullptr);
  ~EmbeddedMediaPlayer() override;
  bool start(const QUrl& source, const QString& title, quint64 request = 0);
  void activate(quint64 request);
  void discard(quint64 request);
  void revoke(quint64 request);

signals:
  void playbackPrepared(quint64 request);
  void playbackRejected(quint64 request);
  void playbackStopped(quint64 request);
  void playbackClosed();

protected:
  void changeEvent(QEvent* event) override;
  void done(int result) override;

private:
  struct Decoder;
  class Video;

  void stopActive();
  void poll();
  void pollCandidate();
  void updateControls();
  void seek();
  void openSubtitles();

  std::unique_ptr<Decoder> decoder_;
  std::unique_ptr<Decoder> candidate_;
  quint64 activeRequest_ = 0;
  quint64 candidateRequest_ = 0;
  QString candidateTitle_;
  QImage candidateFrame_;
  QTimer* timer_;
  Video* video_;
  QLabel* status_;
  QLabel* time_;
  QPushButton* pause_;
  QPushButton* fullscreen_;
  QSlider* position_;
  QSlider* volume_;
  QComboBox* subtitles_;
  QPushButton* addSubtitles_;
  QPointer<QFileDialog> subtitlePicker_;
  double duration_ = 0;
  double elapsed_ = 0;
  bool loaded_ = false;
  bool paused_ = false;
  bool buffering_ = false;
};

} // namespace biglybtc::app
