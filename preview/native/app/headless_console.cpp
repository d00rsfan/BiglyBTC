// SPDX-License-Identifier: GPL-2.0-or-later
#include "headless_console.hpp"
#include "biglybtc/application_settings.hpp"

#include "session_bridge.hpp"
#include "../engine/local_session.hpp"
#include "../engine/peer_snapshot.hpp"
#include "../engine/torrent_inspection.hpp"

#include <QDir>
#include <QDirListing>
#include <QFileInfo>
#include <QPointer>
#include <QLocale>

#include <QRegularExpression>
#include <QSet>
#include <QSocketNotifier>
#include <QTimer>
#include <algorithm>
#include <iostream>
#include <vector>
#include <tuple>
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

#ifndef _WIN32
void printArchive(const ui::DownloadArchivePacket& packet, qsizetype index) {
  if (!packet.error.isEmpty()) { print(terminalText(packet.error)); return; }
  if (packet.recovered) { print(QStringLiteral("Archive recovered from backup.")); }
  const auto size = [](qint64 bytes) {
    return bytes < 0 ? QStringLiteral("Not downloaded") : QLocale::c().formattedDataSize(bytes);
  };
  if (index == 0) {
    print(QStringLiteral("> -----"));
    qsizetype number = 0;
    for (const auto& row : packet.rows) {
      print(QString::number(++number) + u'\t' + terminalText(QString::fromStdString(row.metadata.name.value_or("?")))
          + QStringLiteral(" (") + size(row.metadata.size) + u')');
    }
    print(QStringLiteral("> -----"));
    return;
  }
  if (index < 1 || static_cast<std::size_t>(index) > packet.rows.size()) {
    print(QStringLiteral("Invalid archive index: %1").arg(index));
    return;
  }
  const auto& row = packet.rows[static_cast<std::size_t>(index - 1)];
  const auto& data = row.metadata;
  print(terminalText(QString::fromStdString(data.name.value_or("?"))) + QStringLiteral(" - hash=")
      + (row.hash ? QString::fromStdString(row.hash->hex()).toUpper() : QStringLiteral("?")));
  print(QStringLiteral("Files: %1").arg(data.fileEntries.size()));
  for (const auto& file : data.fileEntries) {
    auto path = QString::fromStdString(file.path.value_or("?"));
    if (file.relative && data.savePath && !data.savePath->empty()) {
      path = QDir(QString::fromStdString(*data.savePath)).filePath(path);
    }
    print(terminalText(path) + QStringLiteral(" - ") + (file.length ? size(*file.length) : QStringLiteral("?")));
  }
}
#endif

void printPieces(const engine::ConsolePieces* pieces) {
  print(QStringLiteral("Pieces"));
  if (!pieces) {
    print(QStringLiteral("Piece details unavailable."));
    return;
  }
  print(QStringLiteral("libtorrent priorities and availability (%1 of %2)").arg(pieces->rows.size()).arg(pieces->total));
  const auto number = [](int n) { return n < 0 ? QStringLiteral("?") : QString::number(n); };
  QString line;
  for (const auto& row : pieces->rows) {
    if (line.isEmpty()) { line = QString::number(row.index) + u' '; }
    else { line += QStringLiteral(", "); }
    line += QStringLiteral("pri=%1,avail=%2").arg(number(row.priority), number(row.availability));
    if (row.blocks > 0) {
      line += QStringLiteral(":blocks=%1,finished=%2,writing=%3,requested=%4")
          .arg(row.blocks).arg(row.finished).arg(row.writing).arg(row.requested);
    }
    if ((row.index + 1) % 10 == 0) { print(line); line.clear(); }
  }
  if (!line.isEmpty()) { print(line); }
  if (pieces->truncated) { print(QStringLiteral("Piece details truncated.")); }
}

