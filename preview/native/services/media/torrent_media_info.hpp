// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "media_program.hpp"
#include "torrent_http_body.hpp"

#include <QEventLoop>
#include <QJsonArray>
#include <QProcess>
#include <QTemporaryDir>
#include <functional>
#include <stop_token>

namespace biglybtc::media {

// The report describes the selected file using only verified sample ranges.
// This job and its child process belong to the torrent owner thread.
class TorrentMediaInfo final : public QObject {
public:
  struct Report {
    QJsonArray tracks;
    bool sampled;
  };
  using Result = std::expected<Report, QString>;
  using Completion = std::function<void(Result)>;
  using Selection = engine::PersistentSession::VerifiedFileSelection;

  TorrentMediaInfo(std::weak_ptr<engine::PersistentSession>, Selection, std::stop_token, Completion);
  ~TorrentMediaInfo() override;
  std::expected<void, QString> start(const MediaProgram&);
  // Return true once the owner may destroy the completed job.
  bool poll();

private:
  void pump();
  void readOutput();
  void processFinished(int, QProcess::ExitStatus);
  void finish(Result);
  bool openRange(std::uint64_t begin, std::uint64_t end);
  std::uint64_t tailTarget() const;
  bool switchSampleEnd();
  void probe(bool stalled = false);

  std::weak_ptr<engine::PersistentSession> session_;
  Selection source_;
  std::stop_token stop_;
  Completion completion_;
  std::unique_ptr<QTemporaryDir> work_;
  std::unique_ptr<TorrentHttpBody> range_;
  QFile sample_;
  QEventLoop loop_;
  QProcess process_;
  QByteArray output_;
  std::uint64_t size_ = 0;
  std::uint64_t headEnd_ = 0, tailBegin_ = 0;
  std::uint64_t tailChunkStart_ = 0, tailWriteOffset_ = 0;
  static constexpr std::uint64_t initialWindow = 128 * 1024;
  std::uint64_t window_ = initialWindow;
  bool sampleTail_ = false;
  bool sampleChanged_ = false;
  bool tailChunkPending_ = false;
  bool stalledProbe_ = false;
  bool sparse_ = false;
  bool tailSupported_ = true;
  std::chrono::steady_clock::time_point lastRead_;
  std::chrono::steady_clock::time_point deadline_;
};

} // namespace biglybtc::media
