// SPDX-License-Identifier: GPL-2.0-or-later
#include "torrent_media_info.hpp"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QTemporaryFile>
#include <algorithm>
#include <limits>
#ifdef __linux__
#include <unistd.h>
#endif

namespace biglybtc::media {
namespace {
constexpr std::uint64_t maxWindow = 16 * 1024 * 1024;
constexpr std::uint64_t tailChunk = 64 * 1024;
constexpr qsizetype maxReport = 1024 * 1024;

QString sourceUnavailable() {
  return QObject::tr("The selected media file is no longer available.");
}

bool usableReport(const QJsonArray& tracks) {
  return std::ranges::any_of(tracks, [](const auto& value) {
    const auto track = value.toObject();
    const auto type = track.value(QStringLiteral("@type")).toString();
    return (type == QStringLiteral("Video") || type == QStringLiteral("Audio") ||
        type == QStringLiteral("Image")) && !track.value(QStringLiteral("Format")).toString().isEmpty();
  });
}

bool supportsSparseSample(const QTemporaryDir& work) {
#ifdef __linux__
  // Probe the actual job volume before writing beyond the head. Filesystems
  // without sparse extents can allocate every byte through the tail offset.
  constexpr qint64 probeBytes = 512 * 1024;
  QTemporaryFile probe(work.filePath(QStringLiteral("sparse-XXXXXX")));
  if (!probe.open() || !probe.seek(probeBytes - 1) || !probe.putChar('x') || !probe.flush() ||
      ::fdatasync(probe.handle()) != 0) {
    return false;
  }
  return ::lseek(probe.handle(), 0, SEEK_HOLE) == 0 &&
      ::lseek(probe.handle(), 0, SEEK_DATA) >= probeBytes / 2;
#else
  Q_UNUSED(work);
  return false;
#endif
}
} // namespace

TorrentMediaInfo::TorrentMediaInfo(std::weak_ptr<engine::PersistentSession> session, Selection source,
    std::stop_token stop, Completion completion)
    : session_(std::move(session)), source_(std::move(source)), stop_(stop), completion_(std::move(completion)) {
  connect(&process_, &QProcess::readyReadStandardOutput, this, [this] { readOutput(); });
  connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
    processFinished(code, status);
  });
  connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart || error == QProcess::ReadError) {
      finish(std::unexpected(tr("Could not run MediaInfo.")));
    }
  });
}

TorrentMediaInfo::~TorrentMediaInfo() {
  process_.disconnect(this);
  if (process_.state() != QProcess::NotRunning) {
    process_.kill();
    process_.waitForFinished(3000);
  }
}

