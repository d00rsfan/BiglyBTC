// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/download_action.hpp"
#include "library_model.hpp"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QStringList>
#include <functional>
#include <optional>

class QSocketNotifier;

namespace biglybtc::app {
class SessionBridge;

class HeadlessConsole final : public QObject {
public:
#ifdef _WIN32
  static constexpr bool supported = false;
#else
  static constexpr bool supported = true;
#endif
  HeadlessConsole(SessionBridge&, std::function<bool()> close);
  void start();
private:
  void readInput();
  void drain();
  void execute(const QByteArray& line);
  void addFiles(const QString&);
  void listFiles() const;
  QStringList found_, imports_;
  QString destination_;
  enum class ArchiveCommand { List, Show, Restore, Delete };
  struct ArchiveRequest {
    ArchiveCommand command;
    qsizetype index;
    quint64 session;
    QString hash;
  };
  std::optional<ArchiveRequest> archive_;
  void showTorrent(const QString&, const QStringList& sections);
  void showTorrents(const QStringList&, const QSet<QString>* idleSeeds = nullptr);
  void changeTorrents(const QStringList&, std::optional<core::DownloadAction>);
  quint64 session_ = 0, checkRequest_ = 0;
  bool checking_ = false, refreshAfterCheck_ = false, interactive_ = false;

  SessionBridge& bridge_;
  std::function<bool()> close_;
  ui::Presentation library_;
  struct LiveProgress {
    bool transferring = false;
    std::optional<ui::Telemetry> update{};
  };
  QHash<QString, LiveProgress> progress_;
  QStringList displayed_;
  QSocketNotifier* input_ = nullptr;
  QByteArray pending_;
  bool ready_ = false, closing_ = false, eof_ = false, eofHandled_ = false;
};
} // namespace biglybtc::app