void printPeers(const engine::PeerSnapshot* snapshot) {
  print(QStringLiteral("Peers"));
  if (!snapshot || snapshot->unavailable || snapshot->failed || !snapshot->admitted ||
      (!snapshot->downloading && !snapshot->seeding)) {
    print(QStringLiteral("Peer details unavailable."));
    return;
  }
  const auto connected = std::count_if(snapshot->peers.begin(), snapshot->peers.end(),
      [](const auto& peer) { return peer.state == 3; });
  print(snapshot->truncated ? QStringLiteral("Showing %1 connected peers (truncated).").arg(connected)
                            : QStringLiteral("Connected to %1 peers").arg(connected));
  for (const auto& peer : snapshot->peers) {
    if (peer.state != 3) { continue; }
    const auto protocol = peer.webSeed ? QStringLiteral("HTTP") :
        peer.utp ? QStringLiteral("uTP") : QStringLiteral("TCP");
    const auto up = qint64{peer.upRate} + peer.protocolUpRate;
    const auto down = qint64{peer.downRate} + peer.protocolDownRate;
    print(QStringLiteral("%1, in=%2, prot=%3, choked=%4, up=%5 B/s, down=%6 B/s, in_req=%7, out_req=%8")
        .arg(terminalText(QString::fromUtf8(peer.address)), peer.incoming ? QStringLiteral("Y") : QStringLiteral("N"),
            protocol, peer.remoteChoked ? QStringLiteral("Y") : QStringLiteral("N"),
            QString::number(up), QString::number(down), QString::number(peer.uploadRequests),
            QString::number(peer.downloadRequests)));
  }
}
void printFiles(const engine::TorrentDetails& torrent) {
  if (!torrent.creator.empty()) { print(QStringLiteral("Created by: ") + terminalText(QString::fromUtf8(torrent.creator))); }
  if (!torrent.comment.empty()) { print(QStringLiteral("Comment: ") + terminalText(QString::fromUtf8(torrent.comment))); }
  print(QStringLiteral("- Files Info -"));
  if (torrent.entries.empty()) { print(QStringLiteral("Info not available.")); }
  const auto count = torrent.entries.size();
  const bool stats = torrent.fileStatistics && torrent.fileStatistics->size() == count;
  const bool links = torrent.absoluteFilePaths && torrent.absoluteFilePaths->size() == count;
  for (std::size_t i = 0; i < count; ++i) {
    const auto& file = torrent.entries[i];
    const auto name = QFileInfo(QString::fromUtf8(links ? (*torrent.absoluteFilePaths)[i] : file.path)).fileName();
    const bool skipped = stats ? !(*torrent.fileStatistics)[i].wanted : file.skipped;
    const auto priority = stats ? (*torrent.fileStatistics)[i].priority : file.priority;
    const auto marker = skipped ? u'!' : priority > 0 ? u'+' : u'>';
    auto percent = QStringLiteral("n/a");
    if (stats && file.bytes > 0) {
      const auto downloaded = (*torrent.fileStatistics)[i].downloaded;
      if (downloaded >= 0 && downloaded <= file.bytes) {
        percent = QStringLiteral("%1%").arg(100.0 * static_cast<double>(downloaded) /
            static_cast<double>(file.bytes), 5, 'f', 1, QLatin1Char('0'));
      }
    }
    print(QStringLiteral("%1 (%2) %3  %4").arg(i + 1).arg(QChar(marker)).arg(percent, terminalText(name)));
  }
}
} // namespace

