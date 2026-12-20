// SPDX-License-Identifier: GPL-2.0-or-later
#include "headless_console.hpp"

#include "session_bridge.hpp"

#include <QRegularExpression>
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
    if (bridge_.busy()) { return; }
    library_ = std::move(value);
    transferring_.clear();
    if (!library_) { return; }
    for (const auto& item : library_->items) {
      if (item.activeDownload) {
        transferring_.insert(item.hash, item.liveDownloadRate.value_or(0) > 0 || item.liveUploadRate.value_or(0) > 0);
      }
    }
  });
  connect(&bridge_, &SessionBridge::progressReady, this, [this](const ui::Telemetry& update) {
    if (bridge_.busy() || !library_ || update.target.generation != library_->revision ||
        update.down < 0 || update.up < 0) { return; }
    const auto row = transferring_.find(update.target.hash);
    if (row != transferring_.end()) { row.value() = update.down > 0 || update.up > 0; }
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
    print(QStringLiteral("show|sh torrents|t [active|a] [transferring|x] [error|e] [complete|c] [incomplete|i] [NUMBER|FIRST-LAST|FIRST-|GLOB]\nstart|s|stop|h|queue|q|forcestart NUMBER|all|hash HASH\nquit"));
  } else if ((method == u"show" || method == u"sh") && parts.size() >= 2 &&
      (parts[1].compare(u"torrents", Qt::CaseInsensitive) == 0 || parts[1].compare(u"t", Qt::CaseInsensitive) == 0)) {
    showTorrents(parts);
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

void HeadlessConsole::showTorrents(const QStringList& parts) {
  displayed_.clear();
  if (!library_ || library_->items.empty()) {
    print(QStringLiteral("No torrents."));
    return;
  }
  bool active = false, transferring = false, error = false, complete = false, incomplete = false;
  QString expression;
  for (qsizetype i = 2; i < parts.size(); ++i) {
    const auto option = parts[i].toLower();
    if (option == u"active" || option == u"a") { active = true; }
    else if (option == u"transferring" || option == u"x") { transferring = active = true; }
    else if (option == u"error" || option == u"e") { error = true; }
    else if (option == u"complete" || option == u"c") { complete = true; }
    else if (option == u"incomplete" || option == u"i") { incomplete = true; }
    else if (!expression.isEmpty() || option == u"dead" || option == u"d") {
      print(QStringLiteral("Unsupported torrent filter. Enter help for commands."));
      return;
    } else { expression = parts[i]; }
  }

  const auto& items = library_->items;
  std::size_t first = 1, last = items.size();
  QRegularExpression glob;
  bool matchName = false;
  if (!expression.isEmpty()) {
    // TorrentFilter.getTorrents(List, List) tries display names before ranges.
    // Java treats brackets and separators literally. Only * and ? are wildcards.
    auto pattern = QRegularExpression::escape(expression);
    pattern.replace(QStringLiteral("\\*"), QStringLiteral(".*"));
    pattern.replace(QStringLiteral("\\?"), QStringLiteral("."));
    glob = QRegularExpression(QRegularExpression::anchoredPattern(pattern), QRegularExpression::CaseInsensitiveOption);
    if (!glob.isValid()) {
      print(QStringLiteral("Invalid torrent name filter."));
      return;
    }
    const auto bounds = QRegularExpression(QStringLiteral("^([0-9]+)(-([0-9]*))?$")).match(expression);
    matchName = !bounds.hasMatch() || std::ranges::any_of(items, [&](const auto& torrent) {
      return glob.match(torrent.name).hasMatch();
    });
    if (!matchName) {
      first = bounds.captured(1).toInt();
      if (bounds.captured(2).isEmpty()) { last = first; }
      else if (!bounds.captured(3).isEmpty()) { last = bounds.captured(3).toInt(); }
      if (!first || first > items.size() || last < first) {
        print(QStringLiteral("Invalid torrent range."));
        return;
      }
      last = std::min(last, items.size());
    }
  }
  for (auto i = first - 1; i < last; ++i) {
    const auto& torrent = items[i];
    if (matchName && !glob.match(torrent.name).hasMatch()) { continue; }
    if (complete != incomplete && torrent.assumedComplete != complete) { continue; }
    if (active && !torrent.activeDownload) { continue; }
    if (error && !torrent.downloadError) { continue; }
    if (transferring && !transferring_.value(torrent.hash)) { continue; }
    displayed_.push_back(torrent.hash);
    print(QStringLiteral("%1  %2  %3").arg(displayed_.size()).arg(terminalText(torrent.name), terminalText(torrent.state)));
  }
  if (displayed_.isEmpty()) { print(QStringLiteral("No torrents.")); }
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
