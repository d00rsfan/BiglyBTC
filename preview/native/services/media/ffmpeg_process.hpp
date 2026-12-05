// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "ffmpeg_progress.hpp"
#include "media_program.hpp"
#include "transcode_profile.hpp"
#include <QByteArray>
#include <QFile>
#include <QObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <array>
#include <chrono>
#include <expected>
#include <memory>
#include <vector>

namespace biglybtc::media {

enum class FfmpegContainer {Matroska,Mp4,MpegTs,MpegProgramStream};
enum class FfmpegJobState {Idle,Starting,Running,Stopping,Produced,Cancelled,TimedOut,Failed};
enum class FfmpegTimeout { Elapsed, Inactivity };
enum class FfmpegH264Profile { Baseline, High };
enum class FfmpegMpeg4Profile { PlayStation3Sd, Xbox360Sd };

using FfmpegProgram = MediaProgram;

struct FfmpegVideoBounds {
  int width;
  int height;
  int pixelMod;
};

struct FfmpegAudioBounds {
  int sampleRate;
  int channels;
  int bitrate = 0;
};

struct FfmpegMpeg2Options {
  int videoBitrateKbps;
  int maximumVideoBitrateKbps;
  int videoBufferKbits;
  std::vector<int> audioSampleRates;
  std::vector<int> audioBitrates;
  bool doubleVolume = false;
};

bool mpeg2AudioBitrateSupported(int bitrate, int channels) noexcept;

struct FfmpegJob {
  FfmpegProgram program;
  FfmpegContainer input=FfmpegContainer::Matroska;
  FfmpegContainer output=FfmpegContainer::Matroska;
  std::optional<TranscodeVideoGeometry> geometry;
  std::optional<FfmpegVideoBounds> videoBounds;
  std::chrono::milliseconds deadline{300000};
  bool fragmentMp4 = false;
  std::optional<FfmpegAudioBounds> audioBounds{};
  bool requireAudio = false;
  std::optional<FfmpegH264Profile> h264Profile{};
  std::optional<FfmpegMpeg4Profile> mpeg4Profile{};
  FfmpegTimeout timeout = FfmpegTimeout::Elapsed;
  std::optional<FfmpegMpeg2Options> mpeg2{};
};

struct FfmpegRangeSource {
  static constexpr QByteArrayView user = "transcoder";
  QUrl url;
  QByteArray password;
};

// One worker-confined, typed transcode. The input caller supplies owned bytes.
class FfmpegProcess final:public QObject {
public:
  explicit FfmpegProcess(QObject* parent=nullptr);
  ~FfmpegProcess() override;
  std::expected<void,QString> start(const FfmpegJob&, const FfmpegRangeSource* = nullptr);
  qint64 push(QByteArrayView bytes);
  bool finishInput();
  bool cancel();
  void rangeProgress();
  FfmpegJobState state()const noexcept{return state_;}
  qint64 childPid()const noexcept{return process_.processId();}
  const std::optional<FfmpegProgressSample>& progress()const noexcept{return progress_.latest();}
  QString resultFile()const;
  std::shared_ptr<QFile> resultHandle() const;
  // Worker-only temporary output. Recheck the process state before each read.
  std::shared_ptr<QFile> progressiveHandle();
  QString diagnostics() const;

private:
  void readProgress();
  void recordEncodingProgress(const FfmpegProgressSample&);
  void extendActivityDeadline();
  void readDiagnostic();
  void finish(int code,QProcess::ExitStatus);
  void stop(FfmpegJobState);
  void failToStart();
  std::unique_ptr<QTemporaryDir> work_;
  QProcess process_;
  QTimer deadline_,forceStop_;
  FfmpegProgress progress_;
  FfmpegJobState state_=FfmpegJobState::Idle;
  std::optional<FfmpegJobState> stopCause_;
  QByteArray pending_,diagnostics_;
  QByteArray rangeDescriptor_;
  QString output_;
  std::shared_ptr<QFile> ownedOutput_, growingOutput_;
  bool fragmentMp4_ = false;
  bool rangeInput_ = false;
  FfmpegTimeout timeout_ = FfmpegTimeout::Elapsed;
  std::array<std::int64_t, 3> encodedProgress_{};
  qint64 submittedBytes_=0,writtenBytes_=0;
  bool inputClosed_=false;
};

} // namespace biglybtc::media
