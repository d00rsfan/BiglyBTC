// SPDX-License-Identifier: GPL-2.0-or-later
#include "ffmpeg_process.hpp"
#include <QDir>
#include <QFile>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QThread>
#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <fcntl.h>
#ifdef _WIN32
#include "../../platform/windows_file_owner.hpp"
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace biglybtc::media {
namespace {
constexpr qint64 maxChunk=64*1024;
constexpr qint64 maxQueued=128*1024;
constexpr qsizetype maxPending=4096;
constexpr qsizetype maxDiagnostic=48*1024;
constexpr auto stopGrace=std::chrono::milliseconds(650);

std::shared_ptr<QFile> openOutput(const QString& path, std::optional<qint64> joinedSize) {
  if (joinedSize && *joinedSize <= 0) { return {}; }
  auto result = std::make_shared<QFile>();
#ifdef _WIN32
  const auto local = QDir::toNativeSeparators(path).toStdWString();
  const auto handle = ::CreateFileW(local.c_str(), GENERIC_READ | READ_CONTROL,
      FILE_SHARE_READ | (joinedSize ? 0 : FILE_SHARE_WRITE), nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) { return {}; }
  const auto close = [](HANDLE value) { ::CloseHandle(value); };
  std::unique_ptr<void, decltype(close)> retained(handle, close);
  BY_HANDLE_FILE_INFORMATION info{};
  LARGE_INTEGER size{};
  if (::GetFileType(handle) != FILE_TYPE_DISK || !::GetFileInformationByHandle(handle, &info)
      || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
      || info.nNumberOfLinks != 1 || !platform::detail::ownedByCurrentUser(handle)
      || !::GetFileSizeEx(handle, &size) || size.QuadPart <= 0 || (joinedSize && size.QuadPart != *joinedSize)) {
    return {};
  }
  const int fd = ::_open_osfhandle(reinterpret_cast<std::intptr_t>(handle), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
  if (fd < 0) { return {}; }
  static_cast<void>(retained.release());
  if (!result->open(fd, QIODevice::ReadOnly | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
    ::_close(fd);
    return {};
  }
#else
  const auto encoded = QFile::encodeName(path);
  const auto fd = ::open(encoded.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) { return {}; }
  struct stat info{};
  if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1 ||
      info.st_size <= 0 || (joinedSize && (info.st_size != *joinedSize || ::fchmod(fd, 0400) != 0)) ||
      !result->open(fd, QIODevice::ReadOnly | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
    ::close(fd);
    return {};
  }
#endif
  return result;
}

bool sameOutput(const QFile& growing, const QFile& joined) {
#ifdef _WIN32
  BY_HANDLE_FILE_INFORMATION before{}, after{};
  return ::GetFileInformationByHandle(reinterpret_cast<HANDLE>(::_get_osfhandle(growing.handle())), &before)
      && ::GetFileInformationByHandle(reinterpret_cast<HANDLE>(::_get_osfhandle(joined.handle())), &after)
      && before.dwVolumeSerialNumber == after.dwVolumeSerialNumber
      && before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow;
#else
  struct stat before{}, after{};
  return ::fstat(growing.handle(), &before) == 0 && ::fstat(joined.handle(), &after) == 0 &&
      before.st_dev == after.st_dev && before.st_ino == after.st_ino;
#endif
}

QString containerName(FfmpegContainer value, bool input = false) {
  switch(value){
  case FfmpegContainer::Matroska:return QStringLiteral("matroska");
  case FfmpegContainer::Mp4:return QStringLiteral("mp4");
  case FfmpegContainer::MpegTs:return QStringLiteral("mpegts");
  case FfmpegContainer::MpegProgramStream:return input ? QStringLiteral("mpeg") : QStringLiteral("vob");
  }
  return {};
}

bool validGeometry(const TranscodeVideoGeometry& video) {
  constexpr int limit = 4096;
  if (video.width <= 0 || video.height <= 0 || video.width > limit || video.height > limit ||
      video.width % 2 || video.height % 2 || video.padX < 0 || video.padY < 0 ||
      video.padX > limit || video.padY > limit || video.padX % 2 || video.padY % 2 ||
      video.width + 2 * video.padX > limit || video.height + 2 * video.padY > limit) {
    return false;
  }
  return !video.display || (video.display->numerator > 0 && video.display->denominator > 0 &&
      video.display->numerator <= 32768 && video.display->denominator <= 32768);
}

bool validVideoBounds(const FfmpegVideoBounds& bounds) {
  return bounds.width >= 8 && bounds.width <= 4096 && bounds.width % 2 == 0 &&
      bounds.height >= 8 && bounds.height <= 4096 && bounds.height % 2 == 0 &&
      bounds.pixelMod >= 2 && bounds.pixelMod <= 32 && bounds.pixelMod % 2 == 0;
}

constexpr std::array aacSampleRates{7350, 8000, 11025, 12000, 16000, 22050, 24000,
    32000, 44100, 48000, 64000, 88200, 96000};

bool validAudioBounds(const FfmpegAudioBounds& bounds) {
  return bounds.sampleRate >= aacSampleRates.front() && bounds.sampleRate <= aacSampleRates.back() &&
      (bounds.channels == 1 || bounds.channels == 2) &&
      (bounds.bitrate == 0 || (bounds.bitrate >= 8000 && bounds.bitrate <= 512000));
}

QString audioWithinBounds(const FfmpegAudioBounds& bounds, std::span<const int> allowedRates, bool stereoOnly) {
  QStringList rates;
  for (const auto rate : allowedRates) {
    if (rate <= bounds.sampleRate) { rates.push_back(QString::number(rate)); }
  }
  auto layout = QStringLiteral("mono");
  if (bounds.channels == 2) {
    layout = stereoOnly ? QStringLiteral("stereo") : QStringLiteral("stereo|mono");
  }
  return QStringLiteral("aformat=sample_rates=%1:channel_layouts=%2").arg(rates.join(u'|'), layout);
}

bool validMpeg2(const FfmpegJob& job) {
  const auto& config = *job.mpeg2;
  constexpr std::array sampleRates{32000, 44100, 48000};
  return job.output == FfmpegContainer::MpegProgramStream && job.requireAudio && job.videoBounds && job.audioBounds &&
      config.videoBitrateKbps > 0 && config.videoBitrateKbps <= config.maximumVideoBitrateKbps &&
      config.maximumVideoBitrateKbps <= 50000 && config.videoBufferKbits > 0 && config.videoBufferKbits <= 16000 &&
      !config.audioSampleRates.empty() && std::ranges::all_of(config.audioSampleRates, [&](int sampleRate) {
        return std::ranges::find(sampleRates, sampleRate) != sampleRates.end();
      }) && std::ranges::any_of(config.audioSampleRates, [&](int sampleRate) {
        return sampleRate <= job.audioBounds->sampleRate;
      }) && !config.audioBitrates.empty() && std::ranges::all_of(config.audioBitrates, [&](int bitrate) {
        return mpeg2AudioBitrateSupported(bitrate, 1) || mpeg2AudioBitrateSupported(bitrate, 2);
      }) && std::ranges::find(config.audioBitrates, job.audioBounds->bitrate) != config.audioBitrates.end() &&
      mpeg2AudioBitrateSupported(job.audioBounds->bitrate, job.audioBounds->channels);
}

QString scaleWithinBounds(const FfmpegVideoBounds& bounds) {
  // Apply the original max-width pass, then the max-height pass if needed.
  // The filter reads the coded source dimensions from the verified input.
  const auto round = [&](const QString& extent) {
    return QStringLiteral("%1*trunc((trunc(%2)+%3)/%1)")
        .arg(bounds.pixelMod).arg(extent).arg(bounds.pixelMod / 2);
  };
  const auto wide = round(QStringLiteral("%1*(ih/iw)").arg(bounds.width));
  const auto tall = round(QStringLiteral("%1*(iw/ih)").arg(bounds.height));
  const auto width = QStringLiteral("if(gt(iw,%1),%1,if(gt(ih,%2),min(%1,%3),iw))")
      .arg(bounds.width).arg(bounds.height).arg(tall);
  const auto height = QStringLiteral("if(gt(iw,%1),min(%2,%3),min(%2,ih))")
      .arg(bounds.width).arg(bounds.height).arg(wide);
  return QStringLiteral("scale=w='if(gt(%1,0),%1,NAN)':h='if(gt(%2,0),%2,NAN)'").arg(width, height);
}

QByteArray rangeDescriptor(const FfmpegRangeSource& source) {
  const auto& url = source.url;
  const auto port = url.port();
  if (!url.isValid() || url.scheme() != QStringLiteral("http") || port <= 0 ||
      url.authority() != QStringLiteral("127.0.0.1:%1").arg(port) || url.hasQuery() || url.hasFragment() ||
      !url.path().startsWith(QStringLiteral("/Content/")) || source.password.size() != 32 ||
      !std::ranges::all_of(source.password, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      })) {
    return {};
  }
  auto authenticated = url;
  authenticated.setUserName(QString::fromLatin1(FfmpegRangeSource::user));
  authenticated.setPassword(QString::fromLatin1(source.password));
  const auto address = authenticated.toEncoded();
  if (address.contains('\'') || address.contains('\r') || address.contains('\n')) { return {}; }
  // The private credential travels over the child's input pipe. Native code
  // constructs this one-file descriptor from the owned loopback listener.
  return "ffconcat version 1.0\nfile '" + address + "'\n"
      "option auth_type basic\noption seekable 1\noption max_redirects 0\noption icy 0\n"
      "option format_whitelist mov,mp4,m4a,3gp,3g2,mj2\n"
      "option enable_drefs 0\noption use_absolute_path 0\n";
}

}

bool mpeg2AudioBitrateSupported(int bitrate, int channels) noexcept {
  // The MPEG-1 Layer II channel modes permit different rates (ISO/IEC 11172-3 §2.4.2.3).
  switch (bitrate) {
    case 32000: case 48000: case 56000: case 80000:
      return channels == 1;
    case 224000: case 256000: case 320000: case 384000:
      return channels == 2;
    case 64000: case 96000: case 112000: case 128000: case 160000: case 192000:
      return channels == 1 || channels == 2;
    default:
      return false;
  }
}

FfmpegProcess::FfmpegProcess(QObject* parent):QObject(parent),process_(this),deadline_(this),forceStop_(this) {
  deadline_.setSingleShot(true);
  forceStop_.setSingleShot(true);
  connect(&deadline_,&QTimer::timeout,this,[this]{stop(FfmpegJobState::TimedOut);});
  connect(&forceStop_,&QTimer::timeout,this,[this]{
    if(process_.state()!=QProcess::NotRunning){process_.kill();}
  });
  connect(&process_,&QProcess::started,this,[this]{
    if(stopCause_){process_.terminate();return;}
    state_=FfmpegJobState::Running;
    if (rangeInput_) {
      const bool sent = push(rangeDescriptor_) == rangeDescriptor_.size();
      rangeDescriptor_.clear();
      if (!sent || !finishInput()) { stop(FfmpegJobState::Failed); }
    }
  });
  connect(&process_, &QProcess::bytesWritten, this, [this](qint64 count) {
    writtenBytes_ += count;
    if (count > 0) { extendActivityDeadline(); }
    if (inputClosed_ && writtenBytes_ == submittedBytes_) { process_.closeWriteChannel(); }
  });
  connect(&process_,&QProcess::readyReadStandardOutput,this,[this]{readProgress();});
  connect(&process_,&QProcess::readyReadStandardError,this,[this]{readDiagnostic();});
  connect(&process_,&QProcess::errorOccurred,this,[this](QProcess::ProcessError error){
    if(error==QProcess::FailedToStart){failToStart();}
    else if(error==QProcess::ReadError||error==QProcess::WriteError){stop(FfmpegJobState::Failed);}
  });
  connect(&process_,&QProcess::finished,this,[this](int code,QProcess::ExitStatus exit){finish(code,exit);});
}
FfmpegProcess::~FfmpegProcess() {
  process_.disconnect(this);
  if(process_.state()!=QProcess::NotRunning){
    process_.kill();
    process_.waitForFinished(3000);
  }
}

std::expected<void,QString> FfmpegProcess::start(const FfmpegJob& job, const FfmpegRangeSource* range) {
  if(QThread::currentThread()!=thread()||state_!=FfmpegJobState::Idle){
    return std::unexpected(QStringLiteral("Media process owner is unavailable"));
  }
  const auto source=containerName(job.input, true),target=containerName(job.output);
  auto descriptor = range ? rangeDescriptor(*range) : QByteArray{};
  if(source.isEmpty()||target.isEmpty()||
      (range && (job.input != FfmpegContainer::Mp4 || descriptor.isEmpty() || descriptor.size() > maxChunk)) ||
      (job.geometry && (job.videoBounds || !validGeometry(*job.geometry))) ||
      (job.videoBounds && !validVideoBounds(*job.videoBounds)) ||
      (job.audioBounds && !validAudioBounds(*job.audioBounds)) ||
      (job.mpeg2 && !validMpeg2(job)) || (job.output == FfmpegContainer::MpegProgramStream && !job.mpeg2) ||
      (job.h264Profile && job.mpeg4Profile) ||
      (job.mpeg4Profile && job.videoBounds &&
          (job.videoBounds->width > 640 || job.videoBounds->height > 480)) ||
      ((job.h264Profile || job.mpeg4Profile) && (job.output != FfmpegContainer::Mp4 || !job.requireAudio ||
          !job.videoBounds || !job.audioBounds || job.fragmentMp4)) ||
      (job.fragmentMp4 && job.output != FfmpegContainer::Mp4) ||
      job.deadline<=std::chrono::milliseconds(0)||job.deadline>std::chrono::hours(1)){
    return std::unexpected(QStringLiteral("Media job or pinned executable is invalid"));
  }
  work_=std::make_unique<QTemporaryDir>(QDir::tempPath()+QStringLiteral("/biglybtc-transcode-XXXXXX"));
  if(!work_->isValid()){
    work_.reset();
    return std::unexpected(QStringLiteral("Cannot create owned media output directory"));
  }
#ifdef _WIN32
  const QString executable = work_->filePath(QStringLiteral("ffmpeg.exe"));
#else
  const QString executable = work_->filePath(QStringLiteral("ffmpeg"));
#endif
  if(!stageMediaProgram(job.program, executable)){
    work_.reset();
    return std::unexpected(QStringLiteral("Cannot stage the pinned media executable"));
  }
  output_=work_->filePath(QStringLiteral("output.media"));
  fragmentMp4_ = job.fragmentMp4;
  rangeInput_ = range != nullptr;
  rangeDescriptor_ = std::move(descriptor);
  timeout_ = job.timeout;
  QStringList arguments{
    QStringLiteral("-nostdin"),QStringLiteral("-hide_banner"),QStringLiteral("-loglevel"),QStringLiteral("error"),
    QStringLiteral("-nostats"),QStringLiteral("-progress"),QStringLiteral("pipe:1"),
  };
  if (rangeInput_) {
    arguments.append({QStringLiteral("-xerror"), QStringLiteral("-abort_on"), QStringLiteral("empty_output_stream"),
        QStringLiteral("-protocol_whitelist"), QStringLiteral("pipe,http,tcp"),
        QStringLiteral("-f"), QStringLiteral("concat"), QStringLiteral("-safe"), QStringLiteral("0")});
  } else {
    arguments << QStringLiteral("-protocol_whitelist") << QStringLiteral("pipe") << QStringLiteral("-f") << source;
  }
  if (job.input == FfmpegContainer::Mp4 && !rangeInput_) {
    arguments << QStringLiteral("-enable_drefs") << QStringLiteral("0")
        << QStringLiteral("-use_absolute_path") << QStringLiteral("0");
  }
  if (fragmentMp4_) {
    arguments << QStringLiteral("-probesize") << QStringLiteral("262144")
        << QStringLiteral("-analyzeduration") << QStringLiteral("1000000");
  }
  const auto videoCodec = job.mpeg2 ? QStringLiteral("mpeg2video") :
      job.mpeg4Profile ? QStringLiteral("mpeg4") : QStringLiteral("libx264");
  arguments.append({
    QStringLiteral("-i"),QStringLiteral("pipe:0"),
    QStringLiteral("-map"),job.h264Profile || job.mpeg4Profile || job.mpeg2
        ? QStringLiteral("0:V:0") : QStringLiteral("0:v:0"),
    QStringLiteral("-map"),
    job.requireAudio ? QStringLiteral("0:a:0") : QStringLiteral("0:a:0?"),
    QStringLiteral("-c:v"),videoCodec,
    QStringLiteral("-threads"),QStringLiteral("1"),
    QStringLiteral("-pix_fmt"),QStringLiteral("yuv420p"),
    QStringLiteral("-c:a"),job.mpeg2 ? QStringLiteral("mp2") : QStringLiteral("aac"),
  });
  if (const auto& config = job.mpeg2) {
    const auto kilobits = [](int value) { return QString::number(value) + u'k'; };
    arguments.append({QStringLiteral("-b:v"), kilobits(config->videoBitrateKbps),
        QStringLiteral("-maxrate"), kilobits(config->maximumVideoBitrateKbps),
        QStringLiteral("-bufsize"), kilobits(config->videoBufferKbits)});
  } else if (job.mpeg4Profile) {
    const bool ps3 = *job.mpeg4Profile == FfmpegMpeg4Profile::PlayStation3Sd;
    // FFmpeg defaults to Simple Profile Level 1, which cannot represent the
    // SD presets. ISO/IEC 14496-2 Amd.2 allows 80 and 112 units of 16,384
    // buffer bits for Levels 4a and 5, respectively.
    arguments.append({
        QStringLiteral("-profile:v"), QStringLiteral("0"),
        QStringLiteral("-level:v"), ps3 ? QStringLiteral("4") : QStringLiteral("5"),
        QStringLiteral("-b:v"), ps3 ? QStringLiteral("1500k") : QStringLiteral("2500k"),
        QStringLiteral("-maxrate"), ps3 ? QStringLiteral("2500k") : QStringLiteral("5000k"),
        QStringLiteral("-bufsize"), ps3 ? QStringLiteral("1310720") : QStringLiteral("1835008"),
        QStringLiteral("-fpsmax"), QStringLiteral("30"),
    });
  } else if (job.h264Profile) {
    // Translate the shipped libx264 presets and overrides to the pinned FFmpeg.
    // Let x264 signal the level appropriate to the encoded dimensions and rate.
    const bool high = *job.h264Profile == FfmpegH264Profile::High;
    arguments.append({
        QStringLiteral("-preset"), QStringLiteral("medium"), QStringLiteral("-profile:v"),
        high ? QStringLiteral("high") : QStringLiteral("baseline"),
        QStringLiteral("-g"), QStringLiteral("50"), QStringLiteral("-bf"), high ? QStringLiteral("4") : QStringLiteral("0"),
        QStringLiteral("-coder:v"), high ? QStringLiteral("cabac") : QStringLiteral("vlc"),
        QStringLiteral("-refs"), high ? QStringLiteral("4") : QStringLiteral("2"),
        QStringLiteral("-maxrate"), high ? QStringLiteral("15000k") : QStringLiteral("12000k"),
        QStringLiteral("-bufsize"), high ? QStringLiteral("8000k") : QStringLiteral("10000k"),
        QStringLiteral("-crf"), QStringLiteral("20"), QStringLiteral("-motion-est"), QStringLiteral("umh"),
    });
    if (high) {
      // Both console profiles declare 30 fps. Let lower-rate inputs keep their cadence.
      arguments.append({
          QStringLiteral("-fpsmax"), QStringLiteral("30"), QStringLiteral("-keyint_min"), QStringLiteral("25"),
          QStringLiteral("-qmin"), QStringLiteral("10"),
          QStringLiteral("-qmax"), QStringLiteral("51"), QStringLiteral("-qdiff"), QStringLiteral("4"),
          QStringLiteral("-direct-pred"), QStringLiteral("spatial"), QStringLiteral("-partitions"),
          QStringLiteral("i8x8,i4x4,p8x8,b8x8"), QStringLiteral("-x264-params"),
          QStringLiteral("weightp=2:8x8dct=1:mixed-refs=1:fast-pskip=1:mbtree=1"),
      });
    } else {
      arguments << QStringLiteral("-x264-params") << QStringLiteral("weightp=0:8x8dct=0:mbtree=1");
    }
  } else {
    arguments << QStringLiteral("-preset") << QStringLiteral("ultrafast");
  }
  if (job.geometry) {
    const auto& video = *job.geometry;
    auto filter = QStringLiteral("scale=%1:%2").arg(video.width).arg(video.height);
    if (video.padX || video.padY) {
      filter += QStringLiteral(",pad=%1:%2:%3:%4").arg(video.width + 2 * video.padX).arg(video.height + 2 * video.padY)
          .arg(video.padX).arg(video.padY);
    }
    arguments << QStringLiteral("-vf") << filter;
    if (video.display) {
      arguments << QStringLiteral("-aspect") << QStringLiteral("%1:%2").arg(video.display->numerator).arg(video.display->denominator);
    }
  } else if (job.videoBounds) {
    arguments << QStringLiteral("-vf") << scaleWithinBounds(*job.videoBounds);
  }
  if (job.audioBounds) {
    const auto rates = job.mpeg2 ? std::span<const int>(job.mpeg2->audioSampleRates) : std::span<const int>(aacSampleRates);
    const bool stereoOnly = job.mpeg2 && !mpeg2AudioBitrateSupported(job.audioBounds->bitrate, 1);
    auto filter = audioWithinBounds(*job.audioBounds, rates, stereoOnly);
    if (job.mpeg2 && job.mpeg2->doubleVolume) { filter.prepend(QStringLiteral("volume=2,")); }
    arguments << QStringLiteral("-af") << filter;
    if (job.audioBounds->bitrate) {
      arguments << QStringLiteral("-b:a") << QString::number(job.audioBounds->bitrate);
    }
  }
  if (fragmentMp4_) {
    arguments << QStringLiteral("-movflags") << QStringLiteral("+frag_keyframe+empty_moov+default_base_moof")
        << QStringLiteral("-frag_duration") << QStringLiteral("1000000")
        << QStringLiteral("-flush_packets") << QStringLiteral("1");
  }
  arguments<<QStringLiteral("-f")<<target<<QStringLiteral("-n")<<output_;
  QProcessEnvironment environment;
  environment.insert(QStringLiteral("LANG"),QStringLiteral("C.UTF-8"));
  process_.setProcessEnvironment(environment);
  process_.setWorkingDirectory(work_->path());
  process_.setProgram(executable);
  process_.setArguments(arguments);
  state_=FfmpegJobState::Starting;
  deadline_.start(job.deadline);
  process_.start(QIODevice::ReadWrite);
  return {};
}

qint64 FfmpegProcess::push(QByteArrayView bytes) {
  if(QThread::currentThread()!=thread()||state_!=FfmpegJobState::Running||inputClosed_||
      bytes.empty()||bytes.size()>maxChunk||bytes.size()>std::numeric_limits<qint64>::max()-submittedBytes_){return -1;}
  if(bytes.size()>maxQueued-process_.bytesToWrite()){return 0;}
  const auto accepted = process_.write(bytes.data(), bytes.size());
  if(accepted > 0){submittedBytes_ += accepted;}
  return accepted;
}

bool FfmpegProcess::finishInput() {
  if(QThread::currentThread()!=thread()||state_!=FfmpegJobState::Running||inputClosed_){return false;}
  inputClosed_=true;
  // Close the Windows pipe after the queued writes have reached it.
  if (writtenBytes_ == submittedBytes_) { process_.closeWriteChannel(); }
  return true;
}

bool FfmpegProcess::cancel() {
  if(QThread::currentThread()!=thread()||
      (state_!=FfmpegJobState::Starting&&state_!=FfmpegJobState::Running)){return false;}
  stop(FfmpegJobState::Cancelled);
  return true;
}

void FfmpegProcess::stop(FfmpegJobState cause) {
  if(stopCause_||(state_!=FfmpegJobState::Starting&&state_!=FfmpegJobState::Running)){return;}
  stopCause_=cause;
  state_=FfmpegJobState::Stopping;
  deadline_.stop();
  process_.terminate();
  forceStop_.start(stopGrace);
}

void FfmpegProcess::readProgress() {
  const auto bytes=process_.readAllStandardOutput();
  qsizetype first=0;
  while(first<bytes.size()){
    const auto end=bytes.indexOf('\n',first);
    const auto count=(end<0?bytes.size():end)-first;
    if(count>maxPending-pending_.size()){
      pending_.clear();
      stop(FfmpegJobState::Failed);
      return;
    }
    pending_.append(bytes.constData()+first,count);
    if(end<0){return;}
    if(pending_.endsWith('\r')){pending_.chop(1);}
    const auto line=QString::fromLatin1(pending_);
    pending_.clear();
    const auto status = progress_.consume(line);
    if(status==FfmpegProgressLine::Malformed){
      stop(FfmpegJobState::Failed);
      return;
    }
    if (status == FfmpegProgressLine::Sample && timeout_ == FfmpegTimeout::Inactivity) {
      recordEncodingProgress(*progress_.latest());
    }
    first=end+1;
  }
}
void FfmpegProcess::recordEncodingProgress(const FfmpegProgressSample& sample) {
  const std::array positions{sample.frames.value_or(0), sample.elapsedMicroseconds.value_or(0),
      sample.outputBytes.value_or(0)};
  bool advanced = false;
  for (std::size_t index = 0; index < positions.size(); ++index) {
    if (positions[index] > encodedProgress_[index]) {
      encodedProgress_[index] = positions[index];
      advanced = true;
    }
  }
  if (advanced) { extendActivityDeadline(); }
}

void FfmpegProcess::extendActivityDeadline() {
  if (timeout_ == FfmpegTimeout::Inactivity && state_ == FfmpegJobState::Running) { deadline_.start(); }
}

void FfmpegProcess::rangeProgress() {
  if (rangeInput_ && QThread::currentThread() == thread()) { extendActivityDeadline(); }
}

void FfmpegProcess::readDiagnostic() {
  const auto raw=process_.readAllStandardError();
  const auto left=maxDiagnostic-diagnostics_.size();
  if(left>0){diagnostics_.append(raw.constData(), std::min(left, raw.size()));}
}
void FfmpegProcess::finish(int code,QProcess::ExitStatus exit) {
  readProgress();
  readDiagnostic();
  deadline_.stop();
  forceStop_.stop();
  const auto& final=progress_.latest();
  if(stopCause_){state_=*stopCause_;}
  else if(exit==QProcess::NormalExit&&inputClosed_&&submittedBytes_>0&&writtenBytes_==submittedBytes_&&
      pending_.isEmpty()&&progress_.complete(code,false)&&final&&final->outputBytes&&
      (ownedOutput_ = openOutput(output_, *final->outputBytes)) &&
      (!growingOutput_ || sameOutput(*growingOutput_, *ownedOutput_))) {
    state_=FfmpegJobState::Produced;
    return;
  }else{
    state_=FfmpegJobState::Failed;
  }
  growingOutput_.reset();
  ownedOutput_.reset();
  work_.reset();
  output_.clear();
}

void FfmpegProcess::failToStart() {
  diagnostics_ = process_.errorString().toUtf8().left(maxDiagnostic);
  deadline_.stop();
  forceStop_.stop();
  state_=stopCause_.value_or(FfmpegJobState::Failed);
  work_.reset();
  output_.clear();
}
QString FfmpegProcess::diagnostics() const {
  auto detail = QString::fromUtf8(diagnostics_);
  if (rangeInput_) {
    static const QRegularExpression credential(QStringLiteral("transcoder:[0-9a-f]{1,32}"));
    detail.replace(credential, QStringLiteral("transcoder:[redacted]"));
  }
  return detail;
}
QString FfmpegProcess::resultFile()const {
  return QThread::currentThread()==thread()&&state_==FfmpegJobState::Produced?output_:QString{};
}

std::shared_ptr<QFile> FfmpegProcess::resultHandle() const {
  return QThread::currentThread() == thread() && state_ == FfmpegJobState::Produced ? ownedOutput_ : nullptr;
}

std::shared_ptr<QFile> FfmpegProcess::progressiveHandle() {
  if (QThread::currentThread() != thread() || !fragmentMp4_) { return {}; }
  if (state_ == FfmpegJobState::Produced) { return ownedOutput_; }
  if (state_ != FfmpegJobState::Running) { return {}; }
  if (!growingOutput_) { growingOutput_ = openOutput(output_, std::nullopt); }
  return growingOutput_;
}

} // namespace biglybtc::media
