// SPDX-License-Identifier: GPL-2.0-or-later
#include "headless_console.hpp"

#include "session_bridge.hpp"

#include <QSet>
#include <QSocketNotifier>
#include <QTimer>
#include <algorithm>
#include <iostream>
#ifndef _WIN32
#include <cerrno>
#include <unistd.h>
#endif

namespace biglybtc::app {
namespace {
void print(const QString& text) {
  std::cout << text.toUtf8().constData() << std::endl;
}

QString terminalText(QString text) {
  for (qsizetype index = 0; index < text.size(); ++index) {
    if (!text.at(index).isPrint()) { text[index] = QLatin1Char(' '); }
  }
  return text;
}
} // namespace

HeadlessConsole::HeadlessConsole(SessionBridge& bridge, std::function<bool()> close)
    : bridge_(bridge), close_(std::move(close)) {
#ifndef _WIN32
  input_ = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
  input_->setEnabled(false);
  connect(input_, &QSocketNotifier::activated, this, [this] { readInput(); });
  connect(&bridge_, &SessionBridge::snapshotReady, this, [this](ui::Presentation value) {
    if (!bridge_.busy()) { library_ = std::move(value); }
  });
  connect(&bridge_, &SessionBridge::busyChanged, this, [this](bool busy) {
    if (!ready_) { return; }
    if (busy) { input_->setEnabled(false); }
    else { QTimer::singleShot(0, this, [this] { drain(); }); }
  });
  connect(&bridge_, &SessionBridge::sessionCloseFailed, this, [this] { closing_ = false; });
#endif
}

void HeadlessConsole::start() {
  ready_ = true;
  print(QStringLiteral("BiglyBTC console ready. Enter help for commands."));
  drain();
}

void HeadlessConsole::readInput() {
#ifndef _WIN32
  char bytes[1024];
  ssize_t count;
  do { count = ::read(STDIN_FILENO, bytes, sizeof bytes); } while (count < 0 && errno == EINTR);
  if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { return; }
  if (count > 0) { pending_.append(bytes, static_cast<qsizetype>(count)); }
  else { eof_ = true; }
  if (pending_.size() > 8192) {
    print(QStringLiteral("Console input exceeds the line limit."));
    pending_.clear();
    eof_ = true;
  }
  drain();
#endif
}

void HeadlessConsole::drain() {
  if (!input_) { return; }
  while (!closing_ && !bridge_.busy()) {
    auto newline = pending_.indexOf('\n');
    if (newline < 0) {
      if (eof_ && !pending_.isEmpty()) { newline = pending_.size(); }
      else {
        if (eof_ && !eofHandled_) {
          eofHandled_ = true;
          closing_ = close_();
        }
        break;
      }
    }
    const auto line = pending_.first(newline);
    pending_.remove(0, std::min(newline + 1, pending_.size()));
    execute(line);
  }
  input_->setEnabled(!eof_ && !closing_ && !bridge_.busy());
}

void HeadlessConsole::execute(const QByteArray& line) {
  const auto command = QString::fromUtf8(line).simplified();
  if (command.isEmpty()) { return; }
  const auto parts = command.split(u' ');
  const auto method = parts.first().toLower();
  if (method == u"help" || method == u"?") {
    print(QStringLiteral("show|sh torrents|t\nstart|s|stop|h|queue|q|forcestart NUMBER|all|hash HASH\nquit"));
  } else if ((method == u"show" || method == u"sh") && parts.size() == 2 &&
      (parts[1].compare(u"torrents", Qt::CaseInsensitive) == 0 || parts[1].compare(u"t", Qt::CaseInsensitive) == 0)) {
    showTorrents();
  } else if (method == u"start" || method == u"s") {
    changeTorrents(parts, core::DownloadAction::Start);
  } else if (method == u"stop" || method == u"h") {
    changeTorrents(parts, core::DownloadAction::Stop);
  } else if (method == u"queue" || method == u"q") {
    changeTorrents(parts, core::DownloadAction::Queue);
  } else if (method == u"forcestart") {
    changeTorrents(parts, core::DownloadAction::ForceStart);
  } else if (method == u"quit" && parts.size() == 1) {
    closing_ = close_();
    if (closing_) { pending_.clear(); }
    else { print(QStringLiteral("The profile is busy. Retry quit.")); }
  } else {
    print(QStringLiteral("Unknown command. Enter help for commands."));
  }
}

void HeadlessConsole::showTorrents() {
  displayed_.clear();
  if (!library_ || library_->items.empty()) {
    print(QStringLiteral("No torrents."));
    return;
  }
  for (const auto& torrent : library_->items) {
    displayed_.push_back(torrent.hash);
    print(QStringLiteral("%1  %2  %3").arg(displayed_.size()).arg(terminalText(torrent.name), terminalText(torrent.state)));
  }
}

void HeadlessConsole::changeTorrents(const QStringList& parts, core::DownloadAction action) {
  if (!library_) { return; }
  QSet<QString> selected;
  bool all = false;
  if (parts.size() == 3 && parts[1].compare(u"hash", Qt::CaseInsensitive) == 0) {
    selected.insert(parts[2].toUpper());
  } else if (parts.size() == 2 && !displayed_.isEmpty()) {
    if (parts[1].compare(u"all", Qt::CaseInsensitive) == 0) {
      all = true;
      selected = QSet<QString>(displayed_.cbegin(), displayed_.cend());
    } else {
      bool valid = false;
      const auto ordinal = parts[1].toLongLong(&valid);
      if (valid && ordinal >= 1 && ordinal <= displayed_.size()) { selected.insert(displayed_[ordinal - 1]); }
    }
  }
  ui::DownloadTargets targets;
  for (const auto& item : library_->items) {
    if (item.hash.isEmpty() || !selected.remove(item.hash)) { continue; }
    if (all && !(item.actionMask & ui::downloadActionBit(action))) { continue; }
    targets.push_back({item.hash, library_->revision});
  }
  if (all && targets.empty()) {
    print(QStringLiteral("No displayed torrent is eligible for this command."));
    return;
  }
  if (targets.empty()) {
    print(QStringLiteral("No matching torrent. Enter show torrents to select a number."));
    return;
  }
  if (!bridge_.downloadAction(std::move(targets), action)) {
    print(QStringLiteral("The profile is busy. Retry the torrent command."));
  }
}
} // namespace biglybtc::app