std::expected<void, QString> TorrentMediaInfo::start(const MediaProgram& program) {
#ifndef __linux__
  Q_UNUSED(program);
  return std::unexpected(tr("MediaInfo isolation is unavailable on this platform."));
#else
  const QString sandbox = QStringLiteral("/usr/bin/bwrap");
  if (!QFileInfo(sandbox).isExecutable()) {
    return std::unexpected(tr("MediaInfo requires Bubblewrap to isolate media references."));
  }
  const auto session = session_.lock();
  if (work_ || !completion_ || !session || stop_.stop_requested()) {
    return std::unexpected(sourceUnavailable());
  }
  const auto bytes = session->verifiedFileSize(source_);
  if (!bytes || *bytes == 0 || *bytes > std::numeric_limits<qint64>::max()) {
    return std::unexpected(sourceUnavailable());
  }
  size_ = *bytes;
  tailBegin_ = size_;
  work_ = std::make_unique<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/biglybtc-media-info-XXXXXX"));
  if (!work_->isValid()) {
    return std::unexpected(tr("Could not create a temporary media sample."));
  }
  const auto executable = work_->filePath(QStringLiteral("mediainfo"));
  if (!stageMediaProgram(program, executable)) {
    return std::unexpected(tr("Could not verify the configured MediaInfo executable."));
  }
  sample_.setFileName(work_->filePath(QStringLiteral("sample.media")));
  if (!sample_.open(QIODevice::ReadWrite | QIODevice::NewOnly)) {
    return std::unexpected(tr("Could not create a temporary media sample."));
  }
  QProcessEnvironment environment;
  environment.insert(QStringLiteral("LANG"), QStringLiteral("C.UTF-8"));
  process_.setProcessEnvironment(environment);
  // MediaInfo follows references in some formats. Expose only the sample and
  // the system runtime, inside a separate network namespace and read-only root.
  QStringList arguments{
      QStringLiteral("--unshare-all"), QStringLiteral("--die-with-parent"), QStringLiteral("--new-session"),
      QStringLiteral("--ro-bind"), QStringLiteral("/usr/lib"), QStringLiteral("/usr/lib"),
      QStringLiteral("--ro-bind-try"), QStringLiteral("/usr/lib64"), QStringLiteral("/usr/lib64"),
      QStringLiteral("--symlink"), QStringLiteral("usr/lib"), QStringLiteral("/lib"),
      QStringLiteral("--symlink"), QStringLiteral("usr/lib64"), QStringLiteral("/lib64"),
      QStringLiteral("--ro-bind"), work_->path(), QStringLiteral("/work"),
      QStringLiteral("--size"), QStringLiteral("16777216"), QStringLiteral("--tmpfs"), QStringLiteral("/tmp"),
      QStringLiteral("--remount-ro"), QStringLiteral("/"), QStringLiteral("--chdir"), QStringLiteral("/work"),
      QStringLiteral("--"), QStringLiteral("/work/mediainfo"),
      QStringLiteral("--Output=JSON"), QStringLiteral("--Internet=No"),
      QStringLiteral("--File_TestContinuousFileNames=0"), QStringLiteral("--File_TestDirectory=0"),
      QStringLiteral("--File_CheckSideCarFiles=0"), QStringLiteral("/work/sample.media")};
  process_.setProgram(sandbox);
  process_.setArguments(arguments);
  process_.setUnixProcessParameters(QProcess::UnixProcessFlag::CloseFileDescriptors);
  process_.setStandardInputFile(QProcess::nullDevice());
  process_.setStandardErrorFile(QProcess::nullDevice());
  deadline_ = std::chrono::steady_clock::now() + std::chrono::minutes(3);
  return {};
#endif
}

bool TorrentMediaInfo::poll() {
  loop_.processEvents(QEventLoop::AllEvents, QDeadlineTimer(std::chrono::milliseconds(5)));
  pump();
  return !completion_ && process_.state() == QProcess::NotRunning;
}

bool TorrentMediaInfo::openRange(std::uint64_t begin, std::uint64_t end) {
  const auto header = "bytes=" + std::to_string(begin) + "-" + std::to_string(end - 1);
  auto range = TorrentHttpBody::open(session_, source_, MediaHttpMethod::Get, header);
  if (!range || !sample_.seek(static_cast<qint64>(begin))) {
    finish(std::unexpected(tr("Could not read the verified media sample.")));
    return false;
  }
  range_ = std::move(*range);
  lastRead_ = std::chrono::steady_clock::now();
  return true;
}

std::uint64_t TorrentMediaInfo::tailTarget() const {
  return std::max(headEnd_, size_ - std::min(size_, window_));
}

bool TorrentMediaInfo::switchSampleEnd() {
  if (sampleTail_ || !tailSupported_) {
    const auto largerWindow = std::min(window_ * 2, maxWindow);
    if (headEnd_ >= std::min(largerWindow, tailBegin_)) { return false; }
    window_ = largerWindow;
    sampleTail_ = false;
    return true;
  }
  if (tailBegin_ <= tailTarget()) { return false; }
  sampleTail_ = true;
  return true;
}