HeadlessConsole::HeadlessConsole(SessionBridge& bridge, std::function<bool()> close)
    : bridge_(bridge), close_(std::move(close)) {
#ifndef _WIN32
  interactive_ = ::isatty(STDIN_FILENO) != 0;
  input_ = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
  input_->setEnabled(false);
  connect(input_, &QSocketNotifier::activated, this, [this] { readInput(); });
  connect(&bridge_, &SessionBridge::columnLayoutSessionReady, this, [this](quint64 session) {
    session_ = session;
  });
  connect(&bridge_, &SessionBridge::downloadArchiveLoaded, this, [this](const ui::DownloadArchivePresentation& packet) {
    if (!archive_ || !packet || packet->session != archive_->session || closing_) { return; }
    const auto index = archive_->index;
    if (archive_->command == ArchiveCommand::List || archive_->command == ArchiveCommand::Show ||
        !packet->error.isEmpty() || static_cast<std::size_t>(index) > packet->rows.size()) {
      printArchive(*packet, index);
      archive_.reset();
      return;
    }
    const auto& target = packet->rows[static_cast<std::size_t>(index - 1)].hash;
    if (!packet->writable || !target || target->bytes().size() != 20 ||
        std::ranges::count(packet->rows, target, &core::ArchivedDownload::hash) != 1) {
      print(QStringLiteral("Archive entry unavailable for changes."));
      archive_.reset();
      return;
    }
    // loadDownloadArchive emits the packet while the profile worker is still
    // busy. Resume the operation by hash before draining another input line.
    archive_->hash = QString::fromStdString(target->hex());
  });
  connect(&bridge_, &SessionBridge::recheckReady, this, [this](const ui::RecheckPresentation& packet) {
    if (!checking_ || !packet || packet->key.session != session_ || packet->key.request != checkRequest_) { return; }
    if (packet->targetFinished || packet->terminal) {
      const bool saved = packet->stage == ui::RecheckStage::Finished && packet->pieceMapSaved && !packet->saveUncertain;
      print(QStringLiteral("Recheck %1 %2  %3").arg(terminalText(packet->target.hash),
          saved ? QStringLiteral("saved") : QStringLiteral("incomplete"), terminalText(packet->message)));
    }
    if (packet->terminal) {
      checking_ = false;
      refreshAfterCheck_ = true;
      QTimer::singleShot(0, this, [this] { drain(); });
    }
  });
  connect(&bridge_, &SessionBridge::snapshotReady, this, [this](ui::Presentation value) {
    if ((!ready_ && bridge_.busy()) || (value && library_ && value->revision < library_->revision)) { return; }
    library_ = std::move(value);
    progress_.clear();
    if (!library_) { return; }
    for (const auto& item : library_->items) {
      progress_.insert(item.hash, LiveProgress{item.activeDownload &&
          (item.liveDownloadRate.value_or(0) > 0 || item.liveUploadRate.value_or(0) > 0)});
    }
  });
  connect(&bridge_, &SessionBridge::progressReady, this, [this](const ui::Telemetry& update) {
    if (bridge_.busy() || !library_ || update.target.generation != library_->revision ||
        update.completed < 0 || update.down < 0 || update.up < 0) { return; }
    const auto row = progress_.find(update.target.hash);
    if (row != progress_.end()) { row.value() = LiveProgress{update.down > 0 || update.up > 0, update}; }
  });
  connect(&bridge_, &SessionBridge::busyChanged, this, [this](bool busy) {
    if (!ready_) { return; }
    if (!busy && archive_ && archive_->hash.isEmpty()) {
      archive_.reset();
      print(QStringLiteral("Archive unavailable."));
    }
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
  while (!closing_ && (!checking_ || interactive_) && !bridge_.busy()) {
    if (refreshAfterCheck_) {
      // Terminal progress can precede the worker's final library query.
      // Queue a refresh behind it before accepting any more commands.
      refreshAfterCheck_ = false;
      library_.reset();
      progress_.clear();
      if (bridge_.refresh()) { return; }
      print(QStringLiteral("Library refresh unavailable after recheck."));
    }
    if (archive_) {
      const auto request = std::move(*archive_);
      archive_.reset();
      // Java Archive.delete removes the stub only. Never request removal
      // of the original metainfo or downloaded files.
      const bool accepted = request.session == session_ && !request.hash.isEmpty() &&
          (request.command == ArchiveCommand::Restore
              ? bridge_.restoreArchivedDownloads(session_, {request.hash}, false)
              : request.command == ArchiveCommand::Delete &&
                  bridge_.removeArchivedDownloads(session_, {request.hash}, false, false));
      if (!accepted) { print(QStringLiteral("Archive change unavailable.")); }
      continue;
    }
    if (!imports_.isEmpty()) {
      const auto source = imports_.takeFirst();
      if (!source.startsWith(QStringLiteral("magnet:?"), Qt::CaseInsensitive)) {
        const QFileInfo file(source);
        if (!file.isFile() || file.isSymLink()) { print(QStringLiteral("Torrent file unavailable.")); continue; }
      }
      if (!bridge_.consoleAdd(source, destination_)) { print(QStringLiteral("Torrent import unavailable.")); }
      continue;
    }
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
  input_->setEnabled(!eof_ && !closing_ && (!checking_ || interactive_) && !bridge_.busy());
}

void HeadlessConsole::execute(const QByteArray& line) {
  const auto command = QString::fromUtf8(line).simplified();
  if (command.isEmpty()) { return; }
  const auto parts = command.split(u' ');
  const auto method = parts.first().toLower();
  if (method == u"add" || method == u"a") {
    if (checking_) { print(QStringLiteral("Wait for the recheck to finish.")); return; }
    if (line.contains('\0') || !line.isValidUtf8()) { print(QStringLiteral("Invalid input.")); return; }
    addFiles(QString::fromUtf8(line));
  } else if ((method == u"show" || method == u"sh") && parts.size() == 2 &&
      (parts[1].compare(u"files", Qt::CaseInsensitive) == 0 || parts[1].compare(u"f", Qt::CaseInsensitive) == 0)) {
    listFiles();
  } else if (method == u"archive" || method == u"ar") {
    const auto action = parts.value(1).toLower();
    auto operation = ArchiveCommand::List;
    qsizetype index = 0;
    if (action == u"show" || action == u"s") { operation = ArchiveCommand::Show; }
    else if (action == u"restore" || action == u"res") { operation = ArchiveCommand::Restore; }
    else if (action == u"delete" || action == u"del") { operation = ArchiveCommand::Delete; }
    else if (action != u"list" && action != u"l") {
      print(QStringLiteral("Unsupported archive command."));
      return;
    }
    if (parts.size() != (operation == ArchiveCommand::List ? 2 : 3)) {
      print(QStringLiteral("archive|ar list|l or archive|ar show|s|restore|res|delete|del NUMBER"));
      return;
    }
    if (operation != ArchiveCommand::List) {
      bool valid = false;
      index = parts[2].toInt(&valid);
      if (!valid || index < 1) {
        print(QStringLiteral("Invalid archive index: ") + terminalText(parts[2]));
        return;
      }
    }
    if (checking_ || !bridge_.loadDownloadArchive(session_)) { print(QStringLiteral("Archive unavailable.")); }
    else { archive_ = ArchiveRequest{operation, index, session_, {}}; }
  } else if (method == u"help" || method == u"?") {
    print(QStringLiteral("add|a [-o DIRECTORY] [-r] [-f] FILE|DIRECTORY|GLOB|ID|MAGNET ...\nadd -l | show files\narchive|ar list|l or archive|ar show|s|restore|res|delete|del NUMBER\nshow|sh torrents|t [active|a] [transferring|x] [error|e] [complete|c] [incomplete|i] [dead|d [DAYS]] [NUMBER|FIRST-LAST|FIRST-|GLOB] ...\nshow|sh NUMBER [peers] [pieces]\nstart|s|stop|h|queue|q|forcestart|check|c NUMBER|all|hash HASH\nquit"));
  } else if ((method == u"show" || method == u"sh") && parts.size() >= 2 &&
      (parts[1].compare(u"torrents", Qt::CaseInsensitive) == 0 || parts[1].compare(u"t", Qt::CaseInsensitive) == 0)) {
    showTorrents(parts);
  } else if ((method == u"show" || method == u"sh") &&
      parts.size() >= 2 && parts.size() <= 4 &&
      QRegularExpression(QStringLiteral("^[0-9]+$")).match(parts[1]).hasMatch()) {
    QStringList sections;
    for (qsizetype i = 2; i < parts.size(); ++i) {
      const auto section = parts[i].left(3).toLower();
      if ((section != u"pie" && section != u"pee") || sections.contains(section)) {
        print(QStringLiteral("Unknown command. Enter help for commands."));
        return;
      }
      sections.append(section);
    }
    showTorrent(parts[1], sections);
  } else if (method == u"check" || method == u"c") {
    changeTorrents(parts, std::nullopt);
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

void HeadlessConsole::listFiles() const {
  if (found_.isEmpty()) {
    print(QStringLiteral("No files found. Try \"add -f <path>\" first."));
    return;
  }
  for (qsizetype i = 0; i < found_.size(); ++i) {
    print(QStringLiteral(">\t%1:\t%2").arg(i).arg(terminalText(found_[i])));
  }
  print(QStringLiteral("To add, simply type 'add <id>'"));
}

void HeadlessConsole::addFiles(const QString& line) {
  const auto usage = [] {
    print(QStringLiteral("add|a [-o DIRECTORY] [-r] [-f] FILE|DIRECTORY|GLOB|ID|MAGNET ...\nadd -l | show files"));
  };
  // Keep whitespace within quoted paths, including consecutive spaces.
  QStringList args;
  QString word;
  bool quoted = false;
  for (const auto ch : line) {
    if (ch == u'"') { quoted = !quoted; continue; }
    if (ch.isSpace() && !quoted) {
      if (!word.isEmpty()) { args.append(word); word.clear(); }
    } else { word += ch; }
  }
  if (!word.isEmpty()) { args.append(word); }
  if (quoted || args.size() < 2 || line.contains(QStringLiteral("\"\""))) { usage(); return; }
  args.removeFirst();
  if (args.size() == 1 && (args.first() == u"-l" || args.first() == u"--list")) { listFiles(); return; }
  const auto expandHome = [](QString name) {
    if (name == u"~" || name.startsWith(QStringLiteral("~/"))) { name.replace(0, 1, QDir::homePath()); }
    return name;
  };
  bool find = false, recurse = false;
  QString output;
  while (!args.isEmpty() && args.first().startsWith(u'-')) {
    const auto option = args.takeFirst();
    if (option == u"--") { break; }
    if (option == u"-f" || option == u"--find") { find = true; found_.clear(); }
    else if (option == u"-r" || option == u"--recurse") { recurse = true; }
    else if ((option == u"-o" || option == u"--output") && !args.isEmpty() && output.isEmpty()) {
      const QFileInfo directory(expandHome(args.takeFirst()));
      if (!directory.isDir()) { print(QStringLiteral("Download directory unavailable.")); return; }
      output = directory.canonicalFilePath();
      if (!core::validApplicationSettingValue(*core::applicationSetting(core::SettingId::DefaultSavePath), output.toStdString())) {
        print(QStringLiteral("Invalid download directory."));
        return;
      }
    } else { usage(); return; }
  }
  if (args.isEmpty()) { usage(); return; }

  QStringList sources;
  qsizetype visited = 0;
  const auto append = [&](const QString& path) {
    if (sources.size() >= 1024) { print(QStringLiteral("Too many torrent files.")); return false; }
    sources.append(path);
    return true;
  };
  for (auto arg : args) {
    if (arg.startsWith(QStringLiteral("magnet:?"), Qt::CaseInsensitive)) {
      if (find) { usage(); return; }
      if (!append(arg)) { return; }
      continue;
    }
    if (arg.contains(QStringLiteral("://"))) { print(QStringLiteral("Remote file URLs are unavailable.")); return; }
    const QFileInfo input(expandHome(arg));
    if (!find && QRegularExpression(QStringLiteral("^[0-9]+$")).match(arg).hasMatch()) {
      bool ok = false;
      const auto id = arg.toInt(&ok);
      if (!ok || id >= found_.size()) { print(QStringLiteral("No such file id. Try add -l.")); return; }
      if (!append(found_[id])) { return; }
      continue;
    }
    if (input.isFile() && !input.isSymLink()) {
      const auto parent = QFileInfo(input.absolutePath()).canonicalFilePath();
      if (parent.isEmpty()) { print(QStringLiteral("Torrent directory unavailable.")); return; }
      if (!append(QDir(parent).filePath(input.fileName()))) { return; }
      continue;
    }
    if (input.isSymLink() && !input.isDir()) { print(QStringLiteral("Torrent file unavailable.")); return; }
    const bool directory = input.isDir();
    const auto root = directory ? input.canonicalFilePath() : QFileInfo(input.absolutePath()).canonicalFilePath();
    if (root.isEmpty()) { print(QStringLiteral("Torrent directory unavailable.")); return; }
    const auto pattern = directory ? QStringLiteral("*") : input.fileName();
    using Flag = QDirListing::IteratorFlag;
    QDirListing::IteratorFlags flags = Flag::IncludeHidden;
    if (recurse) { flags |= Flag::Recursive; }
    const auto glob = QRegularExpression::fromWildcard(pattern, Qt::CaseSensitive);
    const auto before = sources.size();
    for (const auto& entry : QDirListing(root, flags)) {
      if (++visited > 50000) { print(QStringLiteral("Torrent search limit reached.")); return; }
      if (entry.isSymLink() || !entry.isFile()) { continue; }
      const auto name = entry.fileName();
      if (!name.endsWith(QStringLiteral(".torrent")) && !name.endsWith(QStringLiteral(".tor"))) { continue; }
      if (glob.match(name).hasMatch() && !append(entry.filePath())) { return; }
    }
    if (sources.size() == before) { print(QStringLiteral("No files found.")); return; }
  }
  if (find) {
    sources.sort();
    found_ = std::move(sources);
    listFiles();
  } else {
    displayed_.clear();
    imports_ = std::move(sources);
    destination_ = std::move(output);
  }
}

void HeadlessConsole::showTorrent(const QString& number, const QStringList& sections) {
  bool valid = false;
  const auto ordinal = number.toInt(&valid);
  if (!valid || !library_ || ordinal < 1 || ordinal > displayed_.size()) {
    print(QStringLiteral("No matching torrent. Enter show torrents to select a number."));
    return;
  }
  const auto& hash = displayed_[ordinal - 1];
  const ui::LibraryItem* match = nullptr;
  for (const auto& row : library_->items) {
    if (row.hash != hash) { continue; }
    if (match) {
      print(QStringLiteral("Ambiguous torrent identity."));
      return;
    }
    match = &row;
  }
  if (!match || hash.isEmpty()) {
    print(QStringLiteral("Torrent unavailable. Refresh with show torrents."));
    return;
  }
  print(QStringLiteral("Info on Torrent #%1 (%2)").arg(ordinal).arg(terminalText(match->name)));
  const auto live = progress_.value(hash).update;
  const auto completed = live ? std::optional<qint64>{live->completed} : match->completed;
  print(QStringLiteral("State: ") + terminalText(live ? live->state : match->state));
  if (match->localError && !match->localError->isEmpty()) { print(QStringLiteral("Error: ") + terminalText(*match->localError)); }
  print(QStringLiteral("Hash: ") + terminalText(hash));
  if (!match->savePath.isEmpty()) { print(QStringLiteral("Saving to: ") + terminalText(match->savePath)); }
  if (!match->trackerName.isEmpty()) { print(QStringLiteral("Tracker: ") + terminalText(match->trackerName)); }
  if (match->bytes) { print(QStringLiteral("Size (bytes): %1").arg(*match->bytes)); }
  if (completed) { print(QStringLiteral("Completed (bytes): %1").arg(*completed)); }
  const auto category = match->originalValues[5].toString();
  const auto tags = match->originalValues[2].toString();
  if (!category.isEmpty()) { print(QStringLiteral("Category: ") + terminalText(category)); }
  if (!tags.isEmpty()) { print(QStringLiteral("Tags: ") + terminalText(tags)); }
  if (!session_) { return; }
  const ui::Target target{hash, library_->revision};
  const QPointer<HeadlessConsole> guard(this);
  if (!bridge_.consoleDetails(target, sections.contains(QStringLiteral("pee")), sections.contains(QStringLiteral("pie")),
      [guard, target, sections](const engine::TorrentDetails& torrent, const engine::PeerSnapshot* peers,
          const engine::ConsolePieces* pieces) {
        if (!guard || guard->closing_) { return; }
        if (!guard->library_ || guard->library_->revision != target.generation) {
          print(QStringLiteral("File details changed. Refresh with show torrents."));
          return;
        }
        printFiles(torrent);
        for (const auto& section : sections) {
          if (section == u"pie") { printPieces(pieces); }
          else { printPeers(peers); }
        }
      })) {
    print(QStringLiteral("File details unavailable."));
  }
}

void HeadlessConsole::showTorrents(const QStringList& parts, const QSet<QString>* idleSeeds) {
  displayed_.clear();
  if (!library_ || library_->items.empty()) {
    print(QStringLiteral("No torrents."));
    return;
  }
  bool active = false, transferring = false, error = false, complete = false, incomplete = false;
  std::optional<int> days;
  QStringList expressions;
  for (qsizetype i = 2; i < parts.size(); ++i) {
    const auto option = parts[i].toLower();
    if (option == u"active" || option == u"a") { active = true; }
    else if (option == u"transferring" || option == u"x") { transferring = active = true; }
    else if (option == u"error" || option == u"e") { error = true; }
    else if (option == u"complete" || option == u"c") { complete = true; }
    else if (option == u"incomplete" || option == u"i") { incomplete = true; }
    else if (option == u"dead" || option == u"d") {
      days = 7;
      if (i + 1 < parts.size()) {
        bool valid = false;
        const auto argument = parts[i + 1].toInt(&valid);
        if (valid && argument > 0) { days = argument; ++i; }
        else if (valid || QRegularExpression(QStringLiteral("^[+-]?[0-9]+$")).match(parts[i + 1]).hasMatch()) {
          print(QStringLiteral("Invalid dead day count."));
          return;
        }
      }
    } else { expressions.push_back(parts[i]); }
  }
  if (days && !idleSeeds) {
    const QPointer<HeadlessConsole> guard(this);
    if (!bridge_.consoleIdleSeeds(qint64{*days} * 86400, [guard, parts](quint64 revision, const QSet<QString>& matches) {
          if (guard && !guard->closing_ && guard->library_ && guard->library_->revision == revision) {
            guard->showTorrents(parts, &matches);
          }
        })) {
      print(QStringLiteral("Seeding history unavailable."));
    }
    return;
  }

  // IConsoleCommand.TorrentComparator orders the full inventory before
  // range selection. Keep presentation order for ties and unknown positions.
  std::vector<const ui::LibraryItem*> items;
  items.reserve(library_->items.size());
  for (const auto& row : library_->items) { items.push_back(&row); }
  std::stable_sort(items.begin(), items.end(), [](const auto* left, const auto* right) {
    const auto order = [](const auto* row) {
      const bool positioned = row->savedPosition && *row->savedPosition > 0;
      return std::tuple{row->assumedComplete.value_or(false), !positioned,
          positioned ? *row->savedPosition : qint64{0}};
    };
    return order(left) < order(right);
  });
  // Java TorrentFilter tries the comma-joined name first. If it misses,
  // each argument contributes its range followed by its name matches.
  // Validate the whole selection before displaying any actionable numbers.
  std::vector<std::size_t> matches;
  const auto append = [&](std::size_t index) {
    if (matches.size() >= std::max<std::size_t>(items.size(), 100000)) {
      print(QStringLiteral("Too many torrent matches."));
      return false;
    }
    matches.push_back(index);
    return true;
  };
  const auto names = [&](const QString& expression) {
    auto pattern = QRegularExpression::escape(expression);
    pattern.replace(QStringLiteral("\\*"), QStringLiteral(".*"));
    pattern.replace(QStringLiteral("\\?"), QStringLiteral("."));
    const QRegularExpression glob(QRegularExpression::anchoredPattern(pattern), QRegularExpression::CaseInsensitiveOption);
    if (!glob.isValid()) {
      print(QStringLiteral("Invalid torrent name filter."));
      return false;
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (glob.match(items[i]->name).hasMatch() && !append(i)) { return false; }
    }
    return true;
  };
  if (expressions.empty()) {
    for (std::size_t i = 0; i < items.size(); ++i) { matches.push_back(i); }
  } else {
    if (expressions.size() > 64) {
      print(QStringLiteral("Too many torrent filters."));
      return;
    }
    if (!names(expressions.join(u','))) { return; }
    if (matches.empty()) {
      const QRegularExpression range(QStringLiteral("^([0-9]+)(-([0-9]*))?$"));
      for (const auto& expression : expressions) {
        const auto bounds = range.match(expression);
        if (bounds.hasMatch()) {
          const std::size_t first = bounds.captured(1).toInt();
          std::size_t last = items.size();
          if (bounds.captured(2).isEmpty()) { last = first; }
          else if (!bounds.captured(3).isEmpty()) { last = bounds.captured(3).toInt(); }
          if (!first || first > items.size() || last < first) {
            print(QStringLiteral("Invalid torrent range."));
            return;
          }
          for (auto i = first - 1; i < std::min(last, items.size()); ++i) {
            if (!append(i)) { return; }
          }
        }
        if (expressions.size() > 1 && !names(expression)) { return; }
      }
    }
  }
  // Overlapping selectors keep their row numbers but share one swarm.
  std::vector<bool> counted(items.size());
  qint64 seeds = 0, peers = 0;
  for (const auto i : matches) {
    const auto& torrent = *items[i];
    if (idleSeeds && !idleSeeds->contains(torrent.hash)) { continue; }
    if (complete != incomplete && torrent.assumedComplete != complete) { continue; }
    if (active && !torrent.activeDownload) { continue; }
    if (error && !torrent.downloadError) { continue; }
    const auto live = progress_.value(torrent.hash);
    if (transferring && !live.transferring) { continue; }
    const auto& connections = live.update ? live.update->swarmConnections : torrent.swarmConnections;
    if (connections && !counted[i]) {
      counted[i] = true;
      seeds += (*connections)[0];
      peers += (*connections)[1];
    }
    displayed_.push_back(torrent.hash);
    print(QStringLiteral("%1  %2  %3").arg(displayed_.size()).arg(terminalText(torrent.name), terminalText(live.update ? live.update->state : torrent.state)));
  }
  if (displayed_.isEmpty()) { print(QStringLiteral("No torrents.")); return; }
  print(QStringLiteral("Total Connected Peers (seeds/peers): %1 / %2").arg(seeds).arg(peers));
}

void HeadlessConsole::changeTorrents(const QStringList& parts, std::optional<core::DownloadAction> action) {
  if (!library_) { return; }
  if (!action && checking_) {
    print(QStringLiteral("A recheck is already running."));
    return;
  }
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
    if (!action && !item.canRecheck) {
      if (all) { continue; }
      print(QStringLiteral("This torrent is ineligible for recheck."));
      return;
    }
    if (all && action && !(item.actionMask & ui::downloadActionBit(*action))) { continue; }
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
  if (!action) {
    // Serialize piped commands and EOF. A terminal can still inspect or quit.
    checking_ = true;
    if (!bridge_.forceRecheck({{session_, ++checkRequest_, library_->revision}, std::move(targets),
            std::make_shared<std::stop_source>()})) {
      checking_ = false;
      print(QStringLiteral("Recheck unavailable. Refresh with show torrents."));
    }
  } else if (!bridge_.downloadAction(std::move(targets), *action)) {
    print(QStringLiteral("The profile is busy. Retry the torrent command."));
  }
}
} // namespace biglybtc::app