void TorrentMediaInfo::pump() {
  if (!completion_) { return; }
  const auto session = session_.lock();
  if (stop_.stop_requested() || !session || !session->verifiedFileSize(source_)) {
    finish(std::unexpected(sourceUnavailable()));
    return;
  }
  if (std::chrono::steady_clock::now() >= deadline_) {
    finish(std::unexpected(tr("Media analysis timed out.")));
    return;
  }
  if (process_.state() != QProcess::NotRunning) { return; }
  if (!range_) {
    if (sampleTail_) {
      // Read the suffix backwards in bounded chunks. Keep the verified
      // prefix of each chunk when the rest stalls or we sample the header.
      if (!tailChunkPending_) {
        tailChunkStart_ = tailBegin_ - std::min(tailBegin_ - tailTarget(), tailChunk);
        tailWriteOffset_ = tailChunkStart_;
        tailChunkPending_ = true;
      }
      const auto begin = std::max(headEnd_, tailWriteOffset_);
      if (begin > headEnd_ && !sparse_) {
        if (!supportsSparseSample(*work_)) {
          tailSupported_ = false;
          if (!switchSampleEnd()) {
            finish(std::unexpected(tr("The temporary directory does not support sparse media samples.")));
          }
          return;
        }
        if (!sample_.resize(static_cast<qint64>(size_))) {
          finish(std::unexpected(tr("Could not size the sparse media sample.")));
          return;
        }
        sparse_ = true;
      }
      if (!openRange(begin, tailBegin_)) { return; }
    } else if (!openRange(headEnd_, std::min(window_, tailBegin_))) {
      return;
    }
  }
  auto bytes = range_->read(TorrentHttpBody::maximumChunkBytes);
  if (!bytes) {
    finish(std::unexpected(QString::fromStdString(bytes.error().message)));
    return;
  }
  if (!*bytes) {
    if (std::chrono::steady_clock::now() - lastRead_ < std::chrono::milliseconds(750)) { return; }
    // A partial header or a verified suffix may already contain enough
    // metadata. Probe each changed sample even if the next piece never arrives.
    if (sampleChanged_) {
      range_.reset();
      probe(true);
    } else if (headEnd_ != 0 && switchSampleEnd()) {
      range_.reset();
    }
    return;
  }
  if ((*bytes)->empty()) {
    range_.reset();
    if (sampleTail_) {
      tailBegin_ = std::max(headEnd_, tailChunkStart_);
      tailChunkPending_ = false;
      if (tailBegin_ > tailTarget()) { return; }
    }
    probe();
    return;
  }
  const auto count = static_cast<qint64>((*bytes)->size());
  if (sample_.write((*bytes)->data(), count) != count) {
    finish(std::unexpected(tr("Could not write the verified media sample.")));
    return;
  }
  if (sampleTail_) {
    tailWriteOffset_ = std::max(headEnd_, tailWriteOffset_) + static_cast<std::uint64_t>(count);
  } else {
    headEnd_ += static_cast<std::uint64_t>(count);
  }
  sampleChanged_ = true;
  lastRead_ = std::chrono::steady_clock::now();
}

void TorrentMediaInfo::probe(bool stalled) {
  if (!sample_.flush()) {
    finish(std::unexpected(tr("Could not write the verified media sample.")));
    return;
  }
  stalledProbe_ = stalled;
  sampleChanged_ = false;
  output_.clear();
  process_.start(QIODevice::ReadOnly);
}

void TorrentMediaInfo::readOutput() {
  const auto data = process_.readAllStandardOutput();
  if (!completion_) { return; }
  if (data.size() > maxReport - output_.size()) {
    finish(std::unexpected(tr("MediaInfo returned too much data.")));
    return;
  }
  output_.append(data);
}

void TorrentMediaInfo::processFinished(int code, QProcess::ExitStatus status) {
  readOutput();
  if (!completion_) {
    work_.reset();
    return;
  }
  if (code != 0 || status != QProcess::NormalExit) {
    finish(std::unexpected(tr("MediaInfo could not analyze the selected file.")));
    return;
  }
  const auto session = session_.lock();
  if (!session || !session->verifiedFileSize(source_)) {
    finish(std::unexpected(sourceUnavailable()));
    return;
  }
  const auto document = QJsonDocument::fromJson(output_);
  if (!document.isObject()) {
    finish(std::unexpected(tr("MediaInfo returned an invalid report.")));
    return;
  }
  const auto tracks = document.object().value(QStringLiteral("media")).toObject().value(QStringLiteral("track")).toArray();
  if (usableReport(tracks)) {
    finish(Report{tracks, headEnd_ != tailBegin_});
    return;
  }
  if (!switchSampleEnd() && !stalledProbe_) {
    finish(std::unexpected(tailSupported_ ? tr("Could not identify media tracks in the verified sample.") :
        tr("Could not identify media tracks. The temporary directory does not support sparse media samples.")));
  }
}

void TorrentMediaInfo::finish(Result result) {
  if (!completion_) { return; }
  range_.reset();
  sample_.close();
  if (process_.state() != QProcess::NotRunning) {
    process_.kill();
  } else {
    work_.reset();
  }
  const auto completion = std::exchange(completion_, {});
  if (!stop_.stop_requested()) { completion(std::move(result)); }
}

} // namespace biglybtc::media
